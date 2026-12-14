#!/usr/bin/env python3
"""
G2 host test: LG G8X (mh2lm / SM8150 V2) ZAP (PAS 13) + gfx3d_user CB0 + a630_sqe.fw +
PM4 Ringbuffer + GIC SPI 300 Hardware Interrupt Fence + 2D CP_BLIT + GMU-Aware Hang Recovery.

Verifies:
  - Static invariants: IOQcomAdrenoCp.cpp in files.arm64, zero IOSleep/IODelay/ml_io_map,
    zero >=256B stack arrays, powerOffGxForRecovery present in IOQcomGpuCC.
  - Real C++ ASan/UBSan test compiling IOQcomAdrenoCp.cpp + IOQcomAdrenoGmu.cpp +
    IOQcomExt4.cpp + IOQcomAdreno640.cpp:
      * T1: Pure PM4 header odd-parity encoding (PKT7/PKT4), 32-entry A640 CP_PROTECT table,
            12-entry 64-bit addr-mode table, and 8192-dword circular ring wraparound.
      * T2: Full simulated G1+G2 bring-up with a real PM4 Command Processor parser:
            - Verifies a630_sqe.fw 4-byte header skip, CP_RB_CNTL=0x0800020C, 32 CP_PROTECT regs,
              12 ADDR_MODE_CNTL regs, RBBM_INT_0_MASK=0x13D0E3C2, ZAP PAS 13 load before SQE start.
            - Parses and executes CP_ME_INIT, CP_SET_SECURE_MODE(0) (clears SECVID_TRUST_CNTL),
              CP_MEM_WRITE(0x600DC0DE), CP_EVENT_WRITE(CACHE_FLUSH_TS | IRQ -> SPI 300 ISR),
              CP_WHERE_AM_I, and full 64x64 BGRA8888 2D CP_BLIT solid fill (4096 pixels == 0x78123456).
            - Executes full GMU-aware Hang Recovery (CM3 reset + GBIF client/arb halt + SW_RESET +
              GX collapse -> fresh GMU cold boot -> fresh SQE + CP_ME_INIT + CP_SET_SECURE_MODE(0)
              without reloading ZAP -> CP_MEM_WRITE(0xCAFEBABE) -> Fence 3 via SPI 300 ISR).
            - Verifies strict teardown order: SPI 300 unregistered -> oob_gpu cleared -> RSCC sleep ->
              CB0 torn down BEFORE CB1 -> GPUCC cx-off.
      * T3: Negative/fault paths: ZAP auth failure, CB0 fault 0x80000402 rejected, corrupted 2D blit
            pixel rejected, hang-recovery GX-collapse failure rejected.
      * T4: 12/12 targeted G2 mutations killed.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) < 2:
    print("Usage: test-mh2lm-g2-cp-pm4.py EXTRACTED_XNU")
    sys.exit(1)

xnu_root = Path(sys.argv[1]).resolve()
arm_dir = xnu_root / "iokit/Kernel/arm"
files_arm64 = (xnu_root / "iokit/conf/files.arm64").read_text()

cp_h     = (arm_dir / "IOQcomAdrenoCp.h").read_text()
cp_cpp   = (arm_dir / "IOQcomAdrenoCp.cpp").read_text()
gmu_h    = (arm_dir / "IOQcomAdrenoGmu.h").read_text()
gmu_cpp  = (arm_dir / "IOQcomAdrenoGmu.cpp").read_text()
gpu_h    = (arm_dir / "IOQcomAdreno640.h").read_text()
gpu_cpp  = (arm_dir / "IOQcomAdreno640.cpp").read_text()
ext4_cpp = (arm_dir / "IOQcomExt4.cpp").read_text()
gpucc_h  = (arm_dir / "IOQcomGpuCC.h").read_text()

# ---- 1. Static invariants ----
assert "iokit/Kernel/arm/IOQcomAdrenoCp.cpp" in files_arm64
assert "powerOffGxForRecovery(" in gpucc_h
assert "powerOffCxForRecovery(" in gpucc_h
assert "kIOQcomIommuProtRead | kIOQcomIommuProtExec" in gpu_cpp, "SQE CB0 mapping MUST grant ProtExec!"
for name, src in (("IOQcomAdrenoCp.cpp", cp_cpp), ("IOQcomAdreno640.cpp", gpu_cpp)):
    for forbidden in ("IOSleep(", "IODelay(", "ml_io_map("):
        assert forbidden not in src, f"Forbidden construct {forbidden!r} in {name}"
    for m in re.finditer(r'\buint8_t\s+\w+\s*\[\s*(\d+)\s*\]', src):
        sz = int(m.group(1))
        assert sz < 256, f"Stack buffer >= 256B ({sz}B) in {name}: {m.group(0)}"

print("PASS: G2 static invariants (files.arm64, powerOffGxForRecovery, zero IOSleep/IODelay/ml_io_map, zero >=256B stack)")

SHIM_HEADERS = {
    "IOKit/IOReturn.h": """
#pragma once
#include <stdint.h>
typedef uintptr_t vm_offset_t;
typedef int32_t IOReturn;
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
    kIOReturnNoSpace      = -536870181,
    kIOReturnInvalid      = -536870209,
};
typedef uint32_t IOOptionBits;
""",
    "IOKit/IOLib.h": """
#pragma once
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "IOKit/IOReturn.h"
static inline void *IOMallocData(size_t n) { return calloc(1, n ? n : 1); }
static inline void  IOFreeData(void *p, size_t) { free(p); }
extern "C" void host_record_log(const char *fmt, ...);
#define IOLog(...) host_record_log(__VA_ARGS__)
""",
    "IOKit/IOLocks.h": """
#pragma once
#include <stdlib.h>
#include <assert.h>
#include <stdint.h>
struct HostLock { int held; };
typedef HostLock IOLock;
typedef HostLock IOSimpleLock;
typedef uint32_t IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return (IOLock *)calloc(1, sizeof(HostLock)); }
static inline void IOLockFree(IOLock *l) { if (l) { assert(l->held == 0); free(l); } }
static inline void IOLockLock(IOLock *l) { assert(l && l->held == 0); l->held = 1; }
static inline void IOLockUnlock(IOLock *l) { assert(l && l->held == 1); l->held = 0; }
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return (IOSimpleLock *)calloc(1, sizeof(HostLock)); }
static inline void IOSimpleLockFree(IOSimpleLock *l) { if (l) { assert(l->held == 0); free(l); } }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { assert(l && l->held == 0); l->held = 1; return 0u; }
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { assert(l && l->held == 1); l->held = 0; }
""",
    "kern/thread_call.h": """
#pragma once
#include <stdbool.h>
#include <stdlib.h>
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct HostThreadCall { thread_call_func_t fn; thread_call_param_t p0; bool pending; };
typedef HostThreadCall *thread_call_t;
static inline thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    auto *c = (HostThreadCall *)calloc(1, sizeof(HostThreadCall));
    if (c) { c->fn = fn; c->p0 = p0; }
    return c;
}
static inline bool thread_call_enter(thread_call_t c) { if (!c) return false; bool was = c->pending; c->pending = true; return was; }
static inline bool thread_call_cancel(thread_call_t c) { if (!c) return false; bool was = c->pending; c->pending = false; return was; }
static inline void thread_call_free(thread_call_t c) { free(c); }
""",
    "libkern/c++/OSObject.h": """
#pragma once
#include <stdint.h>
class OSObject {
public:
    mutable int fRefCount = 1;
    virtual ~OSObject() = default;
    virtual bool init() { return true; }
    virtual void retain() const { fRefCount++; }
    virtual void release() const { if (--fRefCount <= 0) delete this; }
    virtual void free() {}
};
#define OSDeclareDefaultStructors(cls) public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, sup)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
""",
    "libkern/c++/OSData.h": """
#pragma once
#include "libkern/c++/OSObject.h"
#include <vector>
#include <cstring>
class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;
    static OSData *withBytes(const void *p, unsigned len) {
        auto *d = new OSData();
        d->bytes.resize(len);
        if (len && p) memcpy(d->bytes.data(), p, len);
        return d;
    }
    unsigned getLength() const { return (unsigned)bytes.size(); }
    const void *getBytesNoCopy() const { return bytes.empty() ? nullptr : bytes.data(); }
};
""",
    "libkern/c++/OSDictionary.h": """
#pragma once
#include "libkern/c++/OSObject.h"
#include <map>
#include <string>
class OSDictionary : public OSObject {
public:
    std::map<std::string, OSObject *> map;
    ~OSDictionary() override { for (auto &kv : map) if (kv.second) kv.second->release(); }
    void setObject(const char *k, OSObject *v) {
        if (map[k]) map[k]->release();
        map[k] = v;
        if (v) v->retain();
    }
    OSObject *getObject(const char *k) const {
        auto it = map.find(k);
        return (it == map.end()) ? nullptr : it->second;
    }
};
""",
    "IOKit/IODeviceMemory.h": """
#pragma once
#include <stdint.h>
class IODeviceMemory {
public:
    uint64_t pa = 0, len = 0;
    uint64_t getPhysicalAddress() const { return pa; }
    uint64_t getLength() const { return len; }
};
""",
    "IOKit/IOService.h": """
#pragma once
#include "IOKit/IOReturn.h"
#include "IOKit/IODeviceMemory.h"
#include "libkern/c++/OSData.h"
#include "libkern/c++/OSDictionary.h"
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
    OSDictionary *props = new OSDictionary();
    std::vector<IODeviceMemory> mems;
    ~IOService() override { if (props) props->release(); }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    void free() override {}
    virtual void registerService(IOOptionBits = 0) {}
    OSObject *getProperty(const char *k) const { return props ? props->getObject(k) : nullptr; }
    void setProperty(const char *k, OSObject *v) { if (props) props->setObject(k, v); }
    unsigned getDeviceMemoryCount() const { return (unsigned)mems.size(); }
    IODeviceMemory *getDeviceMemoryWithIndex(unsigned i) {
        return (i < mems.size()) ? &mems[i] : nullptr;
    }
    static OSDictionary *serviceMatching(const char *) { return new OSDictionary(); }
    static IONotifier *addMatchingNotification(const OSSymbol *, OSDictionary *d,
        IOServiceMatchingNotificationHandler, void *, void *, int = 0) {
        if (d) d->release();
        return new IONotifier();
    }
    static IOService *waitForMatchingService(OSDictionary *d, uint64_t = 0) {
        if (d) d->release();
        return nullptr;
    }
};
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n",
    "pexpert/pexpert.h": """
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
static inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }
""",
    "bsd/dev/sweet_log_level.h": """
#pragma once
#define SWEET_LOG_ERROR(...) SWEET_LOG_SINK(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  SWEET_LOG_SINK(__VA_ARGS__)
#define SWEET_LOG_INFO(...)  SWEET_LOG_SINK(__VA_ARGS__)
""",
}

HARNESS = r"""
#include "IOQcomAdrenoCp.h"
#include "IOQcomAdrenoGmu.h"
#include "IOQcomAdreno640.h"
#include "IOQcomExt4.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <vector>
#include <map>
#include <string>

const OSSymbol *gIOFirstPublishNotification = nullptr;
static size_t gLongestLog = 0;

extern "C" void host_record_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n > 0);
    if ((size_t)n > gLongestLog) gLongestLog = (size_t)n;
    assert((size_t)n <= 254u);
}

static void putLe32(std::vector<uint8_t> &v, size_t off, uint32_t x) {
    v[off] = (uint8_t)(x & 0xffu); v[off + 1] = (uint8_t)((x >> 8) & 0xffu);
    v[off + 2] = (uint8_t)((x >> 16) & 0xffu); v[off + 3] = (uint8_t)((x >> 24) & 0xffu);
}

/* ---- T1: Pure PM4 codec & tables ---- */
static void testPm4Pure() {
    uint32_t protCnt = 0, addrCnt = 0;
    const uint32_t *prot = ioQcomA640ProtectedRegs(&protCnt);
    const uint32_t *addr = ioQcomA640AddrModeRegs(&addrCnt);
    assert(protCnt == 32u && addrCnt == 12u);
    assert(prot[0] == 0x13FC0000u && prot[31] == 0x80011C00u);
    assert(addr[0] == kA6xxCpAddrModeCntl && addr[11] == kA6xxRbbmSecvidTsbAddrModeCntl);

    /* Ring wraparound across 8192-dword boundary */
    std::vector<uint32_t> buf(kA640CpRbDwords, 0u);
    IOQcomPm4Ring ring;
    ring.init(buf.data(), kA640CpRbDwords);
    ring.wptr = kA640CpRbDwords - 2u;
    ring.emitMemWrite32(0x123456789ULL, 0xDEADBEEFu);
    assert(ring.wptr == 2u);
    assert(buf[kA640CpRbDwords - 2u] == 0x703D8003u);
    assert(buf[kA640CpRbDwords - 1u] == 0x23456789u);
    assert(buf[0] == 0x00000001u);
    assert(buf[1] == 0xDEADBEEFu);
}

/* ---- T2/T3: Full simulated G1+G2 with real PM4 CP interpreter ---- */
static IOService *makeGpuProvider() {
    auto *p = new IOService();
    auto setU32 = [&](const char *k, uint32_t v) {
        OSData *d = OSData::withBytes(&v, 4); p->setProperty(k, d); d->release();
    };
    auto setU64 = [&](const char *k, uint64_t v) {
        OSData *d = OSData::withBytes(&v, 8); p->setProperty(k, d); d->release();
    };
    setU32("sweet,gpu-abi", 1u);
    setU32("sweet,gpu-chip-id", kIOQcomGpuChipIdA640V2);
    setU32("sweet,gpu-gmem-size", kIOQcomGpuGmemSize);
    setU64("sweet,gpu-zap-base", kIOQcomGpuZapBase);
    setU64("sweet,gpu-zap-size", kIOQcomGpuZapSize);
    setU32("sweet,gpu-zap-pas-id", kIOQcomGpuZapPasId);
    setU32("sweet,gpu-qfprom-speedbin-off", kIOQcomGpuQfpromSpeedBinOff);
    setU32("sweet,gpu-smmu-sid-user", kIOQcomGpuSidUser);
    setU32("sweet,gpu-smmu-mask-user", kIOQcomGpuMaskUser);
    setU32("sweet,gpu-smmu-sid-gmu", kIOQcomGpuSidGmuKernel);
    setU32("sweet,gpu-smmu-mask-gmu", kIOQcomGpuMaskGmuKernel);
    uint32_t irqs[9] = { 332, 0, 4, 336, 0, 4, 337, 0, 4 };
    OSData *id = OSData::withBytes(irqs, sizeof(irqs)); p->setProperty("interrupts", id); id->release();
    p->mems = {
        { kIOQcomGpuCoreBase,       kIOQcomGpuCoreSize },
        { kIOQcomGpuCxDbgcBase,     kIOQcomGpuCxDbgcSize },
        { kIOQcomGpuGmuBase,        kIOQcomGpuGmuSize },
        { kIOQcomGpuPdcCfgBaseV2,   kIOQcomGpuPdcCfgSize },
        { kIOQcomGpuPdcSeqBaseV2,   kIOQcomGpuPdcSeqSize },
        { kIOQcomGpuQfpromPageBase, kIOQcomGpuQfpromPageSize },
    };
    return p;
}

static std::vector<uint8_t> makeSyntheticGmuFw() {
    std::vector<uint8_t> v;
    auto addBlk = [&](uint32_t addr, uint32_t sz, uint8_t pat) {
        size_t base = v.size();
        v.resize(base + 16 + sz, pat);
        putLe32(v, base + 0, addr); putLe32(v, base + 4, sz);
        putLe32(v, base + 8, 0xefbeaddeu); putLe32(v, base + 12, 0xefbeaddeu);
    };
    addBlk(0x00000u, 32u, 0x11u);
    addBlk(0x04000u, 64u, 0x22u);
    addBlk(0x40000u, 32u, 0x33u);
    addBlk(0x57000u, 32u, 0x44u);
    return v;
}

class SimAdrenoG2 : public IOQcomAdreno640 {
public:
    std::map<uint32_t, uint32_t> coreRegs, gmuRegs, pdcCfgRegs, pdcSeqRegs, cp2dRegs;
    std::vector<uint8_t> persistBuf, icacheBuf, dcacheBuf, hfiBuf, logBuf;
    std::vector<uint8_t> sqeBuf, ringBuf, scratchBuf, blitBuf;
    std::vector<uint8_t> sqeFw, gmuFw, zapMdt, zapB02;
    std::vector<std::string> teardownOrder;

    uint32_t cpRptr           = 0u;
    uint32_t zapLoadCalls     = 0u;
    uint32_t gmuBootCount     = 0u;
    uint32_t gxRecoveryCalls  = 0u;
    uint32_t cxCollapseCalls  = 0u;
    bool     cxNeedsCollapse  = false;
    uint32_t simUserCbFsr     = 0x00000400u; /* Clean QSMMU-500 FORMAT bit */
    bool     failZapAuth      = false;
    bool     corruptBlitPixel = false;
    bool     failGxRecovery   = false;
    bool     cxPowered        = false;
    bool     gmuSmmuActive    = false;
    bool     userSmmuActive   = false;

    SimAdrenoG2()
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
        putLe32(sqeFw, 0, 0u);          /* 4B header that MUST be stripped! */
        putLe32(sqeFw, 4, 0x016ee190u); /* First real SQE instruction dword */
        putLe32(sqeFw, 8, 0x1001f0bu);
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
        coreRegs[kA6xxRbbmSecvidTrustCntl]   = 1u; /* GPU starts in secure mode! */
    }

    bool hwReadQfpromSpeedBin(uint32_t *out) override { *out = 0x101300a5u; return true; }
    bool hwCheckPlatformDeps(bool *a, bool *b, bool *c, bool *d, bool *e) override {
        *a = *b = *c = *d = *e = true; return true;
    }
    bool hwQueryRpmhTables(IOQcomAdrenoArcInfo *g, IOQcomAdrenoArcInfo *c,
        IOQcomAdrenoArcInfo *m, IOQcomAdrenoBcmInfo b[kIOQcomGpuBcmCount]) override {
        memset(g, 0, sizeof(*g)); memset(c, 0, sizeof(*c)); memset(m, 0, sizeof(*m));
        g->valid = true; g->address = 0x30050u; g->count = 11u;
        uint32_t gl[11] = { 0, 48, 64, 128, 144, 192, 224, 256, 320, 336, 384 };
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
        if (!en) teardownOrder.push_back("cx-off");
        return kIOReturnSuccess;
    }
    IOReturn hwSetupGmuSmmu(void **p, void **ic, void **dc, void **hfi, void **lg) override {
        gmuSmmuActive = true;
        *p = persistBuf.data(); *ic = icacheBuf.data(); *dc = dcacheBuf.data();
        *hfi = hfiBuf.data(); *lg = logBuf.data();
        return kIOReturnSuccess;
    }
    void hwTeardownGmuSmmu(uint32_t *gfsr, uint32_t *cbFsr) override {
        /* CB0 MUST be torn down BEFORE CB1/deactivateDeferredHardware! */
        assert(!userSmmuActive);
        gmuSmmuActive = false;
        teardownOrder.push_back("cb1-off");
        if (gfsr) *gfsr = 0u;
        if (cbFsr) *cbFsr = 0x00000400u;
    }
    IOReturn hwSetupUserSmmu(void **sqe, void **ring, void **scr, void **blit) override {
        assert(gmuSmmuActive);
        userSmmuActive = true;
        *sqe = sqeBuf.data(); *ring = ringBuf.data(); *scr = scratchBuf.data(); *blit = blitBuf.data();
        return kIOReturnSuccess;
    }
    void hwTeardownUserSmmu(uint32_t *cbFsr) override {
        userSmmuActive = false;
        teardownOrder.push_back("cb0-off");
        if (cbFsr) *cbFsr = simUserCbFsr;
    }
    IOReturn hwLoadZapShader(const uint8_t *mdt, uint32_t mdtLen,
        const uint8_t *b02, uint32_t b02Len, uint32_t loadMemsz) override {
        if (fZapLoaded) return kIOReturnSuccess;
        assert(mdt && mdtLen > 0 && b02 && b02Len > 0 && loadMemsz <= fZapSize);
        zapLoadCalls++;
        if (failZapAuth) return kIOReturnIOError;
        fZapLoaded = true;
        return kIOReturnSuccess;
    }
    IOReturn hwPowerOffGxForRecovery(void) override {
        gxRecoveryCalls++;
        if (failGxRecovery) return kIOReturnTimeout;
        gmuRegs[kA6xxGmuSptpracPwrClkStatus] = kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff;
        coreRegs[kA6xxRbbmSecvidTrustCntl]   = 1u; /* Reset puts GPU back in secure mode! */
        cpRptr = 0u;
        cxNeedsCollapse = true; /* SM8150 silicon: CM3 won't reboot until CX GDSC collapses! */
        return kIOReturnSuccess;
    }
    IOReturn hwPowerOffCxForRecovery(void) override {
        assert(!userSmmuActive && !gmuSmmuActive);
        cxCollapseCalls++;
        cxPowered = false;
        cxNeedsCollapse = false;
        /* CX GDSC collapse resets GMU/RSCC domain while AOSS PDC stays enabled! */
        gmuRegs.clear();
        gmuRegs[kA6xxGmuSptpracPwrClkStatus] = kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff;
        teardownOrder.push_back("cx-collapse");
        return kIOReturnSuccess;
    }

    uint32_t *resolveGpuIova32(uint64_t iova) {
        if (iova >= kG2UserVaScratch && iova + 4u <= kG2UserVaScratch + kG2UserSizeScratch) {
            return (uint32_t *)(scratchBuf.data() + (iova - kG2UserVaScratch));
        }
        if (iova >= kG2UserVaBlitDst && iova + 4u <= kG2UserVaBlitDst + kG2UserSizeBlitDst) {
            return (uint32_t *)(blitBuf.data() + (iova - kG2UserVaBlitDst));
        }
        return nullptr;
    }

    /* Real PM4 packet interpreter triggered on CP_RB_WPTR write! */
    void executeCpRingTo(uint32_t targetWptr) {
        assert(coreRegs[kA6xxCpSqeCntl] == 1u);
        assert(coreRegs[kA6xxCpRbCntl] == 0x0800020Cu);
        assert(coreRegs[kA6xxCpProtectCntl] == kA640CpProtectCntlDefault);
        assert(coreRegs[kA6xxCpProtectRegBase + 0] == 0x13FC0000u);
        assert(coreRegs[kA6xxCpProtectRegBase + 31] == 0x80011C00u);
        assert(coreRegs[kA6xxRbbmInt0Mask] == kA6xxIntMaskDefault);
        /* Verify 4-byte SQE header was stripped! */
        uint32_t firstSqeWord = 0u;
        memcpy(&firstSqeWord, sqeBuf.data(), 4u);
        assert(firstSqeWord == 0x016ee190u);
        /* Verify all 12 64-bit address mode regs set to 1 */
        uint32_t ac = 0; const uint32_t *ar = ioQcomA640AddrModeRegs(&ac);
        for (uint32_t i = 0; i < ac; ++i) assert(coreRegs[ar[i]] == 1u);

        const uint32_t *rb = (const uint32_t *)ringBuf.data();
        auto fetch = [&]() -> uint32_t {
            uint32_t w = rb[cpRptr];
            cpRptr = (cpRptr + 1u) % kA640CpRbDwords;
            return w;
        };
        while (cpRptr != targetWptr) {
            uint32_t hdr = fetch();
            uint32_t type = hdr >> 28;
            if (type == 4u) {
                uint32_t cnt = hdr & 0x7Fu;
                uint32_t reg = (hdr >> 8) & 0x3FFFFu;
                assert(((hdr >> 7) & 1u) == ioQcomPm4OddParity(cnt));
                assert(((hdr >> 27) & 1u) == ioQcomPm4OddParity(reg));
                for (uint32_t i = 0; i < cnt; ++i) {
                    cp2dRegs[reg + i] = fetch();
                }
            } else if (type == 7u) {
                uint32_t cnt = hdr & 0x3FFFu;
                uint32_t op  = (hdr >> 16) & 0x7Fu;
                assert(((hdr >> 15) & 1u) == ioQcomPm4OddParity(cnt));
                assert(((hdr >> 23) & 1u) == ioQcomPm4OddParity(op));
                std::vector<uint32_t> args(cnt);
                for (uint32_t i = 0; i < cnt; ++i) args[i] = fetch();

                if (op == kPm4CpMeInit) {
                    assert(cnt == 8u && args[0] == 0x2Fu && args[1] == 3u && args[2] == 0x20000000u);
                } else if (op == kPm4CpSetSecureMode) {
                    assert(cnt == 1u);
                    if (args[0] == 0u) {
                        assert(fZapLoaded);
                        coreRegs[kA6xxRbbmSecvidTrustCntl] = 0u;
                    }
                } else if (op == kPm4CpMemWrite) {
                    assert(cnt >= 3u);
                    assert(coreRegs[kA6xxRbbmSecvidTrustCntl] == 0u);
                    uint64_t addr = (uint64_t)args[0] | ((uint64_t)args[1] << 32);
                    uint32_t *dst = resolveGpuIova32(addr);
                    assert(dst != nullptr);
                    *dst = args[2];
                } else if (op == kPm4CpBlit) {
                    assert(cnt == 1u && args[0] == kPm4BlitOpScale);
                    assert(cp2dRegs[kA6xxRbCcuCntl] == 0x10000004u);
                    assert(cp2dRegs[kA6xxRb2dBlitCntl] == 0x10F03080u);
                    assert(cp2dRegs[kA6xxGras2dBlitCntl] == 0x10F03080u);
                    uint32_t br = cp2dRegs[kA6xxGras2dDstBr];
                    uint32_t w  = (br & 0x3FFFu) + 1u;
                    uint32_t h  = ((br >> 16) & 0x3FFFu) + 1u;
                    uint64_t dstIova = (uint64_t)cp2dRegs[kA6xxRb2dDstLo] | ((uint64_t)cp2dRegs[kA6xxRb2dDstHi] << 32);
                    uint32_t pitch = cp2dRegs[kA6xxRb2dDstPitch] << 6;
                    uint8_t r = (uint8_t)cp2dRegs[kA6xxRb2dSrcSolidC0 + 0];
                    uint8_t g = (uint8_t)cp2dRegs[kA6xxRb2dSrcSolidC0 + 1];
                    uint8_t b = (uint8_t)cp2dRegs[kA6xxRb2dSrcSolidC0 + 2];
                    uint8_t a = (uint8_t)cp2dRegs[kA6xxRb2dSrcSolidC0 + 3];
                    uint32_t bgra = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
                    for (uint32_t y = 0; y < h; ++y) {
                        for (uint32_t x = 0; x < w; ++x) {
                            uint32_t *p = resolveGpuIova32(dstIova + y * pitch + x * 4u);
                            assert(p != nullptr);
                            *p = bgra;
                        }
                    }
                    if (corruptBlitPixel) {
                        uint32_t *p = resolveGpuIova32(dstIova + 128u);
                        *p = 0xDEADBEEFu;
                    }
                } else if (op == kPm4CpEventWrite) {
                    assert(cnt == 4u);
                    uint32_t ev = args[0] & 0x7FFFFFFFu;
                    bool wantIrq = (args[0] & kPm4EventIrqBit) != 0u;
                    uint64_t tsAddr = (uint64_t)args[1] | ((uint64_t)args[2] << 32);
                    uint32_t *tsDst = resolveGpuIova32(tsAddr);
                    assert(tsDst != nullptr);
                    *tsDst = args[3];
                    if (wantIrq && ev == kPm4EventCacheFlushTs) {
                        coreRegs[kA6xxRbbmInt0Status] |= kA6xxIntCpCacheFlushTs;
                        handleGpuPrimaryInterrupt();
                    }
                } else if (op == kPm4CpWhereAmI) {
                    assert(cnt == 2u);
                    uint64_t rAddr = (uint64_t)args[0] | ((uint64_t)args[1] << 32);
                    uint32_t *rDst = resolveGpuIova32(rAddr);
                    assert(rDst != nullptr);
                    *rDst = cpRptr;
                }
            } else {
                assert(false && "Unexpected PM4 packet type!");
            }
        }
        coreRegs[kA6xxCpRbRptr] = cpRptr;
    }

    uint32_t hwReadCore32(uint32_t off) const override {
        auto it = coreRegs.find(off); return (it == coreRegs.end()) ? 0u : it->second;
    }
    void hwWriteCore32(uint32_t off, uint32_t val) override {
        IOQcomAdreno640::hwWriteCore32(off, val);
        if (off == kA6xxRbbmIntClearCmd) {
            coreRegs[kA6xxRbbmInt0Status] &= ~val;
            return;
        }
        coreRegs[off] = val;
        if (off == kA6xxRbbmGbifHalt && (val & 1u)) coreRegs[kA6xxRbbmGbifHaltAck] = 1u;
        if (off == kA6xxGbifHalt) {
            if (val & 1u) coreRegs[kA6xxGbifHaltAck] |= 1u;
            if (val & 2u) coreRegs[kA6xxGbifHaltAck] |= 2u;
            if (val == 0u) coreRegs[kA6xxGbifHaltAck] = 0u;
        }
        if (off == kA6xxCpRbWptr) {
            executeCpRingTo(val);
        }
    }
    uint32_t hwReadPdcCfg32(uint32_t off) const override {
        auto it = pdcCfgRegs.find(off); return (it == pdcCfgRegs.end()) ? 0u : it->second;
    }
    void hwWritePdcCfg32(uint32_t off, uint32_t val) override {
        IOQcomAdreno640::hwWritePdcCfg32(off, val); pdcCfgRegs[off] = val;
    }
    void hwWritePdcSeq32(uint32_t off, uint32_t val) override {
        IOQcomAdreno640::hwWritePdcSeq32(off, val); pdcSeqRegs[off] = val;
    }
    uint32_t hwReadGmu32(uint32_t off) const override {
        auto it = gmuRegs.find(off); return (it == gmuRegs.end()) ? 0u : it->second;
    }
    void hwWriteGmu32(uint32_t off, uint32_t val) override {
        IOQcomAdreno640::hwWriteGmu32(off, val);
        if (off == kA6xxGmuGmu2HostIntrClr) {
            gmuRegs[kA6xxGmuGmu2HostIntrInfo] &= ~val;
            return;
        }
        gmuRegs[off] = val;
        if (off == kA6xxGmuCm3Sysreset && val == 0u) {
            /* SM8150 silicon: RSCC MUST be reprogrammed after CX collapse, and CM3 will NOT boot
             * after hang reset unless gpu_cx_gdsc was collapsed first! */
            if (!cxNeedsCollapse && gmuRegs[kA6xxRsccSeqMem0Drv0] == 0xA7A506A0u) {
                gmuBootCount++;
                gmuRegs[kA6xxGmuCm3FwInitResult] = kGmuFwInitMagic;
            }
        } else if (off == kA6xxGmuHfiCtrlInit && val == 1u) {
            gmuRegs[kA6xxGmuHfiCtrlStatus] = 1u;
            gmuRegs[kA6xxGmuHfiVersionInfo] = 0x20000001u;
        } else if (off == kA6xxGmuHost2GmuIntrSet) {
            if ((val & 0x1u) != 0u) {
                uint32_t req[200] = {};
                int32_t r = ioQcomGmuHfiRingRead(hfiBuf.data(), kHfiCmdIdx, req, 200u);
                assert(r > 0);
                uint32_t id = req[0] & 0xFFu;
                if (id == kH2fMsgStart) {
                    gmuRegs[kA6xxGmuSptpracPwrClkStatus] = 0u;
                    gmuRegs[kA6xxGmuCxRpmhPowerState]    = 0u;
                } else if (id == kH2fMsgPrepSlumber) {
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
        } else if (off == kA6xxGmuRsccControlReq && val == 1u) {
            gmuRegs[kA6xxRsccRscStatus0Drv0] |= (1u << 16);
        }
    }
};

static void testG2HappyPath() {
    auto *prov = makeGpuProvider();
    auto *drv = new SimAdrenoG2();
    assert(drv->init() && drv->start(prov));
    drv->runG0ReconWork();
    assert(drv->runG1BringupSelfTest(true) == kIOReturnSuccess);

    IOQcomAdrenoSnapshot snap;
    assert(drv->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.g1Done && snap.g1Ok);
    assert(snap.g2Done && snap.g2Ok);
    assert(snap.zapLoaded && drv->zapLoadCalls == 1u); /* Loaded ONCE, retained across recovery! */
    assert(snap.secvidTrustAfter == 0u);
    assert(snap.g2MemWriteReadback == kG2MemWriteMagic1);
    assert(snap.g2FenceReadback == 3u);
    assert(snap.g2IrqCount == 3u); /* Fence 1 + Fence 2 (2D blit) + Fence 3 (post-recovery)! */
    assert((snap.g2LastIrqStatus & kA6xxIntCpCacheFlushTs) != 0u);
    assert(snap.g2BlitPixelsOk == 4096u && snap.g2BlitFirstBad == 0u);
    assert(kG2BlitExpectedPixel == 0x78123456u);
    assert(snap.g2RecoverOk && snap.g2RecoverMagic == kG2MemWriteMagicRecover);
    assert(drv->gmuBootCount == 2u && drv->gxRecoveryCalls == 1u && drv->cxCollapseCalls == 1u);
    assert(snap.smmuUserCbFsr == 0x00000400u);
    assert(!drv->cxPowered && !drv->gmuSmmuActive && !drv->userSmmuActive);
    std::vector<std::string> wantOrder = { "cb0-off", "cb1-off", "cx-collapse", "cb0-off", "cb1-off", "cx-off" };
    assert(drv->teardownOrder == wantOrder);

    drv->stop(prov); drv->release(); prov->release();
}

static void testG2FailurePaths() {
    /* F1: ZAP auth failure -> clean teardown */
    {
        auto *prov = makeGpuProvider();
        auto *drv = new SimAdrenoG2();
        drv->failZapAuth = true;
        assert(drv->init() && drv->start(prov));
        drv->runG0ReconWork();
        assert(drv->runG1BringupSelfTest(true) == kIOReturnIOError);
        assert(!drv->cxPowered && !drv->gmuSmmuActive && !drv->userSmmuActive);
        drv->stop(prov); drv->release(); prov->release();
    }
    /* F2: Corrupted 2D blit pixel -> fails cleanly */
    {
        auto *prov = makeGpuProvider();
        auto *drv = new SimAdrenoG2();
        drv->corruptBlitPixel = true;
        assert(drv->init() && drv->start(prov));
        drv->runG0ReconWork();
        assert(drv->runG1BringupSelfTest(true) == kIOReturnIOError);
        IOQcomAdrenoSnapshot snap;
        assert(drv->copySnapshot(&snap) == kIOReturnSuccess);
        assert(!snap.g2Ok && snap.g2BlitPixelsOk == 4095u && snap.g2BlitFirstBad == 0xDEADBEEFu);
        drv->stop(prov); drv->release(); prov->release();
    }
    /* F3: CB0 translation fault 0x80000402 -> fails G2 even if ring finished */
    {
        auto *prov = makeGpuProvider();
        auto *drv = new SimAdrenoG2();
        drv->simUserCbFsr = 0x80000402u;
        assert(drv->init() && drv->start(prov));
        drv->runG0ReconWork();
        assert(drv->runG1BringupSelfTest(true) == kIOReturnIOError);
        IOQcomAdrenoSnapshot snap;
        assert(drv->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.g2Done && !snap.g2Ok && snap.smmuUserCbFsr == 0x80000402u);
        drv->stop(prov); drv->release(); prov->release();
    }
    /* F4: Hang recovery GX collapse timeout -> fails cleanly & still tears down */
    {
        auto *prov = makeGpuProvider();
        auto *drv = new SimAdrenoG2();
        drv->failGxRecovery = true;
        assert(drv->init() && drv->start(prov));
        drv->runG0ReconWork();
        assert(drv->runG1BringupSelfTest(true) == kIOReturnTimeout);
        assert(!drv->cxPowered && !drv->gmuSmmuActive && !drv->userSmmuActive);
        drv->stop(prov); drv->release(); prov->release();
    }
    /* F5: Sticky CP_HW_ERROR ISR auto-masks fatal bit (prevents IRQ storm) + non-GMEM IOVA check */
    {
        auto disjointGmem = [](uint64_t va, uint64_t sz) -> bool {
            uint64_t end = va + sz - 1ULL;
            return end < kA640UcheGmemBase || va > kA640UcheGmemMax;
        };
        assert(disjointGmem(kG2UserVaSqeFw,   kG2UserSizeSqeFw));
        assert(disjointGmem(kG2UserVaRing,    kG2UserSizeRing));
        assert(disjointGmem(kG2UserVaScratch, kG2UserSizeScratch));
        assert(disjointGmem(kG2UserVaBlitDst, kG2UserSizeBlitDst));

        auto *prov = makeGpuProvider();
        auto *drv = new SimAdrenoG2();
        assert(drv->init() && drv->start(prov));
        assert(drv->hwRegisterGpuIrq() == kIOReturnSuccess);
        drv->coreRegs[kA6xxRbbmInt0Mask]      = kA6xxIntMaskDefault;
        drv->coreRegs[kA6xxRbbmInt0Status]    = kA6xxIntCpHwError;
        drv->coreRegs[kA6xxCpInterruptStatus] = 0x00000004u;
        drv->coreRegs[kA6xxCpHwFault]         = 0x000000A5u;
        drv->handleGpuPrimaryInterrupt();
        assert((drv->coreRegs[kA6xxRbbmInt0Mask] & kA6xxIntCpHwError) == 0u);
        assert((drv->coreRegs[kA6xxRbbmInt0Mask] & kA6xxIntCpCacheFlushTs) != 0u);
        drv->hwUnregisterGpuIrq();
        drv->stop(prov); drv->release(); prov->release();
    }
}

int main() {
    testPm4Pure();
    testG2HappyPath();
    testG2FailurePaths();
    printf("PASS: G2 ZAP(PAS13) + CB0 + SQE + PM4 Ring + SPI300 Fence + 2D CP_BLIT + Hang Recovery ASan/UBSan (longest_log=%zu/254)\n",
           gLongestLog);
    return 0;
}
"""


def build_and_run(work_dir: Path, files_map: dict, label: str) -> int:
    inc = work_dir / "inc"
    for rel, content in SHIM_HEADERS.items():
        p = inc / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
    (work_dir / "bsd/dev").mkdir(parents=True, exist_ok=True)
    (work_dir / "bsd/dev/sweet_log_level.h").write_text(SHIM_HEADERS["bsd/dev/sweet_log_level.h"])
    src_arm = work_dir / "iokit/Kernel/arm"
    src_arm.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomServiceReady.h", "IOQcomExt4.h", "IOQcomAdrenoAbi.h"):
        (src_arm / fn).write_text((arm_dir / fn).read_text())
    for fn, content in files_map.items():
        (src_arm / fn).write_text(content)
    (work_dir / "harness.cpp").write_text(HARNESS)

    bin_path = work_dir / f"test_{label}"
    cmd = [
        "clang++", "-std=gnu++17", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror", "-Wimplicit-int-conversion",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-DARM64_BOARD_CONFIG_MH2LM=1",
        "-DSWEET_GPU_HOST_TEST=1",
        "-Wno-unused-function",
        "-I", str(src_arm),
        "-I", str(inc),
        str(src_arm / "IOQcomAdrenoCp.cpp"),
        str(src_arm / "IOQcomAdrenoGmu.cpp"),
        str(src_arm / "IOQcomExt4.cpp"),
        str(src_arm / "IOQcomAdreno640.cpp"),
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


base_files = {
    "IOQcomAdrenoCp.h":    cp_h,
    "IOQcomAdrenoCp.cpp":  cp_cpp,
    "IOQcomAdrenoGmu.h":   gmu_h,
    "IOQcomAdrenoGmu.cpp": gmu_cpp,
    "IOQcomExt4.cpp":      ext4_cpp,
    "IOQcomAdreno640.h":   gpu_h,
    "IOQcomAdreno640.cpp": gpu_cpp,
}

with tempfile.TemporaryDirectory(prefix="g2-cp-pm4-") as tmp:
    td = Path(tmp)
    rc = build_and_run(td / "base", base_files, "baseline")
    assert rc == 0, f"Baseline G2 test failed with rc={rc}"

    mutations = [
        ("M1_pm4_break_odd_parity", "IOQcomAdrenoCp.h",
         "return (0x9669u >> (x & 0xFu)) & 1u;",
         "return 0u;"),
        ("M2_cp_skip_sqe_4b_hdr_strip", "IOQcomAdreno640.cpp",
         "memcpy(sqeVa, sqeFwBuf + 4u, sqeFwLen - 4u);",
         "memcpy(sqeVa, sqeFwBuf, sqeFwLen);"),
        ("M3_cp_skip_set_secure_mode", "IOQcomAdreno640.cpp",
         "ring.emitSetSecureMode(false);",
         "/* mutated: stay in secure mode */"),
        ("M4_cp_wrong_rb_cntl", "IOQcomAdrenoCp.h",
         "kA640CpRbCntlDefault               = 0x0800020Cu,",
         "kA640CpRbCntlDefault               = 0x0000000Cu,"),
        ("M5_cp_skip_protect_table", "IOQcomAdreno640.cpp",
         "for (uint32_t i = 0u; i < protCnt; ++i) {",
         "for (uint32_t i = 0u; i < 0u; ++i) {"),
        ("M6_cp_skip_64bit_addr_mode", "IOQcomAdreno640.cpp",
         "for (uint32_t i = 0u; i < addrCnt; ++i) {",
         "for (uint32_t i = 0u; i < 0u; ++i) {"),
        ("M7_cp_event_drop_irq_bit", "IOQcomAdrenoCp.cpp",
         "emit((eventId & 0x7FFFFFFFu) | (irq ? kPm4EventIrqBit : 0u));",
         "emit(eventId & 0x7FFFFFFFu);"),
        ("M8_blit_wrong_solid_color_fmt", "IOQcomAdrenoCp.cpp",
         "const uint32_t blitCntl = 0x10F03080u;",
         "const uint32_t blitCntl = 0x10F03000u;"),
        ("M9_blit_wrong_expected_pixel", "IOQcomAdrenoCp.h",
         "kG2BlitExpectedPixel               = 0x78123456u,",
         "kG2BlitExpectedPixel               = 0x12345678u,"),
        ("M10_g2_ignore_cb0_fault", "IOQcomAdreno640.cpp",
         "bool g2Passed = runG2 && g1Passed && (g2Rc == kIOReturnSuccess) && ((smmuUserCbFsr & 0xC00001FEu) == 0u);",
         "bool g2Passed = runG2 && g1Passed && (g2Rc == kIOReturnSuccess);"),
        ("M11_g2_wrong_teardown_cb1_before_cb0", "IOQcomAdreno640.cpp",
         "\tif (userSmmuOn) {\n\t\tuint32_t finalCb0Fsr = 0u;\n\t\thwTeardownUserSmmu(&finalCb0Fsr);\n\t\tsmmuUserCbFsr = (smmuUserCbFsr & 0xC00001FEu) | finalCb0Fsr;\n\t\tuserSmmuOn = false;\n\t}\n\tif (smmuOn) {\n\t\tuint32_t finalGfsr = 0u, finalCb1Fsr = 0u;\n\t\thwTeardownGmuSmmu(&finalGfsr, &finalCb1Fsr);\n\t\tsmmuGfsr  |= finalGfsr;\n\t\tsmmuCbFsr  = (smmuCbFsr & 0xC00001FEu) | finalCb1Fsr;\n\t\tsmmuOn = false;\n\t}",
         "\tif (smmuOn) {\n\t\tuint32_t finalGfsr = 0u, finalCb1Fsr = 0u;\n\t\thwTeardownGmuSmmu(&finalGfsr, &finalCb1Fsr);\n\t\tsmmuGfsr  |= finalGfsr;\n\t\tsmmuCbFsr  = (smmuCbFsr & 0xC00001FEu) | finalCb1Fsr;\n\t\tsmmuOn = false;\n\t}\n\tif (userSmmuOn) {\n\t\tuint32_t finalCb0Fsr = 0u;\n\t\thwTeardownUserSmmu(&finalCb0Fsr);\n\t\tsmmuUserCbFsr = (smmuUserCbFsr & 0xC00001FEu) | finalCb0Fsr;\n\t\tuserSmmuOn = false;\n\t}"),
        ("M12_g2_skip_hang_recovery", "IOQcomAdreno640.cpp",
         "g2Rc = haltGbifAndResetCore();",
         "g2Rc = kIOReturnSuccess; /* mutated */"),
        ("M13_isr_no_sticky_mask", "IOQcomAdreno640.cpp",
         "hwWriteCore32(kA6xxRbbmInt0Mask, mask & ~fatal);",
         "/* mutated: leave sticky error unmasked */"),
        ("M14_sqe_iova_overlaps_gmem", "IOQcomAdrenoCp.h",
         "kG2UserVaSqeFw                     = 0x10000000u,",
         "kG2UserVaSqeFw                     = 0x00100000u,"),
        ("M15_g2_skip_cx_collapse", "IOQcomAdreno640.cpp",
         "g2Rc = hwPowerOffCxForRecovery();",
         "g2Rc = kIOReturnSuccess; /* mutated: skip CX GDSC collapse */"),
    ]
    for name, fname, old, new in mutations:
        mut = dict(base_files)
        assert old in mut[fname], f"Mutation {name} target not found in {fname}!"
        mut[fname] = mut[fname].replace(old, new, 1)
        mrc = build_and_run(td / name, mut, name)
        assert mrc != 0, f"SURVIVED mutation: {name}"
        print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL G2 ZAP/CB0/SQE/PM4/SPI300/2D-Blit/Recovery tests + {len(mutations)}/{len(mutations)} mutations PASSED!")
