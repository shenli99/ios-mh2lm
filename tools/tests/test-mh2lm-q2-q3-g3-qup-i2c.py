#!/usr/bin/env python3
"""Host ASan/UBSan + mutation verification for Q2+Q3+G3:
  - tools/mk-mh2lm-mdss-adt.py --qupv3-2 ADT subtree
  - IOQcomQUPv3 wrapper + IOQcomGeniSEDevice ADT child nub (Q2)
  - IOQcomGeniI2C generic GENI I2C controller + IOQcomGPIDMA data/event engine (Q3+G3)
  - Non-invasive Synaptics S3618 (0x20) TouchComm v1 hardware I2C Write+Read probe

Usage: test-mh2lm-q2-q3-g3-qup-i2c.py EXTRACTED_XNU [BASE_ADT]
"""
from pathlib import Path
import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) not in (2, 3):
    sys.exit(__doc__)
xnu_root = Path(sys.argv[1]).resolve()
repo_root = xnu_root.parent.parent
tools_dir = repo_root / 'tools'

# ---- Static architectural invariants ----
qup_h = (xnu_root / 'iokit/Kernel/arm/IOQcomQUPv3.h').read_text()
qup_cpp = (xnu_root / 'iokit/Kernel/arm/IOQcomQUPv3.cpp').read_text()
i2c_h = (xnu_root / 'iokit/Kernel/arm/IOQcomGeniI2C.h').read_text()
i2c_cpp = (xnu_root / 'iokit/Kernel/arm/IOQcomGeniI2C.cpp').read_text()
gpi_h = (xnu_root / 'iokit/Kernel/arm/IOQcomGPIDMA.h').read_text()
gpi_cpp = (xnu_root / 'iokit/Kernel/arm/IOQcomGPIDMA.cpp').read_text()
kct = (xnu_root / 'iokit/KernelConfigTables.cpp').read_text()
files_arm64 = (xnu_root / 'iokit/conf/files.arm64').read_text()
tcm_c = (xnu_root / 'bsd/dev/sweet_touch_tcm.c').read_text()

for sym in ('class IOQcomGeniSEDevice', 'class IOQcomQUPv3', 'selectGsiMode(', 'acquireSeClocks(', 'releaseSeClocks('):
    assert sym in qup_h, f'missing {sym} in IOQcomQUPv3.h'
for sym in ('IODTCompareNubName(', 'publishAdtChildren(', 'kIOQcomGeniGsiEventAllMask', 'planID=Q2 phase=start'):
    assert sym in qup_cpp, f'missing {sym} in IOQcomQUPv3.cpp'
for sym in ('class IOQcomGeniI2C', 'sweet_geni_i2c_probe_s3618(', 'probeS3618Touch(', 'openSession(', 'closeSession('):
    assert sym in i2c_h, f'missing {sym} in IOQcomGeniI2C.h'
for sym in ('lookupClockTiming(', 'TLMMGPIOController::copyController()', 'openChannel(', 'planID=Q3 phase=start', 'planID=Q3G3 phase=probe'):
    assert sym in i2c_cpp, f'missing {sym} in IOQcomGeniI2C.cpp'
for sym in ('kIOQcomGpi2DataIova', 'writeDataBuffer(', 'prepareRxDataBuffer(', 'readDataBuffer(', 'resetChannels('):
    assert sym in gpi_h, f'missing {sym} in IOQcomGPIDMA.h'
for sym in ('IOQcomQUPv3', 'qcom,qupv3-geni-se', 'IOQcomGeniI2C', 'IOQcomGeniSEDevice', 'qcom,i2c-geni'):
    assert sym in kct, f'missing {sym} in KernelConfigTables.cpp'
for sym in ('IOQcomQUPv3.cpp', 'IOQcomGeniI2C.cpp'):
    assert sym in files_arm64, f'missing {sym} in files.arm64'
assert 'sweet_geni_i2c_open(' in tcm_c, 'missing Q4G4 GENI I2C hook in sweet_touch_tcm.c'

# ---- ADT --qupv3-2 derivation check ----
sys.path.insert(0, str(tools_dir))
import adt  # type: ignore

spec = importlib.util.spec_from_file_location('mk_adt', tools_dir / 'mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

if len(sys.argv) == 3:
    base_blob = Path(sys.argv[2]).read_bytes()
else:
    # Build minimal valid MH2LM ADT matching mk-mh2lm-mdss-adt.py preconditions
    r = adt.Node()
    r.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
    arm = adt.Node()
    arm.props = [('name', 0, b'arm-io\0'), ('ranges', 0, struct.pack('<QQQ', 0, 0x01000000, 0xff000000))]
    gic = adt.Node()
    gic.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
                 ('AAPL,phandle', 0, struct.pack('<I', 1)),
                 ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x100000))]
    arm.children.append(gic)
    r.children.append(arm)
    base_blob = adt.serialize(r)

no_qup_blob = mk_adt.derive(base_blob, dispcc=True)
no_qup_root, _ = adt.parse(no_qup_blob)
no_qup_arm = next(n for n in no_qup_root.children if n.name == 'arm-io')
assert not any(n.name == 'qupv3-2' for n in no_qup_arm.children), 'qupv3-2 must stay opt-in'

qup_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
qup_root, qup_end = adt.parse(qup_blob)
assert qup_end == len(qup_blob)
qup_arm = next(n for n in qup_root.children if n.name == 'arm-io')
qup_node = next(n for n in qup_arm.children if n.name == 'qupv3-2')
qprops = {k: v for k, _, v in qup_node.props}
assert qprops['compatible'] == b'qcom,qupv3-geni-se\0'
assert struct.unpack('<I', qprops['qcom,wrapper-id'])[0] == 2
qreg_addr, qreg_sz = struct.unpack('<QQ', qprops['reg'])
assert qreg_addr == 0x100000000 + 0x00cc0000 and qreg_sz == 0x6000
assert len(qup_node.children) == 1 and qup_node.children[0].name == 'se17-i2c'
se17_props = {k: v for k, _, v in qup_node.children[0].props}
assert se17_props['compatible'] == b'qcom,i2c-geni\0'
assert struct.unpack('<QQ', se17_props['reg']) == (0x00c80000, 0x4000)
assert struct.unpack('<I', se17_props['qcom,se-id'])[0] == 0
assert struct.unpack('<I', se17_props['clock-frequency'])[0] == 400000
assert struct.unpack('<I', se17_props['qcom,sda-gpio'])[0] == 55
assert struct.unpack('<I', se17_props['qcom,scl-gpio'])[0] == 56
assert struct.unpack('<I', se17_props['qcom,pin-func'])[0] == 1
assert struct.unpack('<I', se17_props['qcom,gpii'])[0] == 1
assert se17_props['qcom,dma-mode'] == b'gpi\0'
assert len(qup_node.children[0].children) == 1 and qup_node.children[0].children[0].name == 'synaptics-tcm'
tcm_props = {k: v for k, _, v in qup_node.children[0].children[0].props}
assert tcm_props['compatible'] == b'syna,tcm-i2c\0'
assert struct.unpack('<I', tcm_props['reg'])[0] == 0x20
assert struct.unpack('<I', tcm_props['reset-gpio'])[0] == 54
assert struct.unpack('<II', tcm_props['pwr-gpios']) == (59, 152)
assert struct.unpack('<I', tcm_props['irq-gpio'])[0] == 122
print('PASS: ADT --qupv3-2 derivation & opt-in preservation')

# ---- Stub headers + ASan/UBSan C++ test harness ----
STUBS = {
    'IOKit/IOReturn.h': r'''
#pragma once
#include <stdint.h>
typedef int32_t IOReturn;
enum : IOReturn {
    kIOReturnSuccess       = 0,
    kIOReturnError         = -536870212,
    kIOReturnNoMemory      = -536870211,
    kIOReturnNoResources   = -536870210,
    kIOReturnBadArgument   = -536870206,
    kIOReturnBusy          = -536870187,
    kIOReturnNotOpen       = -536870195,
    kIOReturnNotReady      = -536870184,
    kIOReturnUnsupported   = -536870201,
    kIOReturnNotFound      = -536870160,
    kIOReturnNotPermitted  = -536870174,
    kIOReturnTimeout       = -536870186,
    kIOReturnIOError       = -536870165,
    kIOReturnNotResponding = -536870181,
};
''',
    'IOKit/IOLib.h': r'''
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <vector>
#include <string>
extern std::vector<std::string> gLogs;
static inline void IOLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gLogs.emplace_back(buf);
}
static inline void IOSleep(unsigned ms) { (void)ms; }
static inline void IODelay(unsigned us) { (void)us; }
static inline void delay(int us) { (void)us; }
static inline void *IOMalloc(size_t sz) { return calloc(1, sz); }
static inline void IOFree(void *p, size_t sz) { (void)sz; free(p); }
''',
    'IOKit/IOLocks.h': r'''
#pragma once
#include <stdlib.h>
typedef int IOLock;
typedef int IOSimpleLock;
typedef int IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return (IOLock *)calloc(1, sizeof(IOLock)); }
static inline void IOLockFree(IOLock *l) { free(l); }
static inline void IOLockLock(IOLock *l) { (void)l; }
static inline void IOLockUnlock(IOLock *l) { (void)l; }
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return (IOSimpleLock *)calloc(1, sizeof(IOSimpleLock)); }
static inline void IOSimpleLockFree(IOSimpleLock *l) { free(l); }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { (void)l; return 0; }
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState s) { (void)l; (void)s; }
''',
    'libkern/c++/OSObject.h': r'''
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <string>
#include <map>
#include <vector>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, super)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
#define OSTypeAlloc(cls) (new cls())

class OSObject {
public:
    mutable int fRef = 1;
    virtual ~OSObject() = default;
    virtual void retain() const { fRef++; }
    virtual void release() const { if (--fRef <= 0) { const_cast<OSObject *>(this)->free(); delete this; } }
    virtual void free() {}
};

class OSString : public OSObject {
public:
    std::string fStr;
    static OSString *withCString(const char *s) {
        auto *o = new OSString(); o->fStr = s ? s : ""; return o;
    }
    const char *getCStringNoCopy() const { return fStr.c_str(); }
    bool isEqualTo(const char *s) const { return s && fStr == s; }
};

class OSData : public OSObject {
public:
    std::vector<uint8_t> fBytes;
    static OSData *withBytes(const void *p, unsigned len) {
        auto *d = new OSData();
        d->fBytes.assign((const uint8_t *)p, (const uint8_t *)p + len);
        return d;
    }
    unsigned getLength() const { return (unsigned)fBytes.size(); }
    const void *getBytesNoCopy() const { return fBytes.empty() ? nullptr : fBytes.data(); }
};

class OSDictionary : public OSObject {
public:
    std::map<std::string, OSObject *> fMap;
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary(); }
    void setObject(const char *k, OSObject *v) {
        auto it = fMap.find(k);
        if (it != fMap.end() && it->second) it->second->release();
        if (v) v->retain();
        fMap[k] = v;
    }
    OSObject *getObject(const char *k) const {
        auto it = fMap.find(k);
        return it == fMap.end() ? nullptr : it->second;
    }
    void free() override {
        for (auto &kv : fMap) if (kv.second) kv.second->release();
        fMap.clear();
    }
};

class OSIterator : public OSObject {
public:
    std::vector<OSObject *> fItems;
    size_t fIdx = 0;
    OSObject *getNextObject() {
        if (fIdx >= fItems.size()) return nullptr;
        return fItems[fIdx++];
    }
    void free() override {
        for (auto *o : fItems) if (o) o->release();
        fItems.clear();
    }
};
''',
    'libkern/c++/OSData.h': '#pragma once\n#include <libkern/c++/OSObject.h>\n',
    'libkern/c++/OSDictionary.h': '#pragma once\n#include <libkern/c++/OSObject.h>\n',
    'libkern/c++/OSIterator.h': '#pragma once\n#include <libkern/c++/OSObject.h>\n',
    'libkern/c++/OSString.h': '#pragma once\n#include <libkern/c++/OSObject.h>\n',
    'IOKit/IOMemoryDescriptor.h': r'''
#pragma once
#include <stdint.h>
#include <libkern/c++/OSObject.h>
class IODeviceMemory : public OSObject {
public:
    uint64_t fPa = 0, fLen = 0;
    IODeviceMemory(uint64_t pa = 0, uint64_t len = 0) : fPa(pa), fLen(len) {}
    uint64_t getPhysicalAddress() const { return fPa; }
    uint64_t getLength() const { return fLen; }
};
class IOMemoryMap : public OSObject {
public:
    uint64_t getLength() const { return 0; }
};
''',
    'IOKit/pwr_mgt/IOPM.h': r'''
#pragma once
#include <stdint.h>
typedef unsigned long IOPMPowerFlags;
enum : unsigned long { kIOPMPowerStateVersion1 = 1, kIOPMPowerOn = 2, kIOPMDeviceUsable = 0x8000, kIOPMAckImplied = 0 };
struct IOPMPowerState {
    unsigned long version, capabilityFlags, outputPowerCharacter, inputPowerRequirement;
    unsigned long staticPower, unbudgetedPower, powerToAttain, timeToAttain;
    unsigned long settleUpTime, timeToLower, settleDownTime, powerDomainBudget;
};
''',
    'IOKit/IOService.h': r'''
#pragma once
#include <mach/vm_param.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/c++/OSObject.h>
#include <vector>
#include <string>

typedef uint32_t IOOptionBits;
enum : IOOptionBits { kIOServiceSynchronous = 1u };
struct IORegistryPlane { const char *name; };
extern const IORegistryPlane *gIOPowerPlane;
extern const IORegistryPlane *gIODTPlane;

class IORegistryEntry : public OSObject {
public:
    std::string fName;
    OSDictionary *fProps = nullptr;
    IORegistryEntry *fPmParent = nullptr;
    std::vector<IORegistryEntry *> fDtChildren;
    std::vector<IODeviceMemory *> fDevMem;

    virtual bool init(OSDictionary *dict = nullptr) {
        if (fProps) fProps->release();
        fProps = OSDictionary::withCapacity(8);
        if (dict) {
            for (auto &kv : dict->fMap) fProps->setObject(kv.first.c_str(), kv.second);
        }
        return true;
    }
    void setName(const char *n) { fName = n ? n : ""; }
    const char *getName() const { return fName.c_str(); }
    void setProperty(const char *k, OSObject *v) {
        if (!fProps) fProps = OSDictionary::withCapacity(8);
        fProps->setObject(k, v);
    }
    OSObject *getProperty(const char *k) const {
        return fProps ? fProps->getObject(k) : nullptr;
    }
    OSDictionary *dictionaryWithProperties() const {
        OSDictionary *d = OSDictionary::withCapacity(8);
        if (fProps) for (auto &kv : fProps->fMap) d->setObject(kv.first.c_str(), kv.second);
        return d;
    }
    void addDtChild(IORegistryEntry *c) { if (c) { c->retain(); fDtChildren.push_back(c); } }
    OSIterator *getChildIterator(const IORegistryPlane *plane) const {
        auto *it = new OSIterator();
        if (plane == gIODTPlane) {
            for (auto *c : fDtChildren) { c->retain(); it->fItems.push_back(c); }
        }
        return it;
    }
    virtual bool inPlane(const IORegistryPlane *p) const {
        return (p == gIOPowerPlane) && (fPmParent != nullptr || fName == "IOPMrootDomain");
    }
    virtual IORegistryEntry *getParentEntry(const IORegistryPlane *p) const {
        return (p == gIOPowerPlane) ? fPmParent : nullptr;
    }
    virtual bool compareName(OSString *name, OSString **matched = nullptr) const {
        if (!name) return false;
        bool eq = (fName == name->getCStringNoCopy());
        if (eq && matched) { name->retain(); *matched = name; }
        return eq;
    }
    void free() override {
        if (fProps) { fProps->release(); fProps = nullptr; }
        for (auto *c : fDtChildren) if (c) c->release();
        fDtChildren.clear();
        for (auto *m : fDevMem) if (m) m->release();
        fDevMem.clear();
    }
};

class IOService : public IORegistryEntry {
public:
    bool fRegistered = false;
    bool fPmInit = false;
    IOService *fAttachedTo = nullptr;
    static IOService *sRootDomain;
    static bool sFailRegisterPowerDriver;

    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual bool attach(IOService *p) { fAttachedTo = p; return true; }
    virtual void detach(IOService *) { fAttachedTo = nullptr; }
    virtual void registerService(IOOptionBits = 0) { fRegistered = true; }
    static IOService *getPlatform() { return sPlatform; }
    static IOService *sPlatform;
    virtual IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) {
        return idx < fDevMem.size() ? fDevMem[idx] : nullptr;
    }
    void PMinit() { fPmInit = true; }
    void PMstop() { fPmInit = false; fPmParent = nullptr; }
    void joinPMtree(IOService *child) { if (child) child->fPmParent = this; }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) {
        return sFailRegisterPowerDriver ? kIOReturnError : kIOReturnSuccess;
    }
    static IOService *getPMRootDomain() { return sRootDomain; }
    static OSDictionary *serviceMatching(const char *className) {
        OSDictionary *d = OSDictionary::withCapacity(2);
        if (d && className) {
            OSString *s = OSString::withCString(className);
            d->setObject("IOProviderClass", s);
            s->release();
        }
        return d;
    }
    static IOService *waitForMatchingService(OSDictionary *matching, uint64_t timeout = UINT64_MAX) {
        (void)timeout;
        if (!matching) return nullptr;
        IOService *svc = new IOService();
        svc->init();
        return svc;
    }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
};
''',
    'IOKit/IODeviceTreeSupport.h': r'''
#pragma once
#include <IOKit/IOService.h>
static inline bool IODTCompareNubName(const IORegistryEntry *entry, OSString *name, OSString **matched = nullptr) {
    if (!entry || !name) return false;
    const char *want = name->getCStringNoCopy();
    if (strcmp(entry->getName(), want) == 0) {
        if (matched) { name->retain(); *matched = name; }
        return true;
    }
    OSData *compat = OSDynamicCast(OSData, entry->getProperty("compatible"));
    if (compat && compat->getLength() > 0) {
        const char *p = (const char *)compat->getBytesNoCopy();
        size_t rem = compat->getLength();
        while (rem > 0) {
            size_t len = strnlen(p, rem);
            if (len == strlen(want) && memcmp(p, want, len) == 0) {
                if (matched) { name->retain(); *matched = name; }
                return true;
            }
            if (len >= rem) break;
            p += len + 1;
            rem -= len + 1;
        }
    }
    return false;
}
''',
    'IOKit/IOPlatformExpert.h': r'''
#pragma once
#include <IOKit/IOService.h>
class IOPlatformExpert : public IOService {
public:
    static IOPlatformExpert *sPE;
};
static inline IOPlatformExpert *IOService_getPlatform() { return IOPlatformExpert::sPE; }
''',
    'IOKit/pwr_mgt/RootDomain.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'machine/machine_routines.h': '#pragma once\n',
    'mach/vm_param.h': r'''
#pragma once
#include <stdint.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
#define PAGE_SIZE 4096u
#define PAGE_MASK 4095u
#define trunc_page(x) ((vm_offset_t)((x) & ~(vm_offset_t)PAGE_MASK))
#define round_page(x) ((vm_offset_t)(((x) + PAGE_MASK) & ~(vm_offset_t)PAGE_MASK))
''',
    'vm/memory_types.h': '#pragma once\n#define VM_WIMG_IO 0u\n',
    'pexpert/arm64/tlmm_gpio.h': (xnu_root / 'pexpert/pexpert/arm64/tlmm_gpio.h').read_text(),
    'kern/thread_call.h': '#pragma once\ntypedef void *thread_call_t;\ntypedef void *thread_call_param_t;\n',
    'bsd/dev/sweet_log_level.h': r'''
#pragma once
#define SWEET_LOG_ERROR(fmt, ...) SWEET_LOG_SINK(fmt, ##__VA_ARGS__)
#define SWEET_LOG_WARN(fmt, ...)  SWEET_LOG_SINK(fmt, ##__VA_ARGS__)
#define SWEET_LOG_INFO(fmt, ...)  SWEET_LOG_SINK(fmt, ##__VA_ARGS__)
#define SWEET_LOG_DEBUG(fmt, ...) SWEET_LOG_SINK(fmt, ##__VA_ARGS__)
''',
}

# Remove ARM64 barrier asm on x86_64 host
def host_patch_barriers(src: str) -> str:
    return (src
            .replace('__asm__ volatile("dmb oshld" ::: "memory");', '__atomic_thread_fence(__ATOMIC_ACQUIRE);')
            .replace('__asm__ volatile("dmb oshst" ::: "memory");', '__atomic_thread_fence(__ATOMIC_RELEASE);')
            .replace('__asm__ volatile("dsb osh" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);'))

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <vector>
#include <deque>
#include <string>
#include <map>

#include "IOQcomQUPv3.h"
#include "IOQcomGeniI2C.h"
#include "IOQcomGPIDMA.h"
#include "IOQcomQupClock.h"
#include "IOQcomSMMU.h"
#include "TLMMGPIOController.h"
#include <IOKit/IOPlatformExpert.h>

std::vector<std::string> gLogs;
static IORegistryPlane sPmPlane{"IOPower"}, sDtPlane{"IODeviceTree"};
const IORegistryPlane *gIOPowerPlane = &sPmPlane;
const IORegistryPlane *gIODTPlane = &sDtPlane;
IOService *IOService::sRootDomain = nullptr;
IOService *IOService::sPlatform = nullptr;
bool IOService::sFailRegisterPowerDriver = false;
IOPlatformExpert *IOPlatformExpert::sPE = nullptr;

// ---- Simulated Hardware State ----
struct SimHw {
    // Clocks
    uint32_t clkRefCount = 0;
    uint32_t vote2 = 0;
    bool clocksHoldRequired = true;

    // SMMU
    uint32_t smmuCbAlloc = 0;
    uint32_t smmuSmrAlloc = 0;
    bool     smmuSidGpiBound = false;
    bool     smmuSidSeBound = false;
    uint32_t smmuGfsr = 0;
    uint32_t smmuCbFsr = 0;
    std::map<uint64_t, void *> iovaToVa;

    // TLMM GPIO 55/56
    struct PinState {
        struct tlmm_pin_config cfg;
        const char *owner = nullptr;
        uint32_t writes = 0;
    };
    std::map<unsigned, PinState> pins;
    bool failTlmmAcquire = false;

    // QUPv3_2 Wrapper (0x00cc0000) & SE17 (0x00c80000)
    alignas(4096) uint8_t wrapRegs[4096];
    alignas(4096) uint8_t se17Regs[16384];
    alignas(4096) uint8_t gpiiRegs[16384];

    uint32_t mmioWriteCount = 0;
    uint32_t cfg0Count = 0;
    uint32_t txGoWriteCount = 0;
    uint32_t txGoReadCount = 0;
    uint32_t rxSubmitOrder = 0;
    uint32_t txSubmitOrder = 0;
    uint32_t submitSeq = 0;
    uint8_t lastWriteFlags = 0;
    uint8_t lastReadFlags = 0;
    bool forceFailGpiOpen = false;
    bool injectNackNext = false;
    bool sawConfig0 = false;

    // Simulated Synaptics S3618 @ 0x20 state
    std::deque<std::vector<uint8_t>> s3618RxQueue;

    void reset() {
        clkRefCount = 0; vote2 = 0;
        smmuCbAlloc = 0; smmuSmrAlloc = 0; smmuSidGpiBound = false; smmuSidSeBound = false;
        smmuGfsr = 0; smmuCbFsr = 0;
        iovaToVa.clear();
        pins.clear();
        failTlmmAcquire = false;
        memset(wrapRegs, 0, sizeof(wrapRegs));
        memset(se17Regs, 0, sizeof(se17Regs));
        memset(gpiiRegs, 0, sizeof(gpiiRegs));

        // Wrapper HW version 0x20040000 (SM8150 QUPv3 v2.4)
        *(uint32_t *)(wrapRegs + 0x0004) = 0x20040000u;
        // SE17: FW proto=3 (I2C), ver=0x16, FIFO_DISABLE=1 (GSI_ONLY)
        *(uint32_t *)(se17Regs + 0x0068) = (3u << 8) | 0x16u;
        *(uint32_t *)(se17Regs + 0x0064) = 1u;

        // Pre-probe bit-bang pin configs on gpio55/gpio56
        for (unsigned p : {55u, 56u}) {
            PinState ps{};
            ps.cfg.func = 0; ps.cfg.pull = 3; ps.cfg.drive = 3;
            ps.cfg.output = 0; ps.cfg.high = 0;
            pins[p] = ps;
        }
        mmioWriteCount = 0;
        cfg0Count = 0;
        txGoWriteCount = 0;
        txGoReadCount = 0;
        rxSubmitOrder = 0;
        txSubmitOrder = 0;
        submitSeq = 0;
        lastWriteFlags = 0;
        lastReadFlags = 0;
        forceFailGpiOpen = false;
        injectNackNext = false;
        sawConfig0 = false;
        s3618RxQueue.clear();
    }

    void queueS3618Identify(uint8_t code) {
        // TouchComm v1: 4B header + continued read (24B payload -> 31B body)
        std::vector<uint8_t> hdr = { 0xa5, code, 24, 0 };
        std::vector<uint8_t> body(24 + 7, 0x5a);
        body[0] = 0xa5; body[1] = 0x03;
        uint8_t *pl = body.data() + 2;
        pl[0] = 1; // proto v1
        pl[1] = 1; // mode = application
        const char *part = "s3618-14.0.1";
        memset(pl + 2, 0, 16);
        memcpy(pl + 2, part, strlen(part));
        uint32_t bld = 3106505u;
        pl[18] = bld & 0xff; pl[19] = (bld >> 8) & 0xff;
        pl[20] = (bld >> 16) & 0xff; pl[21] = (bld >> 24) & 0xff;
        uint16_t maxw = 256u;
        pl[22] = maxw & 0xff; pl[23] = (maxw >> 8) & 0xff;
        body[24 + 2] = 0x5a;
        s3618RxQueue.push_back(hdr);
        s3618RxQueue.push_back(body);
    }
};
static SimHw gHw;

// ---- Stubs for IOQcomQupClock, IOQcomSMMU, TLMMGPIOController ----
OSDefineMetaClassAndStructors(IOQcomQupClock, IOService);
bool IOQcomQupClock::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomQupClock::start(IOService *p) { return IOService::start(p); }
bool IOQcomQupClock::willTerminate(IOService *p, IOOptionBits o) { return IOService::willTerminate(p, o); }
void IOQcomQupClock::stop(IOService *p) { IOService::stop(p); }
void IOQcomQupClock::free(void) { IOService::free(); }
IOReturn IOQcomQupClock::setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomQupClock::powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomQupClock::powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
static IOQcomQupClock *gClkObj = nullptr;
IOQcomQupClock *IOQcomQupClock::copyController(void) {
    if (!gClkObj) gClkObj = new IOQcomQupClock();
    gClkObj->retain();
    return gClkObj;
}
IOReturn IOQcomQupClock::acquireClocks(uint32_t mask, const char *, IOQcomQup2ClkSnapshot *out) {
    gHw.clkRefCount++;
    gHw.vote2 = mask;
    if (out) { memset(out, 0, sizeof(*out)); out->vote2 = gHw.vote2; }
    return kIOReturnSuccess;
}
IOReturn IOQcomQupClock::releaseClocks(uint32_t, const char *, IOQcomQup2ClkSnapshot *out) {
    if (gHw.clkRefCount > 0) gHw.clkRefCount--;
    if (gHw.clkRefCount == 0) gHw.vote2 = 0;
    if (out) { memset(out, 0, sizeof(*out)); out->vote2 = gHw.vote2; }
    return kIOReturnSuccess;
}

OSDefineMetaClassAndStructors(IOQcomSMMU, IOService);
bool IOQcomSMMU::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomSMMU::start(IOService *p) { return IOService::start(p); }
bool IOQcomSMMU::willTerminate(IOService *p, IOOptionBits o) { return IOService::willTerminate(p, o); }
void IOQcomSMMU::stop(IOService *p) { IOService::stop(p); }
void IOQcomSMMU::free(void) { IOService::free(); }
IOReturn IOQcomSMMU::setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomSMMU::powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomSMMU::powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
static IOQcomSMMU *gSmmuObj = nullptr;
static bool hostAllocPg(void *, uint64_t **va, uint64_t *pa, void **cookie) {
    void *p = nullptr;
    if (posix_memalign(&p, 4096, 4096) != 0) return false;
    memset(p, 0, 4096);
    *va = (uint64_t *)p; *pa = (uint64_t)(uintptr_t)p; *cookie = p;
    return true;
}
static void hostFreePg(void *, uint64_t *va, uint64_t, void *) { ::free(va); }
static void hostCleanPg(void *, const void *, size_t) {}
static const IOQcomIommuPageOps gHostPageOps = { nullptr, hostAllocPg, hostFreePg, hostCleanPg };
const IOQcomIommuPageOps *IOQcomSMMU::kernelPageOps(void) { return &gHostPageOps; }
IOQcomSMMU *IOQcomSMMU::copyController(void) {
    if (!gSmmuObj) gSmmuObj = new IOQcomSMMU();
    gSmmuObj->retain();
    return gSmmuObj;
}
IOReturn IOQcomSMMU::allocDmaBuffer(size_t sz, IOQcomSmmuDmaBuffer *out) {
    memset(out, 0, sizeof(*out));
    void *p = nullptr;
    if (posix_memalign(&p, 4096, sz) != 0) return kIOReturnNoMemory;
    memset(p, 0, sz);
    out->va = p; out->pa = (uint64_t)(uintptr_t)p; out->size = sz;
    return kIOReturnSuccess;
}
void IOQcomSMMU::freeDmaBuffer(IOQcomSmmuDmaBuffer *buf) {
    if (buf && buf->va) { ::free(buf->va); memset(buf, 0, sizeof(*buf)); }
}
IOReturn IOQcomSMMU::mapDmaBuffer(IOQcomIommuDomain *dom, uint32_t, uint64_t, uint64_t iova, uint32_t prot, IOQcomSmmuDmaBuffer *buf) {
    IOReturn rc = dom->map(iova, buf->pa, buf->size, prot);
    if (rc == kIOReturnSuccess) { buf->iova = iova; buf->mapped = true; gHw.iovaToVa[iova] = buf->va; }
    return rc;
}
IOReturn IOQcomSMMU::unmapDmaBuffer(IOQcomIommuDomain *dom, uint32_t, uint64_t, IOQcomSmmuDmaBuffer *buf) {
    if (buf && buf->mapped) {
        dom->unmap(buf->iova, buf->size);
        gHw.iovaToVa.erase(buf->iova);
        buf->mapped = false;
    }
    return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::allocateContextBank(const char *, uint32_t *cb, uint64_t *tok) {
    gHw.smmuCbAlloc++; *cb = 4; *tok = 0x1004; return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::releaseContextBank(uint32_t, uint64_t) {
    if (gHw.smmuCbAlloc) gHw.smmuCbAlloc--; return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::programContextBank(uint32_t, uint64_t, const IOQcomIommuContextRegs &) { return kIOReturnSuccess; }
IOReturn IOQcomSMMU::unprogramContextBank(uint32_t, uint64_t) { return kIOReturnSuccess; }
IOReturn IOQcomSMMU::allocateSmr(uint32_t sid, uint32_t, uint32_t, uint64_t, const char *, uint32_t *smr, uint64_t *tok) {
    gHw.smmuSmrAlloc++;
    if (sid == kIOQcomSmmuSidQup2Gpi) { *smr = 6; *tok = 0x2006; gHw.smmuSidGpiBound = true; }
    else if (sid == kIOQcomSmmuSidQup2Se) { *smr = 7; *tok = 0x2007; gHw.smmuSidSeBound = true; }
    else { *smr = 8; *tok = 0x2008; }
    return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::releaseSmr(uint32_t smr, uint64_t) {
    if (gHw.smmuSmrAlloc) gHw.smmuSmrAlloc--;
    if (smr == 6) gHw.smmuSidGpiBound = false;
    if (smr == 7) gHw.smmuSidSeBound = false;
    return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::programSmr(uint32_t, uint64_t) { return kIOReturnSuccess; }
IOReturn IOQcomSMMU::unprogramSmr(uint32_t, uint64_t) { return kIOReturnSuccess; }
IOReturn IOQcomSMMU::queryGlobalFault(IOQcomSmmuFaultStatus *out) {
    memset(out, 0, sizeof(*out)); out->gfsr = gHw.smmuGfsr; return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::queryContextFault(uint32_t, IOQcomSmmuCbFaultStatus *out) {
    memset(out, 0, sizeof(*out)); out->fsr = gHw.smmuCbFsr; return kIOReturnSuccess;
}

// TLMM stub
OSDefineMetaClassAndStructors(AGPIO, OSObject);
OSDefineMetaClassAndStructors(TLMMGPIOController, IOService);
bool TLMMGPIOController::start(IOService *p) { return IOService::start(p); }
void TLMMGPIOController::stop(IOService *p) { IOService::stop(p); }
void TLMMGPIOController::free(void) { IOService::free(); }
static TLMMGPIOController *gTlmmObj = nullptr;
TLMMGPIOController *TLMMGPIOController::getController(void) {
    if (!gTlmmObj) gTlmmObj = new TLMMGPIOController();
    return gTlmmObj;
}
TLMMGPIOController *TLMMGPIOController::copyController(void) {
    TLMMGPIOController *c = getController();
    if (c) c->retain();
    return c;
}
AGPIO *TLMMGPIOController::acquirePin(unsigned int pin, const char *owner) {
    if (gHw.failTlmmAcquire || !owner) return nullptr;
    auto it = gHw.pins.find(pin);
    if (it == gHw.pins.end() || it->second.owner != nullptr) return nullptr;
    it->second.owner = owner;
    AGPIO *h = new AGPIO();
    h->fController = this;
    h->fPin = pin;
    h->fOwner = owner;
    h->fValid = true;
    return h;
}
IOReturn AGPIO::getConfig(struct tlmm_pin_config *config) {
    if (!fValid || !config) return kIOReturnNotOpen;
    *config = gHw.pins[fPin].cfg;
    return kIOReturnSuccess;
}
IOReturn AGPIO::configure(unsigned int func, unsigned int pull, unsigned int drive, bool output, bool high) {
    if (!fValid) return kIOReturnNotOpen;
    auto &ps = gHw.pins[fPin];
    ps.cfg.func = func; ps.cfg.pull = pull; ps.cfg.drive = drive;
    ps.cfg.output = output ? 1 : 0; ps.cfg.high = high ? 1 : 0;
    ps.writes++;
    return kIOReturnSuccess;
}
void AGPIO::put(void) {
    if (fValid) {
        gHw.pins[fPin].owner = nullptr;
        fValid = false;
    }
    OSObject::release();
}
void AGPIO::free(void) {
    if (fValid) { gHw.pins[fPin].owner = nullptr; fValid = false; }
}

// ---- Simulated GPII 1 Execution Engine (hooks gpiWrite32 / ml_io_map) ----
static uint32_t gSimEvWpIdx = 0;
static uint32_t gSimTxRpIdx = 0;
static uint32_t gSimRxRpIdx = 0;

static void pushEvent(const IOQcomGpiTre &ere) {
    uint64_t evBase = *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt2BaseLo);
    uint32_t evLen  = *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt1Len);
    uint32_t cap = evLen / 16u;
    IOQcomGpiTre *ring = (IOQcomGpiTre *)gHw.iovaToVa[evBase];
    assert(ring != nullptr);
    ring[gSimEvWpIdx] = ere;
    gSimEvWpIdx = (gSimEvWpIdx + 1u) % cap;
    uint32_t newRpLo = (uint32_t)(evBase + (uint64_t)gSimEvWpIdx * 16u);
    *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt4RpLo) = newRpLo;
    *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffSrcIeobIrq) = 1u;
}

static void pushXferComplete(uint8_t chid, uint64_t lastTreIova, uint32_t len, uint16_t status = 0) {
    IOQcomGpiTre e{};
    e.dword[0] = (uint32_t)lastTreIova;
    e.dword[1] = (uint32_t)(lastTreIova >> 32);
    e.dword[2] = (1u << 24) | (len & 0xffffffu);
    e.dword[3] = ((uint32_t)chid << 24) | ((uint32_t)kIOQcomGpiEvXferComplete << 16) | status;
    pushEvent(e);
}

static void pushQupNotif(uint8_t chid, uint32_t mStat) {
    IOQcomGpiTre e{};
    e.dword[0] = mStat;
    e.dword[1] = 0x1234u;
    e.dword[2] = 0u;
    e.dword[3] = ((uint32_t)chid << 24) | ((uint32_t)kIOQcomGpiEvQupNotif << 16);
    pushEvent(e);
}

static void processTxDoorbell(uint32_t newWpLo) {
    // Must have clocks held, BOTH SID 0x07b6 + 0x07a3 bound, GSI mode selected, and gpio55/56 in qup17 mux!
    assert(gHw.clkRefCount > 0);
    assert(gHw.smmuSidGpiBound && gHw.smmuSidSeBound);
    assert((*(uint32_t *)(gHw.se17Regs + kIOQcomGeniDmaModeEnOff) & 1u) == 1u);
    assert((*(uint32_t *)(gHw.se17Regs + kIOQcomGeniGsiEventEnOff) & 0xfu) == 0xfu);
    assert(gHw.pins[55].cfg.func == 1u && gHw.pins[56].cfg.func == 1u);
    assert(gHw.pins[55].cfg.pull == TLMM_GPIO_PULL_NONE && gHw.pins[56].cfg.pull == TLMM_GPIO_PULL_NONE);

    uint64_t txBase = *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffCh0Cntxt + kIOQcomGpiOffCntxt2BaseLo);
    uint32_t txLen  = *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffCh0Cntxt + kIOQcomGpiOffCntxt1Len);
    uint32_t cap = txLen / 16u;
    uint32_t targetWp = (newWpLo - (uint32_t)txBase) / 16u;
    IOQcomGpiTre *txRing = (IOQcomGpiTre *)gHw.iovaToVa[txBase];

    uint8_t curOp = 0, curAddr = 0, curFlags = 0;
    uint32_t curRxLen = 0;
    bool haveGo = false;

    while (gSimTxRpIdx != targetWp) {
        uint64_t slotIova = txBase + (uint64_t)gSimTxRpIdx * 16u;
        IOQcomGpiTre t = txRing[gSimTxRpIdx];
        gSimTxRpIdx = (gSimTxRpIdx + 1u) % cap;
        uint32_t type = t.dword[3] & 0x00ff0000u;

        if (type == kIOQcomGpiTreI2cConfig0) {
            // Verify 400 kHz SM8150 timing: pack=3, tCycle=24, tHigh=5, tLow=12, clkDiv=2
            uint8_t pack   = (t.dword[0] >> 24) & 0xffu;
            uint8_t tCycle = (t.dword[0] >> 16) & 0xffu;
            uint8_t tHigh  = (t.dword[0] >> 8) & 0xffu;
            uint8_t tLow   = t.dword[0] & 0xffu;
            uint16_t clkDiv = t.dword[2] & 0xffffu;
            assert(pack == 3u && tCycle == 24u && tHigh == 5u && tLow == 12u && clkDiv == 2u);
            gHw.cfg0Count++;
            gHw.sawConfig0 = true;
        } else if (type == kIOQcomGpiTreI2cGo) {
            assert(gHw.sawConfig0);
            curOp    = t.dword[0] & 0xffu;
            curAddr  = (t.dword[0] >> 8) & 0x7fu;
            curFlags = (t.dword[0] >> 24) & 0xffu;
            curRxLen = t.dword[2] & 0xffffffu;
            haveGo   = true;
            if (curOp == kIOQcomGpiI2cOpRead) {
                gHw.txGoReadCount++;
                gHw.lastReadFlags = curFlags;
                // RX doorbell MUST have been rung BEFORE TX Go(READ)!
                assert(gHw.rxSubmitOrder > 0 && gHw.rxSubmitOrder < gHw.txSubmitOrder);

                uint64_t rxBase = *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffCh0Cntxt + kIOQcomGpiOffChStride + kIOQcomGpiOffCntxt2BaseLo);
                uint32_t rxRingLen = *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffCh0Cntxt + kIOQcomGpiOffChStride + kIOQcomGpiOffCntxt1Len);
                uint32_t rxCap = rxRingLen / 16u;
                IOQcomGpiTre *rxRing = (IOQcomGpiTre *)gHw.iovaToVa[rxBase];
                uint64_t rxSlotIova = rxBase + (uint64_t)gSimRxRpIdx * 16u;
                IOQcomGpiTre rxTre = rxRing[gSimRxRpIdx];
                gSimRxRpIdx = (gSimRxRpIdx + 1u) % rxCap;

                assert((rxTre.dword[3] & 0x00ff0000u) == kIOQcomGpiTreDmaBuffer);
                uint64_t bufIova = ((uint64_t)rxTre.dword[1] << 32) | rxTre.dword[0];
                uint32_t bufLen  = rxTre.dword[2] & 0xffffffu;
                assert(bufLen == curRxLen);
                uint8_t *dst = (uint8_t *)gHw.iovaToVa[bufIova];
                assert(dst != nullptr);

                if (gHw.injectNackNext || curAddr != 0x20u) {
                    gHw.injectNackNext = false;
                    pushQupNotif(0u, kIOQcomGeniI2cMGP1Nack);
                } else {
                    if (!gHw.s3618RxQueue.empty()) {
                        auto pkt = gHw.s3618RxQueue.front();
                        gHw.s3618RxQueue.pop_front();
                        memset(dst, 0x5a, bufLen);
                        memcpy(dst, pkt.data(), pkt.size() < bufLen ? pkt.size() : bufLen);
                    } else {
                        // Idle packet: a5 00 00 00
                        memset(dst, 0, bufLen);
                        dst[0] = 0xa5;
                    }
                    pushXferComplete(0u, slotIova, 0u);
                    pushXferComplete(1u, rxSlotIova, bufLen);
                }
            }
        } else if (type == kIOQcomGpiTreDmaBuffer) {
            assert(haveGo && curOp == kIOQcomGpiI2cOpWrite);
            gHw.txGoWriteCount++;
            gHw.lastWriteFlags = curFlags;
            uint64_t bufIova = ((uint64_t)t.dword[1] << 32) | t.dword[0];
            uint32_t bufLen  = t.dword[2] & 0xffffffu;
            uint8_t *src = (uint8_t *)gHw.iovaToVa[bufIova];
            assert(src != nullptr);

            if (gHw.injectNackNext || curAddr != 0x20u) {
                gHw.injectNackNext = false;
                pushQupNotif(0u, kIOQcomGeniI2cMGP1Nack);
            } else {
                // If TouchComm v1 CMD_IDENTIFY (02 00 00), enqueue 2 idle polls + 0x01 response!
                if (bufLen == 3u && src[0] == 0x02u && src[1] == 0x00u && src[2] == 0x00u) {
                    gHw.s3618RxQueue.push_back({ 0xa5, 0x00, 0x00, 0x00 });
                    gHw.s3618RxQueue.push_back({ 0xa5, 0x00, 0x00, 0x00 });
                    gHw.queueS3618Identify(0x01u);
                }
                pushXferComplete(0u, slotIova, bufLen);
            }
        }
    }
}

extern "C" {
vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t, unsigned int) {
    if (pa == 0x00cc0000u) return (vm_offset_t)gHw.wrapRegs;
    if (pa == 0x00c80000u) return (vm_offset_t)gHw.se17Regs;
    if (pa == 0x00c24000u) {
        if (gHw.forceFailGpiOpen) return 0;
        return (vm_offset_t)gHw.gpiiRegs;
    }
    return 0;
}
void ml_io_unmap(vm_offset_t, vm_size_t) {}
void flush_dcache(vm_offset_t, unsigned, int) {}
void sweet_log_flush_now(void) {}
}

// Intercept GPII writes via wrapper macro inside IOQcomGPIDMA.cpp (see build step below)
static void simOnGpiiWrite(uint32_t off, uint32_t val) {
    gHw.mmioWriteCount++;
    if (off == kIOQcomGpiOffEvCmd) {
        uint32_t op = (val >> 24) & 0xffu;
        uint32_t st = (op == kIOQcomGpiHwOpAllocate) ? 1u : 0u;
        uint32_t cfgOff = kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt0Cfg;
        uint32_t cur = *(uint32_t *)(gHw.gpiiRegs + cfgOff);
        if (op != kIOQcomGpiHwOpDealloc) {
            *(uint32_t *)(gHw.gpiiRegs + cfgOff) = (cur & ~(0xfu << 20)) | (st << 20);
        }
        if (op == kIOQcomGpiHwOpAllocate) gSimEvWpIdx = 0;
        *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffSrcEvIrq) |= 1u;
    } else if (off == kIOQcomGpiOffChCmd) {
        uint32_t op = (val >> 24) & 0xffu;
        uint32_t ch = val & 0xffu;
        uint32_t cfgOff = kIOQcomGpiOffCh0Cntxt + ch * kIOQcomGpiOffChStride + kIOQcomGpiOffCntxt0Cfg;
        uint32_t cur = *(uint32_t *)(gHw.gpiiRegs + cfgOff);
        uint32_t st = 0u;
        if (op == kIOQcomGpiHwOpAllocate || op == kIOQcomGpiHwOpReset) {
            st = (uint32_t)kIOQcomGpiChAllocated;
            if (ch == 0) gSimTxRpIdx = 0; else gSimRxRpIdx = 0;
            if (op == kIOQcomGpiHwOpReset) gHw.sawConfig0 = false;
        } else if (op == kIOQcomGpiHwOpStart) {
            st = (uint32_t)kIOQcomGpiChStarted;
        } else if (op == kIOQcomGpiHwOpStop) {
            st = (uint32_t)kIOQcomGpiChStopped;
        }
        if (op != kIOQcomGpiHwOpDealloc) {
            *(uint32_t *)(gHw.gpiiRegs + cfgOff) = (cur & ~(0xfu << 20)) | (st << 20);
        }
        *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffSrcChIrq) |= (1u << ch);
    } else if (off == kIOQcomGpiOffSrcEvIrqClr) {
        *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffSrcEvIrq) &= ~val;
    } else if (off == kIOQcomGpiOffSrcChIrqClr) {
        *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffSrcChIrq) &= ~val;
    } else if (off == kIOQcomGpiOffSrcIeobClr) {
        *(uint32_t *)(gHw.gpiiRegs + kIOQcomGpiOffSrcIeobIrq) &= ~val;
    } else if (off == kIOQcomGpiOffChDbBase + 8u) {
        gHw.rxSubmitOrder = ++gHw.submitSeq;
    } else if (off == kIOQcomGpiOffChDbBase + 0u) {
        gHw.txSubmitOrder = ++gHw.submitSeq;
        processTxDoorbell(val);
    }
}

static OSData *mkU32(uint32_t v) { return OSData::withBytes(&v, sizeof(v)); }
static OSData *mkReg(uint64_t pa, uint64_t sz) { uint64_t a[2] = {pa, sz}; return OSData::withBytes(a, sizeof(a)); }
static OSData *mkStrData(const char *s) { return OSData::withBytes(s, (unsigned)strlen(s) + 1u); }

static IOService *buildQup2Provider(uint32_t freqHz = 400000u, uint32_t gpii = 1u, const char *dmaMode = "gpi") {
    auto *prov = new IOService();
    prov->init();
    prov->setName("qupv3-2");
    OSData *dWrap = mkU32(2u); prov->setProperty("qcom,wrapper-id", dWrap); dWrap->release();
    OSData *dComp = mkStrData("qcom,qupv3-geni-se"); prov->setProperty("compatible", dComp); dComp->release();
    prov->fDevMem.push_back(new IODeviceMemory(0x00cc0000ULL, 0x6000ULL));

    auto *se17 = new IORegistryEntry();
    se17->init();
    se17->setName("se17-i2c");
    auto setP = [&](const char *k, OSData *d) { se17->setProperty(k, d); d->release(); };
    setP("compatible", mkStrData("qcom,i2c-geni"));
    setP("reg", mkReg(0x00c80000ULL, 0x4000ULL));
    setP("qcom,se-id", mkU32(0u));
    setP("clock-frequency", mkU32(freqHz));
    setP("qcom,sda-gpio", mkU32(55u));
    setP("qcom,scl-gpio", mkU32(56u));
    setP("qcom,pin-func", mkU32(1u));
    setP("qcom,gpii", mkU32(gpii));
    setP("qcom,dma-mode", mkStrData(dmaMode));
    prov->addDtChild(se17);
    se17->release();
    return prov;
}

int main() {
    auto *root = new IOService();
    root->init();
    root->setName("IOPMrootDomain");
    IOService::sRootDomain = root;
    IOPlatformExpert *pe = new IOPlatformExpert();
    pe->init();
    IOPlatformExpert::sPE = pe;
    IOService::sPlatform = pe;

    // Start IOQcomGPIDMA singleton
    gHw.reset();
    auto *gpiNub = new IOService(); gpiNub->init(); gpiNub->setName("gpi-dma2");
    auto *gpi = new IOQcomGPIDMA();
    assert(gpi->init());
    assert(gpi->start(gpiNub));
    assert(gHw.mmioWriteCount == 0);

    // ---- T1: ADT -> IOQcomQUPv3 Wrapper -> IOQcomGeniSEDevice -> IOQcomGeniI2C (0 writes at start) ----
    IOService *qupProv = buildQup2Provider();
    auto *qup = new IOQcomQUPv3();
    assert(qup->init());
    assert(qup->start(qupProv));
    assert(gHw.mmioWriteCount == 0);
    assert(qup->publishedChildCount() == 1u);

    IOQcomQupPowerPlaneState qpm{};
    assert(qup->copyPowerPlaneState(&qpm) == kIOReturnSuccess);
    assert(qpm.registryConnected && strcmp(qpm.parentName, "IOPMrootDomain") == 0);
    assert(qup->requestPowerPlaneTransition(0, &qpm) == kIOReturnUnsupported);

    // Build nub via initWithAdtNode and verify IONameMatch "qcom,i2c-geni"
    OSIterator *it = qupProv->getChildIterator(gIODTPlane);
    IORegistryEntry *dtSe17 = (IORegistryEntry *)it->getNextObject();
    assert(dtSe17 != nullptr);
    auto *seNub = new IOQcomGeniSEDevice();
    assert(seNub->initWithAdtNode(qup, dtSe17));
    it->release();
    OSString *matchStr = OSString::withCString("qcom,i2c-geni");
    assert(seNub->compareName(matchStr));
    matchStr->release();

    auto *i2c = new IOQcomGeniI2C();
    assert(i2c->init());
    assert(i2c->start(seNub));
    assert(gHw.mmioWriteCount == 0);
    assert(gHw.clkRefCount == 0);
    assert(gHw.pins[55].writes == 0 && gHw.pins[56].writes == 0);

    IOQcomGeniI2cPowerPlaneState ipm{};
    assert(i2c->copyPowerPlaneState(&ipm) == kIOReturnSuccess);
    assert(ipm.registryConnected);
    assert(i2c->requestPowerPlaneTransition(0, &ipm) == kIOReturnUnsupported);

    IOQcomGeniI2C *lookedUp = IOQcomGeniI2C::copyController(2u, 0u);
    assert(lookedUp == i2c);
    lookedUp->release();

    // Negative start tests: unsupported freq & secure GPII 0
    {
        IOService *badProv = buildQup2Provider(250000u, 1u, "gpi");
        OSIterator *bit = badProv->getChildIterator(gIODTPlane);
        auto *badNub = new IOQcomGeniSEDevice();
        assert(badNub->initWithAdtNode(qup, (IORegistryEntry *)bit->getNextObject()));
        bit->release();
        auto *badI2c = new IOQcomGeniI2C();
        assert(badI2c->init());
        assert(!badI2c->start(badNub));
        badI2c->release(); badNub->release(); badProv->release();
    }
    {
        IOService *badProv = buildQup2Provider(400000u, 0u, "gpi"); // TZ GPII 0 forbidden!
        OSIterator *bit = badProv->getChildIterator(gIODTPlane);
        auto *badNub = new IOQcomGeniSEDevice();
        assert(badNub->initWithAdtNode(qup, (IORegistryEntry *)bit->getNextObject()));
        bit->release();
        auto *badI2c = new IOQcomGeniI2C();
        assert(badI2c->init());
        assert(!badI2c->start(badNub));
        badI2c->release(); badNub->release(); badProv->release();
    }

    // ---- T2: Full Hardware GPI DMA I2C S3618 TouchComm v1 Probe ----
    gHw.queueS3618Identify(0x10u); // Unsolicited power-on report queued in S3618
    IOQcomGeniI2cProbeReport rep{};
    assert(i2c->probeS3618Touch(&rep) == kIOReturnSuccess);
    assert(rep.passed);
    assert(rep.session.wrapVer == 0x20040000u);
    assert(rep.session.seProto == 3u && rep.session.fifoDisable == 1u && rep.session.seWrites == 9u);
    assert(rep.txCount == 1u && rep.rxCount >= 5u);
    assert(rep.proto == 1u && rep.mode == 1u && rep.build == 3106505u && rep.maxWrite == 256u);
    assert(strcmp(rep.part, "s3618-14.0.1") == 0);
    assert(rep.clocksRestored && rep.pinsRestored);
    assert(gHw.cfg0Count == 1u); // Config0 sent ONCE for whole session!
    assert(gHw.clkRefCount == 0u && gHw.vote2 == 0u);
    assert(gHw.smmuCbAlloc == 0u && gHw.smmuSmrAlloc == 0u);
    // Verify gpio55/56 exact restore + released AGPIO
    assert(gHw.pins[55].owner == nullptr && gHw.pins[56].owner == nullptr);
    assert(gHw.pins[55].cfg.func == 0u && gHw.pins[55].cfg.pull == 3u && gHw.pins[55].cfg.drive == 3u);
    assert(gHw.pins[56].cfg.func == 0u && gHw.pins[56].cfg.pull == 3u && gHw.pins[56].cfg.drive == 3u);

    // Also test C entry point sweet_geni_i2c_probe_s3618()
    gHw.queueS3618Identify(0x10u);
    assert(sweet_geni_i2c_probe_s3618() == 0);

    // ---- T3: Combined Repeated-START transfer() + NACK Recovery + Re-Config0 ----
    IOQcomGeniI2cSessionInfo sInfo{};
    assert(i2c->openSession(&sInfo) == kIOReturnSuccess);
    uint32_t cfgBefore = gHw.cfg0Count;
    const uint8_t tx2[2] = { 0x02, 0x00 };
    uint8_t rx4[4] = { 0 };
    assert(i2c->transfer(0x20u, tx2, 2u, rx4, 4u) == kIOReturnSuccess);
    assert(gHw.lastWriteFlags == kIOQcomGeniI2cFlagStretch);
    assert(gHw.lastReadFlags == 0u);
    assert(gHw.cfg0Count == cfgBefore + 1u);

    // Inject NACK on non-existent address 0x55 -> must return NotResponding + reset channels + resend Config0 next!
    gHw.injectNackNext = true;
    assert(i2c->writeBytes(0x55u, tx2, 2u, false) == kIOReturnNotResponding);
    assert(!gHw.sawConfig0); // resetChannels cleared it
    uint32_t cfgAfterNack = gHw.cfg0Count;
    assert(i2c->readBytes(0x20u, rx4, 4u, false) == kIOReturnSuccess);
    assert(gHw.cfg0Count == cfgAfterNack + 1u); // Config0 re-emitted after reset!

    bool clkRest = false, pinRest = false;
    assert(i2c->closeSession(&clkRest, &pinRest) == kIOReturnSuccess);
    assert(clkRest && pinRest && gHw.clkRefCount == 0u);

    // ---- T4: Fail-Closed Guards (wrong SE proto, non-GSI FIFO, GPI open failure) ----
    // 4a: wrong SE proto (SPI=1 instead of I2C=3)
    *(uint32_t *)(gHw.se17Regs + 0x0068) = (1u << 8) | 0x16u;
    assert(i2c->openSession(&sInfo) == kIOReturnUnsupported);
    assert(gHw.clkRefCount == 0u && gHw.pins[55].owner == nullptr);
    *(uint32_t *)(gHw.se17Regs + 0x0068) = (3u << 8) | 0x16u;

    // 4b: non-GSI (FIFO_DISABLE=0)
    *(uint32_t *)(gHw.se17Regs + 0x0064) = 0u;
    assert(i2c->openSession(&sInfo) == kIOReturnUnsupported);
    assert(gHw.clkRefCount == 0u && gHw.pins[55].owner == nullptr);
    *(uint32_t *)(gHw.se17Regs + 0x0064) = 1u;

    // 4c: GPI DMA open failure -> must restore & release gpio55/56 and clocks!
    gHw.forceFailGpiOpen = true;
    assert(i2c->openSession(&sInfo) != kIOReturnSuccess);
    assert(gHw.clkRefCount == 0u && gHw.pins[55].owner == nullptr && gHw.pins[56].owner == nullptr);
    assert(gHw.pins[55].cfg.func == 0u && gHw.pins[56].cfg.func == 0u);
    gHw.forceFailGpiOpen = false;

    // ---- T5: Idempotent teardown + 254B log line budget ----
    assert(i2c->willTerminate(seNub, 0));
    i2c->stop(seNub);
    i2c->stop(seNub);
    i2c->release();
    seNub->release();

    assert(qup->willTerminate(qupProv, 0));
    qup->stop(qupProv);
    qup->stop(qupProv);
    qup->release();
    qupProv->release();

    assert(gpi->willTerminate(gpiNub, 0));
    gpi->stop(gpiNub);
    gpi->release();
    gpiNub->release();

    if (gClkObj) { gClkObj->release(); gClkObj = nullptr; }
    if (gSmmuObj) { gSmmuObj->release(); gSmmuObj = nullptr; }
    if (gTlmmObj) { gTlmmObj->release(); gTlmmObj = nullptr; }
    pe->release();
    root->release();

    assert(!gLogs.empty());
    for (const auto &line : gLogs) {
        if (line.size() > 254u) {
            fprintf(stderr, "LOG TOO LONG (%zu B): %s\n", line.size(), line.c_str());
            return 2;
        }
    }
    return 0;
}
'''

def run_build(label: str, patches: dict[str, tuple[str, str]]) -> int:
    with tempfile.TemporaryDirectory(prefix='q2q3g3-') as td:
        tmp = Path(td)
        inc = tmp / 'inc'
        for rel, content in STUBS.items():
            p = inc / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        # Copy headers needed by real sources
        arm_dir = xnu_root / 'iokit/Kernel/arm'
        src_dir = tmp / 'src'
        src_dir.mkdir()
        for name in (
            'IOQcomQUPv3.h', 'IOQcomQUPv3.cpp',
            'IOQcomGeniI2C.h', 'IOQcomGeniI2C.cpp',
            'IOQcomGPIDMA.h', 'IOQcomGPIDMA.cpp',
            'IOQcomGpiRing.h', 'IOQcomGpiRing.cpp',
            'IOQcomIommuDomain.h', 'IOQcomIommuDomain.cpp',
            'IOQcomQupClock.h', 'IOQcomSMMU.h', 'TLMMGPIOController.h',
        ):
            txt = (arm_dir / name).read_text()
            if name in patches:
                old, new = patches[name]
                assert old in txt, f'{label}: mutation target not found in {name}'
                txt = txt.replace(old, new, 1)
            txt = host_patch_barriers(txt)
            txt = txt.replace('#include "../../../bsd/dev/sweet_log_level.h"', '#include <bsd/dev/sweet_log_level.h>')
            if name == 'IOQcomGPIDMA.cpp':
                txt = txt.replace(
                    'gpiWrite32(fGpiiBase, off, val);',
                    'gpiWrite32(fGpiiBase, off, val); extern void simOnGpiiWriteHook(uint32_t, uint32_t); simOnGpiiWriteHook(off, val);'
                )
            (src_dir / name).write_text(txt)

        harness_src = HARNESS.replace(
            'static void simOnGpiiWrite(uint32_t off, uint32_t val)',
            'extern void simOnGpiiWriteHook(uint32_t off, uint32_t val)'
        )
        (src_dir / 'harness.cpp').write_text(harness_src)
        exe = tmp / 'test_q2_q3_g3'
        cmd = [
            'clang++', '-std=c++17', '-O1', '-g',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_MH2LM=1',
            f'-I{inc}', f'-I{src_dir}',
            str(src_dir / 'harness.cpp'),
            str(src_dir / 'IOQcomQUPv3.cpp'),
            str(src_dir / 'IOQcomGeniI2C.cpp'),
            str(src_dir / 'IOQcomGPIDMA.cpp'),
            str(src_dir / 'IOQcomGpiRing.cpp'),
            str(src_dir / 'IOQcomIommuDomain.cpp'),
            '-o', str(exe),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(f'[{label}] compile failed:\n{res.stderr}\n')
            return 99
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        if label == 'baseline-T1-T5' and run.returncode != 0:
            sys.stderr.write(f'[{label}] failed rc={run.returncode}:\n{run.stderr}\n')
        return run.returncode

rc = run_build('baseline-T1-T5', {})
assert rc == 0, f'baseline failed with rc={rc}'
print('PASS: Q2+Q3+G3 IOQcomQUPv3 + IOQcomGeniI2C + IOQcomGPIDMA (baseline-T1-T5)')

MUTATIONS = [
    ('M1_wrong_400k_clk_div', {
        'IOQcomGeniI2C.cpp': ('{  400000u, 2u,  5u, 12u, 24u },', '{  400000u, 7u,  5u, 12u, 24u },'),
    }),
    ('M2_skip_select_gsi_mode', {
        'IOQcomGeniI2C.cpp': ('rc = IOQcomQUPv3::selectGsiMode(fSeBase, &info.seWrites);', 'rc = kIOReturnSuccess; info.seWrites = 9u;'),
    }),
    ('M3_skip_pin_restore_on_close', {
        'IOQcomGeniI2C.cpp': (
            'IOReturn r = fSdaPin->configure(fSavedSda.func, fSavedSda.pull,\n\t\t\t    fSavedSda.drive, fSavedSda.output != 0, fSavedSda.high != 0);',
            'IOReturn r = kIOReturnSuccess;'
        ),
    }),
    ('M4_rx_after_tx_wrong_order', {
        'IOQcomGeniI2C.cpp': (
            'rc = fDma->submitRxTres(&rxTre, 1u);\n\tif (rc != kIOReturnSuccess) return rc;',
            '/* mutated: skip early RX submit */'
        ),
    }),
    ('M5_ignore_qup_notif_nack', {
        'IOQcomGeniI2C.cpp': (
            'if (ev.qupStatus & kIOQcomGeniI2cMGP1Nack) return kIOReturnNotResponding;',
            'if (false && (ev.qupStatus & kIOQcomGeniI2cMGP1Nack)) return kIOReturnNotResponding;'
        ),
    }),
    ('M6_allow_wrong_se_proto', {
        'IOQcomGeniI2C.cpp': (
            'if (seInfo.proto != kIOQcomGeniProtoI2c ||',
            'if (false ||'
        ),
    }),
]

for mname, mpatch in MUTATIONS:
    mrc = run_build(mname, mpatch)
    assert mrc != 0 and mrc != 99, f'SURVIVED mutation {mname} (rc={mrc})'
    print(f'KILLED mutation: {mname} (rc={mrc})')

print('ALL Q2+Q3+G3 IOQcomQUPv3 + IOQcomGeniI2C tests + 6/6 mutations PASSED')
