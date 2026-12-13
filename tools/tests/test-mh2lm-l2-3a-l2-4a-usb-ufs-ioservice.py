#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + mutation test for:
  - 0221 Platform Standard ADT-ization (/arm-io/{pdc,apps-smmu,qup2-clock,gpi-dma2}
    + zero-delay waitForMatchingService SweetSynapticsTCM)
  - L2-3a + L2-3b IOQcomDWC3 (SM8150 USB3 DWC3 IOService: 0-write start,
    clock-gated GUSB2PHYCFG/GUSB3PIPECTL SUSPHY auto-suspend, disconnect/suspend/resume)
  - L2-4a + L2-4b IOQcomUFSHCI (SM8150 UFSHCI 3.0 IOService: 0-write start,
    single-register AHIT Auto-Hibernate8 enable/readback/busy-refusal/rollback/UHES+UHXS)
"""
import importlib.util
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-l2-3a-l2-4a-usb-ufs-ioservice.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
tools_dir = repo / 'tools'
sys.path.insert(0, str(tools_dir))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', tools_dir / 'mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

dwc3_h = (xnu / 'iokit/Kernel/arm/IOQcomDWC3.h').read_text()
dwc3_cpp = (xnu / 'iokit/Kernel/arm/IOQcomDWC3.cpp').read_text()
ufs_h = (xnu / 'iokit/Kernel/arm/IOQcomUFS.h').read_text()
ufs_cpp = (xnu / 'iokit/Kernel/arm/IOQcomUFS.cpp').read_text()
svc_ready_h = (xnu / 'iokit/Kernel/arm/IOQcomServiceReady.h').read_text()
files_arm64 = (xnu / 'iokit/conf/files.arm64').read_text()
kcfg = (xnu / 'iokit/KernelConfigTables.cpp').read_text()
usb_c = (xnu / 'bsd/dev/sweet_usb.c').read_text()
ufs_c = (xnu / 'bsd/dev/sweet_ufs.c').read_text()
pdc_cpp = (xnu / 'iokit/Kernel/arm/IOQcomPDC.cpp').read_text()
smmu_cpp = (xnu / 'iokit/Kernel/arm/IOQcomSMMU.cpp').read_text()
qclk_cpp = (xnu / 'iokit/Kernel/arm/IOQcomQupClock.cpp').read_text()
gpi_cpp = (xnu / 'iokit/Kernel/arm/IOQcomGPIDMA.cpp').read_text()
tcm_cpp = (xnu / 'iokit/Kernel/arm/SweetSynapticsTCM.cpp').read_text()

# ---- 1. Static invariants ----
assert 'iokit/Kernel/arm/IOQcomDWC3.cpp' in files_arm64
assert 'iokit/Kernel/arm/IOQcomUFS.cpp' in files_arm64
for compat in (
    "'qcom,sm8150-pdc'",
    "'qcom,sm8150-apps-smmu'",
    "'qcom,sm8150-qup2-clock'",
    "'qcom,sm8150-gpi-dma2'",
    "'qcom,sm8150-dwc3'",
    "'qcom,sm8150-ufshci'",
):
    assert compat in kcfg, f'missing IONameMatch {compat} in KernelConfigTables.cpp'

# Unified IOQcomUFS single-MMIO-writer invariant:
#   - IOQcomUFS.cpp has exactly 1 raw volatile write site (inside write32)
#   - sweet_ufs.c has ZERO raw MMIO mappings/writes
ufs_writes = re.findall(r'(?<!const\s)volatile\s+uint32_t\s*\*', ufs_cpp)
assert len(ufs_writes) == 1, f'IOQcomUFS must centralize MMIO writes in write32(): {len(ufs_writes)}'
assert 'writes=0' in ufs_cpp  # start() remains 0-write
assert 'ml_io_map' not in ufs_c, 'sweet_ufs.c must not map UFSHCI MMIO directly'

# IOQcomDWC3.cpp may have at most ONE volatile write site (inside writePhyPmLocked -> GUSB2PHYCFG/GUSB3PIPECTL only)
dwc_writes = re.findall(r'(?<!const\s)volatile\s+uint32_t\s*\*', dwc3_cpp)
assert len(dwc_writes) == 1, f'IOQcomDWC3 must have exactly 1 MMIO write site (PHY PM only): {len(dwc_writes)}'
assert 'off != kIOQcomDwc3OffGusb2phycfg && off != kIOQcomDwc3OffGusb3pipectl' in dwc3_cpp
assert 'writes=0' in dwc3_cpp  # start() remains 0-write

# USB & UFS C integration markers
assert 'sweet_dwc3_notify_gadget(1, run_dsts);' in usb_c
assert 'sweet_dwc3_notify_link(' in usb_c
assert 'dwc_wr(DEVTEN, 0x57);' in usb_c
assert 'sweet_ufs_ctrl_activate_root(&su.root, &ssd_flag)' in ufs_c
assert 'sweet_ufs_ctrl_rw_bytes(' in ufs_c

# Standard IOKit event-driven waitForController (zero polling loop in SweetSynapticsTCM::workerLoop)
assert 'IOQcomSMMU::waitForController(' in tcm_cpp
assert 'IOQcomQupClock::waitForController(' in tcm_cpp
assert 'IOQcomGPIDMA::waitForController(' in tcm_cpp
assert 'phase=deps-ready mode=wait-matching ok=%u direct-gpio=1 delay=%u' in tcm_cpp
assert 'depWaitMs' not in tcm_cpp, 'stale 50 ms polling loop survived in SweetSynapticsTCM.cpp'
assert 'IOQcomPDC::copyController()' in pdc_cpp.split('sweet_pdc_start(void)')[1]
assert 'phase=skip result=0 detail=live-qup2-consumer' in smmu_cpp
assert 'phase=q0b-skip result=0 detail=live-consumer' in qclk_cpp
assert 'phase=skip result=0 detail=live-session-active' in gpi_cpp
print('PASS: static single-writer MMIO, ADT matching, waitForMatchingService & L2-3b/L2-4b invariants')

# ---- 2. ADT derivation & ADT_DISPCC preservation check ----
def make_base_adt():
    root = adt.Node()
    root.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
    arm = adt.Node()
    arm.props = [('name', 0, b'arm-io\0'),
                 ('ranges', 0, struct.pack('<QQQ', 0, 0x01000000, 0xff000000))]
    gic = adt.Node()
    gic.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
                 ('AAPL,phandle', 0, struct.pack('<I', 0x0d)),
                 ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x100000))]
    arm.children.append(gic)
    root.children.append(arm)
    return adt.serialize(root)

base_blob = make_base_adt()
disp_blob = mk_adt.derive(base_blob, dispcc=True)
disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
opt_nodes = {
    'pdc', 'apps-smmu', 'gpu-smmu', 'qup2-clock', 'gpi-dma2', 'usb-dwc3', 'ufshci',
    'pm8150-rtc', 'qcom-scm', 'tcsr-mutex', 'smem', 'apcs-ipc', 'aop-qmp', 'smp2p',
    'glink', 'qrtr', 'qcom-pil', 'icnss', 'qupv3-2',
}
assert not any(n.name in opt_nodes for n in disp_arm.children)

full_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
full_root, full_end = adt.parse(full_blob)
assert full_end == len(full_blob)
full_arm = next(n for n in full_root.children if n.name == 'arm-io')
assert opt_nodes.issubset({n.name for n in full_arm.children})
full_arm.children = [n for n in full_arm.children if n.name not in opt_nodes]
assert adt.serialize(full_root) == disp_blob
print('PASS: ADT platform/USB/UFS derivation & ADT_DISPCC byte-identity')

# ---- 3. Host ASan/UBSan/LSan C++ runtime tests ----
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
    'IOKit/IOLib.h': r'''
#pragma once
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
extern "C" void IOLog(const char *fmt, ...);
''',
    'IOKit/IOLocks.h': r'''
#pragma once
#include <stdint.h>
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
enum {
    kIOPMPowerStateVersion1 = 1,
    kIOPMPowerOn            = 0x2,
    kIOPMDeviceUsable       = 0x8000,
    kIOPMAckImplied         = 0,
};
struct IOPMPowerState {
    unsigned long version;
    IOPMPowerFlags capabilityFlags;
    IOPMPowerFlags outputPowerCharacter;
    IOPMPowerFlags inputPowerRequirement;
    unsigned long staticPower;
    unsigned long stateOrder;
    unsigned long powerToAttain;
    unsigned long timeToAttain;
    unsigned long settleUpTime;
    unsigned long timeToLower;
    unsigned long settleDownTime;
    unsigned long powerDomainBudget;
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
    'vm/pmap.h': r'''
#pragma once
#include <stdint.h>
typedef void *pmap_t;
typedef uint32_t ppnum_t;
typedef uint64_t addr64_t;
extern const pmap_t kernel_pmap;
ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
''',
    'machine/machine_routines.h': r'''
#pragma once
typedef int boolean_t;
static inline boolean_t ml_get_interrupts_enabled(void) { return 1; }
static inline boolean_t ml_at_interrupt_context(void) { return 0; }
''',
    'kern/clock.h': r'''
#pragma once
#include <stdint.h>
static inline uint64_t mach_absolute_time(void) { return 1000000ULL; }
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
static inline int assert_wait_deadline_with_leeway(event_t, int, int, uint64_t, uint64_t) { return 0; }
static inline void thread_block(thread_continue_t) {}
static inline void thread_wakeup(event_t) {}
''',
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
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
class IOBufferMemoryDescriptor : public OSObject {
public:
    void *fBuf = nullptr;
    size_t fLen = 0;
    ~IOBufferMemoryDescriptor() override { ::free(fBuf); }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, IOOptionBits, mach_vm_size_t cap, mach_vm_address_t) {
        auto *d = new IOBufferMemoryDescriptor();
        if (posix_memalign(&d->fBuf, 4096, (size_t)cap) != 0) { delete d; return nullptr; }
        memset(d->fBuf, 0, (size_t)cap);
        d->fLen = (size_t)cap;
        return d;
    }
    void *getBytesNoCopy() const { return fBuf; }
    size_t getLength() const { return fLen; }
    IOReturn prepare(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOReturn complete(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOPhysicalAddress getPhysicalSegment(IOByteCount, IOByteCount *lenOut, IOOptionBits = 0) {
        if (lenOut) *lenOut = fLen;
        return 0xc5000000ULL;
    }
};
''',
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
class IOService;
class OSObject;
class OSDictionary;
class IONotifier;
struct OSSymbol {};
extern const OSSymbol *gIOFirstPublishNotification;
typedef bool (*IOServiceMatchingNotificationHandler)(void *target, void *refCon, IOService *newService, IONotifier *notifier);
typedef void (*IOInterruptAction)(OSObject *, void *, IOService *, int);

#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() = default; \
    static constexpr const char *kClassName = #cls; \
    virtual const char *className() const override { return #cls; }
#define OSDefineMetaClassAndStructors(cls, super)
typedef uint32_t IOOptionBits;
struct IORegistryPlane {};
extern const IORegistryPlane *gIOPowerPlane;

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
    const char *className() const override { return "OSBoolean"; }
    void retain() override {}
    void release() override {}
};
extern OSBoolean *kOSBooleanTrue;
extern OSBoolean *kOSBooleanFalse;

class OSData : public OSObject {
public:
    std::vector<uint8_t> fBytes;
    const char *className() const override { return "OSData"; }
    static OSData *withBytes(const void *p, size_t n) {
        auto *d = new OSData();
        d->fBytes.assign((const uint8_t *)p, (const uint8_t *)p + n);
        return d;
    }
    size_t getLength() const { return fBytes.size(); }
    const void *getBytesNoCopy() const { return fBytes.empty() ? nullptr : fBytes.data(); }
};

class OSDictionary : public OSObject {
public:
    const char *className() const override { return "OSDictionary"; }
};
class IONotifier : public OSObject {
public:
    virtual void remove() { release(); }
};

class IODeviceMemory : public OSObject {
public:
    uint64_t fPa = 0, fLen = 0;
    const char *className() const override { return "IODeviceMemory"; }
    static IODeviceMemory *withRange(uint64_t pa, uint64_t len) {
        auto *m = new IODeviceMemory();
        m->fPa = pa; m->fLen = len;
        return m;
    }
    uint64_t getPhysicalAddress() const { return fPa; }
    uint64_t getLength() const { return fLen; }
};

template <typename T>
T *OSDynamicCastImpl(OSObject *o) { return dynamic_cast<T *>(o); }
#define OSDynamicCast(T, o) OSDynamicCastImpl<T>(o)

class IORegistryEntry : public OSObject {
public:
    std::string fName;
    std::map<std::string, OSObject *> fProps;
    IORegistryEntry *fPowerParent = nullptr;
    bool fInPowerPlane = false;

    ~IORegistryEntry() override {
        for (auto &kv : fProps) if (kv.second) kv.second->release();
    }
    const char *getName() const { return fName.c_str(); }
    void setName(const char *n) { fName = n ? n : ""; }
    OSObject *getProperty(const char *k) const {
        auto it = fProps.find(k);
        return it == fProps.end() ? nullptr : it->second;
    }
    void setProperty(const char *k, OSObject *v) {
        auto it = fProps.find(k);
        if (it != fProps.end() && it->second) it->second->release();
        if (v) v->retain();
        fProps[k] = v;
    }
    void setProperty(const char *k, unsigned long long val, unsigned bits) {
        uint32_t v32 = (uint32_t)val;
        (void)bits;
        OSData *d = OSData::withBytes(&v32, sizeof(v32));
        setProperty(k, d);
        d->release();
    }
    bool inPlane(const IORegistryPlane *p) const { return p == gIOPowerPlane && fInPowerPlane; }
    IORegistryEntry *getParentEntry(const IORegistryPlane *p) const {
        return (p == gIOPowerPlane) ? fPowerParent : nullptr;
    }
};

class IOService : public IORegistryEntry {
public:
    std::vector<IODeviceMemory *> fMem;
    bool fPmOn = false;
    static IOService *gPmRoot;

    ~IOService() override {
        for (auto *m : fMem) if (m) m->release();
    }
    void addDeviceMemory(uint64_t pa, uint64_t len) {
        fMem.push_back(IODeviceMemory::withRange(pa, len));
    }
    virtual IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) {
        return idx < fMem.size() ? fMem[idx] : nullptr;
    }
    virtual bool init(OSDictionary *d = nullptr) { (void)d; return true; }
    virtual bool start(IOService *p) { (void)p; return true; }
    virtual bool willTerminate(IOService *p, IOOptionBits o) { (void)p; (void)o; return true; }
    virtual void stop(IOService *p) { (void)p; }
    virtual void registerService(IOOptionBits o = 0) { (void)o; }
    static OSDictionary *serviceMatching(const char *) { return new OSDictionary(); }
    static IONotifier *addMatchingNotification(const OSSymbol *, OSDictionary *,
        IOServiceMatchingNotificationHandler, void *, void *) { return new IONotifier(); }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t) { return nullptr; }
    bool propertyExists(const char *k) const { return getProperty(k) != nullptr; }
    typedef void (*IOInterruptAction)(OSObject *, void *, IOService *, int);
    virtual IOReturn registerInterrupt(int, OSObject *, IOInterruptAction, void *) { return kIOReturnSuccess; }
    virtual IOReturn unregisterInterrupt(int) { return kIOReturnSuccess; }
    virtual IOReturn enableInterrupt(int) { return kIOReturnSuccess; }
    virtual IOReturn disableInterrupt(int) { return kIOReturnSuccess; }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    void PMinit() { fPmOn = true; }
    void PMstop() { fPmOn = false; fInPowerPlane = false; fPowerParent = nullptr; }
    void joinPMtree(IOService *child) {
        child->fPowerParent = this;
        child->fInPowerPlane = true;
    }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { return kIOReturnSuccess; }
    static IOService *getPMRootDomain() { return gPmRoot; }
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
#include <sys/mman.h>

#include "IOQcomDWC3.h"
#include "IOQcomUFS.h"
extern "C" {
#include <vm/pmap.h>
}

extern "C" void FlushPoC_DcacheRegion(vm_offset_t, size_t) {}
extern "C" void CleanPoC_DcacheRegion(vm_offset_t, size_t) {}
extern "C" int get_preemption_level(void) { return 0; }
extern "C" const pmap_t kernel_pmap = nullptr;
extern "C" ppnum_t pmap_find_phys(pmap_t, addr64_t) { return 0u; }

static IORegistryPlane gPowerPlaneObj;
const IORegistryPlane *gIOPowerPlane = &gPowerPlaneObj;
static OSSymbol gFirstPublishSym;
const OSSymbol *gIOFirstPublishNotification = &gFirstPublishSym;
static OSBoolean gBoolTrue(true), gBoolFalse(false);
OSBoolean *kOSBooleanTrue = &gBoolTrue;
OSBoolean *kOSBooleanFalse = &gBoolFalse;
IOService *IOService::gPmRoot = nullptr;

static std::map<std::string, int> gBootArgs;
int testParseBootArg(const char *k, void *v, size_t sz) {
    auto it = gBootArgs.find(k);
    if (it == gBootArgs.end() || !v || sz < sizeof(int)) return 0;
    *(int *)v = it->second;
    return 1;
}

extern "C" void delay(int) {}

static std::vector<std::string> gLogs;
extern "C" void IOLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n > 0 && n < 254);
    gLogs.emplace_back(buf);
}

struct FakeHw {
    uint8_t *gccPrim = nullptr;
    uint8_t *gccRef  = nullptr;
    uint8_t *dwc3    = nullptr;
    uint8_t *qscratch= nullptr;
    uint8_t *ufshci  = nullptr;
    bool coreAccessible = false;

    void init() {
        auto allocPage = [](size_t sz) -> uint8_t * {
            void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            assert(p != MAP_FAILED);
            return (uint8_t *)p;
        };
        gccPrim  = allocPage(0x4000);
        gccRef   = allocPage(0x4000);
        dwc3     = allocPage(0x10000);
        qscratch = allocPage(0x4000);
        ufshci   = allocPage(0x4000);
    }

    void setCoreClocked(bool on) {
        coreAccessible = on;
        int prot = on ? (PROT_READ | PROT_WRITE) : PROT_NONE;
        assert(mprotect(dwc3, 0x10000, prot) == 0);
        assert(mprotect(qscratch, 0x4000, prot) == 0);
    }

    void wr32(uint8_t *base, uint32_t off, uint32_t v) { *(uint32_t *)(base + off) = v; }
    uint32_t rd32(uint8_t *base, uint32_t off) const { return *(const uint32_t *)(base + off); }

    void cleanup() {
        assert(mprotect(dwc3, 0x10000, PROT_READ | PROT_WRITE) == 0);
        assert(mprotect(qscratch, 0x4000, PROT_READ | PROT_WRITE) == 0);
        munmap(gccPrim, 0x4000);
        munmap(gccRef, 0x4000);
        munmap(dwc3, 0x10000);
        munmap(qscratch, 0x4000);
        munmap(ufshci, 0x4000);
    }
};

static FakeHw gHw;

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t, unsigned int) {
    switch ((uint64_t)pa) {
    case 0x0010f000ULL: return (vm_offset_t)gHw.gccPrim;
    case 0x0018c000ULL: return (vm_offset_t)gHw.gccRef;
    case 0x0a600000ULL: assert(gHw.coreAccessible); return (vm_offset_t)gHw.dwc3;
    case 0x0a6f8800ULL: assert(gHw.coreAccessible); return (vm_offset_t)gHw.qscratch;
    case 0x01d84000ULL: return (vm_offset_t)gHw.ufshci;
    default: return 0;
    }
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}

static void setU32(IOService *svc, const char *k, uint32_t v) {
    OSData *d = OSData::withBytes(&v, sizeof(v));
    svc->setProperty(k, d);
    d->release();
}

static IOService *makeDwc3Provider(bool valid = true) {
    IOService *p = new IOService();
    p->init(); p->setName("usb-dwc3");
    setU32(p, "sweet,dwc3-abi", valid ? 1u : 99u);
    p->addDeviceMemory(0x0a600000ULL, 0xd000ULL);
    p->addDeviceMemory(0x0a6f8800ULL, 0x100ULL);
    p->addDeviceMemory(0x088e2000ULL, 0x400ULL);
    p->addDeviceMemory(0x0010f000ULL, 0x1000ULL);
    p->addDeviceMemory(0x0018c000ULL, 0x1000ULL);
    return p;
}

static IOService *makeUfsProvider(bool valid = true) {
    IOService *p = new IOService();
    p->init(); p->setName("ufshci");
    setU32(p, "sweet,ufshci-abi", valid ? 1u : 2u);
    p->addDeviceMemory(0x01d84000ULL, 0x3000ULL);
    return p;
}

int main() {
    gHw.init();
    IOService *pmRoot = new IOService();
    pmRoot->init(); pmRoot->setName("IOPMrootDomain"); pmRoot->fInPowerPlane = true;
    IOService::gPmRoot = pmRoot;

    // ---- T1: Clock-gated DWC3 safety (unclocked bus must NEVER be touched, even on PHY PM call) ----
    gBootArgs.clear();
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffGdscr,  0x00000000u);
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffMaster, 0x80000000u);
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffCfgnoc, 0x80000000u);
    gHw.wr32(gHw.gccRef,  kIOQcomDwc3GccOffClkref, 0x80000000u);
    gHw.setCoreClocked(false);

    IOService *usbProv1 = makeDwc3Provider(true);
    IOQcomDWC3 *dwc1 = new IOQcomDWC3();
    assert(dwc1->init() && dwc1->start(usbProv1));
    IOQcomDwc3Snapshot usnap;
    assert(dwc1->copySnapshot(&usnap) == kIOReturnSuccess);
    assert(!usnap.clocksOn && !usnap.coreReadable && usnap.writeCount == 0u);
    assert(dwc1->configurePhyAutoSuspend(true, "unclocked") == kIOReturnNotReady);
    assert(dwc1->copySnapshot(&usnap) == kIOReturnSuccess && usnap.writeCount == 0u);
    IOQcomDwc3PowerPlaneState upm;
    assert(dwc1->requestPowerPlaneTransition(0, &upm) == kIOReturnUnsupported);
    assert(dwc1->requestPowerPlaneTransition(1, &upm) == kIOReturnSuccess);
    dwc1->stop(usbProv1); dwc1->release(); usbProv1->release();

    // ---- T2: Clocked DWC3 L2-3a snapshot + L2-3b PHY auto-suspend + link events + boot-arg opt-out ----
    gHw.setCoreClocked(true);
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffGdscr,  0xf8222000u);
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffMaster, 0x00000001u);
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffCfgnoc, 0x00000001u);
    gHw.wr32(gHw.gccRef,  kIOQcomDwc3GccOffClkref, 0x00000001u);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGsnpsid,    0x33313130u);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGctl,       0x00102001u);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGusb2phycfg,  0x40102400u); // SUSPHY (bit 6) = 0 initially
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGusb3pipectl, 0x010c0002u); // SUSPHY (bit 17) = 0 initially
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffDsts,       0x00820001u);
    gHw.wr32(gHw.qscratch, kIOQcomDwc3QscratchHsPhy, 0x10000000u);

    IOService *usbProv2 = makeDwc3Provider(true);
    IOQcomDWC3 *dwc2 = new IOQcomDWC3();
    assert(dwc2->init() && dwc2->start(usbProv2));
    // Strictly 0 writes at start()
    assert(dwc2->copySnapshot(&usnap) == kIOReturnSuccess);
    assert(usnap.writeCount == 0u && !usnap.phyAutoSuspend);
    assert((gHw.rd32(gHw.dwc3, kIOQcomDwc3OffGusb2phycfg) & kIOQcomDwc3Gusb2PhySusphy) == 0u);
    assert((gHw.rd32(gHw.dwc3, kIOQcomDwc3OffGusb3pipectl) & kIOQcomDwc3Gusb3PipeSusphy) == 0u);

    // Boot-arg sweetusbpm=0 opt-out
    gBootArgs["sweetusbpm"] = 0;
    assert(dwc2->configurePhyAutoSuspend(true, "optout") == kIOReturnSuccess);
    assert(dwc2->copySnapshot(&usnap) == kIOReturnSuccess && !usnap.phyAutoSuspend && usnap.writeCount == 0u);
    gBootArgs.clear();

    // Gadget ready enables SUSPHY on both USB2 & USB3 PHYs
    sweet_dwc3_notify_gadget(1, 0x00820001u);
    assert(dwc2->copySnapshot(&usnap) == kIOReturnSuccess);
    assert(usnap.gadgetRunning && usnap.phyAutoSuspend && usnap.writeCount == 2u);
    assert((gHw.rd32(gHw.dwc3, kIOQcomDwc3OffGusb2phycfg) & kIOQcomDwc3Gusb2PhySusphy) != 0u);
    assert((gHw.rd32(gHw.dwc3, kIOQcomDwc3OffGusb3pipectl) & kIOQcomDwc3Gusb3PipeSusphy) != 0u);

    // Link events: active -> suspended -> active -> disconnected (zero redundant writes)
    sweet_dwc3_notify_link(kIOQcomDwc3LinkActive, 0x00820000u);
    sweet_dwc3_notify_link(kIOQcomDwc3LinkSuspended, 0x008c0000u);
    sweet_dwc3_notify_link(kIOQcomDwc3LinkActive, 0x00820000u);
    sweet_dwc3_notify_link(kIOQcomDwc3LinkDisconnected, 0x00900000u);
    assert(dwc2->copySnapshot(&usnap) == kIOReturnSuccess);
    assert(usnap.suspendEnters == 1u && usnap.suspendExits == 1u && usnap.disconnects == 1u);
    assert(usnap.writeCount == 2u); // idempotent when already enabled

    // Competing second instance refused
    IOQcomDWC3 *dwcDup = new IOQcomDWC3();
    assert(dwcDup->init() && !dwcDup->start(usbProv2));
    dwcDup->release();

    // Stop restores arrival PHY registers cleanly
    dwc2->stop(usbProv2);
    assert(gHw.rd32(gHw.dwc3, kIOQcomDwc3OffGusb2phycfg)  == 0x40102400u);
    assert(gHw.rd32(gHw.dwc3, kIOQcomDwc3OffGusb3pipectl) == 0x010c0002u);
    dwc2->release(); usbProv2->release();

    // ---- T3: Invalid ADT ABI / reg refusal ----
    IOService *badUsb = makeDwc3Provider(false);
    IOQcomDWC3 *dwcBad = new IOQcomDWC3();
    assert(dwcBad->init() && !dwcBad->start(badUsb));
    dwcBad->release(); badUsb->release();

    IOService *badUfs = makeUfsProvider(false);
    IOQcomUFS *ufsBad = new IOQcomUFS();
    assert(ufsBad->init() && !ufsBad->start(badUfs));
    ufsBad->release(); badUfs->release();

    // ---- T4: U1 IOQcomUFS (exact SM8150 0221 real-silicon values + AH8) ----
    gBootArgs.clear();
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegCap,      0x1587031fu); // real 0221 CAP (CS=bit28=1, AUTOH8=bit23=1, 64AS=1, 32/8)
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegVer,      0x00000300u); // real 0221 UFSHCI 3.0
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegAhit,     0x00000000u); // real 0221 AHIT=0
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegHcs,      0x0000010fu); // real 0221 HCS=0x10f
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegHce,      0x00000001u);
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegUtrldbr,  0x00000000u);
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegUtmrldbr, 0x00000000u);

    IOService *ufsProv = makeUfsProvider(true);
    IOQcomUFS *ufs1 = new IOQcomUFS();
    assert(ufs1->init() && ufs1->start(ufsProv));
    // Strictly 0 writes at start()
    IOQcomUfsSnapshot fsnap;
    assert(ufs1->copySnapshot(&fsnap) == kIOReturnSuccess);
    assert(fsnap.ver == 0x300u && fsnap.capAh8 && fsnap.capCrypto && fsnap.cap64As && fsnap.nutrs == 32u && fsnap.nutmrs == 8u);
    assert(!fsnap.ah8Configured && fsnap.ahitWriteCount == 0u && gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0u);

    // Boot-arg sweetufsah8=0 opt-out -> 0 writes
    gBootArgs["sweetufsah8"] = 0;
    assert(sweet_ufs_ctrl_enable_ah8() == 0);
    assert(gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0u);
    assert(ufs1->copySnapshot(&fsnap) == kIOReturnSuccess && !fsnap.ah8Configured && fsnap.ahitWriteCount == 0u);
    gBootArgs.clear();

    // Doorbell busy refusal -> 0 writes
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegUtrldbr, 1u);
    assert(ufs1->enableAutoHibernate(150u) == kIOReturnBusy);
    assert(gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0u);
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegUtrldbr, 0u);

    // Out-of-range ms rejected -> 0 writes
    assert(ufs1->enableAutoHibernate(5u) == kIOReturnBadArgument);
    assert(ufs1->enableAutoHibernate(2000u) == kIOReturnBadArgument);

    // Real AH8 enable (150 ms => scale=3 (1ms), val=150 => 0x0c96)
    assert(sweet_ufs_ctrl_enable_ah8() == 0);
    assert(gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0x0c96u);
    assert(ufs1->copySnapshot(&fsnap) == kIOReturnSuccess);
    assert(fsnap.ah8Configured && fsnap.ah8IdleMs == 150u && fsnap.ahitEnabled && fsnap.ahitWriteCount == 1u);

    // Observe UHES / UHXS Hibern8 cycles
    ufs1->observeInterruptStatus(kIOQcomUfsIsUhesBit);
    ufs1->observeInterruptStatus(kIOQcomUfsIsUhxsBit);
    ufs1->observeInterruptStatus(kIOQcomUfsIsUhesBit | kIOQcomUfsIsUhxsBit);
    assert(ufs1->copySnapshot(&fsnap) == kIOReturnSuccess);
    assert(fsnap.hibern8Enters == 2u && fsnap.hibern8Exits == 2u);

    // Fail-safe disable on SCSI timeout clears AHIT -> 0
    sweet_ufs_ctrl_disable_ah8("scsi-timeout");
    assert(gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0u);
    assert(ufs1->copySnapshot(&fsnap) == kIOReturnSuccess && !fsnap.ah8Configured && fsnap.ahitWriteCount == 2u);

    // Re-enable then verify stop() cleanly disables AHIT -> 0
    assert(sweet_ufs_ctrl_enable_ah8() == 0);
    assert(gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0x0c96u);

    // Competing second instance refused
    IOQcomUFS *ufsDup = new IOQcomUFS();
    assert(ufsDup->init() && !ufsDup->start(ufsProv));
    ufsDup->release();

    // Power plane refuses OFF, accepts ON
    IOQcomUfsPowerPlaneState fpm;
    assert(ufs1->requestPowerPlaneTransition(0, &fpm) == kIOReturnUnsupported);
    assert(ufs1->requestPowerPlaneTransition(1, &fpm) == kIOReturnSuccess);

    ufs1->stop(ufsProv);
    assert(gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0u);
    ufs1->release();

    // ---- T5: IOQcomUFS refuses AH8 when CAP.AUTOH8 (bit 23) == 0 even if CS (bit 28) == 1 ----
    gHw.wr32(gHw.ufshci, kIOQcomUfsRegCap, 0x1507031fu); // bit 23 = 0 (AUTOH8=0), bit 28 = 1 (CS=1)
    IOQcomUFS *ufs2 = new IOQcomUFS();
    assert(ufs2->init() && ufs2->start(ufsProv));
    assert(ufs2->copySnapshot(&fsnap) == kIOReturnSuccess && !fsnap.capAh8 && fsnap.capCrypto);
    assert(ufs2->enableAutoHibernate(150u) == kIOReturnUnsupported);
    assert(gHw.rd32(gHw.ufshci, kIOQcomUfsRegAhit) == 0u);
    ufs2->stop(ufsProv); ufs2->release(); ufsProv->release();

    pmRoot->release();
    gHw.cleanup();
    std::printf("PASS: L2-3a/3b IOQcomDWC3 + L2-4a/4b IOQcomUFSHCI T1..T5 (%zu log rows <= 254B)\n", gLogs.size());
    return 0;
}
'''

def run_harness(dwc3_src, ufs_src, ufs_hdr):
    with tempfile.TemporaryDirectory(prefix='mh2lm-l2-3b-4b-') as d:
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
        (arm / 'IOQcomServiceReady.h').write_text(svc_ready_h)
        (arm / 'IOQcomDWC3.h').write_text(dwc3_h)
        (arm / 'IOQcomDWC3.cpp').write_text(dwc3_src)
        (arm / 'IOQcomUFS.h').write_text(ufs_hdr)
        (arm / 'IOQcomUFS.cpp').write_text(ufs_src)
        (td / 'main.cpp').write_text(HARNESS)
        exe = td / 'test-bin'
        cxx = os.environ.get('CXX', 'c++')
        cmd = [
            cxx, '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-DARM64_BOARD_CONFIG_MH2LM=1',
            f'-I{td / "inc"}', f'-I{arm}',
            str(arm / 'IOQcomDWC3.cpp'),
            str(arm / 'IOQcomUFS.cpp'),
            str(td / 'main.cpp'),
            '-o', str(exe),
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f'compile failed:\n{r.stderr}')
        run_r = subprocess.run([str(exe)], capture_output=True, text=True)
        return run_r.returncode, run_r.stdout + run_r.stderr

rc, out = run_harness(dwc3_cpp, ufs_cpp, ufs_h)
assert rc == 0, f'baseline failed ({rc}):\n{out}'
print(out.strip())

# ---- 4. Non-MH2LM #else stub check ----
with tempfile.TemporaryDirectory(prefix='mh2lm-l2-else-') as d:
    td = Path(d)
    (td / 'stub_main.cpp').write_text(
        '#include <cassert>\n'
        '#include <stdint.h>\n'
        'extern "C" int  sweet_dwc3_is_active(void);\n'
        'extern "C" void sweet_dwc3_notify_gadget(int, uint32_t);\n'
        'extern "C" void sweet_dwc3_notify_link(uint32_t, uint32_t);\n'
        'extern "C" int  sweet_dwc3_get_windows(uint64_t *, uint64_t *, uint64_t *);\n'
        'extern "C" int  sweet_ufs_ctrl_is_active(void);\n'
        'extern "C" int  sweet_ufs_ctrl_enable_ah8(void);\n'
        'extern "C" void sweet_ufs_ctrl_disable_ah8(const char *);\n'
        'int main() {\n'
        '  assert(sweet_dwc3_is_active() == 0);\n'
        '  sweet_dwc3_notify_gadget(1, 0);\n'
        '  sweet_dwc3_notify_link(0, 0);\n'
        '  assert(sweet_dwc3_get_windows(nullptr, nullptr, nullptr) == -1);\n'
        '  assert(sweet_ufs_ctrl_is_active() == 0);\n'
        '  assert(sweet_ufs_ctrl_enable_ah8() == -1);\n'
        '  sweet_ufs_ctrl_disable_ah8("test");\n'
        '  return 0;\n'
        '}\n'
    )
    exe = td / 'else-bin'
    subprocess.run([
        os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
        str(xnu / 'iokit/Kernel/arm/IOQcomDWC3.cpp'),
        str(xnu / 'iokit/Kernel/arm/IOQcomUFS.cpp'),
        str(td / 'stub_main.cpp'), '-o', str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
print('PASS: non-MH2LM #else stubs clean (0 warnings)')

# ---- 5. 8/8 Mutations Killed ----
mutations = [
    ('M1-dwc3-skip-clock-gate',
     dwc3_cpp.replace('if (out->clocksOn && ensureCoreMappedLocked())', 'if (ensureCoreMappedLocked())'),
     ufs_cpp, ufs_h),
    ('M2-dwc3-skip-phy-pm-clock-gate',
     dwc3_cpp.replace('if (!clocksOnLocked() || !ensureCoreMappedLocked())', 'if (!ensureCoreMappedLocked())'),
     ufs_cpp, ufs_h),
    ('M3-dwc3-drop-usb3-susphy',
     dwc3_cpp.replace('writePhyPmLocked(kIOQcomDwc3OffGusb3pipectl, u3Want);', '(void)u3Want;'),
     ufs_cpp, ufs_h),
    ('M4-dwc3-skip-shutdown-restore',
     dwc3_cpp.replace('if (fSavedPhyArrival && fPhyAutoSuspend && fDwc3Base && clocksOnLocked())', 'if (false)'),
     ufs_cpp, ufs_h),
    ('M5-ufs-ignore-doorbell-busy',
     dwc3_cpp,
     ufs_cpp.replace('if (tr == 0u && tm == 0u)', 'if ((void)tr, (void)tm, true)'),
     ufs_h),
    ('M6-ufs-ignore-cap-ah8',
     dwc3_cpp,
     ufs_cpp.replace('if (ver < kIOQcomUfsMinAh8Ver || !capAh8 || !hceOn || !linkRdy)', 'if ((void)ver, (void)capAh8, (void)hceOn, (void)linkRdy, false)'),
     ufs_h),
    ('M7-ufs-wrong-ahit-scale',
     dwc3_cpp,
     ufs_cpp,
     ufs_h.replace('kIOQcomUfsAhitScale1Ms   = 3u,', 'kIOQcomUfsAhitScale1Ms   = 2u,')),
    ('M8-ufs-skip-shutdown-clear-ahit',
     dwc3_cpp,
     ufs_cpp.replace('if (fBase && fAh8Configured) {', 'if (false) {'),
     ufs_h),
    ('M9-ufs-wrong-cap-ah8-bit28',
     dwc3_cpp,
     ufs_cpp,
     ufs_h.replace('kIOQcomUfsCapAh8Bit      = (1u << 23),', 'kIOQcomUfsCapAh8Bit      = (1u << 28),')),
]
for name, md, mu, mh in mutations:
    assert (md, mu, mh) != (dwc3_cpp, ufs_cpp, ufs_h), f'mutation {name} had no effect'
    mrc, _ = run_harness(md, mu, mh)
    assert mrc != 0, f'mutation {name} survived!'
print(f'PASS: {len(mutations)}/{len(mutations)} mutations killed')
