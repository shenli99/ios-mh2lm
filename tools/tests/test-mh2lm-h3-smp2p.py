#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + 10/10 parallel mutation test for Track H3 (IOQcomSMP2P):
  - ADT /arm-io/smp2p (4 edge-rising GIC SPIs: 483/190/204/608) & ADT_DISPCC bit-exact
  - T1: sweetsmp2p=0 opt-out & sweetsmp2p=1 read-only mode (0 writes, 0 rings, 4 SPIs)
  - T2: Full 4-edge outbound SMEM allocation via IOQcomSMEM + IOQcomTcsrMutex (0 rings at boot)
  - T3: Inbound IRQ version negotiation, SSR_ACK toggle + doorbell ring, callbacks, waitForInboundBits
  - T4: Mandatory DSP_STOP -> STOP_ACK shutdown fence & reload refusal (stale running + dirty timeout)
  - T5: Out-of-order addMatchingNotification to IOQcomSMEM & IOQcomAPCS (zero polling)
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
    sys.exit('usage: test-mh2lm-h3-smp2p.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
sys.path.insert(0, str(repo / 'tools'))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# ---- 0. Verify ADT /arm-io/smp2p & ADT_DISPCC preservation ----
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

assert nodes['smp2p']['compatible'] == b'qcom,sm8150-smp2p\0'
assert nodes['smp2p']['sweet,smp2p-abi'] == struct.pack('<I', 1)
assert nodes['smp2p']['interrupt-parent'] == struct.pack('<I', 0x0d)
assert nodes['smp2p']['interrupts'] == struct.pack('<12I',
    483, 0, 1,
    190, 0, 1,
    204, 0, 1,
    608, 0, 1)

disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
assert not any(n.name == 'smp2p' for n in disp_arm.children)
print('PASS: ADT /arm-io/smp2p (4 edge-rising SPIs 483/190/204/608) verified & ADT_DISPCC bit-exact')

smp2p_h   = (xnu / 'iokit/Kernel/arm/IOQcomSMP2P.h').read_text()
smp2p_cpp = (xnu / 'iokit/Kernel/arm/IOQcomSMP2P.cpp').read_text()
apcs_h    = (xnu / 'iokit/Kernel/arm/IOQcomAPCS.h').read_text()
ready_h   = (xnu / 'iokit/Kernel/arm/IOQcomServiceReady.h').read_text()
apcs_cpp  = (xnu / 'iokit/Kernel/arm/IOQcomAPCS.cpp').read_text()

assert 'ml_io_map(' not in smp2p_cpp

STUBS = {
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
    kIOReturnNoSpace     = -12,
    kIOReturnNotPermitted= -13,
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
    'libkern/c++/OSDictionary.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'pexpert/pexpert.h': r'''
#pragma once
#include <stdint.h>
extern "C" int PE_parse_boot_argn(const char *arg, void *ptr, int max_len);
''',
    'kern/clock.h': r'''
#pragma once
#include <stdint.h>
#define kMillisecondScale 1000000ULL
extern "C" uint64_t mach_absolute_time(void);
extern "C" void clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *result);
''',
    'kern/sched_prim.h': r'''
#pragma once
#include <stdint.h>
typedef void *event_t;
typedef int wait_result_t;
#define THREAD_UNINT 0
#define THREAD_WAITING 0
#define THREAD_AWAKENED 1
#define THREAD_TIMED_OUT 2
#define THREAD_CONTINUE_NULL ((void (*)(void *, wait_result_t))0)
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
extern "C" wait_result_t assert_wait_deadline_with_leeway(event_t ev, int inter, int urg, uint64_t dl, uint64_t leeway);
extern "C" wait_result_t thread_block(void (*cont)(void *, wait_result_t));
extern "C" void thread_wakeup(event_t ev);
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
typedef uint64_t IOPhysicalAddress;
typedef size_t IOByteCount;
typedef uint32_t IOOptionBits;
class IOMemoryMap {
public:
    vm_offset_t va; uint64_t pa; size_t len; int ref;
    IOMemoryMap(vm_offset_t v, uint64_t p, size_t l) : va(v), pa(p), len(l), ref(1) {}
    vm_offset_t getVirtualAddress() const { return va; }
    void release() { if (--ref == 0) delete this; }
};
class IODeviceMemory {
public:
    uint64_t pa; size_t len; vm_offset_t va;
    IODeviceMemory(uint64_t p = 0, size_t l = 0, vm_offset_t v = 0) : pa(p), len(l), va(v) {}
    IOPhysicalAddress getPhysicalAddress() const { return pa; }
    IOByteCount getLength() const { return len; }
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
extern OSBoolean *kOSBooleanTrue;
extern OSBoolean *kOSBooleanFalse;
class OSSymbol : public OSObject {};
extern const OSSymbol *gIOFirstPublishNotification;

#define OSDynamicCast(T, x) dynamic_cast<T *>(x)
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() override = default; \
    virtual const char *className() const override { return #cls; }
#define OSDefineMetaClassAndStructors(cls, sup)

class IOService;
class IONotifier : public OSObject {
public:
    bool removed = false;
    void remove() { removed = true; }
};
typedef void (*IOInterruptAction)(OSObject *target, void *refCon, IOService *nub, int source);
typedef bool (*IOServiceMatchingNotificationHandler)(void *target, void *refCon,
    IOService *newService, IONotifier *notifier);

struct PendingNotifier {
    std::string className;
    IOServiceMatchingNotificationHandler handler;
    void *target;
    void *refCon;
    IONotifier *notifier;
};
extern std::vector<PendingNotifier> gPendingNotifiers;

class IOService : public OSObject {
public:
    std::map<std::string, OSData *> fProps;
    std::vector<IODeviceMemory> fMem;
    bool fHasIrqSpec = false;
    struct IrqSlot { bool reg = false, en = false; IOInterruptAction act = nullptr; OSObject *tgt = nullptr; };
    IrqSlot fIrqs[8];

    virtual ~IOService() override { for (auto &kv : fProps) kv.second->release(); }
    virtual const char *className() const { return "IOService"; }
    virtual bool init(OSDictionary *) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void free() {}

    void setPropU32(const char *k, uint32_t v) {
        auto it = fProps.find(k);
        if (it != fProps.end()) { it->second->release(); fProps.erase(it); }
        fProps[k] = OSData::withBytes(&v, sizeof(v));
    }
    OSObject *getProperty(const char *k) const {
        auto it = fProps.find(k);
        return it == fProps.end() ? nullptr : it->second;
    }
    bool propertyExists(const char *k) const {
        if (strcmp(k, "IOInterruptSpecifiers") == 0) return fHasIrqSpec;
        return fProps.find(k) != fProps.end();
    }
    bool setProperty(const char *, unsigned long long, unsigned) { return true; }
    bool setProperty(const char *, OSObject *) { return true; }
    void registerService() {
        const char *cn = className();
        for (size_t i = 0; i < gPendingNotifiers.size(); ++i) {
            auto &pn = gPendingNotifiers[i];
            if (!pn.notifier->removed && pn.className == cn) {
                if (!pn.handler(pn.target, pn.refCon, this, pn.notifier)) {
                    pn.notifier->removed = true;
                }
            }
        }
    }
    IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) { return idx < fMem.size() ? &fMem[idx] : nullptr; }
    IOMemoryMap *mapDeviceMemoryWithIndex(unsigned idx) {
        if (idx >= fMem.size() || !fMem[idx].va) return nullptr;
        return new IOMemoryMap(fMem[idx].va, fMem[idx].pa, fMem[idx].len);
    }
    IOReturn registerInterrupt(int src, OSObject *target, IOInterruptAction action, void *) {
        if (src < 0 || src >= 8) return kIOReturnBadArgument;
        fIrqs[src].reg = true; fIrqs[src].tgt = target; fIrqs[src].act = action;
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int src) {
        if (src < 0 || src >= 8 || !fIrqs[src].reg) return kIOReturnNotReady;
        fIrqs[src].en = true; return kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int src) { if (src >= 0 && src < 8) fIrqs[src].en = false; return kIOReturnSuccess; }
    IOReturn unregisterInterrupt(int src) { if (src >= 0 && src < 8) fIrqs[src] = IrqSlot{}; return kIOReturnSuccess; }
    void fireIrq(int src) { if (src >= 0 && src < 8 && fIrqs[src].en && fIrqs[src].act) fIrqs[src].act(fIrqs[src].tgt, nullptr, this, src); }

    static OSDictionary *serviceMatching(const char *name) {
        auto *d = new OSDictionary(); d->matchClass = name ? name : ""; return d;
    }
    static IONotifier *addMatchingNotification(const OSSymbol *, OSDictionary *matching,
        IOServiceMatchingNotificationHandler handler, void *target, void *refCon) {
        auto *n = new IONotifier();
        gPendingNotifiers.push_back({ matching ? matching->matchClass : "", handler, target, refCon, n });
        return n;
    }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0ULL) { return nullptr; }
};
''',
    'bsd/dev/sweet_log_level.h': r'''
#pragma once
#include <stdio.h>
#define SWEET_LOG_INFO(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
''',
    # Minimal mock IOQcomSMEM header matching production API for fast isolated SMP2P testing
    'IOQcomSMEM.h': r'''
#pragma once
#include <IOKit/IOService.h>
#include "IOQcomServiceReady.h"
#include <map>
#include <utility>
#include <vector>

enum : uint16_t {
    kIOQcomSmemHostApps = 0u,
    kIOQcomSmemHostMpss = 1u,
    kIOQcomSmemHostAdsp = 2u,
    kIOQcomSmemHostSlpi = 3u,
    kIOQcomSmemHostCdsp = 5u,
};

class IOQcomSMEM : public IOService {
    OSDeclareDefaultStructors(IOQcomSMEM)
public:
    static IOQcomSMEM *gInst;
    std::map<std::pair<uint16_t, uint16_t>, std::vector<uint8_t>> items;
    uint32_t allocCount = 0;
    static IOQcomSMEM *copyController(void) {
        if (gInst) gInst->retain();
        return gInst;
    }
    static IONotifier *watchController(bool (*cb)(void *, IOQcomSMEM *), void *ctx) {
        return ioQcomWatchService<IOQcomSMEM>("IOQcomSMEM", cb, ctx);
    }
    IOReturn getItem(uint32_t host, uint32_t item, void **ptrOut, size_t *sizeOut, bool = true) {
        auto it = items.find({(uint16_t)host, (uint16_t)item});
        if (it == items.end()) return kIOReturnNotFound;
        if (ptrOut) *ptrOut = it->second.data();
        if (sizeOut) *sizeOut = it->second.size();
        return kIOReturnSuccess;
    }
    IOReturn allocItem(uint32_t host, uint32_t item, size_t size, void **ptrOut = nullptr) {
        auto key = std::make_pair((uint16_t)host, (uint16_t)item);
        auto &v = items[key];
        if (v.empty()) {
            v.assign((size + 7u) & ~7u, 0u);
            allocCount++;
        }
        if (ptrOut) *ptrOut = v.data();
        return kIOReturnSuccess;
    }
};
''',
}

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <vector>
#include <string>
#include <kern/sched_prim.h>
#include "IOQcomAPCS.h"
#include "IOQcomSMP2P.h"

OSBoolean *kOSBooleanTrue = new OSBoolean();
OSBoolean *kOSBooleanFalse = new OSBoolean();
static OSSymbol gFirstPubSym;
const OSSymbol *gIOFirstPublishNotification = &gFirstPubSym;
std::vector<PendingNotifier> gPendingNotifiers;
IOQcomSMEM *IOQcomSMEM::gInst = nullptr;

static std::vector<std::string> gLogs;
static std::map<std::string, uint32_t> gBootArgs;
static uint64_t gFakeTimeNs = 1000000ULL;

extern "C" void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n < 254);
    gLogs.emplace_back(buf);
}
extern "C" void IOSleep(unsigned ms) { gFakeTimeNs += (uint64_t)ms * 1000000ULL; }
extern "C" int PE_parse_boot_argn(const char *arg, void *ptr, int max_len) {
    auto it = gBootArgs.find(arg);
    if (it == gBootArgs.end()) return 0;
    if (max_len >= 4) *(uint32_t *)ptr = it->second;
    return 1;
}
extern "C" uint64_t mach_absolute_time(void) { return gFakeTimeNs; }
extern "C" void clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *result) {
    *result = (uint64_t)interval * (uint64_t)scale;
}
extern "C" wait_result_t assert_wait_deadline_with_leeway(event_t, int, int, uint64_t dl, uint64_t) {
    gFakeTimeNs = dl; return THREAD_WAITING;
}
extern "C" wait_result_t thread_block(void (*)(void *, wait_result_t)) { return THREAD_TIMED_OUT; }
extern "C" void thread_wakeup(event_t) {}

#ifndef __APPLE__
extern "C" size_t strlcpy(char *dst, const char *src, size_t sz) {
    size_t n = strlen(src);
    if (sz) {
        size_t c = n >= sz ? sz - 1 : n;
        memcpy(dst, src, c);
        dst[c] = '\0';
    }
    return n;
}
#endif

struct FakeRemoteDsp {
    uint32_t apcsRegs[0x400];
    uint32_t totalRings = 0;
    uint32_t lastMask = 0;
    uint32_t bitRings[32];
    IOService *smp2pNub = nullptr;
    IOQcomSMEM *smem = nullptr;
    bool adspAckStop = true;
    bool sawAdspStopHigh = false;
    bool sawAdspStopLowAfterHigh = false;

    void reset() {
        memset(apcsRegs, 0, sizeof(apcsRegs));
        memset(bitRings, 0, sizeof(bitRings));
        totalRings = 0; lastMask = 0;
        adspAckStop = true;
        sawAdspStopHigh = false;
        sawAdspStopLowAfterHigh = false;
    }

    void onRing(uint32_t mask) {
        totalRings++;
        lastMask = mask;
        for (uint32_t b = 0; b < 32; ++b) if (mask & (1u << b)) bitRings[b]++;

        /* ADSP edge bit 10: observe DSP_STOP assert -> reply with STOP_ACK + IRQ 1 */
        if ((mask & (1u << kIOQcomApcsBitAdspSmp2p)) && smem) {
            void *outPtr = nullptr, *inPtr = nullptr;
            size_t sz = 0;
            if (smem->getItem(kIOQcomSmemHostAdsp, 429u, &outPtr, &sz) == kIOReturnSuccess &&
                smem->getItem(kIOQcomSmemHostAdsp, 443u, &inPtr, &sz) == kIOReturnSuccess) {
                auto *out = (IOQcomSmp2pWireItem *)outPtr;
                auto *in  = (IOQcomSmp2pWireItem *)inPtr;
                uint32_t v = out->entries[0].value;
                if (v & kIOQcomSmp2pOutStop) {
                    sawAdspStopHigh = true;
                    if (adspAckStop) {
                        in->entries[0].value |= kIOQcomSmp2pInStopAck;
                        if (smp2pNub) smp2pNub->fireIrq((int)kIOQcomSmp2pEdgeAdsp);
                    }
                } else if (sawAdspStopHigh) {
                    sawAdspStopLowAfterHigh = true;
                }
            }
        }
    }
};

static FakeRemoteDsp gDsp;

class TestAPCS : public IOQcomAPCS {
public:
    void writeIpc32(uint32_t val) const override {
        gDsp.apcsRegs[fIpcOffset / 4] = val;
        gDsp.onRing(val);
    }
};

static IOService *makeApcsNub() {
    auto *p = new IOService();
    p->setPropU32("sweet,apcs-abi", kIOQcomApcsAbiVersion);
    p->setPropU32("sweet,apcs-ipc-offset", kIOQcomApcsDefaultIpcOffset);
    p->fMem.emplace_back(0x17c00000ULL, 0x1000u, (vm_offset_t)gDsp.apcsRegs);
    return p;
}

static IOService *makeSmp2pNub() {
    auto *p = new IOService();
    p->setPropU32("sweet,smp2p-abi", kIOQcomSmp2pAbiVersion);
    p->fHasIrqSpec = true;
    return p;
}

static void populateRemoteSlave(IOQcomSMEM *smem, uint16_t host, uint16_t item, uint32_t flags, uint32_t slaveVal) {
    void *ptr = nullptr;
    assert(smem->allocItem(host, item, sizeof(IOQcomSmp2pWireItem), &ptr) == kIOReturnSuccess);
    auto *in = (IOQcomSmp2pWireItem *)ptr;
    memset(in, 0, sizeof(*in));
    in->magic = kIOQcomSmp2pMagic;
    in->verFeat = (kIOQcomSmp2pFeatSsrAck << 8) | kIOQcomSmp2pVersion1;
    in->localPid = host;
    in->remotePid = kIOQcomSmemHostApps;
    in->totalEntries = kIOQcomSmp2pMaxEntries;
    in->validEntries = 1u;
    in->flags = flags;
    strlcpy(in->entries[0].name, "slave-kernel", kIOQcomSmp2pMaxEntryName);
    in->entries[0].value = slaveVal;
}

struct CbRec { uint32_t count = 0; uint32_t lastEdge = 99; uint32_t lastNew = 0; };
static void testCb(void *ctx, uint32_t edgeIdx, const char *, uint32_t, uint32_t newVal) {
    auto *r = (CbRec *)ctx;
    r->count++; r->lastEdge = edgeIdx; r->lastNew = newVal;
}

static void testT1_OptOutAndReadOnly() {
    gBootArgs.clear(); gPendingNotifiers.clear(); gDsp.reset();
    auto *smem = new IOQcomSMEM(); IOQcomSMEM::gInst = smem; gDsp.smem = smem;
    auto *apcsNub = makeApcsNub();
    auto *apcs = new TestAPCS(); assert(apcs->init(nullptr) && apcs->start(apcsNub));

    /* Opt-out */
    gBootArgs["sweetsmp2p"] = 0u;
    auto *nub = makeSmp2pNub();
    auto *s0 = new IOQcomSMP2P();
    assert(s0->init(nullptr) && !s0->start(nub));
    assert(smem->allocCount == 0u && gDsp.totalRings == 0u);
    s0->free(); s0->release();

    /* Read-only mode: 4 SPIs enabled, 0 SMEM allocs, 0 APCS rings */
    gBootArgs["sweetsmp2p"] = 1u;
    auto *s1 = new IOQcomSMP2P();
    assert(s1->init(nullptr) && s1->start(nub));
    assert(smem->allocCount == 0u && gDsp.totalRings == 0u);
    for (uint32_t i = 0; i < 4; ++i) {
        assert(nub->fIrqs[i].en);
        IOQcomSmp2pEdgeSnapshot snap;
        assert(s1->copyEdgeSnapshot(i, &snap) == kIOReturnSuccess);
        assert(snap.irqEnabled && !snap.outReady);
    }
    s1->stop(nub); s1->free(); s1->release(); nub->release();
    apcs->stop(apcsNub); apcs->free(); apcs->release(); apcsNub->release();
    IOQcomSMEM::gInst = nullptr; smem->release(); gBootArgs.clear();
    printf("PASS: T1 IOQcomSMP2P opt-out & read-only mode (0 SMEM writes, 0 rings, 4 SPIs)\n");
}

static void testT2_T3_T4_FullProtocolAndFence() {
    gBootArgs.clear(); gPendingNotifiers.clear(); gDsp.reset();
    auto *smem = new IOQcomSMEM(); IOQcomSMEM::gInst = smem; gDsp.smem = smem;
    auto *apcsNub = makeApcsNub();
    auto *apcs = new TestAPCS(); assert(apcs->init(nullptr) && apcs->start(apcsNub));

    auto *nub = makeSmp2pNub(); gDsp.smp2pNub = nub;
    auto *smp2p = new IOQcomSMP2P();
    assert(smp2p->init(nullptr) && smp2p->start(nub));

    /* T2: All 4 outbound items allocated cleanly with magic "$SMP", master-kernel, 0 rings at boot */
    assert(smem->allocCount == 4u);
    assert(gDsp.totalRings == 0u);
    const uint16_t hosts[4] = { 1, 2, 3, 5 };
    const uint16_t outs[4]  = { 428, 429, 430, 432 };
    for (uint32_t i = 0; i < 4; ++i) {
        void *p = nullptr; size_t sz = 0;
        assert(smem->getItem(hosts[i], outs[i], &p, &sz) == kIOReturnSuccess);
        auto *w = (IOQcomSmp2pWireItem *)p;
        assert(w->magic == kIOQcomSmp2pMagic);
        assert((w->verFeat & 0xffu) == kIOQcomSmp2pVersion1);
        assert(((w->verFeat >> 8) & 0xffu) == kIOQcomSmp2pFeatSsrAck);
        assert(w->localPid == 0u && w->remotePid == hosts[i] && w->validEntries == 1u);
        assert(strcmp(w->entries[0].name, "master-kernel") == 0);
        assert(smp2p->checkReloadSafe(i) == kIOReturnSuccess);
    }

    /* T3: Simulated ADSP boots, populates item 443 with RESTART_DONE + READY|HANDOVER, fires SPI 190 */
    CbRec cbRec;
    assert(smp2p->registerInboundCallback(kIOQcomSmp2pEdgeAdsp, "slave-kernel", testCb, &cbRec) == kIOReturnSuccess);
    populateRemoteSlave(smem, kIOQcomSmemHostAdsp, 443u,
        kIOQcomSmp2pFlagRestartDone, kIOQcomSmp2pInReady | kIOQcomSmp2pInHandover);
    nub->fireIrq((int)kIOQcomSmp2pEdgeAdsp);

    IOQcomSmp2pEdgeSnapshot es;
    assert(smp2p->copyEdgeSnapshot(kIOQcomSmp2pEdgeAdsp, &es) == kIOReturnSuccess);
    assert(es.open && es.ssrAckEnabled && es.ssrAckState && es.ssrAcksSent == 1u);
    assert(es.rxIrqs == 1u && es.txRings == 1u && gDsp.bitRings[kIOQcomApcsBitAdspSmp2p] == 1u);
    assert(cbRec.count == 1u && cbRec.lastEdge == kIOQcomSmp2pEdgeAdsp);
    assert(cbRec.lastNew == (kIOQcomSmp2pInReady | kIOQcomSmp2pInHandover));

    /* Verify outbound RESTART_ACK bit toggled in item 429 */
    void *adspOutPtr = nullptr; size_t adspOutSz = 0;
    assert(smem->getItem(kIOQcomSmemHostAdsp, 429u, &adspOutPtr, &adspOutSz) == kIOReturnSuccess);
    auto *adspOut = (IOQcomSmp2pWireItem *)adspOutPtr;
    assert((adspOut->flags & kIOQcomSmp2pFlagRestartAck) != 0u);

    uint32_t v = 0;
    assert(smp2p->waitForInboundBits(kIOQcomSmp2pEdgeAdsp, "slave-kernel",
        kIOQcomSmp2pInReady, kIOQcomSmp2pInReady, 50u, &v) == kIOReturnSuccess);

    /* T4a: Reload MUST be refused while ADSP is READY without STOP_ACK */
    assert(smp2p->checkReloadSafe(kIOQcomSmp2pEdgeAdsp, false) == kIOReturnBusy);

    /* T4b: Clean DSP_STOP -> STOP_ACK clears STOP bit and unlocks reload */
    bool acked = false;
    assert(smp2p->requestStop(kIOQcomSmp2pEdgeAdsp, 100u, &acked) == kIOReturnSuccess);
    assert(acked && gDsp.sawAdspStopHigh && gDsp.sawAdspStopLowAfterHigh);
    assert((adspOut->entries[0].value & kIOQcomSmp2pOutStop) == 0u);
    assert(smp2p->checkReloadSafe(kIOQcomSmp2pEdgeAdsp, false) == kIOReturnSuccess);

    /* T4c: Dirty stop (MPSS stalls without STOP_ACK) latches dirtyShutdown and REFUSES reload */
    populateRemoteSlave(smem, kIOQcomSmemHostMpss, 435u, 0u, kIOQcomSmp2pInReady);
    acked = true;
    assert(smp2p->requestStop(kIOQcomSmp2pEdgeMpss, 50u, &acked) == kIOReturnTimeout);
    assert(!acked);
    /* Verify STOP bit STILL cleared on timeout */
    void *mpssOutPtr = nullptr; size_t mpssOutSz = 0;
    assert(smem->getItem(kIOQcomSmemHostMpss, 428u, &mpssOutPtr, &mpssOutSz) == kIOReturnSuccess);
    assert((((IOQcomSmp2pWireItem *)mpssOutPtr)->entries[0].value & kIOQcomSmp2pOutStop) == 0u);
    /* Reload MUST be refused with kIOReturnNotPermitted */
    assert(smp2p->checkReloadSafe(kIOQcomSmp2pEdgeMpss, false) == kIOReturnNotPermitted);
    /* Explicit override succeeds */
    assert(smp2p->checkReloadSafe(kIOQcomSmp2pEdgeMpss, true) == kIOReturnSuccess);

    smp2p->stop(nub); smp2p->free(); smp2p->release(); nub->release();
    apcs->stop(apcsNub); apcs->free(); apcs->release(); apcsNub->release();
    IOQcomSMEM::gInst = nullptr; smem->release();
    printf("PASS: T2/T3/T4 IOQcomSMP2P 4-edge alloc, IRQ/SSR_ACK, callbacks, STOP->STOP_ACK fence\n");
}

static void testT5_OutOfOrderDeps() {
    gBootArgs.clear(); gPendingNotifiers.clear(); gDsp.reset();
    IOQcomSMEM::gInst = nullptr;

    /* Start SMP2P BEFORE both SMEM and APCS */
    auto *nub = makeSmp2pNub();
    auto *smp2p = new IOQcomSMP2P();
    assert(smp2p->init(nullptr) && smp2p->start(nub));
    assert(gPendingNotifiers.size() == 2u);

    IOQcomSmp2pEdgeSnapshot es;
    assert(smp2p->copyEdgeSnapshot(0, &es) == kIOReturnSuccess && !es.outReady);

    /* Publish SMEM first -> still waiting on APCS */
    auto *smem = new IOQcomSMEM(); IOQcomSMEM::gInst = smem; gDsp.smem = smem;
    smem->registerService();
    assert(smp2p->copyEdgeSnapshot(0, &es) == kIOReturnSuccess && !es.outReady);

    /* Publish APCS second -> initWork runs automatically and allocates all 4 edges! */
    auto *apcsNub = makeApcsNub();
    auto *apcs = new TestAPCS(); assert(apcs->init(nullptr) && apcs->start(apcsNub));
    assert(smem->allocCount == 4u && gDsp.totalRings == 0u);
    assert(smp2p->copyEdgeSnapshot(1, &es) == kIOReturnSuccess && es.outReady);

    smp2p->stop(nub); smp2p->free(); smp2p->release(); nub->release();
    apcs->stop(apcsNub); apcs->free(); apcs->release(); apcsNub->release();
    IOQcomSMEM::gInst = nullptr; smem->release();
    printf("PASS: T5 IOQcomSMP2P out-of-order addMatchingNotification to SMEM & APCS\n");
}

int main() {
    testT1_OptOutAndReadOnly();
    testT2_T3_T4_FullProtocolAndFence();
    testT5_OutOfOrderDeps();
    printf("ALL H3 SMP2P TESTS PASSED\n");
    return 0;
}
'''

def run_build(src_smp2p, label, asan=True):
    with tempfile.TemporaryDirectory(prefix=f'mh2lm-h3-{label}-') as td:
        t = Path(td)
        for rel, content in STUBS.items():
            p = t / 'inc' / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        (t / 'bsd/dev').mkdir(parents=True, exist_ok=True)
        (t / 'bsd/dev/sweet_log_level.h').write_text(STUBS['bsd/dev/sweet_log_level.h'])
        arm = t / 'iokit/Kernel/arm'
        arm.mkdir(parents=True, exist_ok=True)
        (arm / 'IOQcomServiceReady.h').write_text(ready_h)
        (arm / 'IOQcomAPCS.h').write_text(apcs_h)
        (arm / 'IOQcomAPCS.cpp').write_text(apcs_cpp)
        (arm / 'IOQcomSMP2P.h').write_text(smp2p_h)
        (arm / 'IOQcomSMP2P.cpp').write_text(src_smp2p)
        (t / 'harness.cpp').write_text(HARNESS)

        cxx = ['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra',
               '-Wno-unused-parameter', '-DARM64_BOARD_CONFIG_MH2LM=1',
               f'-I{arm}', f'-I{t / "inc"}']
        if asan:
            cxx += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        bin_path = t / 'h3_test'
        cmd = cxx + [str(arm / 'IOQcomAPCS.cpp'), str(arm / 'IOQcomSMP2P.cpp'),
                     str(t / 'harness.cpp'), '-o', str(bin_path)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            return False, f'compile failed:\n{res.stderr}'
        env = os.environ.copy()
        env['ASAN_OPTIONS'] = 'detect_leaks=0'
        run = subprocess.run([str(bin_path)], capture_output=True, text=True, env=env, timeout=20)
        return run.returncode == 0, run.stdout + run.stderr

ok, out = run_build(smp2p_cpp, 'baseline', asan=True)
print(out, end='')
if not ok:
    sys.exit('FAIL: H3 baseline ASan/UBSan failed')

MUTATIONS = [
    ('M1-smp2p-wrong-magic',
     '\titem->magic        = kIOQcomSmp2pMagic;\n\titem->localPid     = kIOQcomSmemHostApps;\n\titem->remotePid    = cfg.remotePid;\n\titem->totalEntries = kIOQcomSmp2pMaxEntries;\n\tstrlcpy(item->entries[0].name, "master-kernel", kIOQcomSmp2pMaxEntryName);\n\titem->entries[0].value = 0u;\n\titem->validEntries = 1u;\n\t/* Header & entries must be visible before publishing version=1 (smp2p.c:519). */',
     '\titem->magic        = 0x12345678u;\n\titem->localPid     = kIOQcomSmemHostApps;\n\titem->remotePid    = cfg.remotePid;\n\titem->totalEntries = kIOQcomSmp2pMaxEntries;\n\tstrlcpy(item->entries[0].name, "master-kernel", kIOQcomSmp2pMaxEntryName);\n\titem->entries[0].value = 0u;\n\titem->validEntries = 1u;\n\t/* MUTATED */'),
    ('M2-smp2p-ring-at-boot',
     '\te.outReady = true;\n\t(void)acquireInboundLocked(edgeIdx);\n\treturn kIOReturnSuccess;',
     '\te.outReady = true;\n\t(void)ringEdgeDoorbell(edgeIdx);\n\t(void)acquireInboundLocked(edgeIdx);\n\treturn kIOReturnSuccess;'),
    ('M3-smp2p-skip-readonly-guard',
     '\t/* Read-only mode (sweetsmp2p=1): do not allocate or write SMEM. */\n\tif (fMode < 2u) {',
     '\t/* MUTATED */\n\tif (false) {'),
    ('M4-smp2p-skip-ssr-ack-toggle',
     '\tif (e.ssrAckState) {\n\t\toutFlags |= kIOQcomSmp2pFlagRestartAck;\n\t} else {\n\t\toutFlags &= ~kIOQcomSmp2pFlagRestartAck;\n\t}',
     '\t/* MUTATED: no restart ack bit update */'),
    ('M5-smp2p-skip-stop-bit-set',
     '\trc = updateOutboundBits(edgeIdx, "master-kernel", kIOQcomSmp2pOutStop, kIOQcomSmp2pOutStop, true);',
     '\trc = kIOReturnSuccess;'),
    ('M6-smp2p-skip-stop-bit-clear',
     '\t/* Always clear DSP_STOP back to 0 and ring again (matches qcom_q6v5_request_stop). */\n\t(void)updateOutboundBits(edgeIdx, "master-kernel", kIOQcomSmp2pOutStop, 0u, true);',
     '\t/* MUTATED */'),
    ('M7-smp2p-skip-dirty-latch-on-timeout',
     '\te.stoppedCleanly = gotAck;\n\te.dirtyShutdown  = !gotAck;',
     '\te.stoppedCleanly = gotAck;\n\te.dirtyShutdown  = false;'),
    ('M8-smp2p-reload-allow-dirty',
     '\tif (dirty && !forceOverride) {',
     '\tif (false) {'),
    ('M9-smp2p-reload-allow-stale-running',
     '\t\tif (runningWithoutAck && !forceOverride) {',
     '\t\tif (false) {'),
    ('M10-smp2p-wrong-adsp-apcs-bit',
     '\t{ "adsp",  kIOQcomSmemHostAdsp,     443u,   429u,    kIOQcomApcsBitAdspSmp2p,   190u },',
     '\t{ "adsp",  kIOQcomSmemHostAdsp,     443u,   429u,    kIOQcomApcsBitAdspGlink,   190u },'),
]

def run_mut(item):
    name, old, new = item
    assert old in smp2p_cpp, f'mutation target missing: {name}'
    passed, _ = run_build(smp2p_cpp.replace(old, new, 1), name, asan=False)
    return name, (not passed)

killed = 0
with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
    for name, is_killed in ex.map(run_mut, MUTATIONS):
        if is_killed:
            killed += 1
            print(f'KILLED: {name}')
        else:
            print(f'SURVIVED: {name}')

assert killed == len(MUTATIONS), f'Only {killed}/{len(MUTATIONS)} mutations killed'
print(f'PASS: {killed}/{len(MUTATIONS)} H3 SMP2P mutations killed')
