#!/usr/bin/env python3
"""
Host ASan/UBSan + static-invariant + 12-mutation test for B1 IOQcomBaseband
control-plane kernel bridge (5 pure-logic headers + live IOQcomBaseband.cpp + IOQcomQRTR.cpp).
Usage: test-mh2lm-baseband-b1.py EXTRACTED_XNU
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
arm = root / "iokit/Kernel/arm"
files_arm64 = (root / "iokit/conf/files.arm64").read_text()

bb_h   = (arm / "IOQcomBaseband.h").read_text()
bb_cpp = (arm / "IOQcomBaseband.cpp").read_text()
ctrl_h = (arm / "IOQcomBasebandControl.h").read_text()
sah_h  = (arm / "IOQcomBasebandSahara.h").read_text()
qmux_h = (arm / "IOQcomBasebandQmux.h").read_text()
data_h = (arm / "IOQcomBasebandData.h").read_text()
pend_h = (arm / "IOQcomBasebandPending.h").read_text()

# 1. Static architectural invariants
assert "iokit/Kernel/arm/IOQcomBaseband.cpp" in files_arm64, "IOQcomBaseband.cpp missing from files.arm64"
for src_name, src in (("IOQcomBaseband.h", bb_h), ("IOQcomBaseband.cpp", bb_cpp),
                      ("IOQcomBasebandControl.h", ctrl_h), ("IOQcomBasebandSahara.h", sah_h),
                      ("IOQcomBasebandQmux.h", qmux_h), ("IOQcomBasebandData.h", data_h),
                      ("IOQcomBasebandPending.h", pend_h)):
    assert "IOSleep(" not in src, f"Forbidden IOSleep polling in {src_name}"
for needle in (
    "class AppleIPAppender",
    "class AppleBasebandPCIMAVPDPManager",
    "class AppleBasebandPCIControl",
    "class AppleBasebandPCIInterface",
    "class AppleBaseband",
    "bool matchPropertyTable(OSDictionary *table, SInt32 *score) override",
    "bool matchPropertyTable(OSDictionary *table) override",
    "kIOQcomBbChannelQueue  = 1024u",
):
    assert needle in (bb_h + bb_cpp), f"Missing required B1 invariant: {needle}"
# Strict publication order: AppleIPAppender & MAVPDPManager BEFORE AppleBaseband!
assert bb_cpp.index("OSTypeAlloc(AppleIPAppender)") < bb_cpp.index("OSTypeAlloc(AppleBaseband)")
assert bb_cpp.index("OSTypeAlloc(AppleBasebandPCIMAVPDPManager)") < bb_cpp.index("OSTypeAlloc(AppleBaseband)")
print("PASS: B1 static architectural invariants (files.arm64, 22 services, order, dual matchPropertyTable, 0 IOSleep)")

# 1b. B2 ADT --baseband derivation invariant (emits /baseband + /arm-io/baseband; default ADT byte-exact)
import importlib.util, struct as _struct
_tools = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(_tools))
import adt as _adt
_spec = importlib.util.spec_from_file_location("mk_adt", _tools / "mk-mh2lm-mdss-adt.py")
_mk = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_mk)
_root = _adt.Node()
_root.props = [("name", 0, b"device-tree\0"), ("compatible", 0, b"D22AP\0lge,mh2lm\0")]
_arm = _adt.Node()
_arm.props = [("name", 0, b"arm-io\0"), ("ranges", 0, _struct.pack("<QQQ", 0, _mk.SOC_BASE, 0x100000000 - _mk.SOC_BASE))]
_root.children.append(_arm)
_base_blob = _adt.serialize(_root)
_no_bb = _mk.derive(_base_blob, dispcc=True)
_with_bb = _mk.derive(_base_blob, dispcc=True, baseband=True)
assert _no_bb != _with_bb
_r_no, _ = _adt.parse(_no_bb)
assert not any(c.name == "baseband" for c in _r_no.children)
_r_bb, _ = _adt.parse(_with_bb)
_bb_root = next(c for c in _r_bb.children if c.name == "baseband")
_bb_arm = next(c for c in next(c for c in _r_bb.children if c.name == "arm-io").children if c.name == "baseband")
_exp_cfg = _struct.pack("<10I", 250, 500, 18500, 1000, 100, 100, 131, 37, 20, 100)
for _n in (_bb_root, _bb_arm):
    assert _n.prop("device_type") == b"baseband\0"
    assert _n.prop("compatible") == b"baseband,n41\0"
    assert _n.prop("class") == _struct.pack("<I", 3)
    assert _n.prop("config") == _exp_cfg
print("PASS: B2 ADT --baseband invariant (/baseband + /arm-io/baseband D22AP config, default unchanged)")

SHIMS = {
    "IOKit/IOReturn.h": r"""
#pragma once
#include <stdint.h>
typedef int32_t IOReturn;
typedef uint32_t IOOptionBits;
typedef uint32_t UInt32;
typedef int32_t SInt32;
#define kIOReturnSuccess         0
#define kIOReturnError           (-1)
#define kIOReturnNoMemory        (-2)
#define kIOReturnNoResources     (-3)
#define kIOReturnBadArgument     ((IOReturn)0xe00002c2)
#define kIOReturnUnsupported     ((IOReturn)0xe00002c7)
#define kIOReturnNotFound        (-6)
#define kIOReturnNotReady        (-7)
#define kIOReturnBusy            (-8)
#define kIOReturnNoSpace         (-9)
#define kIOReturnTimeout         (-10)
#define kIOReturnAborted         (-11)
#define kIOReturnExclusiveAccess (-12)
#define kIOReturnOverrun         (-13)
#define kIOReturnVMError         (-14)
""",
    "IOKit/IOLocks.h": r"""
#pragma once
#include <stdio.h>
#include <stdlib.h>
struct IOLock { bool locked = false; };
struct IOSimpleLock { bool locked = false; };
typedef int IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return new IOLock{false}; }
static inline void IOLockFree(IOLock *l) {
    if (l && l->locked) { fprintf(stderr, "FATAL: IOLockFree while locked\n"); abort(); }
    delete l;
}
static inline void IOLockLock(IOLock *l) {
    if (!l || l->locked) { fprintf(stderr, "FATAL: recursive IOLockLock\n"); abort(); }
    l->locked = true;
}
static inline void IOLockUnlock(IOLock *l) {
    if (!l || !l->locked) { fprintf(stderr, "FATAL: unbalanced IOLockUnlock\n"); abort(); }
    l->locked = false;
}
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock{false}; }
static inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) {
    if (!l || l->locked) { fprintf(stderr, "FATAL: recursive simple lock\n"); abort(); }
    l->locked = true; return 0;
}
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) {
    if (!l || !l->locked) { fprintf(stderr, "FATAL: unbalanced simple unlock\n"); abort(); }
    l->locked = false;
}
""",
    "IOKit/IOLib.h": r"""
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <IOKit/IOReturn.h>
extern uint32_t gLongestLog;
static inline void IOLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0 && strstr(buf, "SWEET ") && (uint32_t)n > gLongestLog) gLongestLog = (uint32_t)n;
}
static inline void *IOMallocData(size_t sz) { return malloc(sz ? sz : 1u); }
static inline void IOFreeData(void *p, size_t) { free(p); }
#define IONewZero(type, count) ((type *)calloc((count), sizeof(type)))
#define IODelete(ptr, type, count) do { ::free(ptr); (ptr) = nullptr; } while (0)
""",
    "libkern/c++/OSObject.h": r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, sup)
#define OSDynamicCast(T, x) dynamic_cast<T *>(x)
#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)
class OSObject {
public:
    mutable int fRef = 1;
    virtual ~OSObject() = default;
    virtual bool init(void) { return true; }
    virtual void free(void) { delete this; }
    void retain(void) const { ++fRef; }
    void release(void) const { if (--fRef == 0) const_cast<OSObject *>(this)->free(); }
};
class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;
    static OSData *withBytes(const void *b, unsigned n) {
        auto *d = new OSData(); d->bytes.resize(n); if (n) memcpy(d->bytes.data(), b, n); return d;
    }
    unsigned getLength(void) const { return (unsigned)bytes.size(); }
    const void *getBytesNoCopy(void) const { return bytes.empty() ? nullptr : bytes.data(); }
};
class OSDictionary : public OSObject { public: std::string match; };
class OSBoolean : public OSObject {};
class OSNumber : public OSObject {};
class OSString : public OSObject {};
class OSSymbol : public OSObject {};
class OSCollectionIterator : public OSObject {};
""",
    "libkern/c++/OSBoolean.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSCollectionIterator.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSData.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSDictionary.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSNumber.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSString.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSSymbol.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "IOKit/IOService.h": r"""
#pragma once
#include <IOKit/IOReturn.h>
#include <libkern/c++/OSObject.h>
class IONotifier : public OSObject { public: void remove(void) { release(); } };
class IOService;
typedef bool (*IOServiceMatchingNotificationHandler)(void *, void *, IOService *, IONotifier *);
class IOService : public OSObject {
public:
    using OSObject::init;
    std::map<std::string, OSObject *> props;
    virtual ~IOService() { for (auto &kv : props) kv.second->release(); }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual IOService *probe(IOService *, SInt32 *) { return this; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void registerService(IOOptionBits = 0) {}
    void setProperty(const char *k, OSObject *o) {
        if (!o) return; o->retain();
        auto it = props.find(k); if (it != props.end()) it->second->release();
        props[k] = o;
    }
    void setProperty(const char *k, unsigned long long v, unsigned bits) {
        OSData *d = OSData::withBytes(&v, bits / 8u); setProperty(k, d); d->release();
    }
    OSObject *getProperty(const char *k) const {
        auto it = props.find(k); return it == props.end() ? nullptr : it->second;
    }
    static OSDictionary *serviceMatching(const char *cls) {
        auto *d = new OSDictionary(); if (cls) d->match = cls; return d;
    }
    static IONotifier *addMatchingNotification(const void *, OSDictionary *,
        IOServiceMatchingNotificationHandler, void *, void *) { return new IONotifier(); }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0) { return nullptr; }
};
inline const void *const gIOFirstPublishNotification = (const void *)1;
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "IOKit/IOWorkLoop.h": r"""
#pragma once
#include <IOKit/IOService.h>
class IOTimerEventSource;
class IOWorkLoop : public OSObject {
public:
    static IOWorkLoop *workLoop(void) { return new IOWorkLoop(); }
    IOReturn addEventSource(OSObject *) { return kIOReturnSuccess; }
    void removeEventSource(OSObject *) {}
};
""",
    "IOKit/IOTimerEventSource.h": r"""
#pragma once
#include <IOKit/IOWorkLoop.h>
class IOTimerEventSource : public OSObject {
public:
    typedef void (*Action)(OSObject *, IOTimerEventSource *);
    static IOTimerEventSource *timerEventSource(OSObject *, Action) { return new IOTimerEventSource(); }
    IOReturn setTimeoutMS(uint32_t) { return kIOReturnSuccess; }
    void cancelTimeout(void) {}
};
""",
    "pexpert/pexpert.h": r"""
#pragma once
#include <stdint.h>
#include <string>
#include <map>
extern std::map<std::string, uint32_t> gBootArgs;
static inline bool PE_parse_boot_argn(const char *arg, void *val, int maxLen) {
    auto it = gBootArgs.find(arg);
    if (it == gBootArgs.end()) return false;
    if (maxLen >= 4) *(uint32_t *)val = it->second;
    return true;
}
""",
    "kern/thread_call.h": r"""
#pragma once
#include <vector>
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct thread_call_impl { thread_call_func_t fn; thread_call_param_t p0; bool queued; };
typedef thread_call_impl *thread_call_t;
extern std::vector<thread_call_t> gCalls;
static inline thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    return new thread_call_impl{fn, p0, false};
}
static inline void thread_call_enter(thread_call_t c) {
    if (c && !c->queued) { c->queued = true; gCalls.push_back(c); }
}
static inline void thread_call_cancel_wait(thread_call_t c) { if (c) c->queued = false; }
static inline void thread_call_free(thread_call_t c) { delete c; }
static inline void drainCalls(void) {
    while (!gCalls.empty()) {
        auto cur = gCalls; gCalls.clear();
        for (auto *c : cur) { if (c && c->queued) { c->queued = false; c->fn(c->p0, nullptr); } }
    }
}
""",
    "IOQcomGLINK.h": r"""
#pragma once
#include <IOKit/IOService.h>
enum : uint32_t { kIOQcomGlinkEdgeCount = 4u, kIOQcomGlinkEdgeMpss = 0u, kIOQcomGlinkDefaultRxIntents = 8u, kIOQcomGlinkDefaultRxIntentSz = 4096u };
struct IOQcomGlinkClientOps {
    void *ctx;
    void (*onState)(void *, uint32_t, const char *, bool);
    void (*onRx)(void *, uint32_t, const char *, const void *, uint32_t);
};
class IOQcomGLINK : public IOService {
public:
    static IOQcomGLINK *copyController(void) { return nullptr; }
    static IONotifier *watchController(bool (*)(void *, IOQcomGLINK *), void *) { return new IONotifier(); }
    IOReturn registerChannelClient(uint32_t, const char *, const IOQcomGlinkClientOps *, uint32_t = 0, uint32_t = 0) { return kIOReturnSuccess; }
    IOReturn unregisterChannelClient(uint32_t, const char *) { return kIOReturnSuccess; }
    IOReturn openChannel(uint32_t, const char *, uint32_t = 0) { return kIOReturnSuccess; }
    IOReturn send(uint32_t, const char *, const void *, uint32_t, uint32_t = 0) { return kIOReturnSuccess; }
};
""",
    "bsd/dev/sweet_log_level.h": r"""
#pragma once
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_INFO(...)  IOLog(__VA_ARGS__)
""",
}

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <map>
#include <string>

#include <IOKit/IOLib.h>
#include "IOQcomQRTR.h"
#include "IOQcomBaseband.h"

uint32_t gLongestLog = 0u;
std::map<std::string, uint32_t> gBootArgs;
std::vector<thread_call_t> gCalls;
static uint32_t gNowMs = 1000u;

extern "C" uint32_t sweet_bb_host_now_ms(void) { return gNowMs; }

struct TxRecord {
    uint32_t srcPort, dstNode, dstPort;
    std::vector<uint8_t> body;
};

class MockQRTR : public IOQcomQRTR {
public:
    std::vector<TxRecord> txLog;

    IOReturn sendEdgeRaw(uint32_t, const void *data, uint32_t len) override {
        if (len < sizeof(IOQcomQrtrHdrV1)) return kIOReturnBadArgument;
        const auto *h = (const IOQcomQrtrHdrV1 *)data;
        if (h->type == kIOQcomQrtrTypeData && len >= sizeof(IOQcomQrtrHdrV1) + h->size) {
            TxRecord tr;
            tr.srcPort = h->srcPort;
            tr.dstNode = h->dstNode;
            tr.dstPort = h->dstPort;
            const uint8_t *p = (const uint8_t *)data + sizeof(IOQcomQrtrHdrV1);
            tr.body.assign(p, p + h->size);
            txLog.push_back(std::move(tr));
        }
        return kIOReturnSuccess;
    }

    void injectServer(uint32_t svc, uint32_t inst, uint32_t node, uint32_t port) {
        uint8_t pkt[sizeof(IOQcomQrtrHdrV1) + sizeof(IOQcomQrtrCtrlPkt)] = {};
        auto *h = (IOQcomQrtrHdrV1 *)pkt;
        h->version = kIOQcomQrtrProtoVer1;
        h->type    = kIOQcomQrtrTypeNewServer;
        h->srcNode = node; h->srcPort = kIOQcomQrtrPortCtrl;
        h->size    = sizeof(IOQcomQrtrCtrlPkt);
        h->dstNode = kIOQcomQrtrLocalNode; h->dstPort = kIOQcomQrtrPortCtrl;
        auto *c = (IOQcomQrtrCtrlPkt *)(pkt + sizeof(IOQcomQrtrHdrV1));
        c->cmd = kIOQcomQrtrTypeNewServer;
        c->u.server = { svc, inst, node, port };
        handleEdgePacket(0u, pkt, sizeof(pkt));
    }

    void injectModemData(uint32_t srcNode, uint32_t srcPort, uint32_t dstPort, const void *body, uint32_t len) {
        std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV1) + ((len + 3u) & ~3u), 0u);
        auto *h = (IOQcomQrtrHdrV1 *)pkt.data();
        h->version = kIOQcomQrtrProtoVer1;
        h->type    = kIOQcomQrtrTypeData;
        h->srcNode = srcNode; h->srcPort = srcPort;
        h->size    = len;
        h->dstNode = kIOQcomQrtrLocalNode; h->dstPort = dstPort;
        memcpy(pkt.data() + sizeof(IOQcomQrtrHdrV1), body, len);
        handleEdgePacket(0u, pkt.data(), (uint32_t)pkt.size());
    }
};

static std::vector<uint8_t> makeCtlReq(uint8_t txn, uint16_t msgId, const std::vector<uint8_t> &tlvs = {}) {
    uint16_t sduLen = (uint16_t)(kIOQcomQmuxCtlHdrLen + tlvs.size());
    std::vector<uint8_t> f(kIOQcomQmuxHdrLen + sduLen, 0u);
    f[0] = kIOQcomQmuxIfType;
    ioQcomQmuxWr16(&f[1], kIOQcomQmuxHdrLen - 1u + sduLen);
    f[3] = 0u; f[4] = 0u; f[5] = 0u;
    f[6] = 0u; f[7] = txn;
    ioQcomQmuxWr16(&f[8], msgId);
    ioQcomQmuxWr16(&f[10], (uint32_t)tlvs.size());
    if (!tlvs.empty()) memcpy(&f[12], tlvs.data(), tlvs.size());
    return f;
}

static std::vector<uint8_t> makeSvcReq(uint8_t svc, uint8_t cid, uint16_t txn, uint16_t msgId,
                                       const std::vector<uint8_t> &tlvs = {}) {
    uint16_t sduLen = (uint16_t)(kIOQcomQmuxSduHdrLen + tlvs.size());
    std::vector<uint8_t> f(kIOQcomQmuxHdrLen + sduLen, 0u);
    f[0] = kIOQcomQmuxIfType;
    ioQcomQmuxWr16(&f[1], kIOQcomQmuxHdrLen - 1u + sduLen);
    f[3] = 0u; f[4] = svc; f[5] = cid;
    f[6] = kIOQcomQmuxTypeRequest;
    ioQcomQmuxWr16(&f[7], txn);
    ioQcomQmuxWr16(&f[9], msgId);
    ioQcomQmuxWr16(&f[11], (uint32_t)tlvs.size());
    if (!tlvs.empty()) memcpy(&f[13], tlvs.data(), tlvs.size());
    return f;
}

static std::vector<uint8_t> readFrame(IOQcomBaseband *bb, uint32_t chIdx, void *owner) {
    uint8_t *buf = nullptr;
    uint32_t len = 0u;
    IOReturn rc = bb->handleChannelReadSync(chIdx, owner, &buf, &len);
    assert(rc == kIOReturnSuccess && buf != nullptr && len > 0u);
    std::vector<uint8_t> out(buf, buf + len);
    IOFreeData(buf, len);
    return out;
}

static bool hasFrame(IOQcomBaseband *bb, uint32_t chIdx, void *owner) {
    uint8_t *buf = nullptr;
    uint32_t len = 0u;
    if (bb->handleChannelReadSync(chIdx, owner, &buf, &len) == kIOReturnSuccess) {
        IOFreeData(buf, len);
        return true;
    }
    return false;
}

static uint8_t allocCid(IOQcomBaseband *bb, void *owner, uint8_t svc, uint8_t txn) {
    auto req = makeCtlReq(txn, kIOQcomCtlGetClientId, { 0x01, 0x01, 0x00, svc });
    bb->handleChannelWrite(kIOQcomBbChQmux1, req.data(), (uint32_t)req.size());
    auto rsp = readFrame(bb, kIOQcomBbChQmux1, owner);
    assert(rsp.size() >= 24u && rsp[4] == 0u && rsp[6] == kIOQcomQmuxCtlResponse);
    assert(ioQcomQmuxRd16(&rsp[15]) == 0u); /* result == SUCCESS */
    assert(rsp[19] == 0x01u && rsp[22] == svc);
    return rsp[23];
}

int main(void) {
    /* Start MockQRTR */
    auto *qprov = new IOService();
    qprov->init(nullptr);
    qprov->setProperty("sweet,qrtr-abi", 1ULL, 32u);
    qprov->setProperty("sweet,qrtr-local-node", 1ULL, 32u);
    auto *qrtr = new MockQRTR();
    assert(qrtr->init() && qrtr->start(qprov));
    qrtr->handleEdgeState(0u, true);
    /* Announce MPSS node 0 services: WDS(1), DMS(2), NAS(3), QOS(4), UIM(11), WDA(26), PDC(36) */
    qrtr->injectServer(1u,  1u, 0u, 61u);
    qrtr->injectServer(2u,  1u, 0u, 72u);
    qrtr->injectServer(3u,  1u, 0u, 57u);
    qrtr->injectServer(4u,  1u, 0u, 62u);
    qrtr->injectServer(11u, 1u, 0u, 59u);
    qrtr->injectServer(26u, 1u, 0u, 23u);
    qrtr->injectServer(36u, 1u, 0u, 41u);

    /* T1: Start IOQcomBaseband under sweetbb=2 (SIM/control-plane mode) */
    gBootArgs["sweetbb"] = 2u;
    auto *bprov = new IOService(); bprov->init(nullptr);
    auto *bb = new IOQcomBaseband();
    assert(bb->init() && bb->start(bprov));
    drainCalls();

    IOQcomBasebandSnapshot snap;
    assert(bb->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.published && snap.qrtrBound && snap.modemReady && snap.servicesPublished == 22u);
    assert(snap.serversKnown == 7u && snap.selfTestRan && snap.selfTestPassed);

    /* T2: Board control: managerState starts at 3 (NEVER 0!), Power(0) != Power(1) */
    {
        uint64_t out[2] = {}; uint32_t nout = 1u;
        assert(bb->handleBoardControlCall(kIOQcomBbSelGetManagerState, nullptr, 0u, out, &nout) == kIOQcomBbCtrlOk);
        assert(nout == 1u && out[0] == 3ULL);
        uint64_t zero = 0ULL, one = 1ULL;
        assert(!ioQcomBbCtrlIsModemRestartTrigger(kIOQcomBbSelPower, &zero, 1u));
        assert(ioQcomBbCtrlIsModemRestartTrigger(kIOQcomBbSelPower, &one, 1u));
        assert(ioQcomBbFindChannelByProtocol("qmux1") == (int32_t)kIOQcomBbChQmux1);
        assert(ioQcomBbFindChannelByUnit(20u) == (int32_t)kIOQcomBbChBootLogger);
    }

    /* T3: Fake BHI + Fake Sahara command mode + ELF64 image 0x15 -> FINISHED */
    {
        void *pblOwner = (void *)0x1001, *sahOwner = (void *)0x1002;
        uint8_t pk[32], hw[8];
        ioQcomBbReadBhiRegister(4u, pk, 32u);
        ioQcomBbReadBhiRegister(3u, hw, 8u);
        assert(pk[0] == 0xccu && pk[1] == 0x31u && pk[2] == 0x53u && pk[3] == 0xa8u && pk[31] == 0x0fu);
        assert(ioQcomSaharaGet32(hw + 4) == 0x0003b0e1u);

        assert(bb->handleChannelOpen(kIOQcomBbChPbl, pblOwner) == kIOReturnSuccess);
        bb->handleChannelSendImage(kIOQcomBbChPbl, 4096u);
        assert(bb->handleChannelOpen(kIOQcomBbChSahara, sahOwner) == kIOReturnSuccess);

        /* Must emit HELLO immediately since bootImageSent && modemReady! */
        auto hello = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(hello.size() == 0x30u && ioQcomSaharaGet32(hello.data()) == kIOQcomSaharaHello);

        /* Answer HELLO with COMMAND mode (3) -> COMMAND_READY */
        uint8_t hresp[0x30] = {};
        ioQcomSaharaPut32(hresp + 0, kIOQcomSaharaHelloResp);
        ioQcomSaharaPut32(hresp + 4, 0x30u);
        ioQcomSaharaPut32(hresp + 8, kIOQcomSaharaVersion);
        ioQcomSaharaPut32(hresp + 12, kIOQcomSaharaVersionCompat);
        ioQcomSaharaPut32(hresp + 20, kIOQcomSaharaModeCommand);
        bb->handleChannelWrite(kIOQcomBbChSahara, hresp, sizeof(hresp));
        auto cmdRdy = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(cmdRdy.data()) == kIOQcomSaharaCommandReady);

        /* EXECUTE HW_ID (2) + EXECUTE_DATA (2) -> Mav17 ChipId */
        uint8_t ex[12] = {};
        ioQcomSaharaPut32(ex + 0, kIOQcomSaharaExecute);
        ioQcomSaharaPut32(ex + 4, 12u);
        ioQcomSaharaPut32(ex + 8, kIOQcomSaharaExecHwId);
        bb->handleChannelWrite(kIOQcomBbChSahara, ex, sizeof(ex));
        auto exResp = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(exResp.data()) == kIOQcomSaharaExecuteResp && ioQcomSaharaGet32(exResp.data() + 12) == 8u);
        ioQcomSaharaPut32(ex + 0, kIOQcomSaharaExecuteData);
        bb->handleChannelWrite(kIOQcomBbChSahara, ex, sizeof(ex));
        auto exData = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(exData.size() == 8u && ioQcomSaharaGet32(exData.data() + 4) == 0x0003b0e1u);

        /* SWITCH_MODE -> IMAGE_PENDING (0) -> new HELLO -> ELF64 -> END_IMAGE_TX -> DONE -> DONE_RESP(1) */
        ioQcomSaharaPut32(ex + 0, kIOQcomSaharaSwitchMode);
        ioQcomSaharaPut32(ex + 8, kIOQcomSaharaModeImagePending);
        bb->handleChannelWrite(kIOQcomBbChSahara, ex, sizeof(ex));
        auto h2 = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(h2.data()) == kIOQcomSaharaHello);

        ioQcomSaharaPut32(hresp + 20, kIOQcomSaharaModeImagePending);
        bb->handleChannelWrite(kIOQcomBbChSahara, hresp, sizeof(hresp));
        auto rdElf = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(rdElf.data()) == kIOQcomSaharaReadData && ioQcomSaharaGet32(rdElf.data() + 8) == 0x15u);

        uint8_t elf64[64] = { 0x7f, 'E', 'L', 'F', 2 };
        elf64[0x20] = 64u; elf64[0x36] = 56u; elf64[0x38] = 1u;
        bb->handleChannelWrite(kIOQcomBbChSahara, elf64, 64u);
        auto rdPh = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(rdPh.data()) == kIOQcomSaharaReadData && ioQcomSaharaGet32(rdPh.data() + 16) == 56u);

        uint8_t phdr[56] = {};
        ioQcomSaharaPut32(phdr + 8, 128u); /* offset */
        ioQcomSaharaPut32(phdr + 32, 32u); /* filesz */
        bb->handleChannelWrite(kIOQcomBbChSahara, phdr, 56u);
        auto rdSeg = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(rdSeg.data()) == kIOQcomSaharaReadData && ioQcomSaharaGet32(rdSeg.data() + 16) == 32u);

        uint8_t seg[32] = {};
        bb->handleChannelWrite(kIOQcomBbChSahara, seg, 32u);
        auto endTx = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(endTx.data()) == kIOQcomSaharaEndImageTx);

        uint8_t done[8] = {};
        ioQcomSaharaPut32(done + 0, kIOQcomSaharaDone);
        ioQcomSaharaPut32(done + 4, 8u);
        bb->handleChannelWrite(kIOQcomBbChSahara, done, 8u);
        auto doneRsp = readFrame(bb, kIOQcomBbChSahara, sahOwner);
        assert(ioQcomSaharaGet32(doneRsp.data()) == kIOQcomSaharaDoneResp && ioQcomSaharaGet32(doneRsp.data() + 8) == 1u);
        bb->handleChannelClose(kIOQcomBbChSahara, sahOwner);
        bb->handleChannelClose(kIOQcomBbChPbl, pblOwner);
    }

    void *qOwner = (void *)0x2001;
    assert(bb->handleChannelOpen(kIOQcomBbChQmux1, qOwner) == kIOReturnSuccess);

    /* T4: CTL_SYNC returns ONLY response (NEVER an indication!) + CTL_GET_VERSION_INFO lists BSP/RFS */
    {
        auto syncReq = makeCtlReq(1u, kIOQcomCtlSync);
        bb->handleChannelWrite(kIOQcomBbChQmux1, syncReq.data(), (uint32_t)syncReq.size());
        auto syncRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(syncRsp[6] == kIOQcomQmuxCtlResponse && ioQcomQmuxRd16(&syncRsp[8]) == kIOQcomCtlSync);
        assert(!hasFrame(bb, kIOQcomBbChQmux1, qOwner)); /* NO spurious SYNC indication! */

        auto verReq = makeCtlReq(2u, kIOQcomCtlGetVersionInfo);
        bb->handleChannelWrite(kIOQcomBbChQmux1, verReq.data(), (uint32_t)verReq.size());
        auto verRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(verRsp[6] == kIOQcomQmuxCtlResponse && ioQcomQmuxRd16(&verRsp[8]) == kIOQcomCtlGetVersionInfo);
    }

    /* T5: BSP (0xe2) Activation (0xb00c with TLV 0x15=1 + UIM-snooped ICCID 0x42 & IMSI 0x43) + File Push (0xa000->0xa001) */
    {
        uint8_t bspCid = allocCid(bb, qOwner, kIOQcomQmuxSvcBsp, 3u);
        uint8_t uimCid = allocCid(bb, qOwner, kIOQcomQmuxSvcUim, 4u);

        auto actReq = makeSvcReq(kIOQcomQmuxSvcBsp, bspCid, 1u, kIOQcomBspActivationReg);
        bb->handleChannelWrite(kIOQcomBbChQmux1, actReq.data(), (uint32_t)actReq.size());
        auto actRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(actRsp[4] == kIOQcomQmuxSvcBsp && actRsp[6] == kIOQcomQmuxTypeResponse);
        auto actInd = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(actInd[4] == kIOQcomQmuxSvcBsp && actInd[6] == kIOQcomQmuxTypeIndication);
        uint32_t mlen = 0u;
        const uint8_t *am = ioQcomDataFindTlv(actInd.data() + kIOQcomQmuxHdrLen, (uint32_t)actInd.size() - kIOQcomQmuxHdrLen, 0x15u, &mlen);
        assert(am && mlen == 1u && am[0] == 1u);

        /* UIM Read Transparent EF_ICCID (0x2fe2) + EF_IMSI (0x6f07) snooping -> re-emits BSP 0xb00c with 0x42 & 0x43! */
        qrtr->txLog.clear();
        auto iccReq = makeSvcReq(kIOQcomQmuxSvcUim, uimCid, 10u, kIOQcomQmuxUimReadTransparent,
                                 { 0x02, 0x05, 0x00, 0xe2, 0x2f, 0x02, 0x00, 0x3f });
        bb->handleChannelWrite(kIOQcomBbChQmux1, iccReq.data(), (uint32_t)iccReq.size());
        assert(qrtr->txLog.size() == 1u);
        uint32_t uimPort = qrtr->txLog[0].srcPort;
        /* EF_ICCID raw swapped nibbles for 898603... -> reading order 0x89, 0x86, 0x03... */
        uint8_t iccRspSdu[29] = {
            kIOQcomQmuxTypeResponse, 10, 0, 0x20, 0x00, 22, 0,
            0x02, 4, 0, 0, 0, 0, 0,
            0x11, 12, 0, 10, 0,
            0x98, 0x68, 0x30, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77
        };
        /* Wrong srcPort MUST be rejected! */
        qrtr->injectModemData(0u, 999u /* wrong port */, uimPort, iccRspSdu, sizeof(iccRspSdu));
        assert(!hasFrame(bb, kIOQcomBbChQmux1, qOwner));
        /* Correct (node=0, port=59) accepted + triggers BSP activation ind with TLV 0x42! */
        qrtr->injectModemData(0u, 59u, uimPort, iccRspSdu, sizeof(iccRspSdu));
        auto uimRsp1 = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(uimRsp1[4] == kIOQcomQmuxSvcUim);
        auto bspInd2 = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(bspInd2[4] == kIOQcomQmuxSvcBsp && bspInd2[6] == kIOQcomQmuxTypeIndication);
        uint32_t ilen = 0u;
        const uint8_t *ic = ioQcomDataFindTlv(bspInd2.data() + kIOQcomQmuxHdrLen, (uint32_t)bspInd2.size() - kIOQcomQmuxHdrLen, 0x42u, &ilen);
        assert(ic && ilen == 10u && ic[0] == 0x89u && ic[1] == 0x86u && ic[2] == 0x03u);

        /* EF_IMSI (0x6f07) with parity nibble (0x49 -> digit1='4', skips parity 0x9!) -> 46011... */
        auto imsiReq = makeSvcReq(kIOQcomQmuxSvcUim, uimCid, 11u, kIOQcomQmuxUimReadTransparent,
                                  { 0x02, 0x07, 0x00, 0x07, 0x6f, 0x04, 0x00, 0x3f, 0xff, 0x7f });
        bb->handleChannelWrite(kIOQcomBbChQmux1, imsiReq.data(), (uint32_t)imsiReq.size());
        uint8_t imsiRspSdu[28] = {
            kIOQcomQmuxTypeResponse, 11, 0, 0x20, 0x00, 21, 0,
            0x02, 4, 0, 0, 0, 0, 0,
            0x11, 11, 0, 9, 0,
            0x08, 0x49, 0x06, 0x11, 0x50, 0x12, 0x34, 0x56, 0x78
        };
        qrtr->injectModemData(0u, 59u, uimPort, imsiRspSdu, sizeof(imsiRspSdu));
        (void)readFrame(bb, kIOQcomBbChQmux1, qOwner); /* UIM rsp */
        auto bspInd3 = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        const uint8_t *im = ioQcomDataFindTlv(bspInd3.data() + kIOQcomQmuxHdrLen, (uint32_t)bspInd3.size() - kIOQcomQmuxHdrLen, 0x43u, &ilen);
        assert(im && ilen == 8u && im[0] == 0x46u && im[1] == 0x01u && im[2] == 0x10u);

        /* BSP 0xa000 2-segment CarrierBundle push -> TLV 0x40=1, then 0x40=2 + 0xa001 indication! */
        auto seg0 = makeSvcReq(kIOQcomQmuxSvcBsp, bspCid, 2u, kIOQcomBspSendFile,
                               { 0x01, 0x08, 0x00, 0x05, 0x00, 0x00, 0x00, 0x02, 0x00, 0xaa, 0xbb });
        bb->handleChannelWrite(kIOQcomBbChQmux1, seg0.data(), (uint32_t)seg0.size());
        auto seg0Rsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        const uint8_t *ns = ioQcomDataFindTlv(seg0Rsp.data() + kIOQcomQmuxHdrLen, (uint32_t)seg0Rsp.size() - kIOQcomQmuxHdrLen, 0x40u, &ilen);
        assert(ns && ilen == 2u && ioQcomQmuxRd16(ns) == 1u);
        assert(!hasFrame(bb, kIOQcomBbChQmux1, qOwner));

        auto seg1 = makeSvcReq(kIOQcomQmuxSvcBsp, bspCid, 3u, kIOQcomBspSendFile,
                               { 0x01, 0x08, 0x00, 0x05, 0x00, 0x01, 0x00, 0x02, 0x00, 0xcc, 0xdd });
        bb->handleChannelWrite(kIOQcomBbChQmux1, seg1.data(), (uint32_t)seg1.size());
        auto seg1Rsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        ns = ioQcomDataFindTlv(seg1Rsp.data() + kIOQcomQmuxHdrLen, (uint32_t)seg1Rsp.size() - kIOQcomQmuxHdrLen, 0x40u, &ilen);
        assert(ns && ilen == 2u && ioQcomQmuxRd16(ns) == 2u);
        auto fDone = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(fDone[4] == kIOQcomQmuxSvcBsp && fDone[6] == kIOQcomQmuxTypeIndication && ioQcomQmuxRd16(&fDone[9]) == kIOQcomBspFileStatusInd);
    }

    /* T6: RFS (0x2c) 0x0020 Sync -> NO_EFFECT (26) + TLV 0x11=0x1f */
    {
        uint8_t rfsCid = allocCid(bb, qOwner, kIOQcomQmuxSvcRfs, 5u);
        auto rfsSync = makeSvcReq(kIOQcomQmuxSvcRfs, rfsCid, 1u, kIOQcomRfsSync, { 0x01, 4, 0, 0, 0, 0, 0 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, rfsSync.data(), (uint32_t)rfsSync.size());
        auto rsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(ioQcomDataRespError(rsp.data() + kIOQcomQmuxHdrLen, (uint32_t)rsp.size() - kIOQcomQmuxHdrLen) == kIOQcomQmuxErrNoEffect);
        uint32_t rlen = 0u;
        const uint8_t *rv = ioQcomDataFindTlv(rsp.data() + kIOQcomQmuxHdrLen, (uint32_t)rsp.size() - kIOQcomQmuxHdrLen, 0x11u, &rlen);
        assert(rv && rlen == 4u && ioQcomDataRd32(rv) == 0x1fu);
    }

    /* T7: NAS multiplexer (10 host clients -> <= 2 upstream QRTR ports!) + 0x555b shim */
    {
        qrtr->txLog.clear();
        std::vector<uint8_t> nasCids;
        for (int i = 0; i < 10; ++i) {
            nasCids.push_back(allocCid(bb, qOwner, kIOQcomQmuxSvcNas, (uint8_t)(20 + i)));
        }
        for (int i = 0; i < 10; ++i) {
            auto req = makeSvcReq(kIOQcomQmuxSvcNas, nasCids[i], (uint16_t)(100 + i), 0x0024u);
            bb->handleChannelWrite(kIOQcomBbChQmux1, req.data(), (uint32_t)req.size());
        }
        assert(qrtr->txLog.size() == 10u);
        for (const auto &tx : qrtr->txLog) {
            assert(tx.srcPort == kIOQcomNasMuxPortBase); /* ALL 10 multiplexed onto 1 upstream port! */
        }
        /* Reply to 3rd request -> must restore origTxn (102) and cid (nasCids[2])! */
        uint16_t mtxn2 = ioQcomQmuxRd16(qrtr->txLog[2].body.data() + 1);
        uint8_t nasRsp[14] = { kIOQcomQmuxTypeResponse, (uint8_t)(mtxn2 & 0xff), (uint8_t)(mtxn2 >> 8), 0x24, 0x00, 7, 0,
                               0x02, 4, 0, 0, 0, 0, 0 };
        qrtr->injectModemData(0u, 57u, kIOQcomNasMuxPortBase, nasRsp, sizeof(nasRsp));
        auto got = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(got[4] == kIOQcomQmuxSvcNas && got[5] == nasCids[2] && ioQcomQmuxRd16(&got[7]) == 102u);

        /* T7b: NAS 0x0003 Apple-only >=0x80 TLVs -> stripped to empty & answered locally SUCCESS (fixes MPSS err 17)! */
        qrtr->txLog.clear();
        auto nas03AppleOnly = makeSvcReq(kIOQcomQmuxSvcNas, nasCids[0], 200u, 0x0003u, { 0xa0, 1, 0, 1, 0xb0, 1, 0, 1 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, nas03AppleOnly.data(), (uint32_t)nas03AppleOnly.size());
        assert(qrtr->txLog.empty());
        auto nas03Rsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(nas03Rsp[4] == kIOQcomQmuxSvcNas && ioQcomQmuxRd16(&nas03Rsp[7]) == 200u);
        assert(ioQcomDataRespError(nas03Rsp.data() + kIOQcomQmuxHdrLen, (uint32_t)nas03Rsp.size() - kIOQcomQmuxHdrLen) == 0u);

        /* NAS 0x0003 mixed standard (0x16=1, 0x55=1) + Apple (0xa0=1) -> strips 0xa0, forwards standard TLVs,
         * and second client sending 0x55=0 preserves 0x55=1 via monotonic OR-union! */
        auto nas03Mix = makeSvcReq(kIOQcomQmuxSvcNas, nasCids[0], 201u, 0x0003u,
            { 0x16, 1, 0, 1, 0x55, 1, 0, 1, 0xa0, 1, 0, 1 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, nas03Mix.data(), (uint32_t)nas03Mix.size());
        assert(qrtr->txLog.size() == 1u);
        assert(qrtr->txLog[0].body.size() == kIOQcomQmuxSduHdrLen + 8u);
        assert(ioQcomDataFindTlv(qrtr->txLog[0].body.data(), (uint32_t)qrtr->txLog[0].body.size(), 0xa0u, nullptr) == nullptr);
        assert(ioQcomDataFindTlv(qrtr->txLog[0].body.data(), (uint32_t)qrtr->txLog[0].body.size(), 0x55u, nullptr) != nullptr);
        auto nas03Clr = makeSvcReq(kIOQcomQmuxSvcNas, nasCids[1], 202u, 0x0003u, { 0x55, 1, 0, 0 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, nas03Clr.data(), (uint32_t)nas03Clr.size());
        assert(qrtr->txLog.size() == 2u);
        uint32_t v55l = 0u;
        const uint8_t *v55 = ioQcomDataFindTlv(qrtr->txLog[1].body.data(), (uint32_t)qrtr->txLog[1].body.size(), 0x55u, &v55l);
        assert(v55 && v55l == 1u && v55[0] == 1u);
    }

    /* T8: DMS 0x002e 4/5->1 rewrite + 8s pending timeout guard + WDS 0x0020 gated under sweetbb=2 + WDS 0x0028(255) + Endpoint {4,1} */
    {
        uint8_t dmsCid = allocCid(bb, qOwner, kIOQcomQmuxSvcDms, 40u);
        uint8_t wdsCid = allocCid(bb, qOwner, kIOQcomQmuxSvcWds, 41u);
        uint8_t pdcCid = allocCid(bb, qOwner, kIOQcomQmuxSvcPdc, 42u);

        /* DMS SetOpMode(RESET=4) -> rewritten to LOW_POWER(1) on wire! */
        qrtr->txLog.clear();
        auto dmsReset = makeSvcReq(kIOQcomQmuxSvcDms, dmsCid, 50u, kIOQcomDmsSetOpMode, { 0x01, 1, 0, 4 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, dmsReset.data(), (uint32_t)dmsReset.size());
        assert(qrtr->txLog.size() == 1u && qrtr->txLog[0].body.back() == kIOQcomDmsModeLowPower);

        /* Do NOT answer DMS txn 50: advance clock by 8000ms -> sweepExpiredPending emits QMI_ERR_INTERNAL! */
        gNowMs += kIOQcomBbPendTimeoutMs;
        bb->sweepExpiredPending(gNowMs);
        auto expRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(expRsp[4] == kIOQcomQmuxSvcDms && ioQcomQmuxRd16(&expRsp[7]) == 50u);
        assert(ioQcomDataRespError(expRsp.data() + kIOQcomQmuxHdrLen, (uint32_t)expRsp.size() - kIOQcomQmuxHdrLen) == kIOQcomQmuxErrInternal);

        /* WDS 0x0020 StartNetwork gated cleanly under sweetbb=2 -> QMI_ERR_CALL_FAILED (0x000e) + WDS 0x0022 IND */
        qrtr->txLog.clear();
        auto wdsStart = makeSvcReq(kIOQcomQmuxSvcWds, wdsCid, 60u, kIOQcomWdsStartNetwork);
        bb->handleChannelWrite(kIOQcomBbChQmux1, wdsStart.data(), (uint32_t)wdsStart.size());
        assert(qrtr->txLog.empty());
        auto wdsGateRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(ioQcomDataRespError(wdsGateRsp.data() + kIOQcomQmuxHdrLen, (uint32_t)wdsGateRsp.size() - kIOQcomQmuxHdrLen) == 0x000eu);
        auto wdsGateInd = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(wdsGateInd[4] == kIOQcomQmuxSvcWds && wdsGateInd[6] == kIOQcomQmuxTypeIndication && ioQcomQmuxRd16(&wdsGateInd[9]) == kIOQcomWdsPacketSvcStatus);

        /* WDS 0x0028 ModifyProfile(profile 255) answered locally */
        auto wdsMod = makeSvcReq(kIOQcomQmuxSvcWds, wdsCid, 61u, kIOQcomWdsModifyProfile, { 0x01, 2, 0, 0, 255 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, wdsMod.data(), (uint32_t)wdsMod.size());
        assert(qrtr->txLog.empty());
        auto wdsModRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(ioQcomDataRespError(wdsModRsp.data() + kIOQcomQmuxHdrLen, (uint32_t)wdsModRsp.size() - kIOQcomQmuxHdrLen) == 0u);

        /* WDS 0x00a2 BindMuxDataPort & WDA 0x0020 SetDataFormat answered locally SUCCESS under sweetbb=2 (pre-IPA),
         * while pure ioQcomBbRewriteEndpoint still inserts SM8150 Embedded {4, 1} for sweetbb=3! */
        uint8_t wdaCid = allocCid(bb, qOwner, kIOQcomQmuxSvcWda, 43u);
        qrtr->txLog.clear();
        auto wdsBind = makeSvcReq(kIOQcomQmuxSvcWds, wdsCid, 62u, kIOQcomWdsBindMuxDataPort, { 0x11, 1, 0, 1 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, wdsBind.data(), (uint32_t)wdsBind.size());
        assert(qrtr->txLog.empty());
        auto wdsBindRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(ioQcomDataRespError(wdsBindRsp.data() + kIOQcomQmuxHdrLen, (uint32_t)wdsBindRsp.size() - kIOQcomQmuxHdrLen) == 0u);

        auto wdaFmt = makeSvcReq(kIOQcomQmuxSvcWda, wdaCid, 63u, kIOQcomWdaSetDataFormat, { 0x11, 4, 0, 2, 0, 0, 0 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, wdaFmt.data(), (uint32_t)wdaFmt.size());
        assert(qrtr->txLog.empty());
        auto wdaFmtRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(ioQcomDataRespError(wdaFmtRsp.data() + kIOQcomQmuxHdrLen, (uint32_t)wdaFmtRsp.size() - kIOQcomQmuxHdrLen) == 0u);

        uint8_t epOut[64];
        IOQcomEndpointFixResult efix = ioQcomBbRewriteEndpoint(kIOQcomQmuxSvcWds,
            wdsBind.data() + kIOQcomQmuxHdrLen, (uint32_t)wdsBind.size() - kIOQcomQmuxHdrLen, epOut, sizeof(epOut));
        assert(efix.inserted && efix.len > 0u);
        uint32_t eplen = 0u;
        const uint8_t *ep = ioQcomDataFindTlv(epOut, efix.len, 0x10u, &eplen);
        assert(ep && eplen == 8u && ioQcomDataRd32(ep) == kIOQcomEpEmbedded && ioQcomDataRd32(ep + 4) == kIOQcomEpEmbeddedIface);

        /* WDS outbound Apple TLV 0xdd stripped before forwarding */
        qrtr->txLog.clear();
        auto wdsProf = makeSvcReq(kIOQcomQmuxSvcWds, wdsCid, 64u, 0x0027u, { 0x10, 1, 0, 1, 0xdd, 2, 0, 1, 0 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, wdsProf.data(), (uint32_t)wdsProf.size());
        assert(qrtr->txLog.size() == 1u);
        assert(qrtr->txLog[0].body.size() == kIOQcomQmuxSduHdrLen + 4u);
        assert(ioQcomDataFindTlv(qrtr->txLog[0].body.data(), (uint32_t)qrtr->txLog[0].body.size(), 0xddu, nullptr) == nullptr);

        /* PDC 0x0027 ActivateConfig -> local success + 0x0027 indication echoing token 0x10 */
        auto pdcAct = makeSvcReq(kIOQcomQmuxSvcPdc, pdcCid, 70u, kIOQcomPdcActivateConfig, { 0x10, 4, 0, 0x34, 0x12, 0, 0 });
        bb->handleChannelWrite(kIOQcomBbChQmux1, pdcAct.data(), (uint32_t)pdcAct.size());
        auto pdcRsp = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(ioQcomDataRespError(pdcRsp.data() + kIOQcomQmuxHdrLen, (uint32_t)pdcRsp.size() - kIOQcomQmuxHdrLen) == 0u);
        auto pdcInd = readFrame(bb, kIOQcomBbChQmux1, qOwner);
        assert(pdcInd[4] == kIOQcomQmuxSvcPdc && pdcInd[6] == kIOQcomQmuxTypeIndication);

        /* WDS 0x0020 3GPP failure (type=6) -> synthesizes WDS 0x0022 Packet Service Status indication! */
        uint8_t wdsFailRsp[26] = {
            kIOQcomQmuxTypeResponse, 71, 0, 0x20, 0x00, 19, 0,
            0x02, 4, 0, 1, 0, 0x0e, 0x00,
            0x10, 2, 0, 0x01, 0x00,
            0x11, 4, 0, 0x06, 0x00, 0x33, 0x00
        };
        uint8_t synthTlvs[32];
        uint32_t sl = ioQcomBbSynthWdsFailureIndTlvs(kIOQcomQmuxSvcWds, wdsFailRsp, sizeof(wdsFailRsp), 4u, synthTlvs, sizeof(synthTlvs));
        assert(sl > 0u && synthTlvs[0] == 0x01u && synthTlvs[3] == 1u);
    }

    /* T9: SSR lifecycle drops servers, silences host QMUX, and recovers when MPSS re-announces */
    {
        bb->onModemSsrBeforeShutdown();
        assert(bb->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.transportLost && !snap.modemReady && snap.serversKnown == 0u && snap.ssrResets == 1u);
        bb->onModemSsrAfterShutdown();
        qrtr->injectServer(2u,  2u, 0u, 72u);
        qrtr->injectServer(11u, 2u, 0u, 59u);
        assert(bb->copySnapshot(&snap) == kIOReturnSuccess && snap.modemReady && !snap.transportLost);
    }

    bb->handleChannelClose(kIOQcomBbChQmux1, qOwner);
    bb->stop(bprov); bb->release(); bprov->release();
    qrtr->stop(qprov); qrtr->release(); qprov->release();

    assert(gLongestLog <= 254u);
    printf("PASS: B1 IOQcomBaseband full bridge (22 svcs, BHI/Sahara, CTL, NAS mux, BSP/RFS, shims, 8s guard, SSR, longest_log=%u/254)\n", gLongestLog);
    return 0;
}
"""

def build_and_run(td: Path, overrides: dict, tag: str) -> int:
    inc = td / "inc"
    for rel, content in SHIMS.items():
        p = inc / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
    (td / "bsd/dev").mkdir(parents=True, exist_ok=True)
    (td / "bsd/dev/sweet_log_level.h").write_text(SHIMS["bsd/dev/sweet_log_level.h"])
    sarm = td / "iokit/Kernel/arm"
    sarm.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomServiceReady.h", "IOQcomQRTR.h", "IOQcomQRTR.cpp",
               "IOQcomBasebandControl.h", "IOQcomBasebandSahara.h",
               "IOQcomBasebandQmux.h", "IOQcomBasebandData.h",
               "IOQcomBasebandPdp.h", "IOQcomBasebandPending.h",
               "IOQcomBasebandIms.h", "IOQcomBasebandPolicy.h",
               "IOQcomBaseband.h", "IOQcomBaseband.cpp"):
        (sarm / fn).write_text(overrides.get(fn, (arm / fn).read_text()))
    (td / "harness.cpp").write_text(HARNESS)
    exe = td / f"test_{tag}"
    c = subprocess.run([
        "clang++", "-std=gnu++17", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror", "-Wimplicit-int-conversion",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-DARM64_BOARD_CONFIG_MH2LM=1", "-DSWEET_BB_HOST_TEST=1",
        "-Wno-unused-function",
        "-I", str(sarm), "-I", str(inc),
        str(sarm / "IOQcomQRTR.cpp"),
        str(sarm / "IOQcomBaseband.cpp"),
        str(td / "harness.cpp"),
        "-o", str(exe),
    ], capture_output=True, text=True)
    if c.returncode != 0:
        print(f"COMPILE FAIL ({tag}):\n{c.stderr}", file=sys.stderr)
        return 99
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
    if tag == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
    return r.returncode

with tempfile.TemporaryDirectory(prefix="bb-b1-") as tmp:
    td = Path(tmp)
    assert build_and_run(td / "base", {}, "baseline") == 0

    mutations = [
        ("M1_zero_initial_manager_state",
         {"IOQcomBasebandControl.h": ctrl_h.replace("kIOQcomBbInitialManagerState = 3ULL;", "kIOQcomBbInitialManagerState = 0ULL;")}),
        ("M2_power_off_triggers_reset",
         {"IOQcomBasebandControl.h": ctrl_h.replace("if (selector == kIOQcomBbSelPower && in && nin >= 1u && in[0] != 0ULL)", "if (selector == kIOQcomBbSelPower && in && nin >= 1u)")}),
        ("M3_wrong_bhi_pk_hash",
         {"IOQcomBasebandSahara.h": sah_h.replace("0xcc, 0x31, 0x53, 0xa8,", "0x00, 0x31, 0x53, 0xa8,")}),
        ("M4_wrong_mav17_chip_id",
         {"IOQcomBasebandSahara.h": sah_h.replace("kIOQcomBbMav17ChipId = 0x0003b0e1u,", "kIOQcomBbMav17ChipId = 0x0003b0e0u,")}),
        ("M5_skip_src_port_check",
         {"IOQcomBasebandQmux.h": qmux_h.replace("if (!srv || srv->node != srcNode || srv->port != srcPort)", "if (!srv || srv->node != srcNode)")}),
        ("M6_wrong_bsp_act_mode_enabled",
         {"IOQcomBasebandData.h": data_h.replace("kIOQcomBspActModeDisabled   = 1u,", "kIOQcomBspActModeDisabled   = 0u,")}),
        ("M7_wrong_rfs_nothing_to_sync",
         {"IOQcomBasebandData.h": data_h.replace("kIOQcomRfsNothingToSync     = 0x1fu,", "kIOQcomRfsNothingToSync     = 0x00u,")}),
        ("M8_skip_imsi_parity_strip",
         {"IOQcomBasebandData.h": data_h.replace("if (i > 1u) {", "if (true) {")}),
        ("M9_skip_dms_reset_rewrite",
         {"IOQcomBasebandPending.h": pend_h.replace("sdu[at + 3] = (uint8_t)kIOQcomDmsModeLowPower;", "sdu[at + 3] = (uint8_t)mode;")}),
        ("M10_skip_pending_expiry",
         {"IOQcomBasebandPending.h": pend_h.replace("if (!e->used || (uint32_t)(nowMs - e->sentMs) < kIOQcomBbPendTimeoutMs) continue;", "(void)nowMs; continue;")}),
        ("M11_skip_wds_endpoint_insert",
         {"IOQcomBasebandData.h": data_h.replace("tlvType = 0x10u; allowInsert = true;", "tlvType = 0x10u; allowInsert = false;", 1)}),
        ("M12_skip_wds_sweetbb2_gate",
         {"IOQcomBaseband.cpp": bb_cpp.replace(
             "if (!isFullDataEnabled()) {",
             "if (false && !isFullDataEnabled()) {")}),
        ("M13_skip_apple_tlv_strip",
         {"IOQcomBasebandQmux.h": qmux_h.replace("if (ioQcomBbIsAppleVendorTlv(service, msgId, t)) {", "if (false && ioQcomBbIsAppleVendorTlv(service, msgId, t)) {")}),
        ("M14_skip_empty_nas03_local_ok",
         {"IOQcomBasebandQmux.h": qmux_h.replace("if (ctlen == 0u && stripped > 0u) {", "if (false && ctlen == 0u && stripped > 0u) {")}),
    ]
    def run_mut(item):
        name, ov = item
        for fn, txt in ov.items():
            assert txt != (arm / fn).read_text(), f"NO-OP mutation: {name} ({fn})"
        rc = build_and_run(td / name, ov, name)
        return name, rc

    with ThreadPoolExecutor(max_workers=6) as ex:
        for name, rc in ex.map(run_mut, mutations):
            assert rc != 0 and rc != 99, f"MUTATION NOT RUNTIME-KILLED: {name} (rc={rc})"
            print(f"KILLED mutation: {name} (rc={rc})")

print(f"ALL B1 IOQcomBaseband tests + {len(mutations)}/{len(mutations)} mutations PASSED!")
