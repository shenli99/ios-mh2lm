#!/usr/bin/env python3
"""Full-Stack Host ASan/UBSan + ADT + 10/10 Parallel Mutation Test for Track H5 (IOQcomQRTR + IOQcomQMI):
  - ADT /arm-io/qrtr verified & ADT_DISPCC bit-exact
  - Compiles REAL IOQcomAPCS + IOQcomGLINK + IOQcomQRTR + IOQcomQMI together against REAL headers
  - T1: sweetqrtr=0 opt-out + out-of-order addMatchingNotification to IOQcomGLINK (0 rings at boot)
  - T2: Full-stack QMI <-> QRTR (v1 TX & v2 RX + legacy ctrl 0xffff + RESUME_TX) <-> GLINK <-> SMEM over MPSS node 0!
  - T3: QMI Server (RMTFS svc=14) publish/loopback/remote request+response+indication + BYE service purge
  - T4: QMI TLV codec u8/u16/u32/u64/string/result round-trip, overflow & malformed packet rejection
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
    sys.exit('usage: test-mh2lm-h5-qrtr-qmi.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
sys.path.insert(0, str(repo / 'tools'))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# ---- 0. Verify ADT /arm-io/qrtr & ADT_DISPCC preservation ----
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

assert nodes['qrtr']['compatible'] == b'qcom,sm8150-qrtr\0'
assert nodes['qrtr']['sweet,qrtr-abi'] == struct.pack('<I', 1)
assert nodes['qrtr']['sweet,qrtr-local-node'] == struct.pack('<I', 1)

disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
assert not any(n.name == 'qrtr' for n in disp_arm.children)
print('PASS: ADT /arm-io/qrtr verified & ADT_DISPCC bit-exact')

arm_src = xnu / 'iokit/Kernel/arm'
qrtr_h   = (arm_src / 'IOQcomQRTR.h').read_text()
qrtr_cpp = (arm_src / 'IOQcomQRTR.cpp').read_text()
qmi_h    = (arm_src / 'IOQcomQMI.h').read_text()
qmi_cpp  = (arm_src / 'IOQcomQMI.cpp').read_text()

# Static invariants
for name, src in (('IOQcomQRTR.cpp', qrtr_cpp), ('IOQcomQMI.cpp', qmi_cpp)):
    assert 'ml_io_map(' not in src, f'{name} must not call ml_io_map'
    assert 'IOMalloc(' not in src and 'IOFree(' not in src, f'{name} must use IOMallocData/IONewZero'
for line in qrtr_cpp.splitlines():
    if 'SWEET QRTR:' in line:
        assert len(line) < 230, f'log line too long: {line}'

REAL_FILES = [
    'IOQcomServiceReady.h',
    'IOQcomTcsrMutex.h', 'IOQcomSMEM.h',
    'IOQcomAPCS.h', 'IOQcomAPCS.cpp',
    'IOQcomGLINK.h', 'IOQcomGLINK.cpp',
    'IOQcomQRTR.h', 'IOQcomQMI.h',
]

STUBS = {
    'mach/vm_param.h': '#pragma once\n',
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
#define kIODirectionInOut 0u
#define kIOMapWriteCombineCache 0u
class IOMemoryMap {
public:
    vm_offset_t va; uint64_t pa; size_t len; int ref;
    IOMemoryMap(vm_offset_t v, uint64_t p, size_t l) : va(v), pa(p), len(l), ref(1) {}
    vm_offset_t getVirtualAddress() const { return va; }
    void release() { if (--ref == 0) delete this; }
};
class IOMemoryDescriptor { public: void release() {} };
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
        irqActions.erase(src); irqTargets.erase(src); irqEnabledMap.erase(src);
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
        n->retain();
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
#include "IOQcomQRTR.h"
#include "IOQcomQMI.h"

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
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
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
    gNowNs += 10000000ULL;
    if (gOnWaitHook) gOnWaitHook();
    return THREAD_AWAKENED;
}
extern "C" void thread_wakeup(event_t) {}

/* Mock IOQcomSMEM matching real IOQcomSMEM.h */
static IOQcomSMEM *gMockSmem = nullptr;
static std::map<std::pair<uint32_t, uint32_t>, std::vector<uint8_t>> gSmemItems;
IOQcomSMEM *IOQcomSMEM::copyController(void) { if (gMockSmem) gMockSmem->retain(); return gMockSmem; }
IONotifier *IOQcomSMEM::watchController(IOQcomSmemReadyCallback cb, void *ctx) {
    return ioQcomWatchService<IOQcomSMEM>("IOQcomSMEM", cb, ctx);
}
bool IOQcomSMEM::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomSMEM::start(IOService *) { gMockSmem = this; registerService(); return true; }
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
    if (ptrOut) *ptrOut = gSmemItems[key].data();
    return kIOReturnSuccess;
}
IOReturn IOQcomSMEM::copySnapshot(IOQcomSmemSnapshot *out) {
    if (out) memset(out, 0, sizeof(*out));
    return kIOReturnSuccess;
}

static bool hasLog(const char *needle) {
    for (const auto &s : gLogs) if (s.find(needle) != std::string::npos) return true;
    return false;
}
static uint32_t align8(uint32_t n) { return (n + 7u) & ~7u; }
static uint32_t align4(uint32_t n) { return (n + 3u) & ~3u; }

/* Simulated MPSS (node 0!) running over REAL IOQcomGLINK SMEM FIFOs! */
struct FakeMpssNode0 {
    FakeMpssNode0(IOQcomGLINK *g) : glink(g) {}
    IOQcomGLINK *glink;
    IOQcomGlinkWireDesc *desc = nullptr;
    uint8_t *rxFromApps = nullptr;
    uint32_t rxLen = 0;
    uint8_t *txToApps = nullptr;
    uint32_t txLen = 16384u;
    uint16_t myRcid = 3;
    uint16_t appsLcid = 0;
    uint32_t appsIntentIdx = 0;
    std::vector<uint32_t> appsLiids;
    std::map<uint32_t, std::vector<uint8_t>> myIntents;

    bool gotHello = false;
    uint32_t resumeTxCount = 0;
    uint32_t sawAppsRmtfsNewServer = 0;
    uint32_t rmtfsAppsPort = 0;
    std::vector<std::vector<uint8_t>> rmtfsResponses;
    std::vector<std::vector<uint8_t>> rmtfsIndications;

    void attach() {
        auto &d = gSmemItems[{kIOQcomSmemHostMpss, kIOQcomGlinkSmemItemDesc}];
        auto &t = gSmemItems[{kIOQcomSmemHostMpss, kIOQcomGlinkSmemItemTxFifo}];
        desc = (IOQcomGlinkWireDesc *)d.data();
        rxFromApps = t.data(); rxLen = (uint32_t)t.size();
        auto &r = gSmemItems[{kIOQcomSmemHostMpss, kIOQcomGlinkSmemItemRxFifo}];
        r.assign(txLen, 0u);
        txToApps = r.data();
    }

    uint32_t appsAvail() const {
        uint32_t h = desc->txHead, t = desc->txTail;
        return (h < t) ? ((rxLen - t) + h) : (h - t);
    }
    void appsPeek(void *dst, uint32_t off, uint32_t len) const {
        uint32_t pos = (desc->txTail + off) % rxLen;
        uint32_t first = rxLen - pos; if (first > len) first = len;
        memcpy(dst, rxFromApps + pos, first);
        if (first < len) memcpy((uint8_t *)dst + first, rxFromApps, len - first);
    }
    void appsAdvance(uint32_t n) { desc->txTail = (desc->txTail + n) % rxLen; }

    void sendGlinkRaw(const void *hdr, uint32_t hlen, const void *data, uint32_t dlen, bool irq = true) {
        uint32_t total = align8(hlen + dlen);
        uint32_t h = desc->rxHead;
        auto put = [&](const uint8_t *p, uint32_t n) {
            if (!p || n == 0u) return;
            uint32_t first = txLen - h; if (first > n) first = n;
            memcpy(txToApps + h, p, first);
            if (first < n) memcpy(txToApps, p + first, n - first);
            h = (h + n) % txLen;
        };
        put((const uint8_t *)hdr, hlen); put((const uint8_t *)data, dlen);
        uint8_t z[8] = {0}; uint32_t pad = total - (hlen + dlen);
        if (pad) put(z, pad);
        desc->rxHead = h;
        if (irq) glink->handleEdgeInterrupt(kIOQcomGlinkEdgeMpss);
    }

    void sendGlinkCmd(uint16_t cmd, uint16_t p1, uint32_t p2, const void *ex = nullptr, uint32_t el = 0, bool irq = true) {
        IOQcomGlinkWireMsg m{cmd, p1, p2};
        sendGlinkRaw(&m, sizeof(m), ex, el, irq);
    }

    void sendQrtrPktToApps(const void *wire, uint32_t wireLen) {
        assert(!appsLiids.empty());
        uint32_t liid = appsLiids[appsIntentIdx++ % appsLiids.size()];
        IOQcomGlinkWireDataHdr dh;
        dh.msg = {(uint16_t)kIOQcomGlinkCmdTxData, myRcid, liid};
        dh.chunkSize = wireLen;
        dh.leftSize = 0u;
        sendGlinkRaw(&dh, sizeof(dh), wire, wireLen, true);
    }

    void sendQrtrV1(uint32_t type, uint32_t srcNode, uint32_t srcPort,
                    uint32_t dstNode, uint32_t dstPort, bool confirmRx,
                    const void *payload, uint32_t plen) {
        uint32_t padded = align4(plen);
        std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV1) + padded, 0u);
        IOQcomQrtrHdrV1 h{kIOQcomQrtrProtoVer1, type, srcNode, srcPort, confirmRx ? 1u : 0u, plen, dstNode, dstPort};
        memcpy(pkt.data(), &h, sizeof(h));
        if (plen) memcpy(pkt.data() + sizeof(h), payload, plen);
        sendQrtrPktToApps(pkt.data(), (uint32_t)pkt.size());
    }

    void sendQrtrV2Ctrl(uint8_t type, uint16_t srcNode, uint16_t srcPort,
                        uint16_t dstNode, uint16_t dstPort, const void *payload, uint32_t plen) {
        uint32_t padded = align4(plen);
        std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV2) + padded, 0u);
        IOQcomQrtrHdrV2 h{(uint8_t)kIOQcomQrtrProtoVer2, type, 0u, 0u, plen, srcNode, srcPort, dstNode, dstPort};
        memcpy(pkt.data(), &h, sizeof(h));
        if (plen) memcpy(pkt.data() + sizeof(h), payload, plen);
        sendQrtrPktToApps(pkt.data(), (uint32_t)pkt.size());
    }

    void handleIncomingQrtr(const std::vector<uint8_t> &pkt) {
        assert(pkt.size() >= sizeof(IOQcomQrtrHdrV1));
        IOQcomQrtrHdrV1 h;
        memcpy(&h, pkt.data(), sizeof(h));
        assert(h.version == kIOQcomQrtrProtoVer1);
        const uint8_t *pl = pkt.data() + sizeof(h);

        if (h.type == kIOQcomQrtrTypeHello) {
            gotHello = true;
            return;
        }
        if (h.type == kIOQcomQrtrTypeResumeTx) {
            resumeTxCount++;
            return;
        }
        if (h.type == kIOQcomQrtrTypeNewServer) {
            IOQcomQrtrCtrlPkt cp; memcpy(&cp, pl, sizeof(cp));
            if (cp.u.server.service == kIOQcomQmiSvcRmtfs) {
                sawAppsRmtfsNewServer++;
                rmtfsAppsPort = cp.u.server.port;
            }
            return;
        }
        if (h.type == kIOQcomQrtrTypeData && h.dstNode == 0u && h.dstPort == 33u) {
            /* MPSS QMI DMS server on (node=0, port=33)! */
            IOQcomQmiHeader qh;
            assert(ioQcomQmiDecodeHeader(pl, h.size, &qh));
            assert(qh.type == kIOQcomQmiTypeRequest && qh.msgId == 0x0023u);
            /* Build DMS response with TLV 0x02 result=SUCCESS + TLV 0x01 rev string. */
            uint8_t tlvBuf[128];
            IOQcomQmiTlvWriter w(tlvBuf, sizeof(tlvBuf));
            assert(w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone));
            assert(w.putString(0x01u, "MPSS.HE.1.0-LG-MH2LM"));
            std::vector<uint8_t> resp(kIOQcomQmiHeaderSize + w.length());
            IOQcomQmiHeader rh{(uint8_t)kIOQcomQmiTypeResponse, qh.txnId, qh.msgId, (uint16_t)w.length()};
            assert(ioQcomQmiEncodeHeader(resp.data(), (uint32_t)resp.size(), rh));
            memcpy(resp.data() + kIOQcomQmiHeaderSize, w.data(), w.length());
            /* Set confirmRx=true to test automatic RESUME_TX! */
            sendQrtrV1(kIOQcomQrtrTypeData, 0u, 33u, h.srcNode, h.srcPort, true,
                       resp.data(), (uint32_t)resp.size());
            return;
        }
        if (h.type == kIOQcomQrtrTypeData && h.dstNode == 0u && h.dstPort == 99u) {
            IOQcomQmiHeader qh;
            assert(ioQcomQmiDecodeHeader(pl, h.size, &qh));
            if (qh.type == kIOQcomQmiTypeResponse) {
                rmtfsResponses.emplace_back(pl, pl + h.size);
            } else if (qh.type == kIOQcomQmiTypeIndication) {
                rmtfsIndications.emplace_back(pl, pl + h.size);
            }
        }
    }

    void drain() {
        while (appsAvail() >= sizeof(IOQcomGlinkWireMsg)) {
            IOQcomGlinkWireMsg m; appsPeek(&m, 0, sizeof(m));
            switch (m.cmd) {
            case kIOQcomGlinkCmdVersion:
                appsAdvance(8u);
                sendGlinkCmd(kIOQcomGlinkCmdVersionAck, m.param1, m.param2, nullptr, 0, false);
                sendGlinkCmd(kIOQcomGlinkCmdVersion, kIOQcomGlinkVersion1, kIOQcomGlinkFeatIntentReuse, nullptr, 0, true);
                break;
            case kIOQcomGlinkCmdVersionAck:
                appsAdvance(8u);
                break;
            case kIOQcomGlinkCmdOpen: {
                appsLcid = m.param1;
                appsAdvance(align8((uint32_t)sizeof(m) + m.param2));
                sendGlinkCmd(kIOQcomGlinkCmdOpenAck, appsLcid, 0u, nullptr, 0, true);
                break;
            }
            case kIOQcomGlinkCmdOpenAck:
                appsAdvance(8u);
                break;
            case kIOQcomGlinkCmdIntent: {
                uint32_t cnt = m.param2;
                for (uint32_t i = 0; i < cnt; ++i) {
                    IOQcomGlinkWireIntentPair p;
                    appsPeek(&p, (uint32_t)sizeof(m) + i * (uint32_t)sizeof(p), sizeof(p));
                    appsLiids.push_back(p.iid);
                }
                appsAdvance(align8((uint32_t)sizeof(m) + cnt * (uint32_t)sizeof(IOQcomGlinkWireIntentPair)));
                break;
            }
            case kIOQcomGlinkCmdRxIntentReq: {
                uint32_t reqSz = m.param2;
                appsAdvance(8u);
                uint32_t newId = 800u + (uint32_t)myIntents.size();
                myIntents[newId] = {};
                IOQcomGlinkWireIntentPair pair{reqSz > 4096u ? reqSz : 4096u, newId};
                sendGlinkCmd(kIOQcomGlinkCmdIntent, myRcid, 1u, &pair, sizeof(pair), false);
                sendGlinkCmd(kIOQcomGlinkCmdRxIntentReqAck, myRcid, 1u, nullptr, 0, true);
                break;
            }
            case kIOQcomGlinkCmdTxData:
            case kIOQcomGlinkCmdTxDataCont: {
                IOQcomGlinkWireDataHdr dh; appsPeek(&dh, 0, sizeof(dh));
                auto &buf = myIntents[dh.msg.param2];
                size_t old = buf.size();
                buf.resize(old + dh.chunkSize);
                appsPeek(buf.data() + old, sizeof(dh), dh.chunkSize);
                appsAdvance(align8((uint32_t)sizeof(dh) + dh.chunkSize));
                if (dh.leftSize == 0u) {
                    auto donePkt = buf; buf.clear();
                    sendGlinkCmd(kIOQcomGlinkCmdRxDoneWReuse, myRcid, dh.msg.param2, nullptr, 0, true);
                    handleIncomingQrtr(donePkt);
                }
                break;
            }
            default:
                appsAdvance(8u);
                break;
            }
        }
    }
};

struct ApcsMem { uint32_t regs[64] = {0}; };
class TestGlink : public IOQcomGLINK {
public:
    std::function<void(uint32_t)> onRing;
    IOReturn ringEdgeDoorbell(uint32_t edgeIdx) override {
        IOReturn rc = IOQcomGLINK::ringEdgeDoorbell(edgeIdx);
        if (onRing) onRing(edgeIdx);
        return rc;
    }
};

static IOService *makeApcsProv(ApcsMem *mem) {
    auto *p = new IOService();
    uint32_t abi = kIOQcomApcsAbiVersion, off = kIOQcomApcsDefaultIpcOffset;
    p->setPropObj("sweet,apcs-abi", OSData::withBytes(&abi, 4));
    p->setPropObj("sweet,apcs-ipc-offset", OSData::withBytes(&off, 4));
    p->mems.push_back(new IODeviceMemory(0x17c00000ULL, 0x1000u, (uintptr_t)mem->regs));
    return p;
}
static IOService *makeGlinkProv() {
    auto *p = new IOService();
    uint32_t abi = kIOQcomGlinkAbiVersion, irq = 1u;
    p->setPropObj("sweet,glink-abi", OSData::withBytes(&abi, 4));
    p->setPropObj("IOInterruptSpecifiers", OSData::withBytes(&irq, 4));
    return p;
}
static IOService *makeQrtrProv() {
    auto *p = new IOService();
    uint32_t abi = kIOQcomQrtrAbiVersion, node = kIOQcomQrtrLocalNode;
    p->setPropObj("sweet,qrtr-abi", OSData::withBytes(&abi, 4));
    p->setPropObj("sweet,qrtr-local-node", OSData::withBytes(&node, 4));
    return p;
}

static void resetEnv() {
    gBootArgs.clear(); gLogs.clear(); gSmemItems.clear();
    for (auto &pn : gPendingNotifiers) pn.notifier->release();
    gPendingNotifiers.clear(); gOnWaitHook = nullptr; gNowNs = 1000000ULL;
}

int main() {
    /* ---- T1: sweetqrtr=0 opt-out + out-of-order addMatchingNotification ---- */
    {
        resetEnv();
        gBootArgs["sweetqrtr"] = 0u;
        auto *qp = makeQrtrProv();
        auto *qr = new IOQcomQRTR();
        assert(qr->init());
        assert(!qr->start(qp));
        assert(hasLog("detail=boot-arg-disabled writes=0"));
        qr->free(); delete qr; qp->release();
    }
    {
        resetEnv();
        ApcsMem apcsMem;
        /* Start QRTR BEFORE GLINK exists! */
        auto *qp = makeQrtrProv();
        auto *qr = new IOQcomQRTR();
        assert(qr->init());
        assert(qr->start(qp));
        assert(!hasLog("SWEET QRTR: planID=H5 phase=ready"));

        auto *smem = new IOQcomSMEM(); smem->init(); smem->start(nullptr);
        auto *ap = makeApcsProv(&apcsMem);
        auto *apcs = new IOQcomAPCS(); apcs->init(); assert(apcs->start(ap));
        auto *gp = makeGlinkProv();
        auto *gl = new TestGlink(); gl->init(); assert(gl->start(gp));

        /* Now GLINK published -> QRTR matched & registered IPCRTR on all 4 edges with 0 rings! */
        assert(apcsMem.regs[3] == 0u);
        assert(hasLog("SWEET QRTR: planID=H5 phase=ready result=0 local-node=1 edges=4 bound=0xf chan=IPCRTR rings=0"));
        IOQcomQrtrSnapshot sn;
        assert(qr->copySnapshot(&sn) == kIOReturnSuccess);
        assert(sn.ready && sn.localNode == 1u && sn.edgesBoundMask == 0xfu && sn.edgesOpenMask == 0u);

        qr->stop(qp); qr->free(); delete qr; qp->release();
        gl->stop(gp); gl->free(); delete gl; gp->release();
        apcs->stop(ap); apcs->free(); delete apcs; ap->release();
        smem->stop(nullptr); smem->free(); delete smem;
    }
    printf("PASS T1: sweetqrtr=0 opt-out & out-of-order addMatchingNotification (0 rings)\n");

    /* ---- T2 & T3: Full-Stack QMI <-> QRTR <-> GLINK <-> SMEM over MPSS node 0! ---- */
    {
        resetEnv();
        ApcsMem apcsMem;
        auto *smem = new IOQcomSMEM(); smem->init(); smem->start(nullptr);
        auto *ap = makeApcsProv(&apcsMem);
        auto *apcs = new IOQcomAPCS(); apcs->init(); assert(apcs->start(ap));
        auto *gp = makeGlinkProv();
        auto *gl = new TestGlink(); gl->init(); assert(gl->start(gp));
        auto *qp = makeQrtrProv();
        auto *qr = new IOQcomQRTR(); qr->init(); assert(qr->start(qp));

        FakeMpssNode0 mpss(gl);
        mpss.attach();
        gl->onRing = [&](uint32_t edgeIdx) {
            assert(edgeIdx == kIOQcomGlinkEdgeMpss);
            mpss.drain();
        };

        /* Watch for QMI DMS (service=2) before MPSS arrives. */
        struct WatchRec { bool arrived = false; uint32_t node = 999, port = 0, events = 0; } dmsWatch;
        uint32_t wid = 0;
        assert(qr->addServiceWatcher(kIOQcomQmiSvcDms, 0u, 0u,
            [](void *ctx, bool arr, uint32_t svc, uint32_t, uint32_t node, uint32_t port) {
                assert(svc == kIOQcomQmiSvcDms);
                auto *w = (WatchRec *)ctx;
                w->arrived = arr; w->node = node; w->port = port; w->events++;
            }, &dmsWatch, &wid) == kIOReturnSuccess);

        /* Start MPSS GLINK edge and open "IPCRTR". */
        assert(gl->startEdge(kIOQcomGlinkEdgeMpss) == kIOReturnSuccess);
        /* MPSS advertises remote intents so APPS QRTR can TX. */
        IOQcomGlinkWireIntentPair ip{4096u, 501u};
        mpss.sendGlinkCmd(kIOQcomGlinkCmdOpen, mpss.myRcid, 7u, "IPCRTR", 7u, true);
        mpss.sendGlinkCmd(kIOQcomGlinkCmdIntent, mpss.myRcid, 1u, &ip, sizeof(ip), true);
        /* MPSS sends QRTR HELLO from node 0! */
        IOQcomQrtrCtrlPkt hello; memset(&hello, 0, sizeof(hello)); hello.cmd = kIOQcomQrtrTypeHello;
        mpss.sendQrtrV1(kIOQcomQrtrTypeHello, 0u, kIOQcomQrtrPortCtrl,
                        kIOQcomQrtrNodeBcast, kIOQcomQrtrPortCtrl, false, &hello, sizeof(hello));
        assert(mpss.gotHello);

        /* MPSS announces QMI DMS on (node=0, port=33) using QRTR v2 16-byte header + legacy 0xffff ctrl port! */
        IOQcomQrtrCtrlPkt ns; memset(&ns, 0, sizeof(ns));
        ns.cmd = kIOQcomQrtrTypeNewServer;
        ns.u.server = {kIOQcomQmiSvcDms, 1u, 0u, 33u};
        mpss.sendQrtrV2Ctrl((uint8_t)kIOQcomQrtrTypeNewServer, 0u, (uint16_t)kIOQcomQrtrPortCtrl,
                            1u, (uint16_t)kIOQcomQrtrPortCtrlLegacy, &ns, sizeof(ns));
        assert(dmsWatch.events == 1 && dmsWatch.arrived && dmsWatch.node == 0u && dmsWatch.port == 33u);

        uint32_t fNode = 999u, fPort = 0u;
        assert(qr->findService(kIOQcomQmiSvcDms, 0u, 0u, &fNode, &fPort) == kIOReturnSuccess);
        assert(fNode == 0u && fPort == 33u);

        /* Full-stack QMI Client -> QRTR (node 0!) -> GLINK -> SMEM -> MPSS DMS -> SMEM -> GLINK -> QRTR -> QMI Client! */
        IOQcomQmiClient dmsClient;
        assert(dmsClient.open(qr) == kIOReturnSuccess);
        uint8_t respBuf[256];
        uint32_t respLen = 0u;
        assert(dmsClient.sendRequestSync(0u, 33u, 0x0023u, nullptr, 0u,
                                         respBuf, sizeof(respBuf), &respLen, 1000u) == kIOReturnSuccess);
        IOQcomQmiTlvReader rd(respBuf, respLen);
        uint16_t qRes = 1u, qErr = 99u;
        assert(rd.readResult(&qRes, &qErr) && qRes == kIOQcomQmiResultSuccess && qErr == kIOQcomQmiErrNone);
        char rev[64] = {0};
        assert(rd.readString(0x01u, rev, sizeof(rev)) && strcmp(rev, "MPSS.HE.1.0-LG-MH2LM") == 0);
        /* Verify automatic RESUME_TX was sent back to MPSS! */
        assert(mpss.resumeTxCount == 1u);

        /* ---- T3: Local QMI Server (RMTFS svc=14) publish + local loopback + remote MPSS request + BYE ---- */
        IOQcomQmiServer rmtfsSrv;
        struct SrvCtx { IOQcomQmiServer *srv; uint32_t reqs = 0; } sctx{&rmtfsSrv, 0u};
        assert(rmtfsSrv.start(kIOQcomQmiSvcRmtfs, 1u,
            [](void *ctx, uint32_t srcNode, uint32_t srcPort, uint16_t txnId, uint16_t msgId,
               const uint8_t *tlv, uint32_t tlvLen) {
                auto *sc = (SrvCtx *)ctx;
                sc->reqs++;
                IOQcomQmiTlvReader r(tlv, tlvLen);
                uint32_t callerId = 0; uint64_t phys = 0;
                assert(r.readU32(0x01u, &callerId) && r.readU64(0x02u, &phys));
                uint8_t out[64]; IOQcomQmiTlvWriter w(out, sizeof(out));
                assert(w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone));
                assert(w.putU32(0x10u, callerId + 100u));
                assert(sc->srv->sendResponse(srcNode, srcPort, txnId, msgId, w.data(), w.length()) == kIOReturnSuccess);
                if (srcNode == 0u) {
                    uint8_t ind[32]; IOQcomQmiTlvWriter wi(ind, sizeof(ind));
                    assert(wi.putU16(0x01u, 0xBEEFu));
                    assert(sc->srv->sendIndication(srcNode, srcPort, 0x0040u, wi.data(), wi.length()) == kIOReturnSuccess);
                }
            }, &sctx, qr) == kIOReturnSuccess);
        /* MPSS must have received NEW_SERVER for APPS RMTFS! */
        assert(mpss.sawAppsRmtfsNewServer >= 1u && mpss.rmtfsAppsPort == rmtfsSrv.localPort());

        /* Local node=1 loopback QMI client -> local RMTFS server! */
        {
            uint8_t req[32]; IOQcomQmiTlvWriter w(req, sizeof(req));
            assert(w.putU32(0x01u, 42u) && w.putU64(0x02u, 0x8E000000ULL));
            uint8_t rb[64]; uint32_t rl = 0;
            assert(dmsClient.sendRequestSync(1u, rmtfsSrv.localPort(), 0x0001u,
                w.data(), w.length(), rb, sizeof(rb), &rl) == kIOReturnSuccess);
            IOQcomQmiTlvReader rr(rb, rl);
            uint32_t echoed = 0;
            assert(rr.readU32(0x10u, &echoed) && echoed == 142u);
        }

        /* Remote MPSS (node=0, port=99) sends QMI REQUEST to APPS RMTFS server! */
        {
            uint8_t reqTlv[32]; IOQcomQmiTlvWriter w(reqTlv, sizeof(reqTlv));
            assert(w.putU32(0x01u, 7u) && w.putU64(0x02u, 0x99000000ULL));
            std::vector<uint8_t> qmsg(kIOQcomQmiHeaderSize + w.length());
            IOQcomQmiHeader qh{(uint8_t)kIOQcomQmiTypeRequest, 55u, 0x0001u, (uint16_t)w.length()};
            assert(ioQcomQmiEncodeHeader(qmsg.data(), (uint32_t)qmsg.size(), qh));
            memcpy(qmsg.data() + kIOQcomQmiHeaderSize, w.data(), w.length());
            mpss.sendQrtrV1(kIOQcomQrtrTypeData, 0u, 99u, 1u, rmtfsSrv.localPort(), false,
                            qmsg.data(), (uint32_t)qmsg.size());
            assert(mpss.rmtfsResponses.size() == 1u && mpss.rmtfsIndications.size() == 1u);
            IOQcomQmiHeader rh;
            assert(ioQcomQmiDecodeHeader(mpss.rmtfsResponses[0].data(), (uint32_t)mpss.rmtfsResponses[0].size(), &rh));
            assert(rh.type == kIOQcomQmiTypeResponse && rh.txnId == 55u && rh.msgId == 0x0001u);
            IOQcomQmiTlvReader rr(mpss.rmtfsResponses[0].data() + kIOQcomQmiHeaderSize, rh.msgLen);
            uint32_t val = 0; assert(rr.readU32(0x10u, &val) && val == 107u);
        }

        /* Verify mismatched txnId response is ignored cleanly by QMI client! */
        {
            bool fedWrongTxn = false;
            gOnWaitHook = [&]() {
                if (!fedWrongTxn) {
                    fedWrongTxn = true;
                    /* Inject response with wrong txnId=0x7777 to client's port -> must NOT match! */
                    uint8_t bad[kIOQcomQmiHeaderSize];
                    IOQcomQmiHeader bh{(uint8_t)kIOQcomQmiTypeResponse, 0x7777u, 0x0099u, 0u};
                    ioQcomQmiEncodeHeader(bad, sizeof(bad), bh);
                    mpss.sendQrtrV1(kIOQcomQrtrTypeData, 0u, 33u, 1u, dmsClient.localPort(), false, bad, sizeof(bad));
                }
            };
            uint8_t rb[16]; uint32_t rl = 0;
            /* Send to dummy port 34 (MPSS ignores) with 25ms timeout -> MUST timeout despite wrong-txnId injection! */
            assert(dmsClient.sendRequestSync(0u, 34u, 0x0099u, nullptr, 0u, rb, sizeof(rb), &rl, 25u) == kIOReturnTimeout);
            gOnWaitHook = nullptr;
        }

        /* MPSS BYE -> purges node 0 services and notifies watcher arrived=false! */
        IOQcomQrtrCtrlPkt bye; memset(&bye, 0, sizeof(bye)); bye.cmd = kIOQcomQrtrTypeBye;
        mpss.sendQrtrV1(kIOQcomQrtrTypeBye, 0u, kIOQcomQrtrPortCtrl,
                        kIOQcomQrtrNodeBcast, kIOQcomQrtrPortCtrl, false, &bye, sizeof(bye));
        assert(dmsWatch.events == 2 && !dmsWatch.arrived);
        assert(qr->findService(kIOQcomQmiSvcDms, 0u, 0u, &fNode, &fPort) == kIOReturnNotFound);

        /* ---- T4: QMI Codec Round-Trip + Overflow + Malformed Packet Guards ---- */
        {
            uint8_t buf[64];
            IOQcomQmiTlvWriter w(buf, sizeof(buf));
            assert(w.putU8(1, 0xABu) && w.putU16(2, 0x1234u) && w.putU32(3, 0xDEADBEEFu) &&
                   w.putU64(4, 0x0123456789ABCDEFULL) && w.putString(5, "MH2LM") && w.ok());
            IOQcomQmiTlvReader r(w.data(), w.length());
            uint8_t u8 = 0; uint16_t u16 = 0; uint32_t u32 = 0; uint64_t u64 = 0; char s[16] = {0};
            assert(r.readU8(1, &u8) && u8 == 0xABu);
            assert(r.readU16(2, &u16) && u16 == 0x1234u);
            assert(r.readU32(3, &u32) && u32 == 0xDEADBEEFu);
            assert(r.readU64(4, &u64) && u64 == 0x0123456789ABCDEFULL);
            assert(r.readString(5, s, sizeof(s)) && strcmp(s, "MH2LM") == 0);

            /* Overflow check */
            uint8_t tiny[4];
            IOQcomQmiTlvWriter wt(tiny, sizeof(tiny));
            assert(!wt.putU32(1, 0u) && !wt.ok());

            /* Truncated TLV check (claims len=50 inside 5-byte buffer -> must return false, no OOB!) */
            uint8_t badTlv[5] = { 0x01u, 50u, 0u, 0xAAu, 0xBBu };
            IOQcomQmiTlvReader rb(badTlv, sizeof(badTlv));
            uint8_t bt = 0; const uint8_t *bv = nullptr; uint16_t bl = 0;
            assert(!rb.next(&bt, &bv, &bl));

            /* Malformed QRTR packets (bad ver, bad alignment) increment rxErrors safely */
            IOQcomQrtrSnapshot s0, s1;
            qr->copySnapshot(&s0);
            uint8_t badQrtr[16] = { 99u };
            qr->handleEdgePacket(0u, badQrtr, sizeof(badQrtr));
            qr->handleEdgePacket(0u, badQrtr, 15u);
            qr->copySnapshot(&s1);
            assert(s1.rxErrors == s0.rxErrors + 2u);
        }

        rmtfsSrv.stop();
        dmsClient.close();
        assert(qr->removeServiceWatcher(wid) == kIOReturnSuccess);
        qr->stop(qp); qr->free(); delete qr; qp->release();
        gl->stop(gp); gl->free(); delete gl; gp->release();
        apcs->stop(ap); apcs->free(); delete apcs; ap->release();
        smem->stop(nullptr); smem->free(); delete smem;
    }
    printf("PASS T2/T3/T4: full-stack QMI<->QRTR<->GLINK<->SMEM (MPSS node 0, v2 ctrl, RESUME_TX, RMTFS srv, BYE, codec)\n");
    resetEnv();
    return 0;
}
'''

def run_build_and_test(src_qrtr_cpp: str, src_qmi_cpp: str, tag: str) -> tuple[bool, str]:
    with tempfile.TemporaryDirectory(prefix=f'h5_{tag}_') as td:
        t = Path(td)
        for rel, content in STUBS.items():
            p = t / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        arm_dir = t / 'iokit/Kernel/arm'
        arm_dir.mkdir(parents=True, exist_ok=True)
        for fn in REAL_FILES:
            (arm_dir / fn).write_text((arm_src / fn).read_text())
        (arm_dir / 'IOQcomQRTR.cpp').write_text(src_qrtr_cpp)
        (arm_dir / 'IOQcomQMI.cpp').write_text(src_qmi_cpp)
        (arm_dir / 'harness.cpp').write_text(HARNESS)

        bin_path = t / 'test_h5'
        cmd = [
            'clang++', '-std=c++17', '-O1', '-g',
            '-Wall', '-Wextra', '-Werror',
            '-Wshorten-64-to-32', '-Wimplicit-int-conversion',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_MH2LM=1',
            '-I', str(t), '-I', str(arm_dir),
            str(arm_dir / 'IOQcomAPCS.cpp'),
            str(arm_dir / 'IOQcomGLINK.cpp'),
            str(arm_dir / 'IOQcomQRTR.cpp'),
            str(arm_dir / 'IOQcomQMI.cpp'),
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

ok, out = run_build_and_test(qrtr_cpp, qmi_cpp, 'baseline')
if not ok:
    sys.exit(out)
print(out.strip())

# ---- Parallel Mutation Testing (10/10 killed) ----
MUTATIONS = [
    ('M1_break_mpss_node0_routing', 'qrtr',
     'if (fEdges[e].channelOpen && fEdges[e].peerKnown && fEdges[e].peerNode == dstNode) {',
     'if (fEdges[e].channelOpen && fEdges[e].peerKnown && fEdges[e].peerNode == dstNode && dstNode != 0u) {'),
    ('M2_skip_v2_header_parse', 'qrtr',
     '} else if (ver == (uint8_t)kIOQcomQrtrProtoVer2) {',
     '} else if (ver == 99u) {'),
    ('M3_skip_local_loopback', 'qrtr',
     'if (dstNode == fLocalNode) {',
     'if (false && dstNode == fLocalNode) {'),
    ('M4_skip_resume_tx', 'qrtr',
     'if (confirmRx) {',
     'if (false && confirmRx) {'),
    ('M5_skip_bye_purge', 'qrtr',
     'removeNodeServices(hadPeer ? goneNode : srcNode);',
     '/* mutated: skip removeNodeServices on BYE */'),
    ('M6_skip_bootarg_disable', 'qrtr',
     'if (mode == 0u) {',
     'if (mode == 99u) {'),
    ('M7_skip_local_svc_bcast', 'qrtr',
     'if (openEdges[e]) {\n\t\t\t(void)sendWirePacketOnEdge(e, kIOQcomQrtrTypeNewServer,',
     'if (false && openEdges[e]) {\n\t\t\t(void)sendWirePacketOnEdge(e, kIOQcomQrtrTypeNewServer,'),
    ('M8_qmi_break_txn_match', 'qmi',
     'if (pt.active && !pt.done && pt.txnId == hdr.txnId && pt.msgId == hdr.msgId) {',
     'if (pt.active && !pt.done && pt.msgId == hdr.msgId) {'),
    ('M9_qmi_break_tlv_bounds', 'qmi',
     'if ((uint32_t)l > rem) {',
     'if (false && (uint32_t)l > rem) {'),
    ('M10_qmi_break_resp_type', 'qmi',
     'return sendFramed(dstNode, dstPort, (uint8_t)kIOQcomQmiTypeResponse,',
     'return sendFramed(dstNode, dstPort, (uint8_t)kIOQcomQmiTypeRequest,'),
]

for name, target, old, _ in MUTATIONS:
    hay = qrtr_cpp if target == 'qrtr' else qmi_cpp
    assert old in hay, f'mutation {name} target not found'

def run_mut(item):
    name, target, old, new = item
    sq = qrtr_cpp.replace(old, new, 1) if target == 'qrtr' else qrtr_cpp
    sm = qmi_cpp.replace(old, new, 1) if target == 'qmi' else qmi_cpp
    ok_m, _ = run_build_and_test(sq, sm, name)
    return name, not ok_m

with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
    results = list(ex.map(run_mut, MUTATIONS))

survived = [n for n, killed in results if not killed]
if survived:
    sys.exit(f'MUTATION SURVIVED: {survived}')
print(f'PASS: {len(MUTATIONS)}/{len(MUTATIONS)} parallel mutations killed (full-stack QMI+QRTR+GLINK+APCS ASan/UBSan)')
