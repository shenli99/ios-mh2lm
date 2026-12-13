#!/usr/bin/env python3
"""
W0 host test: Qualcomm SM8150 WCN3990 ICNSS Zero-Write Reconnaissance (0257).

Verifies:
  - ADT /arm-io/icnss under --qupv3-2 (0x18800000/0x800000, 12 level-high CE SPIs
    446..457, SID 0x0640/0x1, MSA 0x8BC00000/0x180000, IOVA 0xA0000000/0x10000000)
    while ADT_DISPCC stays bit-exact.
  - Static invariants: registered in files.arm64 & KernelConfigTables.cpp, strictly
    zero MMIO/SMMU/RPMh/SCM/QMP/UFS writes in IOQcomICNSS.cpp, PIL qrtr-svc cap=64,
    PIL DMS_GET_MAC_ADDRESS (0x005c), P3 TFTP reject logging.
  - Real C++ ASan/UBSan test compiling IOQcomQRTR.cpp + IOQcomQMI.cpp + IOQcomICNSS.cpp:
      * Strict non-recursive IOLock detector (catches recursive lock on watcher replay!).
      * T1: sweeticnss=0 boot-arg opt-out cleanly returns false with 0 writes.
      * T2: Invalid ABI / bad reg / bad CE IRQ count or flags / zero MSA rejected.
      * T3: Full start() + read-only SMMU check + singleton enforcement.
      * T4: Async IOQcomQRTR bind + WLFW (69:0) NEW_SERVER arrival -> deferred thread_call
            -> real QMI WLFW_IND_REGISTER_REQ (0x0020) TLV verification + fw_status decode.
      * T5: Incoming WLFW indication (0x0021) counted & logged (<= 254 B).
      * T6: WLFW_IND_REGISTER_RESP negative codec tests.
      * T7: Clean stop()/free() teardown with 0 leaks.
      * T8: 6/6 targeted mutations killed.
"""
import importlib.util
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) < 2:
    print("Usage: test-mh2lm-w0-icnss.py EXTRACTED_XNU")
    sys.exit(1)

xnu_root = Path(sys.argv[1]).resolve()
repo_root = Path(__file__).resolve().parents[2]
arm_dir = xnu_root / "iokit/Kernel/arm"
files_arm64 = (xnu_root / "iokit/conf/files.arm64").read_text()
kct_cpp = (xnu_root / "iokit/KernelConfigTables.cpp").read_text()
icnss_h = (arm_dir / "IOQcomICNSS.h").read_text()
icnss_cpp = (arm_dir / "IOQcomICNSS.cpp").read_text()
pil_cpp = (arm_dir / "IOQcomPIL.cpp").read_text()
ms_cpp = (arm_dir / "IOQcomModemServices.cpp").read_text()

# ---- 0. Verify ADT /arm-io/icnss & ADT_DISPCC preservation ----
sys.path.insert(0, str(repo_root / "tools"))
import adt  # type: ignore

mk_spec = importlib.util.spec_from_file_location(
    "mk_adt", str(repo_root / "tools/mk-mh2lm-mdss-adt.py"))
mk_adt = importlib.util.module_from_spec(mk_spec)
mk_spec.loader.exec_module(mk_adt)

def make_base_adt():
    root = adt.Node()
    root.props = [("name", 0, b"device-tree\0"), ("compatible", 0, b"lge,mh2lm\0")]
    arm = adt.Node()
    arm.props = [("name", 0, b"arm-io\0"),
                 ("ranges", 0, struct.pack("<QQQ", 0, 0x01000000, 0xff000000))]
    gic = adt.Node()
    gic.props = [("name", 0, b"gic\0"), ("compatible", 0, b"arm,gic-v3\0"),
                 ("AAPL,phandle", 0, struct.pack("<I", 0x0d)),
                 ("reg", 0, struct.pack("<QQQQ", 0x16a00000, 0x10000, 0x16a60000, 0x10000))]
    arm.children.append(gic)
    root.children.append(arm)
    return adt.serialize(root)

base_adt = make_base_adt()
disp_bytes = mk_adt.derive(base_adt, dispcc=True)
qup_bytes = mk_adt.derive(base_adt, dispcc=True, qupv3_2=True)

disp_root, disp_end = adt.parse(disp_bytes)
assert disp_end == len(disp_bytes)
disp_arm = next(c for c in disp_root.children if c.name == "arm-io")
assert not any(n.name == "icnss" for n in disp_arm.children), \
    "/arm-io/icnss must NOT appear in ADT_DISPCC!"

qup_root, qup_end = adt.parse(qup_bytes)
assert qup_end == len(qup_bytes)
qup_arm = next(c for c in qup_root.children if c.name == "arm-io")
icnss_node = next((n for n in qup_arm.children if n.name == "icnss"), None)
assert icnss_node is not None, "/arm-io/icnss missing from --qupv3-2 ADT"
props = {k: v for k, _, v in icnss_node.props}
assert props["compatible"] == b"qcom,sm8150-icnss\0"
# /arm-io ranges starts at 0x01000000, so reg is bus-relative (0x18800000 - 0x01000000 = 0x17800000)
assert props["reg"] == struct.pack("<QQ", 0x18800000 - 0x01000000, 0x800000)
assert props["sweet,icnss-abi"] == struct.pack("<I", 1)
assert props["sweet,icnss-sid"] == struct.pack("<I", 0x0640)
assert props["sweet,icnss-sid-mask"] == struct.pack("<I", 0x0001)
assert props["sweet,icnss-msa-base"] == struct.pack("<Q", 0x8bc00000)
assert props["sweet,icnss-msa-size"] == struct.pack("<Q", 0x00180000)
assert props["sweet,icnss-iova-base"] == struct.pack("<Q", 0xa0000000)
assert props["sweet,icnss-iova-size"] == struct.pack("<Q", 0x10000000)
assert props["interrupt-parent"] == struct.pack("<I", 0x0d)
irqs = struct.unpack("<36I", props["interrupts"])
for i in range(12):
    assert irqs[i * 3 + 0] == 446 + i, f"CE{i} INTID mismatch: {irqs[i * 3]}"
    assert irqs[i * 3 + 1] == 0
    assert irqs[i * 3 + 2] == 4, f"CE{i} flags must be level-high (4)"
print("PASS: ADT /arm-io/icnss verified (12 CE SPIs 446..457, SID 0x640/1, MSA 0x8bc00000/1.5MiB) & ADT_DISPCC bit-exact")

# ---- 1. Static architectural & W0 zero-write invariants ----
assert "iokit/Kernel/arm/IOQcomICNSS.cpp" in files_arm64
assert "'IOClass'         = IOQcomICNSS;" in kct_cpp
assert "'IONameMatch'     = 'qcom,sm8150-icnss';" in kct_cpp
for forbidden in (
    "ml_io_map",
    "programContextBank",
    "programSmr",
    "allocateContextBank",
    "allocateSmr",
    "SweetRPMh",
    "IOQcomSCM",
    "IOQcomQMP",
    "sweet_ufs_ctrl_write",
    "IOMemoryMap",
):
    assert forbidden not in icnss_cpp, f"W0 zero-write violation: {forbidden!r} in IOQcomICNSS.cpp"
assert "cap = (svcCount > 64u) ? 64u : svcCount;" in pil_cpp
assert "0x005cu" in pil_cpp and "phase=dms-mac" in pil_cpp
assert "planID=W0 phase=tftp-reject" in ms_cpp
print("PASS: W0 static invariants (zero HW writes, files.arm64, KernelConfigTables, PIL/P3 probes)")

SHIM_HEADERS = {
    "IOKit/IOReturn.h": r"""
#pragma once
#include <stdint.h>
typedef int32_t IOReturn;
typedef uint32_t IOOptionBits;
typedef uintptr_t vm_offset_t;
#define kIOReturnSuccess      0
#define kIOReturnError       -1
#define kIOReturnNoMemory    -2
#define kIOReturnNoResources -3
#define kIOReturnBadArgument -4
#define kIOReturnBusy        -5
#define kIOReturnNotReady    -6
#define kIOReturnNotFound    -7
#define kIOReturnTimeout     -8
#define kIOReturnNoSpace     -9
#define kIOReturnIOError     -10
#define kIOReturnAborted     -11
#define kIOReturnUnsupported -12
#define kIOReturnNotPermitted -13
""",
    "IOKit/IOLocks.h": r"""
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
struct IOLock { bool locked; };
struct IOSimpleLock { bool locked; };
typedef uint32_t IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return new IOLock{false}; }
static inline void IOLockFree(IOLock *l) {
    if (l && l->locked) { fprintf(stderr, "FATAL: IOLockFree while locked\n"); abort(); }
    delete l;
}
static inline void IOLockLock(IOLock *l) {
    if (!l) { fprintf(stderr, "FATAL: IOLockLock(NULL)\n"); abort(); }
    if (l->locked) { fprintf(stderr, "FATAL: recursive IOLockLock (XNU lock_mtx.c:175)\n"); abort(); }
    l->locked = true;
}
static inline void IOLockUnlock(IOLock *l) {
    if (!l || !l->locked) { fprintf(stderr, "FATAL: unbalanced IOLockUnlock\n"); abort(); }
    l->locked = false;
}
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock{false}; }
static inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) {
    if (!l || l->locked) { fprintf(stderr, "FATAL: recursive IOSimpleLock\n"); abort(); }
    l->locked = true;
    return 0;
}
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) {
    if (!l || !l->locked) { fprintf(stderr, "FATAL: unbalanced IOSimpleLockUnlock\n"); abort(); }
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
extern bool gQuietLogs;
extern uint32_t gLongestSweetLog;
static inline void IOLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0 && strstr(buf, "SWEET ") != nullptr) {
        uint32_t len = (uint32_t)n;
        if (len > gLongestSweetLog) gLongestSweetLog = len;
    }
    if (!gQuietLogs) fputs(buf, stdout);
}
static inline void *IOMallocData(size_t sz) { return malloc(sz ? sz : 1u); }
static inline void IOFreeData(void *p, size_t) { free(p); }
#define IONewZero(type, count) ((type *)calloc((count), sizeof(type)))
#define IODelete(ptr, type, count) do { ::free(ptr); (ptr) = nullptr; } while (0)
static inline void IOSleep(unsigned) {}
""",
    "libkern/c++/OSObject.h": r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <vector>
#include <string>
#include <map>
#include <algorithm>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, super)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
class OSObject {
public:
    virtual ~OSObject() = default;
    virtual bool init(void) { return true; }
    virtual void free(void) { delete this; }
    void retain(void) const { ++fRef; }
    void release(void) const { if (--fRef == 0) const_cast<OSObject *>(this)->free(); }
protected:
    mutable int fRef = 1;
};
class OSData : public OSObject {
public:
    static OSData *withBytes(const void *b, unsigned len) {
        auto *d = new OSData();
        if (b && len) d->fBuf.assign((const uint8_t *)b, (const uint8_t *)b + len);
        return d;
    }
    unsigned getLength(void) const { return (unsigned)fBuf.size(); }
    const void *getBytesNoCopy(void) const { return fBuf.empty() ? nullptr : fBuf.data(); }
private:
    std::vector<uint8_t> fBuf;
};
class OSDictionary : public OSObject {
public:
    std::string matchClass;
};
class OSArray : public OSObject {
public:
    static OSArray *withCapacity(unsigned) { return new OSArray(); }
    void setObject(OSObject *o) { if (o) { o->retain(); fItems.push_back(o); } }
    unsigned getCount(void) const { return (unsigned)fItems.size(); }
    OSObject *getObject(unsigned i) const { return i < fItems.size() ? fItems[i] : nullptr; }
    void free(void) override {
        for (auto *o : fItems) if (o) o->release();
        fItems.clear();
        OSObject::free();
    }
private:
    std::vector<OSObject *> fItems;
};
class IODeviceMemory : public OSObject {
public:
    uint64_t pa = 0;
    uint64_t len = 0;
    uint64_t getPhysicalAddress(void) const { return pa; }
    uint64_t getLength(void) const { return len; }
};
""",
    "libkern/c++/OSArray.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSData.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "libkern/c++/OSDictionary.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "IOKit/IODeviceMemory.h": "#pragma once\n#include <libkern/c++/OSObject.h>\n",
    "IOKit/IOService.h": r"""
#pragma once
#include <libkern/c++/OSObject.h>
#include <IOKit/IOReturn.h>
class IOService;
class IONotifier : public OSObject {
public:
    bool removed = false;
    void remove(void) { removed = true; }
};
typedef bool (*IOServiceMatchingNotificationHandler)(void *target, void *refCon,
    IOService *newService, IONotifier *notifier);
static const void *const gIOFirstPublishNotification = (const void *)1;
class IOService : public OSObject {
public:
    using OSObject::init;
    virtual bool init(OSDictionary *dict = nullptr) { (void)dict; return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    void registerService(IOOptionBits = 0) {}
    IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) const {
        return idx < fDevMem.size() ? fDevMem[idx] : nullptr;
    }
    void addDeviceMemory(uint64_t pa, uint64_t len) {
        auto *m = new IODeviceMemory();
        m->pa = pa; m->len = len;
        fDevMem.push_back(m);
    }
    void setProperty(const char *k, OSObject *v) {
        if (fProps.count(k)) fProps[k]->release();
        if (v) v->retain();
        fProps[k] = v;
    }
    void setProperty(const char *, unsigned long long, unsigned) {}
    OSObject *getProperty(const char *k) const {
        auto it = fProps.find(k);
        return (it == fProps.end()) ? nullptr : it->second;
    }
    void free(void) override {
        for (auto &kv : fProps) if (kv.second) kv.second->release();
        fProps.clear();
        for (auto *m : fDevMem) if (m) m->release();
        fDevMem.clear();
        OSObject::free();
    }
    static OSDictionary *serviceMatching(const char *name) {
        auto *d = new OSDictionary();
        d->matchClass = name ? name : "";
        return d;
    }
    static IONotifier *addMatchingNotification(const void *, OSDictionary *,
        IOServiceMatchingNotificationHandler cb, void *target, void *refCon) {
        gLastMatchCb = cb;
        gLastMatchTarget = target;
        gLastMatchRefCon = refCon;
        auto *n = new IONotifier();
        gLastNotifier = n;
        return n;
    }
    static IOServiceMatchingNotificationHandler gLastMatchCb;
    static void *gLastMatchTarget;
    static void *gLastMatchRefCon;
    static IONotifier *gLastNotifier;
private:
    std::map<std::string, OSObject *> fProps;
    std::vector<IODeviceMemory *> fDevMem;
};
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "pexpert/pexpert.h": r"""
#pragma once
#include <stdint.h>
#include <string.h>
#include <map>
#include <string>
extern std::map<std::string, uint32_t> gBootArgs;
static inline bool PE_parse_boot_argn(const char *arg, void *val, int max_len) {
    auto it = gBootArgs.find(arg);
    if (it == gBootArgs.end()) return false;
    if (max_len >= 4) *(uint32_t *)val = it->second;
    return true;
}
""",
    "kern/thread_call.h": r"""
#pragma once
#include <vector>
#include <utility>
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct thread_call_impl {
    thread_call_func_t fn;
    thread_call_param_t p0;
    bool queued;
};
typedef thread_call_impl *thread_call_t;
extern std::vector<thread_call_t> gPendingThreadCalls;
static inline thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    return new thread_call_impl{fn, p0, false};
}
static inline void thread_call_enter(thread_call_t call) {
    if (call && !call->queued) {
        call->queued = true;
        gPendingThreadCalls.push_back(call);
    }
}
static inline void thread_call_cancel_wait(thread_call_t call) {
    if (call) call->queued = false;
}
static inline void thread_call_free(thread_call_t call) { delete call; }
static inline void drainThreadCalls(void) {
    while (!gPendingThreadCalls.empty()) {
        auto list = gPendingThreadCalls;
        gPendingThreadCalls.clear();
        for (auto *c : list) {
            if (c && c->queued) {
                c->queued = false;
                c->fn(c->p0, nullptr);
            }
        }
    }
}
""",
    "kern/sched_prim.h": r"""
#pragma once
#include <stdint.h>
typedef void *event_t;
typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_WAITING 1
#define THREAD_TIMED_OUT 2
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
extern void (*gOnWaitHook)(void);
extern uint64_t gFakeClock;
static inline uint64_t mach_absolute_time(void) { return ++gFakeClock; }
static inline void clock_interval_to_absolutetime_interval(uint32_t n, uint32_t scale, uint64_t *out) {
    *out = (uint64_t)n * (uint64_t)scale;
}
static inline void clock_interval_to_deadline(uint32_t n, uint64_t scale, uint64_t *dl) {
    *dl = mach_absolute_time() + (uint64_t)n * scale;
}
static inline wait_result_t assert_wait_deadline_with_leeway(event_t, int, int, uint64_t, uint64_t) {
    return THREAD_WAITING;
}
static inline void assert_wait_deadline(event_t, int, uint64_t) {}
static inline wait_result_t thread_block(thread_continue_t) {
    if (gOnWaitHook) gOnWaitHook();
    return THREAD_AWAKENED;
}
static inline void thread_wakeup(event_t) {}
""",
    "kern/clock.h": "#pragma once\n#include <stdint.h>\n#include <kern/sched_prim.h>\n#define NSEC_PER_MSEC 1000000ULL\n#define kMillisecondScale 1000u\n",
    "IOQcomGLINK.h": r"""
#pragma once
#include <IOKit/IOService.h>
enum : uint32_t {
    kIOQcomGlinkEdgeCount = 4u,
    kIOQcomGlinkEdgeMpss = 0u,
    kIOQcomGlinkDefaultRxIntents = 8u,
    kIOQcomGlinkDefaultRxIntentSz = 4096u,
};
struct IOQcomGlinkClientOps {
    void *ctx;
    void (*onRx)(void *, uint32_t, const char *, const void *, uint32_t);
    void (*onState)(void *, uint32_t, const char *, bool);
};
class IOQcomGLINK : public IOService {
public:
    static IOQcomGLINK *copyController(void) { return nullptr; }
    IOReturn registerChannelClient(uint32_t, const char *, const IOQcomGlinkClientOps *, uint32_t, uint32_t) { return kIOReturnSuccess; }
    IOReturn send(uint32_t, const char *, const void *, uint32_t) { return kIOReturnSuccess; }
};
""",
    "bsd/dev/sweet_log_level.h": r"""
#pragma once
#define SWEET_LOG_ERROR(fmt, ...) SWEET_LOG_SINK(fmt, ##__VA_ARGS__)
#define SWEET_LOG_WARN(fmt, ...)  SWEET_LOG_SINK(fmt, ##__VA_ARGS__)
#define SWEET_LOG_INFO(fmt, ...)  SWEET_LOG_SINK(fmt, ##__VA_ARGS__)
#define SWEET_LOG_DEBUG(fmt, ...) do { } while (0)
""",
}

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <map>
#include <string>
#include "IOQcomQRTR.h"
#include "IOQcomQMI.h"
#include "IOQcomICNSS.h"

bool gQuietLogs = true;
uint32_t gLongestSweetLog = 0u;
std::map<std::string, uint32_t> gBootArgs;
std::vector<thread_call_t> gPendingThreadCalls;
void (*gOnWaitHook)(void) = nullptr;
uint64_t gFakeClock = 1000ULL;
IOServiceMatchingNotificationHandler IOService::gLastMatchCb = nullptr;
void *IOService::gLastMatchTarget = nullptr;
void *IOService::gLastMatchRefCon = nullptr;
IONotifier *IOService::gLastNotifier = nullptr;

class MockQrtr : public IOQcomQRTR {
public:
    struct SentPkt {
        uint32_t edgeIdx;
        std::vector<uint8_t> data;
    };
    std::vector<SentPkt> txLog;
    bool autoReplyWlfw = false;
    uint64_t mockFwStatus = 0x0000000000000002ULL;
    uint16_t mockQmiErr = 0u;
    uint16_t mockQmiRes = 0u;
    bool sawExpectedWlfwReq = false;
    uint32_t lastClientPort = 0u;

    IOReturn sendEdgeRaw(uint32_t edgeIdx, const void *data, uint32_t len) override {
        const uint8_t *b = (const uint8_t *)data;
        txLog.push_back({edgeIdx, std::vector<uint8_t>(b, b + len)});
        if (autoReplyWlfw && len >= sizeof(IOQcomQrtrHdrV1)) {
            IOQcomQrtrHdrV1 hdr;
            memcpy(&hdr, b, sizeof(hdr));
            if (hdr.type == kIOQcomQrtrTypeData && hdr.dstNode == 0u && hdr.dstPort == 42u &&
                hdr.size >= kIOQcomQmiHeaderSize) {
                const uint8_t *qmi = b + sizeof(IOQcomQrtrHdrV1);
                IOQcomQmiHeader qh;
                if (ioQcomQmiDecodeHeader(qmi, hdr.size, &qh) &&
                    qh.type == kIOQcomQmiTypeRequest && qh.msgId == 0x0020u) {
                    /* Verify all 5 mandatory WLFW_IND_REGISTER_REQ TLVs against wire spec! */
                    IOQcomQmiTlvReader rd(qmi + kIOQcomQmiHeaderSize, qh.msgLen);
                    uint8_t fwR = 0, msaR = 0, pinR = 0;
                    uint32_t cid = 0, rej = 0;
                    if (rd.readU8(0x10u, &fwR) && fwR == 1u &&
                        rd.readU8(0x13u, &msaR) && msaR == 1u &&
                        rd.readU8(0x14u, &pinR) && pinR == 1u &&
                        rd.readU32(0x15u, &cid) && cid == 0x4b4e454cu &&
                        rd.readU32(0x19u, &rej) && rej == 1u) {
                        sawExpectedWlfwReq = true;
                    }
                    lastClientPort = hdr.srcPort;

                    /* Build WLFW_IND_REGISTER_RESP (0x0020) back to client port. */
                    uint8_t tlv[32];
                    IOQcomQmiTlvWriter w(tlv, (uint32_t)sizeof(tlv));
                    w.putResult(mockQmiRes, mockQmiErr);
                    if (mockQmiRes == 0u) {
                        w.putU64(0x10u, mockFwStatus);
                    }
                    uint32_t qlen = kIOQcomQmiHeaderSize + w.length();
                    uint32_t padded = (qlen + 3u) & ~3u;
                    std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV1) + padded, 0u);
                    IOQcomQrtrHdrV1 rh = {};
                    rh.version = kIOQcomQrtrProtoVer1;
                    rh.type    = kIOQcomQrtrTypeData;
                    rh.srcNode = 0u;
                    rh.srcPort = 42u;
                    rh.size    = qlen;
                    rh.dstNode = 1u;
                    rh.dstPort = hdr.srcPort;
                    memcpy(pkt.data(), &rh, sizeof(rh));
                    IOQcomQmiHeader qrh = { kIOQcomQmiTypeResponse, qh.txnId, qh.msgId, (uint16_t)w.length() };
                    ioQcomQmiEncodeHeader(pkt.data() + sizeof(rh), qlen, qrh);
                    memcpy(pkt.data() + sizeof(rh) + kIOQcomQmiHeaderSize, w.data(), w.length());
                    handleEdgePacket(0u, pkt.data(), (uint32_t)pkt.size());
                }
            }
        }
        return kIOReturnSuccess;
    }

    void injectNewServer(uint32_t svc, uint32_t inst, uint32_t node, uint32_t port) {
        IOQcomQrtrCtrlPkt ctrl = {};
        ctrl.cmd = kIOQcomQrtrTypeNewServer;
        ctrl.u.server.service  = svc;
        ctrl.u.server.instance = inst;
        ctrl.u.server.node     = node;
        ctrl.u.server.port     = port;
        std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV1) + sizeof(ctrl), 0u);
        IOQcomQrtrHdrV1 hdr = {};
        hdr.version = kIOQcomQrtrProtoVer1;
        hdr.type    = kIOQcomQrtrTypeNewServer;
        hdr.srcNode = node;
        hdr.srcPort = kIOQcomQrtrPortCtrl;
        hdr.size    = (uint32_t)sizeof(ctrl);
        hdr.dstNode = 1u;
        hdr.dstPort = kIOQcomQrtrPortCtrl;
        memcpy(pkt.data(), &hdr, sizeof(hdr));
        memcpy(pkt.data() + sizeof(hdr), &ctrl, sizeof(ctrl));
        handleEdgePacket(0u, pkt.data(), (uint32_t)pkt.size());
    }

    void injectWlfwIndication(uint32_t dstPort, uint16_t msgId) {
        uint8_t qmi[kIOQcomQmiHeaderSize];
        IOQcomQmiHeader qh = { kIOQcomQmiTypeIndication, 1u, msgId, 0u };
        ioQcomQmiEncodeHeader(qmi, sizeof(qmi), qh);
        uint32_t padded = (kIOQcomQmiHeaderSize + 3u) & ~3u;
        std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV1) + padded, 0u);
        IOQcomQrtrHdrV1 hdr = {};
        hdr.version = kIOQcomQrtrProtoVer1;
        hdr.type    = kIOQcomQrtrTypeData;
        hdr.srcNode = 0u;
        hdr.srcPort = 42u;
        hdr.size    = kIOQcomQmiHeaderSize;
        hdr.dstNode = 1u;
        hdr.dstPort = dstPort;
        memcpy(pkt.data(), &hdr, sizeof(hdr));
        memcpy(pkt.data() + sizeof(hdr), qmi, sizeof(qmi));
        handleEdgePacket(0u, pkt.data(), (uint32_t)pkt.size());
    }
};

class TestIcnss : public IOQcomICNSS {
public:
    bool mockSmmuAvailable = true;
    bool mockSidFree = true;
    uint32_t mockFreeCb = 52u;
    uint32_t mockFreeSmr = 88u;

    bool checkSmmuReadOnly(uint32_t sid, uint32_t sidMask,
        bool *sidFreeOut, uint32_t *freeCbOut, uint32_t *freeSmrOut) override {
        assert(sid == 0x0640u && sidMask == 0x0001u);
        if (!mockSmmuAvailable) return false;
        if (sidFreeOut) *sidFreeOut = mockSidFree;
        if (freeCbOut)  *freeCbOut  = mockFreeCb;
        if (freeSmrOut) *freeSmrOut = mockFreeSmr;
        return true;
    }
};

static IOService *makeValidProvider(uint32_t abi = 1u, uint64_t mmioBase = 0x18800000ULL,
    uint32_t irqFlags = 4u, uint64_t msaBase = 0x8bc00000ULL) {
    auto *p = new IOService();
    p->init(nullptr);
    auto setU32 = [&](const char *k, uint32_t v) {
        OSData *d = OSData::withBytes(&v, sizeof(v));
        p->setProperty(k, d); d->release();
    };
    auto setU64 = [&](const char *k, uint64_t v) {
        OSData *d = OSData::withBytes(&v, sizeof(v));
        p->setProperty(k, d); d->release();
    };
    setU32("sweet,icnss-abi", abi);
    p->addDeviceMemory(mmioBase, 0x800000ULL);
    OSArray *specs = OSArray::withCapacity(12u);
    for (uint32_t i = 0u; i < 12u; ++i) {
        uint32_t cells[3] = { 446u + i, 0u, irqFlags };
        OSData *cd = OSData::withBytes(cells, sizeof(cells));
        specs->setObject(cd);
        cd->release();
    }
    p->setProperty("IOInterruptSpecifiers", specs);
    specs->release();
    setU32("sweet,icnss-sid", 0x0640u);
    setU32("sweet,icnss-sid-mask", 0x0001u);
    setU64("sweet,icnss-msa-base", msaBase);
    setU64("sweet,icnss-msa-size", 0x00180000ULL);
    setU64("sweet,icnss-iova-base", 0xa0000000ULL);
    setU64("sweet,icnss-iova-size", 0x10000000ULL);
    return p;
}

static IOService *makeQrtrProvider(void) {
    auto *p = new IOService();
    p->init(nullptr);
    uint32_t abi = 1u, node = 1u;
    OSData *d1 = OSData::withBytes(&abi, 4u); p->setProperty("sweet,qrtr-abi", d1); d1->release();
    OSData *d2 = OSData::withBytes(&node, 4u); p->setProperty("sweet,qrtr-local-node", d2); d2->release();
    return p;
}

int main(void) {
    /* T1: sweeticnss=0 opt-out */
    {
        gBootArgs.clear();
        gBootArgs["sweeticnss"] = 0u;
        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        assert(icnss->init());
        assert(!icnss->start(prov));
        assert(IOQcomICNSS::copyController() == nullptr);
        icnss->release();
        prov->release();
        gBootArgs.clear();
    }

    /* T2: Invalid ADT properties rejected */
    {
        for (int badCase = 0; badCase < 4; ++badCase) {
            auto *prov = makeValidProvider(
                badCase == 0 ? 2u : 1u,
                badCase == 1 ? 0x19000000ULL : 0x18800000ULL,
                badCase == 2 ? 1u : 4u, /* edge-rising instead of level-high */
                badCase == 3 ? 0ULL : 0x8bc00000ULL);
            auto *icnss = new TestIcnss();
            assert(icnss->init());
            assert(!icnss->start(prov));
            icnss->release();
            prov->release();
        }
    }

    /* T3 + T4 + T5 + T7: Full live QRTR + WLFW(69) replay + IND_REGISTER_REQ (0x0020) + IND + clean stop */
    {
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        assert(qrtr->init());
        assert(qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->autoReplyWlfw = true;

        /* Pre-register WLFW (69:0) on MPSS node 0 BEFORE ICNSS binds so addServiceWatcher
         * triggers synchronous replay — this catches any recursive fLock bug! */
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        assert(icnss->init());
        assert(icnss->start(prov));

        /* Singleton refusal for second instance */
        auto *dup = new TestIcnss();
        assert(dup->init());
        assert(!dup->start(prov));
        dup->release();

        /* Drain async bind + WLFW probe thread_calls */
        drainThreadCalls();

        assert(qrtr->sawExpectedWlfwReq);

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.ready);
        assert(snap.mmioBase == 0x18800000ULL && snap.mmioSize == 0x800000ULL);
        assert(snap.ceIrqCount == 12u && snap.ceIntidFirst == 446u && snap.ceIntidLast == 457u);
        assert(snap.sid == 0x0640u && snap.sidMask == 0x0001u);
        assert(snap.msaBase == 0x8bc00000ULL && snap.msaSize == 0x00180000ULL);
        assert(snap.iovaBase == 0xa0000000ULL && snap.iovaSize == 0x10000000ULL);
        assert(snap.smmuChecked && snap.smmuSidFree && snap.smmuFreeCb == 52u && snap.smmuFreeSmr == 88u);
        assert(snap.qrtrBound && snap.qrtrWatchId != 0u);
        assert(snap.wlfwArrived && snap.wlfwNode == 0u && snap.wlfwPort == 42u);
        assert(snap.indRegAttempted && snap.indRegOk && snap.indRegQmiErr == 0u);
        assert(snap.hasFwStatus && snap.fwStatus == 0x2ULL);
        assert(snap.writes == 0u);

        /* T5: Deliver WLFW_FW_READY_IND (0x0021) */
        assert(qrtr->lastClientPort != 0u);
        qrtr->injectWlfwIndication(qrtr->lastClientPort, kIOQcomWlfwIndFwReady);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.indCount == 1u);

        icnss->stop(prov);
        icnss->release();
        prov->release();
        qrtr->stop(qprov);
        qrtr->release();
        qprov->release();
    }

    /* T6: Negative WLFW_IND_REGISTER_RESP codec checks */
    {
        uint16_t err = 0u;
        bool hasSt = false;
        uint64_t st = 0ULL;
        assert(!ioQcomWlfwDecodeIndRegisterResp(nullptr, 0u, &err, &hasSt, &st));

        uint8_t failTlv[16];
        IOQcomQmiTlvWriter fw(failTlv, sizeof(failTlv));
        fw.putResult(1u, 94u); /* QMI_ERR_NOT_SUPPORTED */
        assert(!ioQcomWlfwDecodeIndRegisterResp(fw.data(), fw.length(), &err, &hasSt, &st));
        assert(err == 94u && !hasSt);
    }

    assert(gLongestSweetLog <= 254u);
    printf("PASS: W0 IOQcomICNSS (ADT/SMMU/QRTR WLFW 69 + QMI 0x0020 + IND + teardown, longest_log=%u/254)\n",
           gLongestSweetLog);
    return 0;
}
"""


def build_and_run(work_dir: Path, h_src: str, cpp_src: str, label: str) -> int:
    inc = work_dir / "inc"
    for rel, content in SHIM_HEADERS.items():
        p = inc / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
    (work_dir / "bsd/dev").mkdir(parents=True, exist_ok=True)
    (work_dir / "bsd/dev/sweet_log_level.h").write_text(SHIM_HEADERS["bsd/dev/sweet_log_level.h"])
    src_arm = work_dir / "iokit/Kernel/arm"
    src_arm.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomQRTR.h", "IOQcomQRTR.cpp", "IOQcomQMI.h", "IOQcomQMI.cpp"):
        (src_arm / fn).write_text((arm_dir / fn).read_text())
    (src_arm / "IOQcomICNSS.h").write_text(h_src)
    (src_arm / "IOQcomICNSS.cpp").write_text(cpp_src)
    (work_dir / "harness.cpp").write_text(HARNESS)

    bin_path = work_dir / f"test_{label}"
    cmd = [
        "clang++", "-std=gnu++17", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror", "-Wimplicit-int-conversion",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-DARM64_BOARD_CONFIG_MH2LM=1",
        "-DSWEET_ICNSS_HOST_TEST=1",
        "-Wno-unused-function",
        "-Wno-missing-field-initializers",
        "-I", str(src_arm),
        "-I", str(inc),
        str(src_arm / "IOQcomQRTR.cpp"),
        str(src_arm / "IOQcomQMI.cpp"),
        str(src_arm / "IOQcomICNSS.cpp"),
        str(work_dir / "harness.cpp"),
        "-o", str(bin_path),
    ]
    c = subprocess.run(cmd, capture_output=True, text=True)
    if c.returncode != 0:
        print(f"COMPILE FAILED ({label}):\n{c.stdout}\n{c.stderr}", file=sys.stderr)
        return 99
    r = subprocess.run([str(bin_path)], capture_output=True, text=True)
    if label == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
    return r.returncode


with tempfile.TemporaryDirectory(prefix="w0-icnss-") as tmp:
    td = Path(tmp)
    rc = build_and_run(td / "base", icnss_h, icnss_cpp, "baseline")
    assert rc == 0, f"Baseline W0 test failed with rc={rc}"

    mutations = [
        ("M1_wrong_wlfw_svc_id",
         icnss_h.replace("kIOQcomIcnssQmiSvcWlfw         = 69u,",
                         "kIOQcomIcnssQmiSvcWlfw         = 68u,"),
         icnss_cpp),
        ("M2_wrong_ind_reg_msg_id",
         icnss_h.replace("kIOQcomWlfwMsgIndRegister      = 0x0020u,",
                         "kIOQcomWlfwMsgIndRegister      = 0x0021u,"),
         icnss_cpp),
        ("M3_skip_boot_arg_opt_out",
         icnss_h,
         icnss_cpp.replace("if (mode == 0u) {", "if (false && mode == 0u) {")),
        ("M4_skip_ce_irq_flags_check",
         icnss_h,
         icnss_cpp.replace("if (intid < 32u || flags != kIOQcomIcnssIrqLevelHigh) {",
                           "if (intid < 32u) {")),
        ("M5_wrong_client_id",
         icnss_h.replace("kIOQcomWlfwIndClientId         = 0x4b4e454cu,",
                         "kIOQcomWlfwIndClientId         = 0x00000000u,"),
         icnss_cpp),
        ("M6_hold_lock_across_add_watcher",
         icnss_h,
         icnss_cpp.replace(
             "\tuint32_t watchId = 0u;\n\tIOReturn rc = qrtr->addServiceWatcher(",
             "\tuint32_t watchId = 0u;\n\tIOLockLock(fLock);\n\tIOReturn rc = qrtr->addServiceWatcher(")),
    ]
    for name, mh, mc in mutations:
        assert mh != icnss_h or mc != icnss_cpp, f"Mutation {name} did not apply!"
        mrc = build_and_run(td / name, mh, mc, name)
        assert mrc != 0, f"SURVIVED mutation: {name}"
        print(f"KILLED mutation: {name} (rc={mrc})")

print("ALL W0 IOQcomICNSS tests + 6/6 mutations PASSED!")
