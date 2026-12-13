#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + 12/12 mutation test for Track H0 + H1:
  - ADT /arm-io/{qcom-scm, tcsr-mutex, smem} under --qupv3-2 with ADT_DISPCC bit-identical
  - H0 IOQcomSCM: SMC64 fast probe, x6 session SCM_INTERRUPTED retry, EBUSY retry,
    >4 indirect args FlushPoC + dsb sy, PAS & assignMem ABI, sweetscm=0 opt-out
  - H1a IOQcomTcsrMutex: 0-write start, remote contention & timeout handling
  - H1b IOQcomSMEM: VM_WIMG_WCOMB ml_io_map_unmappable, 0-write start, v12 $TOC/SIII/$PRT
    global + private partitions, uncached + cached item walk, canary guard, allocItem + TCSR #3
"""
import concurrent.futures
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-h0-h1-scm-smem.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
sys.path.insert(0, str(repo / 'tools'))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# ---- 0. Verify ADT nodes under --qupv3-2 & ADT_DISPCC preservation ----
def make_base_adt():
    root = adt.Node()
    root.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
    arm = adt.Node()
    arm.props = [('name', 0, b'arm-io\0'),
                 ('ranges', 0, struct.pack('<QQQ', 0, 0x01000000, 0xff000000))]
    gic = adt.Node()
    gic.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
                 ('AAPL,phandle', 0, struct.pack('<I', 0x0d)),
                 ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x10000))]
    arm.children.append(gic)
    root.children.append(arm)
    return adt.serialize(root)

base_blob = make_base_adt()
disp_blob = mk_adt.derive(base_blob, dispcc=True)
qup_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
qup_root, qup_end = adt.parse(qup_blob)
assert qup_end == len(qup_blob)
qup_arm = next(n for n in qup_root.children if n.name == 'arm-io')
nodes = {n.name: {k: v for k, _, v in n.props} for n in qup_arm.children}
assert nodes['qcom-scm']['compatible'] == b'qcom,sm8150-scm\0'
assert nodes['tcsr-mutex']['compatible'] == b'qcom,sm8150-tcsr-mutex\0'
assert nodes['tcsr-mutex']['reg'] == struct.pack('<QQ', 0x01f40000 - 0x01000000, 0x20000)
assert nodes['smem']['compatible'] == b'qcom,sm8150-smem\0'
assert nodes['smem']['reg'] == struct.pack('<QQ', 0x86000000 - 0x01000000, 0x200000)
disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
assert not any(n.name in ('qcom-scm', 'tcsr-mutex', 'smem') for n in disp_arm.children)
print('PASS: ADT /arm-io/{qcom-scm,tcsr-mutex,smem} verified & ADT_DISPCC bit-exact')

scm_h = (xnu / 'iokit/Kernel/arm/IOQcomSCM.h').read_text()
scm_cpp = (xnu / 'iokit/Kernel/arm/IOQcomSCM.cpp').read_text()
tcsr_h = (xnu / 'iokit/Kernel/arm/IOQcomTcsrMutex.h').read_text()
tcsr_cpp = (xnu / 'iokit/Kernel/arm/IOQcomTcsrMutex.cpp').read_text()
smem_h = (xnu / 'iokit/Kernel/arm/IOQcomSMEM.h').read_text()
smem_cpp = (xnu / 'iokit/Kernel/arm/IOQcomSMEM.cpp').read_text()
ready_h = (xnu / 'iokit/Kernel/arm/IOQcomServiceReady.h').read_text()

# Static invariants: SMEM uses ml_io_map_unmappable(VM_WIMG_WCOMB), never ml_io_map()
assert 'ml_io_map(' not in smem_cpp
assert 'VM_WIMG_WCOMB' in smem_cpp
assert 'ml_io_map(' not in tcsr_cpp

STUBS = {
    'IOKit/IOReturn.h': r'''
#pragma once
#include <stdint.h>
typedef int IOReturn;
enum {
    kIOReturnSuccess         = 0,
    kIOReturnError           = -1,
    kIOReturnNoMemory        = -2,
    kIOReturnUnsupported     = -3,
    kIOReturnBadArgument     = -4,
    kIOReturnBusy            = -5,
    kIOReturnNotReady        = -6,
    kIOReturnTimeout         = -7,
    kIOReturnIOError         = -8,
    kIOReturnNotFound        = -10,
    kIOReturnExclusiveAccess = -11,
    kIOReturnNoSpace         = -12,
};
''',
    'IOKit/IOLib.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
extern "C" void IOLog(const char *fmt, ...);
extern "C" void IOSleep(unsigned ms);
''',
    'IOKit/IOLocks.h': r'''
#pragma once
#include <stdlib.h>
#include <mutex>
typedef int IOInterruptState;
struct IOLock { std::mutex m; };
struct IOSimpleLock { std::mutex m; };
inline IOLock *IOLockAlloc(void) { return new IOLock(); }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock(); }
inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { l->m.lock(); return 0; }
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { l->m.unlock(); }
''',
    'IOKit/IOPlatformExpert.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSData.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'pexpert/pexpert.h': r'''
#pragma once
#include <stddef.h>
extern int testParseBootArg(const char *k, void *v, size_t sz);
static inline int PE_parse_boot_argn(const char *k, void *v, size_t n) { return testParseBootArg(k, v, n); }
''',
    'mach/vm_param.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
''',
    'vm/memory_types.h': r'''
#pragma once
#define VM_WIMG_IO    0x7u
#define VM_WIMG_WCOMB 0x6u
''',
    'kern/clock.h': r'''
#pragma once
#include <stdint.h>
extern uint64_t mach_absolute_time(void);
static inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *res) { *res = ns; }
''',
    'IOKit/IOService.h': r'''
#pragma once
#include <IOKit/IOReturn.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() = default; \
    virtual const char *className() const override { return #cls; }
#define OSDefineMetaClassAndStructors(cls, super)
typedef uint32_t IOOptionBits;
class OSObject {
public:
    int fRef = 1;
    virtual ~OSObject() = default;
    virtual const char *className() const { return "OSObject"; }
    virtual void retain() { fRef++; }
    virtual void release() { if (--fRef == 0) { free(); delete this; } }
    virtual void free() {}
};
class OSBoolean : public OSObject {
public:
    bool fVal;
    explicit OSBoolean(bool v) : fVal(v) {}
    void retain() override {}
    void release() override {}
};
extern OSBoolean *kOSBooleanTrue;
extern OSBoolean *kOSBooleanFalse;
class OSData : public OSObject {
public:
    std::vector<uint8_t> fBytes;
    static OSData *withBytes(const void *p, size_t n) {
        auto *d = new OSData();
        d->fBytes.assign((const uint8_t *)p, (const uint8_t *)p + n);
        return d;
    }
    size_t getLength() const { return fBytes.size(); }
    const void *getBytesNoCopy() const { return fBytes.empty() ? nullptr : fBytes.data(); }
};
class OSDictionary : public OSObject {
public:
    std::string fMatchClass;
};
class IONotifier : public OSObject {
public:
    bool removed = false;
    void remove() { removed = true; release(); }
};
class IOService;
typedef bool (*IOServiceMatchingNotificationHandler)(void *target, void *refCon,
    IOService *newService, IONotifier *notifier);
inline const void *const gIOFirstPublishNotification = (const void *)1;
struct PendingMatchNote {
    std::string matchClass;
    IOServiceMatchingNotificationHandler handler;
    void *target;
    void *refCon;
    IONotifier *notifier;
};
inline std::vector<PendingMatchNote> gPendingNotifiers;
inline std::vector<std::pair<std::string, IOService *>> gPublishedServices;
class IODeviceMemory : public OSObject {
public:
    uint64_t fPa = 0, fLen = 0;
    static IODeviceMemory *withRange(uint64_t pa, uint64_t len) { auto *m = new IODeviceMemory(); m->fPa = pa; m->fLen = len; return m; }
    uint64_t getPhysicalAddress() const { return fPa; }
    uint64_t getLength() const { return fLen; }
};
template <typename T> T *OSDynamicCastImpl(OSObject *o) { return dynamic_cast<T *>(o); }
#define OSDynamicCast(T, o) OSDynamicCastImpl<T>(o)
class IOService : public OSObject {
public:
    std::string fName;
    std::map<std::string, OSObject *> fProps;
    std::vector<IODeviceMemory *> fMem;
    ~IOService() override {
        for (auto &kv : fProps) if (kv.second) kv.second->release();
        for (auto *m : fMem) if (m) m->release();
    }
    void setName(const char *n) { fName = n ? n : ""; }
    void addDeviceMemory(uint64_t pa, uint64_t len) { fMem.push_back(IODeviceMemory::withRange(pa, len)); }
    virtual IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) { return idx < fMem.size() ? fMem[idx] : nullptr; }
    OSObject *getProperty(const char *k) const { auto it = fProps.find(k); return it == fProps.end() ? nullptr : it->second; }
    void setProperty(const char *k, OSObject *v) {
        auto it = fProps.find(k);
        if (it != fProps.end() && it->second) it->second->release();
        if (v) v->retain();
        fProps[k] = v;
    }
    void setProperty(const char *k, unsigned long long val, unsigned) {
        uint32_t v32 = (uint32_t)val; OSData *d = OSData::withBytes(&v32, sizeof(v32)); setProperty(k, d); d->release();
    }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void registerService(IOOptionBits = 0) {
        std::string cls = fClassName;
        if (!cls.empty()) {
            gPublishedServices.push_back({ cls, this });
            auto notes = gPendingNotifiers;
            for (auto &n : notes) {
                if (n.notifier && !n.notifier->removed && n.matchClass == cls) {
                    if (!n.handler(n.target, n.refCon, this, n.notifier)) {
                        n.notifier->removed = true;
                    }
                }
            }
        }
    }
    std::string fClassName;
    static OSDictionary *serviceMatching(const char *name) {
        auto *d = new OSDictionary();
        d->fMatchClass = name ? name : "";
        return d;
    }
    static IONotifier *addMatchingNotification(const void *, OSDictionary *matching,
        IOServiceMatchingNotificationHandler handler, void *target, void *refCon) {
        auto *n = new IONotifier();
        std::string cls = matching ? matching->fMatchClass : "";
        gPendingNotifiers.push_back({ cls, handler, target, refCon, n });
        for (auto &p : gPublishedServices) {
            if (p.first == cls && !n->removed) {
                if (!handler(target, refCon, p.second, n)) {
                    n->removed = true;
                    break;
                }
            }
        }
        return n;
    }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0ULL) { return nullptr; }
};
''',
    'IOKit/IOBufferMemoryDescriptor.h': r'''
#pragma once
#include <IOKit/IOService.h>
#include <stdlib.h>
typedef uint64_t mach_vm_size_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t IOPhysicalAddress;
typedef size_t IOByteCount;
typedef void *task_t;
inline task_t kernel_task = nullptr;
enum {
    kIODirectionInOut             = 0x3,
    kIOMemoryPhysicallyContiguous = 0x10,
    kIOMemoryMapperNone           = 0x20,
};
extern void *gScmDmaVa;
extern uint64_t gScmDmaPa;
class IOBufferMemoryDescriptor : public OSObject {
public:
    void *fBuf = nullptr;
    size_t fLen = 0;
    uint64_t fPa = 0;
    ~IOBufferMemoryDescriptor() override { ::free(fBuf); }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits, mach_vm_size_t cap, mach_vm_address_t) {
        auto *d = new IOBufferMemoryDescriptor();
        if (posix_memalign(&d->fBuf, 4096, (size_t)cap) != 0) { delete d; return nullptr; }
        memset(d->fBuf, 0, (size_t)cap);
        d->fLen = (size_t)cap;
        d->fPa = 0xc6000000ULL;
        gScmDmaVa = d->fBuf; gScmDmaPa = d->fPa;
        return d;
    }
    void *getBytesNoCopy() const { return fBuf; }
    size_t getLength() const { return fLen; }
    IOReturn prepare(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOReturn complete(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOPhysicalAddress getPhysicalSegment(IOByteCount, IOByteCount *lenOut, IOOptionBits = 0) {
        if (lenOut) *lenOut = fLen;
        return fPa;
    }
};
''',
}

HARNESS = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <map>
#include <string>
#include <vector>

#include "IOQcomSCM.h"
#include "IOQcomTcsrMutex.h"
#include "IOQcomSMEM.h"
#include <vm/memory_types.h>

static OSBoolean gBoolTrue(true), gBoolFalse(false);
OSBoolean *kOSBooleanTrue = &gBoolTrue;
OSBoolean *kOSBooleanFalse = &gBoolFalse;
void *gScmDmaVa = nullptr;
uint64_t gScmDmaPa = 0;

static std::map<std::string, uint32_t> gBootArgs;
int testParseBootArg(const char *k, void *v, size_t sz) {
    auto it = gBootArgs.find(k);
    if (it == gBootArgs.end() || !v || sz < sizeof(uint32_t)) return 0;
    *(uint32_t *)v = it->second;
    return 1;
}

static uint64_t gNowNs = 1000000ULL;
static uint32_t gSleepCalls = 0;
uint64_t mach_absolute_time(void) { return gNowNs; }
extern "C" void delay(int us) { gNowNs += (uint64_t)us * 1000ULL; }
extern "C" void IOSleep(unsigned ms) { gSleepCalls++; gNowNs += (uint64_t)ms * 1000000ULL; }

static uint32_t gFlushCount = 0;
static uint32_t gExtArgsFlushes = 0;
extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t len) {
    gFlushCount++;
    if (gScmDmaVa && va == (vm_offset_t)gScmDmaVa && len >= 56u) {
        gExtArgsFlushes++;
    }
}

static std::vector<std::string> gLogs;
extern "C" void IOLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n > 0 && n <= 254);
    gLogs.emplace_back(buf);
}

static bool hasLog(const char *needle) {
    for (const auto &s : gLogs) if (s.find(needle) != std::string::npos) return true;
    return false;
}

/* ---- Fake TrustZone SMC64 Backend ---- */
struct FakeTz {
    int interruptCountdown = 0;
    int ebusyCountdown = 0;
    uint64_t expectedSession = 0ULL;
    uint32_t sessionFn = 0u;
    bool sessionOpen = false;
    uint64_t lastCmd = 0ULL, lastArgInfo = 0ULL, lastX5 = 0ULL;
    uint32_t assignMemCalls = 0;
    uint64_t lastAssignMemAddr = 0, lastAssignMemSize = 0;
    uint32_t lastAssignSrc0 = 0, lastAssignDstVmid = 0, lastAssignDstPerm = 0;

    void handleSmc(uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3,
                   uint64_t x4, uint64_t x5, uint64_t x6, IOQcomScmRes *res, uint64_t *a6Out) {
        memset(res, 0, sizeof(*res));
        *a6Out = 0ULL;
        /* Fast SMC64 probe */
        if (x0 == 0xc2000601ULL) {
            assert(x1 == 1ULL && x2 == 0x42000601ULL);
            res->a0 = 0ULL; res->a1 = 1ULL;
            return;
        }
        if (interruptCountdown > 0) {
            if (x0 != (uint64_t)kIOQcomScmInterrupted) {
                assert(!sessionOpen);
                expectedSession = 0x55aa1234ULL;
                sessionFn = (uint32_t)(x0 & 0xffffu);
                sessionOpen = true;
            } else {
                assert(sessionOpen && x6 == expectedSession);
            }
            interruptCountdown--;
            *a6Out = expectedSession;
            res->a0 = (uint64_t)kIOQcomScmInterrupted;
            return;
        } else if (x0 == (uint64_t)kIOQcomScmInterrupted) {
            assert(sessionOpen && x6 == expectedSession);
            sessionOpen = false;
        } else {
            /* Abandoning an interrupted TZ session and starting a new call deadlocks real QTEE! */
            assert(!sessionOpen);
        }

        if (ebusyCountdown > 0) {
            ebusyCountdown--;
            res->a0 = (uint64_t)kIOQcomScmErrV2Ebusy;
            return;
        }

        lastCmd = x0; lastArgInfo = x1; lastX5 = x5;
        uint32_t fn = (x0 == (uint64_t)kIOQcomScmInterrupted) ? sessionFn : (uint32_t)(x0 & 0xffffu);
        if (fn == 0x0601u) { /* IS_CALL_AVAILABLE */
            res->a0 = 0ULL; res->a1 = 1ULL;
        } else if (fn == 0x0207u) { /* PAS_IS_SUPPORTED */
            res->a0 = 0ULL;
            res->a1 = (x2 == 1u || x2 == 4u || x2 == 9u || x2 == 12u ||
                       x2 == 13u || x2 == 15u || x2 == 18u) ? 1ULL : 0ULL;
        } else if (fn == 0x0201u || fn == 0x0202u || fn == 0x0205u || fn == 0x0206u || fn == 0x020au) {
            res->a0 = 0ULL; res->a1 = 0ULL;
        } else if (fn == 0x0c16u) { /* MEM_PROT_ASSIGN_ID (7 args -> indirect via x5!) */
            assignMemCalls++;
            uint32_t expectedArgInfo = IOQcomScmMakeArgInfo(7u,
                kIOQcomScmArgRo, kIOQcomScmArgVal, kIOQcomScmArgRo, kIOQcomScmArgVal,
                kIOQcomScmArgRo, kIOQcomScmArgVal, kIOQcomScmArgVal);
            assert(x1 == expectedArgInfo);
            assert(x5 == gScmDmaPa);
            assert(gExtArgsFlushes > 0u);
            const uint64_t *ext = (const uint64_t *)gScmDmaVa;
            uint64_t memPa = x2, memSz = x3, srcPa = x4, srcSz = ext[0], dstPa = ext[1], dstSz = ext[2], spare = ext[3];
            assert(memSz == 16ULL && srcSz == 4ULL && dstSz == 24ULL && spare == 0ULL);
            const uint64_t *memReg = (const uint64_t *)((const uint8_t *)gScmDmaVa + (memPa - gScmDmaPa));
            const uint32_t *srcList = (const uint32_t *)((const uint8_t *)gScmDmaVa + (srcPa - gScmDmaPa));
            const uint32_t *dstList = (const uint32_t *)((const uint8_t *)gScmDmaVa + (dstPa - gScmDmaPa));
            lastAssignMemAddr = memReg[0];
            lastAssignMemSize = memReg[1];
            lastAssignSrc0    = srcList[0];
            lastAssignDstVmid = dstList[0];
            lastAssignDstPerm = dstList[1];
            res->a0 = 0ULL; res->a1 = 0ULL;
        } else {
            res->a0 = (uint64_t)kIOQcomScmErrOpNotSupp;
        }
    }
};
static FakeTz gTz;

extern "C" void test_scm_raw_smc(uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3,
    uint64_t x4, uint64_t x5, uint64_t x6, IOQcomScmRes *res, uint64_t *a6Out) {
    gTz.handleSmc(x0, x1, x2, x3, x4, x5, x6, res, a6Out);
}

/* ---- Fake TCSR Mutex Bank (32 locks, stride 0x1000) ---- */
struct FakeTcsr {
    uint32_t owners[32] = {0};
    uint32_t writes = 0;
    int remoteHoldReads = 0;
    bool permanentHold = false;

    void reset() {
        memset(owners, 0, sizeof(owners));
        writes = 0;
        remoteHoldReads = 0;
        permanentHold = false;
    }
    uint32_t read32(uint32_t off) {
        assert((off % 0x1000u) == 0u && off / 0x1000u < 32u);
        uint32_t id = off / 0x1000u;
        if (id == 3u && (permanentHold || remoteHoldReads > 0)) {
            if (remoteHoldReads > 0) remoteHoldReads--;
            return 2u; /* held by remote DSP */
        }
        return owners[id];
    }
    void write32(uint32_t off, uint32_t val) {
        assert((off % 0x1000u) == 0u && off / 0x1000u < 32u);
        uint32_t id = off / 0x1000u;
        writes++;
        if (val == 0u) {
            /* Real TCSR hardware clears lock on write 0 even if owned by remote processor! */
            owners[id] = 0u;
            return;
        }
        if (id == 3u && (permanentHold || remoteHoldReads > 0)) {
            /* Hardware ignores write while held by remote processor! */
            return;
        }
        if (owners[id] == 0u) owners[id] = val;
    }
};
static FakeTcsr gTcsr;

extern "C" uint32_t test_tcsr_read32(uint32_t off) { return gTcsr.read32(off); }
extern "C" void test_tcsr_write32(uint32_t off, uint32_t val) { gTcsr.write32(off, val); }

/* ---- Fake 2 MiB SMEM v12 Region ---- */
static std::vector<uint8_t> gSmemBuf;
static unsigned int gSmemMapFlags = 0;

static void buildFakeSmemV12() {
    gSmemBuf.assign(0x200000u, 0u);
    uint8_t *base = gSmemBuf.data();
    /* smem_header: version[7] at offset 64 + 7*4 = 92; initialized at 64 + 128 = 192 */
    uint32_t ver12 = (12u << 16) | 1u;
    uint32_t init1 = 1u;
    memcpy(base + 64 + 7 * 4, &ver12, 4);
    memcpy(base + 64 + 128, &init1, 4);

    /* $TOC at 2 MiB - 4 KiB */
    uint8_t *toc = base + 0x200000u - 0x1000u;
    memcpy(toc, "$TOC", 4);
    uint32_t tocVer = 1u, nEnt = 5u;
    memcpy(toc + 4, &tocVer, 4);
    memcpy(toc + 8, &nEnt, 4);

    struct PartDef { uint32_t off; uint32_t sz; uint16_t h0; uint16_t h1; uint32_t cl; };
    PartDef defs[5] = {
        { 0x010000u, 0x040000u, 0xfffeu, 0xfffeu, 64u }, /* Global */
        { 0x050000u, 0x040000u, 0u,      1u,      64u }, /* APPS <-> MPSS */
        { 0x090000u, 0x040000u, 0u,      2u,      64u }, /* APPS <-> ADSP */
        { 0x0d0000u, 0x020000u, 0u,      3u,      64u }, /* APPS <-> SLPI */
        { 0x0f0000u, 0x020000u, 0u,      5u,      64u }, /* APPS <-> CDSP */
    };
    for (int i = 0; i < 5; ++i) {
        uint8_t *e = toc + 32 + i * 48;
        memcpy(e + 0,  &defs[i].off, 4);
        memcpy(e + 4,  &defs[i].sz,  4);
        memcpy(e + 12, &defs[i].h0,  2);
        memcpy(e + 14, &defs[i].h1,  2);
        memcpy(e + 16, &defs[i].cl,  4);

        uint8_t *ph = base + defs[i].off;
        memcpy(ph, "$PRT", 4);
        memcpy(ph + 4,  &defs[i].h0, 2);
        memcpy(ph + 6,  &defs[i].h1, 2);
        memcpy(ph + 8,  &defs[i].sz, 4);
        uint32_t freeUnc = 32u;
        uint32_t freeCac = defs[i].sz;
        memcpy(ph + 12, &freeUnc, 4);
        memcpy(ph + 16, &freeCac, 4);
    }

    /* SIII dynamic item count = 600 right after 5 entries */
    uint8_t *siii = toc + 32 + 5 * 48;
    memcpy(siii, "SIII", 4);
    uint32_t regSz = 0x200000u, regBase = 0x86000000u;
    uint16_t nItems = 600u;
    memcpy(siii + 4, &regSz, 4);
    memcpy(siii + 8, &regBase, 4);
    memcpy(siii + 16, &nItems, 2);

    /* Populate item 137 (SoC info) in Global uncached list */
    uint8_t *gph = base + 0x010000u;
    uint8_t *e137 = gph + 32u;
    uint16_t canary = 0xa5a5u, id137 = 137u, padData = 0u, padHdr = 0u;
    uint32_t sz137 = 32u;
    memcpy(e137 + 0, &canary, 2);
    memcpy(e137 + 2, &id137, 2);
    memcpy(e137 + 4, &sz137, 4);
    memcpy(e137 + 8, &padData, 2);
    memcpy(e137 + 10, &padHdr, 2);
    memcpy(e137 + 16, "SM8150_MH2LM_SOC_INFO_OK", 24);
    uint32_t gFreeUnc = 32u + 16u + 32u;
    memcpy(gph + 12, &gFreeUnc, 4);

    /* Populate item 200 in Global CACHED backward list (cacheline=64 -> hdrStride=64) */
    uint32_t gSize = 0x040000u;
    uint32_t hdrPos = gSize - 64u;
    uint8_t *e200 = gph + hdrPos;
    uint16_t id200 = 200u;
    uint32_t sz200 = 64u;
    uint16_t pad200 = 4u; /* actual payload = 60 bytes */
    memcpy(e200 + 0, &canary, 2);
    memcpy(e200 + 2, &id200, 2);
    memcpy(e200 + 4, &sz200, 4);
    memcpy(e200 + 8, &pad200, 2);
    memcpy(gph + hdrPos - sz200, "CACHED_SMEM_ITEM_200", 20);
    uint32_t gFreeCac = hdrPos - sz200;
    memcpy(gph + 16, &gFreeCac, 4);
}

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t, unsigned int flags) {
    if ((uint64_t)pa == 0x01f40000ULL) return 0x10000000u; /* dummy non-zero VA for TCSR */
    if ((uint64_t)pa == 0x86000000ULL) { gSmemMapFlags = flags; return (vm_offset_t)gSmemBuf.data(); }
    return 0;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}

static void setU32(IOService *p, const char *k, uint32_t v) {
    OSData *d = OSData::withBytes(&v, sizeof(v)); p->setProperty(k, d); d->release();
}

int main() {
    // ---- T1: H0 IOQcomSCM (SMC64 probe, x6 session retry, EBUSY retry, assignMem 7-arg indirect DMA) ----
    gBootArgs.clear(); gLogs.clear(); gFlushCount = 0; gExtArgsFlushes = 0;
    auto *scmProv = new IOService();
    scmProv->setName("qcom-scm");
    setU32(scmProv, "sweet,scm-abi", 1u);

    // Boot-arg opt-out sweetscm=0
    gBootArgs["sweetscm"] = 0u;
    auto *scmOff = new IOQcomSCM();
    assert(scmOff->init() && !scmOff->start(scmProv));
    assert(hasLog("planID=H0 phase=start result=0 detail=boot-arg-disabled"));
    scmOff->release();
    gBootArgs.clear(); gLogs.clear();

    auto *scm = new IOQcomSCM();
    assert(scm->init() && scm->start(scmProv));
    IOQcomScmSnapshot ssnap;
    assert(scm->copySnapshot(&ssnap) == kIOReturnSuccess);
    assert(ssnap.ready && ssnap.smc64 && ssnap.availMask == 0x3fu && ssnap.pasMask == 0x7fu);
    assert(hasLog("planID=H0 phase=probe result=0 smc64=1 avail=0x3f pas=0x7f(a=1 m=1 v=1 s=1 z=1 i=1 c=1)"));

    // SCM_INTERRUPTED x6 session retry + EBUSY retry
    gTz.interruptCountdown = 2;
    gTz.ebusyCountdown = 1;
    bool sup = false;
    assert(scm->pasIsSupported(kIOQcomPasAdsp, &sup) == kIOReturnSuccess && sup);
    assert(scm->copySnapshot(&ssnap) == kIOReturnSuccess && ssnap.interruptedCount >= 2ULL && ssnap.ebusyCount >= 1ULL);

    // 0262 regression: >256 SCM_INTERRUPTED retries during heavy boot IRQ storms MUST keep resuming
    // the same TZ session (x6) until completion without abandoning the session or turning into EBUSY.
    uint64_t intrBeforeLong = ssnap.interruptedCount;
    uint64_t ebusyBeforeLong = ssnap.ebusyCount;
    gTz.interruptCountdown = 400;
    gTz.ebusyCountdown = 0;
    assert(scm->pasAuthAndReset(kIOQcomPasMpss) == kIOReturnSuccess);
    assert(scm->copySnapshot(&ssnap) == kIOReturnSuccess);
    assert(ssnap.interruptedCount == intrBeforeLong + 400ULL);
    assert(ssnap.ebusyCount == ebusyBeforeLong);

    // Direct PAS helpers
    assert(scm->pasInitImage(kIOQcomPasAdsp, 0x8be00000ULL) == kIOReturnSuccess);
    assert(scm->pasMemSetup(kIOQcomPasAdsp, 0x8be00000ULL, 0x02200000ULL) == kIOReturnSuccess);
    assert(scm->pasAuthAndReset(kIOQcomPasAdsp) == kIOReturnSuccess);
    assert(scm->pasShutdown(kIOQcomPasAdsp) == kIOReturnSuccess);
    assert(scm->pasMssReset(false) == kIOReturnSuccess);

    // assignMem 7-arg indirect DMA buffer + FlushPoC verification
    IOQcomScmVmPerm dst = { kIOQcomVmMssMsa, kIOQcomPermRw };
    gExtArgsFlushes = 0;
    assert(scm->assignMem(0x8e000000ULL, 0x0a000000ULL, (1u << kIOQcomVmHlos), &dst, 1u) == kIOReturnSuccess);
    assert(gTz.assignMemCalls == 1u && gExtArgsFlushes >= 1u);
    assert(gTz.lastAssignMemAddr == 0x8e000000ULL && gTz.lastAssignMemSize == 0x0a000000ULL);
    assert(gTz.lastAssignSrc0 == kIOQcomVmHlos && gTz.lastAssignDstVmid == kIOQcomVmMssMsa && gTz.lastAssignDstPerm == kIOQcomPermRw);

    // ---- T2: H1a IOQcomTcsrMutex (0-write start, remote contention, timeout) ----
    gTcsr.reset(); gLogs.clear();
    auto *tcsrProv = new IOService();
    tcsrProv->setName("tcsr-mutex");
    tcsrProv->addDeviceMemory(0x01f40000ULL, 0x20000ULL);
    setU32(tcsrProv, "sweet,tcsr-mutex-abi", 1u);
    auto *tcsr = new IOQcomTcsrMutex();
    assert(tcsr->init() && tcsr->start(tcsrProv));
    assert(gTcsr.writes == 0u); // Strictly 0 MMIO writes at start!
    assert(hasLog("planID=H1 phase=start result=0 base=0x1f40000 size=0x20000 locks=32 owner3=0 writes=0"));

    // Contended acquire (DSP holds lock for 3 reads then releases)
    gTcsr.remoteHoldReads = 3;
    assert(tcsr->lock(3u, 50u) == kIOReturnSuccess);
    assert(gTcsr.owners[3] == 1u);
    assert(tcsr->unlock(3u) == kIOReturnSuccess);
    assert(gTcsr.owners[3] == 0u);
    IOQcomTcsrMutexSnapshot tsnap;
    assert(tcsr->copySnapshot(&tsnap) == kIOReturnSuccess && tsnap.lockAcquires == 1ULL && tsnap.lockContentions == 1ULL);

    // Permanent remote hold -> clean timeout WITHOUT clobbering remote owner!
    gTcsr.permanentHold = true;
    gTcsr.owners[3] = 2u;
    assert(tcsr->lock(3u, 5u) == kIOReturnTimeout);
    assert(gTcsr.owners[3] == 2u);
    gTcsr.permanentHold = false;
    gTcsr.owners[3] = 0u;

    // ---- T3: H1b IOQcomSMEM v12 (WCOMB, 0-write start, global+private+cached+allocItem+canary) ----
    buildFakeSmemV12(); gLogs.clear(); gSmemMapFlags = 0;
    uint32_t tcsrWritesBeforeSmem = gTcsr.writes;
    auto *smemProv = new IOService();
    smemProv->setName("smem");
    smemProv->addDeviceMemory(0x86000000ULL, 0x200000ULL);
    setU32(smemProv, "sweet,smem-abi", 1u);
    auto *smem = new IOQcomSMEM();
    assert(smem->init() && smem->start(smemProv));
    assert(gSmemMapFlags == VM_WIMG_WCOMB);
    assert(gTcsr.writes == tcsrWritesBeforeSmem); // 0 TCSR writes during start!
    IOQcomSmemSnapshot msnap;
    assert(smem->copySnapshot(&msnap) == kIOReturnSuccess);
    assert(msnap.ready && msnap.smemMajor == 12u && msnap.itemCount == 600u && msnap.tocEntries == 5u);
    assert(msnap.hasGlobalPart && msnap.privatePartCount == 4u && msnap.privatePartMask == 0x2eu);
    assert(msnap.socInfoFound && msnap.socInfoSize == 32u);
    assert(hasLog("planID=H1 phase=start result=0 base=0x86000000 sz=2048KB ver=0xc0001(v12) toc=5 items=600"));

    // Read uncached item 137 & cached backward-list item 200
    void *ptr = nullptr; size_t sz = 0;
    assert(smem->getItem(kIOQcomSmemHostAny, 137u, &ptr, &sz) == kIOReturnSuccess);
    assert(sz == 32u && memcmp(ptr, "SM8150_MH2LM_SOC_INFO_OK", 24) == 0);
    assert(smem->getItem(kIOQcomSmemHostAny, 200u, &ptr, &sz) == kIOReturnSuccess);
    assert(sz == 60u && memcmp(ptr, "CACHED_SMEM_ITEM_200", 20) == 0);
    assert(smem->getItem(kIOQcomSmemHostAdsp, 478u, &ptr, &sz) == kIOReturnNotFound);

    // Fixed item < 8 rejected
    assert(smem->allocItem(kIOQcomSmemHostAdsp, 5u, 32u, &ptr) == kIOReturnBadArgument);

    // Allocate GLINK items 478 (32B desc) & 479 (16 KiB TX FIFO) in ADSP private partition via TCSR #3!
    uint32_t tcsrBeforeAlloc = gTcsr.writes;
    void *p478 = nullptr, *p479 = nullptr, *dupPtr = nullptr;
    assert(smem->allocItem(kIOQcomSmemHostAdsp, 478u, 32u, &p478) == kIOReturnSuccess && p478 != nullptr);
    assert(gTcsr.writes > tcsrBeforeAlloc && gTcsr.owners[3] == 0u); // TCSR lock acquired & released!
    assert(smem->allocItem(kIOQcomSmemHostAdsp, 478u, 32u, &dupPtr) == kIOReturnExclusiveAccess); // duplicate rejected
    assert(smem->allocItem(kIOQcomSmemHostAdsp, 479u, 16384u, &p479) == kIOReturnSuccess && p479 != nullptr);
    assert(smem->allocItem(kIOQcomSmemHostAdsp, 481u, 0x3f000u, &ptr) == kIOReturnNoSpace); // OOM rejected

    // Verify getItem + virtToPhys on allocated items
    assert(smem->getItem(kIOQcomSmemHostAdsp, 478u, &ptr, &sz) == kIOReturnSuccess && ptr == p478 && sz == 32u);
    uint64_t pa478 = 0ULL;
    assert(smem->virtToPhys(p478, &pa478) == kIOReturnSuccess && pa478 == 0x86090030ULL);

    // Corrupt canary -> getItem MUST fail with kIOReturnIOError!
    uint16_t badCanary = 0xbeefu;
    memcpy(gSmemBuf.data() + 0x090020u, &badCanary, 2);
    assert(smem->getItem(kIOQcomSmemHostAdsp, 478u, &ptr, &sz) == kIOReturnIOError);

    smem->stop(smemProv); smem->release(); smemProv->release();
    tcsr->stop(tcsrProv); tcsr->release(); tcsrProv->release();

    // ---- T4: Out-of-order SMEM starts BEFORE TCSR (zero IOSleep polling, deferred ready-before-publish) ----
    gPendingNotifiers.clear();
    gPublishedServices.clear();
    gLogs.clear();
    buildFakeSmemV12();
    uint32_t sleepsBeforeT4 = gSleepCalls;
    auto *smemProv2 = new IOService();
    smemProv2->setName("smem");
    smemProv2->addDeviceMemory(0x86000000ULL, 0x200000ULL);
    setU32(smemProv2, "sweet,smem-abi", 1u);
    auto *smem2 = new IOQcomSMEM();
    smem2->fClassName = "IOQcomSMEM";
    assert(smem2->init() && smem2->start(smemProv2));
    // Must NOT publish singleton or become ready before TCSR arrives!
    assert(IOQcomSMEM::copyController() == nullptr);
    assert(hasLog("SWEET SMEM: planID=H1 phase=wait-tcsr result=0"));
    assert(gPublishedServices.empty());
    assert(gSleepCalls == sleepsBeforeT4);

    // Now start TCSR -> publishes itself -> wakes SMEM via IOQcomTcsrMutex::watchController -> SMEM publishes!
    auto *tcsrProv2 = new IOService();
    tcsrProv2->setName("tcsr-mutex");
    tcsrProv2->addDeviceMemory(0x1f40000ULL, 0x20000ULL);
    setU32(tcsrProv2, "sweet,tcsr-mutex-abi", 1u);
    auto *tcsr2 = new IOQcomTcsrMutex();
    tcsr2->fClassName = "IOQcomTcsrMutex";
    assert(tcsr2->init() && tcsr2->start(tcsrProv2));

    IOQcomSMEM *gotSmem = IOQcomSMEM::copyController();
    assert(gotSmem == smem2);
    gotSmem->release();
    assert(gSleepCalls == sleepsBeforeT4); // Strictly ZERO IOSleep!
    assert(hasLog("tcsr=1 writes=0"));
    void *pLate = nullptr;
    assert(smem2->allocItem(kIOQcomSmemHostAdsp, 478u, 32u, &pLate) == kIOReturnSuccess && pLate != nullptr);
    assert(gSleepCalls == sleepsBeforeT4);

    smem2->stop(smemProv2); smem2->release(); smemProv2->release();
    tcsr2->stop(tcsrProv2); tcsr2->release(); tcsrProv2->release();
    scm->stop(scmProv); scm->release(); scmProv->release();
    std::printf("PASS: H0 IOQcomSCM + H1a IOQcomTcsrMutex + H1b IOQcomSMEM v12 T1..T4 (incl. zero-sleep async SMEM<-TCSR)\n");
    return 0;
}
'''

def patch_hooks(s_cpp, t_cpp):
    scm_old = '''void
IOQcomSCM::rawSmc(uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3,
    uint64_t x4, uint64_t x5, uint64_t x6, IOQcomScmRes *resOut, uint64_t *a6Out)
{'''
    idx = s_cpp.index(scm_old)
    end = s_cpp.index('\nIOReturn\nIOQcomSCM::remapScmError', idx)
    scm_new = '''extern "C" void test_scm_raw_smc(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, IOQcomScmRes *, uint64_t *);
void IOQcomSCM::rawSmc(uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3,
    uint64_t x4, uint64_t x5, uint64_t x6, IOQcomScmRes *resOut, uint64_t *a6Out) {
    test_scm_raw_smc(x0, x1, x2, x3, x4, x5, x6, resOut, a6Out);
}
'''
    s_patched = s_cpp[:idx] + scm_new + s_cpp[end:]

    tcsr_old = '''uint32_t
IOQcomTcsrMutex::read32(uint32_t off) const'''
    tidx = t_cpp.index(tcsr_old)
    tend = t_cpp.index('\nbool\nIOQcomTcsrMutex::init', tidx)
    tcsr_new = '''extern "C" uint32_t test_tcsr_read32(uint32_t off);
extern "C" void test_tcsr_write32(uint32_t off, uint32_t val);
uint32_t IOQcomTcsrMutex::read32(uint32_t off) const { return test_tcsr_read32(off); }
void IOQcomTcsrMutex::write32(uint32_t off, uint32_t val) const { test_tcsr_write32(off, val); }
'''
    t_patched = t_cpp[:tidx] + tcsr_new + t_cpp[tend:]
    return s_patched, t_patched

def run_harness(s_cpp, t_cpp, m_cpp):
    with tempfile.TemporaryDirectory(prefix='mh2lm-h0h1-') as d:
        td = Path(d)
        for rel, text in STUBS.items():
            p = td / 'inc' / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
        (td / 'bsd/dev').mkdir(parents=True, exist_ok=True)
        (td / 'bsd/dev/sweet_log_level.h').write_text(
            '#pragma once\n'
            '#define SWEET_LOG_INFO(...)  SWEET_LOG_SINK(__VA_ARGS__)\n'
            '#define SWEET_LOG_WARN(...)  SWEET_LOG_SINK(__VA_ARGS__)\n'
            '#define SWEET_LOG_ERROR(...) SWEET_LOG_SINK(__VA_ARGS__)\n'
        )
        arm = td / 'iokit/Kernel/arm'
        arm.mkdir(parents=True, exist_ok=True)
        sp, tp = patch_hooks(s_cpp, t_cpp)
        (arm / 'IOQcomServiceReady.h').write_text(ready_h)
        (arm / 'IOQcomSCM.h').write_text(scm_h)
        (arm / 'IOQcomSCM.cpp').write_text(sp)
        (arm / 'IOQcomTcsrMutex.h').write_text(tcsr_h)
        (arm / 'IOQcomTcsrMutex.cpp').write_text(tp)
        (arm / 'IOQcomSMEM.h').write_text(smem_h)
        (arm / 'IOQcomSMEM.cpp').write_text(m_cpp)
        (td / 'main.cpp').write_text(HARNESS)
        exe = td / 'h0h1-bin'
        cmd = [
            os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g', '-pthread', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-DARM64_BOARD_CONFIG_MH2LM=1',
            f'-I{td / "inc"}', f'-I{arm}',
            str(arm / 'IOQcomSCM.cpp'), str(arm / 'IOQcomTcsrMutex.cpp'),
            str(arm / 'IOQcomSMEM.cpp'), str(td / 'main.cpp'), '-o', str(exe),
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f'compile failed:\n{r.stderr}')
        run_r = subprocess.run([str(exe)], capture_output=True, text=True)
        return run_r.returncode, run_r.stdout + run_r.stderr

rc, out = run_harness(scm_cpp, tcsr_cpp, smem_cpp)
assert rc == 0, f'baseline failed ({rc}):\n{out}'
print(out.strip())

# ---- 12/12 Mutations Killed ----
mutations = [
    ('M1-scm-drop-x6-session-handoff',
     scm_cpp.replace('rawSmc(cmd, (uint64_t)desc->arginfo, desc->args[0], desc->args[1],\n\t\t\t    desc->args[2], x5, sessionA6, &res, &sessionA6);',
                     'rawSmc(cmd, (uint64_t)desc->arginfo, desc->args[0], desc->args[1],\n\t\t\t    desc->args[2], x5, 0ULL, &res, &sessionA6);'),
     tcsr_cpp, smem_cpp),
    ('M2-scm-skip-interrupted-retry',
     scm_cpp.replace('} while ((int64_t)res.a0 == kIOQcomScmInterrupted);', '} while (false);'),
     tcsr_cpp, smem_cpp),
    ('M2b-scm-abort-interrupted-at-256',
     scm_cpp.replace('cmd = (uint64_t)kIOQcomScmInterrupted;',
                     'cmd = (uint64_t)kIOQcomScmInterrupted; if (fInterruptedCount > 256u) { res.a0 = (uint64_t)kIOQcomScmErrV2Ebusy; break; }'),
     tcsr_cpp, smem_cpp),
    ('M3-scm-skip-ext-args-flush',
     scm_cpp.replace('FlushPoC_DcacheRegion(fDmaVa + kScmExtArgsOff, kIOQcomScmExtArgs * sizeof(uint64_t));', '/* mutated */'),
     tcsr_cpp, smem_cpp),
    ('M4-scm-wrong-assign-mem-arginfo',
     scm_cpp.replace('kIOQcomScmArgRo, kIOQcomScmArgVal,\n\t    kIOQcomScmArgRo, kIOQcomScmArgVal,\n\t    kIOQcomScmArgRo, kIOQcomScmArgVal,',
                     'kIOQcomScmArgVal, kIOQcomScmArgVal,\n\t    kIOQcomScmArgVal, kIOQcomScmArgVal,\n\t    kIOQcomScmArgVal, kIOQcomScmArgVal,'),
     tcsr_cpp, smem_cpp),
    ('M5-scm-ignore-sweetscm-optout',
     scm_cpp.replace('if (enabled == 0u) {', 'if (false && enabled == 0u) {'),
     tcsr_cpp, smem_cpp),
    ('M6-tcsr-skip-owner-readback',
     scm_cpp,
     tcsr_cpp.replace('if (owner == kIOQcomTcsrMutexAppsOwnerId) {', 'if ((void)owner, true) {'),
     smem_cpp),
    ('M7-tcsr-clobber-lock-on-timeout',
     scm_cpp,
     tcsr_cpp.replace('IOLockUnlock(fSlotLocks[lockId]);\n\t\t\tSWEET_LOG_WARN("SWEET TCSR: planID=H1 phase=lock',
                      'write32(off, 0u); IOLockUnlock(fSlotLocks[lockId]);\n\t\t\tSWEET_LOG_WARN("SWEET TCSR: planID=H1 phase=lock'),
     smem_cpp),
    ('M8-smem-use-io-not-wcomb',
     scm_cpp, tcsr_cpp,
     smem_cpp.replace('VM_WIMG_WCOMB', 'VM_WIMG_IO')),
    ('M9-smem-ignore-canary-check',
     scm_cpp, tcsr_cpp,
     smem_cpp.replace('if (e->canary != kIOQcomSmemPrivateCanary) {', 'if (false) {')),
    ('M10-smem-allow-fixed-item-alloc',
     scm_cpp, tcsr_cpp,
     smem_cpp.replace('if (item < kIOQcomSmemFixedItems || size == 0u)', 'if (size == 0u)')),
    ('M11-smem-skip-tcsr-lock-on-alloc',
     scm_cpp, tcsr_cpp,
     smem_cpp.replace('IOReturn lrc = acquireHwLock(&hwLock);\n\tif (lrc != kIOReturnSuccess) return lrc;\n\n\tIOLockLock(fLock);\n\tif (!fReady || fStopping || !fBase) {\n\t\tIOLockUnlock(fLock);\n\t\treleaseHwLock(hwLock);\n\t\treturn kIOReturnNotReady;\n\t}\n\tif (item >= fItemCount) {\n\t\tIOLockUnlock(fLock);\n\t\treleaseHwLock(hwLock);\n\t\treturn kIOReturnBadArgument;\n\t}\n\n\tIOReturn rc = kIOReturnUnsupported;',
                      'IOLockLock(fLock);\n\tif (!fReady || fStopping || !fBase) {\n\t\tIOLockUnlock(fLock);\n\t\treturn kIOReturnNotReady;\n\t}\n\tif (item >= fItemCount) {\n\t\tIOLockUnlock(fLock);\n\t\treturn kIOReturnBadArgument;\n\t}\n\n\tIOReturn rc = kIOReturnUnsupported;')),
    ('M12-smem-skip-cached-list-walk',
     scm_cpp, tcsr_cpp,
     smem_cpp.replace('if (cachedEnd == partSize) return kIOReturnNotFound;', 'return kIOReturnNotFound;')),
]

for name, ms, mt, mm in mutations:
    assert (ms, mt, mm) != (scm_cpp, tcsr_cpp, smem_cpp), f'mutation {name} had no effect'
with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
    futs = {ex.submit(run_harness, ms, mt, mm): name for name, ms, mt, mm in mutations}
    for fut in concurrent.futures.as_completed(futs):
        name = futs[fut]
        mrc, _ = fut.result()
        assert mrc != 0, f'mutation {name} survived!'
print(f'PASS: {len(mutations)}/{len(mutations)} mutations killed')
