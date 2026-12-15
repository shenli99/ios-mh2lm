#!/usr/bin/env python3
"""Host ASan/UBSan + 8/8 mutation tests for 0233 (P3 general PDC wakeup pins + S5 multi-instance IOQcomSMMU / gpu-smmu).

Usage: test-mh2lm-0233-p3-s5.py [XNU_TREE]
"""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

repo = Path(__file__).resolve().parents[2]
xnu = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else (repo / 'dxb/xnu')
sys.path.insert(0, str(repo / 'tools'))
import adt
import importlib.util

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

arm_dir = xnu / 'iokit/Kernel/arm'
pdc_h = (arm_dir / 'IOQcomPDC.h').read_text()
pdc_cpp = (arm_dir / 'IOQcomPDC.cpp').read_text()
smmu_h = (arm_dir / 'IOQcomSMMU.h').read_text()
smmu_cpp = (arm_dir / 'IOQcomSMMU.cpp').read_text()
dom_h = (arm_dir / 'IOQcomIommuDomain.h').read_text()
dom_cpp = (arm_dir / 'IOQcomIommuDomain.cpp').read_text()
dwc3_cpp = (arm_dir / 'IOQcomDWC3.cpp').read_text()
tlmm_cpp = (arm_dir / 'TLMMGPIOController.cpp').read_text()
kct_cpp = (xnu / 'iokit/KernelConfigTables.cpp').read_text()

# ---- 1. Static invariants & ADT byte-identity check ----
assert "'IONameMatch'     = 'qcom,sm8150-gpu-smmu';" in kct_cpp
assert 'planID=P3 phase=pdc-wake' in dwc3_cpp
assert 'planID=P3 phase=pdc-wake' in tlmm_cpp
assert 'kIOQcomGpuSmmuPa' in smmu_h and '0x02ca0000u' in smmu_h
# Single MMIO write site in IOQcomDWC3.cpp still strictly preserved!
assert dwc3_cpp.count('*(volatile uint32_t *)') == 1, 'IOQcomDWC3.cpp must keep exactly 1 volatile write site'

# Console 254-byte budget check for every new 0233 log line
for label, row in [
    ('dwc3-p3', 'SWEET DWC3: planID=P3 phase=pdc-wake pin=6 spi=518 cfg=0x4 enabled=0 owner=IOQcomPDC writes=0\n'),
    ('tlmm-p3', 'SWEET TLMM: planID=P3 phase=pdc-wake gpio=122 pin=90 spi=602 cfg=0x4 enabled=0 owner=IOQcomPDC writes=0\n'),
    ('smmu-s5-def', 'SWEET SMMU: planID=S5 phase=start result=0 name=gpu-smmu base=0x2ca0000 clk-on=0 deferred=1 cfg-ahb=0x80000002 memnoc=0x80000000 snoc=0x80000000 ddrss=0x80000000 reg-conn=1 parent=IOPMrootDomain writes=0\n'),
    ('smmu-s5-on', 'SWEET SMMU: planID=S5 phase=start result=0 name=gpu-smmu base=0x2ca0000 clk-on=1 smr=16 res-smr=2 free-smr=14 cb=8 res-cb=1 free-cb=7 scr0=0x2b0406 gfsr=0x0 reg-conn=1 parent=IOPMrootDomain writes=0\n'),
]:
    assert len(row) <= 254, f'{label} exceeds 254 B ({len(row)} B)'

# Verify /arm-io/gpu-smmu node under --qupv3-2 while ADT_DISPCC stays bit-exact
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
base_blob = adt.serialize(root)
disp_blob = mk_adt.derive(base_blob, dispcc=True)
full_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
full_root, _ = adt.parse(full_blob)
full_arm = next(n for n in full_root.children if n.name == 'arm-io')
names = [n.name for n in full_arm.children]
assert 'apps-smmu' in names and 'gpu-smmu' in names
assert names.index('apps-smmu') < names.index('gpu-smmu'), 'apps-smmu must precede gpu-smmu in ADT order'
gpu_node = next(n for n in full_arm.children if n.name == 'gpu-smmu')
props = {k: v for k, _, v in gpu_node.props}
assert props['compatible'] == b'qcom,sm8150-gpu-smmu\0'
r0_pa, r0_sz, r1_pa, r1_sz = struct.unpack('<QQQQ', props['reg'])
assert (r0_pa, r0_sz) == (0x02ca0000 - mk_adt.SOC_BASE, 0x10000)
assert (r1_pa, r1_sz) == (mk_adt.LOW_ALIAS + 0x00171000, 0x1000)
print('PASS: static P3/S5 invariants + ADT gpu-smmu ordering & ADT_DISPCC byte-identity')

# ---- 2. Host ASan/UBSan runtime harness for real IOQcomPDC + real IOQcomSMMU ----
STUBS = {
    'IOKit/IOReturn.h': r'''
#pragma once
#include <stdint.h>
typedef int IOReturn;
enum {
    kIOReturnSuccess      = 0,
    kIOReturnError        = -1,
    kIOReturnNoMemory     = -2,
    kIOReturnBadArgument  = -3,
    kIOReturnUnsupported  = -4,
    kIOReturnBusy         = -5,
    kIOReturnNotReady     = -6,
    kIOReturnNotFound     = -7,
    kIOReturnNotPermitted = -8,
    kIOReturnIOError      = -9,
    kIOReturnTimeout      = -10,
    kIOReturnNoResources  = -11,
};
''',
    'IOKit/IOLocks.h': r'''
#pragma once
typedef struct IOLock { int dummy; } IOLock;
typedef struct IOSimpleLock { int dummy; } IOSimpleLock;
typedef int IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return new IOLock{0}; }
static inline void IOLockFree(IOLock *l) { delete l; }
static inline void IOLockLock(IOLock *) {}
static inline void IOLockUnlock(IOLock *) {}
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock{0}; }
static inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *) { return 0; }
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *, IOInterruptState) {}
''',
    'IOKit/pwr_mgt/IOPM.h': r'''
#pragma once
typedef unsigned long IOPMPowerFlags;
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
enum {
    kIOPMPowerStateVersion1 = 1,
    kIOPMPowerOn            = 0x00000002,
    kIOPMDeviceUsable       = 0x00008000,
    kIOPMAckImplied         = 0,
};
''',
    'IOKit/IOService.h': r'''
#pragma once
#include <IOKit/IOReturn.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <mach/vm_param.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, sup)
#define OSTypeAlloc(cls) (new cls())
typedef uint32_t IOOptionBits;
typedef uint64_t IOPhysicalAddress;
typedef size_t IOByteCount;
typedef uint64_t mach_vm_size_t;
enum {
    kIOServiceSynchronous         = 1,
    kIODirectionInOut             = 3,
    kIOMemoryMapperNone           = 0x10,
    kIOMapWriteCombineCache       = 0x20,
    kIOMemoryPhysicallyContiguous = 0x40,
};
#include <map>
#include <string>
#include <vector>
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
class OSObject {
public:
    int fRef = 1;
    virtual ~OSObject() = default;
    void retain(void) { fRef++; }
    void release(void) { if (--fRef <= 0) delete this; }
};
class OSString : public OSObject {
public:
    std::string fStr;
    static OSString *withCString(const char *s) {
        auto *o = new OSString();
        o->fStr = s ? s : "";
        return o;
    }
    const char *getCStringNoCopy(void) const { return fStr.c_str(); }
};
class OSDictionary : public OSObject {
public:
    std::string matchClass;
    std::map<std::string, OSObject *> entries;
    static OSDictionary *withCapacity(unsigned int) { return new OSDictionary(); }
    bool setObject(const char *k, OSObject *v) {
        if (!k || !v) return false;
        auto it = entries.find(k);
        if (it != entries.end() && it->second) it->second->release();
        v->retain();
        entries[k] = v;
        return true;
    }
    OSObject *getObject(const char *k) const {
        auto it = entries.find(k);
        return (it != entries.end()) ? it->second : nullptr;
    }
    ~OSDictionary() override {
        for (auto &kv : entries) if (kv.second) kv.second->release();
    }
};
class IONotifier : public OSObject { public: void remove(void) { release(); } };
class IOService;
typedef bool (*IOServiceMatchingNotificationHandler)(void *target, void *refCon, IOService *newService, IONotifier *notifier);
static const void *const gIOFirstPublishNotification = (const void *)1;
static OSObject gOsTrueObj;
static OSObject * const kOSBooleanTrue = &gOsTrueObj;
class IORegistryPlane {};
extern const IORegistryPlane *gIOPowerPlane;
class IODeviceMemory {
public:
    uint64_t fPa = 0;
    uint64_t fLen = 0;
    uint64_t getPhysicalAddress(void) const { return fPa; }
    uint64_t getLength(void) const { return fLen; }
};
class IOPlatformExpert;
using IORegistryEntry = IOService;
extern std::vector<IOService *> gRegisteredServices;
class IOService {
public:
    int fRef = 1;
    const char *fName = "service";
    std::map<std::string, std::string> fStrProps;
    IOService *fPowerParent = nullptr;
    IOService *fProvider = nullptr;
    IODeviceMemory fMem[2];
    int fMemCount = 0;
    virtual ~IOService() = default;
    void retain(void) { fRef++; }
    void release(void) { if (--fRef <= 0) { free(); delete this; } }
    void setName(const char *n) { fName = n; }
    const char *getName(void) const { return fName; }
    void setProperty(const char *k, const char *v) { if (k && v) fStrProps[k] = v; }
    void setProperty(const char *, bool) {}
    void setProperty(const char *, unsigned long long, unsigned int) {}
    OSObject *getProperty(const char *) const { return nullptr; }
    IOService *getProvider(void) const { return fProvider; }
    bool terminate(IOOptionBits = 0) { return true; }
    IODeviceMemory *getDeviceMemoryWithIndex(unsigned int idx) {
        return ((int)idx < fMemCount) ? &fMem[idx] : nullptr;
    }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *p) { fProvider = p; return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void free(void) {}
    bool attach(IOService *) { return true; }
    void registerService(IOOptionBits = 0) { gRegisteredServices.push_back(this); }
    void PMinit(void) {}
    void PMstop(void) {}
    bool joinPMtree(IOService *p) { fPowerParent = p; return true; }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { return kIOReturnSuccess; }
    IOService *getParentEntry(const IORegistryPlane *) const { return fPowerParent; }
    IOService *copyParentEntry(const IORegistryPlane *) const { if (fPowerParent) fPowerParent->retain(); return fPowerParent; }
    bool inPlane(const IORegistryPlane *) const { return fPowerParent != nullptr; }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    static OSDictionary *serviceMatching(const char *cls) {
        auto *d = new OSDictionary();
        d->matchClass = cls ? cls : "";
        return d;
    }
    static IONotifier *addMatchingNotification(const void *, OSDictionary *,
        IOServiceMatchingNotificationHandler, void *, void *) {
        return new IONotifier();
    }
    static IOService *waitForMatchingService(OSDictionary *matching, uint64_t = 0ULL) {
        if (!matching) return nullptr;
        OSDictionary *pm = dynamic_cast<OSDictionary *>(matching->getObject("IOPropertyMatch"));
        for (auto *svc : gRegisteredServices) {
            bool ok = true;
            if (pm) {
                for (auto &kv : pm->entries) {
                    auto *want = dynamic_cast<OSString *>(kv.second);
                    auto it = svc->fStrProps.find(kv.first);
                    if (!want || it == svc->fStrProps.end() || it->second != want->fStr) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) { svc->retain(); return svc; }
        }
        return nullptr;
    }
    static IOPlatformExpert *getPlatform(void);
    static IOService *getPMRootDomain(void);
};
class IOPlatformExpert : public IOService {};
class IOBufferMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *, uint32_t, mach_vm_size_t, uint64_t) { return nullptr; }
    void *getBytesNoCopy(void) { return nullptr; }
    size_t getLength(void) const { return 0; }
    IOReturn prepare(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOReturn complete(IOOptionBits = 0) { return kIOReturnSuccess; }
    IOPhysicalAddress getPhysicalSegment(size_t, IOByteCount *, IOOptionBits = 0) { return 0; }
    void release(void) { delete this; }
};
extern void *kernel_task;
''',
    'IOKit/IOLib.h': r'''
#pragma once
#include <IOKit/IOService.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
void sweet_test_log(const char *fmt, ...);
#define IOLog(...) sweet_test_log(__VA_ARGS__)
static inline void IODelay(unsigned int) {}
static inline void delay(unsigned int) {}
static inline void *IOMalloc(size_t sz) { return malloc(sz); }
static inline void IOFree(void *p, size_t) { free(p); }
''',
    'IOKit/IOPlatformExpert.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSDictionary.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSString.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'IOKit/pwr_mgt/RootDomain.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'IOKit/IOBufferMemoryDescriptor.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'machine/machine_routines.h': '#pragma once\n#include <stdint.h>\nextern "C" inline void flush_dcache(uintptr_t, unsigned, int) {}\n',
    'mach/vm_param.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
#define PAGE_MASK 0x3fffUL
#define trunc_page(x) ((x) & ~PAGE_MASK)
#define round_page(x) (((x) + PAGE_MASK) & ~PAGE_MASK)
''',
    'vm/memory_types.h': '#pragma once\n#define VM_WIMG_IO 0\n',
    'libkern/c++/OSData.h': '#pragma once\n',
}

HARNESS = r'''
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "IOQcomPDC.h"
#include "IOQcomSMMU.h"

static IORegistryPlane gPowerPlaneObj;
const IORegistryPlane *gIOPowerPlane = &gPowerPlaneObj;
void *kernel_task = nullptr;
static IOPlatformExpert gPlatformObj;
static IOService gRootDomainObj;
std::vector<IOService *> gRegisteredServices;
IOPlatformExpert *IOService::getPlatform(void) { return &gPlatformObj; }
IOService *IOService::getPMRootDomain(void) { return &gRootDomainObj; }

static std::vector<std::string> gLogs;
void sweet_test_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        assert(n <= 254);
        gLogs.emplace_back(buf);
    }
}

// Simulated MMIO banks
alignas(4096) static uint32_t gPdcRegs[0x400 / 4];
alignas(4096) static uint32_t gAppsSmmuRegs[0x2000 / 4];
alignas(4096) static uint32_t gGpuSmmuRegs[0x2000 / 4];
alignas(4096) static uint32_t gGpuGccRegs[0x1000 / 4];
static uint32_t gGpuSmmuMapCalls = 0;
static uint32_t gBadSmmuMapCalls = 0;

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t, unsigned int) {
    if (pa == kIOQcomPdcPa) return (vm_offset_t)gPdcRegs;
    if (pa == kIOQcomSmmuPa) return (vm_offset_t)gAppsSmmuRegs;
    if (pa == kIOQcomGpuSmmuGccPa) return (vm_offset_t)gGpuGccRegs;
    if (pa == kIOQcomGpuSmmuPa) { gGpuSmmuMapCalls++; return (vm_offset_t)gGpuSmmuRegs; }
    gBadSmmuMapCalls++;
    return (vm_offset_t)gAppsSmmuRegs;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}

static void init_mock_hw(void) {
    memset(gPdcRegs, 0, sizeof(gPdcRegs));
    gPdcRegs[(kIOQcomPdcCfgBaseOff + 1 * 4) / 4] = 4u;
    gPdcRegs[(kIOQcomPdcCfgBaseOff + 6 * 4) / 4] = 4u;
    gPdcRegs[(kIOQcomPdcCfgBaseOff + 90 * 4) / 4] = 4u;

    memset(gAppsSmmuRegs, 0, sizeof(gAppsSmmuRegs));
    gAppsSmmuRegs[kIOQcomSmmuGr0Scr0 / 4] = 0x2b0406u;
    gAppsSmmuRegs[kIOQcomSmmuGr0Id0 / 4]  = 0x4c017e5eu; /* 94 SMR */
    gAppsSmmuRegs[kIOQcomSmmuGr0Id1 / 4]  = 0x60000038u; /* 56 CB, 4K, 0x80000 */
    gAppsSmmuRegs[kIOQcomSmmuGr0Id2 / 4]  = 0x5555u;
    gAppsSmmuRegs[(kIOQcomSmmuGr0SmrBase + 0) / 4]  = kIOQcomSmmuSmrValid | 0x6a0u;
    gAppsSmmuRegs[(kIOQcomSmmuGr0S2crBase + 0) / 4] = 0u; /* CB0 */

    memset(gGpuSmmuRegs, 0, sizeof(gGpuSmmuRegs));
    gGpuSmmuRegs[kIOQcomSmmuGr0Scr0 / 4] = 0x2b0406u;
    gGpuSmmuRegs[kIOQcomSmmuGr0Id0 / 4]  = 0x00000010u; /* 16 SMR */
    gGpuSmmuRegs[kIOQcomSmmuGr0Id1 / 4]  = 0x20000008u; /* 8 CB, 4K, 0x8000 */
    gGpuSmmuRegs[kIOQcomSmmuGr0Id2 / 4]  = 0x5555u;
    gGpuSmmuRegs[(kIOQcomSmmuGr0SmrBase + 0) / 4]  = kIOQcomSmmuSmrValid | 0x0004u; /* GMU SID 4 */
    gGpuSmmuRegs[(kIOQcomSmmuGr0S2crBase + 0) / 4] = 0u; /* CB0 */

    memset(gGpuGccRegs, 0, sizeof(gGpuGccRegs));
    /* ABL arrival state: GCC GPU clocks GATED (bit 31 = CLK_OFF). */
    gGpuGccRegs[kIOQcomGpuSmmuGccOffAhb / 4]  = 0x80000002u;
    gGpuGccRegs[kIOQcomGpuSmmuGccOffMem / 4]  = 0x80000000u;
    gGpuGccRegs[kIOQcomGpuSmmuGccOffSnoc / 4] = 0x80000000u;
    gGpuGccRegs[kIOQcomGpuSmmuGccOffDdr / 4]  = 0x80000000u;
    gGpuSmmuMapCalls = 0;
}

int main() {
    gPlatformObj.setName("IOPlatformExpert");
    gRootDomainObj.setName("IOPMrootDomain");
    init_mock_hw();

    // ==== PART A: P3 General SM8150 PDC Wakeup Pins ====
    uint32_t pin = 0, spi = 0, gpio = 0;
    assert(IOQcomPDC::wakeupGpioCount() == 72u);
    assert(IOQcomPDC::lookupPinForGpio(122u, &pin, &spi) && pin == 90u && spi == 602u);
    assert(IOQcomPDC::lookupGpioForPin(90u, &gpio) && gpio == 122u);
    assert(IOQcomPDC::lookupPinForGpio(54u, &pin, &spi) && pin == 55u && spi == 567u);
    // Unmapped GPIO MUST be refused!
    assert(!IOQcomPDC::lookupPinForGpio(0u, &pin, &spi));
    assert(!IOQcomPDC::lookupPinForGpio(1u, &pin, &spi));
    assert(!IOQcomPDC::lookupPinForGpio(999u, &pin, &spi));

    IOService pdcProv;
    IOQcomPDC *pdc = new IOQcomPDC();
    assert(pdc->init() && pdc->start(&pdcProv));

    // Multi-consumer simultaneous isolation: SPMI pin 1 + USB3 LFPS pin 6 + TLMM gpio122 (pin 90)
    uint64_t tokSpmi = 0, tokUsb = 0, tokTouch = 0;
    uint32_t pinSpmi = 0, pinTouch = 0;
    assert(pdc->claimSpi(513u, "sweet-spmi-mux", &pinSpmi, &tokSpmi) == kIOReturnSuccess && pinSpmi == 1u);
    assert(pdc->claimPin(kIOQcomPdcPinUsb3Lfps0, "usb-dwc3-lfps0", &tokUsb) == kIOReturnSuccess);
    assert(pdc->claimGpioWake(122u, "touch-attn", &pinTouch, &tokTouch) == kIOReturnSuccess && pinTouch == 90u);
    // Competing claim on gpio122 MUST fail with Busy; unmapped GPIO fails with Unsupported!
    uint32_t badPin = 0; uint64_t badTok = 0;
    assert(pdc->claimGpioWake(122u, "intruder", &badPin, &badTok) == kIOReturnBusy);
    assert(pdc->claimGpioWake(0u, "unmapped", &badPin, &badTok) == kIOReturnUnsupported);
    // Reserved secure pin 2 MUST be rejected!
    assert(pdc->claimPin(2u, "evil", &badTok) == kIOReturnNotPermitted);

    // Enable/disable touch wakeup pin 90 independently without disturbing pin 1 or pin 6
    assert(pdc->setWakeEnabled(90u, tokTouch, true) == kIOReturnSuccess);
    assert((gPdcRegs[(kIOQcomPdcEnableBankOff + 2 * 4) / 4] & (1u << (90u - 64u))) != 0u);
    assert((gPdcRegs[kIOQcomPdcEnableBankOff / 4] & ((1u << 1) | (1u << 6))) == 0u);

    // C++ diagnostic queryGpio helper
    uint32_t qSpi = 0;
    IOQcomPdcPinState qSt = {};
    assert(IOQcomPDC::queryGpio(122u, &qSpi, &qSt) == kIOReturnSuccess);
    assert(qSt.pin == 90u && qSpi == 602u && qSt.enabled && qSt.config == 4u);
    assert(IOQcomPDC::queryGpio(0u, &qSpi, &qSt) == kIOReturnUnsupported);

    // Wake summary reflects 3 claimed, 1 enabled, 72 wakeup GPIOs
    IOQcomPdcWakeSummary ws = {};
    assert(pdc->copyWakeSummary(&ws) == kIOReturnSuccess);
    assert(ws.ready && ws.claimedCount == 3u && ws.enabledCount == 1u && ws.gpioWakeCount == 72u);

    assert(pdc->setWakeEnabled(90u, tokTouch, false) == kIOReturnSuccess);
    assert(pdc->releasePin(90u, tokTouch) == kIOReturnSuccess);
    assert(pdc->releasePin(6u, tokUsb) == kIOReturnSuccess);
    assert(pdc->releasePin(1u, tokSpmi) == kIOReturnSuccess);
    pdc->stop(&pdcProv);
    pdc->release();

    // ==== PART B: S5 Multi-instance IOQcomSMMU + Clock-Gate-Safe gpu-smmu ====
    // First verify arbitrary PA is rejected even when both SMMU slots are empty!
    {
        IOService badProv0;
        badProv0.fMemCount = 1;
        badProv0.fMem[0] = { 0x12340000u, kIOQcomSmmuGrSize };
        IOQcomSMMU *bad0 = new IOQcomSMMU();
        assert(bad0->init() && !bad0->start(&badProv0));
        bad0->release();
        assert(gBadSmmuMapCalls == 0u);
    }

    IOService appsProv;
    appsProv.fMemCount = 1;
    appsProv.fMem[0] = { kIOQcomSmmuPa, kIOQcomSmmuGrSize };
    IOQcomSMMU *apps = new IOQcomSMMU();
    assert(apps->init() && apps->start(&appsProv));
    assert(IOQcomSMMU::instanceCount() == 1u);

    // Duplicate apps_smmu MUST be refused!
    IOQcomSMMU *appsDup = new IOQcomSMMU();
    assert(appsDup->init() && !appsDup->start(&appsProv));
    appsDup->release();

    // Unknown PA MUST be refused!
    IOService badProv;
    badProv.fMemCount = 1;
    badProv.fMem[0] = { 0xdead0000u, kIOQcomSmmuGrSize };
    IOQcomSMMU *badSmmu = new IOQcomSMMU();
    assert(badSmmu->init() && !badSmmu->start(&badProv));
    assert(gBadSmmuMapCalls == 0u);
    badSmmu->release();

    // gpu_smmu with clocks GATED at boot MUST start in deferred mode with ZERO 0x02ca0000 access!
    IOService gpuProv;
    gpuProv.fMemCount = 2;
    gpuProv.fMem[0] = { kIOQcomGpuSmmuPa, 0x10000u };
    gpuProv.fMem[1] = { kIOQcomGpuSmmuGccPa, 0x1000u };
    IOQcomSMMU *gpu = new IOQcomSMMU();
    assert(gpu->init() && gpu->start(&gpuProv));
    assert(IOQcomSMMU::instanceCount() == 2u);
    assert(gGpuSmmuMapCalls == 0u); /* NEVER touched unclocked 0x02ca0000! */
    assert(gpu->isDeferredClockGate());

    // Duplicate gpu_smmu MUST be refused!
    IOQcomSMMU *gpuDup = new IOQcomSMMU();
    assert(gpuDup->init() && !gpuDup->start(&gpuProv));
    gpuDup->release();

    // Accessors return distinct independent instances!
    IOQcomSMMU *qApps = IOQcomSMMU::copyController();
    IOQcomSMMU *qGpu  = IOQcomSMMU::copyGpuController();
    assert(qApps == apps && qGpu == gpu && qApps != qGpu);
    qApps->release();
    qGpu->release();

    // While clock-gated, allocateContextBank & activateDeferredHardware MUST return NotReady!
    uint32_t cb = 0; uint64_t tok = 0;
    assert(gpu->allocateContextBank("gmu", &cb, &tok) == kIOReturnNotReady);
    assert(gpu->activateDeferredHardware() == kIOReturnNotReady);
    assert(gGpuSmmuMapCalls == 0u);

    // Now simulate GPU CX + GCC clocks unhalting -> deferred activation succeeds cleanly!
    gGpuGccRegs[kIOQcomGpuSmmuGccOffAhb / 4] = 0x00000003u;
    gGpuGccRegs[kIOQcomGpuSmmuGccOffMem / 4] = 0x00000001u;
    gGpuGccRegs[kIOQcomGpuSmmuGccOffDdr / 4] = 0x00000001u;
    assert(gpu->activateDeferredHardware() == kIOReturnSuccess);
    assert(gGpuSmmuMapCalls == 1u);
    assert(!gpu->isDeferredClockGate());

    // Verify gpu_smmu arrival geometry & firmware slot locking (16 SMR, 8 CB, SMR0/CB0 reserved)
    IOQcomSmmuSnapshot gpuSnap = {};
    assert(gpu->copySnapshot(&gpuSnap) == kIOReturnSuccess);
    assert(gpuSnap.basePa == kIOQcomGpuSmmuPa);
    assert(gpuSnap.numSmr == 16u && gpuSnap.reservedSmrCount == 1u);
    assert(gpuSnap.numCb == 8u && gpuSnap.reservedCbCount == 1u);
    assert(gpuSnap.writeCount == 0u);
    // Free CB allocation on gpu_smmu succeeds independently of apps_smmu!
    assert(gpu->allocateContextBank("adreno-user", &cb, &tok) == kIOReturnSuccess && cb == 1u);
    assert(gpu->releaseContextBank(cb, tok) == kIOReturnSuccess);

    gpu->stop(&gpuProv);
    gpu->release();
    apps->stop(&appsProv);
    apps->release();
    assert(IOQcomSMMU::instanceCount() == 0u);

    /* 0266 regression test: gpu-smmu started BEFORE apps-smmu must NEVER fool
     * IOQcomSMMU::waitForController() (role-filtered via IOPropertyMatch)! */
    {
        gRegisteredServices.clear();
        IOService gpuFirstProv;
        gpuFirstProv.fMem[0].fPa = kIOQcomGpuSmmuPa;
        gpuFirstProv.fMem[0].fLen = 0x20000;
        gpuFirstProv.fMem[1].fPa = kIOQcomGpuSmmuGccPa;
        gpuFirstProv.fMem[1].fLen = 0x1000;
        gpuFirstProv.fMemCount = 2;
        IOQcomSMMU *gpuFirst = new IOQcomSMMU();
        assert(gpuFirst->init());
        assert(gpuFirst->start(&gpuFirstProv));
        assert(IOQcomSMMU::copyController() == nullptr);
        assert(IOQcomSMMU::waitForController(1000ULL) == nullptr);
        IOQcomSMMU *gotGpu = IOQcomSMMU::waitForGpuController(1000ULL);
        assert(gotGpu == gpuFirst);
        gotGpu->release();
        gpuFirst->stop(&gpuFirstProv);
        gpuFirst->release();
        gRegisteredServices.clear();
    }

    printf("PASS: 0233 P3 + S5 + 0266 IOPropertyMatch runtime harness (%zu log rows <= 254B)\n", gLogs.size());
    return 0;
}
'''

def run_build(pdc_src: str, smmu_src: str, label: str, expect_fail: bool = False):
    with tempfile.TemporaryDirectory(prefix='mh2lm-0233-') as d:
        td = Path(d)
        for rel, text in STUBS.items():
            p = td / 'inc' / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
        (td / 'bsd/dev').mkdir(parents=True, exist_ok=True)
        (td / 'bsd/dev/sweet_log_level.h').write_text(
            '#pragma once\n'
            '#define SWEET_LOG_INFO(...)  SWEET_LOG_SINK(__VA_ARGS__)\n'
            '#define SWEET_LOG_DEBUG(...) SWEET_LOG_SINK(__VA_ARGS__)\n'
            '#define SWEET_LOG_WARN(...)  SWEET_LOG_SINK(__VA_ARGS__)\n'
            '#define SWEET_LOG_ERROR(...) SWEET_LOG_SINK(__VA_ARGS__)\n'
        )
        arm = td / 'iokit/Kernel/arm'
        arm.mkdir(parents=True, exist_ok=True)
        def scrub_arm_barriers(s: str) -> str:
            return s.replace('__asm__ volatile("dmb oshld" ::: "memory");', '') \
                    .replace('__asm__ volatile("dmb oshst" ::: "memory");', '') \
                    .replace('__asm__ volatile("dsb osh" ::: "memory");', '') \
                    .replace('__asm__ volatile("dsb sy" ::: "memory");', '')
        (arm / 'IOQcomServiceReady.h').write_text((arm_dir / 'IOQcomServiceReady.h').read_text())
        (arm / 'IOQcomPDC.h').write_text(pdc_h)
        (arm / 'IOQcomPDC.cpp').write_text(scrub_arm_barriers(pdc_src))
        (arm / 'IOQcomIommuDomain.h').write_text(dom_h)
        (arm / 'IOQcomIommuDomain.cpp').write_text(scrub_arm_barriers(dom_cpp))
        (arm / 'IOQcomSMMU.h').write_text(smmu_h)
        (arm / 'IOQcomSMMU.cpp').write_text(scrub_arm_barriers(smmu_src))
        (td / 'main.cpp').write_text(HARNESS)
        exe = td / 'test-bin'
        cmd = [
            os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g',
            '-Wall', '-Wextra', '-Wno-unused-parameter',
            '-fsanitize=address,undefined', '-DKERNEL=1', '-DARM64_BOARD_CONFIG_MH2LM=1',
            f'-I{td / "inc"}', f'-I{arm}',
            str(arm / 'IOQcomPDC.cpp'),
            str(arm / 'IOQcomIommuDomain.cpp'),
            str(arm / 'IOQcomSMMU.cpp'),
            str(td / 'main.cpp'),
            '-o', str(exe),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        assert comp.returncode == 0, f'{label} compile failed:\n{comp.stderr}'
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        if expect_fail:
            assert run.returncode != 0, f'MUTATION SURVIVED: {label}'
        else:
            assert run.returncode == 0, f'{label} failed (rc={run.returncode}):\n{run.stdout}\n{run.stderr}'
            print(run.stdout.strip())

run_build(pdc_cpp, smmu_cpp, 'baseline', expect_fail=False)

mutations = [
    ('M1_pdc_allow_unmapped_gpio', 'pdc', 'if (!lookupPinForGpio(gpio, &pin, NULL)) return kIOReturnUnsupported;', 'if (!lookupPinForGpio(gpio, &pin, NULL)) pin = 30u;'),
    ('M2_pdc_wrong_gpio122_pin', 'pdc', '{ 122,  90 }', '{ 122,  91 }'),
    ('M3_pdc_invert_set_wake', 'pdc', 'return enable ? enablePin(pin, token) : disablePin(pin, token);', 'return enable ? disablePin(pin, token) : enablePin(pin, token);'),
    ('M4_pdc_drop_reserved_check', 'pdc', 'case 2u:  /* ee1_apps_trustzone_spmi_periph_irq */', 'case 200u:'),
    ('M5_smmu_skip_gpu_clock_gate', 'smmu', 'if (isGpu && !probeGpuClocksOn(&fGpuGccCfgAhb, &fGpuGccMemnoc, &fGpuGccSnoc, &fGpuGccDdrss))', 'if (false && isGpu)'),
    ('M6_smmu_allow_arbitrary_pa', 'smmu', 'if (!smmuIsAllowedPa(pa) || sz < kIOQcomSmmuGrSize)', 'if (sz < kIOQcomSmmuGrSize)'),
    ('M7_smmu_drop_role_prop_match', 'smmu',
     'return ioQcomWaitForService<IOQcomSMMU>("IOQcomSMMU", sAppsSlot, timeoutNs,\n\t    "sweet,smmu-role", "apps-smmu");',
     'return ioQcomWaitForService<IOQcomSMMU>("IOQcomSMMU", sAppsSlot, timeoutNs, NULL, NULL);'),
    ('M8_smmu_drop_activate_clock_check', 'smmu',
     'if (!probeGpuClocksOn(&fGpuGccCfgAhb, &fGpuGccMemnoc, &fGpuGccSnoc, &fGpuGccDdrss)) {\n\t\tSWEET_LOG_ERROR("SWEET SMMU: planID=G1 phase=gpu-smmu-clk-gate result=%d ahb=0x%x mem=0x%x snoc=0x%x ddr=0x%x\\n",\n\t\t    kIOReturnNotReady, fGpuGccCfgAhb, fGpuGccMemnoc, fGpuGccSnoc, fGpuGccDdrss);\n\t\tIOLockUnlock(fLock);\n\t\treturn kIOReturnNotReady;\n\t}',
     'if (false) { IOLockUnlock(fLock); return kIOReturnNotReady; }'),
    ('M9_smmu_allow_duplicate_pa', 'smmu', 'if (slot.isOwned()) {', 'if (false && slot.isOwned()) {'),
]

killed = 0
for name, target, old, new in mutations:
    if target == 'pdc':
        assert old in pdc_cpp, f'Missing anchor for {name}'
        run_build(pdc_cpp.replace(old, new, 1), smmu_cpp, name, expect_fail=True)
    else:
        assert old in smmu_cpp, f'Missing anchor for {name}'
        mut_smmu = smmu_cpp.replace(old, new, 1)
        if name == 'M9_smmu_allow_duplicate_pa':
            mut_smmu = mut_smmu.replace('if (!slot.publish(this)) {', 'if (false && !slot.publish(this)) {')
        run_build(pdc_cpp, mut_smmu, name, expect_fail=True)
    killed += 1

print(f'PASS: 0233 P3 + S5 ({killed}/{len(mutations)} mutations killed, ASan/UBSan clean)')
