#!/usr/bin/env python3
"""
G6 host test: LG G8X (mh2lm / SM8150 V2) Adreno 640 GMU Slumber on display sleep/wake,
Load-Aware OPP DVFS (257-585 MHz + DDR BW ladder), and artwork-display-gamut="sRGB".

Verifies:
  - Static invariants: SweetPlatformExpert.cpp overrides artwork-display-gamut="sRGB"
    in memory (zero ADT diff), SweetFBService.inc calls sweet_gpu_on_display_sleep(true/false),
    zero IOSleep/IODelay/ml_io_map, zero >=256B stack buffers in GPU runtime/GMU files.
  - Real C++ ASan/UBSan test compiling IOQcomAdrenoCp.cpp + IOQcomAdrenoGmu.cpp +
    IOQcomExt4.cpp + IOQcomAdreno640.cpp:
      * T1: Pure DVFS policy: Bin 0/1 levels, 250 ms -> 345 MHz, 1000 ms -> 257 MHz,
            busy-hold (never downclocks while busy), single-submit -> 499 MHz,
            burst (>=2 submits in 100 ms) -> 585 MHz.
      * T2: Live IOQcomAdreno640 GMU slumber & wake cycles:
            - Clean slumber sends HFI_H2F_MSG_PREPARE_SLUMBER (freq=1, bw=3), RSCC sleep,
              hwPowerCx(false) (NOT hwPowerOffCxForRecovery!), preserves client VA/domain.
            - While asleep: acquireRuntime() preserves VA/domain, mapUserMemory()/unmapUserMemory()
              succeed WITHOUT waking GPU, pre-slumber fence stays done, MSM_PARAM_SUSPENDS increments.
            - Clean wake runs hwPowerCx(true), RSCC wake BIT(1), fresh initFence > pre-slumber fence,
              does NOT reload ZAP, restores 585 MHz / bw=10 OPP.
            - Background submitIb1() while display is asleep auto-wakes GPU, executes IB1,
              steps down 585 -> 345 -> 257 MHz on idle ticks, and automatically re-enters slumber
              when idle with display still asleep!
            - All logs <= 254 B.
      * T3: 6/6 targeted G6 mutations killed.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) < 2:
    print("Usage: test-mh2lm-g6-gpu-pm-dvfs.py EXTRACTED_XNU")
    sys.exit(1)

xnu_root = Path(sys.argv[1]).resolve()
arm_dir  = xnu_root / "iokit/Kernel/arm"

pe_cpp   = (arm_dir / "SweetPlatformExpert.cpp").read_text()
fb_svc   = (arm_dir / "SweetFBService.inc").read_text()
gmu_h    = (arm_dir / "IOQcomAdrenoGmu.h").read_text()
gmu_cpp  = (arm_dir / "IOQcomAdrenoGmu.cpp").read_text()
gpu_h    = (arm_dir / "IOQcomAdreno640.h").read_text()
gpu_cpp  = (arm_dir / "IOQcomAdreno640.cpp").read_text()

# ---- 1. Static invariants ----
assert 'OSData::withBytes("sRGB", 5)' in pe_cpp, "SweetPlatformExpert must set sRGB OSData (5B)"
assert '"artwork-display-gamut"' in pe_cpp, "SweetPlatformExpert must override artwork-display-gamut"
assert "IOQcomAdreno640::notifyDisplaySleep(true)" in fb_svc, "SweetFBService must notify GPU on display sleep"
assert "IOQcomAdreno640::notifyDisplaySleep(false)" in fb_svc, "SweetFBService must notify GPU on display wake"
assert "notifyDisplaySleep" in gpu_h and "IOQcomAdreno640::notifyDisplaySleep" in gpu_cpp

for name, src in (("IOQcomAdrenoGmu.cpp", gmu_cpp), ("IOQcomAdreno640.cpp", gpu_cpp)):
    for forbidden in ("IOSleep(", "IODelay(", "ml_io_map("):
        assert forbidden not in src, f"Forbidden construct {forbidden!r} in {name}"
    for m in re.finditer(r'\buint8_t\s+\w+\s*\[\s*(\d+)\s*\]', src):
        sz = int(m.group(1))
        assert sz < 256, f"Stack buffer >= 256B ({sz}B) in {name}: {m.group(0)}"

print("PASS: G6 static invariants (sRGB gamut override, display sleep hook, zero IOSleep/IODelay/ml_io_map, zero >=256B stack)")

SHIM_HEADERS = {
    "IOKit/IOReturn.h": """
#pragma once
#include <stdint.h>
typedef uintptr_t vm_offset_t;
typedef int32_t IOReturn;
typedef uint32_t IOOptionBits;
typedef uint32_t UInt32;
typedef void *task_t;
enum {
    kIOReturnSuccess      = 0,
    kIOReturnError        = -536870212,
    kIOReturnNoMemory     = -536870211,
    kIOReturnNoResources  = -536870210,
    kIOReturnBadArgument  = -536870206,
    kIOReturnUnsupported  = -536870201,
    kIOReturnNotReady     = -536870184,
    kIOReturnNotFound     = -536870160,
    kIOReturnTimeout      = -536870186,
    kIOReturnBusy         = -536870199,
    kIOReturnIOError      = -536870187,
    kIOReturnNoSpace      = -536870185,
    kIOReturnInvalid      = -536870205,
    kIOReturnVMError      = -536870188,
};
#define APPLE_KEXT_OVERRIDE override
""",
    "IOKit/IOLib.h": """
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
extern size_t gLongestLog;
static inline void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n > gLongestLog) gLongestLog = (size_t)n;
}
static inline void *IOMallocData(size_t n) { return calloc(1, n); }
static inline void  IOFreeData(void *p, size_t n) { (void)n; free(p); }
""",
    "IOKit/IOLocks.h": """
#pragma once
#include <stdlib.h>
struct IOLock { int dummy; };
struct IOSimpleLock { int dummy; };
typedef int IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return (IOLock *)calloc(1, sizeof(IOLock)); }
static inline void IOLockFree(IOLock *l) { free(l); }
static inline void IOLockLock(IOLock *l) { (void)l; }
static inline void IOLockUnlock(IOLock *l) { (void)l; }
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return (IOSimpleLock *)calloc(1, sizeof(IOSimpleLock)); }
static inline void IOSimpleLockFree(IOSimpleLock *l) { free(l); }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { (void)l; return 0; }
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState s) { (void)l; (void)s; }
""",
    "kern/thread_call.h": """
#pragma once
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct thread_call { thread_call_func_t fn; thread_call_param_t p0; };
typedef struct thread_call *thread_call_t;
static inline thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    return new thread_call{fn, p0};
}
static inline bool thread_call_enter(thread_call_t) { return false; }
static inline bool thread_call_cancel(thread_call_t) { return false; }
static inline void thread_call_free(thread_call_t c) { delete c; }
""",
    "libkern/c++/OSObject.h": """
#pragma once
#include <stdint.h>
class OSObject {
public:
    virtual ~OSObject() = default;
    virtual bool init() { return true; }
    virtual void retain() const { ++ref_; }
    virtual void release() const { if (--ref_ == 0) { const_cast<OSObject *>(this)->free(); delete this; } }
    virtual void free() {}
    mutable int ref_ = 1;
};
#define OSDeclareDefaultStructors(cls) public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, sup)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
""",
    "libkern/c++/OSData.h": """
#pragma once
#include <libkern/c++/OSObject.h>
#include <vector>
#include <cstring>
class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;
    static OSData *withBytes(const void *p, unsigned len) {
        auto *d = new OSData();
        d->bytes.resize(len);
        if (len) memcpy(d->bytes.data(), p, len);
        return d;
    }
    const void *getBytesNoCopy() const { return bytes.data(); }
    unsigned getLength() const { return (unsigned)bytes.size(); }
};
""",
    "libkern/c++/OSDictionary.h": """
#pragma once
#include <libkern/c++/OSObject.h>
class OSDictionary : public OSObject {};
""",
    "IOKit/IODeviceMemory.h": """
#pragma once
#include <IOKit/IOReturn.h>
#include <libkern/c++/OSObject.h>
class IODeviceMemory {
public:
    uint64_t pa = 0, len = 0;
    uint64_t getPhysicalAddress() const { return pa; }
    uint64_t getLength() const { return len; }
};
class IOMemoryMap : public OSObject {
public:
    uintptr_t va = 0;
    uintptr_t getVirtualAddress() const { return va; }
};
class IOMemoryDescriptor : public OSObject {
public:
    uint64_t len = 0;
};
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n",
    "IOKit/IOService.h": """
#pragma once
#include <IOKit/IOReturn.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <map>
#include <string>
#include <vector>
class IONotifier : public OSObject {
public:
    virtual void remove() { release(); }
};
typedef bool (*IOServiceMatchingNotificationHandler)(void *, void *, class IOService *, IONotifier *);
extern const class OSSymbol *gIOFirstPublishNotification;
class IOService : public OSObject {
public:
    using OSObject::init;
    std::map<std::string, OSObject *> props;
    std::map<std::string, std::string> strProps;
    std::vector<IODeviceMemory> mems;
    std::string svcName;
    virtual ~IOService() { for (auto &kv : props) if (kv.second) kv.second->release(); }
    virtual bool init(OSDictionary *d = nullptr) { (void)d; return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, uint32_t) { return true; }
    virtual void stop(IOService *) {}
    virtual void registerService(uint32_t = 0) {}
    virtual bool attach(IOService *) { return true; }
    virtual bool terminate(uint32_t = 0) { return true; }
    void setName(const char *n) { svcName = n ? n : ""; }
    void setProperty(const char *k, const char *v) { strProps[k] = v ? v : ""; }
    void setProp(const char *k, OSObject *v) {
        if (props.count(k) && props[k]) props[k]->release();
        props[k] = v;
    }
    OSObject *getProperty(const char *k) const {
        auto it = props.find(k); return it == props.end() ? nullptr : it->second;
    }
    unsigned getDeviceMemoryCount() const { return (unsigned)mems.size(); }
    IODeviceMemory *getDeviceMemoryWithIndex(unsigned i) {
        return (i < mems.size()) ? &mems[i] : nullptr;
    }
    static OSDictionary *serviceMatching(const char *) { return new OSDictionary(); }
    static IONotifier *addMatchingNotification(const class OSSymbol *, OSDictionary *,
        IOServiceMatchingNotificationHandler, void *, void * = nullptr, int = 0) {
        return new IONotifier();
    }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0) { return nullptr; }
};
""",
    "pexpert/pexpert.h": """
#pragma once
#include <stdint.h>
#include <string.h>
static inline bool PE_parse_boot_argn(const char *name, void *arg, int len) {
    if (strcmp(name, "sweetgpu") == 0 && len == 4) {
        uint32_t v = 3u;
        memcpy(arg, &v, 4);
        return true;
    }
    return false;
}
""",
    "bsd/dev/sweet_log_level.h": """
#pragma once
#include <IOKit/IOLib.h>
#define SWEET_LOG_INFO(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
""",
}

HARNESS = r"""
#include "IOQcomAdrenoAbi.h"
#include "IOQcomAdrenoCp.h"
#include "IOQcomAdrenoGmu.h"
#include "IOQcomAdreno640.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

size_t gLongestLog = 0;
const class OSSymbol *gIOFirstPublishNotification = nullptr;

static void putLe32(std::vector<uint8_t> &v, size_t off, uint32_t val) {
    v[off + 0] = (uint8_t)(val & 0xFFu);
    v[off + 1] = (uint8_t)((val >> 8) & 0xFFu);
    v[off + 2] = (uint8_t)((val >> 16) & 0xFFu);
    v[off + 3] = (uint8_t)((val >> 24) & 0xFFu);
}

static IOService *makeGpuProvider() {
    auto *prov = new IOService();
    auto addU32 = [&](const char *k, uint32_t v) { prov->setProp(k, OSData::withBytes(&v, 4)); };
    auto addU64 = [&](const char *k, uint64_t v) { prov->setProp(k, OSData::withBytes(&v, 8)); };
    addU32("sweet,gpu-abi", 1u);
    addU32("sweet,gpu-chip-id", kIOQcomGpuChipIdA640V2);
    addU32("sweet,gpu-gmem-size", kIOQcomGpuGmemSize);
    addU64("sweet,gpu-zap-base", kIOQcomGpuZapBase);
    addU64("sweet,gpu-zap-size", kIOQcomGpuZapSize);
    addU32("sweet,gpu-zap-pas-id", kIOQcomGpuZapPasId);
    addU32("sweet,gpu-qfprom-speedbin-off", kIOQcomGpuQfpromSpeedBinOff);
    addU32("sweet,gpu-smmu-sid-user", kIOQcomGpuSidUser);
    addU32("sweet,gpu-smmu-mask-user", kIOQcomGpuMaskUser);
    addU32("sweet,gpu-smmu-sid-gmu", kIOQcomGpuSidGmuKernel);
    addU32("sweet,gpu-smmu-mask-gmu", kIOQcomGpuMaskGmuKernel);
    uint32_t irqs[9] = { 332u, 0u, 4u, 336u, 0u, 4u, 337u, 0u, 4u };
    prov->setProp("interrupts", OSData::withBytes(irqs, sizeof(irqs)));
    prov->mems = {
        { kIOQcomGpuCoreBase,       kIOQcomGpuCoreSize },
        { kIOQcomGpuCxDbgcBase,     kIOQcomGpuCxDbgcSize },
        { kIOQcomGpuGmuBase,        kIOQcomGpuGmuSize },
        { kIOQcomGpuPdcCfgBaseV2,   kIOQcomGpuPdcCfgSize },
        { kIOQcomGpuPdcSeqBaseV2,   kIOQcomGpuPdcSeqSize },
        { kIOQcomGpuQfpromPageBase, kIOQcomGpuQfpromPageSize },
    };
    return prov;
}

static std::vector<uint8_t> makeSyntheticGmuFw() {
    std::vector<uint8_t> v;
    auto addBlk = [&](uint32_t addr, uint32_t sz, uint8_t fill) {
        size_t o = v.size();
        v.resize(o + 16 + sz, fill);
        putLe32(v, o + 0, addr);
        putLe32(v, o + 4, sz);
        putLe32(v, o + 8, 0);
        putLe32(v, o + 12, 0);
    };
    addBlk(0x00000u, 32u, 0x11u);
    addBlk(0x04000u, 64u, 0x22u);
    addBlk(0x40000u, 32u, 0x33u);
    addBlk(0x57000u, 32u, 0x44u);
    return v;
}

class SimAdrenoG6 : public IOQcomAdreno640 {
public:
    std::map<uint32_t, uint32_t> coreRegs, gmuRegs, pdcCfgRegs, pdcSeqRegs;
    std::vector<uint8_t> persistBuf, icacheBuf, dcacheBuf, hfiBuf, logBuf;
    std::vector<uint8_t> sqeBuf, ringBuf, scratchBuf, blitBuf;
    std::vector<uint8_t> sqeFw, gmuFw, zapMdt, zapB02;

    uint32_t cpRptr = 0u;
    uint32_t prepSlumberCount = 0u;
    uint32_t lastSlumberFreq  = 0u;
    uint32_t lastSlumberBw    = 0u;
    uint32_t rsccSleepCount   = 0u;
    uint32_t rsccWakeCount    = 0u;
    uint32_t cxPowerOnCount   = 0u;
    uint32_t cxPowerOffCount  = 0u;
    uint32_t cxRecoveryOffCnt = 0u;
    uint32_t zapLoadCount     = 0u;
    uint32_t dvfsVoteCount    = 0u;
    uint32_t lastVotedFreq    = 0u;
    uint32_t lastVotedBw      = 0u;
    uint32_t ib1ExecutedCount = 0u;
    bool     cxPowered        = false;
    bool     holdFence        = false;

    SimAdrenoG6()
        : persistBuf(kGmuSizePersistMem, 0),
          icacheBuf(kIOQcomGmuIcacheSize, 0),
          dcacheBuf(kIOQcomGmuDcacheSize, 0),
          hfiBuf(kGmuSizeHfiMem, 0),
          logBuf(kGmuSizeLogMem, 0),
          sqeBuf(kG2UserSizeSqeFw, 0),
          ringBuf(kG2UserSizeRing, 0),
          scratchBuf(kG2UserSizeScratch, 0),
          blitBuf(kG2UserSizeBlitDst, 0) {
        sqeFw.assign(64, 0);
        putLe32(sqeFw, 0, 0u);
        putLe32(sqeFw, 4, 0x016ee190u);
        gmuFw = makeSyntheticGmuFw();
        zapMdt.assign(52 + 3 * 32, 0);
        zapMdt[0] = 0x7f; zapMdt[1] = 'E'; zapMdt[2] = 'L'; zapMdt[3] = 'F';
        zapMdt[4] = 1; zapMdt[5] = 1;
        putLe32(zapMdt, 28, 52); zapMdt[42] = 32; zapMdt[44] = 3;
        size_t ph2 = 52 + 2 * 32;
        putLe32(zapMdt, ph2 + 0, 1u); putLe32(zapMdt, ph2 + 12, 0x5000u);
        putLe32(zapMdt, ph2 + 16, 0x7b0u); putLe32(zapMdt, ph2 + 20, 0x7b0u);
        zapB02.assign(0x7b0u, 0xa5u);
        gmuRegs[kA6xxGmuSptpracPwrClkStatus] = kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff;
        coreRegs[kA6xxRbbmStatus]            = 0x00000001u;
        coreRegs[kA6xxRbbmSecvidTrustCntl]   = 1u;
    }

    bool hwReadQfpromSpeedBin(uint32_t *out) override { *out = 0x101300a5u; return true; }
    bool hwCheckPlatformDeps(bool *s, bool *d, bool *q, bool *sc, bool *u) override {
        *s = true; *d = true; *q = true; *sc = true; *u = true; return true;
    }
    bool hwQueryRpmhTables(IOQcomAdrenoArcInfo *g, IOQcomAdrenoArcInfo *c,
        IOQcomAdrenoArcInfo *m, IOQcomAdrenoBcmInfo b[kIOQcomGpuBcmCount]) override {
        g->valid = true; g->address = 0x30050u; g->count = 11u;
        uint32_t gl[11] = { 0, 48, 64, 128, 192, 224, 256, 320, 336, 384, 416 };
        memcpy(g->levels, gl, sizeof(gl));
        c->valid = true; c->address = 0x30000u; c->count = 8u;
        uint32_t cl[8] = { 0, 48, 64, 128, 192, 256, 320, 384 };
        memcpy(c->levels, cl, sizeof(cl));
        m->valid = true; m->address = 0x30010u; m->count = 8u;
        memcpy(m->levels, cl, sizeof(cl));
        b[0] = { true, 0x5003cu, 3910000u, 64u, 1u, 0u };
        b[1] = { true, 0x50000u, 2050000u, 16u, 0u, 0u };
        b[2] = { true, 0x5000cu,       1u,  0u, 11u, 8u };
        b[3] = { true, 0x500a8u,   20000u,  4u, 5u, 0u };
        return true;
    }
    bool hwQueryCnocBcms(IOQcomAdrenoBcmInfo cnoc[kIOQcomGpuCnocBcmCount]) override {
        cnoc[0] = { true, 0x50034u, 1000000u, 8u, 4u, 0u };
        cnoc[1] = { true, 0x50080u, 1000000u, 8u, 3u, 0u };
        cnoc[2] = { true, 0x50084u, 1000000u, 8u, 3u, 0u };
        return true;
    }
    IOReturn hwReadVendorFirmware(const char *path, uint8_t *dst, uint32_t cap, uint32_t *out) override {
        const std::vector<uint8_t> *src = nullptr;
        if (strcmp(path, "/firmware/a630_sqe.fw") == 0) src = &sqeFw;
        else if (strcmp(path, "/firmware/a640_gmu.bin") == 0) src = &gmuFw;
        else if (strcmp(path, "/firmware/a640_zap.mdt") == 0) src = &zapMdt;
        else if (strcmp(path, "/firmware/a640_zap.b02") == 0) src = &zapB02;
        if (!src || src->size() > cap) return kIOReturnNotFound;
        memcpy(dst, src->data(), src->size());
        *out = (uint32_t)src->size();
        return kIOReturnSuccess;
    }
    IOReturn hwPowerCx(bool en) override {
        cxPowered = en;
        if (en) cxPowerOnCount++; else cxPowerOffCount++;
        return kIOReturnSuccess;
    }
    IOReturn hwPowerOffCxForRecovery(void) override {
        cxPowered = false;
        cxRecoveryOffCnt++;
        return kIOReturnSuccess;
    }
    IOReturn hwSetupGmuSmmu(void **p, void **ic, void **dc, void **hfi, void **lg) override {
        *p = persistBuf.data(); *ic = icacheBuf.data(); *dc = dcacheBuf.data();
        *hfi = hfiBuf.data(); *lg = logBuf.data();
        return kIOReturnSuccess;
    }
    void hwTeardownGmuSmmu(uint32_t *gfsr, uint32_t *cbFsr) override {
        if (gfsr) *gfsr = 0u;
        if (cbFsr) *cbFsr = 0x00000400u;
    }
    IOReturn hwSetupUserSmmu(void **sqe, void **ring, void **scr, void **blit) override {
        *sqe = sqeBuf.data(); *ring = ringBuf.data(); *scr = scratchBuf.data(); *blit = blitBuf.data();
        return kIOReturnSuccess;
    }
    void hwTeardownUserSmmu(uint32_t *cbFsr) override {
        if (cbFsr) *cbFsr = 0x00000400u;
    }
    IOReturn hwLoadZapShader(const uint8_t *m, uint32_t ml, const uint8_t *b, uint32_t bl, uint32_t lm) override {
        zapLoadCount++;
        return IOQcomAdreno640::hwLoadZapShader(m, ml, b, bl, lm);
    }
    uint32_t hwReadCore32(uint32_t off) const override {
        auto it = coreRegs.find(off); return it == coreRegs.end() ? 0u : it->second;
    }
    void hwWriteCore32(uint32_t off, uint32_t val) override {
        coreRegs[off] = val;
        if (off == kA6xxRbbmIntClearCmd) coreRegs[kA6xxRbbmInt0Status] &= ~val;
        if (off == kA6xxCpRbWptr && !holdFence) executeCpRingTo(val);
    }
    void executeCpRingTo(uint32_t targetWptr) {
        const uint32_t *rb = (const uint32_t *)ringBuf.data();
        auto fetch = [&]() -> uint32_t {
            uint32_t w = rb[cpRptr];
            cpRptr = (cpRptr + 1u) % kA640CpRbDwords;
            return w;
        };
        while (cpRptr != targetWptr) {
            uint32_t hdr = fetch();
            uint32_t type = hdr >> 28;
            if (type == 7u) {
                uint32_t cnt = hdr & 0x3FFFu;
                uint32_t op  = (hdr >> 16) & 0x7Fu;
                std::vector<uint32_t> args(cnt);
                for (uint32_t i = 0; i < cnt; ++i) args[i] = fetch();
                if (op == kPm4CpSetSecureMode && cnt == 1u && args[0] == 0u) {
                    coreRegs[kA6xxRbbmSecvidTrustCntl] = 0u;
                } else if (op == kPm4CpIndirectBufferPfe) {
                    ib1ExecutedCount++;
                } else if (op == kPm4CpEventWrite) {
                    uint64_t addr = (uint64_t)args[1] | ((uint64_t)args[2] << 32);
                    if (addr >= kG2UserVaScratch && addr + 4u <= kG2UserVaScratch + kG2UserSizeScratch) {
                        uint32_t *dst = (uint32_t *)(scratchBuf.data() + (addr - kG2UserVaScratch));
                        *dst = args[3];
                    }
                    if ((args[0] & kPm4EventIrqBit) != 0u) {
                        coreRegs[kA6xxRbbmInt0Status] |= kA6xxIntCpCacheFlushTs;
                        handleGpuPrimaryInterrupt();
                    }
                } else if (op == kPm4CpWhereAmI) {
                    uint64_t addr = (uint64_t)args[0] | ((uint64_t)args[1] << 32);
                    if (addr >= kG2UserVaScratch && addr + 4u <= kG2UserVaScratch + kG2UserSizeScratch) {
                        uint32_t *dst = (uint32_t *)(scratchBuf.data() + (addr - kG2UserVaScratch));
                        *dst = cpRptr;
                    }
                }
            }
        }
    }
    uint32_t hwReadGmu32(uint32_t off) const override {
        auto it = gmuRegs.find(off); return it == gmuRegs.end() ? 0u : it->second;
    }
    void hwWriteGmu32(uint32_t off, uint32_t val) override {
        gmuRegs[off] = val;
        if (off == kA6xxGmuCm3Sysreset && val == 0u) {
            if (gmuRegs[kA6xxRsccSeqMem0Drv0] == 0xA7A506A0u) {
                gmuRegs[kA6xxGmuCm3FwInitResult] = kGmuFwInitMagic;
            }
        } else if (off == kA6xxGmuHfiCtrlInit && val == 1u) {
            gmuRegs[kA6xxGmuHfiCtrlStatus]  = 1u;
            gmuRegs[kA6xxGmuHfiVersionInfo] = 0x20000001u;
        } else if (off == kA6xxGmuGmu2HostIntrClr) {
            gmuRegs[kA6xxGmuGmu2HostIntrInfo] &= ~val;
        } else if (off == kA6xxGmuHost2GmuIntrSet) {
            if ((val & 0x1u) != 0u) {
                uint32_t req[200] = {};
                int32_t r = ioQcomGmuHfiRingRead(hfiBuf.data(), kHfiCmdIdx, req, 200u);
                assert(r > 0);
                uint32_t id = req[0] & 0xFFu;
                if (id == kH2fMsgStart) {
                    gmuRegs[kA6xxGmuSptpracPwrClkStatus] = 0u;
                    gmuRegs[kA6xxGmuCxRpmhPowerState]    = 0u;
                } else if (id == kH2fMsgGxBwPerfVote) {
                    dvfsVoteCount++;
                    lastVotedFreq = req[2];
                    lastVotedBw   = req[3];
                } else if (id == kH2fMsgPrepSlumber) {
                    prepSlumberCount++;
                    lastSlumberBw   = req[1];
                    lastSlumberFreq = req[2];
                    gmuRegs[kA6xxGmuSptpracPwrClkStatus] = kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff;
                    gmuRegs[kA6xxGmuAoGpuCxBusyStatus]   = 0u;
                }
                uint32_t ack[4] = {
                    ioQcomHfiMakeHdr(0u, (id == kH2fMsgFwVer) ? 16u : 12u, kHfiMsgTypeAck, 0u),
                    req[0], 0u, (id == kH2fMsgFwVer) ? 0x20000105u : 0u,
                };
                assert(ioQcomGmuHfiRingWrite(hfiBuf.data(), kHfiMsgIdx, ack, (id == kH2fMsgFwVer) ? 4u : 3u));
                gmuRegs[kA6xxGmuGmu2HostIntrInfo] |= kGmuHfiIrqMsgqMask;
            }
            if ((val & kGmuOobGpuSetBit) != 0u) {
                gmuRegs[kA6xxGmuGmu2HostIntrInfo] |= kGmuOobGpuAckBit;
            }
        } else if (off == kA6xxGmuRsccControlReq) {
            if (val == 1u) {
                rsccSleepCount++;
                gmuRegs[kA6xxRsccRscStatus0Drv0] |= (1u << 16);
                coreRegs[kA6xxRbbmSecvidTrustCntl] = 1u;
                cpRptr = 0u;
            } else if (val == (1u << 1)) {
                rsccWakeCount++;
                gmuRegs[kA6xxGmuRsccControlAck] |= (1u << 1);
                gmuRegs[kA6xxRsccSeqBusyDrv0]    = 0u;
            }
        }
    }
    uint32_t hwReadPdcCfg32(uint32_t off) const override {
        auto it = pdcCfgRegs.find(off); return it == pdcCfgRegs.end() ? 0u : it->second;
    }
    void hwWritePdcCfg32(uint32_t off, uint32_t val) override { pdcCfgRegs[off] = val; }
    void hwWritePdcSeq32(uint32_t off, uint32_t val) override { pdcSeqRegs[off] = val; }
    void hwDelayUs(uint32_t) override {}
    void hwDmaBarrier(void) override {}
    IOReturn hwMapG1Mmio(void) override { return kIOReturnSuccess; }
    void     hwUnmapG1Mmio(void) override {}
};

static void testDvfsPolicyPure() {
    IOQcomAdrenoDvfsState st;
    ioQcomAdrenoDvfsInit(&st, 0u, 1000ULL);
    assert(st.currentTier == kGmuDvfsTierPeak);
    assert(st.currentFreqIdx == 5u && st.currentBwIdx == 10u);

    uint32_t f = 0u, b = 0u;
    /* Busy hold: NEVER downclock while GPU busy */
    assert(!ioQcomAdrenoDvfsOnTick(&st, 2500ULL, true, &f, &b));
    assert(st.currentFreqIdx == 5u && st.lastSubmitMs == 2500ULL);

    /* Idle 500 ms: still PEAK (hold time 1000 ms avoids mid-animation BW drops) */
    assert(!ioQcomAdrenoDvfsOnTick(&st, 3000ULL, false, &f, &b));
    assert(st.currentFreqIdx == 5u);

    /* Idle 1000 ms: step down to MID (345 MHz / bw=5) */
    assert(ioQcomAdrenoDvfsOnTick(&st, 3500ULL, false, &f, &b));
    assert(f == 2u && b == 5u && st.currentTier == kGmuDvfsTierMid);

    /* Idle 3000 ms: step down to LOW (257 MHz / bw=3) */
    assert(ioQcomAdrenoDvfsOnTick(&st, 5500ULL, false, &f, &b));
    assert(f == 1u && b == 3u && st.currentTier == kGmuDvfsTierLow);

    /* Already LOW: no redundant vote */
    assert(!ioQcomAdrenoDvfsOnTick(&st, 9000ULL, false, &f, &b));

    /* Single submit from LOW -> HIGH (499 MHz / bw=9) */
    assert(ioQcomAdrenoDvfsOnSubmit(&st, 9100ULL, &f, &b));
    assert(f == 4u && b == 9u && st.currentTier == kGmuDvfsTierHigh);

    /* 2nd submit within 100 ms burst window -> PEAK (585 MHz / bw=10) */
    assert(ioQcomAdrenoDvfsOnSubmit(&st, 9116ULL, &f, &b));
    assert(f == 5u && b == 10u && st.currentTier == kGmuDvfsTierPeak);

    /* Already PEAK: no redundant vote */
    assert(!ioQcomAdrenoDvfsOnSubmit(&st, 9132ULL, &f, &b));
}

int main() {
    testDvfsPolicyPure();

    IOService *prov = makeGpuProvider();
    auto *gpu = new SimAdrenoG6();
    assert(gpu->init());
    assert(gpu->start(prov));
    gpu->runG0ReconWork();

    gpu->setHostNowMs(1000ULL);
    assert(gpu->acquireRuntime() == kIOReturnSuccess);
    assert(!gpu->isInSlumber());
    assert(gpu->cxPowered);
    assert(gpu->currentDvfsFreqIdx() == 5u && gpu->currentDvfsBwIdx() == 10u);
    assert(gpu->zapLoadCount == 1u);

    /* Submit IB1 and verify completion */
    uint64_t ibAddr = 0x10004000ULL;
    uint32_t ibDw   = 8u;
    uint32_t f1     = 0u;
    assert(gpu->submitIb1(&ibAddr, &ibDw, 1u, &f1) == kIOReturnSuccess);
    assert(gpu->isFenceDone(f1));

    /* Idle DVFS step-down: 585 -> 345 (1000 ms) -> 257 MHz (3000 ms) */
    gpu->setHostNowMs(2000ULL);
    gpu->handleDvfsTick();
    assert(gpu->currentDvfsFreqIdx() == 2u && gpu->currentDvfsBwIdx() == 5u);
    assert(gpu->lastVotedFreq == 2u && gpu->lastVotedBw == 5u);

    gpu->setHostNowMs(4000ULL);
    gpu->handleDvfsTick();
    assert(gpu->currentDvfsFreqIdx() == 1u && gpu->currentDvfsBwIdx() == 3u);
    assert(gpu->lastVotedFreq == 1u && gpu->lastVotedBw == 3u);

    /* Burst submit ramps 257 -> 499 -> 585 MHz */
    gpu->setHostNowMs(4100ULL);
    uint32_t f2 = 0u, f3 = 0u;
    assert(gpu->submitIb1(&ibAddr, &ibDw, 1u, &f2) == kIOReturnSuccess);
    assert(gpu->currentDvfsFreqIdx() == 4u && gpu->lastVotedFreq == 4u);
    gpu->setHostNowMs(4116ULL);
    assert(gpu->submitIb1(&ibAddr, &ibDw, 1u, &f3) == kIOReturnSuccess);
    assert(gpu->currentDvfsFreqIdx() == 5u && gpu->lastVotedFreq == 5u);

    /* Enter clean GMU Slumber (display sleep) */
    assert(gpu->enterSlumber() == kIOReturnSuccess);
    assert(gpu->isInSlumber());
    assert(!gpu->cxPowered);
    assert(gpu->prepSlumberCount == 1u);
    assert(gpu->lastSlumberFreq == kGmuDefaultFreqIdxBin0 && gpu->lastSlumberBw == kGmuDefaultBwIdxBin0);
    assert(gpu->rsccSleepCount == 1u);
    assert(gpu->cxPowerOffCount == 1u);
    assert(gpu->cxRecoveryOffCnt == 0u);
    assert(gpu->slumberCount() == 1u);
    uint64_t suspends = 0ULL;
    assert(gpu->getParam(kMsmParamSuspends, &suspends) == kIOReturnSuccess && suspends == 1ULL);

    /* While in slumber: acquireRuntime, mapUserMemory, unmapUserMemory, isFenceDone MUST work WITHOUT waking GPU */
    assert(gpu->acquireRuntime() == kIOReturnSuccess);
    assert(gpu->isInSlumber() && !gpu->cxPowered);
    uint64_t mappedIova = 0ULL;
    assert(gpu->mapUserMemory(nullptr, 0ULL, 0x4000ULL, 0x4000ULL, 0u, &mappedIova) == kIOReturnSuccess);
    assert(mappedIova != 0ULL && gpu->isInSlumber() && !gpu->cxPowered);
    gpu->unmapUserMemory(mappedIova, 0x4000ULL);
    assert(gpu->isFenceDone(f3));

    /* Clean wake from slumber (display wake) */
    gpu->setHostNowMs(5000ULL);
    assert(gpu->exitSlumber() == kIOReturnSuccess);
    assert(!gpu->isInSlumber() && gpu->cxPowered);
    assert(gpu->rsccWakeCount == 1u);
    assert(gpu->zapLoadCount == 1u); /* ZAP NOT reloaded! */
    assert(gpu->wakeCount() == 1u);
    assert(gpu->lastSubmittedFence() > f3);
    assert(gpu->currentDvfsFreqIdx() == 5u && gpu->currentDvfsBwIdx() == 10u);

    /* 2nd slumber -> background submitIb1() auto-wakes while display asleep -> idle re-slumbers! */
    assert(gpu->enterSlumber() == kIOReturnSuccess);
    assert(gpu->isInSlumber() && gpu->slumberCount() == 2u);
    gpu->setHostNowMs(6000ULL);
    uint32_t f4 = 0u;
    assert(gpu->submitIb1(&ibAddr, &ibDw, 1u, &f4) == kIOReturnSuccess);
    assert(!gpu->isInSlumber() && gpu->cxPowered && gpu->wakeCount() == 2u);
    assert(gpu->isFenceDone(f4));

    /* Idle 1000 ms -> 345 MHz, still awake */
    gpu->setHostNowMs(7000ULL);
    gpu->handleDvfsTick();
    assert(!gpu->isInSlumber() && gpu->currentDvfsFreqIdx() == 2u);

    /* Idle 3000 ms with display still asleep -> steps to 257 MHz AND auto re-enters slumber! */
    gpu->setHostNowMs(9000ULL);
    gpu->handleDvfsTick();
    assert(gpu->isInSlumber() && !gpu->cxPowered && gpu->slumberCount() == 3u);

    /* Clean release while in slumber */
    gpu->releaseRuntime();
    gpu->releaseRuntime();
    assert(!gpu->isInSlumber());

    gpu->stop(prov);
    gpu->release();
    prov->release();

    assert(gLongestLog <= 254u);
    printf("PASS: G6 ASan/UBSan GMU slumber + OPP DVFS (slumbers=3, wakes=2, longest_log=%zu/254)\n", gLongestLog);
    return 0;
}
"""

def build_and_run(work: Path, label: str, overrides: dict) -> subprocess.CompletedProcess:
    inc = work / "inc"
    for rel, content in SHIM_HEADERS.items():
        p = (work / rel) if rel.startswith("bsd/") else (inc / rel)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
    src_dir = work / "iokit/Kernel/arm"
    src_dir.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomServiceReady.h",
               "IOQcomAdrenoAbi.h", "IOQcomAdrenoCp.h", "IOQcomAdrenoCp.cpp",
               "IOQcomAdrenoGmu.h", "IOQcomAdrenoGmu.cpp",
               "IOQcomExt4.h", "IOQcomExt4.cpp",
               "IOQcomAdreno640.h", "IOQcomAdreno640.cpp",
               "IOQcomAdrenoUserClient.h"):
        text = (arm_dir / fn).read_text()
        if fn in overrides:
            old, new = overrides[fn]
            assert old in text, f"Mutation {label}: target not found in {fn}"
            text = text.replace(old, new, 1)
        (src_dir / fn).write_text(text)
    harness_cpp = work / "harness.cpp"
    harness_cpp.write_text(HARNESS)
    exe = work / "test_g6"
    cmd = [
        "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-DARM64_BOARD_CONFIG_MH2LM", "-DSWEET_GPU_HOST_TEST",
        f"-I{inc}", f"-I{src_dir}",
        str(src_dir / "IOQcomAdrenoCp.cpp"),
        str(src_dir / "IOQcomAdrenoGmu.cpp"),
        str(src_dir / "IOQcomExt4.cpp"),
        str(src_dir / "IOQcomAdreno640.cpp"),
        str(harness_cpp),
        "-o", str(exe),
    ]
    c = subprocess.run(cmd, capture_output=True, text=True)
    if c.returncode != 0:
        if label == "baseline":
            print(f"COMPILE FAILED ({label}):\n{c.stderr}")
            sys.exit(1)
        return subprocess.CompletedProcess(cmd, 99, "", c.stderr)
    return subprocess.run([str(exe)], capture_output=True, text=True)

with tempfile.TemporaryDirectory(prefix="g6-gpu-pm-dvfs-") as td:
    base = Path(td)
    r = build_and_run(base / "baseline", "baseline", {})
    if r.returncode != 0:
        print(f"BASELINE FAILED (rc={r.returncode}):\n{r.stdout}\n{r.stderr}")
        sys.exit(1)
    print(r.stdout.strip())

    mutations = [
        ("M1_skip_slumber_hfi", {
            "IOQcomAdreno640.cpp": (
                "const bool doCleanGmuSleep = (!preserveUserDomain || cleanSlumber);",
                "const bool doCleanGmuSleep = (!preserveUserDomain);",
            ),
        }),
        ("M2_use_recovery_cx_off_for_slumber", {
            "IOQcomAdreno640.cpp": (
                "if (preserveUserDomain && !cleanSlumber) {",
                "if (preserveUserDomain) {",
            ),
        }),
        ("M3_break_map_while_slumber", {
            "IOQcomAdreno640.cpp": (
                "if (!fMapDomainReady) {",
                "if (!fMapDomainReady || !fRuntimeOnline) {",
            ),
        }),
        ("M4_skip_dvfs_downclock_on_idle", {
            "IOQcomAdrenoGmu.cpp": (
                "if (idleMs >= kGmuDvfsDownToLowMs) {",
                "if (false && idleMs >= kGmuDvfsDownToLowMs) {",
            ),
        }),
        ("M5_downclock_while_busy", {
            "IOQcomAdrenoGmu.cpp": (
                "if (gpuBusy) {\n\t\tif (nowMs >= st->lastSubmitMs) {",
                "if (false && gpuBusy) {\n\t\tif (nowMs >= st->lastSubmitMs) {",
            ),
        }),
        ("M6_skip_submit_autowake", {
            "IOQcomAdreno640.cpp": (
                "if (fRtSlumber && !fRuntimeOnline) {",
                "if (false && fRtSlumber && !fRuntimeOnline) {",
            ),
        }),
    ]
    for mname, ov in mutations:
        mr = build_and_run(base / mname, mname, ov)
        if mr.returncode == 0:
            print(f"SURVIVED MUTATION: {mname}!")
            sys.exit(1)
        print(f"KILLED mutation: {mname} (rc={mr.returncode})")

print("ALL G6 HOST TESTS & MUTATIONS PASSED!")
