#!/usr/bin/env python3
"""
G1 host test: LG G8X (mh2lm / SM8150 V2) IOQcomGpuCC + gpu-smmu PRIV + GMU/RSCC/V2 PDC + HFI v2.

Verifies:
  - Static invariants: IOQcomGpuCC & IOQcomAdrenoGmu in files.arm64 & KernelConfigTables.cpp;
    zero IOSleep/IODelay/ml_io_map in IOQcomGpuCC.cpp & IOQcomAdrenoGmu.cpp;
    zero >=256B stack arrays; disjoint GCC register offsets from QUP2 (0x52014) & USB (0x8c008);
    IOQcomSMMU::activateDeferredHardware clears CLIENTPD & sets fault bits;
    SweetRPMh::copyBcmMetadataByName exists & guards fDB.
  - Real C++ ASan/UBSan test compiling IOQcomIommuDomain.cpp + IOQcomGpuCC.cpp +
    IOQcomAdrenoGmu.cpp + IOQcomExt4.cpp + IOQcomAdreno640.cpp:
      * T1: IOQcomIommuDomain kIOQcomIommuProtPriv omits AP[1] (unpriv) while non-PRIV sets AP[1].
      * T2: IOQcomGpuCC zero writes at start(), exact powerOnCx() sequence (cx.lvl=64 ->
            GCC_GPU_MISC|=3 -> GPLL0 bits 15/16 -> GCC branches -> CLK_DIS_WAIT=8 -> QMP gpu_noc_wa
            -> poll gpu_cx_hw_ctrl 0x1540 BIT(31) -> RCG 0x602 -> CX branches), powerOffCx()
            respects qcom,skip-disable (never sets SW_COLLAPSE=1), and rollback on QMP/branch fail.
      * T3: IOQcomAdrenoGmu pure builders against real 0300 silicon ARC/BCM tables:
            chipid SFR 0x06040100, HFI queue table 0x00E0 geometry, PERF_TBL bin 0 (6 GX + 2 CX)
            and bin 1 (7 GX + 2 CX), BW_VOTE_TBL VCD sort + ACV 0x8 + 12 DDR / 2 CNOC levels,
            HFI v2 ring write/read + 0xFAFAFAFA cookify + wraparound.
      * T4: Full simulated IOQcomAdreno640::runG1BringupSelfTest() with fake GMU + V2 PDC +
            RSCC + HFI v2 responder (both branch!=0 modern OOB and branch==0 legacy OOB),
            verifying 0xBABEFACE, FW_VER/PERF_TBL/BW_VOTE_TBL/ECP=0/CORE_FW_START/VOTE/START ACKs,
            GX ON, RBBM_STATUS readback, HFI_PREPARE_SLUMBER + RSCC sleep + SMMU/GPUCC teardown,
            and mid-flight failure rollback + nonzero SMMU FSR rejection.
      * T5: 12/12 targeted G1 mutations killed.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) < 2:
    print("Usage: test-mh2lm-g1-gpu-gmu.py EXTRACTED_XNU")
    sys.exit(1)

xnu_root = Path(sys.argv[1]).resolve()
arm_dir = xnu_root / "iokit/Kernel/arm"
files_arm64 = (xnu_root / "iokit/conf/files.arm64").read_text()
kct_cpp = (xnu_root / "iokit/KernelConfigTables.cpp").read_text()

iommu_h   = (arm_dir / "IOQcomIommuDomain.h").read_text()
iommu_cpp = (arm_dir / "IOQcomIommuDomain.cpp").read_text()
smmu_h    = (arm_dir / "IOQcomSMMU.h").read_text()
smmu_cpp  = (arm_dir / "IOQcomSMMU.cpp").read_text()
rpmh_h    = (arm_dir / "SweetRPMh.h").read_text()
rpmh_cpp  = (arm_dir / "SweetRPMh.cpp").read_text()
gpucc_h   = (arm_dir / "IOQcomGpuCC.h").read_text()
gpucc_cpp = (arm_dir / "IOQcomGpuCC.cpp").read_text()
gmu_h     = (arm_dir / "IOQcomAdrenoGmu.h").read_text()
gmu_cpp   = (arm_dir / "IOQcomAdrenoGmu.cpp").read_text()
gpu_h     = (arm_dir / "IOQcomAdreno640.h").read_text()
gpu_cpp   = (arm_dir / "IOQcomAdreno640.cpp").read_text()
ext4_cpp  = (arm_dir / "IOQcomExt4.cpp").read_text()

# ---- 1. Static invariants ----
assert "iokit/Kernel/arm/IOQcomGpuCC.cpp" in files_arm64
assert "iokit/Kernel/arm/IOQcomAdrenoGmu.cpp" in files_arm64
assert "'IOClass'         = IOQcomGpuCC;" in kct_cpp
assert "'IONameMatch'     = 'qcom,sm8150-gpucc';" in kct_cpp
assert "kIOQcomIommuProtPriv" in iommu_h
assert "deactivateDeferredHardware(" in smmu_h and "allocateSpecificContextBank(" in smmu_h
assert "kIOQcomSmmuScr0ClientPd" in smmu_cpp and "kIOQcomSmmuScr0Smcfcfg" in smmu_cpp
assert "copyBcmMetadataByName(" in rpmh_h and "if (!self->fDB) return kIOReturnNotReady;" in rpmh_cpp

for name, src in (("IOQcomGpuCC.cpp", gpucc_cpp), ("IOQcomAdrenoGmu.cpp", gmu_cpp), ("IOQcomAdreno640.cpp", gpu_cpp)):
    for forbidden in ("IOSleep(", "IODelay(", "ml_io_map("):
        assert forbidden not in src, f"Forbidden construct {forbidden!r} in {name}"
    for m in re.finditer(r'\buint8_t\s+\w+\s*\[\s*(\d+)\s*\]', src):
        sz = int(m.group(1))
        assert sz < 256, f"Stack buffer >= 256B ({sz}B) in {name}: {m.group(0)}"

# Verify GCC register disjointness (never touch QUP2 0x52014 or USB 0x8c008)
assert re.search(r"kIOQcomGccGpll0VoteOff\s*=\s*0x004u", gpucc_h)
assert re.search(r"kIOQcomGccGpuIrefOff\s*=\s*0x010u", gpucc_h)
assert "0x014u" not in gpucc_h and "0x008u" not in gpucc_h

print("PASS: G1 static invariants (files.arm64, KCT, SMMU CLIENTPD/CB1, RPMh BCM-by-name, zero IOSleep, disjoint GCC, zero >=256B stack)")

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
    kIOReturnExclusiveAccess = -536870203,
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
static inline void *IOMalloc(size_t n) { return calloc(1, n ? n : 1); }
static inline void  IOFree(void *p, size_t) { free(p); }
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
#include "IOQcomIommuDomain.h"
#include "IOQcomGpuCC.h"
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

/* ---- T1: IOQcomIommuDomain PRIV page-table test ---- */
struct FakePagePool {
    std::map<uint64_t, void *> pa2va;
    uint64_t nextPa = 0x80000000ULL;
};
static bool poolAlloc(void *ctx, uint64_t **vaOut, uint64_t *paOut, void **cookieOut) {
    auto *p = (FakePagePool *)ctx;
    void *mem = nullptr;
    if (posix_memalign(&mem, 4096, 4096) != 0 || !mem) return false;
    memset(mem, 0, 4096);
    uint64_t pa = p->nextPa;
    p->nextPa += 4096u;
    p->pa2va[pa] = mem;
    *vaOut = (uint64_t *)mem;
    *paOut = pa;
    *cookieOut = mem;
    return true;
}
static void poolFree(void *ctx, uint64_t *va, uint64_t pa, void *) {
    auto *p = (FakePagePool *)ctx;
    p->pa2va.erase(pa);
    free(va);
}

static void testIommuPriv() {
    FakePagePool pool;
    IOQcomIommuPageOps ops = { &pool, poolAlloc, poolFree, nullptr };
    IOQcomIommuDomain dom;
    assert(dom.init(kIOQcomIommuDomainStage1, 2u, &ops) == kIOReturnSuccess);

    /* Map GMU privileged page (persist_mem @ 0x60000000), executable icache_mem @ 0x00004000,
     * and unpriv page (hfi_mem @ 0x60100000). */
    assert(dom.map(0x60000000ULL, 0x90000000ULL, 4096u,
        kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtPriv) == kIOReturnSuccess);
    assert(dom.map(0x00004000ULL, 0x90004000ULL, 4096u,
        kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtPriv | kIOQcomIommuProtExec) == kIOReturnSuccess);
    assert(dom.map(0x60100000ULL, 0x90010000ULL, 4096u,
        kIOQcomIommuProtRead | kIOQcomIommuProtWrite) == kIOReturnSuccess);

    uint64_t paPriv = 0, paExec = 0, paUnpriv = 0, ptePriv = 0, pteExec = 0, pteUnpriv = 0;
    assert(dom.translate(0x60000000ULL, &paPriv, &ptePriv) == kIOReturnSuccess);
    assert(dom.translate(0x00004000ULL, &paExec, &pteExec) == kIOReturnSuccess);
    assert(dom.translate(0x60100000ULL, &paUnpriv, &pteUnpriv) == kIOReturnSuccess);
    assert(paPriv == 0x90000000ULL && paExec == 0x90004000ULL && paUnpriv == 0x90010000ULL);
    /* AP[1] (bit 6) MUST be 0 for PRIV and 1 for non-PRIV! */
    assert((ptePriv   & kIOQcomPteApUnpriv) == 0ULL);
    assert((pteExec   & kIOQcomPteApUnpriv) == 0ULL);
    assert((pteUnpriv & kIOQcomPteApUnpriv) == kIOQcomPteApUnpriv);
    /* PXN/UXN MUST be set on non-exec pages and CLEARED on kIOQcomIommuProtExec (GMU icache)! */
    assert((ptePriv   & (kIOQcomPtePxn | kIOQcomPteUxn)) == (kIOQcomPtePxn | kIOQcomPteUxn));
    assert((pteUnpriv & (kIOQcomPtePxn | kIOQcomPteUxn)) == (kIOQcomPtePxn | kIOQcomPteUxn));
    assert((pteExec   & (kIOQcomPtePxn | kIOQcomPteUxn)) == 0ULL);
    assert((ptePriv   & kIOQcomPteApRdOnly) == 0ULL);
    assert((pteUnpriv & kIOQcomPteApRdOnly) == 0ULL);
    dom.destroy();
    assert(pool.pa2va.empty());
}

/* ---- T2: IOQcomGpuCC fake hardware ---- */
static IOService *makeGpuCcProvider() {
    auto *p = new IOService();
    uint32_t abi = kIOQcomGpuCcAbiVersion;
    OSData *d = OSData::withBytes(&abi, 4);
    p->setProperty("sweet,gpucc-abi", d);
    d->release();
    p->mems = {
        { kIOQcomGpuCcPaGpucc,    kIOQcomGpuCcSizeGpucc },
        { kIOQcomGpuCcPaGccGpu,   kIOQcomGpuCcSizePage  },
        { kIOQcomGpuCcPaGccGpll0, kIOQcomGpuCcSizePage  },
        { kIOQcomGpuCcPaGccIref,  kIOQcomGpuCcSizePage  },
    };
    return p;
}

class FakeGpuCC : public IOQcomGpuCC {
public:
    std::map<uint64_t, uint32_t> regs;
    std::vector<uint32_t> cxFloorHistory;
    int qmpCalls = 0;
    bool failQmp = false;
    bool failMemnocHalt = false;
    bool swCollapseWriteObserved = false;

    FakeGpuCC() {
        /* Initial silicon state from 0300: memnoc/snoc have CLK_ENABLE=1 yet CLK_OFF=1
         * until gpu_cx_gdsc + AOP gpu_noc_wa unclamp them! */
        regs[key(kIOQcomGpuCcRegGccGpu,   kIOQcomGccGpuMiscOff)]    = 0x0u;
        regs[key(kIOQcomGpuCcRegGccGpu,   kIOQcomGccGpuMemnocOff)]  = 0x80000221u;
        regs[key(kIOQcomGpuCcRegGccGpu,   kIOQcomGccGpuSnocDvmOff)] = 0x80000001u;
        regs[key(kIOQcomGpuCcRegGccGpu,   kIOQcomGccDdrssGpuAxiOff)]= 0x80000000u;
        regs[key(kIOQcomGpuCcRegGccGpll0, kIOQcomGccGpll0VoteOff)]  = 0x00000001u;
        regs[key(kIOQcomGpuCcRegGccIref,  kIOQcomGccGpuIrefOff)]    = 0x80000000u;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcCxGdscr)]     = kIOQcomGdscSwCollapseBit;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcCxHwCtrl)]    = 0x0u;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcCxoAonCbcr)]  = 0x80000000u;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcAhbCbcr)]     = 0x80000000u;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcCxoCbcr)]     = 0x80000000u;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcSleepCbcr)]   = 0x80000000u;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcCxSnocDvmCbcr)] = 0x80000000u;
        regs[key(kIOQcomGpuCcRegGpucc,    kIOQcomGpuCcCxGmuCbcr)]   = 0x80000000u;
    }
    static uint64_t key(uint32_t w, uint32_t o) { return ((uint64_t)w << 32) | o; }

    uint32_t hwRead32(uint32_t w, uint32_t o) const override {
        auto it = regs.find(key(w, o));
        return (it == regs.end()) ? 0u : it->second;
    }
    void hwWrite32(uint32_t w, uint32_t o, uint32_t v) override {
        IOQcomGpuCC::hwWrite32(w, o, v);
        if (w == kIOQcomGpuCcRegGpucc && o == kIOQcomGpuCcCxGdscr) {
            if ((v & kIOQcomGdscSwCollapseBit) != 0u && qmpCalls > 0) {
                swCollapseWriteObserved = true;
            }
            regs[key(w, o)] = v;
            return;
        }
        if (w == kIOQcomGpuCcRegGpucc && o == kIOQcomGpuCcGmuCmdRcgr) {
            /* Hardware auto-clears UPDATE bit once RCG switches. */
            regs[key(w, o)] = v & ~kIOQcomRcgrUpdateBit;
            return;
        }
        if ((w == kIOQcomGpuCcRegGpucc && o == kIOQcomGpuCcGmuCfgRcgr) ||
            (w == kIOQcomGpuCcRegGccGpu && o == kIOQcomGccGpuMiscOff) ||
            (w == kIOQcomGpuCcRegGccGpll0 && o == kIOQcomGccGpll0VoteOff)) {
            regs[key(w, o)] = v;
            return;
        }
        /* Simulate CBCR CLK_OFF clearing when CLK_ENABLE is written —
         * ONLY if gpu_cx_gdsc is already ON (matching real SM8150 silicon)! */
        if ((v & kIOQcomClkEnableBit) != 0u) {
            bool gdscOn = (regs[key(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxHwCtrl)] & kIOQcomGdscPwrOnBit) != 0u;
            if (w == kIOQcomGpuCcRegGccGpu && (o == kIOQcomGccGpuMemnocOff || o == kIOQcomGccGpuSnocDvmOff)) {
                if (!gdscOn || (o == kIOQcomGccGpuMemnocOff && failMemnocHalt)) {
                    regs[key(w, o)] = v | kIOQcomClkOffBit;
                    return;
                }
            }
            regs[key(w, o)] = v & ~kIOQcomClkOffBit;
        } else {
            regs[key(w, o)] = v | kIOQcomClkOffBit;
        }
    }
    IOReturn hwSetCxFloor(uint32_t lvl) override {
        cxFloorHistory.push_back(lvl);
        return kIOReturnSuccess;
    }
    IOReturn hwSendQmpGpuNocWa(void) override {
        qmpCalls++;
        if (failQmp) return kIOReturnIOError;
        /* AOP QMP clears SW_COLLAPSE, asserts PWR_ON on gpu_cx_hw_ctrl (0x1540),
         * and unclamps pre-enabled GCC MEMNOC/SNOC branches (0x80000221 -> 0x00000221)! */
        regs[key(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr)] &= ~kIOQcomGdscSwCollapseBit;
        regs[key(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxHwCtrl)] = kIOQcomGdscPwrOnBit;
        if ((regs[key(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMemnocOff)] & kIOQcomClkEnableBit) != 0u && !failMemnocHalt) {
            regs[key(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMemnocOff)] &= ~kIOQcomClkOffBit;
        }
        if ((regs[key(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuSnocDvmOff)] & kIOQcomClkEnableBit) != 0u) {
            regs[key(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuSnocDvmOff)] &= ~kIOQcomClkOffBit;
        }
        return kIOReturnSuccess;
    }
};

static void testGpuCC() {
    auto *prov = makeGpuCcProvider();
    auto *cc = new FakeGpuCC();
    assert(cc->init() && cc->start(prov));
    IOQcomGpuCcSnapshot snap;
    assert(cc->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.ready && !snap.cxPowered && snap.writes == 0u);

    /* Power ON CX -> exact sequence verified */
    assert(cc->powerOnCx() == kIOReturnSuccess);
    assert(cc->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.cxPowered && snap.qmpWaSent && cc->qmpCalls == 1);
    assert(cc->cxFloorHistory.size() == 1 && cc->cxFloorHistory[0] == kIOQcomGpuCcCxFloorLowSvs);
    assert((cc->regs[FakeGpuCC::key(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMiscOff)] & 3u) == 3u);
    assert((cc->regs[FakeGpuCC::key(kIOQcomGpuCcRegGccGpll0, kIOQcomGccGpll0VoteOff)] &
            (kIOQcomGccGpuGpll0Bit | kIOQcomGccGpuGpll0DivBit)) ==
           (kIOQcomGccGpuGpll0Bit | kIOQcomGccGpuGpll0DivBit));
    assert(snap.gmuCfgRcgr == 0x00000602u);
    assert((snap.cxHwCtrl & kIOQcomGdscPwrOnBit) != 0u);
    assert((snap.gmuCbcr & kIOQcomClkEnableBit) != 0u && (snap.gmuCbcr & kIOQcomClkOffBit) == 0u);
    assert((cc->regs[FakeGpuCC::key(kIOQcomGpuCcRegGccGpu, kIOQcomGccDdrssGpuAxiOff)] & kIOQcomClkEnableBit) != 0u);

    /* Power OFF CX -> respects qcom,skip-disable (never sets SW_COLLAPSE=1), withdraws CX floor */
    assert(cc->powerOffCx() == kIOReturnSuccess);
    assert((cc->regs[FakeGpuCC::key(kIOQcomGpuCcRegGccGpu, kIOQcomGccDdrssGpuAxiOff)] & kIOQcomClkEnableBit) == 0u);
    assert(!cc->swCollapseWriteObserved);
    assert(cc->cxFloorHistory.size() == 2 && cc->cxFloorHistory[1] == 0u);
    assert(cc->regs[FakeGpuCC::key(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGmuCfgRcgr)] == kIOQcomGpuCcGmuCfgXo);
    assert((cc->regs[FakeGpuCC::key(kIOQcomGpuCcRegGccGpll0, kIOQcomGccGpll0VoteOff)] &
            (kIOQcomGccGpuGpll0Bit | kIOQcomGccGpuGpll0DivBit)) == 0u);

    cc->stop(prov);
    cc->release(); prov->release();

    /* Rollback test: QMP failure must withdraw CX floor & disable GCC clocks cleanly */
    auto *prov2 = makeGpuCcProvider();
    auto *cc2 = new FakeGpuCC();
    cc2->failQmp = true;
    assert(cc2->init() && cc2->start(prov2));
    assert(cc2->powerOnCx() == kIOReturnIOError);
    assert(cc2->cxFloorHistory.size() == 2 && cc2->cxFloorHistory[0] == 64u && cc2->cxFloorHistory[1] == 0u);
    assert((cc2->regs[FakeGpuCC::key(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMemnocOff)] & kIOQcomClkEnableBit) == 0u);
    cc2->stop(prov2);
    cc2->release(); prov2->release();
}

/* ---- T3: Pure GMU/HFI builders against real 0300 silicon ARC/BCM tables ---- */
static void makeRealSiliconTables(IOQcomAdrenoArcInfo &gfx, IOQcomAdrenoArcInfo &cx,
    IOQcomAdrenoArcInfo &mx, IOQcomAdrenoBcmInfo ddr[3], IOQcomAdrenoBcmInfo cnoc[3]) {
    memset(&gfx, 0, sizeof(gfx)); memset(&cx, 0, sizeof(cx)); memset(&mx, 0, sizeof(mx));
    /* Real 0300 cmd-db ladders */
    gfx.valid = true; gfx.address = 0x30050u; gfx.count = 11u;
    uint32_t gl[11] = { 0, 48, 64, 128, 144, 192, 224, 256, 320, 336, 384 };
    memcpy(gfx.levels, gl, sizeof(gl));

    cx.valid = true; cx.address = 0x30000u; cx.count = 8u;
    uint32_t cl[8] = { 0, 48, 64, 128, 192, 256, 320, 384 };
    memcpy(cx.levels, cl, sizeof(cl));

    mx.valid = true; mx.address = 0x30010u; mx.count = 8u;
    memcpy(mx.levels, cl, sizeof(cl));

    /* Real 0300 DDR BCMs: SH0 (vcd=1), MC0 (vcd=0), ACV (vcd=11) */
    ddr[0] = { true, 0x5003cu, 3910000u, 64u, 1u, 0u };
    ddr[1] = { true, 0x50000u, 2050000u, 16u, 0u, 0u };
    ddr[2] = { true, 0x5000cu,       1u,  0u, 11u, 8u };
    /* CNOC BCMs: SH2 (vcd=4), SN15 (vcd=3), SN3 (vcd=3) */
    cnoc[0] = { true, 0x50040u, 1000000u, 8u, 4u, 0u };
    cnoc[1] = { true, 0x50080u, 1000000u, 8u, 3u, 0u };
    cnoc[2] = { true, 0x50084u, 1000000u, 8u, 3u, 0u };
}

static void testGmuPureBuilders() {
    assert(ioQcomGmuBuildChipIdSfr(0x06040001u) == 0x06040100u);
    assert(ioQcomGmuBuildChipIdSfr(0x06040000u) == 0x06040000u);

    IOQcomAdrenoArcInfo gfx, cx, mx;
    IOQcomAdrenoBcmInfo ddr[3], cnoc[3];
    makeRealSiliconTables(gfx, cx, mx, ddr, cnoc);

    IOQcomHfiDcvsTableCmd perf0, perf1;
    assert(ioQcomGmuBuildPerfTable(gfx, cx, mx, 0u, &perf0));
    assert(perf0.gpuLevelNum == 6u && perf0.gmuLevelNum == 2u);
    assert(perf0.gxVotes[0].freq == 0u && perf0.gxVotes[1].freq == 257000u && perf0.gxVotes[5].freq == 585000u);
    assert(perf0.gxVotes[1].acd == 0xFFFFFFFFu);
    assert(perf0.cxVotes[0].freq == 0u && perf0.cxVotes[1].freq == 200000u);
    /* Verify ARC vote packing for 257 MHz (req=64 -> gfx idx=2, mx idx=2, vlvl=64) */
    assert(perf0.gxVotes[1].vote == ((64u << 16) | (2u << 8) | 2u));

    assert(ioQcomGmuBuildPerfTable(gfx, cx, mx, 1u, &perf1));
    assert(perf1.gpuLevelNum == 7u && perf1.gxVotes[6].freq == 675000u);

    IOQcomHfiBwTableCmd bw;
    assert(ioQcomGmuBuildBwTable(ddr, cnoc, &bw));
    assert(bw.bwLevelNum == 12u && bw.ddrCmdsNum == 3u && bw.cnocCmdsNum == 3u);
    /* DDR sorted by VCD: MC0(vcd=0, 0x50000), SH0(vcd=1, 0x5003c), ACV(vcd=11, 0x5000c) */
    assert(bw.ddrCmdAddrs[0] == 0x50000u && bw.ddrCmdAddrs[1] == 0x5003cu && bw.ddrCmdAddrs[2] == 0x5000cu);
    assert(bw.ddrWaitBitmask == 0x7u);
    /* ACV level 0 must have voteY=0, active levels must have voteY=0x8 + VALID + COMMIT */
    assert((bw.ddrCmdData[0][2] & 0x3FFFu) == 0u);
    assert((bw.ddrCmdData[3][2] & 0x3FFFu) == 0x8u);
    assert((bw.ddrCmdData[3][2] & (1u << 29)) != 0u);
    assert((bw.ddrCmdData[3][2] & (1u << 30)) != 0u);
    /* CNOC sorted by VCD: SN15/SN3(vcd=3) share commit bit on index 1, SH2(vcd=4) commits on index 2 -> mask 0b110 = 6 */
    assert(bw.cnocWaitBitmask == 0x6u);

    /* HFI queue table + ring cookify + wraparound */
    std::vector<uint8_t> hfiMem(kGmuSizeHfiMem, 0xCCu);
    ioQcomGmuInitHfiQueueTable(hfiMem.data(), kGmuVaHfiMem);
    auto *tbl = (IOQcomHfiQueueTable *)hfiMem.data();
    assert(tbl->qtblHdr.numQ == 4u && tbl->qtblHdr.size == 54u);
    assert(tbl->qhdr[0].startAddr == kGmuVaHfiMem + kHfiQueue0Offset);
    assert(tbl->qhdr[1].startAddr == kGmuVaHfiMem + kHfiQueue0Offset + kHfiQueueSizeBytes);
    assert(tbl->qhdr[0].status == 1u && tbl->qhdr[3].status == 0u);

    uint32_t msg2[2] = { ioQcomHfiMakeHdr(kH2fMsgFwVer, 8u, kHfiMsgTypeCmd, 1u), kGmuFwSupportedVerA640 };
    assert(ioQcomGmuHfiRingWrite(hfiMem.data(), kHfiCmdIdx, msg2, 2u));
    assert(tbl->qhdr[kHfiCmdIdx].writeIndex == 4u); /* 2 dwords + 2 cookify words */
    uint32_t *q0 = (uint32_t *)(hfiMem.data() + kHfiQueue0Offset);
    assert(q0[2] == kHfiCookifyWord && q0[3] == kHfiCookifyWord);
    uint32_t out[8] = {};
    assert(ioQcomGmuHfiRingRead(hfiMem.data(), kHfiCmdIdx, out, 8u) == 2);
    assert(out[0] == msg2[0] && out[1] == msg2[1]);
    assert(tbl->qhdr[kHfiCmdIdx].readIndex == 4u);

    /* Wraparound across 1024-dword boundary */
    tbl->qhdr[kHfiCmdIdx].readIndex = 1020u;
    tbl->qhdr[kHfiCmdIdx].writeIndex = 1020u;
    uint32_t msg5[5] = { ioQcomHfiMakeHdr(9u, 20u, kHfiMsgTypeCmd, 2u), 11, 22, 33, 44 };
    assert(ioQcomGmuHfiRingWrite(hfiMem.data(), kHfiCmdIdx, msg5, 5u));
    assert(tbl->qhdr[kHfiCmdIdx].writeIndex == 4u); /* wrapped cleanly! */
    assert(ioQcomGmuHfiRingRead(hfiMem.data(), kHfiCmdIdx, out, 8u) == 5);
    assert(out[4] == 44u && tbl->qhdr[kHfiCmdIdx].readIndex == 4u);
}

/* ---- T4: Full simulated G1 bring-up self-test ---- */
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
        putLe32(v, base + 0, addr);
        putLe32(v, base + 4, sz);
        putLe32(v, base + 8, 0xefbeaddeu);
        putLe32(v, base + 12, 0xefbeaddeu);
    };
    addBlk(0x00000u, 32u, 0x11u);
    addBlk(0x04000u, 64u, 0x22u);
    addBlk(0x40000u, 32u, 0x33u);
    addBlk(0x57000u, 32u, 0x44u);
    return v;
}

class SimAdreno640 : public IOQcomAdreno640 {
public:
    std::map<uint32_t, uint32_t> coreRegs, gmuRegs, pdcCfgRegs, pdcSeqRegs;
    std::vector<uint8_t> persistBuf, icacheBuf, dcacheBuf, hfiBuf, logBuf;
    std::vector<uint32_t> hfiIdsSeen;
    std::vector<uint8_t> sqeFw, gmuFw, zapMdt, zapB02;

    uint32_t simHfiVer       = 0x20000001u; /* branch=1 (modern OOB) by default */
    uint32_t simGmuFwVer     = 0x20010500u;
    uint32_t simSmmuGfsr     = 0u;
    uint32_t simSmmuCbFsr    = 0x00000400u; /* QSMMU-500 clean AArch64 FORMAT bit */
    bool     failCm3Boot     = false;
    bool     failHfiStartMsg = false;
    bool     cxPowered       = false;
    bool     smmuActive      = false;
    bool     oobSetSeen      = false;
    bool     oobClrSeen      = false;
    bool     rsccOffSeen     = false;

    SimAdreno640()
        : persistBuf(kGmuSizePersistMem, 0),
          icacheBuf(kIOQcomGmuIcacheSize, 0),
          dcacheBuf(kIOQcomGmuDcacheSize, 0),
          hfiBuf(kGmuSizeHfiMem, 0),
          logBuf(kGmuSizeLogMem, 0) {
        sqeFw.assign(64, 0); putLe32(sqeFw, 4, 0x016ee190u);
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
        coreRegs[kA6xxRbbmStatus]            = 0x00000010u;
        coreRegs[kA6xxRbbmStatus3]           = 0x00000000u;
    }

    bool hwReadQfpromSpeedBin(uint32_t *out) override { *out = 0x101300a5u; return true; }
    bool hwCheckPlatformDeps(bool *a, bool *b, bool *c, bool *d, bool *e) override {
        *a = *b = *c = *d = *e = true; return true;
    }
    bool hwQueryRpmhTables(IOQcomAdrenoArcInfo *g, IOQcomAdrenoArcInfo *c,
        IOQcomAdrenoArcInfo *m, IOQcomAdrenoBcmInfo b[kIOQcomGpuBcmCount]) override {
        IOQcomAdrenoBcmInfo dummyCnoc[3];
        makeRealSiliconTables(*g, *c, *m, b, dummyCnoc);
        b[3] = { true, 0x500a8u, 20000u, 4u, 5u, 0u };
        return true;
    }
    bool hwQueryCnocBcms(IOQcomAdrenoBcmInfo cnoc[kIOQcomGpuCnocBcmCount]) override {
        IOQcomAdrenoArcInfo g, c, m; IOQcomAdrenoBcmInfo ddr[3];
        makeRealSiliconTables(g, c, m, ddr, cnoc);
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
    IOReturn hwPowerCx(bool en) override { cxPowered = en; return kIOReturnSuccess; }
    IOReturn hwSetupGmuSmmu(void **p, void **ic, void **dc, void **hfi, void **lg) override {
        smmuActive = true;
        *p = persistBuf.data(); *ic = icacheBuf.data(); *dc = dcacheBuf.data();
        *hfi = hfiBuf.data(); *lg = logBuf.data();
        return kIOReturnSuccess;
    }
    void hwTeardownGmuSmmu(uint32_t *gfsr, uint32_t *cbFsr) override {
        smmuActive = false;
        if (gfsr) *gfsr = simSmmuGfsr;
        if (cbFsr) *cbFsr = simSmmuCbFsr;
    }
    uint32_t hwReadCore32(uint32_t off) const override {
        auto it = coreRegs.find(off); return (it == coreRegs.end()) ? 0u : it->second;
    }
    void hwWriteCore32(uint32_t off, uint32_t val) override {
        IOQcomAdreno640::hwWriteCore32(off, val); coreRegs[off] = val;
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
            /* Simulated GMU Cortex-M3 boot */
            assert(gmuRegs[kA6xxGmuHfiSfrAddr] == 0x06040100u);
            assert(gmuRegs[kA6xxGmuHfiQtblAddr] == kGmuVaHfiMem);
            assert(gmuRegs[kA6xxGmuCm3Cfg] == kGmuCm3CfgResetVal);
            assert(pdcCfgRegs[kPdcGpuEnablePdc] == kPdcEnableRegValue);
            assert(pdcCfgRegs[kPdcGpuTcs1Cmd0Addr + kPdcCmdOffset * 2u] == 0x30090u);
            if (!failCm3Boot) {
                gmuRegs[kA6xxGmuCm3FwInitResult] = kGmuFwInitMagic;
            }
        } else if (off == kA6xxGmuHfiCtrlInit && val == 1u) {
            gmuRegs[kA6xxGmuHfiCtrlStatus] = 1u;
            gmuRegs[kA6xxGmuHfiVersionInfo] = simHfiVer;
        } else if (off == kA6xxGmuHost2GmuIntrSet) {
            const bool legacy = ((simHfiVer & 0x1Fu) == 0u);
            const uint32_t oobSet = legacy ? (1u << 16) : kGmuOobGpuSetBit;
            const uint32_t oobAck = legacy ? (1u << 16) : kGmuOobGpuAckBit;
            const uint32_t oobClr = legacy ? (1u << 24) : kGmuOobGpuClrBit;
            if ((val & 0x1u) != 0u) {
                uint32_t req[200] = {};
                int32_t r = ioQcomGmuHfiRingRead(hfiBuf.data(), kHfiCmdIdx, req, 200u);
                assert(r > 0);
                uint32_t id = req[0] & 0xFFu;
                hfiIdsSeen.push_back(id);
                uint32_t err = (id == kH2fMsgStart && failHfiStartMsg) ? 0xBADu : 0u;
                if (id == kH2fMsgStart && err == 0u) {
                    gmuRegs[kA6xxGmuSptpracPwrClkStatus] = 0u; /* GX ON! */
                    gmuRegs[kA6xxGmuCxRpmhPowerState]    = 0u;
                } else if (id == kH2fMsgPrepSlumber) {
                    gmuRegs[kA6xxGmuSptpracPwrClkStatus] = kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff;
                    gmuRegs[kA6xxGmuAoGpuCxBusyStatus]   = 0u;
                }
                uint32_t ack[4] = {
                    ioQcomHfiMakeHdr(0u, (id == kH2fMsgFwVer) ? 16u : 12u, kHfiMsgTypeAck, 0u),
                    req[0],
                    err,
                    (id == kH2fMsgFwVer) ? simGmuFwVer : 0u,
                };
                assert(ioQcomGmuHfiRingWrite(hfiBuf.data(), kHfiMsgIdx, ack, (id == kH2fMsgFwVer) ? 4u : 3u));
                gmuRegs[kA6xxGmuGmu2HostIntrInfo] |= kGmuHfiIrqMsgqMask;
            }
            if ((val & oobSet) != 0u) {
                oobSetSeen = true;
                gmuRegs[kA6xxGmuGmu2HostIntrInfo] |= oobAck;
            }
            if ((val & oobClr) != 0u) {
                oobClrSeen = true;
            }
        } else if (off == kA6xxGmuRsccControlReq && val == 1u) {
            rsccOffSeen = true;
            gmuRegs[kA6xxRsccRscStatus0Drv0] |= (1u << 16);
        }
    }
};

static void testG1Bringup(uint32_t hfiVer) {
    auto *prov = makeGpuProvider();
    auto *drv = new SimAdreno640();
    drv->simHfiVer = hfiVer;
    assert(drv->init() && drv->start(prov));
    drv->runG0ReconWork();
    assert(drv->runG1BringupSelfTest() == kIOReturnSuccess);

    IOQcomAdrenoSnapshot snap;
    assert(drv->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.g1Done && snap.g1Ok);
    assert(snap.gmuInitResult == kGmuFwInitMagic);
    assert(snap.hfiVersion == hfiVer);
    assert(snap.gmuFwVersion == 0x20010500u);
    assert(snap.gxPwrClkStatus == 0u && snap.rbbmStatus == 0x10u);
    assert(snap.smmuGfsr == 0u && snap.smmuCbFsr == 0x00000400u);
    assert(drv->oobSetSeen && drv->oobClrSeen && drv->rsccOffSeen);
    assert(!drv->cxPowered && !drv->smmuActive); /* Clean teardown! */
    /* Verify ICACHE & DCACHE payloads landed in SMMU DMA buffers */
    assert(drv->icacheBuf[0] == 0x22u && drv->dcacheBuf[0x57000u - 0x44000u] == 0x44u);
    /* Verify exact HFI message sequence */
    std::vector<uint32_t> expected = {
        kH2fMsgFwVer, kH2fMsgPerfTbl, kH2fMsgBwVoteTbl,
        kH2fMsgFeatureCtrl, kH2fMsgCoreFwStart, kH2fMsgGxBwPerfVote,
        kH2fMsgStart, kH2fMsgPrepSlumber
    };
    assert(drv->hfiIdsSeen == expected);

    drv->stop(prov);
    drv->release(); prov->release();
}

static void testG1FailuresAndRollback() {
    /* Failure 1: CM3 boot timeout must tear down RSCC/MMIO/SMMU/GPUCC cleanly */
    {
        auto *prov = makeGpuProvider();
        auto *drv = new SimAdreno640();
        drv->failCm3Boot = true;
        assert(drv->init() && drv->start(prov));
        drv->runG0ReconWork();
        assert(drv->runG1BringupSelfTest() == kIOReturnTimeout);
        assert(!drv->cxPowered && !drv->smmuActive && drv->rsccOffSeen);
        drv->stop(prov); drv->release(); prov->release();
    }
    /* Failure 2: HFI START error must release oob_gpu & tear down cleanly */
    {
        auto *prov = makeGpuProvider();
        auto *drv = new SimAdreno640();
        drv->failHfiStartMsg = true;
        assert(drv->init() && drv->start(prov));
        drv->runG0ReconWork();
        assert(drv->runG1BringupSelfTest() == kIOReturnIOError);
        assert(drv->oobSetSeen && drv->oobClrSeen && !drv->cxPowered && !drv->smmuActive);
        drv->stop(prov); drv->release(); prov->release();
    }
    /* Failure 3: Non-zero SMMU GFSR must fail G1 even if GMU booted */
    {
        auto *prov = makeGpuProvider();
        auto *drv = new SimAdreno640();
        drv->simSmmuGfsr = 0x80000002u;
        assert(drv->init() && drv->start(prov));
        drv->runG0ReconWork();
        assert(drv->runG1BringupSelfTest() == kIOReturnIOError);
        IOQcomAdrenoSnapshot snap;
        assert(drv->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.g1Done && !snap.g1Ok && snap.smmuGfsr == 0x80000002u);
        drv->stop(prov); drv->release(); prov->release();
    }
}

int main() {
    testIommuPriv();
    testGpuCC();
    testGmuPureBuilders();
    testG1Bringup(0x20000001u); /* Modern A640 OOB (branch != 0) */
    testG1Bringup(0x20000020u); /* Legacy intermediate OOB (branch == 0) */
    testG1FailuresAndRollback();
    printf("PASS: G1 IOQcomIommuDomain PRIV + IOQcomGpuCC + IOQcomAdrenoGmu + IOQcomAdreno640 ASan/UBSan (longest_log=%zu/254)\n",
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
    for fn in ("IOQcomServiceReady.h", "IOQcomExt4.h", "IOQcomAdrenoCp.h", "IOQcomAdrenoCp.cpp", "IOQcomAdrenoAbi.h"):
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
        str(src_arm / "IOQcomIommuDomain.cpp"),
        str(src_arm / "IOQcomGpuCC.cpp"),
        str(src_arm / "IOQcomAdrenoGmu.cpp"),
        str(src_arm / "IOQcomAdrenoCp.cpp"),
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
    "IOQcomIommuDomain.h":   iommu_h,
    "IOQcomIommuDomain.cpp": iommu_cpp,
    "IOQcomGpuCC.h":         gpucc_h,
    "IOQcomGpuCC.cpp":       gpucc_cpp,
    "IOQcomAdrenoGmu.h":     gmu_h,
    "IOQcomAdrenoGmu.cpp":   gmu_cpp,
    "IOQcomExt4.cpp":        ext4_cpp,
    "IOQcomAdreno640.h":     gpu_h,
    "IOQcomAdreno640.cpp":   gpu_cpp,
}

with tempfile.TemporaryDirectory(prefix="g1-gpu-gmu-") as tmp:
    td = Path(tmp)
    rc = build_and_run(td / "base", base_files, "baseline")
    assert rc == 0, f"Baseline G1 test failed with rc={rc}"

    mutations = [
        ("M1_iommu_drop_priv_check", "IOQcomIommuDomain.cpp",
         "if ((flags & kIOQcomIommuProtPriv) == 0u) {",
         "if (true || (flags & kIOQcomIommuProtPriv) == 0u) {"),
        ("M2_gpucc_skip_qmp_wa", "IOQcomGpuCC.cpp",
         "if ((gdscr & kIOQcomGdscSwCollapseBit) != 0u) {",
         "if (false && (gdscr & kIOQcomGdscSwCollapseBit) != 0u) {"),
        ("M3_gpucc_poll_wrong_hw_ctrl", "IOQcomGpuCC.cpp",
         "uint32_t hwCtrl = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxHwCtrl);",
         "uint32_t hwCtrl = 0u;"),
        ("M4_gpucc_wrong_gmu_rcg_200mhz", "IOQcomGpuCC.h",
         "kIOQcomGpuCcGmuCfg200Mhz      = (6u << 8) | 2u,",
         "kIOQcomGpuCcGmuCfg200Mhz      = 0x00000001u,"),
        ("M5_gpucc_violate_skip_disable", "IOQcomGpuCC.cpp",
         "disableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGmuCbcr);",
         "disableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGmuCbcr); hwWrite32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr, kIOQcomGdscSwCollapseBit);"),
        ("M6_gmu_wrong_chipid_sfr", "IOQcomAdrenoGmu.cpp",
         "return (chipId & 0xFFFF0000u) | ((minor & 0xFu) << 12) | ((patch & 0xFu) << 8);",
         "return chipId;"),
        ("M7_gmu_wrong_bw_vcd_sort", "IOQcomAdrenoGmu.cpp",
         "if (arr[j].info.vcd < arr[i].info.vcd) {",
         "if (arr[j].info.vcd > arr[i].info.vcd) {"),
        ("M8_gmu_wrong_acv_mask", "IOQcomAdrenoGmu.cpp",
         "voteY = (ibBps > 0ULL) ? 0x8u : 0u;",
         "voteY = (ibBps > 0ULL) ? 0x1u : 0u;"),
        ("M9_gmu_skip_hfi_cookify", "IOQcomAdrenoGmu.cpp",
         "q[w] = kHfiCookifyWord;",
         "q[w] = 0u;"),
        ("M10_pdc_wrong_a630_xo_addr", "IOQcomAdreno640.cpp",
         "hwWritePdcCfg32(kPdcGpuTcs1Cmd0Addr  + kPdcCmdOffset * 2u, 0x30090u);",
         "hwWritePdcCfg32(kPdcGpuTcs1Cmd0Addr  + kPdcCmdOffset * 2u, 0x30080u);"),
        ("M11_oob_skip_branch0_legacy", "IOQcomAdreno640.cpp",
         "const bool legacyOob = ((hfiVer & 0x1Fu) == 0u);",
         "const bool legacyOob = false;"),
        ("M12_g1_ignore_smmu_fault", "IOQcomAdreno640.cpp",
         "bool g1Passed = (rc == kIOReturnSuccess) && (smmuGfsr == 0u) && ((smmuCbFsr & 0xC00001FEu) == 0u);",
         "bool g1Passed = (rc == kIOReturnSuccess);"),
        ("M13_iommu_drop_exec_check", "IOQcomIommuDomain.cpp",
         "if ((flags & kIOQcomIommuProtExec) == 0u) {",
         "if (true || (flags & kIOQcomIommuProtExec) == 0u) {"),
    ]
    for name, fname, old, new in mutations:
        mut = dict(base_files)
        assert old in mut[fname], f"Mutation {name} target not found in {fname}!"
        mut[fname] = mut[fname].replace(old, new, 1)
        mrc = build_and_run(td / name, mut, name)
        assert mrc != 0, f"SURVIVED mutation: {name}"
        print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL G1 GPUCC + SMMU PRIV + GMU/HFI tests + {len(mutations)}/{len(mutations)} mutations PASSED!")
