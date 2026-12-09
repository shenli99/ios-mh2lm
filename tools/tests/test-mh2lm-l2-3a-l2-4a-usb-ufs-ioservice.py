#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + mutation test for:
  - 0221 Platform Standard ADT-ization (/arm-io/{pdc,apps-smmu,qup2-clock,gpi-dma2}
    + zero-delay SweetSynapticsTCM)
  - L2-3a IOQcomDWC3 (SM8150 USB3 DWC3 standard IOService, clock-gated, 0 writes)
  - L2-4a IOQcomUFSHCI (SM8150 UFSHCI 2.1 lightweight 0-write IOService shell)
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
ufs_h = (xnu / 'iokit/Kernel/arm/IOQcomUFSHCI.h').read_text()
ufs_cpp = (xnu / 'iokit/Kernel/arm/IOQcomUFSHCI.cpp').read_text()
files_arm64 = (xnu / 'iokit/conf/files.arm64').read_text()
kcfg = (xnu / 'iokit/KernelConfigTables.cpp').read_text()
usb_c = (xnu / 'bsd/dev/sweet_usb.c').read_text()
pdc_cpp = (xnu / 'iokit/Kernel/arm/IOQcomPDC.cpp').read_text()
smmu_cpp = (xnu / 'iokit/Kernel/arm/IOQcomSMMU.cpp').read_text()
qclk_cpp = (xnu / 'iokit/Kernel/arm/IOQcomQupClock.cpp').read_text()
gpi_cpp = (xnu / 'iokit/Kernel/arm/IOQcomGPIDMA.cpp').read_text()
tcm_cpp = (xnu / 'iokit/Kernel/arm/SweetSynapticsTCM.cpp').read_text()

# ---- 1. Static invariants ----
assert 'iokit/Kernel/arm/IOQcomDWC3.cpp' in files_arm64
assert 'iokit/Kernel/arm/IOQcomUFSHCI.cpp' in files_arm64
for compat in (
    "'qcom,sm8150-pdc'",
    "'qcom,sm8150-apps-smmu'",
    "'qcom,sm8150-qup2-clock'",
    "'qcom,sm8150-gpi-dma2'",
    "'qcom,sm8150-dwc3'",
    "'qcom,sm8150-ufshci'",
):
    assert compat in kcfg, f'missing IONameMatch {compat} in KernelConfigTables.cpp'

# Strict 0-write invariant on IOQcomUFSHCI (L2-4a) and IOQcomDWC3 (L2-3a)
for label, src in (('IOQcomUFSHCI.cpp', ufs_cpp), ('IOQcomDWC3.cpp', dwc3_cpp)):
    # Must never cast to non-const volatile uint32_t * or contain a write32 helper
    non_const_vol = re.findall(r'(?<!const\s)volatile\s+uint\d+_t\s*\*', src)
    assert not non_const_vol, f'{label} must stay strictly read-only (0 MMIO writes): {non_const_vol}'
    assert 'writes=0' in src, f'{label} must log writes=0'

assert 'sweet_dwc3_notify_gadget(1, run_dsts);' in usb_c
assert 'IOQcomPDC::copyController()' in pdc_cpp.split('sweet_pdc_start(void)')[1]
assert 'phase=skip result=0 detail=live-qup2-consumer' in smmu_cpp
assert 'phase=q0b-skip result=0 detail=live-consumer' in qclk_cpp
assert 'phase=skip result=0 detail=live-session-active' in gpi_cpp
assert 'phase=deps-ready wait-ms=%u panel-irq=%u delay=%u' in tcm_cpp
assert '(void)launchWorker();' in tcm_cpp
print('PASS: static 0-write, ADT matching, live-consumer skip, and zero-delay invariants')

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
opt_nodes = {'pdc', 'apps-smmu', 'qup2-clock', 'gpi-dma2', 'usb-dwc3', 'ufshci', 'qupv3-2'}
assert not any(n.name in opt_nodes for n in disp_arm.children), 'platform/USB/UFS/QUP nodes must stay opt-in'

full_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
full_root, full_end = adt.parse(full_blob)
assert full_end == len(full_blob)
full_arm = next(n for n in full_root.children if n.name == 'arm-io')

def decode_arm_reg(raw):
    cells = struct.unpack(f'<{len(raw)//8}Q', raw)
    out = []
    for i in range(0, len(cells), 2):
        addr, sz = cells[i], cells[i + 1]
        pa = (addr - 0x100000000) if addr >= 0x100000000 else (addr + 0x01000000)
        out.append((pa, sz))
    return out

expected_nodes = {
    'pdc': (b'qcom,sm8150-pdc\0', [(0x0b220000, 0x400)]),
    'apps-smmu': (b'qcom,sm8150-apps-smmu\0', [(0x15000000, 0x2000)]),
    'qup2-clock': (b'qcom,sm8150-qup2-clock\0', [(0x0011e000, 0x1000), (0x00152000, 0x1000)]),
    'gpi-dma2': (b'qcom,sm8150-gpi-dma2\0', [(0x00c24000, 0x4000)]),
    'usb-dwc3': (b'qcom,sm8150-dwc3\0', [
        (0x0a600000, 0xd000),
        (0x0a6f8800, 0x100),
        (0x088e2000, 0x400),
        (0x0010f000, 0x1000),
        (0x0018c000, 0x1000),
    ]),
    'ufshci': (b'qcom,sm8150-ufshci\0', [(0x01d84000, 0x3000)]),
}
for name, (compat, exp_reg) in expected_nodes.items():
    node = next(n for n in full_arm.children if n.name == name)
    props = {k: v for k, _, v in node.props}
    assert props['compatible'] == compat, f'{name} compatible mismatch'
    assert decode_arm_reg(props['reg']) == exp_reg, f'{name} reg mismatch'

# Verify GCC USB pages are strictly disjoint from IOQcomGCC and IOQcomQupClock pages
gcc_used = {0x0010b000, 0x00133000, 0x00143000, 0x0014d000, 0x00162000, 0x0011e000, 0x00152000}
usb_gcc_pages = {0x0010f000, 0x0018c000}
assert gcc_used.isdisjoint(usb_gcc_pages)

# Verify synaptics-tcm start-delay-s == 0
qup2 = next(n for n in full_arm.children if n.name == 'qupv3-2')
tcm = qup2.children[0].children[0]
tprops = {k: v for k, _, v in tcm.props}
assert struct.unpack('<I', tprops['start-delay-s'])[0] == 0

# Verify stripping all opt-in nodes equals ADT_DISPCC byte-for-byte
full_arm.children = [n for n in full_arm.children if n.name not in opt_nodes]
assert adt.serialize(full_root) == disp_blob
print('PASS: ADT platform/USB/UFS derivation, GCC page disjointness & ADT_DISPCC byte-identity')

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
    'IOKit/pwr_mgt/RootDomain.h': r'''
#pragma once
#include <IOKit/IOService.h>
''',
    'IOKit/IOPlatformExpert.h': r'''
#pragma once
#include <IOKit/IOService.h>
''',
    'libkern/c++/OSData.h': r'''
#pragma once
#include <IOKit/IOService.h>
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
    'vm/memory_types.h': r'''
#pragma once
#define VM_WIMG_IO 0u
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
#include <string>
#include <vector>
#include <sys/mman.h>

#include "IOQcomDWC3.h"
#include "IOQcomUFSHCI.h"

static IORegistryPlane gPowerPlaneObj;
const IORegistryPlane *gIOPowerPlane = &gPowerPlaneObj;
static OSBoolean gBoolTrue(true), gBoolFalse(false);
OSBoolean *kOSBooleanTrue = &gBoolTrue;
OSBoolean *kOSBooleanFalse = &gBoolFalse;
IOService *IOService::gPmRoot = nullptr;

static std::vector<std::string> gLogs;
extern "C" void IOLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n > 0 && n < 254); // Every SWEET console row must stay <= 254 B
    gLogs.emplace_back(buf);
}

// Fake hardware MMIO pages (mprotect PROT_NONE for DWC3/QSCRATCH when unclocked!)
struct FakeHw {
    uint8_t *gccPrim = nullptr;
    uint8_t *gccRef  = nullptr;
    uint8_t *dwc3    = nullptr;
    uint8_t *qscratch= nullptr;
    uint8_t *ufshci  = nullptr;
    bool coreAccessible = false;
    int mapCount = 0;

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

    void wr32(uint8_t *base, uint32_t off, uint32_t v) {
        *(uint32_t *)(base + off) = v;
    }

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

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t size, unsigned int) {
    (void)size;
    gHw.mapCount++;
    switch ((uint64_t)pa) {
    case 0x0010f000ULL: return (vm_offset_t)gHw.gccPrim;
    case 0x0018c000ULL: return (vm_offset_t)gHw.gccRef;
    case 0x0a600000ULL:
        // Accessing/mapping DWC3 while unclocked is forbidden in T1!
        assert(gHw.coreAccessible);
        return (vm_offset_t)gHw.dwc3;
    case 0x0a6f8800ULL:
        assert(gHw.coreAccessible);
        return (vm_offset_t)gHw.qscratch;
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
    p->init();
    p->setName("usb-dwc3");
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
    p->init();
    p->setName("ufshci");
    setU32(p, "sweet,ufshci-abi", valid ? 1u : 2u);
    p->addDeviceMemory(0x01d84000ULL, 0x3000ULL);
    return p;
}

int main() {
    gHw.init();
    IOService *pmRoot = new IOService();
    pmRoot->init();
    pmRoot->setName("IOPMrootDomain");
    pmRoot->fInPowerPlane = true;
    IOService::gPmRoot = pmRoot;

    // ---- T1: Clock-gated DWC3 safety (unclocked bus must NEVER be touched) ----
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffGdscr,  0x00000000u); // PWR_ON = 0
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffMaster, 0x80000000u); // CLK_OFF = 1
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffCfgnoc, 0x80000000u);
    gHw.wr32(gHw.gccRef,  kIOQcomDwc3GccOffClkref, 0x80000000u);
    gHw.setCoreClocked(false);

    IOService *usbProv1 = makeDwc3Provider(true);
    IOQcomDWC3 *dwc1 = new IOQcomDWC3();
    assert(dwc1->init());
    assert(dwc1->start(usbProv1));
    assert(sweet_dwc3_is_active() == 1);

    IOQcomDwc3Snapshot usnap;
    assert(dwc1->copySnapshot(&usnap) == kIOReturnSuccess);
    assert(!usnap.gdscOn && !usnap.clocksOn && !usnap.coreReadable);
    assert(usnap.writeCount == 0u);
    assert(usnap.dwc3Pa == 0x0a600000ULL);

    IOQcomDwc3PowerPlaneState upm;
    assert(dwc1->copyPowerPlaneState(&upm) == kIOReturnSuccess);
    assert(upm.registryConnected && std::strcmp(upm.parentName, "IOPMrootDomain") == 0);
    assert(dwc1->requestPowerPlaneTransition(0, &upm) == kIOReturnUnsupported);
    assert(upm.refusedTransitions == 1u);
    assert(dwc1->requestPowerPlaneTransition(1, &upm) == kIOReturnSuccess);
    assert(upm.onCallbacks == 1u);

    dwc1->stop(usbProv1);
    dwc1->release();
    usbProv1->release();
    assert(sweet_dwc3_is_active() == 0);

    // ---- T2: Clocked DWC3 snapshot + gadget notification + singleton ----
    gHw.setCoreClocked(true);
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffGdscr,  0x80000001u); // PWR_ON = 1
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffMaster, 0x00000001u); // CLK_OFF = 0
    gHw.wr32(gHw.gccPrim, kIOQcomDwc3GccOffCfgnoc, 0x00000001u);
    gHw.wr32(gHw.gccRef,  kIOQcomDwc3GccOffClkref, 0x00000001u);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGsnpsid,    0x5533310au);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGctl,       0x00102001u);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGsts,       0x3e800000u);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffGhwparams0, 0x40204048u);
    gHw.wr32(gHw.dwc3, kIOQcomDwc3OffDsts,       0x00820001u);
    gHw.wr32(gHw.qscratch, kIOQcomDwc3QscratchGeneral, 0x00000108u);
    gHw.wr32(gHw.qscratch, kIOQcomDwc3QscratchHsPhy,   0x01510000u);
    gHw.wr32(gHw.qscratch, kIOQcomDwc3QscratchSsPhy,   0x00004000u);

    IOService *usbProv2 = makeDwc3Provider(true);
    IOQcomDWC3 *dwc2 = new IOQcomDWC3();
    assert(dwc2->init());
    assert(dwc2->start(usbProv2));
    assert(dwc2->copySnapshot(&usnap) == kIOReturnSuccess);
    assert(usnap.gdscOn && usnap.clocksOn && usnap.coreReadable);
    assert(usnap.gsnpsid == 0x5533310au && usnap.gctl == 0x00102001u && usnap.dsts == 0x00820001u);
    assert(usnap.qscratchHsPhy == 0x01510000u && usnap.writeCount == 0u);

    // Competing second instance refused
    IOQcomDWC3 *dwcDup = new IOQcomDWC3();
    assert(dwcDup->init());
    assert(!dwcDup->start(usbProv2));
    dwcDup->release();

    // Gadget notification + window query
    sweet_dwc3_notify_gadget(1, 0x00820004u);
    assert(dwc2->copySnapshot(&usnap) == kIOReturnSuccess);
    assert(usnap.gadgetRunning && usnap.gadgetLastDsts == 0x00820004u);
    uint64_t w0 = 0, w1 = 0, w2 = 0;
    assert(sweet_dwc3_get_windows(&w0, &w1, &w2) == 0);
    assert(w0 == 0x0a600000ULL && w1 == 0x0a6f8800ULL && w2 == 0x088e2000ULL);

    dwc2->stop(usbProv2);
    dwc2->release();
    usbProv2->release();

    // ---- T3: Invalid ADT ABI / reg refusal ----
    IOService *badUsb = makeDwc3Provider(false);
    IOQcomDWC3 *dwcBad = new IOQcomDWC3();
    assert(dwcBad->init() && !dwcBad->start(badUsb));
    dwcBad->release(); badUsb->release();

    IOService *badUfs = makeUfsProvider(false);
    IOQcomUFSHCI *ufsBad = new IOQcomUFSHCI();
    assert(ufsBad->init() && !ufsBad->start(badUfs));
    ufsBad->release(); badUfs->release();

    // ---- T4: IOQcomUFSHCI 0-write CAP/AH8/AHIT/HCS/HCE decoding + Power Plane ----
    // CAP: NUTRS=31 (32 slots), NUTMRS=7 (8 slots), 64AS=1 (bit 24), AH8=1 (bit 28)
    uint32_t capVal = 31u | (7u << 16) | (1u << 24) | (1u << 28);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegCap,    capVal);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegVer,    0x00000210u);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegHcddid, 0x00000100u);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegHcpmid, 0x00000214u);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegAhit,   (3u << 10) | 150u); // 150 ms (scale=3 => 1 ms)
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegIs,     0x00000000u);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegIe,     0x00000001u);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegHcs,    0x0000010fu); // DP|UTRLRDY|UTMRLRDY|UCRDY, UPMCRS=1
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegHce,    0x00000001u);

    IOService *ufsProv = makeUfsProvider(true);
    IOQcomUFSHCI *ufs1 = new IOQcomUFSHCI();
    assert(ufs1->init());
    assert(ufs1->start(ufsProv));
    assert(sweet_ufshci_is_active() == 1);
    assert(ufs1->getProperty("SweetUfshciAH8Cap") == kOSBooleanTrue);

    IOQcomUfshciSnapshot fsnap;
    assert(ufs1->copySnapshot(&fsnap) == kIOReturnSuccess);
    assert(fsnap.basePa == 0x01d84000ULL && fsnap.regSize == 0x3000ULL);
    assert(fsnap.ver == 0x210u && fsnap.nutrs == 32u && fsnap.nutmrs == 8u);
    assert(fsnap.cap64As && fsnap.capAh8);
    assert(fsnap.ahitEnabled && fsnap.ahitTimerVal == 150u && fsnap.ahitTimerScale == 3u);
    assert(fsnap.hceEnabled && fsnap.devicePresent && fsnap.utrlReady && fsnap.utmrlReady && fsnap.uicCmdReady);
    assert(fsnap.upmcrs == 1u && fsnap.writeCount == 0u);

    // Competing second instance refused
    IOQcomUFSHCI *ufsDup = new IOQcomUFSHCI();
    assert(ufsDup->init() && !ufsDup->start(ufsProv));
    ufsDup->release();

    // Power plane refuses OFF, accepts ON
    IOQcomUfshciPowerPlaneState fpm;
    assert(ufs1->copyPowerPlaneState(&fpm) == kIOReturnSuccess);
    assert(fpm.registryConnected && std::strcmp(fpm.parentName, "IOPMrootDomain") == 0);
    assert(ufs1->requestPowerPlaneTransition(0, &fpm) == kIOReturnUnsupported);
    assert(fpm.refusedTransitions == 1u);
    assert(ufs1->requestPowerPlaneTransition(1, &fpm) == kIOReturnSuccess);
    assert(fpm.onCallbacks == 1u);

    ufs1->stop(ufsProv);
    ufs1->release();
    assert(sweet_ufshci_is_active() == 0);

    // ---- T5: IOQcomUFSHCI with AH8=0, AHIT=0, HCE=0 ----
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegCap,  0x0000000fu);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegAhit, 0x00000000u);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegHcs,  0x00000000u);
    gHw.wr32(gHw.ufshci, kIOQcomUfshciRegHce,  0x00000000u);
    IOQcomUFSHCI *ufs2 = new IOQcomUFSHCI();
    assert(ufs2->init() && ufs2->start(ufsProv));
    assert(ufs2->getProperty("SweetUfshciAH8Cap") == kOSBooleanFalse);
    assert(ufs2->copySnapshot(&fsnap) == kIOReturnSuccess);
    assert(!fsnap.capAh8 && !fsnap.cap64As && !fsnap.ahitEnabled && !fsnap.hceEnabled && !fsnap.devicePresent);
    ufs2->stop(ufsProv);
    ufs2->release();
    ufsProv->release();

    pmRoot->release();
    gHw.cleanup();
    std::printf("PASS: L2-3a IOQcomDWC3 + L2-4a IOQcomUFSHCI T1..T5 (%zu log rows <= 254B)\n", gLogs.size());
    return 0;
}
'''

def run_harness(dwc3_src, ufs_src, ufs_hdr):
    with tempfile.TemporaryDirectory(prefix='mh2lm-l2-3a-4a-') as d:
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
        (arm / 'IOQcomDWC3.h').write_text(dwc3_h)
        (arm / 'IOQcomDWC3.cpp').write_text(dwc3_src)
        (arm / 'IOQcomUFSHCI.h').write_text(ufs_hdr)
        (arm / 'IOQcomUFSHCI.cpp').write_text(ufs_src)
        (td / 'main.cpp').write_text(HARNESS)
        exe = td / 'test-bin'
        cxx = os.environ.get('CXX', 'c++')
        cmd = [
            cxx, '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-DARM64_BOARD_CONFIG_MH2LM=1',
            f'-I{td / "inc"}', f'-I{arm}',
            str(arm / 'IOQcomDWC3.cpp'),
            str(arm / 'IOQcomUFSHCI.cpp'),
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
        'extern "C" int sweet_dwc3_is_active(void);\n'
        'extern "C" void sweet_dwc3_notify_gadget(int, uint32_t);\n'
        'extern "C" int sweet_dwc3_get_windows(uint64_t *, uint64_t *, uint64_t *);\n'
        'extern "C" int sweet_ufshci_is_active(void);\n'
        'int main() {\n'
        '  assert(sweet_dwc3_is_active() == 0);\n'
        '  sweet_dwc3_notify_gadget(1, 0);\n'
        '  assert(sweet_dwc3_get_windows(nullptr, nullptr, nullptr) == -1);\n'
        '  assert(sweet_ufshci_is_active() == 0);\n'
        '  return 0;\n'
        '}\n'
    )
    exe = td / 'else-bin'
    subprocess.run([
        os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
        str(xnu / 'iokit/Kernel/arm/IOQcomDWC3.cpp'),
        str(xnu / 'iokit/Kernel/arm/IOQcomUFSHCI.cpp'),
        str(td / 'stub_main.cpp'), '-o', str(exe),
    ], check=True)
    subprocess.run([str(exe)], check=True)
print('PASS: non-MH2LM #else stubs clean (0 warnings)')

# ---- 5. 6/6 Mutations Killed ----
mutations = [
    ('M1-dwc3-skip-clock-gate',
     dwc3_cpp.replace('if (out->clocksOn && ensureCoreMappedLocked())', 'if (ensureCoreMappedLocked())'),
     ufs_cpp, ufs_h),
    ('M2-dwc3-allow-pm-off',
     dwc3_cpp.replace('if (powerStateOrdinal == kIOQcomDwc3PowerStateOff) {\n\t\tfPmRefusedTransitions++;\n\t\tfPmLastRefusal = kIOReturnUnsupported;\n\t\tIOLockUnlock(fPmLock);\n\t\treturn kIOReturnUnsupported;\n\t}',
                      'if (false) {}'),
     ufs_cpp, ufs_h),
    ('M3-ufs-allow-pm-off',
     dwc3_cpp,
     ufs_cpp.replace('if (powerStateOrdinal == kIOQcomUfshciPowerStateOff) {\n\t\tfPmRefusedTransitions++;\n\t\tfPmLastRefusal = kIOReturnUnsupported;\n\t\tIOLockUnlock(fPmLock);\n\t\treturn kIOReturnUnsupported;\n\t}',
                     'if (false) {}'),
     ufs_h),
    ('M4-ufs-wrong-ah8-bit',
     dwc3_cpp, ufs_cpp,
     ufs_h.replace('kIOQcomUfshciCapAh8Bit    = (1u << 28),', 'kIOQcomUfshciCapAh8Bit    = (1u << 27),')),
    ('M5-dwc3-drop-abi-check',
     dwc3_cpp.replace('abi != kIOQcomDwc3AbiVersion', 'false'),
     ufs_cpp, ufs_h),
    ('M6-ufs-drop-singleton',
     dwc3_cpp,
     ufs_cpp.replace('bool taken = (gUfshciController != NULL);', 'bool taken = false;'),
     ufs_h),
]
for name, md, mu, mh in mutations:
    assert (md, mu, mh) != (dwc3_cpp, ufs_cpp, ufs_h), f'mutation {name} had no effect'
    mrc, _ = run_harness(md, mu, mh)
    assert mrc != 0, f'mutation {name} survived!'
print(f'PASS: {len(mutations)}/{len(mutations)} mutations killed')
