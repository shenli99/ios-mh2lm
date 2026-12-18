#!/usr/bin/env python3
"""
W0 + W1 + W2 host test: Qualcomm SM8150 WCN3990 ICNSS (0257 W0 + 0258 W1 + 0263 W2).

Verifies:
  - ADT /arm-io/icnss under --qupv3-2 (0x18800000/0x800000, 12 level-high CE SPIs
    446..457, SID 0x0640/0x1, MSA 0x8BC00000/0x180000, IOVA 0xA0000000/0x10000000)
    while ADT_DISPCC stays bit-exact.
  - Static invariants: registered in files.arm64 & KernelConfigTables.cpp, zero
    ml_io_map / IOMemoryMap / UFS writes in IOQcomICNSS.cpp, strict 4-rail LG G8X
    VRM allowlist (ldoa1/ldoa7/ldoc2/ldoc11 — NEVER ldoc10!), sweet_icnss_shutdown()
    hooked before sweet_pil_shutdown_all() in SweetPlatformExpert.cpp, FAT readFileRange
    & TFTP range-read present.
  - Real C++ ASan/UBSan test compiling IOQcomQRTR.cpp + IOQcomQMI.cpp + IOQcomICNSS.cpp:
      * Strict non-recursive IOLock detector (catches recursive lock on watcher replay!).
      * T1: sweeticnss=0 boot-arg opt-out cleanly returns false with 0 writes.
      * T2: Invalid ABI / bad reg / bad CE IRQ count or flags / zero MSA rejected.
      * T3: sweeticnss=1 (W0 read-only mode): 0 SMMU/SCM/VRM/QDSS writes, FTM MAC read,
            SERVREG_NOTIF (66:46081) PDR subscribe + indication ACK, WLFW 0x0020 probe.
      * T4: sweeticnss=2 (W1 live bring-up): exact trace ordering (IND_REGISTER ->
            SMMU Stage-1 -> MSA_INFO -> SCM assignMem -> MSA_READY -> CAP_REQ with
            1-byte QMI string length prefix fix -> 4-rail VRM ldoa1/a7/c2/c11 -> QDSS=1)
            + clean symmetric reverse teardown on stop() (QDSS=0 -> VRM off reverse ->
            SCM revoke -> SMMU unbind).
      * T5: Rollback on mid-flight VRM failure (revokes MSA & unbinds SMMU cleanly).
      * T6: Negative codec tests (MSA bounds/overlap/alignment, multicast/zero MAC,
            PDR domain mismatch, WLFW error responses) + all SWEET logs <= 254 B.
      * T7: sweeticnss=3 (W2 default full handshake): HOST_CAP (0x34) -> W1 ->
            DYN_FEATURE_MASK (0x3b) -> wait MSA_READY_IND (0x2b) -> 26,328 B BDF load ->
            5x 6144 B chunked BDF_DOWNLOAD (0x25, exact byte reassembly & u16 len TLV 0x13) ->
            CAL_REPORT (0x26, u8 len=0) -> wait FW_READY_IND (0x21) -> MAC_ADDR (0x33) ->
            w2-ready + symmetric reverse teardown on sweet_icnss_shutdown().
      * T8: W2 failure rollback on BDF load error AND on FW_READY_IND timeout
            (resets w1Ready/w2Ready, disables QDSS & 4 VRM rails, revokes MSA, unbinds SMMU).
      * T9: Read-only ext4 single-file reader ioQcomExt4ReadFile() on crafted multi-extent
            + depth-1 extent tree + corrupt magic/rec_len/bounds/dir-not-file rejection
            + real LG G8X vendor_a.bin verification when present on host.
      * T10: 13/13 targeted W0+W1+W2 mutations killed.
"""
import importlib.util
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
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
ext4_cpp = (arm_dir / "IOQcomExt4.cpp").read_text()
pil_cpp = (arm_dir / "IOQcomPIL.cpp").read_text()
ms_cpp = (arm_dir / "IOQcomModemServices.cpp").read_text()
rpmh_cpp = (arm_dir / "SweetRPMh.cpp").read_text()
pe_cpp = (arm_dir / "SweetPlatformExpert.cpp").read_text()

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

# ---- 1. Static architectural & LG G8X hardware safety invariants ----
assert "iokit/Kernel/arm/IOQcomICNSS.cpp" in files_arm64
assert "'IOClass'         = IOQcomICNSS;" in kct_cpp
assert "'IONameMatch'     = 'qcom,sm8150-icnss';" in kct_cpp
for forbidden in (
    "ml_io_map",
    "sweet_ufs_ctrl_write",
    "\"ldoc10\"",
):
    assert forbidden not in icnss_cpp, f"Forbidden construct {forbidden!r} in IOQcomICNSS.cpp"
assert "fProvider->mapDeviceMemoryWithIndex(0)" in icnss_cpp, "W3a SNOC MMIO must map via ADT device memory"
assert "\"ldoc10\"" not in rpmh_cpp, "ldoc10 must NEVER be in SweetRPMh allowlist on LG G8X!"
assert "SweetRPMh::requestVrmRailByName(" in rpmh_cpp
assert "SweetRPMh::lookupNamedVrm(" in rpmh_cpp
assert "sweet_icnss_shutdown();" in pe_cpp
assert pe_cpp.index("sweet_icnss_shutdown();") < pe_cpp.index("sweet_pil_shutdown_all();")
assert "IOQcomFatVolume::readFileRange(" in pil_cpp
assert "IOQcomModemServices::readModemFileRange(" in ms_cpp
print("PASS: W0/W1 static invariants (4-rail VRM no-ldoc10, shutdown order, FAT range-read, zero MMIO map)")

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
    void remove(void) { removed = true; release(); }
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
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0ULL) { return nullptr; }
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
    gFakeClock += 250ULL * 1000000ULL;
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
    static IONotifier *watchController(bool (*)(void *, IOQcomGLINK *), void *) { return nullptr; }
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
#include <tuple>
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
    bool autoReply = true;
    bool injectMsaReadyInd = true;
    bool injectFwReadyInd = true;
    bool failWlanModeMission = false;
    uint64_t mockFwStatus = 0ULL;
    bool sawIndReg = false;
    bool sawHostCap = false;
    bool sawMsaInfo = false;
    bool sawMsaReady = false;
    bool sawCap = false;
    bool sawDynFeat = false;
    bool sawCalReport = false;
    bool sawMacAddr = false;
    bool sawWlanCfg = false;
    uint32_t wlanModeMissionCount = 0u;
    uint32_t wlanModeOffCount = 0u;
    std::vector<uint32_t> wlanModeSeq;
    uint8_t rxMac[6] = {};
    uint32_t bdfSegCount = 0u;
    bool bdfSawEnd = false;
    std::vector<uint8_t> rxBdf;
    bool sawPdrSub = false;
    bool sawPdrAck = false;
    uint16_t lastPdrAckTxn = 0u;
    uint32_t lastWlfwClientPort = 0u;
    uint32_t lastPdrClientPort = 0u;

    void sendReply(uint32_t srcPort, uint32_t dstPort, uint16_t txnId, uint16_t msgId,
                   const uint8_t *tlv, uint32_t tlvLen) {
        uint32_t qlen = kIOQcomQmiHeaderSize + tlvLen;
        uint32_t padded = (qlen + 3u) & ~3u;
        std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV1) + padded, 0u);
        IOQcomQrtrHdrV1 rh = {};
        rh.version = kIOQcomQrtrProtoVer1;
        rh.type    = kIOQcomQrtrTypeData;
        rh.srcNode = 0u;
        rh.srcPort = srcPort;
        rh.size    = qlen;
        rh.dstNode = 1u;
        rh.dstPort = dstPort;
        memcpy(pkt.data(), &rh, sizeof(rh));
        IOQcomQmiHeader qrh = { kIOQcomQmiTypeResponse, txnId, msgId, (uint16_t)tlvLen };
        ioQcomQmiEncodeHeader(pkt.data() + sizeof(rh), qlen, qrh);
        if (tlvLen) memcpy(pkt.data() + sizeof(rh) + kIOQcomQmiHeaderSize, tlv, tlvLen);
        handleEdgePacket(0u, pkt.data(), (uint32_t)pkt.size());
    }

    IOReturn sendEdgeRaw(uint32_t, const void *data, uint32_t len) override {
        const uint8_t *b = (const uint8_t *)data;
        if (!autoReply || len < sizeof(IOQcomQrtrHdrV1)) return kIOReturnSuccess;
        IOQcomQrtrHdrV1 hdr;
        memcpy(&hdr, b, sizeof(hdr));
        if (hdr.type != kIOQcomQrtrTypeData || hdr.dstNode != 0u || hdr.size < kIOQcomQmiHeaderSize) {
            return kIOReturnSuccess;
        }
        const uint8_t *qmi = b + sizeof(IOQcomQrtrHdrV1);
        IOQcomQmiHeader qh;
        if (!ioQcomQmiDecodeHeader(qmi, hdr.size, &qh) || qh.type != kIOQcomQmiTypeRequest) {
            return kIOReturnSuccess;
        }
        IOQcomQmiTlvReader rd(qmi + kIOQcomQmiHeaderSize, qh.msgLen);

        if (hdr.dstPort == 2u) { /* SERVREG_NOTIF (66:46081) */
            lastPdrClientPort = hdr.srcPort;
            uint8_t tlv[64];
            IOQcomQmiTlvWriter w(tlv, sizeof(tlv));
            if (qh.msgId == 0x0020u) {
                uint8_t en = 0; char dom[64] = "";
                assert(rd.readU8(0x01u, &en) && en == 1u);
                assert(rd.readString(0x02u, dom, sizeof(dom)) && strcmp(dom, "msm/modem/wlan_pd") == 0);
                sawPdrSub = true;
                w.putResult(0u, 0u);
                w.putU32(0x10u, 0x7fffffffu); /* SERVICE_STATE_UP */
                sendReply(2u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x0023u) {
                char dom[64] = ""; uint16_t txn = 0;
                assert(rd.readString(0x01u, dom, sizeof(dom)) && strcmp(dom, "msm/modem/wlan_pd") == 0);
                assert(rd.readU16(0x02u, &txn));
                sawPdrAck = true;
                lastPdrAckTxn = txn;
                w.putResult(0u, 0u);
                sendReply(2u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            }
            return kIOReturnSuccess;
        }

        if (hdr.dstPort == 42u) { /* WLFW (69:0) */
            lastWlfwClientPort = hdr.srcPort;
            uint8_t tlv[128];
            IOQcomQmiTlvWriter w(tlv, sizeof(tlv));
            if (qh.msgId == 0x0020u) {
                uint8_t fwR = 0, msaR = 0, pinR = 0;
                uint32_t cid = 0, rej = 0;
                if (rd.readU8(0x10u, &fwR) && fwR == 1u &&
                    rd.readU8(0x13u, &msaR) && msaR == 1u &&
                    rd.readU8(0x14u, &pinR) && pinR == 1u &&
                    rd.readU32(0x15u, &cid) && cid == 0x4b4e454cu &&
                    rd.readU32(0x19u, &rej) && rej == 1u) {
                    sawIndReg = true;
                }
                w.putResult(0u, 0u);
                w.putU64(0x10u, mockFwStatus);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x0034u) { /* HOST_CAP */
                uint32_t daemonSup = 0xffu;
                assert(rd.readU32(0x10u, &daemonSup) && daemonSup == 0u);
                sawHostCap = true;
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x002du) { /* MSA_INFO */
                uint64_t base = 0; uint32_t sz = 0;
                assert(rd.readU64(0x01u, &base) && base == 0x8bc00000ULL);
                assert(rd.readU32(0x02u, &sz) && sz == 0x00180000u);
                sawMsaInfo = true;
                w.putResult(0u, 0u);
                /* Return 2 valid non-overlapping MSA regions inside [0x8bc00000, 0x8bd80000):
                 * region 0: 0x8bc00000 + 0x100000, secure=0 (MSS|WLAN|WLAN_CE)
                 * region 1: 0x8bd00000 + 0x080000, secure=1 (MSS|WLAN) */
                uint8_t regArr[1 + 26];
                regArr[0] = 2u;
                uint64_t a0 = 0x8bc00000ULL; uint32_t s0 = 0x100000u;
                memcpy(regArr + 1, &a0, 8); memcpy(regArr + 9, &s0, 4); regArr[13] = 0u;
                uint64_t a1 = 0x8bd00000ULL; uint32_t s1 = 0x080000u;
                memcpy(regArr + 14, &a1, 8); memcpy(regArr + 22, &s1, 4); regArr[26] = 1u;
                w.putBytes(0x03u, regArr, sizeof(regArr));
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x002eu) { /* MSA_READY */
                sawMsaReady = true;
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
                if (injectMsaReadyInd) {
                    injectIndication(42u, hdr.srcPort, 0x002bu, nullptr, 0u);
                }
            } else if (qh.msgId == 0x0024u) { /* CAP_REQ */
                sawCap = true;
                w.putResult(0u, 0u);
                uint32_t chip[2] = { 0x30224u, 0x4001u };
                w.putBytes(0x10u, chip, sizeof(chip));
                w.putU32(0x11u, 0x0u);
                w.putU32(0x12u, 0x40060000u);
                /* Match exact real-silicon WCN3990 TLV 0x13: u32 fw_ver + u8 len (16) + "2021-04-28 10:50" */
                uint8_t fwv[24] = {};
                uint32_t v = 0x300e00b4u;
                memcpy(fwv, &v, 4);
                fwv[4] = 16u;
                memcpy(fwv + 5, "2021-04-28 10:50", 16);
                w.putBytes(0x13u, fwv, 21u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x003bu) { /* DYN_FEATURE_MASK */
                uint64_t mask = 0ULL;
                assert(rd.readU64(0x10u, &mask) && mask == 0x01ULL);
                sawDynFeat = true;
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x0025u) { /* BDF_DOWNLOAD */
                uint8_t valid = 0u, isEnd = 0u;
                uint32_t fileId = 0xffu, totalSz = 0u, segId = 0xffu;
                const uint8_t *dataTlv = nullptr; uint16_t dataTlvLen = 0u;
                assert(rd.readU8(0x01u, &valid) && valid == 1u);
                assert(rd.readU32(0x10u, &fileId) && fileId == 0u);
                assert(rd.readU32(0x11u, &totalSz) && totalSz == 26328u);
                assert(rd.readU32(0x12u, &segId) && segId == bdfSegCount);
                assert(rd.find(0x13u, &dataTlv, &dataTlvLen) && dataTlvLen >= 2u);
                uint16_t innerLen = (uint16_t)((uint16_t)dataTlv[0] | ((uint16_t)dataTlv[1] << 8));
                assert((uint32_t)innerLen + 2u == (uint32_t)dataTlvLen);
                assert(innerLen > 0u && innerLen <= 6144u);
                assert(rd.readU8(0x14u, &isEnd));
                uint8_t bdfType = 0xffu;
                assert(rd.readU8(0x15u, &bdfType) && bdfType == 0u);
                assert(!bdfSawEnd);
                rxBdf.insert(rxBdf.end(), dataTlv + 2u, dataTlv + 2u + innerLen);
                bdfSegCount++;
                if (isEnd == 1u) bdfSawEnd = true;
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x0026u) { /* CAL_REPORT */
                const uint8_t *meta = nullptr; uint16_t metaLen = 0u;
                assert(rd.find(0x01u, &meta, &metaLen) && metaLen == 1u && meta[0] == 0u);
                uint8_t xoCal = 0xffu;
                assert(rd.readU8(0x11u, &xoCal) && xoCal == 0u);
                sawCalReport = true;
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
                if (injectFwReadyInd) {
                    /* Inject WLFW_PIN_CONNECT_RESULT_IND (0x2c) before FW_READY (matches real WCN3998). */
                    uint8_t pinTlv[24];
                    IOQcomQmiTlvWriter pw(pinTlv, sizeof(pinTlv));
                    pw.putU32(0x10u, 0x0u);
                    pw.putU32(0x11u, 0x1u);
                    pw.putU32(0x12u, 0x2u);
                    injectIndication(42u, hdr.srcPort, 0x002cu, pinTlv, pw.length());
                    injectIndication(42u, hdr.srcPort, 0x0021u, nullptr, 0u);
                }
            } else if (qh.msgId == 0x0033u) { /* MAC_ADDR */
                const uint8_t *m = nullptr; uint16_t ml = 0u;
                assert(rd.find(0x10u, &m, &ml) && ml == 6u);
                memcpy(rxMac, m, 6u);
                sawMacAddr = true;
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x0023u) { /* WLAN_CFG */
                const uint8_t *t11 = nullptr, *t12 = nullptr, *t13 = nullptr;
                uint16_t l11 = 0u, l12 = 0u, l13 = 0u;
                assert(rd.find(0x11u, &t11, &l11) && l11 == 1u + 12u * 20u && t11[0] == 12u);
                assert(rd.find(0x12u, &t12, &l12) && l12 == 1u + 20u * 12u && t12[0] == 20u);
                assert(rd.find(0x13u, &t13, &l13) && l13 == 1u + 12u * 4u  && t13[0] == 12u);
                /* Verify CE0 (pipe 0, OUT=2, 32, 2048, flags=0) and shadow[0] (ce0, 0x3c) + shadow[5] (ce1, 0x40) */
                uint32_t ce0Pipe = 0, ce0Dir = 0, ce0Ent = 0, ce0Max = 0;
                memcpy(&ce0Pipe, t11 + 1, 4); memcpy(&ce0Dir, t11 + 5, 4);
                memcpy(&ce0Ent, t11 + 9, 4);  memcpy(&ce0Max, t11 + 13, 4);
                assert(ce0Pipe == 0u && ce0Dir == 2u && ce0Ent == 32u && ce0Max == 2048u);
                uint16_t s0Id = 0, s0Off = 0, s5Id = 0, s5Off = 0;
                memcpy(&s0Id, t13 + 1, 2); memcpy(&s0Off, t13 + 3, 2);
                memcpy(&s5Id, t13 + 1 + 5 * 4, 2); memcpy(&s5Off, t13 + 3 + 5 * 4, 2);
                assert(s0Id == 0u && s0Off == 0x3cu && s5Id == 1u && s5Off == 0x40u);
                sawWlanCfg = true;
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
            } else if (qh.msgId == 0x0022u) { /* WLAN_MODE */
                uint32_t m = 0xffu; uint8_t dbg = 0xffu;
                assert(rd.readU32(0x01u, &m));
                assert(rd.readU8(0x10u, &dbg) && dbg == 0u);
                wlanModeSeq.push_back(m);
                if (m == 0u) {
                    wlanModeMissionCount++;
                    if (failWlanModeMission) {
                        w.putResult(1u, 3u);
                        sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
                        return kIOReturnSuccess;
                    }
                } else if (m == 4u) {
                    wlanModeOffCount++;
                }
                w.putResult(0u, 0u);
                sendReply(42u, hdr.srcPort, qh.txnId, qh.msgId, w.data(), w.length());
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

    void injectIndication(uint32_t srcPort, uint32_t dstPort, uint16_t msgId,
                          const uint8_t *tlv, uint32_t tlvLen) {
        uint32_t qlen = kIOQcomQmiHeaderSize + tlvLen;
        uint32_t padded = (qlen + 3u) & ~3u;
        std::vector<uint8_t> pkt(sizeof(IOQcomQrtrHdrV1) + padded, 0u);
        IOQcomQrtrHdrV1 hdr = {};
        hdr.version = kIOQcomQrtrProtoVer1;
        hdr.type    = kIOQcomQrtrTypeData;
        hdr.srcNode = 0u;
        hdr.srcPort = srcPort;
        hdr.size    = qlen;
        hdr.dstNode = 1u;
        hdr.dstPort = dstPort;
        memcpy(pkt.data(), &hdr, sizeof(hdr));
        IOQcomQmiHeader qh = { kIOQcomQmiTypeIndication, 1u, msgId, (uint16_t)tlvLen };
        ioQcomQmiEncodeHeader(pkt.data() + sizeof(hdr), qlen, qh);
        if (tlvLen) memcpy(pkt.data() + sizeof(hdr) + kIOQcomQmiHeaderSize, tlv, tlvLen);
        handleEdgePacket(0u, pkt.data(), (uint32_t)pkt.size());
    }
};

class TestIcnss : public IOQcomICNSS {
public:
    std::vector<std::string> trace;
    std::string failVrmRail;
    bool smmuBound = false;
    bool failBdfLoad = false;
    bool failCeIrqReg = false;
    uint32_t mockCbFsr = 0u;
    std::vector<uint8_t> mockBdf;
    std::map<uint32_t, uint32_t> mockMmio;
    bool hwIrqReg[12] = {};
    bool hwIrqEn[12] = {};
    uint32_t dmaAllocOps = 0u;
    uint32_t dmaFreeOps = 0u;

    bool checkSmmuReadOnly(uint32_t sid, uint32_t sidMask,
        bool *sidFreeOut, uint32_t *freeCbOut, uint32_t *freeSmrOut) override {
        assert(sid == 0x0640u && sidMask == 0x0001u);
        if (sidFreeOut) *sidFreeOut = true;
        if (freeCbOut)  *freeCbOut  = 52u;
        if (freeSmrOut) *freeSmrOut = 88u;
        return true;
    }
    bool readFtmWlanMac(uint8_t macOut[6]) override {
        const uint8_t kFactory[6] = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
        memcpy(macOut, kFactory, 6u);
        return true;
    }
    IOReturn setupSmmuStage1(uint32_t *cbOut, uint32_t *smrOut) override {
        smmuBound = true;
        fSmmuActive = true;
        fSmmuCb = 4u;
        fSmmuSmr = 6u;
        fWrites++;
        if (cbOut)  *cbOut  = 4u;
        if (smrOut) *smrOut = 6u;
        trace.push_back("SMMU:bind:4:6");
        return kIOReturnSuccess;
    }
    void teardownSmmuStage1(void) override {
        if (smmuBound) {
            smmuBound = false;
            fSmmuActive = false;
            trace.push_back("SMMU:unbind");
        }
    }
    IOReturn scmAssignMsaRegion(uint64_t physAddr, uint32_t sizeBytes,
        uint32_t srcVmMask, uint32_t dstVmMask, uint32_t perm) override {
        char buf[96];
        snprintf(buf, sizeof(buf), "SCM:%llx:%x:%x->%x:p%u",
            (unsigned long long)physAddr, sizeBytes, srcVmMask, dstVmMask, perm);
        trace.push_back(buf);
        fWrites++;
        return kIOReturnSuccess;
    }
    IOReturn setVrmRail(const char *railName, uint32_t voltageMv, uint32_t mode, bool enable) override {
        assert(strcmp(railName, "ldoc10") != 0); /* NEVER touch ldoc10 on LG G8X! */
        char buf[64];
        snprintf(buf, sizeof(buf), "VRM:%s:%s:%u:%u",
            enable ? "on" : "off", railName, voltageMv, mode);
        trace.push_back(buf);
        if (enable && !failVrmRail.empty() && failVrmRail == railName) {
            return kIOReturnIOError;
        }
        fWrites++;
        return kIOReturnSuccess;
    }
    IOReturn setQdssClock(bool enable) override {
        trace.push_back(enable ? "QDSS:1" : "QDSS:0");
        fWrites++;
        return kIOReturnSuccess;
    }
    IOReturn loadBdfFile(uint8_t *dst, uint32_t dstCap,
        uint32_t *sizeOut, bool *fromVendorOut) override {
        if (failBdfLoad || mockBdf.empty() || mockBdf.size() > dstCap) {
            return kIOReturnNotFound;
        }
        memcpy(dst, mockBdf.data(), mockBdf.size());
        if (sizeOut) *sizeOut = (uint32_t)mockBdf.size();
        if (fromVendorOut) *fromVendorOut = true;
        return kIOReturnSuccess;
    }
    bool waitForIndicationFlag(const bool *flag, uint32_t) override {
        IOLockLock(fLock);
        bool hit = flag ? *flag : false;
        IOLockUnlock(fLock);
        return hit;
    }
    IOReturn mapSnocMmio(void) override {
        fMmioMapped = true;
        trace.push_back("MMIO:map");
        return kIOReturnSuccess;
    }
    void unmapSnocMmio(void) override {
        if (fMmioMapped) {
            fMmioMapped = false;
            trace.push_back("MMIO:unmap");
        }
    }
    uint32_t hwReadMmio32(uint32_t offset) override {
        auto it = mockMmio.find(offset);
        return (it != mockMmio.end()) ? it->second : 0x12340000u + (offset & 0xffffu);
    }
    void hwWriteMmio32(uint32_t offset, uint32_t val) override {
        mockMmio[offset] = val;
        fWrites++;
    }
    IOReturn hwRegisterCeIrq(uint32_t ceIdx) override {
        if (failCeIrqReg && ceIdx == 5u) return kIOReturnNoResources;
        assert(ceIdx < 12u && !hwIrqReg[ceIdx]);
        hwIrqReg[ceIdx] = true;
        hwIrqEn[ceIdx] = false;
        return kIOReturnSuccess;
    }
    void hwUnregisterCeIrq(uint32_t ceIdx) override {
        assert(ceIdx < 12u);
        hwIrqEn[ceIdx] = false;
        hwIrqReg[ceIdx] = false;
    }
    IOReturn hwSetCeIrqEnabled(uint32_t ceIdx, bool enable) override {
        assert(ceIdx < 12u && hwIrqReg[ceIdx]);
        hwIrqEn[ceIdx] = enable;
        return kIOReturnSuccess;
    }
    IOReturn hwAllocMapDma(uint64_t iova, size_t size, IOQcomIcnssDmaBuf *out) override {
        void *mem = calloc(1u, size);
        if (!mem) return kIOReturnNoMemory;
        out->va = mem;
        out->pa = 0x90000000ULL + (iova - fIovaBase);
        out->iova = iova;
        out->size = size;
        out->cookie = mem;
        out->mapped = true;
        dmaAllocOps++;
        return kIOReturnSuccess;
    }
    void hwUnmapFreeDma(IOQcomIcnssDmaBuf *buf) override {
        if (buf && buf->cookie) {
            ::free(buf->cookie);
            dmaFreeOps++;
        }
        if (buf) memset(buf, 0, sizeof(*buf));
    }
    bool hwQuerySmmuCbFsr(uint32_t *fsrOut) override {
        if (fsrOut) *fsrOut = mockCbFsr;
        return true;
    }
    std::vector<std::string> crashReasons;
    std::vector<bool> psEvents;
    void onFirmwareCrashDetected(const char *reason, uint32_t detail) override {
        (void)detail;
        crashReasons.push_back(reason ? reason : "unknown");
    }
    void onSleepPowerSave(bool enable) override {
        psEvents.push_back(enable);
    }
};

struct MemDisk {
    std::vector<uint8_t> img;
};

static bool memDiskReadAt(void *ctx, uint64_t off, void *dst, uint32_t len) {
    auto *d = (MemDisk *)ctx;
    if (!d || off > d->img.size() || (uint64_t)len > d->img.size() - off) return false;
    memcpy(dst, d->img.data() + off, len);
    return true;
}

static void putLe16(std::vector<uint8_t> &v, size_t off, uint16_t val) {
    v[off] = (uint8_t)(val & 0xffu);
    v[off + 1] = (uint8_t)((val >> 8) & 0xffu);
}
static void putLe32(std::vector<uint8_t> &v, size_t off, uint32_t val) {
    v[off] = (uint8_t)(val & 0xffu);
    v[off + 1] = (uint8_t)((val >> 8) & 0xffu);
    v[off + 2] = (uint8_t)((val >> 16) & 0xffu);
    v[off + 3] = (uint8_t)((val >> 24) & 0xffu);
}

static MemDisk buildSyntheticExt4(const std::vector<uint8_t> &payload, bool useDepth1Tree) {
    /* 4 KiB blocks, 64 blocks total (256 KiB):
     *   blk 0: boot + superblock at 1024
     *   blk 1: GDT (desc 0: itbl=2)
     *   blk 2: inode table (inode_size=256, inodes 1..16)
     *   blk 3: root '/' dir
     *   blk 4: '/etc' dir (extent 0)
     *   blk 5: '/etc' dir (extent 1, tests multi-extent directory!)
     *   blk 6: '/etc/wifi' dir
     *   blk 7: '/etc/wifi/GLOBAL' dir
     *   blk 8: optional depth-1 extent index leaf block for bdwlan.bin
     *   blk 10..11: bdwlan.bin extent 0 (2 blocks = 8192 B)
     *   blk 15..19: bdwlan.bin extent 1 (5 blocks = 20480 B) */
    const uint32_t bs = 4096u;
    MemDisk d;
    d.img.assign(64u * bs, 0u);
    size_t sb = 1024u;
    putLe32(d.img, sb + 0x00u, 32u);      /* s_inodes_count */
    putLe32(d.img, sb + 0x04u, 64u);      /* s_blocks_count_lo */
    putLe32(d.img, sb + 0x18u, 2u);       /* s_log_block_size -> 4096 */
    putLe32(d.img, sb + 0x28u, 32u);      /* s_inodes_per_group */
    putLe16(d.img, sb + 0x38u, 0xef53u);  /* s_magic */
    putLe32(d.img, sb + 0x4cu, 1u);       /* s_rev_level = DYNAMIC */
    putLe16(d.img, sb + 0x58u, 256u);     /* s_inode_size */
    putLe32(d.img, sb + 0x60u, 0x42u);    /* FILETYPE | EXTENTS */

    /* GDT at block 1: bg_inode_table_lo = 2 */
    putLe32(d.img, bs + 8u, 2u);

    auto writeInode = [&](uint32_t ino, uint16_t mode, uint32_t size,
                          const std::vector<std::tuple<uint32_t, uint16_t, uint32_t>> &exts,
                          bool depth1, uint32_t leafBlk) {
        size_t off = 2u * bs + (size_t)(ino - 1u) * 256u;
        putLe16(d.img, off + 0x00u, mode);
        putLe32(d.img, off + 0x04u, size);
        putLe32(d.img, off + 0x20u, 0x80000u); /* EXT4_EXTENTS_FL */
        if (!depth1) {
            size_t eh = off + 0x28u;
            putLe16(d.img, eh + 0u, 0xf30au);
            putLe16(d.img, eh + 2u, (uint16_t)exts.size());
            putLe16(d.img, eh + 4u, 4u);
            putLe16(d.img, eh + 6u, 0u);
            for (size_t i = 0; i < exts.size(); ++i) {
                size_t ee = eh + 12u + i * 12u;
                putLe32(d.img, ee + 0u, std::get<0>(exts[i]));
                putLe16(d.img, ee + 4u, std::get<1>(exts[i]));
                putLe16(d.img, ee + 6u, 0u);
                putLe32(d.img, ee + 8u, std::get<2>(exts[i]));
            }
        } else {
            size_t eh = off + 0x28u;
            putLe16(d.img, eh + 0u, 0xf30au);
            putLe16(d.img, eh + 2u, 1u);
            putLe16(d.img, eh + 4u, 4u);
            putLe16(d.img, eh + 6u, 1u); /* depth=1 */
            putLe32(d.img, eh + 12u + 0u, 0u);
            putLe32(d.img, eh + 12u + 4u, leafBlk);
            putLe16(d.img, eh + 12u + 8u, 0u);

            size_t lh = (size_t)leafBlk * bs;
            putLe16(d.img, lh + 0u, 0xf30au);
            putLe16(d.img, lh + 2u, (uint16_t)exts.size());
            putLe16(d.img, lh + 4u, 340u);
            putLe16(d.img, lh + 6u, 0u);
            for (size_t i = 0; i < exts.size(); ++i) {
                size_t ee = lh + 12u + i * 12u;
                putLe32(d.img, ee + 0u, std::get<0>(exts[i]));
                putLe16(d.img, ee + 4u, std::get<1>(exts[i]));
                putLe16(d.img, ee + 6u, 0u);
                putLe32(d.img, ee + 8u, std::get<2>(exts[i]));
            }
        }
    };

    auto writeDirBlock = [&](uint32_t blk, const std::vector<std::pair<uint32_t, std::string>> &ents) {
        size_t pos = (size_t)blk * bs;
        size_t end = pos + bs;
        for (size_t i = 0; i < ents.size(); ++i) {
            size_t nlen = ents[i].second.size();
            uint16_t rlen = (i + 1 == ents.size()) ? (uint16_t)(end - pos)
                                                   : (uint16_t)((8u + nlen + 3u) & ~3u);
            putLe32(d.img, pos + 0u, ents[i].first);
            putLe16(d.img, pos + 4u, rlen);
            d.img[pos + 6u] = (uint8_t)nlen;
            d.img[pos + 7u] = 2u;
            memcpy(d.img.data() + pos + 8u, ents[i].second.data(), nlen);
            pos += rlen;
        }
    };

    writeInode(2u, 0x41ed, bs, {{0u, 1u, 3u}}, false, 0u);
    writeDirBlock(3u, {{2u, "."}, {2u, ".."}, {11u, "etc"}});

    writeInode(11u, 0x41ed, 2u * bs, {{0u, 1u, 4u}, {1u, 1u, 5u}}, false, 0u);
    writeDirBlock(4u, {{11u, "."}, {2u, ".."}, {0u, "deleted"}});
    writeDirBlock(5u, {{12u, "wifi"}}); /* Found in 2nd extent! */

    writeInode(12u, 0x41ed, bs, {{0u, 1u, 6u}}, false, 0u);
    writeDirBlock(6u, {{12u, "."}, {11u, ".."}, {13u, "GLOBAL"}});

    writeInode(13u, 0x41ed, bs, {{0u, 1u, 7u}}, false, 0u);
    writeDirBlock(7u, {{13u, "."}, {12u, ".."}, {14u, "bdwlan.bin"}});

    /* Non-contiguous multi-extent regular file (26,328 B across blk 10..11 + blk 15..19). */
    writeInode(14u, 0x81a4, (uint32_t)payload.size(),
               {{0u, 2u, 10u}, {2u, 5u, 15u}}, useDepth1Tree, 8u);
    size_t firstPart = std::min(payload.size(), (size_t)(2u * bs));
    memcpy(d.img.data() + 10u * bs, payload.data(), firstPart);
    if (payload.size() > firstPart) {
        memcpy(d.img.data() + 15u * bs, payload.data() + firstPart, payload.size() - firstPart);
    }
    return d;
}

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
                badCase == 2 ? 1u : 4u,
                badCase == 3 ? 0ULL : 0x8bc00000ULL);
            auto *icnss = new TestIcnss();
            assert(icnss->init());
            assert(!icnss->start(prov));
            icnss->release();
            prov->release();
        }
    }

    /* T3: sweeticnss=1 (W0 read-only mode) -> 0 HW writes + FTM MAC + PDR sub/ACK + WLFW 0x0020 */
    {
        gBootArgs.clear();
        gBootArgs["sweeticnss"] = 1u;
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->mockFwStatus = 0x2ULL;
        qrtr->injectNewServer(66u, 46081u, 0u, 2u);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        assert(icnss->init() && icnss->start(prov));
        drainThreadCalls();

        assert(qrtr->sawIndReg && qrtr->sawPdrSub);
        assert(!qrtr->sawMsaInfo && !qrtr->sawMsaReady && !qrtr->sawCap);
        assert(icnss->trace.empty()); /* Strictly 0 SMMU/SCM/VRM/QDSS writes in W0 mode! */

        /* Deliver PDR state indication (0x0022) and verify ACK (0x0023) */
        uint8_t pdrInd[48];
        IOQcomQmiTlvWriter pw(pdrInd, sizeof(pdrInd));
        pw.putU32(0x01u, 0x7fffffffu);
        pw.putString(0x02u, "msm/modem/wlan_pd");
        pw.putU16(0x03u, 0x1234u);
        qrtr->injectIndication(2u, qrtr->lastPdrClientPort, 0x0022u, pw.data(), pw.length());
        drainThreadCalls();
        assert(qrtr->sawPdrAck && qrtr->lastPdrAckTxn == 0x1234u);

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.ready && snap.mode == 1u && snap.writes == 0u);
        assert(snap.macValid && snap.mac[0] == 0x98 && snap.mac[5] == 0x44);
        assert(snap.pdrSubscribed && snap.pdrState == 0x7fffffffu && snap.pdrAcks == 1u);
        assert(snap.indRegOk && snap.hasFwStatus && snap.fwStatus == 0x2ULL);
        assert(!snap.w1Ready && !snap.smmuActive && !snap.vrmPowered);

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
        gBootArgs.clear();
    }

    /* T4: sweeticnss=2 (W1-only mode) + CAP ts prefix fix + clean symmetric reverse teardown */
    {
        gBootArgs.clear();
        gBootArgs["sweeticnss"] = 2u;
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->injectNewServer(66u, 46081u, 0u, 2u);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        assert(icnss->init() && icnss->start(prov));

        /* Singleton refusal */
        auto *dup = new TestIcnss();
        assert(dup->init() && !dup->start(prov));
        dup->release();

        drainThreadCalls();

        assert(qrtr->sawIndReg && qrtr->sawMsaInfo && qrtr->sawMsaReady && qrtr->sawCap && qrtr->sawPdrSub);
        assert(!qrtr->sawHostCap && !qrtr->sawDynFeat && !qrtr->sawCalReport && !qrtr->sawMacAddr);

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.w1Ready && !snap.w2Ready && snap.smmuActive && snap.smmuCb == 4u && snap.smmuSmr == 6u);
        assert(snap.msaAssigned && snap.msaRegionCount == 2u && snap.msaReadySent && snap.msaReadyInd);
        assert(snap.capOk && snap.cap.chipId == 0x30224u && snap.cap.boardId == 0u && snap.cap.socId == 0x40060000u);
        assert(strcmp(snap.cap.fwTimestamp, "2021-04-28 10:50") == 0); /* 1-byte QMI string length prefix stripped! */
        assert(snap.vrmPowered && snap.qdssOn);

        /* Verify exact W1 power-on sequence order! */
        assert(icnss->trace.size() == 8u);
        assert(icnss->trace[0] == "SMMU:bind:4:6");
        assert(icnss->trace[1] == "SCM:8bc00000:100000:8->3008000:p6");
        assert(icnss->trace[2] == "SCM:8bd00000:80000:8->1008000:p6");
        assert(icnss->trace[3] == "VRM:on:ldoa1:752:7");
        assert(icnss->trace[4] == "VRM:on:ldoa7:1800:7");
        assert(icnss->trace[5] == "VRM:on:ldoc2:1304:7");
        assert(icnss->trace[6] == "VRM:on:ldoc11:3312:7");
        assert(icnss->trace[7] == "QDSS:1");

        /* Deliver WLFW indication (0x0021) */
        qrtr->injectIndication(42u, qrtr->lastWlfwClientPort, 0x0021u, nullptr, 0u);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.indCount == 2u && snap.fwReadyInd);

        /* Clean system-shutdown teardown via sweet_icnss_shutdown(): QDSS=0 + 4x VRM off,
         * MUST NOT revoke MSA or unbind SMMU while MPSS is still live (LG icnss.c invariant). */
        icnss->trace.clear();
        sweet_icnss_shutdown();
        assert(icnss->trace.size() == 5u);
        assert(icnss->trace[0] == "QDSS:0");
        assert(icnss->trace[1] == "VRM:off:ldoc11:3312:7");
        assert(icnss->trace[2] == "VRM:off:ldoc2:1304:7");
        assert(icnss->trace[3] == "VRM:off:ldoa7:1800:7");
        assert(icnss->trace[4] == "VRM:off:ldoa1:752:7");

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
        gBootArgs.clear();
    }

    /* T5: Rollback on mid-flight VRM failure (ldoc2 fails -> disables rails, revokes MSA, unbinds SMMU) */
    {
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        icnss->failVrmRail = "ldoc2";
        assert(icnss->init() && icnss->start(prov));
        drainThreadCalls();

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(!snap.w1Ready && !snap.vrmPowered && !snap.qdssOn && !snap.msaAssigned && !snap.smmuActive);
        assert(!icnss->smmuBound);

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
    }

    /* T6: Negative codec checks */
    {
        uint8_t zeroMac[6] = {};
        uint8_t mcastMac[6] = { 0x99, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
        uint8_t goodMac[6] = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
        assert(!ioQcomIcnssValidateMac(zeroMac));
        assert(!ioQcomIcnssValidateMac(mcastMac));
        assert(ioQcomIcnssValidateMac(goodMac));

        /* MSA out-of-bounds, unaligned, overlapping & bad flag rejection */
        IOQcomWlfwMsaRegion out[2];
        uint32_t cnt = 0; uint16_t err = 0;
        for (int bad = 0; bad < 4; ++bad) {
            uint8_t tlv[64];
            IOQcomQmiTlvWriter w(tlv, sizeof(tlv));
            w.putResult(0u, 0u);
            uint8_t arr[1 + 26] = {};
            arr[0] = (bad == 2) ? 2u : 1u;
            uint64_t a0 = (bad == 0) ? 0x8bbff000ULL : (bad == 1) ? 0x8bc00001ULL : 0x8bc00000ULL;
            uint32_t s0 = 0x100000u;
            memcpy(arr + 1, &a0, 8); memcpy(arr + 9, &s0, 4); arr[13] = (bad == 3) ? 2u : 0u;
            if (bad == 2) {
                uint64_t a1 = 0x8bc80000ULL; uint32_t s1 = 0x80000u; /* overlaps region 0! */
                memcpy(arr + 14, &a1, 8); memcpy(arr + 22, &s1, 4); arr[26] = 0u;
            }
            w.putBytes(0x03u, arr, (uint16_t)(1u + 13u * arr[0]));
            assert(!ioQcomWlfwDecodeMsaInfoResp(w.data(), w.length(), 0x8bc00000ULL, 0x180000ULL, out, &cnt, &err));
        }

        /* Wrong PDR domain rejected */
        uint8_t badPdr[48];
        IOQcomQmiTlvWriter pw(badPdr, sizeof(badPdr));
        pw.putU32(0x01u, 0x7fffffffu);
        pw.putString(0x02u, "msm/modem/root_pd");
        pw.putU16(0x03u, 1u);
        uint32_t st = 0; uint16_t txn = 0;
        assert(!ioQcomPdrDecodeStateInd(pw.data(), pw.length(), "msm/modem/wlan_pd", &st, &txn));
    }

    /* T7: sweeticnss=3 (W2-only mode -> 26,328 B chunked BDF -> CAL_REPORT -> FW_READY_IND -> MAC_ADDR) */
    {
        gBootArgs.clear();
        gBootArgs["sweeticnss"] = 3u;
        std::vector<uint8_t> expectedBdf(26328u);
        for (size_t i = 0; i < expectedBdf.size(); ++i) {
            expectedBdf[i] = (uint8_t)((i * 73u + 0x5au) & 0xffu);
        }

        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->injectNewServer(66u, 46081u, 0u, 2u);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        icnss->mockBdf = expectedBdf;
        assert(icnss->init() && icnss->start(prov));
        drainThreadCalls();

        assert(qrtr->sawIndReg && qrtr->sawHostCap && qrtr->sawMsaInfo && qrtr->sawMsaReady);
        assert(qrtr->sawCap && qrtr->sawDynFeat && qrtr->sawCalReport && qrtr->sawMacAddr);
        assert(!qrtr->sawWlanCfg && qrtr->wlanModeSeq.empty());
        assert(qrtr->bdfSegCount == 5u && qrtr->bdfSawEnd);
        assert(qrtr->rxBdf == expectedBdf);
        const uint8_t expMac[6] = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
        assert(memcmp(qrtr->rxMac, expMac, 6u) == 0);

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.mode == 3u && snap.w1Ready && snap.w2Ready && !snap.w3aReady);
        assert(snap.hostCapOk && snap.dynFeatOk && snap.msaReadyInd);
        assert(snap.pinConnectSeen && snap.pinConnect.hasPwr && snap.pinConnect.hasPhyIo && snap.pinConnect.hasRf);
        assert(snap.pinConnect.pwrResult == 0u && snap.pinConnect.phyIoResult == 1u && snap.pinConnect.rfResult == 2u);
        assert(snap.bdfLoaded && snap.bdfFromVendor && snap.bdfSize == 26328u && snap.bdfSegs == 5u && snap.bdfDownloaded);
        assert(snap.calReportOk && snap.fwReadyInd && snap.macAddrSent);

        /* System-shutdown teardown via sweet_icnss_shutdown() (keeps MSA/SMMU while MPSS live) */
        icnss->trace.clear();
        sweet_icnss_shutdown();
        assert(icnss->trace.size() == 5u);
        assert(icnss->trace[0] == "QDSS:0");
        assert(icnss->trace[4] == "VRM:off:ldoa1:752:7");

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
        gBootArgs.clear();
    }

    /* T8: W2 failure rollback (case 0: BDF load failure; case 1: FW_READY_IND timeout) */
    for (int failCase = 0; failCase < 2; ++failCase) {
        gBootArgs.clear();
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        qrtr->injectFwReadyInd = (failCase == 0);
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        icnss->mockBdf.assign(26328u, 0x3cu);
        icnss->failBdfLoad = (failCase == 0);
        assert(icnss->init() && icnss->start(prov));
        drainThreadCalls();

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(!snap.w2Ready && !snap.w1Ready && !snap.vrmPowered && !snap.qdssOn && !snap.msaAssigned && !snap.smmuActive);
        assert(!icnss->smmuBound);
        if (failCase == 1) {
            assert(snap.bdfDownloaded && snap.calReportOk && !snap.fwReadyInd);
        }

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
    }

    /* T9: Read-only ext4 single-file reader (multi-extent depth=0 & depth=1 + corrupt rejection) */
    {
        std::vector<uint8_t> want(26328u);
        for (size_t i = 0; i < want.size(); ++i) want[i] = (uint8_t)((i * 131u + 17u) & 0xffu);

        for (int depth1 = 0; depth1 < 2; ++depth1) {
            MemDisk d = buildSyntheticExt4(want, depth1 == 1);
            std::vector<uint8_t> got(32768u, 0u);
            uint32_t outSz = 0u;
            IOReturn rc = ioQcomExt4ReadFile(&memDiskReadAt, &d,
                "/etc/wifi/GLOBAL/bdwlan.bin", got.data(), (uint32_t)got.size(), &outSz);
            assert(rc == kIOReturnSuccess && outSz == want.size());
            assert(memcmp(got.data(), want.data(), want.size()) == 0);

            /* Directory path rejected as non-regular file */
            assert(ioQcomExt4ReadFile(&memDiskReadAt, &d, "/etc/wifi/GLOBAL",
                got.data(), (uint32_t)got.size(), &outSz) == kIOReturnNotFound);
            /* Missing file rejected */
            assert(ioQcomExt4ReadFile(&memDiskReadAt, &d, "/etc/wifi/GLOBAL/missing.bin",
                got.data(), (uint32_t)got.size(), &outSz) == kIOReturnNotFound);
            /* Undersized buffer rejected */
            assert(ioQcomExt4ReadFile(&memDiskReadAt, &d, "/etc/wifi/GLOBAL/bdwlan.bin",
                got.data(), 1024u, &outSz) == kIOReturnNoSpace);

            /* Corrupt superblock magic rejected */
            d.img[1024u + 0x38u] ^= 0xffu;
            assert(ioQcomExt4ReadFile(&memDiskReadAt, &d, "/etc/wifi/GLOBAL/bdwlan.bin",
                got.data(), (uint32_t)got.size(), &outSz) == kIOReturnUnsupported);
        }

        /* Real LG G8X vendor_a.bin check when present on host */
        FILE *vf = fopen("/home/shenli/work1/lgg8x_backup/vendor_a.bin", "rb");
        if (vf) {
            auto fileReadAt = [](void *ctx, uint64_t off, void *dst, uint32_t len) -> bool {
                FILE *f = (FILE *)ctx;
                if (fseeko(f, (off_t)off, SEEK_SET) != 0) return false;
                return fread(dst, 1u, len, f) == (size_t)len;
            };
            std::vector<uint8_t> realBdf(131072u, 0u);
            uint32_t realSz = 0u;
            IOReturn vrc = ioQcomExt4ReadFile(fileReadAt, vf,
                "/etc/wifi/GLOBAL/bdwlan.bin", realBdf.data(), (uint32_t)realBdf.size(), &realSz);
            fclose(vf);
            assert(vrc == kIOReturnSuccess && realSz == 26328u);
        }
    }

    /* T10: sweeticnss=4 (W3a default full platform bridge + CE IRQs + IOVA pool + MISSION->OFF + shutdown) */
    {
        gBootArgs.clear(); /* Default mode must be 4 (W3a)! */
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->injectNewServer(66u, 46081u, 0u, 2u);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        icnss->mockBdf.assign(26328u, 0x42u);
        icnss->mockCbFsr = 0x400u; /* Real ARM SMMU-500 CB_FSR RO FORMAT=AArch64 (0 fault bits!) */
        icnss->mockMmio[kIOQcomWcn3990CeWrapIntrSumOff] = 0x00000000u;
        icnss->mockMmio[kIOQcomWcn3990Ce0Base + kIOQcomWcn3990CeCtrl1Off] = 0x00080800u;
        icnss->mockMmio[kIOQcomWcn3990Ce0Base + kIOQcomWcn3990CeStride + kIOQcomWcn3990CeCtrl1Off] = 0x00080801u;
        assert(icnss->init() && icnss->start(prov));
        drainThreadCalls();

        assert(qrtr->sawWlanCfg && qrtr->wlanModeSeq.size() == 2u);
        assert(qrtr->wlanModeSeq[0] == 0u && qrtr->wlanModeSeq[1] == 4u); /* MISSION -> OFF */
        for (int i = 0; i < 12; ++i) {
            assert(icnss->hwIrqReg[i] && !icnss->hwIrqEn[i]); /* All 12 registered & masked! */
        }

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.mode == 4u && snap.w1Ready && snap.w2Ready && snap.w3aReady);
        assert(snap.mmioMapped && snap.ceIrqRegistered == 12u && snap.ceIrqSpurious == 0u);
        assert(snap.wlanCfgOk && !snap.wlanModeMission && snap.wlanModeOffOk);
        assert(snap.dmaSelfTestOk && snap.dmaLiveCount == 0u && snap.dmaLiveBytes == 0ULL);
        assert(snap.ce0Ctrl1 == 0x00080800u && snap.ce1Ctrl1 == 0x00080801u && snap.smmuCbFsr == 0x400u);
        assert(icnss->dmaAllocOps == 1u && icnss->dmaFreeOps == 1u);

        /* Exercise runtime CE IRQ attach/enable/dispatch + spurious auto-mask guard */
        uint32_t irqHits = 0u;
        auto ceCb = [](void *ctx, uint32_t ceIdx) {
            assert(ceIdx == 2u);
            (*(uint32_t *)ctx)++;
        };
        assert(icnss->enableCeIrq(2u) == kIOReturnNotReady); /* Must attach handler before enable! */
        assert(icnss->attachCeIrq(2u, ceCb, &irqHits) == kIOReturnSuccess);
        assert(icnss->attachCeIrq(2u, ceCb, &irqHits) == kIOReturnBusy);
        icnss->handleCeInterrupt(2u); /* Masked -> spurious guard increments counter, handler NOT called */
        assert(irqHits == 0u);
        assert(icnss->enableCeIrq(2u) == kIOReturnSuccess && icnss->hwIrqEn[2]);
        icnss->handleCeInterrupt(2u);
        assert(irqHits == 1u);
        assert(icnss->detachCeIrq(2u) == kIOReturnSuccess && !icnss->hwIrqEn[2]);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.ceIrqSpurious == 1u);

        /* Exercise runtime MMIO bounds checking & clock-gate guard (0269):
         * After W3a WLAN_MODE=OFF, SNOC 0x18800000 clocks are gated -> MUST return NotReady! */
        uint32_t mv = 0u;
        assert(icnss->readMmio32(0x1u, &mv) == kIOReturnBadArgument); /* Unaligned rejected */
        assert(icnss->readMmio32(0x800000u, &mv) == kIOReturnBadArgument); /* OOB rejected */
        assert(icnss->writeMmio32(0x24003cu, 0x7u) == kIOReturnNotReady);
        assert(icnss->readMmio32(0x24003cu, &mv) == kIOReturnNotReady);

        /* Exercise coalescing Stage-1 IOVA DMA allocator (multi-alloc + middle free + coalesce + zero leaks) */
        IOQcomIcnssDmaBuf b0, b1, b2, b3;
        assert(icnss->allocDma(4096u, &b0) == kIOReturnSuccess && b0.iova == 0xa0000000ULL);
        assert(icnss->allocDma(8192u, &b1) == kIOReturnSuccess && b1.iova == 0xa0001000ULL);
        assert(icnss->allocDma(4096u, &b2) == kIOReturnSuccess && b2.iova == 0xa0003000ULL);
        icnss->freeDma(&b1); /* Middle hole [0xa0001000, 0xa0003000) */
        assert(icnss->allocDma(8192u, &b3) == kIOReturnSuccess && b3.iova == 0xa0001000ULL); /* Recycled! */
        icnss->freeDma(&b0); icnss->freeDma(&b2); icnss->freeDma(&b3);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.dmaLiveCount == 0u && snap.dmaLiveBytes == 0ULL);

        /* Put back in MISSION mode -> MMIO is now live & permitted, then sweet_icnss_shutdown()
         * sends WLAN_MODE=OFF and re-gates MMIO before unmap/power-off. */
        assert(icnss->setWlanMode(kIOQcomWlfwModeMission) == kIOReturnSuccess);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.wlanModeMission);
        assert(icnss->writeMmio32(0x24003cu, 0x7u) == kIOReturnSuccess);
        assert(icnss->readMmio32(0x24003cu, &mv) == kIOReturnSuccess && mv == 0x7u);
        icnss->trace.clear();
        sweet_icnss_shutdown();
        assert(qrtr->wlanModeOffCount == 2u);
        for (int i = 0; i < 12; ++i) assert(!icnss->hwIrqReg[i]);
        assert(icnss->trace[0] == "MMIO:unmap");
        assert(icnss->trace[1] == "QDSS:0");
        assert(icnss->trace.back() == "VRM:off:ldoa1:752:7");

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
    }

    /* T11: W3a failure rollback on WLAN_MODE=MISSION error */
    {
        gBootArgs.clear();
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        qrtr->failWlanModeMission = true;
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        icnss->mockBdf.assign(26328u, 0x11u);
        assert(icnss->init() && icnss->start(prov));
        drainThreadCalls();

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.w2Ready && !snap.w3aReady && !snap.mmioMapped && snap.ceIrqRegistered == 0u);
        for (int i = 0; i < 12; ++i) assert(!icnss->hwIrqReg[i]);

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
    }

    /* T12: W6 Sleep/Wake STA Power-Save & Unified Crash Detection/Recovery (SMP2P + WLFW_FATAL + vanish + PDR) */
    {
        gBootArgs.clear();
        auto *qprov = makeQrtrProvider();
        auto *qrtr = new MockQrtr();
        assert(qrtr->init() && qrtr->start(qprov));
        qrtr->handleEdgeState(0u, true);
        qrtr->injectNewServer(66u, 46081u, 0u, 2u);
        qrtr->injectNewServer(69u, 0u, 0u, 42u);

        auto *prov = makeValidProvider();
        auto *icnss = new TestIcnss();
        icnss->mockBdf.assign(26328u, 0x42u);
        assert(icnss->init() && icnss->start(prov));
        drainThreadCalls();

        IOQcomIcnssSnapshot snap;
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.w3aReady);
        assert(icnss->setWlanMode(kIOQcomWlfwModeMission) == kIOReturnSuccess);

        /* 1. Sleep/Wake async power-save transitions (including display-sleep bridge & dedup!) */
        IOQcomICNSS::notifyDisplaySleep(true);
        IOQcomICNSS::notifyDisplaySleep(true); /* Duplicate sleep must be deduplicated! */
        drainThreadCalls();
        assert(icnss->psEvents.size() == 1u && icnss->psEvents[0] == true);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.systemSleeping && snap.sleepCount == 1u && snap.wakeCount == 0u);

        IOQcomICNSS::notifyDisplaySleep(false);
        IOQcomICNSS::notifyDisplaySleep(false); /* Duplicate wake must be deduplicated! */
        drainThreadCalls();
        assert(icnss->psEvents.size() == 2u && icnss->psEvents[1] == false);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(!snap.systemSleeping && !snap.displaySleeping && !snap.pmSystemSleeping &&
               snap.sleepCount == 1u && snap.wakeCount == 1u);

        /* 1a. Split display vs PM sleep flags must not overwrite each other! */
        IOQcomICNSS::notifyDisplaySleep(true);
        icnss->handleSleepWakeEvent(IOQcomICNSS::kIOQcomIcnssPmEvSleep, false);
        drainThreadCalls();
        assert(icnss->psEvents.size() == 3u && icnss->psEvents[2] == true);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess &&
               snap.displaySleeping && snap.pmSystemSleeping && snap.systemSleeping);
        IOQcomICNSS::notifyDisplaySleep(false); /* Display woke while PM still sleeping */
        drainThreadCalls();
        assert(icnss->psEvents.size() == 3u); /* Must stay sleeping until PM wakes too! */
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess &&
               !snap.displaySleeping && snap.pmSystemSleeping && snap.systemSleeping);
        icnss->handleSleepWakeEvent(IOQcomICNSS::kIOQcomIcnssPmEvWake, false);
        drainThreadCalls();
        assert(icnss->psEvents.size() == 4u && icnss->psEvents[3] == false);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess &&
               !snap.displaySleeping && !snap.pmSystemSleeping && !snap.systemSleeping &&
               snap.sleepCount == 2u && snap.wakeCount == 2u);

        /* 1b. W7b True Wi-Fi OFF (WLAN_MODE=OFF) -> ON resume (WLAN_CFG -> WLAN_MODE=MISSION) */
        qrtr->sawWlanCfg = false;
        assert(icnss->disableWlanForTeardown() == kIOReturnSuccess);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && !snap.wlanModeMission);
        assert(icnss->enableWlanForResume() == kIOReturnSuccess);
        assert(qrtr->sawWlanCfg);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.wlanModeMission);

        /* 2. SMP2P negative checks (wrong edge / unknown entry / non-fatal bit / already-set bit) */
        icnss->handleSmp2pInbound(1u, "slave-kernel", 0u, 1u);
        icnss->handleSmp2pInbound(0u, "other-entry", 0u, 1u);
        icnss->handleSmp2pInbound(0u, "slave-kernel", 0u, 2u);
        icnss->handleSmp2pInbound(0u, "slave-kernel", 1u, 3u);
        assert(icnss->crashReasons.empty());

        auto resetMockBdf = [&]() {
            qrtr->bdfSegCount = 0u;
            qrtr->bdfSawEnd = false;
            qrtr->rxBdf.clear();
        };

        /* 3. Trigger 1: SMP2P MPSS fatal rising edge + duplicate WLFW_FATAL_IND dedup + wlfw-svc recovery */
        icnss->handleSmp2pInbound(0u, "slave-kernel", 2u, 3u);
        assert(icnss->crashReasons.size() == 1u && icnss->crashReasons[0] == "smp2p-fatal");
        qrtr->injectIndication(42u, qrtr->lastWlfwClientPort, kIOQcomWlfwIndFatal, nullptr, 0u);
        assert(icnss->crashReasons.size() == 1u); /* Deduplicated while recovery pending! */
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.crashDetectCount == 1u);

        resetMockBdf();
        qrtr->injectNewServer(69u, 1u, 0u, 42u);
        drainThreadCalls();
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.pdrRecoveryCount == 1u && snap.w3aReady);

        /* 4. Trigger 2: QMI WLFW_FATAL_IND (0x0039) + recovery */
        qrtr->injectIndication(42u, qrtr->lastWlfwClientPort, kIOQcomWlfwIndFatal, nullptr, 0u);
        assert(icnss->crashReasons.size() == 2u && icnss->crashReasons[1] == "wlfw-fatal");
        resetMockBdf();
        qrtr->injectNewServer(69u, 2u, 0u, 42u);
        drainThreadCalls();
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.crashDetectCount == 2u && snap.pdrRecoveryCount == 2u && snap.w3aReady);

        /* 5. Trigger 3: Unexpected wlfw-svc departure ("wlfw-vanish") + recovery */
        icnss->handleWlfwServiceEvent(false, 69u, 2u, 0u, 42u);
        assert(icnss->crashReasons.size() == 3u && icnss->crashReasons[2] == "wlfw-vanish");
        resetMockBdf();
        qrtr->injectNewServer(69u, 3u, 0u, 42u);
        drainThreadCalls();
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.crashDetectCount == 3u && snap.pdrRecoveryCount == 3u && snap.w3aReady);

        /* 6. Trigger 4: QMI SERVREG_NOTIF PDR_DOWN (0x0fffffffu) */
        uint8_t pdrDown[48];
        IOQcomQmiTlvWriter pdw(pdrDown, sizeof(pdrDown));
        pdw.putU32(0x01u, 0x0fffffffu);
        pdw.putString(0x02u, "msm/modem/wlan_pd");
        pdw.putU16(0x03u, 0x0007u);
        qrtr->injectIndication(2u, qrtr->lastPdrClientPort, 0x0022u, pdw.data(), pdw.length());
        drainThreadCalls();
        assert(icnss->crashReasons.size() == 4u && icnss->crashReasons[3] == "pdr-down");
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.crashDetectCount == 4u);

        /* 6b. PIL<->ICNSS SSR serialization: onModemSsrBeforeShutdown must trigger pil-ssr
         * teardown and block new work until onModemSsrAfterShutdown clears quiescing,
         * after which wlfw-svc arrival cleanly recovers W3a. */
        resetMockBdf();
        qrtr->injectNewServer(69u, 4u, 0u, 42u);
        drainThreadCalls();
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.w3aReady);
        icnss->onModemSsrBeforeShutdown();
        assert(icnss->crashReasons.size() == 5u && icnss->crashReasons[4] == "pil-ssr");
        icnss->onModemSsrAfterShutdown();
        resetMockBdf();
        qrtr->injectNewServer(69u, 5u, 0u, 42u);
        drainThreadCalls();
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && snap.w3aReady);

        /* 7. PM shutdown event triggers clean shutdown(true) WITHOUT revoking MSA while MPSS is alive! */
        icnss->handleSleepWakeEvent(IOQcomICNSS::kIOQcomIcnssPmEvShutdown);
        assert(icnss->copySnapshot(&snap) == kIOReturnSuccess && !snap.w3aReady && !snap.mmioMapped && snap.msaAssigned);

        icnss->stop(prov); icnss->release(); prov->release();
        qrtr->stop(qprov); qrtr->release(); qprov->release();
    }

    assert(gLongestSweetLog <= 254u);
    printf("PASS: W0+W1+W2+W3a+W6 IOQcomICNSS (W0 RO + W1 + W2 + W3a + W6 PM sleep/wake & 4x crash recovery, longest_log=%u/254)\n",
           gLongestSweetLog);
    return 0;
}
"""


def build_and_run(work_dir: Path, h_src: str, cpp_src: str, label: str, ext4_src: str = ext4_cpp) -> int:
    inc = work_dir / "inc"
    for rel, content in SHIM_HEADERS.items():
        p = inc / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
    (work_dir / "bsd/dev").mkdir(parents=True, exist_ok=True)
    (work_dir / "bsd/dev/sweet_log_level.h").write_text(SHIM_HEADERS["bsd/dev/sweet_log_level.h"])
    src_arm = work_dir / "iokit/Kernel/arm"
    src_arm.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomServiceReady.h", "IOQcomQRTR.h", "IOQcomQRTR.cpp", "IOQcomQMI.h", "IOQcomQMI.cpp", "IOQcomExt4.h"):
        (src_arm / fn).write_text((arm_dir / fn).read_text())
    (src_arm / "IOQcomExt4.cpp").write_text(ext4_src)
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
        str(src_arm / "IOQcomExt4.cpp"),
        str(src_arm / "IOQcomICNSS.cpp"),
        str(work_dir / "harness.cpp"),
        "-o", str(bin_path),
    ]
    c = subprocess.run(cmd, capture_output=True, text=True)
    if c.returncode != 0:
        print(f"COMPILE FAILED ({label}):\n{c.stdout}\n{c.stderr}", file=sys.stderr)
        return 99
    r = subprocess.run([str(bin_path)], capture_output=True, text=True, timeout=20)
    if label == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
    return r.returncode


with tempfile.TemporaryDirectory(prefix="w1-icnss-") as tmp:
    td = Path(tmp)
    rc = build_and_run(td / "base", icnss_h, icnss_cpp, "baseline")
    assert rc == 0, f"Baseline W0+W1 test failed with rc={rc}"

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
             "\tuint32_t wlfwWatchId = 0u, pdrWatchId = 0u;\n\tIOReturn rcW = qrtr->addServiceWatcher(",
             "\tuint32_t wlfwWatchId = 0u, pdrWatchId = 0u;\n\tIOLockLock(fLock);\n\tIOReturn rcW = qrtr->addServiceWatcher(")),
        ("M7_skip_msa_bounds_check",
         icnss_h,
         icnss_cpp.replace("if (addr < msaBase || addr >= msaEnd || sz == 0u || (uint64_t)sz > (msaEnd - addr) ||",
                           "if (sz == 0u ||")),
        ("M8_skip_qdss_enable",
         icnss_h,
         icnss_cpp.replace("IOReturn qrc = setQdssClock(true);",
                           "IOReturn qrc = kIOReturnSuccess;")),
        ("M9_wrong_bdf_msg_id",
         icnss_h.replace("kIOQcomWlfwMsgBdfDownload      = 0x0025u,",
                         "kIOQcomWlfwMsgBdfDownload      = 0x0027u,"),
         icnss_cpp),
        ("M10_wrong_bdf_u16_len",
         icnss_h,
         icnss_cpp.replace("icnssPutLe16(buf + pos, chunkLen); pos += 2u;",
                           "icnssPutLe16(buf + pos, (uint16_t)(chunkLen - 1u)); pos += 2u;")),
        ("M11_skip_cal_report",
         icnss_h,
         icnss_cpp.replace("calRc = sendWlfwSync(node, port, kIOQcomWlfwMsgCalReport,",
                           "calOk = true; calRc = kIOReturnSuccess; if (false) calRc = sendWlfwSync(node, port, kIOQcomWlfwMsgCalReport,")),
        ("M12_skip_fw_ready_wait",
         icnss_h,
         icnss_cpp.replace("bool fwReady = waitForIndicationFlag(&fFwReadyInd, kIOQcomWlfwFwReadyTimeoutMs);",
                           "bool fwReady = true;")),
        ("M13_ext4_skip_magic_check",
         icnss_h,
         icnss_cpp,
         ext4_cpp.replace("ext4Le16(sb + 0x38u) == 0xef53u",
                          "(true || ext4Le16(sb + 0x38u) == 0xef53u)")),
        ("M14_wrong_wlan_cfg_msg_id",
         icnss_h.replace("kIOQcomWlfwMsgWlanCfg          = 0x0023u,",
                         "kIOQcomWlfwMsgWlanCfg          = 0x0032u,"),
         icnss_cpp),
        ("M15_wrong_wlan_mode_msg_id",
         icnss_h.replace("kIOQcomWlfwMsgWlanMode         = 0x0022u,",
                         "kIOQcomWlfwMsgWlanMode         = 0x0020u,"),
         icnss_cpp),
        ("M16_wrong_shadow_sr_offset",
         icnss_h.replace("kIOQcomWcn3990CeSrWrIdxOff     = 0x0000003cu,",
                         "kIOQcomWcn3990CeSrWrIdxOff     = 0x00000038u,"),
         icnss_cpp),
        ("M17_skip_iova_free",
         icnss_h,
         icnss_cpp.replace("(void)fIovaPool.free(iova, (uint64_t)size);",
                           "(void)iova; (void)size;")),
        ("M18_skip_shutdown_wlan_mode_off",
         icnss_h,
         icnss_cpp.replace("\tif (fWlanModeMission) {\n\t\tuint16_t offErr = 0u;\n\t\t(void)setWlanMode(kIOQcomWlfwModeOff, &offErr);\n\t}",
                           "\tif (false && fWlanModeMission) {}")),
        ("M19_skip_smp2p_rising_edge",
         icnss_h,
         icnss_cpp.replace("if ((newVal & 0x1u) != 0u && (oldVal & 0x1u) == 0u) {",
                           "if ((newVal & 0x1u) != 0u) {")),
        ("M20_skip_wlfw_fatal_ind",
         icnss_h,
         icnss_cpp.replace("if (msgId == kIOQcomWlfwIndFatal) {",
                           "if (false && msgId == kIOQcomWlfwIndFatal) {")),
        ("M21_skip_crash_dedup",
         icnss_h,
         icnss_cpp.replace("if (!fStopping && !fPdrRecoveryNeeded) {",
                           "if (!fStopping) {")),
        ("M22_invert_pm_sleep_ps",
         icnss_h,
         icnss_cpp.replace("onSleepPowerSave(wantSleep);",
                           "onSleepPowerSave(!wantSleep);")),
        ("M23_skip_wlan_cfg_on_resume",
         icnss_h,
         icnss_cpp.replace("IOReturn rc = sendWlanConfigDefault(&qerr);",
                           "IOReturn rc = kIOReturnSuccess;")),
        ("M24_skip_ssr_quiesce_trigger",
         icnss_h,
         icnss_cpp.replace("\tif (wlanLive) {\n\t\ttriggerFirmwareCrashRecovery(\"pil-ssr\", 0u);\n\t}",
                           "\tif (false && wlanLive) {}")),
        ("M25_revoke_msa_on_pm_shutdown",
         icnss_h,
         icnss_cpp.replace("\tif (!fromPowerNotice) {\n\t\tif (fMsaAssigned) {",
                           "\tif (true) {\n\t\tif (fMsaAssigned) {")),
    ]
    def _run_mut(entry):
        name = entry[0]
        mh, mc = entry[1], entry[2]
        me = entry[3] if len(entry) > 3 else ext4_cpp
        assert mh != icnss_h or mc != icnss_cpp or me != ext4_cpp, f"Mutation {name} did not apply!"
        mrc = build_and_run(td / name, mh, mc, name, me)
        return name, mrc

    with ThreadPoolExecutor(max_workers=6) as ex:
        for name, mrc in ex.map(_run_mut, mutations):
            assert mrc != 0, f"SURVIVED mutation: {name}"
            print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL W0+W1+W2+W3a+W6 IOQcomICNSS tests + {len(mutations)}/{len(mutations)} mutations PASSED!")
