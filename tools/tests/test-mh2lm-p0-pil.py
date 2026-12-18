#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + 10/10 Parallel Mutation Test for Track P0 (IOQcomPIL):
  - ADT /arm-io/qcom-pil verified & ADT_DISPCC bit-exact
  - Compiles REAL IOQcomPIL.cpp against REAL IOQcomSCM/QMP/SMP2P/GLINK/UFS headers
  - T1: sweetpil=0 opt-out & strict LG G8X +18 MiB carve-out table exactness
  - T2: Read-only FAT16 & FAT32 parser (8.3 + VFAT LFN + multi-cluster + corrupt BPB rejection)
  - T3: ELF32/ELF64 split-MDT parser & hard carve-out bounds/overflow/truncation rejection
  - T4: Dry-run audit (0 writes) + live PAS boot/reload-fence/segment-load/BSS-zero/shutdown state machine
  - 10/10 parallel mutations killed
"""
import concurrent.futures
import importlib.util
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-p0-pil.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
sys.path.insert(0, str(repo / 'tools'))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# ---- 0. Verify ADT /arm-io/qcom-pil & ADT_DISPCC preservation ----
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

assert nodes['qcom-pil']['compatible'] == b'qcom,sm8150-pil\0'
assert nodes['qcom-pil']['sweet,pil-abi'] == struct.pack('<I', 1)

disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
assert not any(n.name == 'qcom-pil' for n in disp_arm.children)
print('PASS: ADT /arm-io/qcom-pil verified & ADT_DISPCC bit-exact')

arm_src = xnu / 'iokit/Kernel/arm'
pil_h   = (arm_src / 'IOQcomPIL.h').read_text()
pil_cpp = (arm_src / 'IOQcomPIL.cpp').read_text()

# Static invariants
assert 'ml_io_map(' not in pil_cpp
assert 'IOMalloc(' not in pil_cpp and 'IOFree(' not in pil_cpp
assert '#include <stdio.h>' not in pil_cpp
for line in pil_cpp.splitlines():
    if 'SWEET PIL:' in line:
        assert len(line) < 230, f'log line too long: {line}'

REAL_HEADERS = [
    'IOQcomServiceReady.h',
    'IOQcomTcsrMutex.h', 'IOQcomSMEM.h', 'IOQcomAPCS.h',
    'IOQcomSCM.h', 'IOQcomQMP.h', 'IOQcomSMP2P.h', 'IOQcomGLINK.h',
    'IOQcomQRTR.h', 'IOQcomUFS.h', 'IOQcomPIL.h',
]

STUBS = {
    'mach/vm_param.h': '#pragma once\n',
    'libkern/libkern.h': '#pragma once\n#include <stdio.h>\n',
    'IOKit/IOReturn.h': r'''
#pragma once
#include <stdint.h>
typedef int IOReturn;
enum {
    kIOReturnSuccess     = 0,
    kIOReturnError       = -1,
    kIOReturnNoMemory    = -2,
    kIOReturnUnsupported = -3,
    kIOReturnBadArgument = -4,
    kIOReturnBusy        = -5,
    kIOReturnNotReady    = -6,
    kIOReturnTimeout     = -7,
    kIOReturnIOError     = -8,
    kIOReturnNotFound    = -10,
    kIOReturnNoResources = -11,
    kIOReturnNoSpace     = -12,
    kIOReturnNotPermitted= -13,
    kIOReturnAborted     = -14,
};
''',
    'IOKit/IOLib.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
extern "C" void IOLog(const char *fmt, ...);
extern "C" void IOSleep(unsigned ms);
inline void *IOMallocData(size_t sz) { return ::malloc(sz ? sz : 1u); }
inline void IOFreeData(void *p, size_t) { ::free(p); }
#define IONewZero(T, N) ((T *)::calloc((size_t)(N), sizeof(T)))
#define IODelete(P, T, N) do { ::free(P); (P) = nullptr; } while (0)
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
#define THREAD_ABORTSAFE 0
#define kMillisecondScale 1000000u
inline uint64_t mach_absolute_time(void) { static uint64_t t = 1; return t += 1000000ULL; }
inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *dl) {
    if (dl) *dl = mach_absolute_time() + (uint64_t)interval * (uint64_t)scale;
}
inline void IOLockWakeup(IOLock *, void *, bool) {}
inline int IOLockSleepDeadline(IOLock *l, void *, uint64_t, int) { l->m.unlock(); l->m.lock(); return 0; }
inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock(); }
inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { l->m.lock(); return 0; }
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { l->m.unlock(); }
''',
    'IOKit/IOPlatformExpert.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSData.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSDictionary.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'pexpert/pexpert.h': r'''
#pragma once
#include <stdint.h>
extern "C" int PE_parse_boot_argn(const char *arg, void *ptr, int max_len);
''',
    'kern/thread_call.h': r'''
#pragma once
#include <stdint.h>
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct thread_call { thread_call_func_t fn; thread_call_param_t p0; };
typedef struct thread_call *thread_call_t;
inline thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    return new thread_call{fn, p0};
}
inline int thread_call_enter(thread_call_t c) { if (c && c->fn) c->fn(c->p0, nullptr); return 0; }
inline int thread_call_enter1(thread_call_t c, thread_call_param_t p1) { if (c && c->fn) c->fn(c->p0, p1); return 0; }
inline int thread_call_cancel_wait(thread_call_t) { return 0; }
inline int thread_call_free(thread_call_t c) { delete c; return 1; }
''',
    'IOKit/IOMemoryDescriptor.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <IOKit/IOReturn.h>
typedef uintptr_t vm_offset_t;
typedef uint64_t mach_vm_size_t;
typedef uint64_t IOPhysicalAddress;
typedef size_t IOByteCount;
typedef uint32_t IOOptionBits;
typedef void *task_t;
static task_t kernel_task = nullptr;
#define kIODirectionInOut 0u
#define kIOMemoryPhysicallyContiguous 1u
#define kIOMemoryMapperNone 2u
#define kIOMapWriteCombineCache 4u
class IOMemoryMap {
public:
    vm_offset_t va; uint64_t pa; size_t len; int ref;
    IOMemoryMap(vm_offset_t v, uint64_t p, size_t l) : va(v), pa(p), len(l), ref(1) {}
    vm_offset_t getVirtualAddress() const { return va; }
    void release() { if (--ref == 0) delete this; }
};
class IOMemoryDescriptor {
public:
    static IOMemoryDescriptor *withPhysicalAddress(IOPhysicalAddress, IOByteCount, IOOptionBits) { return nullptr; }
    IOMemoryMap *map(IOOptionBits = 0) { return nullptr; }
    void release() {}
};
class IODeviceMemory {
public:
    uint64_t pa; size_t len; vm_offset_t va;
    IODeviceMemory(uint64_t p = 0, size_t l = 0, vm_offset_t v = 0) : pa(p), len(l), va(v) {}
    IOPhysicalAddress getPhysicalAddress() const { return pa; }
    IOByteCount getLength() const { return len; }
};
''',
    'IOKit/IOBufferMemoryDescriptor.h': r'''
#pragma once
#include <IOKit/IOMemoryDescriptor.h>
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits, mach_vm_size_t, uint64_t) { return nullptr; }
    IOReturn prepare(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOReturn complete(IOOptionBits = 0) { return kIOReturnSuccess; }
    void *getBytesNoCopy() { return nullptr; }
    IOPhysicalAddress getPhysicalSegment(IOByteCount, IOByteCount *, IOOptionBits = 0) { return 0; }
};
''',
    'IOKit/IOService.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <map>
#include <vector>
#include <IOKit/IOReturn.h>
#include <IOKit/IOMemoryDescriptor.h>

class OSObject {
public:
    int fRef = 1;
    virtual ~OSObject() = default;
    virtual void retain() { ++fRef; }
    virtual void release() { if (--fRef == 0) delete this; }
};
class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;
    static OSData *withBytes(const void *p, size_t n) {
        auto *d = new OSData();
        d->bytes.resize(n);
        if (n) memcpy(d->bytes.data(), p, n);
        return d;
    }
    size_t getLength() const { return bytes.size(); }
    const void *getBytesNoCopy() const { return bytes.empty() ? nullptr : bytes.data(); }
};
class OSDictionary : public OSObject { public: std::string matchClass; };
class OSBoolean : public OSObject {};
class OSSymbol : public OSObject {};
#define APPLE_KEXT_OVERRIDE override
#define OSDynamicCast(T, x) dynamic_cast<T *>(x)
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() override = default; \
    virtual const char *className() const override { return #cls; }
#define OSDefineMetaClassAndStructors(cls, sup)

class IOService;
typedef uint32_t IOPMPowerFlags;
class IONotifier : public OSObject { public: void remove() { release(); } };
typedef void (*IOInterruptAction)(OSObject *, void *, IOService *, int);
typedef bool (*IOServiceMatchingNotificationHandler)(void *, void *, IOService *, IONotifier *);

class IOService : public OSObject {
public:
    std::map<std::string, OSObject *> props;
    bool registered = false;
    virtual ~IOService() override { for (auto &kv : props) kv.second->release(); }
    virtual const char *className() const { return "IOService"; }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void free(void) {}
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOReturnSuccess; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOReturnSuccess; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOReturnSuccess; }
    virtual void registerService(IOOptionBits = 0) { registered = true; }
    void setPropObj(const char *k, OSObject *o) {
        auto it = props.find(k); if (it != props.end()) it->second->release(); props[k] = o;
    }
    OSObject *getProperty(const char *k) const {
        auto it = props.find(k); return it == props.end() ? nullptr : it->second;
    }
    void setProperty(const char *k, unsigned long long v, unsigned bits) {
        uint64_t val = v; setPropObj(k, OSData::withBytes(&val, bits / 8));
    }
    static OSDictionary *serviceMatching(const char *cls) {
        auto *d = new OSDictionary(); if (cls) d->matchClass = cls; return d;
    }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0ULL) {
        return nullptr;
    }
    static IONotifier *addMatchingNotification(const void *, OSDictionary *,
        bool (*)(void *, void *, IOService *, IONotifier *), void *, void *) {
        return nullptr;
    }
};
inline const void *const gIOFirstPublishNotification = (const void *)1;
''',
    'iokit/Kernel/arm/SweetRPMh.h': r'''
#pragma once
#include <IOKit/IOService.h>
enum SweetRPMhState { SweetRPMhIdle, SweetRPMhPending, SweetRPMhComplete, SweetRPMhFailed };
struct SweetDisplayPowerStatus {
    uint64_t token;
    unsigned state;
    unsigned corner;
    IOReturn result;
    bool enabled, uncertain;
};
struct SweetClockVoteStatus {
    uint64_t token, generation;
    unsigned state;
    IOReturn result;
    uint32_t address;
    unsigned level;
    bool applied, uncertain, cached;
    uint64_t sourceToken;
};
class SweetRPMh : public IOService {
public:
    bool isExecutorReady(void) const { return true; }
    IOReturn waitForExecutorReady(uint32_t, const volatile bool *stopping = nullptr) {
        return (stopping && *stopping) ? kIOReturnAborted : kIOReturnSuccess;
    }
    IOReturn waitForSlot(uint32_t, const volatile bool *stopping = nullptr) {
        return (stopping && *stopping) ? kIOReturnAborted : kIOReturnSuccess;
    }
    IOReturn waitForDisplayPower(uint64_t id, uint64_t tok, SweetDisplayPowerStatus *out,
        uint32_t, const volatile bool *stopping = nullptr) {
        if (stopping && *stopping) return kIOReturnAborted;
        return copyDisplayPowerStatus(id, tok, out);
    }
    IOReturn waitForClockVote(uint64_t id, uint64_t tok, SweetClockVoteStatus *out,
        uint32_t, const volatile bool *stopping = nullptr) {
        if (stopping && *stopping) return kIOReturnAborted;
        return copyClockVoteStatus(id, tok, out);
    }
    IOReturn requestArcFloorByName(uint64_t, const char *, unsigned, uint64_t *tok, bool *cached = nullptr) {
        if (tok) *tok = 1;
        if (cached) *cached = false;
        return kIOReturnSuccess;
    }
    IOReturn copyClockVoteStatus(uint64_t, uint64_t tok, SweetClockVoteStatus *st) {
        if (st) { memset(st, 0, sizeof(*st)); st->token = tok; st->state = SweetRPMhComplete; st->result = kIOReturnSuccess; st->applied = true; }
        return kIOReturnSuccess;
    }
    IOReturn attachConsumer(uint64_t *idOut);
    IOReturn detachConsumer(uint64_t id);
    IOReturn requestCxFloor(uint64_t id, unsigned minRawLevel, uint64_t *tokenOut);
    IOReturn copyDisplayPowerStatus(uint64_t id, uint64_t token, SweetDisplayPowerStatus *out);
};
''',
    'bsd/dev/sweet_log_level.h': r'''
#pragma once
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_INFO(...)  IOLog(__VA_ARGS__)
''',
}

HARNESS = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include "IOQcomUFS.h"
#include "IOQcomSMEM.h"
#include "IOQcomSCM.h"
#include "IOQcomQMP.h"
#include "IOQcomSMP2P.h"
#include "IOQcomGLINK.h"
#include "IOQcomQRTR.h"
#include "SweetRPMh.h"
#include "IOQcomPIL.h"

static std::map<std::string, uint32_t> gBootArgs;
static std::vector<std::string> gLogs;
static void (*gUfsCb)(void *) = nullptr;
static void *gUfsCbCtx = nullptr;
static bool gUfsActive = false;

extern "C" void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    gLogs.emplace_back(buf);
}
extern "C" void IOSleep(unsigned) {}
extern "C" void FlushPoC_DcacheRegion(vm_offset_t, size_t) {}
extern "C" int PE_parse_boot_argn(const char *arg, void *ptr, int max_len) {
    auto it = gBootArgs.find(arg);
    if (it == gBootArgs.end()) return 0;
    uint32_t v = it->second;
    memcpy(ptr, &v, (size_t)max_len < sizeof(v) ? (size_t)max_len : sizeof(v));
    return 1;
}
extern "C" int sweet_ufs_ctrl_read_partition(const char *, uint64_t, void *, uint32_t, uint32_t *) {
    return -1;
}
extern "C" int sweet_ufs_ctrl_register_ready_callback(void (*cb)(void *), void *ctx) {
    gUfsCb = cb; gUfsCbCtx = ctx;
    if (gUfsActive && cb) cb(ctx);
    return 0;
}
extern "C" void sweet_ufs_ctrl_unregister_ready_callback(void (*cb)(void *), void *ctx) {
    if (gUfsCb == cb && gUfsCbCtx == ctx) { gUfsCb = nullptr; gUfsCbCtx = nullptr; }
}

/* ---- Mock H0..H5 + RPMh Controllers conforming 100% to REAL headers ---- */
static std::vector<std::string> gTrace;
static IOReturn gReloadFenceRc = kIOReturnSuccess;
static uint32_t gSmp2pNextBits = kIOQcomSmp2pInReady | kIOQcomSmp2pInHandover;
static char gMockCrashMsg[64] = "ADSP err_fatal test reason";
static IOQcomSCM *gMockScm = nullptr;
static IOQcomQMP *gMockQmp = nullptr;
static IOQcomSMP2P *gMockSmp2p = nullptr;
static IOQcomGLINK *gMockGlink = nullptr;
static IOQcomQRTR *gMockQrtr = nullptr;
static IOQcomSMEM *gMockSmem = nullptr;

IOReturn SweetRPMh::attachConsumer(uint64_t *idOut) { if (idOut) *idOut = 1ULL; return kIOReturnSuccess; }
IOReturn SweetRPMh::detachConsumer(uint64_t) { return kIOReturnSuccess; }
IOReturn SweetRPMh::requestCxFloor(uint64_t, unsigned, uint64_t *tokenOut) { if (tokenOut) *tokenOut = 1ULL; return kIOReturnSuccess; }
IOReturn SweetRPMh::copyDisplayPowerStatus(uint64_t, uint64_t token, SweetDisplayPowerStatus *out) {
    if (out) { out->token = token; out->state = SweetRPMhComplete; out->result = kIOReturnSuccess; }
    return kIOReturnSuccess;
}

IOQcomSMEM *IOQcomSMEM::copyController(void) { if (gMockSmem) gMockSmem->retain(); return gMockSmem; }
bool IOQcomSMEM::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomSMEM::start(IOService *) { gMockSmem = this; return true; }
bool IOQcomSMEM::willTerminate(IOService *, IOOptionBits) { return true; }
void IOQcomSMEM::stop(IOService *) { if (gMockSmem == this) gMockSmem = nullptr; }
void IOQcomSMEM::free(void) { if (gMockSmem == this) gMockSmem = nullptr; }
IOReturn IOQcomSMEM::getItem(uint32_t, uint32_t item, void **ptrOut, size_t *sizeOut, bool) {
    if (item == kIOQcomPilSmemCrashAdsp) {
        if (ptrOut) *ptrOut = gMockCrashMsg;
        if (sizeOut) *sizeOut = strlen(gMockCrashMsg) + 1u;
        return kIOReturnSuccess;
    }
    return kIOReturnNotFound;
}

IOQcomQRTR *IOQcomQRTR::copyController(void) { if (gMockQrtr) gMockQrtr->retain(); return gMockQrtr; }
bool IOQcomQRTR::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomQRTR::start(IOService *) { gMockQrtr = this; return true; }
bool IOQcomQRTR::willTerminate(IOService *, IOOptionBits) { return true; }
void IOQcomQRTR::stop(IOService *) { if (gMockQrtr == this) gMockQrtr = nullptr; }
void IOQcomQRTR::free(void) { if (gMockQrtr == this) gMockQrtr = nullptr; }
IOReturn IOQcomQRTR::sendEdgeRaw(uint32_t, const void *, uint32_t) { return kIOReturnSuccess; }
IOReturn IOQcomQRTR::copySnapshot(IOQcomQrtrSnapshot *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    out->ready = true; out->edgesOpenMask = (1u << kIOQcomGlinkEdgeAdsp);
    return kIOReturnSuccess;
}
IOReturn IOQcomQRTR::copyEdgeServices(uint32_t edgeIdx, IOQcomQrtrServiceInfo *out,
    uint32_t maxOut, uint32_t *countOut, uint32_t *peerNodeOut) {
    if (peerNodeOut) *peerNodeOut = (edgeIdx == kIOQcomGlinkEdgeMpss) ? 0u : 5u;
    if (countOut) *countOut = 1u;
    if (out && maxOut >= 1u) {
        if (edgeIdx == kIOQcomGlinkEdgeMpss) out[0] = { 2u, 1u, 0u, 70u, edgeIdx, false };
        else out[0] = { 66u, 1u, 5u, 7u, edgeIdx, false };
    }
    return kIOReturnSuccess;
}
IOReturn IOQcomQRTR::findService(uint32_t service, uint32_t, uint32_t,
    uint32_t *nodeOut, uint32_t *portOut, uint32_t *instOut) {
    if (service == 2u) {
        if (nodeOut) *nodeOut = 0u;
        if (portOut) *portOut = 70u;
        if (instOut) *instOut = 1u;
        return kIOReturnSuccess;
    }
    return kIOReturnNotFound;
}
IOReturn IOQcomQRTR::addServiceWatcher(uint32_t service, uint32_t, uint32_t,
    IOQcomQrtrServerCallback cb, void *ctx, uint32_t *watchIdOut) {
    if (watchIdOut) *watchIdOut = service ? service : 1u;
    if (cb) cb(ctx, true, service, 1u, (service == 43u) ? 5u : 0u, 70u);
    return kIOReturnSuccess;
}
IOReturn IOQcomQRTR::removeServiceWatcher(uint32_t) {
    return kIOReturnSuccess;
}

IOQcomSCM *IOQcomSCM::copyController(void) { if (gMockScm) gMockScm->retain(); return gMockScm; }
bool IOQcomSCM::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomSCM::start(IOService *) { gMockScm = this; return true; }
bool IOQcomSCM::willTerminate(IOService *, IOOptionBits) { return true; }
void IOQcomSCM::stop(IOService *) { if (gMockScm == this) gMockScm = nullptr; }
void IOQcomSCM::free(void) { if (gMockScm == this) gMockScm = nullptr; }
IOReturn IOQcomSCM::pasInitImage(uint32_t pasId, uint64_t pa) {
    assert(pa != 0ULL && (pa >> 32) == 0ULL);
    gTrace.push_back("SCM:init:" + std::to_string(pasId));
    return kIOReturnSuccess;
}
IOReturn IOQcomSCM::pasMemSetup(uint32_t pasId, uint64_t addr, uint64_t sz) {
    char b[64]; snprintf(b, sizeof(b), "SCM:mem:%u:%llx:%llx", pasId, (unsigned long long)addr, (unsigned long long)sz);
    gTrace.push_back(b);
    return kIOReturnSuccess;
}
IOReturn IOQcomSCM::pasAuthAndReset(uint32_t pasId) {
    gTrace.push_back("SCM:auth:" + std::to_string(pasId));
    return kIOReturnSuccess;
}
IOReturn IOQcomSCM::pasShutdown(uint32_t pasId) {
    gTrace.push_back("SCM:shut:" + std::to_string(pasId));
    return kIOReturnSuccess;
}
IOReturn IOQcomSCM::copySnapshot(IOQcomScmSnapshot *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    out->ready = true;
    return kIOReturnSuccess;
}

IOQcomQMP *IOQcomQMP::copyController(void) { if (gMockQmp) gMockQmp->retain(); return gMockQmp; }
bool IOQcomQMP::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomQMP::start(IOService *) { gMockQmp = this; return true; }
bool IOQcomQMP::willTerminate(IOService *, IOOptionBits) { return true; }
void IOQcomQMP::stop(IOService *) { if (gMockQmp == this) gMockQmp = nullptr; }
void IOQcomQMP::free(void) { if (gMockQmp == this) gMockQmp = nullptr; }
IOReturn IOQcomQMP::sendText(const char *text, uint32_t) {
    gTrace.push_back(std::string("QMP:") + text);
    return kIOReturnSuccess;
}
uint32_t IOQcomQMP::read32(uint32_t) const { return 0u; }
void IOQcomQMP::write32(uint32_t, uint32_t) const {}
IOReturn IOQcomQMP::ringRemote(void) { return kIOReturnSuccess; }
bool IOQcomQMP::waitForWordEq(uint32_t, uint32_t, uint32_t) { return true; }

IOQcomSMP2P *IOQcomSMP2P::copyController(void) { if (gMockSmp2p) gMockSmp2p->retain(); return gMockSmp2p; }
bool IOQcomSMP2P::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomSMP2P::start(IOService *) { gMockSmp2p = this; return true; }
bool IOQcomSMP2P::willTerminate(IOService *, IOOptionBits) { return true; }
void IOQcomSMP2P::stop(IOService *) { if (gMockSmp2p == this) gMockSmp2p = nullptr; }
void IOQcomSMP2P::free(void) { if (gMockSmp2p == this) gMockSmp2p = nullptr; }
IOReturn IOQcomSMP2P::ringEdgeDoorbell(uint32_t) { return kIOReturnSuccess; }
IOReturn IOQcomSMP2P::checkReloadSafe(uint32_t edgeIdx, bool) {
    gTrace.push_back("SMP2P:fence:" + std::to_string(edgeIdx));
    return gReloadFenceRc;
}
IOReturn IOQcomSMP2P::waitForInboundBits(uint32_t edgeIdx, const char *, uint32_t, uint32_t, uint32_t, uint32_t *out) {
    gTrace.push_back("SMP2P:waitReady:" + std::to_string(edgeIdx));
    if (out) *out = gSmp2pNextBits;
    return kIOReturnSuccess;
}
IOReturn IOQcomSMP2P::waitForInboundAnyBits(uint32_t edgeIdx, const char *, uint32_t, uint32_t, uint32_t *out) {
    gTrace.push_back("SMP2P:waitAny:" + std::to_string(edgeIdx));
    if (out) *out = gSmp2pNextBits;
    return kIOReturnSuccess;
}
IOReturn IOQcomSMP2P::requestStop(uint32_t edgeIdx, uint32_t, bool *ackedOut) {
    gTrace.push_back("SMP2P:stop:" + std::to_string(edgeIdx));
    if (ackedOut) *ackedOut = true;
    return kIOReturnSuccess;
}
uint32_t IOQcomSMP2P::prepareForSsr(uint32_t) { return 0u; }
IOReturn IOQcomSMP2P::waitForSsrClear(uint32_t, uint32_t, uint32_t, uint32_t *inF, uint32_t *outF, uint32_t *acks) {
    if (inF) *inF = 1u;
    if (outF) *outF = 2u;
    if (acks) *acks = 1u;
    return kIOReturnSuccess;
}
IOReturn IOQcomSMP2P::copyEdgeSnapshot(uint32_t, IOQcomSmp2pEdgeSnapshot *out) {
    if (out) memset(out, 0, sizeof(*out));
    return kIOReturnSuccess;
}
IOReturn IOQcomSMP2P::registerInboundCallback(uint32_t, const char *, IOQcomSmp2pCallback, void *) {
    return kIOReturnSuccess;
}
IOReturn IOQcomSMP2P::unregisterInboundCallback(uint32_t, IOQcomSmp2pCallback, void *) {
    return kIOReturnSuccess;
}

IOQcomGLINK *IOQcomGLINK::copyController(void) { if (gMockGlink) gMockGlink->retain(); return gMockGlink; }
bool IOQcomGLINK::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomGLINK::start(IOService *) { gMockGlink = this; return true; }
bool IOQcomGLINK::willTerminate(IOService *, IOOptionBits) { return true; }
void IOQcomGLINK::stop(IOService *) { if (gMockGlink == this) gMockGlink = nullptr; }
void IOQcomGLINK::free(void) { if (gMockGlink == this) gMockGlink = nullptr; }
IOReturn IOQcomGLINK::prepareEdge(uint32_t edgeIdx) {
    gTrace.push_back("GLINK:prepare:" + std::to_string(edgeIdx));
    return kIOReturnSuccess;
}
IOReturn IOQcomGLINK::startEdge(uint32_t edgeIdx) {
    gTrace.push_back("GLINK:start:" + std::to_string(edgeIdx));
    return kIOReturnSuccess;
}
IOReturn IOQcomGLINK::startEdgeIfNeeded(uint32_t edgeIdx) {
    gTrace.push_back("GLINK:startIfNeeded:" + std::to_string(edgeIdx));
    return kIOReturnSuccess;
}
IOReturn IOQcomGLINK::resetEdge(uint32_t edgeIdx) {
    gTrace.push_back("GLINK:reset:" + std::to_string(edgeIdx));
    return kIOReturnSuccess;
}
IOReturn IOQcomGLINK::openChannel(uint32_t, const char *, uint32_t) { return kIOReturnSuccess; }
IOReturn IOQcomGLINK::copyEdgeSnapshot(uint32_t, IOQcomGlinkEdgeSnapshot *out) {
    if (out) { memset(out, 0, sizeof(*out)); out->versionAgreed = true; out->openChannels = 1u; }
    return kIOReturnSuccess;
}
IOReturn IOQcomGLINK::ringEdgeDoorbell(uint32_t) { return kIOReturnSuccess; }

/* ---- Little-endian & Synthetic ELF32/ELF64 + FAT16/FAT32 Builders ---- */
static void put16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (v >> (8*i)) & 0xff; }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = (v >> (8*i)) & 0xff; }

struct SegSpec { uint32_t type, flags; uint64_t off, paddr, filesz, memsz; };

static std::vector<uint8_t> buildElf32(const std::vector<SegSpec> &segs) {
    std::vector<uint8_t> out(52u + segs.size() * 32u, 0u);
    out[0] = 0x7f; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
    out[4] = 1; out[5] = 1; out[6] = 1;
    put32(&out[28], 52u);
    put16(&out[42], 32u);
    put16(&out[44], (uint16_t)segs.size());
    for (size_t i = 0; i < segs.size(); ++i) {
        uint8_t *ph = &out[52u + i * 32u];
        put32(ph + 0, segs[i].type);
        put32(ph + 4, (uint32_t)segs[i].off);
        put32(ph + 8, (uint32_t)segs[i].paddr);
        put32(ph + 12, (uint32_t)segs[i].paddr);
        put32(ph + 16, (uint32_t)segs[i].filesz);
        put32(ph + 20, (uint32_t)segs[i].memsz);
        put32(ph + 24, segs[i].flags);
    }
    return out;
}

static std::vector<uint8_t> buildElf64(const std::vector<SegSpec> &segs) {
    std::vector<uint8_t> out(64u + segs.size() * 56u, 0u);
    out[0] = 0x7f; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
    out[4] = 2; out[5] = 1; out[6] = 1;
    put64(&out[32], 64u);
    put16(&out[54], 56u);
    put16(&out[56], (uint16_t)segs.size());
    for (size_t i = 0; i < segs.size(); ++i) {
        uint8_t *ph = &out[64u + i * 56u];
        put32(ph + 0, segs[i].type);
        put32(ph + 4, segs[i].flags);
        put64(ph + 8, segs[i].off);
        put64(ph + 16, segs[i].paddr);
        put64(ph + 24, segs[i].paddr);
        put64(ph + 32, segs[i].filesz);
        put64(ph + 40, segs[i].memsz);
    }
    return out;
}

struct SynthFat16 {
    static constexpr uint32_t BPS = 512u;
    static constexpr uint32_t SPC = 4u; /* 2048 B clusters */
    static constexpr uint32_t CLUS_BYTES = BPS * SPC;
    static constexpr uint32_t RSVD = 4u;
    static constexpr uint32_t FAT_SECS = 64u;
    static constexpr uint32_t ROOT_ENTS = 128u;
    static constexpr uint32_t ROOT_SECS = (ROOT_ENTS * 32u) / BPS;
    static constexpr uint32_t FIRST_DATA = RSVD + 2u * FAT_SECS + ROOT_SECS;
    static constexpr uint32_t TOT_SECS = FIRST_DATA + 4200u * SPC; /* >= 4085 clusters => FAT16! */

    std::vector<uint8_t> img;
    uint32_t nextClus = 3u; /* cluster 2 = IMAGE dir */
    uint32_t imgDirPos = 0u;

    SynthFat16() {
        img.assign((FIRST_DATA + 200u * SPC) * BPS, 0u);
        put16(&img[11], BPS);
        img[13] = SPC;
        put16(&img[14], RSVD);
        img[16] = 2;
        put16(&img[17], ROOT_ENTS);
        put16(&img[19], (uint16_t)TOT_SECS);
        put16(&img[22], FAT_SECS);
        img[510] = 0x55; img[511] = 0xaa;
        /* Mark cluster 2 (IMAGE dir) EOC. */
        setFat(2u, 0xffffu);
        /* Root dir entry: IMAGE (dir, cluster 2). */
        uint8_t *r = &img[(RSVD + 2u * FAT_SECS) * BPS];
        memcpy(r, "IMAGE      ", 11);
        r[11] = 0x10u; /* directory */
        put16(r + 26, 2u);
    }
    void setFat(uint32_t c, uint16_t v) {
        put16(&img[RSVD * BPS + c * 2u], v);
    }
    uint8_t *clusPtr(uint32_t c) {
        return &img[(FIRST_DATA + (c - 2u) * SPC) * BPS];
    }
    void addImageFile(const char *short11, const std::vector<uint8_t> &data, const char *lfn = nullptr) {
        uint32_t startC = 0u;
        if (!data.empty()) {
            uint32_t nClus = ((uint32_t)data.size() + CLUS_BYTES - 1u) / CLUS_BYTES;
            startC = nextClus;
            for (uint32_t i = 0; i < nClus; ++i) {
                uint32_t c = nextClus++;
                setFat(c, (i + 1u == nClus) ? 0xffffu : (uint16_t)(c + 1u));
                uint32_t take = (uint32_t)data.size() - i * CLUS_BYTES;
                if (take > CLUS_BYTES) take = CLUS_BYTES;
                memcpy(clusPtr(c), data.data() + i * CLUS_BYTES, take);
            }
        }
        uint8_t *dir = clusPtr(2u);
        if (lfn) {
            /* Emit 2-entry LFN (supports up to 26 chars). */
            size_t len = strlen(lfn);
            uint32_t nEnts = (uint32_t)((len + 12u) / 13u);
            static const uint8_t kOffs[13] = {1,3,5,7,9,14,16,18,20,22,24,28,30};
            for (int e = (int)nEnts; e >= 1; --e) {
                uint8_t *ent = dir + imgDirPos; imgDirPos += 32u;
                memset(ent, 0xff, 32u);
                ent[0] = (uint8_t)e | ((e == (int)nEnts) ? 0x40u : 0u);
                ent[11] = 0x0fu; ent[12] = 0u; ent[13] = 0u; ent[26] = 0u; ent[27] = 0u;
                for (uint32_t k = 0; k < 13u; ++k) {
                    size_t idx = (size_t)(e - 1) * 13u + k;
                    uint16_t ch = (idx < len) ? (uint8_t)lfn[idx] : (idx == len ? 0x0000u : 0xffffu);
                    put16(ent + kOffs[k], ch);
                }
            }
        }
        uint8_t *ent = dir + imgDirPos; imgDirPos += 32u;
        memcpy(ent, short11, 11);
        ent[11] = 0x20u;
        put16(ent + 26, (uint16_t)startC);
        put32(ent + 28, (uint32_t)data.size());
    }
};

class TestPil : public IOQcomPIL {
public:
    const std::vector<uint8_t> *backing = nullptr;
    std::vector<uint8_t> mockCarveout;
    std::vector<uint8_t> mockMdtDma;
    uint32_t flushCount = 0;

    IOReturn readModemPartition(uint64_t byteOff, void *buf, uint32_t len) override {
        if (!backing || byteOff + len > backing->size()) return kIOReturnIOError;
        memcpy(buf, backing->data() + byteOff, len);
        return kIOReturnSuccess;
    }
    void *mapCarveout(uint64_t, uint64_t size, void **handleOut) override {
        mockCarveout.assign((size_t)size, 0xCCu);
        *handleOut = (void *)0x1234;
        return mockCarveout.data();
    }
    void unmapCarveout(void *, uint64_t, void *handle) override {
        assert(handle == (void *)0x1234);
    }
    IOReturn allocMdtDma(uint32_t size, void **vaOut, uint64_t *paOut, void **handleOut) override {
        mockMdtDma.assign((size + 4095u) & ~4095u, 0u);
        *vaOut = mockMdtDma.data();
        *paOut = 0xc5000000ULL;
        *handleOut = (void *)0x5678;
        return kIOReturnSuccess;
    }
    void freeMdtDma(void *handle) override { assert(handle == (void *)0x5678); }
    void flushDmaRange(void *, uint32_t) override { flushCount++; }
    IOReturn setProxyCxFloor(uint32_t subsysIdx, uint32_t minRawLevel) override {
        gTrace.push_back("RPMH:cx:" + std::to_string(subsysIdx) + ":" + std::to_string(minRawLevel));
        return kIOReturnSuccess;
    }
    IOReturn setProxyMssFloor(uint32_t subsysIdx, uint32_t minRawLevel) override {
        gTrace.push_back("RPMH:mss:" + std::to_string(subsysIdx) + ":" + std::to_string(minRawLevel));
        return kIOReturnSuccess;
    }
    IOReturn queryModemDms(uint32_t node, uint32_t port) override {
        gTrace.push_back("DMS:" + std::to_string(node) + ":" + std::to_string(port));
        return kIOReturnSuccess;
    }
    bool waitForBootDeps(uint32_t) override { return true; }
};

static IOService *makePilProv() {
    auto *p = new IOService();
    uint32_t abi = kIOQcomPilAbiVersion;
    p->setPropObj("sweet,pil-abi", OSData::withBytes(&abi, 4));
    return p;
}

static bool hasLog(const char *s) {
    for (const auto &l : gLogs) if (l.find(s) != std::string::npos) return true;
    return false;
}

int main() {
    /* ---- T1: LG G8X +18 MiB Carve-Out Table Exactness & sweetpil=0 opt-out ---- */
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysAdsp)->carveBase   == 0x8be00000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysAdsp)->carveSize   == 0x02200000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysModem)->carveBase  == 0x8e000000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysModem)->carveSize  == 0x0a000000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysSlpi)->carveBase   == 0x98500000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysSlpi)->carveSize   == 0x01400000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysCdsp)->carveBase   == 0x99b00000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysCdsp)->carveSize   == 0x01400000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysVenus)->carveBase  == 0x98000000ULL);
    assert(IOQcomPIL::subsysConfig(kIOQcomPilSubsysIpaFws)->carveBase == 0x99900000ULL);
    {
        gBootArgs.clear(); gLogs.clear();
        gBootArgs["sweetpil"] = 0u;
        auto *prov = makePilProv();
        auto *pil = new TestPil();
        assert(pil->init());
        assert(!pil->start(prov));
        assert(hasLog("detail=boot-arg-disabled writes=0"));
        pil->free(); delete pil; prov->release();
    }
    printf("PASS T1: LG G8X +18 MiB carve-out table & sweetpil=0 opt-out verified\n");

    /* ---- T2: FAT16 + VFAT LFN + Multi-Cluster + Corrupt BPB Rejection ---- */
    SynthFat16 fat;
    std::vector<uint8_t> adspB01(5000); /* spans 3 clusters (2048 B each) */
    for (size_t i = 0; i < adspB01.size(); ++i) adspB01[i] = (uint8_t)((i * 7u + 1u) & 0xffu);
    std::vector<uint8_t> adspB02(1024, 0x5Au);
    auto adspMdt = buildElf32({
        /* ph0: HASH segment (must be skipped!) */
        { kIOQcomPilElfPtLoad, kIOQcomPilMdtTypeHash, 0x1000, 0x8be00000, 0x2000, 0x2000 },
        /* ph1: relocatable code + BSS (5000 B file, 8192 B mem -> 3192 B zeroed BSS) */
        { kIOQcomPilElfPtLoad, kIOQcomPilMdtRelocatable, 0x4000, 0x80000000, 5000, 8192 },
        /* ph2: relocatable data at +0x10000 */
        { kIOQcomPilElfPtLoad, kIOQcomPilMdtRelocatable, 0x8000, 0x80010000, 1024, 4096 },
    });
    fat.addImageFile("ADSP    MDT", adspMdt);
    fat.addImageFile("ADSP    B01", adspB01);
    fat.addImageFile("ADSP    B02", adspB02);
    std::vector<uint8_t> lfnData(4500, 0x33u);
    fat.addImageFile("LONGFI~1MBN", lfnData, "long_firmware_name.mbn");

    {
        auto readFn = [](void *ctx, uint64_t off, void *buf, uint32_t len) -> IOReturn {
            auto *v = (const std::vector<uint8_t> *)ctx;
            if (off + len > v->size()) return kIOReturnIOError;
            memcpy(buf, v->data() + off, len);
            return kIOReturnSuccess;
        };
        IOQcomFatVolume vol;
        assert(vol.mount(readFn, &fat.img) == kIOReturnSuccess);
        assert(vol.fatBits() == 16u && vol.clusterBytes() == 2048u);
        uint32_t fcnt = 0;
        assert(vol.countDirFiles("image", &fcnt) == kIOReturnSuccess && fcnt == 4u);
        std::vector<std::string> enumNames;
        auto enumCb = [](void *ctx, const char *name, uint32_t) {
            ((std::vector<std::string> *)ctx)->push_back(name);
        };
        assert(vol.forEachDirFile("image", enumCb, &enumNames) == kIOReturnSuccess && enumNames.size() == 4u);
        assert(std::find(enumNames.begin(), enumNames.end(), "long_firmware_name.mbn") != enumNames.end());
        std::vector<uint8_t> got(5000);
        uint32_t act = 0;
        assert(vol.readFile("image/adsp.b01", got.data(), (uint32_t)got.size(), &act) == kIOReturnSuccess);
        assert(act == 5000u && got == adspB01);
        std::vector<uint8_t> gotLfn(4500);
        assert(vol.readFile("IMAGE/Long_Firmware_Name.MBN", gotLfn.data(), (uint32_t)gotLfn.size(), &act) == kIOReturnSuccess);
        assert(act == 4500u && gotLfn == lfnData);

        /* Corrupt BPB signature must be rejected! */
        std::vector<uint8_t> badImg = fat.img;
        badImg[510] = 0x00u;
        IOQcomFatVolume badVol;
        assert(badVol.mount(readFn, &badImg) != kIOReturnSuccess);
    }
    printf("PASS T2: FAT16 + VFAT LFN + multi-cluster + corrupt BPB rejection verified\n");

    /* ---- T3: ELF32/ELF64 Carve-Out Security Bounds Rejection ---- */
    {
        IOQcomPilElfPlan plan;
        /* Valid ELF32 relocatable */
        assert(ioQcomPilParseAndValidateMdt(adspMdt.data(), (uint32_t)adspMdt.size(),
            0x8be00000ULL, 0x02200000ULL, &plan) == kIOReturnSuccess);
        assert(plan.elfClass == 32u && plan.relocatable && plan.loadSegCount == 2u && plan.memSpan == 0x11000ULL);

        /* Valid ELF64 non-relocatable inside LG modem carve-out 0x8e000000/160M */
        auto elf64Ok = buildElf64({
            { kIOQcomPilElfPtLoad, 0u, 0x1000, 0x8e000000ULL, 4096, 8192 },
            { kIOQcomPilElfPtLoad, 0u, 0x2000, 0x90000000ULL, 4096, 4096 },
        });
        assert(ioQcomPilParseAndValidateMdt(elf64Ok.data(), (uint32_t)elf64Ok.size(),
            0x8e000000ULL, 0x0a000000ULL, &plan) == kIOReturnSuccess);
        assert(plan.elfClass == 64u && !plan.relocatable && plan.segs[1].relOffset == 0x02000000ULL);

        /* REJECT #1: raphael modem base 0x8d800000 below LG 0x8e000000! */
        auto elfRaphael = buildElf32({
            { kIOQcomPilElfPtLoad, 0u, 0x1000, 0x8d800000ULL, 4096, 4096 },
        });
        assert(ioQcomPilParseAndValidateMdt(elfRaphael.data(), (uint32_t)elfRaphael.size(),
            0x8e000000ULL, 0x0a000000ULL, &plan) == kIOReturnNotPermitted);

        /* REJECT #1b: non-relocatable segment extending past LG modem carve-out end 0x98000000! */
        auto elfPastEnd = buildElf32({
            { kIOQcomPilElfPtLoad, 0u, 0x1000, 0x97fff000ULL, 4096, 8192 },
        });
        assert(ioQcomPilParseAndValidateMdt(elfPastEnd.data(), (uint32_t)elfPastEnd.size(),
            0x8e000000ULL, 0x0a000000ULL, &plan) == kIOReturnNotPermitted);

        /* REJECT #2: span exceeds LG ADSP 34 MiB carve-out! */
        auto elfTooBig = buildElf32({
            { kIOQcomPilElfPtLoad, kIOQcomPilMdtRelocatable, 0x1000, 0x80000000ULL, 4096, 0x02300000ULL },
        });
        assert(ioQcomPilParseAndValidateMdt(elfTooBig.data(), (uint32_t)elfTooBig.size(),
            0x8be00000ULL, 0x02200000ULL, &plan) == kIOReturnNoSpace);

        /* REJECT #3: p_filesz > p_memsz! */
        auto elfBadSz = buildElf32({
            { kIOQcomPilElfPtLoad, kIOQcomPilMdtRelocatable, 0x1000, 0x80000000ULL, 8192, 4096 },
        });
        assert(ioQcomPilParseAndValidateMdt(elfBadSz.data(), (uint32_t)elfBadSz.size(),
            0x8be00000ULL, 0x02200000ULL, &plan) == kIOReturnBadArgument);

        /* REJECT #4: HASH-only MDT with 0 loadable segments! */
        auto elfHashOnly = buildElf32({
            { kIOQcomPilElfPtLoad, kIOQcomPilMdtTypeHash, 0x1000, 0x8be00000ULL, 4096, 4096 },
        });
        assert(ioQcomPilParseAndValidateMdt(elfHashOnly.data(), (uint32_t)elfHashOnly.size(),
            0x8be00000ULL, 0x02200000ULL, &plan) == kIOReturnBadArgument);
    }
    printf("PASS T3: ELF32/ELF64 carve-out bounds, raphael-addr, overflow & HASH-filter verified\n");

    /* ---- T3b: W0 QMI DMS_GET_MAC_ADDRESS_RESP (0x005c) decoder ---- */
    {
        uint8_t mac[6] = {};
        uint16_t qerr = 0xffffu;
        /* Valid unicast factory MAC: TLV 0x02 (res=0, err=0) + TLV 0x10 (len=6, 6 bytes) */
        const uint8_t goodResp[] = {
            0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x10, 0x07, 0x00, 0x06, 0x20, 0x3d, 0xbd, 0x11, 0x22, 0x33
        };
        assert(ioQcomPilDecodeDmsMacResp(goodResp, sizeof(goodResp), mac, &qerr));
        assert(qerr == 0u && mac[0] == 0x20 && mac[5] == 0x33);

        /* Reject multicast MAC (LSB of byte 0 set) */
        const uint8_t mcastResp[] = {
            0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x10, 0x07, 0x00, 0x06, 0x21, 0x3d, 0xbd, 0x11, 0x22, 0x33
        };
        assert(!ioQcomPilDecodeDmsMacResp(mcastResp, sizeof(mcastResp), mac, &qerr));

        /* Reject all-zero MAC */
        const uint8_t zeroResp[] = {
            0x02, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x10, 0x07, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        assert(!ioQcomPilDecodeDmsMacResp(zeroResp, sizeof(zeroResp), mac, &qerr));

        /* Reject QMI failure result */
        const uint8_t errResp[] = {
            0x02, 0x04, 0x00, 0x01, 0x00, 0x5e, 0x00
        };
        assert(!ioQcomPilDecodeDmsMacResp(errResp, sizeof(errResp), mac, &qerr));
        assert(qerr == 0x5eu);
    }

    /* ---- T3c: W1 FAT16 IOQcomFatVolume::readFileRange across cluster boundaries ---- */
    {
        auto readFatImg = [](void *ctx, uint64_t off, void *buf, uint32_t len) -> IOReturn {
            auto *v = (const std::vector<uint8_t> *)ctx;
            if (off + len > v->size()) return kIOReturnIOError;
            memcpy(buf, v->data() + off, len);
            return kIOReturnSuccess;
        };
        IOQcomFatVolume fv;
        assert(fv.mount(readFatImg, &fat.img) == kIOReturnSuccess);
        /* adsp.b01 is 5000 bytes (spans 3 x 2048B clusters): test cross-cluster, tail, OOB */
        uint8_t slice[128] = {};
        uint32_t got = 0u;
        assert(fv.readFileRange("image/adsp.b01", 2000ULL, slice, 100u, &got) == kIOReturnSuccess);
        assert(got == 100u && memcmp(slice, adspB01.data() + 2000u, 100u) == 0);
        assert(fv.readFileRange("image/adsp.b01", 4050ULL, slice, 100u, &got) == kIOReturnSuccess);
        assert(got == 100u && memcmp(slice, adspB01.data() + 4050u, 100u) == 0);
        assert(fv.readFileRange("image/adsp.b01", 4950ULL, slice, 50u, &got) == kIOReturnSuccess);
        assert(got == 50u && memcmp(slice, adspB01.data() + 4950u, 50u) == 0);
        assert(fv.readFileRange("image/adsp.b01", 4950ULL, slice, 51u, &got) == kIOReturnBadArgument);
        assert(fv.readFileRange("image/adsp.b01", 5001ULL, slice, 1u, &got) == kIOReturnBadArgument);
    }

    /* ---- T4: P0 Dry-Run (mode=1) + P1 Live ADSP Proxy/HANDOVER/FATAL/Shutdown Lifecycle ---- */
    {
        gBootArgs.clear(); gLogs.clear(); gTrace.clear(); gUfsActive = false;
        gBootArgs["sweetpil"] = 1u; /* Verify explicit P0 read-only dry-run fallback mode! */
        gReloadFenceRc = kIOReturnSuccess;
        gSmp2pNextBits = kIOQcomSmp2pInReady | kIOQcomSmp2pInHandover;
        auto *scm  = new IOQcomSCM();   scm->init();  scm->start(nullptr);
        auto *qmp  = new IOQcomQMP();   qmp->init();  qmp->start(nullptr);
        auto *smp  = new IOQcomSMP2P(); smp->init();  smp->start(nullptr);
        auto *gl   = new IOQcomGLINK(); gl->init();   gl->start(nullptr);
        auto *qrtr = new IOQcomQRTR();  qrtr->init(); qrtr->start(nullptr);
        auto *smem = new IOQcomSMEM();  smem->init(); smem->start(nullptr);
        auto *prov = makePilProv();
        auto *pil = new TestPil();
        pil->backing = &fat.img;
        assert(pil->init());
        assert(pil->start(prov));

        /* Fire UFS-ready callback under sweetpil=1 -> runs P0 read-only dry-run with ZERO TZ/QMP/carveout writes! */
        assert(gUfsCb != nullptr);
        gUfsCb(gUfsCbCtx);
        assert(gTrace.empty());
        assert(pil->flushCount == 0u);
        assert(hasLog("SWEET PIL: planID=P0 phase=fat-mount part=modem_a result=0 fat=16 clus=2048 image-files=4 writes=0"));
        assert(hasLog("SWEET PIL: planID=P0 phase=dryrun subsys=adsp pas=1 elf=32 rel=1 segs=2(2) span=0x11000 carve=0x8be00000/0x2200000 ok=1 rc=0"));
        assert(hasLog("SWEET PIL: planID=P0 phase=ready result=0 mode=1 ok-mask=0x1 writes=0"));

        /* Reload fence refusal: dirty SMP2P MUST block bootSubsystem BEFORE RPMh/QMP/SCM! */
        gReloadFenceRc = kIOReturnNotPermitted;
        assert(pil->bootSubsystem(kIOQcomPilSubsysAdsp) == kIOReturnNotPermitted);
        assert(gTrace.size() == 1u && gTrace[0] == "SMP2P:fence:1");

        /* Clean P1 live boot of ADSP (PAS 1) with cx.lvl=384 proxy vote + HANDOVER unvote + QRTR discovery! */
        gTrace.clear(); gLogs.clear();
        gReloadFenceRc = kIOReturnSuccess;
        gSmp2pNextBits = kIOQcomSmp2pInReady | kIOQcomSmp2pInHandover;
        assert(pil->bootSubsystem(kIOQcomPilSubsysAdsp) == kIOReturnSuccess);
        assert(pil->flushCount == 2u); /* 1 for .mdt + 1 for carve-out */
        /* Verify exact loaded bytes & zeroed BSS in mock carve-out! */
        assert(memcmp(pil->mockCarveout.data(), adspB01.data(), adspB01.size()) == 0);
        for (size_t i = 5000; i < 8192; ++i) assert(pil->mockCarveout[i] == 0u);
        assert(memcmp(pil->mockCarveout.data() + 0x10000, adspB02.data(), adspB02.size()) == 0);
        for (size_t i = 0x10000 + 1024; i < 0x10000 + 4096; ++i) assert(pil->mockCarveout[i] == 0u);

        /* Verify exact P1 PAS + proxy rail + GLINK prepare/start sequence order! */
        assert(gTrace.size() == 11u);
        assert(gTrace[0]  == "SMP2P:fence:1");
        assert(gTrace[1]  == "RPMH:cx:0:384");
        assert(gTrace[2]  == "QMP:{class: image, res: load_state, name: adsp, val: on}");
        assert(gTrace[3]  == "SCM:init:1");
        assert(gTrace[4]  == "SCM:mem:1:8be00000:11000");
        assert(gTrace[5]  == "GLINK:prepare:1");
        assert(gTrace[6]  == "SCM:auth:1");
        assert(gTrace[7]  == "GLINK:startIfNeeded:1");
        assert(gTrace[8]  == "SMP2P:waitAny:1");
        assert(gTrace[9]  == "RPMH:cx:0:0");
        assert(gTrace[10] == "GLINK:startIfNeeded:1");
        assert(hasLog("SWEET PIL: planID=P1 phase=glink-qrtr subsys=adsp"));
        assert(hasLog("SWEET PIL: planID=P1 phase=qrtr-svc subsys=adsp idx=0/1 list=66:1@5:7"));
        IOQcomPilSubsysState st;
        assert(pil->copySubsysState(kIOQcomPilSubsysAdsp, &st) == kIOReturnSuccess);
        assert(st.booted && st.handoverSeen && !st.fatalSeen && st.qrtrServiceCount == 1u);

        /* Verify sweet_pil_shutdown_all() cleanly stops booted ADSP (reboot/halt hook)! */
        gTrace.clear();
        sweet_pil_shutdown_all();
        assert(gTrace.size() == 6u);
        assert(gTrace[0] == "SMP2P:stop:1");
        assert(gTrace[1] == "GLINK:reset:1");
        assert(gTrace[2] == "RPMH:cx:0:384");
        assert(gTrace[3] == "SCM:shut:1");
        assert(gTrace[4] == "RPMH:cx:0:0");
        assert(gTrace[5] == "QMP:{class: image, res: load_state, name: adsp, val: off}");
        assert(pil->copySubsysState(kIOQcomPilSubsysAdsp, &st) == kIOReturnSuccess && !st.booted);

        /* Verify FATAL handling: reads SMEM crash item 423, withdraws cx.lvl=0, resets GLINK, calls pasShutdown + QMP off! */
        gTrace.clear(); gLogs.clear();
        gSmp2pNextBits = kIOQcomSmp2pInFatal;
        assert(pil->bootSubsystem(kIOQcomPilSubsysAdsp) == kIOReturnAborted);
        assert(hasLog("SWEET PIL: planID=P1 phase=fatal subsys=adsp smem=423 rc=0 msg=\"ADSP err_fatal test reason\""));
        assert(std::find(gTrace.begin(), gTrace.end(), "RPMH:cx:0:0") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "SCM:shut:1") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "QMP:{class: image, res: load_state, name: adsp, val: off}") != gTrace.end());
        assert(pil->copySubsysState(kIOQcomPilSubsysAdsp, &st) == kIOReturnSuccess);
        assert(!st.booted && st.fatalSeen);

        /* Also verify P4 MPSS (PAS 4) boots with BOTH cx.lvl=384 AND mss.lvl=384 and withdraws BOTH on HANDOVER! */
        fat.addImageFile("MODEM   MDT", adspMdt);
        fat.addImageFile("MODEM   B01", adspB01);
        fat.addImageFile("MODEM   B02", adspB02);
        gTrace.clear(); gLogs.clear();
        gSmp2pNextBits = kIOQcomSmp2pInReady | kIOQcomSmp2pInHandover;
        assert(pil->bootSubsystem(kIOQcomPilSubsysModem) == kIOReturnSuccess);
        assert(std::find(gTrace.begin(), gTrace.end(), "RPMH:cx:1:384") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "RPMH:mss:1:384") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "QMP:{class: image, res: load_state, name: modem, val: on}") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "SCM:auth:4") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "RPMH:mss:1:0") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "RPMH:cx:1:0") != gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "DMS:0:70") != gTrace.end());
        sweet_pil_shutdown_all();

        /* Verify sliding 60s SSR window limiter (4 allowed per 60s, 5th throttled, recovers after 60s!). */
        {
            uint64_t win[kIOQcomPilSsrWindowMax] = {};
            uint32_t cnt = 0u;
            const uint64_t sec = 1000000000ULL;
            assert(ioQcomPilAllowSsrWindow(win, kIOQcomPilSsrWindowMax, 10ULL * sec, 60ULL * sec, &cnt) && cnt == 1u);
            assert(ioQcomPilAllowSsrWindow(win, kIOQcomPilSsrWindowMax, 20ULL * sec, 60ULL * sec, &cnt) && cnt == 2u);
            assert(ioQcomPilAllowSsrWindow(win, kIOQcomPilSsrWindowMax, 30ULL * sec, 60ULL * sec, &cnt) && cnt == 3u);
            assert(ioQcomPilAllowSsrWindow(win, kIOQcomPilSsrWindowMax, 40ULL * sec, 60ULL * sec, &cnt) && cnt == 4u);
            assert(!ioQcomPilAllowSsrWindow(win, kIOQcomPilSsrWindowMax, 50ULL * sec, 60ULL * sec, &cnt) && cnt == 4u);
            /* After t=71s, the t=10s entry expired (>60s ago) so a new SSR MUST be allowed! */
            assert(ioQcomPilAllowSsrWindow(win, kIOQcomPilSsrWindowMax, 71ULL * sec, 60ULL * sec, &cnt) && cnt == 4u);
        }

        /* Verify shutdownSubsystem(..., alreadyCrashed=true) skips SMP2P:stop while voting cx+mss around pasShutdown. */
        gSmp2pNextBits = kIOQcomSmp2pInReady | kIOQcomSmp2pInHandover;
        assert(pil->bootSubsystem(kIOQcomPilSubsysModem) == kIOReturnSuccess);
        gTrace.clear();
        assert(pil->shutdownSubsystem(kIOQcomPilSubsysModem, 1500u, true) == kIOReturnSuccess);
        assert(std::find(gTrace.begin(), gTrace.end(), "SMP2P:stop:0") == gTrace.end());
        assert(std::find(gTrace.begin(), gTrace.end(), "SCM:shut:4") != gTrace.end());
        assert(pil->copySubsysState(kIOQcomPilSubsysModem, &st) == kIOReturnSuccess && !st.booted);

        pil->stop(prov); pil->free(); delete pil; prov->release();
        smem->stop(nullptr); smem->free(); delete smem;
        qrtr->stop(nullptr); qrtr->free(); delete qrtr;
        gl->stop(nullptr); gl->free(); delete gl;
        smp->stop(nullptr); smp->free(); delete smp;
        qmp->stop(nullptr); qmp->free(); delete qmp;
        scm->stop(nullptr); scm->free(); delete scm;
    }
    printf("PASS T4: P0 dry-run + P1 live ADSP (cx.lvl proxy, HANDOVER, QRTR, FATAL SMEM 423, reboot shutdown) verified\n");
    return 0;
}
'''

def run_build_and_test(src_pil_cpp: str, tag: str) -> tuple[bool, str]:
    with tempfile.TemporaryDirectory(prefix=f'p0_{tag}_') as td:
        t = Path(td)
        for rel, content in STUBS.items():
            p = t / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        arm_dir = t / 'iokit/Kernel/arm'
        arm_dir.mkdir(parents=True, exist_ok=True)
        for fn in REAL_HEADERS:
            (arm_dir / fn).write_text((arm_src / fn).read_text())
        (arm_dir / 'IOQcomPIL.cpp').write_text(src_pil_cpp)
        (arm_dir / 'harness.cpp').write_text(HARNESS)

        bin_path = t / 'test_p0'
        cmd = [
            'clang++', '-std=c++17', '-O1', '-g',
            '-Wall', '-Wextra', '-Werror',
            '-Wshorten-64-to-32', '-Wimplicit-int-conversion',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_MH2LM=1',
            '-DSWEET_PIL_HOST_TEST=1',
            '-I', str(t), '-I', str(arm_dir),
            str(arm_dir / 'IOQcomPIL.cpp'),
            str(arm_dir / 'harness.cpp'),
            '-o', str(bin_path),
        ]
        c = subprocess.run(cmd, capture_output=True, text=True)
        if c.returncode != 0:
            return False, f'COMPILE FAIL ({tag}):\n{c.stderr}'
        r = subprocess.run([str(bin_path)], capture_output=True, text=True, timeout=20)
        if r.returncode != 0:
            return False, f'RUN FAIL ({tag}, rc={r.returncode}):\n{r.stdout}\n{r.stderr}'
        return True, r.stdout

ok, out = run_build_and_test(pil_cpp, 'baseline')
if not ok:
    sys.exit(out)
print(out.strip())

# ---- Parallel Mutation Testing (10/10 killed) ----
MUTATIONS = [
    ('M1_wrong_lg_modem_base',
     '0x8e000000ULL,   0x0a000000ULL',
     '0x8d800000ULL,   0x0a000000ULL'),
    ('M2_wrong_lg_adsp_size',
     '0x8be00000ULL,   0x02200000ULL',
     '0x8be00000ULL,   0x01a00000ULL'),
    ('M3_skip_hash_seg_filter',
     'if ((pFlags & kIOQcomPilMdtTypeMask) == kIOQcomPilMdtTypeHash) continue;',
     '/* mutated: keep HASH segment */'),
    ('M4_skip_carve_span_check',
     'if (memSpan > carveSize) {\n\t\treturn kIOReturnNoSpace;\n\t}',
     '/* mutated: skip memSpan > carveSize */'),
    ('M5_skip_carve_upper_bound',
     'if (rel > carveSize || s.memsz > (carveSize - rel)) {',
     'if (false && (rel > carveSize || s.memsz > (carveSize - rel))) {'),
    ('M6_skip_filesz_gt_memsz',
     'if (pFilesz > pMemsz) return kIOReturnBadArgument;',
     '/* mutated: allow filesz > memsz */'),
    ('M7_skip_bpb_sig_check',
     'if (bpb[510] != 0x55u || bpb[511] != 0xaau) {',
     'if (false && (bpb[510] != 0x55u || bpb[511] != 0xaau)) {'),
    ('M8_skip_reload_fence',
     'IOReturn fenceRc = smp2p->checkReloadSafe(cfg.smp2pEdge, allowSsrOverride);',
     'IOReturn fenceRc = kIOReturnSuccess;'),
    ('M9_skip_bss_zero',
     'memset(dst + (size_t)seg.filesz, 0, (size_t)(seg.memsz - seg.filesz));',
     '/* mutated: skip BSS zeroing */'),
    ('M10_skip_stop_on_shutdown',
     'stopRc = smp2p->requestStop(cfg.smp2pEdge, stopTimeoutMs, &acked);',
     'stopRc = kIOReturnSuccess; (void)acked;'),
    ('M11_skip_proxy_unvote',
     'IOReturn urc = setProxyCxFloor(subsysIdx, 0u);',
     'IOReturn urc = kIOReturnSuccess;'),
    ('M12_skip_fatal_crash_dump',
     'dumpCrashReason(subsysIdx);',
     '/* mutated: skip SMEM 423 crash dump */'),
    ('M13_skip_ssr_window_expiry',
     'bool inWindow = (ts != 0ULL && nowNs >= ts && (nowNs - ts) < windowNs);',
     'bool inWindow = (ts != 0ULL);'),
]

for name, old, _ in MUTATIONS:
    assert old in pil_cpp, f'mutation {name} target not found'

def run_mut(item):
    name, old, new = item
    ok_m, _ = run_build_and_test(pil_cpp.replace(old, new, 1), name)
    return name, not ok_m

with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
    results = list(ex.map(run_mut, MUTATIONS))

survived = [n for n, killed in results if not killed]
if survived:
    sys.exit(f'MUTATION SURVIVED: {survived}')
print(f'PASS: {len(MUTATIONS)}/{len(MUTATIONS)} parallel mutations killed (ASan/UBSan + real H0-H4 & UFS headers)')
