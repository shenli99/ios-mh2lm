#!/usr/bin/env python3
"""
G3 host test: LG G8X (mh2lm / SM8150 V2) IOQcomAdreno640 refcounted runtime,
IOQcomGpuVaAllocator, IOQcomAdrenoUserClient (msm_drm + 0x7c/0x7d/0x7e ABI),
SweetSurface::drawn sync, HakiosGPU & IOAcceleratorES ("sgx") publication.

Verifies:
  - Static invariants: IOQcomAdrenoUserClient.cpp in files.arm64, zero IOSleep/IODelay/ml_io_map,
    zero >=256B stack arrays, ProtExec on user CB0 mappings, SweetSurface::drawn wired in SweetFramebuffer.
  - Real C++ ASan/UBSan test compiling IOQcomAdrenoCp.cpp + IOQcomAdrenoGmu.cpp +
    IOQcomExt4.cpp + IOQcomAdreno640.cpp + IOQcomAdrenoUserClient.cpp:
      * T1: IOQcomGpuVaAllocator alloc/free/3-way coalescing, overlap & double-free refusal.
      * T2: All 14 SM8150 A640 GET_PARAM IDs, SET_PARAM, VA_START/VA_SIZE refusal.
      * T3: GEM_NEW/INFO/CLOSE/MADVISE/CPU_FINI, rotating handles, 512 MiB per-client quota,
            clientMemoryForType (*options=0, seen=true).
      * T4: Async IB1 GEM_SUBMIT (0x46) -> real IOQcomAdreno640::submitIb1 (CP_INDIRECT_BUFFER_PFE),
            WAIT_FENCE (0x47), future fence refusal, SUBMITQUEUE_NEW/CLOSE/QUERY.
      * T5: 0x7c/0x7d Host Import RO cache-skip optimization & GPU_SUBMIT_BO_TRACK skip.
      * T6: 0x7e SweetSurface describe-only, import with 4-row+1-page tail-padding, per-client
            deduplication, SweetSurface::drawn fence attachment & seed cache re-clean.
      * T7: Deferred free (fLeft[64]), safe leak when GPU wedged, refcounted runtime slumber/wake
            (RSCC power-on BIT(1) on 2nd open), and hang recovery incrementing MSM_PARAM_FAULTS.
      * T8: 12/12 targeted G3 mutations killed.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) < 2:
    print("Usage: test-mh2lm-g3-userclient.py EXTRACTED_XNU")
    sys.exit(1)

xnu_root = Path(sys.argv[1]).resolve()
arm_dir = xnu_root / "iokit/Kernel/arm"
files_arm64 = (xnu_root / "iokit/conf/files.arm64").read_text()

abi_h    = (arm_dir / "IOQcomAdrenoAbi.h").read_text()
cp_h     = (arm_dir / "IOQcomAdrenoCp.h").read_text()
cp_cpp   = (arm_dir / "IOQcomAdrenoCp.cpp").read_text()
gmu_h    = (arm_dir / "IOQcomAdrenoGmu.h").read_text()
gmu_cpp  = (arm_dir / "IOQcomAdrenoGmu.cpp").read_text()
gpu_h    = (arm_dir / "IOQcomAdreno640.h").read_text()
gpu_cpp  = (arm_dir / "IOQcomAdreno640.cpp").read_text()
uc_h     = (arm_dir / "IOQcomAdrenoUserClient.h").read_text()
uc_cpp   = (arm_dir / "IOQcomAdrenoUserClient.cpp").read_text()
ext4_cpp = (arm_dir / "IOQcomExt4.cpp").read_text()
surf_h   = (arm_dir / "SweetSurface.h").read_text()
surf_cpp = (arm_dir / "SweetSurface.cpp").read_text()
fb_cpp   = (arm_dir / "SweetFramebuffer.cpp").read_text()

# ---- 1. Static invariants ----
assert "iokit/Kernel/arm/IOQcomAdrenoUserClient.cpp" in files_arm64
assert "sweet_surface_register_gpu_wait(" in surf_h and "waitDrawn(" in surf_h
assert "sweet_surface_register_gpu_wait(" in surf_cpp
assert "waitDrawn(" in fb_cpp
assert 'setName("HakiosGPU")' in uc_cpp
assert 'setName("sgx")' in uc_cpp
assert '"MetalPluginName"' in uc_cpp and '"MetalPluginClassName"' in uc_cpp
assert "kIOQcomIommuProtRead | kIOQcomIommuProtExec" in uc_cpp, "User GEM BOs MUST grant ProtExec for ir3 shaders!"

for name, src in (("IOQcomAdrenoUserClient.cpp", uc_cpp), ("IOQcomAdreno640.cpp", gpu_cpp)):
    for forbidden in ("IOSleep(", "IODelay(", "ml_io_map("):
        assert forbidden not in src, f"Forbidden construct {forbidden!r} in {name}"
    for m in re.finditer(r'\buint8_t\s+\w+\s*\[\s*(\d+)\s*\]', src):
        sz = int(m.group(1))
        assert sz < 256, f"Stack buffer >= 256B ({sz}B) in {name}: {m.group(0)}"

print("PASS: G3 static invariants (files.arm64, SweetSurface::drawn, HakiosGPU/IOAcceleratorES, ProtExec, zero IOSleep/IODelay/ml_io_map, zero >=256B stack)")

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
#define kIOUserClientClassKey "IOUserClientClass"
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
    auto *c = new thread_call{fn, p0}; return c;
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
#define OSTypeAlloc(cls) new cls()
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
    bool inactive = false;
    bool terminated = false;
    virtual ~IOService() { for (auto &kv : props) if (kv.second) kv.second->release(); }
    virtual bool init(OSDictionary *d = nullptr) { (void)d; return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, uint32_t) { return true; }
    virtual void stop(IOService *) {}
    virtual void registerService(uint32_t = 0) {}
    virtual bool attach(IOService *) { return true; }
    virtual bool terminate(uint32_t = 0) { inactive = true; terminated = true; return true; }
    bool isInactive() const { return inactive; }
    void setName(const char *n) { svcName = n ? n : ""; }
    void setProperty(const char *k, const char *v) { strProps[k] = v ? v : ""; }
    void setProp(const char *k, OSObject *v) {
        if (props.count(k) && props[k]) props[k]->release();
        props[k] = v;
    }
    OSObject *getProperty(const char *k) const {
        auto it = props.find(k); return it == props.end() ? nullptr : it->second;
    }
    bool propertyExists(const char *k) const { return props.count(k) > 0 || strProps.count(k) > 0; }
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
    "IOKit/IOUserClient.h": """
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
struct IOExternalMethodArguments {
    const void *structureInput;
    uint32_t    structureInputSize;
    void       *structureOutput;
    uint32_t    structureOutputSize;
};
struct IOExternalMethodDispatch {};
class IOUserClient : public IOService {
public:
    virtual bool initWithTask(task_t owningTask, void *securityID, UInt32 type) {
        (void)owningTask; (void)securityID; (void)type; return true;
    }
    virtual IOReturn clientClose(void) { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *,
        IOExternalMethodDispatch * = nullptr, OSObject * = nullptr, void * = nullptr) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) {
        return kIOReturnUnsupported;
    }
};
""",
    "pexpert/pexpert.h": """
#pragma once
#include <stdint.h>
#include <string.h>
extern uint32_t gBootArgSweetGpu;
extern bool     gBootArgSweetGpuPresent;
static inline bool PE_parse_boot_argn(const char *name, void *arg, int len) {
    if (strcmp(name, "sweetgpu") == 0 && gBootArgSweetGpuPresent && len == 4) {
        memcpy(arg, &gBootArgSweetGpu, 4);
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
#include "IOQcomAdrenoUserClient.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

size_t   gLongestLog = 0;
uint32_t gBootArgSweetGpu = 2u;
bool     gBootArgSweetGpuPresent = true;
const class OSSymbol *gIOFirstPublishNotification = nullptr;

enum : uint32_t {
    kIOQcomIommuProtRead  = (1u << 0),
    kIOQcomIommuProtWrite = (1u << 1),
    kIOQcomIommuProtExec  = (1u << 5),
};

static void putLe32(std::vector<uint8_t> &v, size_t off, uint32_t val) {
    v[off + 0] = (uint8_t)(val & 0xFFu);
    v[off + 1] = (uint8_t)((val >> 8) & 0xFFu);
    v[off + 2] = (uint8_t)((val >> 16) & 0xFFu);
    v[off + 3] = (uint8_t)((val >> 24) & 0xFFu);
}
static void putLe64(std::vector<uint8_t> &v, size_t off, uint64_t val) {
    putLe32(v, off, (uint32_t)(val & 0xFFFFFFFFULL));
    putLe32(v, off + 4, (uint32_t)(val >> 32));
}

static IOService *makeGpuProvider() {
    auto *prov = new IOService();
    auto addU32 = [&](const char *k, uint32_t v) {
        prov->setProp(k, OSData::withBytes(&v, 4));
    };
    auto addU64 = [&](const char *k, uint64_t v) {
        prov->setProp(k, OSData::withBytes(&v, 8));
    };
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

/* ---- Simulated Adreno 640 with real PM4 CP IB1 execution + RSCC sleep/wake + hang sim ---- */
class SimAdrenoG3 : public IOQcomAdreno640 {
public:
    std::map<uint32_t, uint32_t> coreRegs, gmuRegs, pdcCfgRegs, pdcSeqRegs;
    std::vector<uint8_t> persistBuf, icacheBuf, dcacheBuf, hfiBuf, logBuf;
    std::vector<uint8_t> sqeBuf, ringBuf, scratchBuf, blitBuf;
    std::vector<uint8_t> sqeFw, gmuFw, zapMdt, zapB02;

    uint32_t cpRptr           = 0u;
    uint32_t gmuBootCount     = 0u;
    uint32_t rsccSleepCount   = 0u;
    uint32_t rsccWakeCount    = 0u;
    uint32_t ib1ExecutedCount = 0u;
    uint64_t lastIb1Addr      = 0ULL;
    uint32_t lastIb1Dwords    = 0u;
    uint32_t mapCalls         = 0u;
    uint32_t unmapCalls       = 0u;
    uint64_t lastMappedSize   = 0ULL;
    uint32_t lastMappedFlags  = 0u;
    bool     holdFence        = false; /* Simulate in-flight / wedged GPU! */
    bool     cxNeedsCollapse  = false;
    bool     cxPowered        = false;

    SimAdrenoG3()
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
    IOReturn hwPowerCx(bool en) override { cxPowered = en; return kIOReturnSuccess; }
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
    IOReturn hwPowerOffGxForRecovery(void) override {
        gmuRegs[kA6xxGmuSptpracPwrClkStatus] = kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff;
        coreRegs[kA6xxRbbmSecvidTrustCntl]   = 1u;
        cpRptr = 0u;
        cxNeedsCollapse = true;
        return kIOReturnSuccess;
    }
    IOReturn hwPowerOffCxForRecovery(void) override {
        cxPowered = false;
        cxNeedsCollapse = false;
        gmuRegs.clear();
        gmuRegs[kA6xxGmuSptpracPwrClkStatus] = kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff;
        return kIOReturnSuccess;
    }
    IOReturn mapUserMemory(IOMemoryDescriptor *desc, uint64_t descOffset,
        uint64_t logicalSize, uint64_t mapSize, uint32_t iommuFlags, uint64_t *iovaOut) override {
        mapCalls++;
        lastMappedSize  = mapSize;
        lastMappedFlags = iommuFlags;
        return IOQcomAdreno640::mapUserMemory(desc, descOffset, logicalSize, mapSize, iommuFlags, iovaOut);
    }
    void unmapUserMemory(uint64_t iova, uint64_t mapSize) override {
        unmapCalls++;
        IOQcomAdreno640::unmapUserMemory(iova, mapSize);
    }

    uint32_t hwReadCore32(uint32_t off) const override {
        auto it = coreRegs.find(off); return it == coreRegs.end() ? 0u : it->second;
    }
    void hwWriteCore32(uint32_t off, uint32_t val) override {
        coreRegs[off] = val;
        if (off == kA6xxRbbmGbifHalt && val == 1u) coreRegs[kA6xxRbbmGbifHaltAck] = 1u;
        if (off == kA6xxGbifHalt) coreRegs[kA6xxGbifHaltAck] = val;
        if (off == kA6xxRbbmIntClearCmd) coreRegs[kA6xxRbbmInt0Status] &= ~val;
        if (off == kA6xxCpRbWptr) {
            if (!holdFence) executeCpRingTo(val);
        }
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
                assert(((hdr >> 15) & 1u) == ioQcomPm4OddParity(cnt));
                assert(((hdr >> 23) & 1u) == ioQcomPm4OddParity(op));
                std::vector<uint32_t> args(cnt);
                for (uint32_t i = 0; i < cnt; ++i) args[i] = fetch();
                if (op == kPm4CpSetSecureMode && cnt == 1u && args[0] == 0u) {
                    coreRegs[kA6xxRbbmSecvidTrustCntl] = 0u;
                } else if (op == kPm4CpIndirectBufferPfe) {
                    assert(cnt == 3u);
                    ib1ExecutedCount++;
                    lastIb1Addr   = (uint64_t)args[0] | ((uint64_t)args[1] << 32);
                    lastIb1Dwords = args[2];
                } else if (op == kPm4CpEventWrite) {
                    assert(cnt == 4u);
                    uint32_t ev = args[0] & 0x7FFFFFFFu;
                    bool wantIrq = (args[0] & kPm4EventIrqBit) != 0u;
                    uint64_t addr = (uint64_t)args[1] | ((uint64_t)args[2] << 32);
                    if (addr >= kG2UserVaScratch && addr + 4u <= kG2UserVaScratch + kG2UserSizeScratch) {
                        uint32_t *dst = (uint32_t *)(scratchBuf.data() + (addr - kG2UserVaScratch));
                        *dst = args[3];
                    }
                    if (wantIrq && ev == kPm4EventCacheFlushTs) {
                        coreRegs[kA6xxRbbmInt0Status] |= kA6xxIntCpCacheFlushTs;
                        handleGpuPrimaryInterrupt();
                    }
                } else if (op == kPm4CpWhereAmI) {
                    assert(cnt == 2u);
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
            if (!cxNeedsCollapse && gmuRegs[kA6xxRsccSeqMem0Drv0] == 0xA7A506A0u) {
                gmuBootCount++;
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
        } else if (off == kA6xxGmuRsccControlReq) {
            if (val == 1u) {
                rsccSleepCount++;
                gmuRegs[kA6xxRsccRscStatus0Drv0] |= (1u << 16);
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

struct FakeSurfaceObj {
    uint32_t id;
    uint32_t width, height, rowBytes, allocSize, pixelFormat, seed, drawn;
    int      refCount;
    IOMemoryDescriptor desc;
    uint8_t  pixels[64];
};

class SimUserClient : public IOQcomAdrenoUserClient {
public:
    std::vector<IOMemoryDescriptor *> ownedDescs;
    std::map<uint32_t, FakeSurfaceObj *> surfaces;
    uint32_t cleanCount  = 0u;
    uint64_t simNowNs    = 1000000000ULL;
    bool     forceHostRo = false;

    ~SimUserClient() {
        for (auto *d : ownedDescs) delete d;
    }

    IOReturn hwAllocGemBuffer(uint64_t size, uint32_t flags,
        IOMemoryDescriptor **descOut, void **cpuVaOut) override {
        auto *d = new IOMemoryDescriptor();
        d->len = size;
        ownedDescs.push_back(d);
        *descOut  = d;
        *cpuVaOut = ((flags & kMsmBoCachedCoherent) != 0u) ? (void *)d : nullptr;
        return kIOReturnSuccess;
    }
    IOReturn hwImportHostBuffer(uint64_t userAddr, uint64_t rawSize,
        uint32_t *flagsInOut, IOMemoryDescriptor **descOut, IOMemoryMap **mapOut,
        void **cpuVaOut, uint64_t *descOffsetOut, uint64_t *alignedSizeOut) override {
        auto *d = new IOMemoryDescriptor();
        d->len = rawSize;
        ownedDescs.push_back(d);
        if (forceHostRo) *flagsInOut |= kMsmBoGpuReadOnly;
        *descOut        = d;
        *mapOut         = nullptr;
        *cpuVaOut       = (void *)(uintptr_t)userAddr;
        *descOffsetOut  = 0ULL;
        *alignedSizeOut = (rawSize + 4095ULL) & ~4095ULL;
        hwCleanCpuCache(*cpuVaOut, (size_t)rawSize);
        return kIOReturnSuccess;
    }
    IOReturn hwLookupSurface(uint32_t surfaceId, QcomGpuSurfaceMeta *metaOut) override {
        auto it = surfaces.find(surfaceId);
        if (it == surfaces.end()) return kIOReturnNotFound;
        FakeSurfaceObj *s = it->second;
        s->refCount++;
        metaOut->surfaceOpaque = s;
        metaOut->memory        = &s->desc;
        metaOut->kernelVa      = s->pixels;
        metaOut->allocSize     = s->allocSize;
        metaOut->offset        = 0u;
        metaOut->rowBytes      = s->rowBytes;
        metaOut->width         = s->width;
        metaOut->height        = s->height;
        metaOut->pixelFormat   = s->pixelFormat;
        metaOut->planes        = 0u;
        metaOut->seed          = s->seed;
        return kIOReturnSuccess;
    }
    void hwAttachSurfaceDrawn(void *surfaceOpaque, uint32_t fence) override {
        if (surfaceOpaque) ((FakeSurfaceObj *)surfaceOpaque)->drawn = fence;
    }
    uint32_t hwSurfaceSeed(void *surfaceOpaque) override {
        return surfaceOpaque ? ((FakeSurfaceObj *)surfaceOpaque)->seed : 0u;
    }
    void hwReleaseSurface(void *surfaceOpaque) override {
        if (surfaceOpaque) {
            auto *s = (FakeSurfaceObj *)surfaceOpaque;
            assert(s->refCount > 0);
            s->refCount--;
        }
    }
    void hwCleanCpuCache(const void *va, size_t len) override {
        if (va && len > 0u) cleanCount++;
    }
    uint64_t hwNowContinuousNs(void) override { return simNowNs; }

    template<typename T>
    IOReturn call(uint32_t sel, T &req) {
        size_t outSz = sizeof(T);
        return dispatchStructMethod(sel, &req, sizeof(T), &req, &outSz);
    }
};

static void testT1VaAllocator() {
    IOQcomGpuVaAllocator a;
    assert(a.usedBytes() == 0ULL && a.freeRangeCount() == 1u);
    uint64_t p1 = 0, p2 = 0, p3 = 0, bad = 0;
    assert(!a.alloc(0ULL, &bad));
    assert(!a.alloc(4095ULL, &bad));
    assert(a.alloc(0x10000ULL, &p1) && p1 == kQcomGpuUserVaBase);
    assert(a.alloc(0x20000ULL, &p2) && p2 == kQcomGpuUserVaBase + 0x10000ULL);
    assert(a.alloc(0x10000ULL, &p3) && p3 == kQcomGpuUserVaBase + 0x30000ULL);
    assert(a.usedBytes() == 0x40000ULL);

    /* Free middle -> splits free list into 2 ranges; reject double-free & overlap! */
    assert(a.free(p2, 0x20000ULL));
    assert(!a.free(p2, 0x20000ULL));
    assert(!a.free(p2 + 0x1000ULL, 0x1000ULL));
    assert(a.freeRangeCount() == 2u);

    /* Free left and right -> 3-way coalescing back to 1 single range! */
    assert(a.free(p1, 0x10000ULL));
    assert(a.free(p3, 0x10000ULL));
    assert(a.usedBytes() == 0ULL && a.freeRangeCount() == 1u);
}

static void testT2ToT7UserClientAndRuntime() {
    auto *prov = makeGpuProvider();
    auto *gpu  = new SimAdrenoG3();
    assert(gpu->init() && gpu->start(prov));
    gpu->runG0ReconWork();

    /* Publish thin services & verify properties */
    auto *hakios = new HakiosGPU();
    assert(hakios->initWithGpu(gpu));
    assert(hakios->svcName == "HakiosGPU");
    assert(hakios->strProps[kIOUserClientClassKey] == "IOQcomAdrenoUserClient");

    auto *accNoMetal = new IOAcceleratorES();
    assert(accNoMetal->initForAdreno(false));
    assert(accNoMetal->svcName == "sgx");
    assert(!accNoMetal->propertyExists("MetalPluginName"));

    auto *accMetal = new IOAcceleratorES();
    assert(accMetal->initForAdreno(true));
    assert(accMetal->strProps["MetalPluginName"] == "HakiosMetal");
    assert(accMetal->strProps["MetalPluginClassName"] == "HakiosMetalDevice");
    accNoMetal->release();
    accMetal->release();

    /* Open client 1 -> runtime acquires 0 -> 1 */
    auto *uc = new SimUserClient();
    assert(uc->initWithTask((task_t)0x1, nullptr, 0));
    assert(uc->start(hakios));
    assert(gpu->gmuBootCount == 1u && gpu->cxPowered);

    /* T2: GET_PARAM (all 14 SM8150 A640 params + VA_START/VA_SIZE refused) */
    auto checkParam = [&](uint32_t id, uint64_t want) {
        QcomGpuParam p = {};
        p.param = id;
        assert(uc->call(kQcomGpuSelGetParam, p) == kIOReturnSuccess);
        assert(p.value == want);
    };
    checkParam(kMsmParamGpuId,          0ULL);
    checkParam(kMsmParamGmemSize,       0x100000ULL);
    checkParam(kMsmParamChipId,         0x06040001ULL); /* bin=0 -> upper 32b == 0 */
    checkParam(kMsmParamMaxFreq,        585000000ULL);
    checkParam(kMsmParamGmemBase,       0x00100000ULL);
    checkParam(kMsmParamPriorities,     1ULL);
    checkParam(kMsmParamPpPgtable,      0ULL);
    checkParam(kMsmParamFaults,         0ULL);
    checkParam(kMsmParamSuspends,       0ULL);
    checkParam(kMsmParamHighestBankBit, 15ULL);
    checkParam(kMsmParamRaytracing,     0ULL);
    checkParam(kMsmParamUbwcSwizzle,    6ULL);
    checkParam(kMsmParamMacrotileMode,  1ULL);
    {
        QcomGpuParam bad = {}; bad.param = kMsmParamVaStart;
        assert(uc->call(kQcomGpuSelGetParam, bad) == kIOReturnBadArgument);
        bad.param = kMsmParamVaSize;
        assert(uc->call(kQcomGpuSelGetParam, bad) == kIOReturnBadArgument);
        assert(uc->call(kQcomGpuSelSetParam, bad) == kIOReturnSuccess);
    }

    /* T3: GEM_NEW, GEM_INFO, ProtExec, clientMemoryForType, MADVISE, rotating handles, quota */
    QcomGpuGemNew gn = { 4096ULL, kMsmBoWc, 0u };
    assert(uc->call(kQcomGpuSelGemNew, gn) == kIOReturnSuccess);
    assert(gn.handle == 1u);
    assert((gpu->lastMappedFlags & kIOQcomIommuProtExec) != 0u);
    assert((gpu->lastMappedFlags & kIOQcomIommuProtWrite) != 0u);

    QcomGpuGemInfo gi = { gn.handle, kMsmInfoGetIova, 0ULL, 0u, 0u };
    assert(uc->call(kQcomGpuSelGemInfo, gi) == kIOReturnSuccess);
    uint64_t cmdIova = gi.value;
    assert(cmdIova >= kQcomGpuUserVaBase);

    gi = { gn.handle, kMsmInfoGetOffset, 0ULL, 0u, 0u };
    assert(uc->call(kQcomGpuSelGemInfo, gi) == kIOReturnSuccess && gi.value == (1ULL << 32));
    gi = { gn.handle, kMsmInfoSetIova, 0ULL, 0u, 0u };
    assert(uc->call(kQcomGpuSelGemInfo, gi) == kIOReturnUnsupported);
    gi = { gn.handle, kMsmInfoGetFlags, 0ULL, 0u, 0u };
    assert(uc->call(kQcomGpuSelGemInfo, gi) == kIOReturnSuccess && gi.value == kMsmBoWc);

    IOOptionBits mapOpts = 99u;
    IOMemoryDescriptor *mappedMem = nullptr;
    assert(uc->clientMemoryForType(gn.handle, &mapOpts, &mappedMem) == kIOReturnSuccess);
    assert(mapOpts == 0u && mappedMem != nullptr);

    QcomGpuGemMadvise madv = { gn.handle, 0u, 0u };
    assert(uc->call(kQcomGpuSelGemMadvise, madv) == kIOReturnSuccess && madv.retained == 1u);

    /* Quota check: 256 MiB single BO cap + 512 MiB client cap */
    QcomGpuGemNew tooBig = { kQcomGpuMaxBoBytes + 4096ULL, kMsmBoWc, 0u };
    assert(uc->call(kQcomGpuSelGemNew, tooBig) == kIOReturnBadArgument);
    QcomGpuGemNew big1 = { 256ULL << 20, kMsmBoWc, 0u };
    QcomGpuGemNew big2 = { 256ULL << 20, kMsmBoWc, 0u };
    assert(uc->call(kQcomGpuSelGemNew, big1) == kIOReturnSuccess);
    assert(uc->call(kQcomGpuSelGemNew, big2) == kIOReturnNoMemory); /* 4K + 256M + 256M > 512M! */
    QcomGpuGemClose clBig = { big1.handle, 0u };
    assert(uc->call(kQcomGpuSelGemClose, clBig) == kIOReturnSuccess);
    assert(uc->usedQuotaBytes() == 4096ULL);

    /* Rotating handle check: closing big1 (handle 2) -> next alloc gets handle 3, NOT 2! */
    QcomGpuGemNew gnNext = { 4096ULL, kMsmBoWc, 0u };
    assert(uc->call(kQcomGpuSelGemNew, gnNext) == kIOReturnSuccess);
    assert(gnNext.handle == 3u);
    QcomGpuGemClose clNext = { gnNext.handle, 0u };
    assert(uc->call(kQcomGpuSelGemClose, clNext) == kIOReturnSuccess);

    /* T5: 0x7c/0x7d Host Import + RO cache-skip optimization */
    uint8_t fakeRoPage[4096] __attribute__((aligned(4096))) = {};
    uc->forceHostRo = true;
    uc->cleanCount = 0u;
    QcomGpuHostImport hiRo = { (uint64_t)(uintptr_t)fakeRoPage, 4096ULL, 0u, 0u };
    assert(uc->call(kQcomGpuSelHostImport, hiRo) == kIOReturnSuccess);
    assert((hiRo.flags & kMsmBoGpuReadOnly) != 0u);
    assert(uc->cleanCount == 1u); /* Cleaned ONCE at import! */

    uint8_t fakeRwPage[4096] __attribute__((aligned(4096))) = {};
    uc->forceHostRo = false;
    QcomGpuHostImport hiRw = { (uint64_t)(uintptr_t)fakeRwPage, 4096ULL, 0u, 0u };
    assert(uc->call(kQcomGpuSelHostImportAlt, hiRw) == kIOReturnSuccess);
    assert((hiRw.flags & kMsmBoGpuReadOnly) == 0u);
    assert(uc->cleanCount == 2u);

    /* T6: 0x7e SweetSurface describe-only, import + tail-padding + dedup */
    FakeSurfaceObj surf = {};
    surf.id = 42u; surf.width = 64u; surf.height = 64u; surf.rowBytes = 256u;
    surf.allocSize = 16384u; surf.pixelFormat = 0x42475241u; surf.seed = 7u; surf.refCount = 1;
    uc->surfaces[42u] = &surf;

    QcomGpuSurfaceImport sDesc = {};
    sDesc.surface = 42u; sDesc.handle = kQcomSurfaceDescribe;
    assert(uc->call(kQcomGpuSelSurfaceImport, sDesc) == kIOReturnSuccess);
    assert(sDesc.handle == 0u && sDesc.width == 64u && sDesc.rowBytes == 256u && surf.refCount == 1);

    QcomGpuSurfaceImport sImp1 = {}; sImp1.surface = 42u;
    assert(uc->call(kQcomGpuSelSurfaceImport, sImp1) == kIOReturnSuccess);
    assert(sImp1.handle != 0u && surf.refCount == 2);
    /* Verify nx789j tail-padding: 16384 + 4*256 aligned 4K + 4K = 24576 > 16384 */
    assert(gpu->lastMappedSize == 24576ULL);

    /* Deduplication: importing surface 42 again returns the EXACT same handle without extra ref! */
    QcomGpuSurfaceImport sImp2 = {}; sImp2.surface = 42u;
    assert(uc->call(kQcomGpuSelSurfaceImport, sImp2) == kIOReturnSuccess);
    assert(sImp2.handle == sImp1.handle && surf.refCount == 2);

    /* T4 + T5 + T6: SUBMITQUEUE + GEM_SUBMIT (IB1) + RO cache-skip + Surface::drawn */
    QcomGpuSubmitQueueNew qNew = { 0u, 0u, 0u };
    assert(uc->call(kQcomGpuSelSubmitQueueNew, qNew) == kIOReturnSuccess && qNew.id == 1u);
    uint64_t qData = 999ULL;
    QcomGpuSubmitQueueQuery qQuery = { (uint64_t)(uintptr_t)&qData, qNew.id, 0u, sizeof(qData), 0u };
    assert(uc->call(kQcomGpuSelSubmitQueueQuery, qQuery) == kIOReturnSuccess && qData == 0ULL);

    uc->cleanCount = 0u;
    QcomGpuSubmitBo bos[4] = {
        { kMsmSubmitBoRead,  gn.handle,    0ULL },
        { kMsmSubmitBoRead,  hiRo.handle,  0ULL }, /* RO host -> 0 cleans! */
        { kMsmSubmitBoRead,  hiRw.handle,  0ULL }, /* RW host -> 1 clean!  */
        { kMsmSubmitBoWrite, sImp1.handle, 0ULL }, /* Surface seed unchanged & fresh -> 0 cleans! */
    };
    QcomGpuSubmitCmd cmd = { kMsmSubmitCmdBuf, 0u, 16u, 64u, 0u, 0u, 0ULL };
    QcomGpuGemSubmit sub = {};
    sub.flags   = 1u | kMsmSubmitFenceFdOut;
    sub.nr_bos  = 4u;
    sub.nr_cmds = 1u;
    sub.bos     = (uint64_t)(uintptr_t)bos;
    sub.cmds    = (uint64_t)(uintptr_t)&cmd;
    sub.queueid = qNew.id;
    assert(uc->call(kQcomGpuSelGemSubmit, sub) == kIOReturnSuccess);
    assert(sub.fence != 0u && sub.fence_fd == -1);
    assert(gpu->ib1ExecutedCount == 1u);
    assert(gpu->lastIb1Addr == cmdIova + 16ULL && gpu->lastIb1Dwords == 16u);
    assert(uc->cleanCount == 1u); /* ONLY hiRw was cleaned; hiRo & fresh surface skipped! */
    assert(surf.drawn == sub.fence);

    /* Bump surface seed & pass kMsmSubmitBoTrack on hiRw -> surface cleaned (1), hiRw skipped! */
    surf.seed = 8u;
    bos[2].flags |= kMsmSubmitBoTrack;
    uc->cleanCount = 0u;
    assert(uc->call(kQcomGpuSelGemSubmit, sub) == kIOReturnSuccess);
    assert(uc->cleanCount == 1u);

    /* WAIT_FENCE: completed fence succeeds; future unfired fence rejected! */
    QcomGpuWaitFence wf = { sub.fence, 0u, { 10, 0 }, qNew.id, 0u };
    assert(uc->call(kQcomGpuSelWaitFence, wf) == kIOReturnSuccess);
    QcomGpuWaitFence wfBad = { sub.fence + 10u, 0u, { 10, 0 }, qNew.id, 0u };
    assert(uc->call(kQcomGpuSelWaitFence, wfBad) == kIOReturnBadArgument);

    /* T7a: Deferred free when BO fence is in-flight -> queued in fLeft[], NOT unmapped yet! */
    gpu->holdFence = true;
    QcomGpuGemNew tmpBo = { 8192ULL, kMsmBoWc, 0u };
    assert(uc->call(kQcomGpuSelGemNew, tmpBo) == kIOReturnSuccess);
    QcomGpuSubmitBo tmpBos[2] = { { kMsmSubmitBoRead, gn.handle, 0ULL }, { kMsmSubmitBoWrite, tmpBo.handle, 0ULL } };
    sub.nr_bos = 2u; sub.bos = (uint64_t)(uintptr_t)tmpBos;
    assert(uc->call(kQcomGpuSelGemSubmit, sub) == kIOReturnSuccess);
    uint32_t stuckFence = sub.fence;
    uint32_t unmapsBefore = gpu->unmapCalls;
    QcomGpuGemClose clTmp = { tmpBo.handle, 0u };
    assert(uc->call(kQcomGpuSelGemClose, clTmp) == kIOReturnSuccess);
    assert(uc->leftCount() == 1u && gpu->unmapCalls == unmapsBefore); /* Deferred! */

    /* T7b: Hang recovery on >=1000ms timeout -> increments MSM_PARAM_FAULTS & completes fence! */
    gpu->holdFence = false; /* Allow recovery's fresh CP_ME_INIT fence to complete */
    assert(gpu->waitFence(stuckFence, kQcomGpuHangTimeoutMs) == kIOReturnSuccess);
    checkParam(kMsmParamFaults, 1ULL);
    assert(gpu->isFenceDone(stuckFence));

    /* Next close triggers reapDeferredLocked() -> tmpBo finally unmapped! */
    QcomGpuGemClose clSurf = { sImp1.handle, 0u };
    assert(uc->call(kQcomGpuSelGemClose, clSurf) == kIOReturnSuccess);
    assert(uc->leftCount() == 0u && gpu->unmapCalls >= unmapsBefore + 2u && surf.refCount == 1);

    /* T7c: clientClose drops runtime 1 -> 0 (RSCC slumber!), then 2nd client wakes via RSCC power-on! */
    assert(uc->clientClose() == kIOReturnSuccess);
    assert(!gpu->cxPowered && gpu->rsccSleepCount == 1u);
    uc->release();

    auto *uc2 = new SimUserClient();
    assert(uc2->initWithTask((task_t)0x2, nullptr, 0));
    assert(uc2->start(hakios));
    assert(gpu->cxPowered && gpu->rsccWakeCount == 1u); /* Woke via RSCC BIT(1)! */
    assert(uc2->clientClose() == kIOReturnSuccess);
    assert(!gpu->cxPowered && gpu->rsccSleepCount == 2u);
    uc2->release();

    hakios->release();
    gpu->stop(prov); gpu->release(); prov->release();
}

int main() {
    testT1VaAllocator();
    testT2ToT7UserClientAndRuntime();
    printf("PASS: G3 UserClient(msm_drm+0x7c/7d/7e) + VA Allocator + IB1 + SweetSurface::drawn + RSCC Wake + Hang Recovery ASan/UBSan (longest_log=%zu/254)\n",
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
    for fn in ("IOQcomServiceReady.h", "IOQcomExt4.h"):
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
        str(src_arm / "IOQcomAdrenoUserClient.cpp"),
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
    "IOQcomAdrenoAbi.h":          abi_h,
    "IOQcomAdrenoCp.h":           cp_h,
    "IOQcomAdrenoCp.cpp":         cp_cpp,
    "IOQcomAdrenoGmu.h":          gmu_h,
    "IOQcomAdrenoGmu.cpp":        gmu_cpp,
    "IOQcomExt4.cpp":             ext4_cpp,
    "IOQcomAdreno640.h":          gpu_h,
    "IOQcomAdreno640.cpp":        gpu_cpp,
    "IOQcomAdrenoUserClient.h":   uc_h,
    "IOQcomAdrenoUserClient.cpp": uc_cpp,
}

with tempfile.TemporaryDirectory(prefix="g3-userclient-") as tmp:
    td = Path(tmp)
    rc = build_and_run(td / "base", base_files, "baseline")
    assert rc == 0, f"Baseline G3 test failed with rc={rc}"

    mutations = [
        ("M1_va_skip_double_free_check", "IOQcomAdrenoCp.cpp",
         "if (pos > 0u && fFree[pos - 1u].base + fFree[pos - 1u].size > iova) return false;",
         "/* mutated: allow double-free overlap */"),
        ("M2_va_skip_coalesce", "IOQcomAdrenoCp.cpp",
         "bool mergePrev = (pos > 0u && fFree[pos - 1u].base + fFree[pos - 1u].size == iova);",
         "bool mergePrev = false;"),
        ("M3_param_wrong_highest_bank_bit", "IOQcomAdreno640.cpp",
         "*valueOut = 15ULL; /* SM8150 highest-bank-bit = 15 */",
         "*valueOut = 14ULL;"),
        ("M4_gem_drop_prot_exec", "IOQcomAdrenoUserClient.cpp",
         "uint32_t prot = kIOQcomIommuProtRead | kIOQcomIommuProtExec;",
         "uint32_t prot = kIOQcomIommuProtRead;"),
        ("M5_gem_skip_quota_check", "IOQcomAdrenoUserClient.cpp",
         "if (fUsedQuotaBytes + alignedSize > kQcomGpuClientQuotaBytes) {",
         "if (false && fUsedQuotaBytes + alignedSize > kQcomGpuClientQuotaBytes) {"),
        ("M6_handle_no_rotation", "IOQcomAdrenoUserClient.cpp",
         "fNextHandleIdx = (idx + 1u) % kQcomGpuClientMaxBuffers;",
         "fNextHandleIdx = 0u;"),
        ("M7_host_ro_flush_on_submit", "IOQcomAdrenoUserClient.cpp",
         "if ((b->flags & kMsmBoGpuReadOnly) == 0u && b->cpuVa && b->flushSize > 0ULL) {",
         "if (b->cpuVa && b->flushSize > 0ULL) {"),
        ("M8_surface_skip_dedup", "IOQcomAdrenoUserClient.cpp",
         "if (fBuffers[i].inUse && fBuffers[i].surfaceOpaque == meta.surfaceOpaque) {",
         "if (false && fBuffers[i].inUse && fBuffers[i].surfaceOpaque == meta.surfaceOpaque) {"),
        ("M9_surface_skip_tail_pad", "IOQcomAdrenoUserClient.cpp",
         "uint64_t tailPad = gpuAlign4k(logicalSize + (uint64_t)meta.rowBytes * 4ULL) + kQcomGpuVaPageSize;",
         "uint64_t tailPad = logicalSize;"),
        ("M10_surface_skip_drawn_attach", "IOQcomAdrenoUserClient.cpp",
         "hwAttachSurfaceDrawn(b->surfaceOpaque, fence);",
         "/* mutated: forget drawn fence */"),
        ("M11_close_skip_deferred_queue", "IOQcomAdrenoUserClient.cpp",
         "if (taken.fence == 0u || !fGpu || fGpu->isFenceDone(taken.fence)) {",
         "if (true || taken.fence == 0u || !fGpu || fGpu->isFenceDone(taken.fence)) {"),
        ("M12_skip_rscc_wake_on_reopen", "IOQcomAdreno640.cpp",
         "if (fRsccSleepDone) {\n\t\tIOReturn wrc = rsccPowerOnGpu();",
         "if (false && fRsccSleepDone) {\n\t\tIOReturn wrc = rsccPowerOnGpu();"),
    ]
    for name, fname, old, new in mutations:
        mut = dict(base_files)
        assert old in mut[fname], f"Mutation {name} target not found in {fname}!"
        mut[fname] = mut[fname].replace(old, new, 1)
        mrc = build_and_run(td / name, mut, name)
        assert mrc != 0, f"SURVIVED mutation: {name}"
        print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL G3 UserClient/VA/IB1/SweetSurface/RSCC-Wake/Recovery tests + {len(mutations)}/{len(mutations)} mutations PASSED!")
