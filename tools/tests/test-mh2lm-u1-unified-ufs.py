#!/usr/bin/env python3
"""Host ASan/UBSan + 12/12 mutation test for Card U1 + U2 (Unified IOQcomUFS):
  - ADT /arm-io/ufshci carries GIC SPI 265 (INTID 297, level-high) on qupv3_2 while
    keeping ADT_DISPCC byte-identical
  - Multi-LUN GPT scanner across LUN 0/4/5, default-RO, ufsrw=1, ufsrwparts=<csv>,
    hard-RO blacklist, last-gate UTRL doorbell write-authorization
  - U2: GIC SPI 265 (INTID 297) direct primary IRQ completion (W1C before EOI,
    zero UHES/UHXS in REG_IE to preserve C4 deep sleep, ufsuic/ufsirq=0 fallback,
    timeout auto-fallback)
  - U2: Separate 64 KiB WCOMB (kIOMapWriteCombineCache) UTRL/UCD descriptors with
    ZERO cache flushes on descriptor VA (and ufswcomb=0 A/B fallback)
  - IOBlockStorageDevice-style sync/async/RMW-byte I/O + UniPro DME_GET + telemetry
"""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-u1-unified-ufs.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
sys.path.insert(0, str(repo / 'tools'))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# ---- 0. Verify ADT SPI 265 (INTID 297) on /arm-io/ufshci & ADT_DISPCC preservation ----
def make_base_adt():
    root = adt.Node()
    root.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
    arm = adt.Node()
    arm.props = [('name', 0, b'arm-io\0'), ('ranges', 0, struct.pack('<QQQ', 0, 0x01000000, 0xff000000))]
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
qup_root, _ = adt.parse(qup_blob)
qup_arm = next(n for n in qup_root.children if n.name == 'arm-io')
ufs_node = next(n for n in qup_arm.children if n.name == 'ufshci')
ufs_props = {k: v for k, _, v in ufs_node.props}
assert ufs_props['interrupt-parent'] == struct.pack('<I', 0x0d)
assert ufs_props['interrupts'] == struct.pack('<III', 297, 0, 4)
print('PASS: ADT /arm-io/ufshci carries GIC SPI 265 (INTID 297, level-high) cleanly')

ufs_h = (xnu / 'iokit/Kernel/arm/IOQcomUFS.h').read_text()
ufs_cpp = (xnu / 'iokit/Kernel/arm/IOQcomUFS.cpp').read_text()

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
    kIOReturnNotWritable = -9,
    kIOReturnNotFound    = -10,
};
''',
    'IOKit/IOLib.h': '#pragma once\n#include <stdint.h>\n#include <stddef.h>\nextern "C" void IOLog(const char *fmt, ...);\n',
    'IOKit/IOLocks.h': r'''
#pragma once
#include <stdlib.h>
typedef int IOInterruptState;
struct IOLock { int dummy; };
struct IOSimpleLock { int dummy; };
inline IOLock *IOLockAlloc(void) { return (IOLock *)calloc(1, sizeof(IOLock)); }
inline void IOLockFree(IOLock *l) { free(l); }
inline void IOLockLock(IOLock *) {}
inline void IOLockUnlock(IOLock *) {}
inline IOSimpleLock *IOSimpleLockAlloc(void) { return (IOSimpleLock *)calloc(1, sizeof(IOSimpleLock)); }
inline void IOSimpleLockFree(IOSimpleLock *l) { free(l); }
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *) { return 0; }
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *, IOInterruptState) {}
''',
    'IOKit/pwr_mgt/IOPM.h': r'''
#pragma once
#include <IOKit/IOReturn.h>
typedef unsigned long IOPMPowerFlags;
enum { kIOPMPowerStateVersion1 = 1, kIOPMPowerOn = 0x2, kIOPMDeviceUsable = 0x8000, kIOPMAckImplied = 0 };
struct IOPMPowerState {
    unsigned long version; IOPMPowerFlags capabilityFlags, outputPowerCharacter, inputPowerRequirement;
    unsigned long staticPower, stateOrder, powerToAttain, timeToAttain, settleUpTime, timeToLower, settleDownTime, powerDomainBudget;
};
''',
    'IOKit/pwr_mgt/RootDomain.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'IOKit/IOPlatformExpert.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSData.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'pexpert/pexpert.h': r'''
#pragma once
#include <stddef.h>
extern int testParseBootArg(const char *k, void *v, size_t sz);
static inline int PE_parse_boot_argn(const char *k, void *v, size_t n) { return testParseBootArg(k, v, n); }
''',
    'mach/vm_param.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
#define PAGE_SIZE 16384u
#define PAGE_MASK (PAGE_SIZE - 1u)
#define trunc_page(x) ((x) & ~(vm_offset_t)PAGE_MASK)
#define round_page(x) (((x) + PAGE_MASK) & ~(vm_offset_t)PAGE_MASK)
''',
    'vm/memory_types.h': '#pragma once\n#define VM_WIMG_IO 0u\n',
    'machine/machine_routines.h': '#pragma once\ntypedef int boolean_t;\nstatic inline boolean_t ml_get_interrupts_enabled(void){return 1;}\nstatic inline boolean_t ml_at_interrupt_context(void){return 0;}\n',
    'kern/clock.h': r'''
#pragma once
#include <stdint.h>
extern uint64_t mach_absolute_time(void);
static inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *res) { *res = ns; }
static inline void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns) { *ns = abs; }
''',
    'kern/sched_prim.h': r'''
#pragma once
#include <stdint.h>
typedef void *event_t;
typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, int);
#define THREAD_UNINT 0
#define THREAD_WAITING 0
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
extern wait_result_t test_assert_wait(event_t, int, int, uint64_t, uint64_t);
extern void test_thread_block(thread_continue_t);
extern void test_thread_wakeup(event_t);
static inline wait_result_t assert_wait_deadline_with_leeway(event_t e, int m, int u, uint64_t d, uint64_t l) {
    return test_assert_wait(e, m, u, d, l);
}
static inline void thread_block(thread_continue_t c) { test_thread_block(c); }
static inline void thread_wakeup(event_t e) { test_thread_wakeup(e); }
''',
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
    'IOKit/IOService.h': r'''
#pragma once
#include <IOKit/IOReturn.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() = default; \
    virtual const char *className() const override { return #cls; }
#define OSDefineMetaClassAndStructors(cls, super)
typedef uint32_t IOOptionBits;
struct IORegistryPlane {};
extern const IORegistryPlane *gIOPowerPlane;
class IOService;
class OSObject;
typedef void (*IOInterruptAction)(OSObject *target, void *refCon, IOService *nub, int source);
class OSObject {
public:
    int fRef = 1;
    virtual ~OSObject() = default;
    virtual const char *className() const { return "OSObject"; }
    virtual void retain() { fRef++; }
    virtual void release() { if (--fRef == 0) { free(); delete this; } }
    virtual void free() {}
};
class OSBoolean : public OSObject {
public:
    bool fVal;
    explicit OSBoolean(bool v) : fVal(v) {}
    void retain() override {}
    void release() override {}
};
extern OSBoolean *kOSBooleanTrue;
extern OSBoolean *kOSBooleanFalse;
class OSData : public OSObject {
public:
    std::vector<uint8_t> fBytes;
    static OSData *withBytes(const void *p, size_t n) {
        auto *d = new OSData();
        d->fBytes.assign((const uint8_t *)p, (const uint8_t *)p + n);
        return d;
    }
    size_t getLength() const { return fBytes.size(); }
    const void *getBytesNoCopy() const { return fBytes.empty() ? nullptr : fBytes.data(); }
};
class OSDictionary : public OSObject {};
class IODeviceMemory : public OSObject {
public:
    uint64_t fPa = 0, fLen = 0;
    static IODeviceMemory *withRange(uint64_t pa, uint64_t len) { auto *m = new IODeviceMemory(); m->fPa = pa; m->fLen = len; return m; }
    uint64_t getPhysicalAddress() const { return fPa; }
    uint64_t getLength() const { return fLen; }
};
template <typename T> T *OSDynamicCastImpl(OSObject *o) { return dynamic_cast<T *>(o); }
#define OSDynamicCast(T, o) OSDynamicCastImpl<T>(o)
class IORegistryEntry : public OSObject {
public:
    std::string fName;
    std::map<std::string, OSObject *> fProps;
    IORegistryEntry *fPowerParent = nullptr;
    bool fInPowerPlane = false;
    ~IORegistryEntry() override { for (auto &kv : fProps) if (kv.second) kv.second->release(); }
    const char *getName() const { return fName.c_str(); }
    void setName(const char *n) { fName = n ? n : ""; }
    OSObject *getProperty(const char *k) const { auto it = fProps.find(k); return it == fProps.end() ? nullptr : it->second; }
    bool propertyExists(const char *k) const { return getProperty(k) != nullptr; }
    void setProperty(const char *k, OSObject *v) {
        auto it = fProps.find(k);
        if (it != fProps.end() && it->second) it->second->release();
        if (v) v->retain();
        fProps[k] = v;
    }
    void setProperty(const char *k, unsigned long long val, unsigned) {
        uint32_t v32 = (uint32_t)val; OSData *d = OSData::withBytes(&v32, sizeof(v32)); setProperty(k, d); d->release();
    }
    bool inPlane(const IORegistryPlane *p) const { return p == gIOPowerPlane && fInPowerPlane; }
    IORegistryEntry *getParentEntry(const IORegistryPlane *p) const { return (p == gIOPowerPlane) ? fPowerParent : nullptr; }
};
class IOService : public IORegistryEntry {
public:
    std::vector<IODeviceMemory *> fMem;
    static IOService *gPmRoot;
    IOInterruptAction fRegAction = nullptr;
    OSObject *fRegTarget = nullptr;
    void *fRegRefCon = nullptr;
    bool fIrqLineEnabled = false;
    uint32_t fUnregCount = 0;
    ~IOService() override { for (auto *m : fMem) if (m) m->release(); }
    void addDeviceMemory(uint64_t pa, uint64_t len) { fMem.push_back(IODeviceMemory::withRange(pa, len)); }
    virtual IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) { return idx < fMem.size() ? fMem[idx] : nullptr; }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void registerService(IOOptionBits = 0) {}
    virtual IOReturn registerInterrupt(int src, OSObject *tgt, IOInterruptAction act, void *ref) {
        if (src != 0) return kIOReturnBadArgument;
        fRegTarget = tgt; fRegAction = act; fRegRefCon = ref;
        return kIOReturnSuccess;
    }
    virtual IOReturn unregisterInterrupt(int src) {
        if (src != 0) return kIOReturnBadArgument;
        fRegAction = nullptr; fRegTarget = nullptr; fIrqLineEnabled = false; fUnregCount++;
        return kIOReturnSuccess;
    }
    virtual IOReturn enableInterrupt(int src) { if (src != 0) return kIOReturnBadArgument; fIrqLineEnabled = true; return kIOReturnSuccess; }
    virtual IOReturn disableInterrupt(int src) { if (src != 0) return kIOReturnBadArgument; fIrqLineEnabled = false; return kIOReturnSuccess; }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    void PMinit() {}
    void PMstop() { fInPowerPlane = false; fPowerParent = nullptr; }
    void joinPMtree(IOService *child) { child->fPowerParent = this; child->fInPowerPlane = true; }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { return kIOReturnSuccess; }
    static IOService *getPMRootDomain() { return gPmRoot; }
};
''',
    'IOKit/IOBufferMemoryDescriptor.h': r'''
#pragma once
#include <IOKit/IOService.h>
#include <stdlib.h>
typedef uint64_t mach_vm_size_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t IOPhysicalAddress;
typedef size_t IOByteCount;
typedef void *task_t;
inline task_t kernel_task = nullptr;
enum {
    kIODirectionInOut = 0x3,
    kIOMemoryPhysicallyContiguous = 0x10,
    kIOMemoryMapperNone = 0x20,
    kIOMapWriteCombineCache = 0x400,
};
extern void *gDescVa;
extern uint64_t gDescPa;
extern IOOptionBits gDescOpts;
extern void *gBounceVa;
extern uint64_t gBouncePa;
class IOBufferMemoryDescriptor : public OSObject {
public:
    void *fBuf = nullptr;
    size_t fLen = 0;
    uint64_t fPa = 0;
    ~IOBufferMemoryDescriptor() override { ::free(fBuf); }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits opts, mach_vm_size_t cap, mach_vm_address_t) {
        auto *d = new IOBufferMemoryDescriptor();
        if (posix_memalign(&d->fBuf, 4096, (size_t)cap) != 0) { delete d; return nullptr; }
        memset(d->fBuf, 0, (size_t)cap);
        d->fLen = (size_t)cap;
        if (cap == 0x10000u) {
            d->fPa = 0xc5000000ULL;
            gDescVa = d->fBuf; gDescPa = d->fPa; gDescOpts = opts;
        } else {
            d->fPa = 0xc5100000ULL;
            gBounceVa = d->fBuf; gBouncePa = d->fPa;
        }
        return d;
    }
    void *getBytesNoCopy() const { return fBuf; }
    size_t getLength() const { return fLen; }
    IOReturn prepare(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOReturn complete(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOPhysicalAddress getPhysicalSegment(IOByteCount, IOByteCount *lenOut, IOOptionBits = 0) {
        if (lenOut) *lenOut = fLen;
        return fPa;
    }
};
''',
}

HARNESS = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <map>
#include <string>
#include <vector>

#include "IOQcomUFS.h"
#include <kern/sched_prim.h>

static IORegistryPlane gPowerPlaneObj;
const IORegistryPlane *gIOPowerPlane = &gPowerPlaneObj;
static OSBoolean gBoolTrue(true), gBoolFalse(false);
OSBoolean *kOSBooleanTrue = &gBoolTrue;
OSBoolean *kOSBooleanFalse = &gBoolFalse;
IOService *IOService::gPmRoot = nullptr;
void *gDescVa = nullptr;
uint64_t gDescPa = 0;
IOOptionBits gDescOpts = 0;
void *gBounceVa = nullptr;
uint64_t gBouncePa = 0;

static std::map<std::string, uint32_t> gIntArgs;
static std::map<std::string, std::string> gStrArgs;

int testParseBootArg(const char *k, void *v, size_t sz) {
    auto itS = gStrArgs.find(k);
    if (itS != gStrArgs.end() && v && sz > 0) {
        strncpy((char *)v, itS->second.c_str(), sz - 1);
        ((char *)v)[sz - 1] = '\0';
        return 1;
    }
    auto itI = gIntArgs.find(k);
    if (itI != gIntArgs.end() && v && sz >= sizeof(uint32_t)) {
        *(uint32_t *)v = itI->second;
        return 1;
    }
    return 0;
}

static uint64_t gNowNs = 1000000ULL;
static uint64_t gCmdLatNs = 200000ULL;
static uint32_t gDescCacheOps = 0;
static uint32_t gBounceCacheOps = 0;
static uint32_t gWakeups = 0;
static IOService *gActiveProv = nullptr;
static bool gForceTimeout = false;

uint64_t mach_absolute_time(void) { return gNowNs; }
extern "C" void delay(int us) { gNowNs += (uint64_t)us * 1000ULL; }
extern "C" int get_preemption_level(void) { return 0; }

extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t) {
    if (gDescVa && va >= (vm_offset_t)gDescVa && va < (vm_offset_t)gDescVa + kIOQcomUfsDescTotalSize) gDescCacheOps++;
    else if (gBounceVa && va >= (vm_offset_t)gBounceVa && va < (vm_offset_t)gBounceVa + kIOQcomUfsBounceSize) gBounceCacheOps++;
}
extern "C" void CleanPoC_DcacheRegion(vm_offset_t va, size_t) {
    if (gDescVa && va >= (vm_offset_t)gDescVa && va < (vm_offset_t)gDescVa + kIOQcomUfsDescTotalSize) gDescCacheOps++;
    else if (gBounceVa && va >= (vm_offset_t)gBounceVa && va < (vm_offset_t)gBounceVa + kIOQcomUfsBounceSize) gBounceCacheOps++;
}

static std::vector<std::string> gLogs;
extern "C" void IOLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n > 0 && n <= 254);
    gLogs.emplace_back(buf);
}

struct FakeUfsDevice {
    static constexpr uint32_t kBlksPerLun = 64u;
    std::map<uint8_t, std::vector<uint8_t>> luns;
    uint32_t regs[0x100 / 4];
    uint32_t totalWritesIssued = 0;
    uint32_t totalUicGets = 0;
    bool pendingSlot0 = false;

    void init() {
        memset(regs, 0, sizeof(regs));
        regs[kIOQcomUfsRegCap / 4] = 0x1587031fu;
        regs[kIOQcomUfsRegVer / 4] = 0x00000300u;
        regs[kIOQcomUfsRegHcs / 4] = 0x0000010fu;
        regs[kIOQcomUfsRegHce / 4] = 0x00000001u;
        totalWritesIssued = 0;
        totalUicGets = 0;
        pendingSlot0 = false;
        luns.clear();
        for (uint8_t lun : { (uint8_t)0, (uint8_t)4, (uint8_t)5 }) {
            luns[lun].assign(kBlksPerLun * kIOQcomUfsBlockSize, 0u);
        }
        buildGpt(0, { { "boot_a", 10, 14 }, { "userdata", 20, 49 } });
        buildGpt(4, { { "xbl_a", 10, 12 }, { "abl_a", 13, 15 }, { "modem_a", 20, 35 }, { "dsp_a", 36, 45 } });
        buildGpt(5, { { "modemst1", 10, 14 }, { "modemst2", 15, 19 }, { "fsg", 20, 24 }, { "fsc", 25, 26 } });
        uint8_t *ma = &luns[4][20 * kIOQcomUfsBlockSize];
        ma[510] = 0x55u; ma[511] = 0xAAu;
        memcpy(ma + 100, "LG_MH2LM_MODEM_A_FW", 19);
        memcpy(&luns[5][10 * kIOQcomUfsBlockSize], "EFS_MODEMST1_NV", 15);
    }

    struct PartSpec { const char *name; uint64_t first; uint64_t last; };
    void buildGpt(uint8_t lun, std::initializer_list<PartSpec> parts) {
        uint8_t *hdr = &luns[lun][1 * kIOQcomUfsBlockSize];
        memcpy(hdr, "EFI PART", 8);
        uint64_t entLba = 2ULL; uint32_t nent = (uint32_t)parts.size(); uint32_t esz = 128u;
        memcpy(hdr + 72, &entLba, 8); memcpy(hdr + 80, &nent, 4); memcpy(hdr + 84, &esz, 4);
        uint8_t *ents = &luns[lun][2 * kIOQcomUfsBlockSize];
        size_t idx = 0;
        for (const auto &p : parts) {
            uint8_t *e = ents + idx * 128u;
            e[0] = 0xAAu;
            memcpy(e + 32, &p.first, 8); memcpy(e + 40, &p.last, 8);
            for (size_t c = 0; p.name[c] != '\0'; ++c) { e[56 + 2 * c] = (uint8_t)p.name[c]; e[57 + 2 * c] = 0u; }
            idx++;
        }
    }

    uint32_t lookupPa(uint16_t attr) {
        switch (attr) {
        case kIOQcomUfsPaTxGear:       return 3u;
        case kIOQcomUfsPaRxGear:       return 3u;
        case kIOQcomUfsPaMaxRxHsGear:  return 3u;
        case kIOQcomUfsPaHsSeries:     return 2u;
        case kIOQcomUfsPaActTxLanes:   return 1u;
        case kIOQcomUfsPaActRxLanes:   return 1u;
        case kIOQcomUfsPaAvailTxLanes: return 2u;
        case kIOQcomUfsPaAvailRxLanes: return 2u;
        case kIOQcomUfsPaPwrMode:      return 0x11u;
        default:                       return 0xdeadbeefu;
        }
    }

    uint32_t mmioRead(uint32_t off) {
        assert(off < sizeof(regs));
        return regs[off / 4];
    }

    void completeSlot0AndFireIrq() {
        if (!pendingSlot0) return;
        pendingSlot0 = false;
        gNowNs += gCmdLatNs;
        uint8_t *desc = (uint8_t *)gDescVa;
        uint8_t *bounce = (uint8_t *)gBounceVa;
        assert(desc && bounce);
        uint32_t *utrd = (uint32_t *)(desc + kIOQcomUfsDescUtrlOff);
        uint8_t *ucd   = desc + kIOQcomUfsDescUcdOff;
        uint8_t lun = ucd[2];
        uint8_t *cdb = ucd + 16;
        uint8_t op = cdb[0];
        uint8_t *resp = ucd + 512;
        memset(resp, 0, 512);
        resp[0] = 0x21u;
        utrd[2] = 0u;

        auto it = luns.find(lun);
        if (it == luns.end()) {
            resp[7] = 0x02u;
        } else if (op == 0x00u || op == 0x35u) {
        } else if (op == 0x28u || op == 0x2au) {
            uint32_t lba = ((uint32_t)cdb[2] << 24) | ((uint32_t)cdb[3] << 16) |
                           ((uint32_t)cdb[4] << 8) | cdb[5];
            uint32_t cnt = ((uint32_t)cdb[7] << 8) | cdb[8];
            assert(lba + cnt <= kBlksPerLun);
            size_t off = (size_t)lba * kIOQcomUfsBlockSize;
            size_t bytes = (size_t)cnt * kIOQcomUfsBlockSize;
            if (op == 0x28u) {
                memcpy(bounce, it->second.data() + off, bytes);
            } else {
                totalWritesIssued++;
                memcpy(it->second.data() + off, bounce, bytes);
            }
        } else {
            resp[7] = 0x02u;
        }
        regs[kIOQcomUfsRegUtrldbr / 4] &= ~1u;
        regs[kIOQcomUfsRegIs / 4] |= kIOQcomUfsIsUtrcsBit;

        /* Fire simulated GIC SPI 265 if enabled in both REG_IE and GIC! */
        if ((regs[kIOQcomUfsRegIe / 4] & kIOQcomUfsIsUtrcsBit) &&
            gActiveProv && gActiveProv->fIrqLineEnabled && gActiveProv->fRegAction) {
            gActiveProv->fRegAction(gActiveProv->fRegTarget, gActiveProv->fRegRefCon, gActiveProv, 0);
            /* Level-high GIC SPI 265 MUST have been cleared (W1C) by handler before EOI! */
            assert((regs[kIOQcomUfsRegIs / 4] & kIOQcomUfsIsUtrcsBit) == 0u);
        }
    }

    void mmioWrite(uint32_t off, uint32_t val) {
        assert(off < sizeof(regs));
        if (off == kIOQcomUfsRegIs) { regs[off / 4] &= ~val; return; }
        if (off == kIOQcomUfsRegUtrlclr) { regs[kIOQcomUfsRegUtrldbr / 4] &= val; pendingSlot0 = false; return; }
        regs[off / 4] = val;
        if (off == kIOQcomUfsRegUicCmd && val == kIOQcomUfsUicDmeGet) {
            totalUicGets++;
            uint16_t attr = (uint16_t)(regs[kIOQcomUfsRegUicArg1 / 4] >> 16);
            uint32_t v = lookupPa(attr);
            regs[kIOQcomUfsRegUicArg2 / 4] = (v == 0xdeadbeefu) ? 1u : 0u;
            regs[kIOQcomUfsRegUicArg3 / 4] = (v == 0xdeadbeefu) ? 0u : v;
            regs[kIOQcomUfsRegIs / 4] |= kIOQcomUfsIsUccsBit;
        } else if (off == kIOQcomUfsRegUtrldbr && (val & 1u)) {
            pendingSlot0 = true;
            if (!gForceTimeout && !(regs[kIOQcomUfsRegIe / 4] & kIOQcomUfsIsUtrcsBit)) {
                /* Polled mode completes immediately. */
                completeSlot0AndFireIrq();
            }
            /* IRQ mode stays in-flight until thread_block() simulates async hardware IRQ! */
        }
    }
};

static FakeUfsDevice gDev;

wait_result_t test_assert_wait(event_t, int, int, uint64_t, uint64_t) { return THREAD_WAITING; }
void test_thread_block(thread_continue_t) {
    if (gForceTimeout) {
        gNowNs += 6000000000ULL; /* advance past 5 s timeout */
    } else {
        gDev.completeSlot0AndFireIrq();
    }
}
void test_thread_wakeup(event_t) { gWakeups++; }

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int) { return (vm_offset_t)gDev.regs; }
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}
extern "C" uint32_t test_ufs_mmio_read32(uint32_t off) { return gDev.mmioRead(off); }
extern "C" void test_ufs_mmio_write32(uint32_t off, uint32_t val) { gDev.mmioWrite(off, val); }

static IOService *makeProvider(bool withIrq = true) {
    auto *p = new IOService();
    p->setName("ufshci");
    p->addDeviceMemory(0x01d84000ULL, 0x3000ULL);
    uint32_t abi = 1u;
    OSData *d = OSData::withBytes(&abi, sizeof(abi));
    p->setProperty("sweet,ufshci-abi", d); d->release();
    if (withIrq) {
        uint32_t spec[3] = { 297u, 0u, 4u };
        OSData *is = OSData::withBytes(spec, sizeof(spec));
        p->setProperty("IOInterruptSpecifiers", is); is->release();
    }
    return p;
}

static bool hasLog(const char *needle) {
    for (const auto &s : gLogs) if (s.find(needle) != std::string::npos) return true;
    return false;
}

int main() {
    auto *pmRoot = new IOService();
    pmRoot->setName("IOPMrootDomain");
    pmRoot->fInPowerPlane = true;
    IOService::gPmRoot = pmRoot;

    // ---- T1: Default-RO + U2 SPI 265 IRQ + WCOMB (ZERO descriptor cache flushes!) ----
    gDev.init(); gIntArgs.clear(); gStrArgs.clear(); gLogs.clear();
    gDescCacheOps = 0; gBounceCacheOps = 0; gWakeups = 0; gForceTimeout = false;
    IOService *prov = makeProvider(true);
    gActiveProv = prov;
    IOQcomUFS *ufs = new IOQcomUFS();
    assert(ufs->init() && ufs->start(prov));
    IOQcomUfsSnapshot snap;
    assert(ufs->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.capAh8 && snap.capCrypto && snap.ahitWriteCount == 0u && !snap.storageActive);

    sweet_ufs_part_info_t rootInfo; bool ssd = false;
    assert(ufs->activateStorage(&rootInfo, &ssd) == kIOReturnSuccess);
    assert(ssd && strcmp(rootInfo.name, "userdata") == 0 && rootInfo.writable == 0);
    assert(gDev.totalUicGets == 9u);
    assert((gDescOpts & kIOMapWriteCombineCache) != 0u);
    assert(gDescCacheOps == 0u); // ZERO descriptor cache flushes on WCOMB!
    assert(prov->fIrqLineEnabled && gDev.regs[kIOQcomUfsRegIe / 4] == kIOQcomUfsIeEnableMask);
    // CRITICAL C4 deep-sleep invariant: UHES / UHXS must NEVER be unmasked in REG_IE!
    assert((gDev.regs[kIOQcomUfsRegIe / 4] & (kIOQcomUfsIsUhesBit | kIOQcomUfsIsUhxsBit)) == 0u);
    assert(hasLog("planID=U1 phase=gpt-scan result=0 parts=10(l0=2,l4=4,l5=4) rw=0 root=userdata(l0,rw=0) modem_a=1(fat=1) efs=4"));
    assert(hasLog("planID=U2 phase=irq-wcomb result=0 intid=297 irq-en=1 wcomb=1"));

    // Read modem_a & modemst1 via true SPI 265 IRQ completion!
    char fwBuf[32] = {0}, nvBuf[32] = {0}; uint32_t actual = 0;
    assert(ufs->readPartitionBytes("modem_a", 100, fwBuf, 19, &actual) == kIOReturnSuccess);
    assert(actual == 19u && memcmp(fwBuf, "LG_MH2LM_MODEM_A_FW", 19) == 0);
    assert(ufs->readPartitionBytes("modemst1", 0, nvBuf, 15, &actual) == kIOReturnSuccess);
    assert(actual == 15u && memcmp(nvBuf, "EFS_MODEMST1_NV", 15) == 0);
    assert(gDescCacheOps == 0u); // STILL zero descriptor flushes!
    assert(gBounceCacheOps > 0u);
    sweet_ufs_stats_t st;
    assert(ufs->copyStats(&st) == kIOReturnSuccess);
    assert(st.irq_cmds == 2ULL && st.irq_hits == 2ULL && st.irq_active == 1u && st.desc_wcomb == 1u && gWakeups == 2u);

    // Default-RO blocks all writes at doorbell gate
    uint8_t blk[2 * kIOQcomUfsBlockSize];
    memset(blk, 0x5Au, sizeof(blk));
    assert(ufs->doSyncReadWrite(0, 20, 1, blk, true) == kIOReturnNotWritable);
    assert(ufs->doSyncReadWrite(4, 20, 1, blk, true) == kIOReturnNotWritable);
    assert(ufs->doSyncReadWrite(5, 10, 1, blk, true) == kIOReturnNotWritable);
    assert(ufs->doSyncReadWrite(5, 20, 1, blk, true) == kIOReturnNotWritable);
    assert(gDev.totalWritesIssued == 0u);

    // Clean teardown disables REG_IE and unregisters SPI 265
    ufs->stop(prov);
    assert(gDev.regs[kIOQcomUfsRegIe / 4] == 0u && !prov->fIrqLineEnabled && prov->fUnregCount == 1u);
    ufs->release();

    // ---- T2: ufsrw=1 + ufsirq=0 + ufswcomb=0 A/B fallback ----
    gDev.init(); gIntArgs.clear(); gStrArgs.clear(); gLogs.clear();
    gIntArgs["ufsrw"] = 1u; gIntArgs["ufsirq"] = 0u; gIntArgs["ufswcomb"] = 0u;
    gDescCacheOps = 0; gWakeups = 0;
    ufs = new IOQcomUFS();
    assert(ufs->init() && ufs->start(prov));
    assert(ufs->activateStorage(&rootInfo, &ssd) == kIOReturnSuccess);
    assert(rootInfo.writable == 1u && (gDescOpts & kIOMapWriteCombineCache) == 0u);
    assert(gDescCacheOps > 0u); // cached fallback flushes descriptors
    assert(!prov->fIrqLineEnabled && gDev.regs[kIOQcomUfsRegIe / 4] == 0u);
    assert(ufs->doSyncReadWrite(0, 20, 1, blk, true) == kIOReturnSuccess);
    assert(ufs->doSyncReadWrite(0, 19, 1, blk, true) == kIOReturnNotWritable);
    assert(ufs->doSyncReadWrite(0, 50, 1, blk, true) == kIOReturnNotWritable);
    assert(ufs->doSyncReadWrite(0, 49, 2, blk, true) == kIOReturnNotWritable);
    assert(ufs->doSyncReadWrite(0, 10, 1, blk, true) == kIOReturnNotWritable);
    assert(gDev.totalWritesIssued == 1u);
    assert(ufs->copyStats(&st) == kIOReturnSuccess && st.irq_cmds == 0ULL && st.poll_cmds > 0ULL && st.desc_wcomb == 0u && st.irq_active == 0u);
    ufs->stop(prov); ufs->release();

    // ---- T3: ufsrwparts= + hard-RO blacklist + IRQ-driven async & 512B RMW + timeout fallback ----
    gDev.init(); gIntArgs.clear(); gStrArgs.clear(); gLogs.clear();
    gStrArgs["ufsrwparts"] = "userdata,modemst1,abl_a,fsg,xbl_a";
    gDescCacheOps = 0; gWakeups = 0;
    ufs = new IOQcomUFS();
    assert(ufs->init() && ufs->start(prov));
    assert(ufs->activateStorage(&rootInfo, &ssd) == kIOReturnSuccess);
    assert(hasLog("planID=U1 phase=policy-refuse part=abl_a lun=4 reason=hard-ro"));
    assert(hasLog("planID=U1 phase=policy-refuse part=fsg lun=5 reason=hard-ro"));
    assert(ufs->doSyncReadWrite(5, 10, 1, blk, true) == kIOReturnSuccess);
    assert(ufs->doSyncReadWrite(5, 20, 1, blk, true) == kIOReturnNotWritable); // fsg
    assert(ufs->doSyncReadWrite(4, 13, 1, blk, true) == kIOReturnNotWritable); // abl_a

    struct CbState { bool called = false; IOReturn rc = -1; uint64_t bytes = 0; } cb;
    auto cbFn = [](void *ctx, IOReturn rc, uint64_t bytes) {
        auto *s = (CbState *)ctx; s->called = true; s->rc = rc; s->bytes = bytes;
    };
    gCmdLatNs = 50000ULL;
    assert(ufs->doAsyncReadWrite(0, 21, 1, blk, true, cbFn, &cb) == kIOReturnSuccess);
    assert(cb.called && cb.rc == kIOReturnSuccess && cb.bytes == kIOQcomUfsBlockSize);

    uint8_t pat[512]; memset(pat, 0xA5u, sizeof(pat));
    gCmdLatNs = 1500000ULL;
    assert(ufs->doReadWritePartitionBytes(0, 20, 30, 512, pat, 512, true) == kIOReturnSuccess);
    uint8_t verify[1024] = {0};
    gCmdLatNs = 12000000ULL;
    assert(ufs->doReadWritePartitionBytes(0, 20, 30, 0, verify, 1024, false) == kIOReturnSuccess);
    for (int i = 0; i < 512; ++i) assert(verify[i] == 0u);
    for (int i = 512; i < 1024; ++i) assert(verify[i] == 0xA5u);

    assert(ufs->doSynchronizeCache(0, true) == kIOReturnSuccess);
    assert(gDescCacheOps == 0u);

    // IRQ timeout auto-fallback clears REG_IE and falls back to polled mode cleanly!
    gForceTimeout = true;
    assert(ufs->doSyncReadWrite(0, 20, 1, blk, false) == kIOReturnTimeout);
    gForceTimeout = false;
    assert(gDev.regs[kIOQcomUfsRegIe / 4] == 0u);
    assert(hasLog("planID=U2 phase=irq-fallback reason=timeout"));
    assert(ufs->copyStats(&st) == kIOReturnSuccess && st.irq_active == 0u);
    // Subsequent polled read succeeds cleanly!
    assert(ufs->doSyncReadWrite(0, 20, 1, blk, false) == kIOReturnSuccess);

    ufs->stop(prov); ufs->release();

    // ---- T4: CAP.AUTOH8 bit 23 vs CS bit 28 ----
    gDev.init();
    gDev.regs[kIOQcomUfsRegCap / 4] = 0x1507031fu;
    ufs = new IOQcomUFS();
    assert(ufs->init() && ufs->start(prov));
    assert(ufs->copySnapshot(&snap) == kIOReturnSuccess && !snap.capAh8 && snap.capCrypto);
    ufs->stop(prov); ufs->release(); prov->release(); pmRoot->release();
    std::printf("PASS: U1+U2 unified IOQcomUFS SPI-265 IRQ + WCOMB (0 desc flushes) + multi-LUN GPT + write-gate T1..T4\n");
    return 0;
}
'''

def patch_mmio_hooks(src):
    r_old = '''uint32_t
IOQcomUFS::read32(uint32_t off) const
{
\tuint32_t v = *(const volatile uint32_t *)(fBase + off);
#if defined(__aarch64__)
\t__asm__ volatile("dmb oshld" ::: "memory");
#else
\t__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
\treturn v;
}

void
IOQcomUFS::write32(uint32_t off, uint32_t val) const
{
#if defined(__aarch64__)
\t__asm__ volatile("dmb oshst" ::: "memory");
#else
\t__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
\t*(volatile uint32_t *)(fBase + off) = val;
#if defined(__aarch64__)
\t__asm__ volatile("dsb osh" ::: "memory");
#else
\t__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}'''
    r_new = '''extern "C" uint32_t test_ufs_mmio_read32(uint32_t off);
extern "C" void test_ufs_mmio_write32(uint32_t off, uint32_t val);
uint32_t IOQcomUFS::read32(uint32_t off) const { return test_ufs_mmio_read32(off); }
void IOQcomUFS::write32(uint32_t off, uint32_t val) const { test_ufs_mmio_write32(off, val); }'''
    assert r_old in src, 'failed to locate IOQcomUFS::read32/write32'
    return src.replace(r_old, r_new)

def run_harness(cpp_src, h_src):
    with tempfile.TemporaryDirectory(prefix='mh2lm-u2-') as d:
        td = Path(d)
        for rel, text in STUBS.items():
            p = td / 'inc' / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
        (td / 'bsd/dev').mkdir(parents=True, exist_ok=True)
        (td / 'bsd/dev/sweet_log_level.h').write_text(
            '#pragma once\n'
            '#define SWEET_LOG_INFO(...)  SWEET_LOG_SINK(__VA_ARGS__)\n'
            '#define SWEET_LOG_WARN(...)  SWEET_LOG_SINK(__VA_ARGS__)\n'
            '#define SWEET_LOG_ERROR(...) SWEET_LOG_SINK(__VA_ARGS__)\n'
        )
        arm = td / 'iokit/Kernel/arm'
        arm.mkdir(parents=True, exist_ok=True)
        (arm / 'IOQcomUFS.h').write_text(h_src)
        (arm / 'IOQcomUFS.cpp').write_text(patch_mmio_hooks(cpp_src))
        (td / 'main.cpp').write_text(HARNESS)
        exe = td / 'u2-bin'
        cmd = [
            os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-DARM64_BOARD_CONFIG_MH2LM=1',
            f'-I{td / "inc"}', f'-I{arm}',
            str(arm / 'IOQcomUFS.cpp'), str(td / 'main.cpp'), '-o', str(exe),
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f'compile failed:\n{r.stderr}')
        run_r = subprocess.run([str(exe)], capture_output=True, text=True)
        return run_r.returncode, run_r.stdout + run_r.stderr

rc, out = run_harness(ufs_cpp, ufs_h)
assert rc == 0, f'baseline failed ({rc}):\n{out}'
print(out.strip())

# ---- 12/12 Mutations Killed ----
mutations = [
    ('M1-bypass-doorbell-write-gate',
     ufs_cpp.replace('if (p.lun != lun || !p.writable || p.hard_ro) continue;', '(void)lun; (void)p; return true;'), ufs_h),
    ('M2-disable-hard-ro-blacklist',
     ufs_cpp.replace('if (hardRo) {', 'if ((void)hardRo, false) {'), ufs_h),
    ('M3-default-all-writable',
     ufs_cpp.replace('bool allowRw = false;', 'bool allowRw = true;'), ufs_h),
    ('M4-skip-lun4-gpt-scan',
     ufs_cpp.replace('(void)scanLunGptLocked(4u, rootName, false, rwPartsCsv, &l4);', 'l4 = 0u;'), ufs_h),
    ('M5-skip-lun5-gpt-scan',
     ufs_cpp.replace('(void)scanLunGptLocked(5u, rootName, false, rwPartsCsv, &l5);', 'l5 = 0u;'), ufs_h),
    ('M6-ignore-oob-partition-end',
     ufs_cpp.replace('(uint64_t)count <= p.block_count - (lba - p.first_block)) {', 'true) {'), ufs_h),
    ('M7-wrong-cap-ah8-bit28',
     ufs_cpp, ufs_h.replace('kIOQcomUfsCapAh8Bit      = (1u << 23),', 'kIOQcomUfsCapAh8Bit      = (1u << 28),')),
    ('M8-skip-rmw-read-for-unaligned-write',
     ufs_cpp.replace('if (skip != 0u || (want % kIOQcomUfsBlockSize) != 0u) {', 'if (false) {'), ufs_h),
    ('M9-skip-reg-ie-enable',
     ufs_cpp.replace('write32(kIOQcomUfsRegIe, kIOQcomUfsIeEnableMask);', '(void)kIOQcomUfsIeEnableMask;'), ufs_h),
    ('M10-forget-w1c-is-in-primary-irq',
     ufs_cpp.replace('/* W1C immediately in primary handler so level-high GIC SPI 265 drops before EOI. */\n\twrite32(kIOQcomUfsRegIs, isVal);', '/* mutated: forgot W1C */'), ufs_h),
    ('M11-unmask-uhes-breaks-c4',
     ufs_cpp, ufs_h.replace('kIOQcomUfsIeEnableMask   = (kIOQcomUfsIsUtrcsBit | kIOQcomUfsIsErrMask),',
                            'kIOQcomUfsIeEnableMask   = (kIOQcomUfsIsUtrcsBit | kIOQcomUfsIsUhesBit | kIOQcomUfsIsErrMask),')),
    ('M12-flush-wcomb-descriptors',
     ufs_cpp.replace('if (fDescWcomb || !fDescVa || len == 0u) return;', 'if (!fDescVa || len == 0u) return;').replace('if (!fDescWcomb) {', 'if (true) {'), ufs_h),
]
for name, mc, mh in mutations:
    assert (mc, mh) != (ufs_cpp, ufs_h), f'mutation {name} had no effect'
    mrc, _ = run_harness(mc, mh)
    assert mrc != 0, f'mutation {name} survived!'
print(f'PASS: {len(mutations)}/{len(mutations)} mutations killed')
