#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + 10/10 parallel mutation test for Track H4 (IOQcomGLINK):
  - ADT /arm-io/glink (4 edge-rising GIC SPIs: 481/188/202/606) & ADT_DISPCC bit-exact
  - Compiles against REAL IOQcomSMEM.h & IOQcomAPCS.h (strict XNU signature check)
  - T1: sweetglink=0 opt-out & sweetglink=1 read-only mode (0 allocs, 0 rings, 4 SPIs)
  - T2: Full 4-edge SMEM 478/479 alloc + out-of-order addMatchingNotification (0 rings at boot)
  - T3: Full bidirectional GLINK v1 protocol loopback (VERSION/OPEN/INTENT/TX_DATA+CONT/RX_INTENT_REQ/REUSE/CLOSE)
  - T4: 16 KiB FIFO wrap-around stress + TX FIFO full READ_NOTIF backpressure + resetEdge cleanup
  - 10/10 parallel mutations killed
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
    sys.exit('usage: test-mh2lm-h4-glink.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
sys.path.insert(0, str(repo / 'tools'))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# ---- 0. Verify ADT /arm-io/glink & ADT_DISPCC preservation ----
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

assert nodes['glink']['compatible'] == b'qcom,sm8150-glink\0'
assert nodes['glink']['sweet,glink-abi'] == struct.pack('<I', 1)
assert nodes['glink']['interrupt-parent'] == struct.pack('<I', 0x0d)
assert nodes['glink']['interrupts'] == struct.pack('<12I',
    481, 0, 1,
    188, 0, 1,
    202, 0, 1,
    606, 0, 1)

disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
assert not any(n.name == 'glink' for n in disp_arm.children)
print('PASS: ADT /arm-io/glink (4 edge-rising SPIs 481/188/202/606) verified & ADT_DISPCC bit-exact')

glink_h   = (xnu / 'iokit/Kernel/arm/IOQcomGLINK.h').read_text()
glink_cpp = (xnu / 'iokit/Kernel/arm/IOQcomGLINK.cpp').read_text()
smem_h    = (xnu / 'iokit/Kernel/arm/IOQcomSMEM.h').read_text()
apcs_h    = (xnu / 'iokit/Kernel/arm/IOQcomAPCS.h').read_text()
ready_h   = (xnu / 'iokit/Kernel/arm/IOQcomServiceReady.h').read_text()
apcs_cpp  = (xnu / 'iokit/Kernel/arm/IOQcomAPCS.cpp').read_text()
tcsr_h    = (xnu / 'iokit/Kernel/arm/IOQcomTcsrMutex.h').read_text()

# Static invariants
assert 'ml_io_map(' not in glink_cpp
assert 'dsb ld' in glink_cpp
assert 'IOMalloc(' not in glink_cpp and 'IOFree(' not in glink_cpp
assert 'IOMallocData(' in glink_cpp and 'IOFreeData(' in glink_cpp
for line in glink_cpp.splitlines():
    if 'SWEET GLINK:' in line:
        assert len(line) < 230, f'log line too long: {line}'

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
    kIOReturnNoResources = -11,
    kIOReturnNoSpace     = -12,
    kIOReturnNotPermitted= -13,
};
''',
    'IOKit/IOLib.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
extern "C" void IOLog(const char *fmt, ...);
extern "C" void IOSleep(unsigned ms);
inline void *IOMallocData(size_t sz) { return malloc(sz ? sz : 1u); }
inline void IOFreeData(void *p, size_t) { free(p); }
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
inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock(); }
inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { l->m.lock(); return 0; }
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { l->m.unlock(); }
''',
    'IOKit/IOPlatformExpert.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'mach/vm_param.h': '#pragma once\n',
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
#define kIODirectionInOut 0u
#define kIOMapWriteCombineCache 0u
class IOMemoryMap {
public:
    vm_offset_t va; uint64_t pa; size_t len; int ref;
    IOMemoryMap(vm_offset_t v, uint64_t p, size_t l) : va(v), pa(p), len(l), ref(1) {}
    vm_offset_t getVirtualAddress() const { return va; }
    void release() { if (--ref == 0) delete this; }
};
class IOMemoryDescriptor {
public:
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

#define APPLE_KEXT_OVERRIDE override
#define OSDynamicCast(T, x) dynamic_cast<T *>(x)
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() override = default; \
    virtual const char *className() const override { return #cls; }
#define OSDefineMetaClassAndStructors(cls, sup)

class IOService;
class IONotifier : public OSObject {
public:
    bool removed = false;
    void remove() { removed = true; release(); }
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
    std::map<std::string, OSObject *> props;
    std::vector<IODeviceMemory *> mems;
    bool registered = false;
    std::map<int, IOInterruptAction> irqActions;
    std::map<int, OSObject *> irqTargets;
    std::map<int, bool> irqEnabledMap;

    virtual ~IOService() override {
        for (auto &kv : props) kv.second->release();
        for (auto *m : mems) delete m;
    }
    virtual const char *className() const { return "IOService"; }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void free(void) {}
    virtual void registerService(IOOptionBits = 0) {
        registered = true;
        std::string cn = className();
        auto copy = gPendingNotifiers;
        for (auto &pn : copy) {
            if (!pn.notifier->removed && pn.className == cn) {
                pn.handler(pn.target, pn.refCon, this, pn.notifier);
            }
        }
    }
    void setPropObj(const char *k, OSObject *o) {
        auto it = props.find(k);
        if (it != props.end()) it->second->release();
        props[k] = o;
    }
    OSObject *getProperty(const char *k) const {
        auto it = props.find(k);
        return it == props.end() ? nullptr : it->second;
    }
    bool propertyExists(const char *k) const { return props.count(k) != 0; }
    void setProperty(const char *k, unsigned long long v, unsigned bits) {
        uint64_t val = v;
        setPropObj(k, OSData::withBytes(&val, bits / 8));
    }
    void setProperty(const char *k, bool b) {
        uint8_t v = b ? 1 : 0;
        setPropObj(k, OSData::withBytes(&v, 1));
    }
    IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) {
        return idx < mems.size() ? mems[idx] : nullptr;
    }
    IOMemoryMap *mapDeviceMemoryWithIndex(unsigned idx) {
        if (idx >= mems.size()) return nullptr;
        return new IOMemoryMap(mems[idx]->va, mems[idx]->pa, mems[idx]->len);
    }
    IOReturn registerInterrupt(int src, OSObject *target, IOInterruptAction action, void *) {
        irqActions[src] = action;
        irqTargets[src] = target;
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int src) { irqEnabledMap[src] = true; return kIOReturnSuccess; }
    IOReturn disableInterrupt(int src) { irqEnabledMap[src] = false; return kIOReturnSuccess; }
    IOReturn unregisterInterrupt(int src) {
        irqActions.erase(src);
        irqTargets.erase(src);
        irqEnabledMap.erase(src);
        return kIOReturnSuccess;
    }
    static OSDictionary *serviceMatching(const char *name) {
        auto *d = new OSDictionary();
        d->matchClass = name;
        return d;
    }
    static IONotifier *addMatchingNotification(const OSSymbol *, OSDictionary *m,
        IOServiceMatchingNotificationHandler h, void *target, void *refCon) {
        auto *n = new IONotifier();
        n->retain(); /* vector holds a ref until resetEnv() */
        gPendingNotifiers.push_back({m->matchClass, h, target, refCon, n});
        return n;
    }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0ULL) { return nullptr; }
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
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include "IOQcomServiceReady.h"
#include "IOQcomSMEM.h"
#include "IOQcomAPCS.h"
#include "IOQcomGLINK.h"

OSBoolean *kOSBooleanTrue = new OSBoolean();
OSBoolean *kOSBooleanFalse = new OSBoolean();
const OSSymbol *gIOFirstPublishNotification = new OSSymbol();
std::vector<PendingNotifier> gPendingNotifiers;

static std::map<std::string, uint32_t> gBootArgs;
static std::vector<std::string> gLogs;
static uint64_t gNowNs = 1000000ULL;
static std::function<void()> gOnWaitHook;

extern "C" void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gLogs.emplace_back(buf);
}

extern "C" void IOSleep(unsigned ms) {
    gNowNs += (uint64_t)ms * 1000000ULL;
    if (gOnWaitHook) gOnWaitHook();
}

extern "C" int PE_parse_boot_argn(const char *arg, void *ptr, int max_len) {
    auto it = gBootArgs.find(arg);
    if (it == gBootArgs.end()) return 0;
    uint32_t v = it->second;
    memcpy(ptr, &v, (size_t)max_len < sizeof(v) ? (size_t)max_len : sizeof(v));
    return 1;
}

extern "C" uint64_t mach_absolute_time(void) { return gNowNs; }
extern "C" void clock_interval_to_absolutetime_interval(uint32_t iv, uint32_t sc, uint64_t *r) {
    *r = (uint64_t)iv * (uint64_t)sc;
}
extern "C" wait_result_t assert_wait_deadline_with_leeway(event_t, int, int, uint64_t, uint64_t) {
    return THREAD_WAITING;
}
extern "C" wait_result_t thread_block(void (*)(void *, wait_result_t)) {
    gNowNs += 5000000ULL;
    if (gOnWaitHook) gOnWaitHook();
    return THREAD_AWAKENED;
}
extern "C" void thread_wakeup(event_t) {}

/* ---- Mock IOQcomSMEM implementation conforming 100% to REAL IOQcomSMEM.h ---- */
static IOQcomSMEM *gMockSmem = nullptr;
static std::map<std::pair<uint32_t, uint32_t>, std::vector<uint8_t>> gSmemItems;
static uint32_t gSmemAllocCount = 0;

IOQcomSMEM *IOQcomSMEM::copyController(void) {
    if (gMockSmem) gMockSmem->retain();
    return gMockSmem;
}
IONotifier *IOQcomSMEM::watchController(IOQcomSmemReadyCallback cb, void *ctx) {
    return ioQcomWatchService<IOQcomSMEM>("IOQcomSMEM", cb, ctx);
}
bool IOQcomSMEM::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomSMEM::start(IOService *p) { (void)p; gMockSmem = this; registerService(); return true; }
bool IOQcomSMEM::willTerminate(IOService *, IOOptionBits) { return true; }
void IOQcomSMEM::stop(IOService *) { if (gMockSmem == this) gMockSmem = nullptr; }
void IOQcomSMEM::free(void) { if (gMockSmem == this) gMockSmem = nullptr; }
IOReturn IOQcomSMEM::getItem(uint32_t host, uint32_t item, void **ptrOut, size_t *sizeOut, bool) {
    auto it = gSmemItems.find({host, item});
    if (it == gSmemItems.end()) return kIOReturnNotFound;
    if (ptrOut) *ptrOut = it->second.data();
    if (sizeOut) *sizeOut = it->second.size();
    return kIOReturnSuccess;
}
IOReturn IOQcomSMEM::allocItem(uint32_t host, uint32_t item, size_t size, void **ptrOut) {
    auto key = std::make_pair(host, item);
    if (gSmemItems.count(key)) return kIOReturnBusy;
    gSmemItems[key].assign(size, 0u);
    gSmemAllocCount++;
    if (ptrOut) *ptrOut = gSmemItems[key].data();
    return kIOReturnSuccess;
}
IOReturn IOQcomSMEM::copySnapshot(IOQcomSmemSnapshot *out) {
    if (out) memset(out, 0, sizeof(*out));
    return kIOReturnSuccess;
}

/* ---- Helpers ---- */
static bool hasLog(const char *needle) {
    for (const auto &s : gLogs) {
        if (s.find(needle) != std::string::npos) return true;
    }
    return false;
}

static uint32_t align8(uint32_t n) { return (n + 7u) & ~7u; }

/* ---- Simulated Remote DSP GLINK-SMEM Peer ---- */
struct FakeRemoteDsp {
    FakeRemoteDsp(uint16_t p, uint32_t e, IOQcomGLINK *g) : pid(p), edgeIdx(e), glink(g) {}
    uint16_t pid;
    uint32_t edgeIdx;
    IOQcomGLINK *glink;
    IOQcomGlinkWireDesc *desc = nullptr;
    uint8_t *rxFromApps = nullptr; /* APPS TX FIFO (item 479) */
    uint32_t rxFromAppsLen = 0;
    uint8_t *txToApps = nullptr;   /* APPS RX FIFO (item 480) */
    uint32_t txToAppsLen = 16384u;

    bool gotVersion = false;
    bool gotVersionAck = false;
    bool gotReadNotif = false;
    bool gotClose = false;
    bool holdAppsTxDrain = false;
    uint16_t appsLcid = 0;
    uint16_t myRcid = 7;

    struct PeerRxIntent {
        uint32_t id;
        uint32_t size;
        std::vector<uint8_t> buf;
    };
    std::map<uint32_t, PeerRxIntent> myIntents;
    std::vector<std::vector<uint8_t>> receivedFromApps;
    std::vector<std::pair<uint32_t, uint32_t>> appsAdvertisedIntents;
    bool lastIntentReqAck = false;
    bool lastIntentReqGranted = false;
    uint32_t rxDoneReuseCount = 0;
    uint32_t rxDoneNoReuseCount = 0;

    void attach() {
        auto &dvec = gSmemItems[{pid, kIOQcomGlinkSmemItemDesc}];
        auto &tvec = gSmemItems[{pid, kIOQcomGlinkSmemItemTxFifo}];
        assert(dvec.size() == kIOQcomGlinkDescSize);
        assert(tvec.size() == kIOQcomGlinkTxFifoSize);
        desc = (IOQcomGlinkWireDesc *)dvec.data();
        rxFromApps = tvec.data();
        rxFromAppsLen = (uint32_t)tvec.size();
        /* Remote DSP allocates item 480 (DSP -> APPS RX FIFO). */
        auto &rvec = gSmemItems[{pid, kIOQcomGlinkSmemItemRxFifo}];
        rvec.assign(txToAppsLen, 0u);
        txToApps = rvec.data();
    }

    uint32_t appsTxAvail() const {
        uint32_t h = desc->txHead, t = desc->txTail;
        return (h < t) ? ((rxFromAppsLen - t) + h) : (h - t);
    }

    void appsTxPeek(void *dst, uint32_t off, uint32_t len) const {
        uint32_t pos = (desc->txTail + off) % rxFromAppsLen;
        uint32_t first = rxFromAppsLen - pos;
        if (first > len) first = len;
        memcpy(dst, rxFromApps + pos, first);
        if (first < len) memcpy((uint8_t *)dst + first, rxFromApps, len - first);
    }

    void appsTxAdvance(uint32_t n) {
        desc->txTail = (desc->txTail + n) % rxFromAppsLen;
    }

    void sendToAppsRaw(const void *hdr, uint32_t hlen, const void *data, uint32_t dlen, bool ringIrq = true) {
        uint32_t total = align8(hlen + dlen);
        uint32_t h = desc->rxHead;
        auto put = [&](const uint8_t *p, uint32_t n) {
            if (!p || n == 0u) return;
            uint32_t first = txToAppsLen - h;
            if (first > n) first = n;
            memcpy(txToApps + h, p, first);
            if (first < n) memcpy(txToApps, p + first, n - first);
            h = (h + n) % txToAppsLen;
        };
        put((const uint8_t *)hdr, hlen);
        put((const uint8_t *)data, dlen);
        uint32_t pad = total - (hlen + dlen);
        uint8_t z[8] = {0};
        if (pad) put(z, pad);
        desc->rxHead = h;
        if (ringIrq && glink) {
            glink->handleEdgeInterrupt(edgeIdx);
        }
    }

    void sendCmd(uint16_t cmd, uint16_t p1, uint32_t p2, const void *extra = nullptr, uint32_t elen = 0, bool ringIrq = true) {
        IOQcomGlinkWireMsg m{cmd, p1, p2};
        sendToAppsRaw(&m, sizeof(m), extra, elen, ringIrq);
    }

    void advertiseRemoteIntent(uint32_t id, uint32_t sz, bool ringIrq = true) {
        myIntents[id] = {id, sz, {}};
        IOQcomGlinkWireIntentPair pair{sz, id};
        sendCmd(kIOQcomGlinkCmdIntent, myRcid, 1u, &pair, sizeof(pair), ringIrq);
    }

    void drainFromApps() {
        if (holdAppsTxDrain) return;
        while (appsTxAvail() >= sizeof(IOQcomGlinkWireMsg)) {
            IOQcomGlinkWireMsg m;
            appsTxPeek(&m, 0, sizeof(m));
            switch (m.cmd) {
            case kIOQcomGlinkCmdVersion: {
                gotVersion = true;
                appsTxAdvance(8u);
                sendCmd(kIOQcomGlinkCmdVersionAck, m.param1, m.param2, nullptr, 0, false);
                sendCmd(kIOQcomGlinkCmdVersion, kIOQcomGlinkVersion1, kIOQcomGlinkFeatIntentReuse, nullptr, 0, true);
                break;
            }
            case kIOQcomGlinkCmdVersionAck: {
                gotVersionAck = true;
                appsTxAdvance(8u);
                break;
            }
            case kIOQcomGlinkCmdOpen: {
                uint32_t nlen = m.param2;
                appsLcid = m.param1;
                appsTxAdvance(align8((uint32_t)sizeof(m) + nlen));
                sendCmd(kIOQcomGlinkCmdOpenAck, appsLcid, 0u, nullptr, 0, true);
                break;
            }
            case kIOQcomGlinkCmdOpenAck: {
                appsTxAdvance(8u);
                break;
            }
            case kIOQcomGlinkCmdIntent: {
                uint32_t cnt = m.param2;
                for (uint32_t i = 0; i < cnt; ++i) {
                    IOQcomGlinkWireIntentPair p;
                    appsTxPeek(&p, (uint32_t)sizeof(m) + i * (uint32_t)sizeof(p), sizeof(p));
                    appsAdvertisedIntents.push_back({p.iid, p.size});
                }
                appsTxAdvance(align8((uint32_t)sizeof(m) + cnt * (uint32_t)sizeof(IOQcomGlinkWireIntentPair)));
                break;
            }
            case kIOQcomGlinkCmdRxIntentReq: {
                uint32_t reqSz = m.param2;
                appsTxAdvance(8u);
                uint32_t newId = 900u + (uint32_t)myIntents.size();
                advertiseRemoteIntent(newId, reqSz, false);
                sendCmd(kIOQcomGlinkCmdRxIntentReqAck, myRcid, 1u, nullptr, 0, true);
                break;
            }
            case kIOQcomGlinkCmdRxIntentReqAck: {
                lastIntentReqAck = true;
                lastIntentReqGranted = (m.param2 != 0u);
                appsTxAdvance(8u);
                break;
            }
            case kIOQcomGlinkCmdTxData:
            case kIOQcomGlinkCmdTxDataCont: {
                IOQcomGlinkWireDataHdr dh;
                appsTxPeek(&dh, 0, sizeof(dh));
                uint32_t iid = dh.msg.param2;
                auto &intent = myIntents[iid];
                size_t oldSz = intent.buf.size();
                intent.buf.resize(oldSz + dh.chunkSize);
                appsTxPeek(intent.buf.data() + oldSz, sizeof(dh), dh.chunkSize);
                appsTxAdvance(align8((uint32_t)sizeof(dh) + dh.chunkSize));
                if (dh.leftSize == 0u) {
                    receivedFromApps.push_back(intent.buf);
                    intent.buf.clear();
                    sendCmd(kIOQcomGlinkCmdRxDoneWReuse, myRcid, iid, nullptr, 0, true);
                }
                break;
            }
            case kIOQcomGlinkCmdRxDoneWReuse: {
                rxDoneReuseCount++;
                appsTxAdvance(8u);
                break;
            }
            case kIOQcomGlinkCmdRxDone: {
                rxDoneNoReuseCount++;
                appsTxAdvance(8u);
                break;
            }
            case kIOQcomGlinkCmdReadNotif: {
                gotReadNotif = true;
                appsTxAdvance(8u);
                break;
            }
            case kIOQcomGlinkCmdClose: {
                gotClose = true;
                appsTxAdvance(8u);
                sendCmd(kIOQcomGlinkCmdCloseAck, m.param1, 0u, nullptr, 0, true);
                break;
            }
            case kIOQcomGlinkCmdCloseAck: {
                appsTxAdvance(8u);
                break;
            }
            default:
                appsTxAdvance(8u);
                break;
            }
        }
    }
};

struct ApcsMem {
    uint32_t regs[64] = {0};
};

static IOService *makeGlinkProvider(bool withIrq = true) {
    auto *prov = new IOService();
    uint32_t abi = kIOQcomGlinkAbiVersion;
    prov->setPropObj("sweet,glink-abi", OSData::withBytes(&abi, sizeof(abi)));
    if (withIrq) {
        uint32_t dummy = 1;
        prov->setPropObj("IOInterruptSpecifiers", OSData::withBytes(&dummy, sizeof(dummy)));
    }
    return prov;
}

static IOService *makeApcsProvider(ApcsMem *mem) {
    auto *prov = new IOService();
    uint32_t abi = kIOQcomApcsAbiVersion;
    uint32_t off = kIOQcomApcsDefaultIpcOffset;
    prov->setPropObj("sweet,apcs-abi", OSData::withBytes(&abi, sizeof(abi)));
    prov->setPropObj("sweet,apcs-ipc-offset", OSData::withBytes(&off, sizeof(off)));
    prov->mems.push_back(new IODeviceMemory(0x17c00000ULL, 0x1000u, (uintptr_t)mem->regs));
    return prov;
}

/* Custom subclass so we can observe exact APCS doorbell rings and drive FakeRemoteDsp. */
class TestGlink : public IOQcomGLINK {
public:
    std::vector<uint32_t> ringedEdges;
    std::function<void(uint32_t)> onRing;
    IOReturn ringEdgeDoorbell(uint32_t edgeIdx) override {
        ringedEdges.push_back(edgeIdx);
        IOReturn rc = IOQcomGLINK::ringEdgeDoorbell(edgeIdx);
        if (onRing) onRing(edgeIdx);
        return rc;
    }
};

static void resetEnv() {
    gBootArgs.clear();
    gLogs.clear();
    gSmemItems.clear();
    gSmemAllocCount = 0;
    for (auto &pn : gPendingNotifiers) pn.notifier->release();
    gPendingNotifiers.clear();
    gOnWaitHook = nullptr;
    gNowNs = 1000000ULL;
}

int main() {
    /* Verify edge config constants match SM8150 DTSI. */
    assert(IOQcomGLINK::edgeConfig(0)->remotePid == kIOQcomSmemHostMpss);
    assert(IOQcomGLINK::edgeConfig(0)->apcsBit   == kIOQcomApcsBitMpssGlink);
    assert(IOQcomGLINK::edgeConfig(0)->intid     == 481u);
    assert(IOQcomGLINK::edgeConfig(1)->remotePid == kIOQcomSmemHostAdsp);
    assert(IOQcomGLINK::edgeConfig(1)->apcsBit   == kIOQcomApcsBitAdspGlink);
    assert(IOQcomGLINK::edgeConfig(1)->intid     == 188u);
    assert(IOQcomGLINK::edgeConfig(2)->remotePid == kIOQcomSmemHostSlpi);
    assert(IOQcomGLINK::edgeConfig(2)->apcsBit   == kIOQcomApcsBitSlpiGlink);
    assert(IOQcomGLINK::edgeConfig(2)->intid     == 202u);
    assert(IOQcomGLINK::edgeConfig(3)->remotePid == kIOQcomSmemHostCdsp);
    assert(IOQcomGLINK::edgeConfig(3)->apcsBit   == kIOQcomApcsBitCdspGlink);
    assert(IOQcomGLINK::edgeConfig(3)->intid     == 606u);

    /* ---- T1: sweetglink=0 opt-out & sweetglink=1 read-only ---- */
    {
        resetEnv();
        gBootArgs["sweetglink"] = 0u;
        auto *prov = makeGlinkProvider();
        auto *gl = new TestGlink();
        assert(gl->init());
        assert(!gl->start(prov));
        assert(gSmemAllocCount == 0u);
        assert(prov->irqEnabledMap.empty());
        assert(hasLog("detail=boot-arg-disabled writes=0"));
        gl->free(); delete gl;
        prov->release();
    }
    {
        resetEnv();
        gBootArgs["sweetglink"] = 1u;
        ApcsMem apcsMem;
        auto *smem = new IOQcomSMEM(); smem->init(); smem->start(nullptr);
        auto *apcsProv = makeApcsProvider(&apcsMem);
        auto *apcs = new IOQcomAPCS(); apcs->init(); assert(apcs->start(apcsProv));
        auto *prov = makeGlinkProvider();
        auto *gl = new TestGlink();
        assert(gl->init());
        assert(gl->start(prov));
        assert(gSmemAllocCount == 0u);
        assert(gl->ringedEdges.empty());
        assert(apcsMem.regs[3] == 0u);
        for (int i = 0; i < 4; ++i) assert(prov->irqEnabledMap[i]);
        assert(hasLog("planID=H4 phase=ready result=0 mode=1 edges=4 irq=0xf smem=0 rx=0"));
        gl->stop(prov); gl->free(); delete gl;
        apcs->stop(apcsProv); apcs->free(); delete apcs;
        smem->stop(nullptr); smem->free(); delete smem;
        prov->release(); apcsProv->release();
    }
    printf("PASS T1: sweetglink=0 opt-out & sweetglink=1 read-only verified\n");

    /* ---- T2: Out-of-order addMatchingNotification + 4-edge SMEM 478/479 alloc (0 rings) ---- */
    {
        resetEnv();
        ApcsMem apcsMem;
        auto *prov = makeGlinkProvider();
        auto *gl = new TestGlink();
        assert(gl->init());
        assert(gl->start(prov));
        /* Neither SMEM nor APCS exists yet: 0 allocs, not ready-logged. */
        assert(gSmemAllocCount == 0u);
        assert(!hasLog("phase=ready"));

        auto *smem = new IOQcomSMEM(); smem->init(); smem->start(nullptr);
        /* Still waiting on APCS. */
        assert(gSmemAllocCount == 0u);
        assert(!hasLog("phase=ready"));

        auto *apcsProv = makeApcsProvider(&apcsMem);
        auto *apcs = new IOQcomAPCS(); apcs->init(); assert(apcs->start(apcsProv));
        /* Now BOTH matched: 4 edges * (item 478 + item 479) = 8 SMEM allocs, 0 APCS rings! */
        assert(gSmemAllocCount == 8u);
        assert(gl->ringedEdges.empty());
        assert(apcsMem.regs[3] == 0u);
        assert(hasLog("planID=H4 phase=ready result=0 mode=2 edges=4 irq=0xf smem=0xf rx=0 tx-sz=16384 rings=0"));

        for (uint32_t i = 0; i < 4; ++i) {
            IOQcomGlinkEdgeSnapshot sn;
            assert(gl->copyEdgeSnapshot(i, &sn) == kIOReturnSuccess);
            assert(sn.irqEnabled && sn.smemReady && !sn.rxBound && sn.txFifoLen == 16384u);
            assert(sn.txRings == 0u && sn.rxIrqs == 0u);
        }
        gl->stop(prov); gl->free(); delete gl;
        apcs->stop(apcsProv); apcs->free(); delete apcs;
        smem->stop(nullptr); smem->free(); delete smem;
        prov->release(); apcsProv->release();
    }
    printf("PASS T2: out-of-order addMatchingNotification + 4-edge SMEM 478/479 alloc (0 rings)\n");

    /* ---- T3: Bidirectional GLINK v1 Protocol Loopback + Fragmentation + IntentReq + Close ---- */
    {
        resetEnv();
        ApcsMem apcsMem;
        auto *smem = new IOQcomSMEM(); smem->init(); smem->start(nullptr);
        auto *apcsProv = makeApcsProvider(&apcsMem);
        auto *apcs = new IOQcomAPCS(); apcs->init(); assert(apcs->start(apcsProv));
        auto *prov = makeGlinkProvider();
        auto *gl = new TestGlink();
        assert(gl->init());
        assert(gl->start(prov));

        FakeRemoteDsp adsp{kIOQcomSmemHostAdsp, kIOQcomGlinkEdgeAdsp, gl};
        adsp.attach();
        gl->onRing = [&](uint32_t edgeIdx) {
            assert(edgeIdx == kIOQcomGlinkEdgeAdsp);
            /* Verify exact APCS doorbell bit written for ADSP GLINK (bit 8). */
            assert(apcsMem.regs[3] == (1u << kIOQcomApcsBitAdspGlink));
            adsp.drainFromApps();
        };

        /* Register client on "IPCRTR" before remote announces it. */
        struct ClientRec {
            std::vector<std::vector<uint8_t>> rxPkts;
            std::vector<bool> states;
        } client;
        IOQcomGlinkClientOps ops;
        ops.ctx = &client;
        ops.onRx = [](void *ctx, uint32_t edge, const char *name, const void *data, uint32_t len) {
            assert(edge == kIOQcomGlinkEdgeAdsp);
            assert(strcmp(name, "IPCRTR") == 0);
            auto *c = (ClientRec *)ctx;
            c->rxPkts.emplace_back((const uint8_t *)data, (const uint8_t *)data + len);
        };
        ops.onState = [](void *ctx, uint32_t edge, const char *name, bool open) {
            assert(edge == kIOQcomGlinkEdgeAdsp);
            assert(strcmp(name, "IPCRTR") == 0);
            ((ClientRec *)ctx)->states.push_back(open);
        };
        assert(gl->registerChannelClient(kIOQcomGlinkEdgeAdsp, "IPCRTR", &ops, 4u, 4096u) == kIOReturnSuccess);

        /* Start edge: sends VERSION, remote replies VERSION_ACK + VERSION. */
        assert(gl->startEdge(kIOQcomGlinkEdgeAdsp) == kIOReturnSuccess);
        assert(adsp.gotVersion && adsp.gotVersionAck);
        IOQcomGlinkEdgeSnapshot sn;
        assert(gl->copyEdgeSnapshot(kIOQcomGlinkEdgeAdsp, &sn) == kIOReturnSuccess);
        assert(sn.versionAgreed && sn.rxBound && sn.negotiatedFeatures == kIOQcomGlinkFeatIntentReuse);

        /* Remote opens "IPCRTR": GLINK auto-acks + sends local OPEN -> remote sends OPEN_ACK -> GLINK advertises 4 intents + onState(true). */
        const char chName[] = "IPCRTR";
        adsp.sendCmd(kIOQcomGlinkCmdOpen, adsp.myRcid, (uint32_t)sizeof(chName), chName, sizeof(chName), true);
        assert(client.states.size() == 1 && client.states[0] == true);
        assert(adsp.appsAdvertisedIntents.size() == 4u);

        /* Remote advertises one 4096 B intent. */
        adsp.advertiseRemoteIntent(101u, 4096u, true);

        /* Small non-8B-aligned TX packet (37 B). */
        std::vector<uint8_t> p1(37);
        for (size_t i = 0; i < p1.size(); ++i) p1[i] = (uint8_t)(0xA0u + i);
        assert(gl->send(kIOQcomGlinkEdgeAdsp, "IPCRTR", p1.data(), (uint32_t)p1.size()) == kIOReturnSuccess);
        assert(adsp.receivedFromApps.size() == 1 && adsp.receivedFromApps[0] == p1);

        /* Large fragmented TX packet (12,345 B > 8192 B): triggers RX_INTENT_REQ + TX_DATA(8192) + TX_DATA_CONT(4153)! */
        std::vector<uint8_t> p2(12345);
        for (size_t i = 0; i < p2.size(); ++i) p2[i] = (uint8_t)((i * 13u + 7u) & 0xFFu);
        assert(gl->send(kIOQcomGlinkEdgeAdsp, "IPCRTR", p2.data(), (uint32_t)p2.size()) == kIOReturnSuccess);
        assert(adsp.receivedFromApps.size() == 2 && adsp.receivedFromApps[1] == p2);
        assert(gl->copyEdgeSnapshot(kIOQcomGlinkEdgeAdsp, &sn) == kIOReturnSuccess);
        assert(sn.txPackets == 2u && sn.txFragments == 3u);

        /* Remote sends small RX packet on APPS's reusable intent #1 -> RX_DONE_W_REUSE. */
        std::vector<uint8_t> r1(53);
        for (size_t i = 0; i < r1.size(); ++i) r1[i] = (uint8_t)(0x30u + i);
        {
            IOQcomGlinkWireDataHdr dh;
            dh.msg = {(uint16_t)kIOQcomGlinkCmdTxData, adsp.myRcid, adsp.appsAdvertisedIntents[0].first};
            dh.chunkSize = (uint32_t)r1.size();
            dh.leftSize = 0u;
            adsp.sendToAppsRaw(&dh, sizeof(dh), r1.data(), (uint32_t)r1.size(), true);
        }
        assert(client.rxPkts.size() == 1 && client.rxPkts[0] == r1);
        assert(adsp.rxDoneReuseCount == 1u);

        /* Remote requests a 10,000 B intent via RX_INTENT_REQ -> GLINK allocates & advertises -> 2-chunk RX reassembly! */
        adsp.lastIntentReqAck = false;
        adsp.lastIntentReqGranted = false;
        adsp.sendCmd(kIOQcomGlinkCmdRxIntentReq, adsp.myRcid, 10000u, nullptr, 0, true);
        assert(adsp.lastIntentReqAck && adsp.lastIntentReqGranted);
        assert(adsp.appsAdvertisedIntents.size() == 5u);
        uint32_t dynLiid = adsp.appsAdvertisedIntents.back().first;
        assert(adsp.appsAdvertisedIntents.back().second == 10000u);

        std::vector<uint8_t> r2(10000);
        for (size_t i = 0; i < r2.size(); ++i) r2[i] = (uint8_t)((i * 29u + 3u) & 0xFFu);
        {
            IOQcomGlinkWireDataHdr dh1;
            dh1.msg = {(uint16_t)kIOQcomGlinkCmdTxData, adsp.myRcid, dynLiid};
            dh1.chunkSize = 6000u;
            dh1.leftSize = 4000u;
            adsp.sendToAppsRaw(&dh1, sizeof(dh1), r2.data(), 6000u, true);
            assert(client.rxPkts.size() == 1); /* Still reassembling */

            IOQcomGlinkWireDataHdr dh2;
            dh2.msg = {(uint16_t)kIOQcomGlinkCmdTxDataCont, adsp.myRcid, dynLiid};
            dh2.chunkSize = 4000u;
            dh2.leftSize = 0u;
            adsp.sendToAppsRaw(&dh2, sizeof(dh2), r2.data() + 6000u, 4000u, true);
        }
        assert(client.rxPkts.size() == 2 && client.rxPkts[1] == r2);
        assert(adsp.rxDoneNoReuseCount == 1u);

        /* Remote advertises 24 small 512 B intents (> legacy 16-slot limit) + 1 large 8192 B intent at slot 25,
         * plus re-advertises an existing ID to verify dedup; then verify a 7716 B TFTP DATA packet succeeds directly! */
        for (uint32_t k = 0u; k < 24u; ++k) {
            adsp.advertiseRemoteIntent(200u + k, 512u, true);
        }
        adsp.advertiseRemoteIntent(200u, 512u, true); /* duplicate ID must reuse slot */
        adsp.advertiseRemoteIntent(300u, 8192u, true);
        std::vector<uint8_t> pTftp(7716);
        for (size_t i = 0; i < pTftp.size(); ++i) pTftp[i] = (uint8_t)((i * 17u + 5u) & 0xFFu);
        assert(gl->send(kIOQcomGlinkEdgeAdsp, "IPCRTR", pTftp.data(), (uint32_t)pTftp.size()) == kIOReturnSuccess);
        assert(adsp.receivedFromApps.size() == 3 && adsp.receivedFromApps[2] == pTftp);

        /* Remote CLOSE -> GLINK replies CLOSE_ACK & onState(false); local closeChannel -> CLOSE_ACK. */
        adsp.sendCmd(kIOQcomGlinkCmdClose, adsp.myRcid, 0u, nullptr, 0, true);
        assert(client.states.size() == 2 && client.states[1] == false);
        assert(gl->closeChannel(kIOQcomGlinkEdgeAdsp, "IPCRTR") == kIOReturnSuccess);
        assert(adsp.gotClose);

        gl->stop(prov); gl->free(); delete gl;
        apcs->stop(apcsProv); apcs->free(); delete apcs;
        smem->stop(nullptr); smem->free(); delete smem;
        prov->release(); apcsProv->release();
    }
    printf("PASS T3: bidirectional GLINK v1 protocol + fragmentation + dynamic RX_INTENT_REQ + CLOSE\n");

    /* ---- T4: 16 KiB Ring Wrap-Around Stress + TX Backpressure READ_NOTIF + resetEdge ---- */
    {
        resetEnv();
        ApcsMem apcsMem;
        auto *smem = new IOQcomSMEM(); smem->init(); smem->start(nullptr);
        auto *apcsProv = makeApcsProvider(&apcsMem);
        auto *apcs = new IOQcomAPCS(); apcs->init(); assert(apcs->start(apcsProv));
        auto *prov = makeGlinkProvider();
        auto *gl = new TestGlink();
        assert(gl->init());
        assert(gl->start(prov));

        FakeRemoteDsp mpss{kIOQcomSmemHostMpss, kIOQcomGlinkEdgeMpss, gl};
        mpss.attach();
        gl->onRing = [&](uint32_t edgeIdx) {
            assert(edgeIdx == kIOQcomGlinkEdgeMpss);
            mpss.drainFromApps();
        };

        struct T4Client {
            std::vector<std::vector<uint8_t>> rxGot;
            std::vector<bool> states;
        } t4Client;
        IOQcomGlinkClientOps ops;
        ops.ctx = &t4Client;
        ops.onRx = [](void *ctx, uint32_t, const char *, const void *d, uint32_t n) {
            ((T4Client *)ctx)->rxGot.emplace_back((const uint8_t *)d, (const uint8_t *)d + n);
        };
        ops.onState = [](void *ctx, uint32_t, const char *, bool open) {
            ((T4Client *)ctx)->states.push_back(open);
        };
        assert(gl->registerChannelClient(kIOQcomGlinkEdgeMpss, "IPCRTR", &ops, 4u, 4096u) == kIOReturnSuccess);
        assert(gl->startEdge(kIOQcomGlinkEdgeMpss) == kIOReturnSuccess);
        const char nm[] = "IPCRTR";
        mpss.sendCmd(kIOQcomGlinkCmdOpen, mpss.myRcid, sizeof(nm), nm, sizeof(nm), true);
        mpss.advertiseRemoteIntent(55u, 4096u, true);

        /* Wrap-around stress: 25 packets of 1,777 B (>44 KiB, crosses 16 KiB ring ~3x both ways!). */
        for (int round = 0; round < 25; ++round) {
            std::vector<uint8_t> pkt(1777);
            for (size_t i = 0; i < pkt.size(); ++i) pkt[i] = (uint8_t)((round * 31u + i) & 0xFFu);
            assert(gl->send(kIOQcomGlinkEdgeMpss, "IPCRTR", pkt.data(), (uint32_t)pkt.size()) == kIOReturnSuccess);
            assert(mpss.receivedFromApps.back() == pkt);

            IOQcomGlinkWireDataHdr dh;
            dh.msg = {(uint16_t)kIOQcomGlinkCmdTxData, mpss.myRcid, mpss.appsAdvertisedIntents[round % 4].first};
            dh.chunkSize = (uint32_t)pkt.size();
            dh.leftSize = 0u;
            mpss.sendToAppsRaw(&dh, sizeof(dh), pkt.data(), (uint32_t)pkt.size(), true);
            assert(t4Client.rxGot.back() == pkt);
        }

        /* TX FIFO full backpressure: artificially fill TX FIFO (leave 16 B free = reserve only),
           hold remote drain, verify GLINK emits CMD_READ_NOTIF in reserved 8 B slot and completes after drain! */
        mpss.holdAppsTxDrain = true;
        mpss.gotReadNotif = false;
        /* Position tail just 16 bytes ahead of head -> rawAvail = 16 (8 full reserve + 8 blocked reserve -> avail=0!). */
        mpss.desc->txHead = 1024u;
        mpss.desc->txTail = 1040u;
        gOnWaitHook = [&]() {
            /* Check that GLINK advanced txHead by 8 bytes with READ_NOTIF! */
            assert(mpss.desc->txHead == 1032u);
            IOQcomGlinkWireMsg rn;
            memcpy(&rn, mpss.rxFromApps + 1024u, sizeof(rn));
            assert(rn.cmd == kIOQcomGlinkCmdReadNotif);
            /* Now simulate remote draining FIFO completely and ringing IRQ. */
            mpss.desc->txTail = mpss.desc->txHead;
            mpss.holdAppsTxDrain = false;
            mpss.gotReadNotif = true;
            gl->handleEdgeInterrupt(kIOQcomGlinkEdgeMpss);
        };
        std::vector<uint8_t> bp(128, 0x5Au);
        assert(gl->send(kIOQcomGlinkEdgeMpss, "IPCRTR", bp.data(), (uint32_t)bp.size()) == kIOReturnSuccess);
        assert(mpss.gotReadNotif);
        assert(mpss.receivedFromApps.back() == bp);
        gOnWaitHook = nullptr;

        /* resetEdge cleans up intents, notifies clients onState(false), and resets pointers. */
        size_t beforeResetIntents = mpss.appsAdvertisedIntents.size();
        size_t beforeStates = t4Client.states.size();
        assert(gl->resetEdge(kIOQcomGlinkEdgeMpss) == kIOReturnSuccess);
        assert(t4Client.states.size() == beforeStates + 1u && t4Client.states.back() == false);
        IOQcomGlinkEdgeSnapshot sn;
        assert(gl->copyEdgeSnapshot(kIOQcomGlinkEdgeMpss, &sn) == kIOReturnSuccess);
        assert(sn.inReset && !sn.versionAgreed && !sn.rxBound && sn.openChannels == 0u);
        assert(mpss.desc->txHead == 0u && mpss.desc->rxTail == 0u);
        /* Restart edge after DSP reboot: must cleanly re-negotiate VERSION and re-advertise 4 fresh intents! */
        mpss.desc->txTail = 0u;
        mpss.desc->rxHead = 0u;
        assert(gl->startEdge(kIOQcomGlinkEdgeMpss) == kIOReturnSuccess);
        mpss.sendCmd(kIOQcomGlinkCmdOpen, mpss.myRcid, sizeof(nm), nm, sizeof(nm), true);
        assert(mpss.appsAdvertisedIntents.size() == beforeResetIntents + 4u);

        /* ---- T5: Re-entrant send() inside onRx MUST NOT recursively invoke onRx! ---- */
        {
            struct ReentrantState {
                TestGlink *gl;
                FakeRemoteDsp *mpss;
                int depth = 0;
                int maxDepth = 0;
                std::vector<std::vector<uint8_t>> got;
            } rs{gl, &mpss, 0, 0, {}};

            IOQcomGlinkClientOps rops;
            rops.ctx = &rs;
            rops.onState = nullptr;
            rops.onRx = [](void *ctx, uint32_t edgeIdx, const char *chName, const void *d, uint32_t n) {
                auto *st = (ReentrantState *)ctx;
                st->depth++;
                if (st->depth > st->maxDepth) st->maxDepth = st->depth;
                st->got.emplace_back((const uint8_t *)d, (const uint8_t *)d + n);
                if (st->got.size() == 1u) {
                    /* Queue a second RX packet ahead of the remote intent grant before calling send()! */
                    std::vector<uint8_t> reply(64, 0xCCu);
                    uint32_t liid2 = st->mpss->appsAdvertisedIntents.back().first;
                    std::vector<uint8_t> secondPkt(32, 0xBBu);
                    IOQcomGlinkWireDataHdr dh2;
                    dh2.msg = {(uint16_t)kIOQcomGlinkCmdTxData, st->mpss->myRcid, liid2};
                    dh2.chunkSize = (uint32_t)secondPkt.size();
                    dh2.leftSize = 0u;
                    /* Write 2nd TX_DATA without ringing IRQ yet; send() will pump RX while waiting for intent! */
                    st->mpss->sendToAppsRaw(&dh2, sizeof(dh2), secondPkt.data(), (uint32_t)secondPkt.size(), false);
                    /* Now send a packet larger than existing intents -> forces RX_INTENT_REQ + processEdgeRx() inside send()! */
                    std::vector<uint8_t> bigReply(5000, 0xDDu);
                    assert(st->gl->send(edgeIdx, chName, bigReply.data(), (uint32_t)bigReply.size()) == kIOReturnSuccess);
                }
                st->depth--;
            };
            assert(gl->registerChannelClient(kIOQcomGlinkEdgeMpss, "IPCRTR", &rops, 4u, 4096u) == kIOReturnSuccess);
            std::vector<uint8_t> firstPkt(32, 0xAAu);
            IOQcomGlinkWireDataHdr dh1;
            dh1.msg = {(uint16_t)kIOQcomGlinkCmdTxData, mpss.myRcid, mpss.appsAdvertisedIntents[mpss.appsAdvertisedIntents.size() - 2].first};
            dh1.chunkSize = (uint32_t)firstPkt.size();
            dh1.leftSize = 0u;
            mpss.sendToAppsRaw(&dh1, sizeof(dh1), firstPkt.data(), (uint32_t)firstPkt.size(), true);
            assert(rs.got.size() == 2u);
            assert(rs.got[0] == firstPkt);
            assert(rs.got[1] == std::vector<uint8_t>(32, 0xBBu));
            assert(rs.maxDepth == 1); /* Zero synchronous re-entry into onRx! */
        }

        gl->stop(prov); gl->free(); delete gl;
        apcs->stop(apcsProv); apcs->free(); delete apcs;
        smem->stop(nullptr); smem->free(); delete smem;
        prov->release(); apcsProv->release();
    }
    printf("PASS T4+T5: 16 KiB ring wrap-around + TX backpressure + resetEdge + non-reentrant deliverQ\n");
    resetEnv();
    return 0;
}
'''

def run_build_and_test(src_glink_cpp: str, tag: str) -> tuple[bool, str]:
    with tempfile.TemporaryDirectory(prefix=f'h4_{tag}_') as td:
        t = Path(td)
        for rel, content in STUBS.items():
            p = t / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        arm_dir = t / 'iokit/Kernel/arm'
        arm_dir.mkdir(parents=True, exist_ok=True)
        (arm_dir / 'IOQcomTcsrMutex.h').write_text(tcsr_h)
        (arm_dir / 'IOQcomServiceReady.h').write_text(ready_h)
        (arm_dir / 'IOQcomSMEM.h').write_text(smem_h)
        (arm_dir / 'IOQcomAPCS.h').write_text(apcs_h)
        (arm_dir / 'IOQcomAPCS.cpp').write_text(apcs_cpp)
        (arm_dir / 'IOQcomGLINK.h').write_text(glink_h)
        (arm_dir / 'IOQcomGLINK.cpp').write_text(src_glink_cpp)
        (arm_dir / 'harness.cpp').write_text(HARNESS)

        bin_path = t / 'test_h4'
        cmd = [
            'clang++', '-std=c++17', '-O1', '-g',
            '-Wall', '-Wextra', '-Werror',
            '-Wshorten-64-to-32', '-Wimplicit-int-conversion',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_MH2LM=1',
            '-I', str(t), '-I', str(arm_dir),
            str(arm_dir / 'IOQcomAPCS.cpp'),
            str(arm_dir / 'IOQcomGLINK.cpp'),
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

ok, out = run_build_and_test(glink_cpp, 'baseline')
if not ok:
    sys.exit(out)
print(out.strip())

# ---- Parallel Mutation Testing (10/10 killed) ----
MUTATIONS = [
    ('M1_wrong_adsp_intid',
     '{ "adsp",  kIOQcomSmemHostAdsp, kIOQcomApcsBitAdspGlink,  188u },',
     '{ "adsp",  kIOQcomSmemHostAdsp, kIOQcomApcsBitAdspGlink,  189u },'),
    ('M2_wrong_apcs_bit',
     '{ "adsp",  kIOQcomSmemHostAdsp, kIOQcomApcsBitAdspGlink,  188u },',
     '{ "adsp",  kIOQcomSmemHostAdsp, kIOQcomApcsBitCdspGlink,  188u },'),
    ('M3_no_bootarg_disable',
     'if (mode == 0u) {',
     'if (mode == 99u) {'),
    ('M4_ro_mode_allocs',
     'if (fMode < 2u) {',
     'if (fMode < 1u) {'),
    ('M5_break_wrap_around',
     '*headInOut = (head + n) % fifoLen;',
     '*headInOut = (head + n);'),
    ('M6_break_fragmentation',
     'dhdr.msg.cmd    = firstChunk ? (uint16_t)kIOQcomGlinkCmdTxData\n\t\t\t\t                             : (uint16_t)kIOQcomGlinkCmdTxDataCont;',
     'dhdr.msg.cmd    = (uint16_t)kIOQcomGlinkCmdTxData;'),
    ('M7_skip_read_notif',
     'IOQcomGlinkWireMsg rn = { (uint16_t)kIOQcomGlinkCmdReadNotif, 0u, 0u };',
     'IOQcomGlinkWireMsg rn = { (uint16_t)kIOQcomGlinkCmdSignals, 0u, 0u };'),
    ('M8_break_intent_req',
     'ack.param2 = granted ? 1u : 0u;',
     'ack.param2 = 0u;'),
    ('M9_skip_rx_done_reuse',
     'bool reuse = li->reuse && ((e.features & kIOQcomGlinkFeatIntentReuse) != 0u);',
     'bool reuse = false;'),
    ('M10_leak_on_reset',
     'freeChannelIntentsLocked(&e.channels[i]);',
     '/* mutated: skip freeChannelIntentsLocked */'),
    ('M11_break_deliver_reentrancy_guard',
     'if (e.deliverRunning || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {',
     'if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {'),
    ('M12_skip_reset_onstate_false',
     'closed[i].onState(closed[i].ctx, edgeIdx, closed[i].name, false);',
     '/* mutated: skip onState(false) on resetEdge */'),
]

for name, old, new in MUTATIONS:
    assert old in glink_cpp, f'mutation {name} target not found'

def run_mut(item):
    name, old, new = item
    ok_m, _ = run_build_and_test(glink_cpp.replace(old, new, 1), name)
    return name, not ok_m

with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
    results = list(ex.map(run_mut, MUTATIONS))

survived = [n for n, killed in results if not killed]
if survived:
    sys.exit(f'MUTATION SURVIVED: {survived}')
print(f'PASS: {len(MUTATIONS)}/{len(MUTATIONS)} parallel mutations killed (ASan/UBSan + real IOQcomSMEM/APCS headers)')
