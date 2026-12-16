#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for 0227:
  - Active SMB5 USB51 ICL override (SWEET_CHARGER_SDP_USB51_MA / SWEET_CHARGER_ICL_HW_AUTO)
  - Pure ICL policy engine (bsd/dev/sweet_batt_icl.h)
  - USB enumeration/suspend/resume/disconnect current reporting (IOQcomDWC3 + sweet_usb.c)
  - SweetBattery active ICL integration & sweetbattctl=0 kill-switch
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-batt-icl-usb.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
dev = xnu / 'bsd/dev'
arm = xnu / 'iokit/Kernel/arm'

charger_h = (dev / 'sweet_charger.h').read_text()
charger_c = (dev / 'sweet_charger.c').read_text()
icl_h = (dev / 'sweet_batt_icl.h').read_text()
usb_c = (dev / 'sweet_usb.c').read_text()
dwc3_h = (arm / 'IOQcomDWC3.h').read_text()
dwc3_cpp = (arm / 'IOQcomDWC3.cpp').read_text()
batt_cpp = (arm / 'SweetBattery.cpp').read_text()

# ---- 1. Static invariants ----
assert 'SWEET_CHARGER_SDP_USB51_MA' in charger_h
assert 'SWEET_CHARGER_ICL_HW_AUTO' in charger_h
assert 'case SWEET_CHARGER_SDP_USB51_MA:' in charger_c
assert 'case SWEET_CHARGER_ICL_HW_AUTO:' in charger_c
assert 'SCB_ICL_MAX_FAILURES' in icl_h
assert 'sb_icl_quantize_usb51' in icl_h
assert 'sb_icl_decide' in icl_h
assert 'sb_icl_step' in icl_h
assert 'sweet_dwc3_notify_config(' in usb_c
assert 'ud_cfg_desc[8] * 2u' in usb_c
assert 'sweet_dwc3_get_usb_current' in dwc3_h
assert 'sweet_dwc3_set_current_sink' in dwc3_h
assert 'planID=L2-3c phase=usb-current' in dwc3_cpp
assert 'sweetbattctl' in batt_cpp
assert 'planID=BATT-ICL' in batt_cpp
assert 'sweet_dwc3_set_current_sink(NULL, NULL)' in batt_cpp
assert batt_cpp.count('sweet_dwc3_set_current_sink(NULL, NULL)') >= 3, \
    'SweetBattery must unregister USB sink in willTerminate, stop, and free'
assert 'static_assert((uint32_t)SB_USB_CUR_NONE == (uint32_t)kIOQcomDwc3UsbCurrentNone' in batt_cpp

# Single MMIO write site invariant in IOQcomDWC3.cpp preserved
dwc_writes = re.findall(r'(?<!const\s)volatile\s+uint32_t\s*\*', dwc3_cpp)
assert len(dwc_writes) == 1, f'IOQcomDWC3 must keep exactly 1 MMIO write site: {len(dwc_writes)}'
print('PASS: static 0227 SMB5 ICL, USB current reporting & SweetBattery invariants')

# ---- 2. Host ASan/UBSan test harness ----
STUBS = {
    'kern/clock.h': '''#pragma once
#include <stdint.h>
void clock_get_uptime(uint64_t *t);
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns);
''',
    'IOKit/IOLib.h': '''#pragma once
#include <stdint.h>
void IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
''',
    'IOKit/IOReturn.h': '''#pragma once
typedef int IOReturn;
#define kIOReturnSuccess     0
#define kIOReturnBadArgument (-1)
#define kIOReturnNotReady    (-2)
#define kIOReturnNoMemory    (-3)
#define kIOReturnBusy        (-4)
#define kIOReturnUnsupported (-5)
#define kIOReturnIOError     (-6)
''',
    'IOKit/IOLocks.h': '''#pragma once
#include <mutex>
struct IOLock { std::mutex m; };
struct IOSimpleLock { std::mutex m; };
typedef int IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return new IOLock(); }
static inline void IOLockFree(IOLock *l) { delete l; }
static inline void IOLockLock(IOLock *l) { l->m.lock(); }
static inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock(); }
static inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { l->m.lock(); return 0; }
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { l->m.unlock(); }
''',
    'IOKit/IOPlatformExpert.h': '#pragma once\n',
    'IOKit/pwr_mgt/IOPM.h': '''#pragma once
#include <stdint.h>
typedef unsigned long IOPMPowerFlags;
#define kIOPMPowerStateVersion1 1
#define kIOPMPowerOn            0x00000002
#define kIOPMDeviceUsable       0x00008000
#define kIOPMAckImplied         0
struct IOPMPowerState {
    unsigned long version;
    IOPMPowerFlags capabilityFlags, outputPowerCharacter, inputPowerRequirement;
    unsigned long staticPower, stateOrder, powerToAttain, timeToAttain;
    unsigned long settleUpTime, timeToLower, settleDownTime, powerDomainBudget;
};
''',
    'IOKit/pwr_mgt/RootDomain.h': '#pragma once\n',
    'libkern/c++/OSData.h': '#pragma once\n',
    'pexpert/pexpert.h': '''#pragma once
#include <stddef.h>
bool PE_parse_boot_argn(const char *arg, void *buf, int len);
''',
    'mach/vm_param.h': '''#pragma once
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
    'IOKit/IOService.h': '''#pragma once
#include <IOKit/IOReturn.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls) \\
    public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, super)
typedef uint32_t IOOptionBits;
struct IORegistryPlane {};
extern const IORegistryPlane *gIOPowerPlane;
class OSObject {
public:
    int fRef = 1;
    virtual ~OSObject() = default;
    virtual void retain() { fRef++; }
    virtual void release() { if (--fRef == 0) { free(); delete this; } }
    virtual void free() {}
};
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
    static IODeviceMemory *withRange(uint64_t pa, uint64_t len) {
        auto *m = new IODeviceMemory();
        m->fPa = pa; m->fLen = len;
        return m;
    }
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
    OSObject *getProperty(const char *k) const {
        auto it = fProps.find(k); return it == fProps.end() ? nullptr : it->second;
    }
    void setProperty(const char *k, OSObject *v) {
        auto it = fProps.find(k);
        if (it != fProps.end() && it->second) it->second->release();
        if (v) v->retain();
        fProps[k] = v;
    }
    void setProperty(const char *k, unsigned long long val, unsigned) {
        uint32_t v32 = (uint32_t)val;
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
    static IOService *gPmRoot;
    ~IOService() override { for (auto *m : fMem) if (m) m->release(); }
    void addDeviceMemory(uint64_t pa, uint64_t len) { fMem.push_back(IODeviceMemory::withRange(pa, len)); }
    virtual IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) { return idx < fMem.size() ? fMem[idx] : nullptr; }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void registerService(IOOptionBits = 0) {}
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
}

TEST_MAIN = r'''
#define ARM64_BOARD_CONFIG_MH2LM 1
#define ARM64_BOARD_CONFIG_SWEET 1
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "sweet_spmi.h"
#include "sweet_charger.h"
#include "sweet_batt_icl.h"
#include "IOQcomDWC3.h"

/* ---- Globals & MMIO / SPMI mocks ---- */
static IORegistryPlane gPlaneInst;
const IORegistryPlane *gIOPowerPlane = &gPlaneInst;
IOService *IOService::gPmRoot = nullptr;
static uint64_t gNowNs = 1000000000ULL;
static std::vector<std::string> gLogs;
static std::map<unsigned, uint8_t> gPmic;
static unsigned gSpmiWrites = 0;
static bool gDropWrite = false;
static int gForceSpmiErr = 0;

void clock_get_uptime(uint64_t *t) { *t = gNowNs; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n > 0 && n < 254);
    gLogs.emplace_back(buf);
}
bool PE_parse_boot_argn(const char *, void *, int) { return false; }
extern "C" int sweet_log_level_enabled(int) { return 1; }

/* Mock MMIO pages for IOQcomDWC3 */
alignas(16384) static uint8_t gGccPrim[16384];
alignas(16384) static uint8_t gGccRef[16384];
alignas(16384) static uint8_t gDwcCore[0x10000];
alignas(16384) static uint8_t gQscratch[16384];

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t, unsigned int) {
    if (pa == 0x0010f000ULL) return (vm_offset_t)gGccPrim;
    if (pa == 0x0018c000ULL) return (vm_offset_t)gGccRef;
    if (pa == 0x0a600000ULL) return (vm_offset_t)gDwcCore;
    if (pa == 0x0a6f8800ULL) return (vm_offset_t)gQscratch;
    return 0;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}

extern "C" int sweet_spmi_charger_read(unsigned sid, unsigned addr, uint8_t *out) {
    if (sid != 2u || !out) return SWEET_SPMI_INVALID;
    *out = gPmic[addr];
    return SWEET_SPMI_OK;
}
extern "C" int sweet_spmi_charger_update(unsigned sid, unsigned addr, unsigned mask,
    unsigned value, uint8_t *verified) {
    if (sid != 2u || !verified || !mask || (value & ~mask)) return SWEET_SPMI_INVALID;
    if (gForceSpmiErr) return gForceSpmiErr;
    uint8_t cur = gPmic[addr];
    uint8_t next = (uint8_t)((cur & ~mask) | (value & mask));
    if (next != cur) {
        gSpmiWrites++;
        if (!gDropWrite) gPmic[addr] = next;
    }
    *verified = gPmic[addr];
    return SWEET_SPMI_OK;
}
extern "C" int sweet_spmi_charger_pet_watchdog(void) { return SWEET_SPMI_OK; }

static int runChargerCmd(void *, enum sweet_charger_operation op, unsigned val, unsigned *out) {
    return sweet_charger_execute(op, val, gNowNs + 1000000000ULL, out);
}

static SweetBattSnapshot makeSnap(uint64_t sec, uint8_t usb, uint8_t apsd, uint8_t res) {
    SweetBattSnapshot s = {};
    s.valid = (1ULL << SB_REG_COUNT) - 1ULL;
    s.startedNs = s.completedNs = sec * 1000000000ULL;
    s.raw[SB_USB] = usb;
    s.raw[SB_APSD] = apsd;
    s.raw[SB_RESULT] = res;
    s.raw[SB_OVERRIDE] = gPmic[0x1342u];
    s.raw[SB_LOAD] = gPmic[0x1365u];
    s.raw[SB_MODE] = gPmic[0x1366u];
    s.raw[SB_ICL] = gPmic[0x1370u];
    s.raw[SB_TYPEC] = 0x40u;
    s.raw[SB_ATTACHED] = 0x2cu;
    s.raw[SB_MISC] = 0x28u;
    return s;
}

static void resetPmicAblArrival(void) {
    gPmic.clear();
    gSpmiWrites = 0;
    gDropWrite = false;
    gForceSpmiErr = 0;
    /* Exact MH2LM 0226 arrival registers on PC SDP */
    gPmic[0x1342u] = 0x00u; /* CMD_ICL_OVERRIDE = 0 */
    gPmic[0x1365u] = 0xa5u; /* USBIN_LOAD_CFG bit4=0 */
    gPmic[0x1366u] = 0x02u; /* USBIN_ICL_OPTIONS = USB51_MODE(1), USBIN_MODE_CHG(0) */
    gPmic[0x1370u] = 0x1eu; /* 1500 mA */
}

int main() {
    /* ---- A. Backend sweet_charger_execute tests ---- */
    resetPmicAblArrival();
    unsigned ver = 0xdeadbeefu;
    /* Invalid currents rejected, zero writes, *verified untouched */
    for (unsigned bad : {0u, 1u, 50u, 99u, 101u, 149u, 200u, 499u, 501u, 1000u, 1500u}) {
        assert(sweet_charger_execute(SWEET_CHARGER_SDP_USB51_MA, bad, gNowNs + 1000ULL, &ver) == SWEET_SPMI_INVALID);
        assert(ver == 0xdeadbeefu && gSpmiWrites == 0);
    }
    assert(sweet_charger_execute(SWEET_CHARGER_ICL_HW_AUTO, 0u, gNowNs + 1000ULL, &ver) == SWEET_SPMI_INVALID);
    assert(sweet_charger_execute(SWEET_CHARGER_ICL_HW_AUTO, 2u, gNowNs + 1000ULL, &ver) == SWEET_SPMI_INVALID);
    assert(sweet_charger_execute(SWEET_CHARGER_SDP_USB51_MA, 500u, 0ULL, &ver) == SWEET_CHARGER_EXPIRED);
    assert(sweet_charger_execute(SWEET_CHARGER_SDP_USB51_MA, 500u, gNowNs, &ver) == SWEET_CHARGER_EXPIRED);
    assert(gSpmiWrites == 0);

    /* Preserve upper unrelated bits across all four USB51 currents + HW_AUTO */
    gPmic[0x1366u] = 0xf8u;
    gPmic[0x1342u] = 0xe0u;
    gPmic[0x1365u] = 0xb5u; /* bit4 = 1 initially -> must clear */
    const unsigned currs[] = {100u, 150u, 500u, 900u};
    const uint8_t  opts[]  = {0x00u, 0x04u, 0x02u, 0x06u};
    for (unsigned i = 0; i < 4; ++i) {
        assert(sweet_charger_execute(SWEET_CHARGER_SDP_USB51_MA, currs[i], gNowNs + 1000ULL, &ver) == SWEET_SPMI_OK);
        assert(ver == currs[i]);
        assert(gPmic[0x1366u] == (uint8_t)(0xf8u | opts[i]));
        assert(gPmic[0x1342u] == 0xe1u);
        assert(gPmic[0x1365u] == 0xa5u);
    }
    assert(sweet_charger_execute(SWEET_CHARGER_ICL_HW_AUTO, 1u, gNowNs + 1000ULL, &ver) == SWEET_SPMI_OK);
    assert(ver == 1u);
    assert((gPmic[0x1366u] & 0x01u) == 0x01u && (gPmic[0x1366u] & 0xf8u) == 0xf8u);
    assert(gPmic[0x1342u] == 0xe0u);
    assert(gPmic[0x1365u] == 0xa5u);

    /* Drop write triggers SWEET_SPMI_VERIFY and preserves *verified */
    gDropWrite = true;
    ver = 0x1234u;
    assert(sweet_charger_execute(SWEET_CHARGER_SDP_USB51_MA, 500u, gNowNs + 1000ULL, &ver) == SWEET_SPMI_VERIFY);
    assert(ver == 0x1234u);
    gDropWrite = false;

    /* ---- B. Policy state machine T1..T10 ---- */
    /* T8: quantization never rounds up */
    assert(sb_icl_quantize_usb51(0u) == 100u);
    assert(sb_icl_quantize_usb51(50u) == 100u);
    assert(sb_icl_quantize_usb51(149u) == 100u);
    assert(sb_icl_quantize_usb51(150u) == 150u);
    assert(sb_icl_quantize_usb51(499u) == 150u);
    assert(sb_icl_quantize_usb51(500u) == 500u);
    assert(sb_icl_quantize_usb51(899u) == 500u);
    assert(sb_icl_quantize_usb51(900u) == 900u);
    assert(sb_icl_quantize_usb51(1500u) == 900u);

    /* T1: Boot on PC SDP (ABL arrival) before gadget -> 500 mA USB51; steady-state = 0 writes */
    resetPmicAblArrival();
    SweetBattIclState st = {};
    SweetBattIclDecision dec = {};
    gNowNs = 1000000000ULL;
    assert(sb_icl_step(st, makeSnap(1, 0x10u, 0x11u, 0x01u), gNowNs,
        SB_USB_CUR_NONE, 0u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
    assert(st.appliedMode == SB_ICL_MODE_USB51 && st.appliedMa == 500u && st.updates == 1u);
    assert(gPmic[0x1342u] == 0x01u && gPmic[0x1366u] == 0x02u && (gPmic[0x1365u] & 0x10u) == 0u);
    unsigned wAfterBoot = gSpmiWrites;
    assert(wAfterBoot == 1u); /* Only 0x1342 needed physical write! */
    gNowNs = 2000000000ULL;
    assert(sb_icl_step(st, makeSnap(2, 0x10u, 0x11u, 0x01u), gNowNs,
        SB_USB_CUR_NONE, 0u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
    assert(gSpmiWrites == wAfterBoot);

    /* T2: USB reset/connect -> 100mA, SS -> 150mA, SET_CONFIGURATION -> 500mA */
    gNowNs = 15000000000ULL;
    assert(sb_icl_step(st, makeSnap(15, 0x10u, 0x11u, 0x01u), gNowNs,
        SB_USB_CUR_UNCONFIGURED, 100u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
    assert(st.appliedMa == 100u && gPmic[0x1366u] == 0x00u && gPmic[0x1342u] == 0x01u);

    gNowNs = 15100000000ULL;
    assert(sb_icl_step(st, makeSnap(15, 0x10u, 0x11u, 0x01u), gNowNs,
        SB_USB_CUR_UNCONFIGURED, 150u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
    assert(st.appliedMa == 150u && gPmic[0x1366u] == 0x04u && gPmic[0x1342u] == 0x01u);

    gNowNs = 15300000000ULL;
    assert(sb_icl_step(st, makeSnap(15, 0x10u, 0x11u, 0x01u), gNowNs,
        SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
    assert(st.appliedMa == 500u && gPmic[0x1366u] == 0x02u && gPmic[0x1342u] == 0x01u);

    /* T3: USB suspend on SDP stays at 500mA (no USBIN_SUSPEND, no 100mA starvation); resume -> 500mA */
    gNowNs = 20000000000ULL;
    assert(sb_icl_step(st, makeSnap(20, 0x10u, 0x11u, 0x01u), gNowNs,
        SB_USB_CUR_SUSPENDED, 100u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
    assert(st.appliedMa == 500u && gPmic[0x1340u] == 0x00u);
    gNowNs = 25000000000ULL;
    assert(sb_icl_step(st, makeSnap(25, 0x10u, 0x11u, 0x01u), gNowNs,
        SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
    assert(st.appliedMa == 500u && gPmic[0x1366u] == 0x02u);

    /* T4: Hot-swap to DCP wall charger releases override to HW_AUTO; fresh DCP boot writes 0 */
    gNowNs = 30000000000ULL;
    assert(sb_icl_step(st, makeSnap(30, 0x10u, 0x01u, 0x08u), gNowNs,
        SB_USB_CUR_NONE, 0u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_RELEASED);
    assert(st.appliedMode == SB_ICL_MODE_HW_AUTO && gPmic[0x1342u] == 0x00u && (gPmic[0x1366u] & 1u) == 1u);
    {
        resetPmicAblArrival();
        SweetBattIclState wall = {};
        assert(sb_icl_step(wall, makeSnap(31, 0x10u, 0x01u, 0x08u), 31000000000ULL,
            SB_USB_CUR_NONE, 0u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(gSpmiWrites == 0u);
    }

    /* T5: FLOAT with configured USB gadget follows USB; FLOAT without USB or with DWC3 suspend releases to HW_AUTO */
    resetPmicAblArrival();
    {
        SweetBattIclState fl = {};
        assert(sb_icl_step(fl, makeSnap(40, 0x10u, 0x01u, 0x10u), 40000000000ULL,
            SB_USB_CUR_NONE, 0u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(gSpmiWrites == 0u);
        gNowNs = 41000000000ULL;
        assert(sb_icl_step(fl, makeSnap(41, 0x10u, 0x01u, 0x10u), gNowNs,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
        assert(fl.appliedMode == SB_ICL_MODE_USB51 && fl.appliedMa == 500u);
        /* Wall brick (FLOAT) with DWC3 suspended must release override to HW_AUTO, not clamp to 100mA */
        gNowNs = 42000000000ULL;
        assert(sb_icl_step(fl, makeSnap(42, 0x10u, 0x21u, 0x10u), gNowNs,
            SB_USB_CUR_SUSPENDED, 100u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_RELEASED);
        assert(fl.appliedMode == SB_ICL_MODE_HW_AUTO && gPmic[0x1342u] == 0x00u);
    }

    /* T5b: UNKNOWN (VBUS rise before APSD completes) with DWC3 UNCONFIGURED/SUSPENDED must KEEP (0 writes) */
    resetPmicAblArrival();
    {
        SweetBattIclState uk = {};
        assert(sb_icl_step(uk, makeSnap(43, 0x10u, 0x00u, 0x00u), 43000000000ULL,
            SB_USB_CUR_UNCONFIGURED, 100u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(sb_icl_step(uk, makeSnap(44, 0x10u, 0x00u, 0x00u), 44000000000ULL,
            SB_USB_CUR_SUSPENDED, 100u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(gSpmiWrites == 0u && gPmic[0x1342u] == 0x00u);
    }

    /* T6: Unplug releases active USB51 override once, then 0 writes while unplugged */
    resetPmicAblArrival();
    {
        SweetBattIclState up = {};
        gNowNs = 50000000000ULL;
        assert(sb_icl_step(up, makeSnap(50, 0x10u, 0x11u, 0x01u), gNowNs,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
        gNowNs = 52000000000ULL;
        assert(sb_icl_step(up, makeSnap(52, 0x00u, 0x00u, 0x00u), gNowNs,
            SB_USB_CUR_NONE, 0u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_RELEASED);
        assert(gPmic[0x1342u] == 0x00u && (gPmic[0x1366u] & 1u) == 1u);
        unsigned wUnplug = gSpmiWrites;
        gNowNs = 55000000000ULL;
        assert(sb_icl_step(up, makeSnap(55, 0x00u, 0x00u, 0x00u), gNowNs,
            SB_USB_CUR_NONE, 0u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(gSpmiWrites == wUnplug);
    }

    /* T7: Kill-switch (sweetbattctl=0) & stopping -> 0 commands */
    resetPmicAblArrival();
    {
        SweetBattIclState ks = {};
        assert(sb_icl_step(ks, makeSnap(60, 0x10u, 0x11u, 0x01u), 60000000000ULL,
            SB_USB_CUR_CONFIGURED, 500u, false, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(sb_icl_step(ks, makeSnap(60, 0x10u, 0x11u, 0x01u), 60000000000ULL,
            SB_USB_CUR_CONFIGURED, 500u, true, true, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(gSpmiWrites == 0u);
    }

    /* T9: Hardware drift reprograms, bounded at SCB_ICL_MAX_FAILURES -> latches failed=true */
    resetPmicAblArrival();
    {
        SweetBattIclState dr = {};
        gNowNs = 70000000000ULL;
        assert(sb_icl_step(dr, makeSnap(70, 0x10u, 0x11u, 0x01u), gNowNs,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
        /* Rogue HW clears 0x1342 three times in a row */
        gPmic[0x1342u] = 0x00u; gNowNs = 71000000000ULL;
        assert(sb_icl_step(dr, makeSnap(71, 0x10u, 0x11u, 0x01u), gNowNs,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
        assert(dr.failures == 1u && !dr.failed);
        gPmic[0x1342u] = 0x00u; gNowNs = 72000000000ULL;
        assert(sb_icl_step(dr, makeSnap(72, 0x10u, 0x11u, 0x01u), gNowNs,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_APPLIED);
        assert(dr.failures == 2u && !dr.failed);
        gPmic[0x1342u] = 0x00u; gNowNs = 73000000000ULL;
        assert(sb_icl_step(dr, makeSnap(73, 0x10u, 0x11u, 0x01u), gNowNs,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_ERROR);
        assert(dr.failed && dr.failures == 3u);
        unsigned wFailed = gSpmiWrites;
        gNowNs = 74000000000ULL;
        assert(sb_icl_step(dr, makeSnap(74, 0x10u, 0x11u, 0x01u), gNowNs,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(gSpmiWrites == wFailed);
    }

    /* T10: SPMI error latches failed after 3 consecutive errors */
    resetPmicAblArrival();
    {
        SweetBattIclState er = {};
        gForceSpmiErr = SWEET_SPMI_IO;
        gNowNs = 80000000000ULL;
        for (unsigned i = 0; i < 3; ++i) {
            assert(sb_icl_step(er, makeSnap(80 + i, 0x10u, 0x11u, 0x01u), gNowNs + i * 1000000000ULL,
                SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_ERROR);
        }
        assert(er.failed && er.lastError == SWEET_SPMI_IO);
        gForceSpmiErr = 0;
        assert(sb_icl_step(er, makeSnap(85, 0x10u, 0x11u, 0x01u), 85000000000ULL,
            SB_USB_CUR_CONFIGURED, 500u, true, false, runChargerCmd, nullptr, &dec) == SB_ICL_STEP_IDLE);
        assert(gSpmiWrites == 0u);
    }

    /* ---- C. Real IOQcomDWC3 USB current reporting T11..T13 ---- */
    memset(gGccPrim, 0, sizeof(gGccPrim));
    memset(gGccRef, 0, sizeof(gGccRef));
    memset(gDwcCore, 0, sizeof(gDwcCore));
    memset(gQscratch, 0, sizeof(gQscratch));
    *(uint32_t *)(gGccPrim + kIOQcomDwc3GccOffGdscr) = kIOQcomDwc3GdscrPwrOn;
    *(uint32_t *)(gDwcCore + kIOQcomDwc3OffGsnpsid) = 0x33313130u;

    IOService rootDom;
    rootDom.setName("IOPMrootDomain");
    IOService::gPmRoot = &rootDom;

    IOService prov;
    prov.setName("usb-dwc3");
    uint32_t abi = kIOQcomDwc3AbiVersion;
    OSData *abiData = OSData::withBytes(&abi, sizeof(abi));
    prov.setProperty("sweet,dwc3-abi", abiData);
    abiData->release();
    prov.addDeviceMemory(0x0a600000ULL, 0x0000d000ULL);
    prov.addDeviceMemory(0x0a6f8800ULL, 0x00000100ULL);
    prov.addDeviceMemory(0x088e2000ULL, 0x00000400ULL);
    prov.addDeviceMemory(0x0010f000ULL, 0x00001000ULL);
    prov.addDeviceMemory(0x0018c000ULL, 0x00001000ULL);

    auto *dwc = new IOQcomDWC3();
    assert(dwc->init(nullptr) && dwc->start(&prov));

    struct SinkEvent { uint32_t st, ma; };
    std::vector<SinkEvent> events;
    auto sinkFn = [](void *ctx, uint32_t st, uint32_t ma) {
        static_cast<std::vector<SinkEvent> *>(ctx)->push_back({st, ma});
    };
    sweet_dwc3_set_current_sink(sinkFn, &events);

    /* T11: bus reset -> unconf 100mA -> SET_CONFIGURATION(1) -> conf 500mA */
    sweet_dwc3_notify_link(1u, 0x20000u);
    sweet_dwc3_notify_config(0, 100u, 0x20000u);
    assert(events.size() == 1 && events.back().st == kIOQcomDwc3UsbCurrentUnconfigured && events.back().ma == 100u);
    sweet_dwc3_notify_config(1, 500u, 0x20000u);
    assert(events.size() == 2 && events.back().st == kIOQcomDwc3UsbCurrentConfigured && events.back().ma == 500u);

    /* T12: suspend -> 100mA, resume -> restores configured 500mA! */
    sweet_dwc3_notify_link(2u, 0xe40c0u);
    assert(events.size() == 3 && events.back().st == kIOQcomDwc3UsbCurrentSuspended && events.back().ma == 100u);
    sweet_dwc3_notify_link(1u, 0x20000u);
    assert(events.size() == 4 && events.back().st == kIOQcomDwc3UsbCurrentConfigured && events.back().ma == 500u);

    uint32_t curSt = 99u, curMa = 99u;
    assert(sweet_dwc3_get_usb_current(&curSt, &curMa) == 0 && curSt == kIOQcomDwc3UsbCurrentConfigured && curMa == 500u);
    IOQcomDwc3Snapshot snap;
    assert(dwc->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.usbConfigured && snap.usbCurrentState == kIOQcomDwc3UsbCurrentConfigured && snap.usbMaxMa == 500u);

    /* T13: disconnect -> NONE 0mA; unregister sink stops callbacks */
    sweet_dwc3_notify_link(0u, 0x0u);
    assert(events.size() == 5 && events.back().st == kIOQcomDwc3UsbCurrentNone && events.back().ma == 0u);
    sweet_dwc3_set_current_sink(nullptr, nullptr);
    sweet_dwc3_notify_config(1, 500u, 0x20000u);
    assert(events.size() == 5);

    dwc->stop(&prov);
    dwc->release();

    printf("PASS: 0227 SMB5 active ICL + IOQcomDWC3 USB current reporting T1..T13 (%zu log rows <= 254B)\n", gLogs.size());
    return 0;
}
'''


def build_and_run(charger_src, icl_src, dwc3_src, expect_pass=True, label='baseline'):
    with tempfile.TemporaryDirectory(prefix='mh2lm-batt-icl-') as td:
        d = Path(td)
        inc = d / 'inc'
        for rel, content in STUBS.items():
            p = inc / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        # Copy needed bsd/dev headers
        dev_dir = d / 'dev'
        dev_dir.mkdir()
        for fn in ('sweet_spmi.h', 'sweet_charger.h', 'sweet_battery_runtime.h',
                   'sweet_charge_basic.h', 'sweet_log_level.h'):
            (dev_dir / fn).write_text((dev / fn).read_text())
        (dev_dir / 'sweet_batt_icl.h').write_text(icl_src)
        (dev_dir / 'sweet_charger.c').write_text(charger_src)

        arm_dir = d / 'arm'
        arm_dir.mkdir()
        (arm_dir / 'IOQcomDWC3.h').write_text(dwc3_h)
        # Fix relative include path in IOQcomDWC3.cpp for sandbox layout
        dwc3_fixed = dwc3_src.replace('../../../bsd/dev/sweet_log_level.h', 'sweet_log_level.h')
        (arm_dir / 'IOQcomDWC3.cpp').write_text(dwc3_fixed)

        (d / 'main.cpp').write_text(TEST_MAIN)
        bin_path = d / 'test'
        cxx = os.environ.get('CXX', 'clang++')
        cmd = [
            cxx, '-std=c++17', '-O1', '-g', '-Wall', '-Werror',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_MH2LM=1', '-DARM64_BOARD_CONFIG_SWEET=1',
            '-I', str(inc), '-I', str(dev_dir), '-I', str(arm_dir),
            str(d / 'main.cpp'),
            str(arm_dir / 'IOQcomDWC3.cpp'),
            '-x', 'c++', str(dev_dir / 'sweet_charger.c'),
            '-o', str(bin_path),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        if comp.returncode != 0:
            if not expect_pass:
                return True
            sys.stderr.write(comp.stdout + comp.stderr)
            raise RuntimeError(f'{label} compile failed')
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1')
        run = subprocess.run([str(bin_path)], env=env, capture_output=True, text=True)
        if expect_pass:
            if run.returncode != 0:
                sys.stderr.write(run.stdout + run.stderr)
                raise RuntimeError(f'{label} failed rc={run.returncode}')
            print(run.stdout.strip())
            return True
        if run.returncode == 0:
            raise RuntimeError(f'SURVIVED MUTATION: {label}')
        return True


build_and_run(charger_c, icl_h, dwc3_cpp, expect_pass=True, label='baseline')

# ---- 3. Mutation tests (8/8 must be killed) ----
MUTATIONS = [
    ('M1_wrong_usb51_override_bit', 'charger',
     'const unsigned codes[]     = {opts,    0x01u,   0x00u};',
     'const unsigned codes[]     = {opts,    0x00u,   0x00u};'),
    ('M2_wrong_usb51_500ma_opts', 'charger',
     'case 500u: opts = 0x02u; break;',
     'case 500u: opts = 0x03u; break;'),
    ('M3_allow_invalid_sdp_ma', 'charger',
     'default: return SWEET_SPMI_INVALID;\n  }\n  const unsigned registers[] = {0x1366u',
     'default: opts = 0x02u; break;\n  }\n  const unsigned registers[] = {0x1366u'),
    ('M4_skip_dcp_release', 'icl',
     'if (src == SB_SOURCE_DCP || src == SB_SOURCE_CDP || src == SB_SOURCE_OCP ||',
     'if (src == SB_SOURCE_CDP || src == SB_SOURCE_OCP ||'),
    ('M5_skip_unplug_release', 'icl',
     'if (c.appliedMode == SB_ICL_MODE_USB51 || hwOverridden) {\n\t\t\td.mode = SB_ICL_MODE_HW_AUTO;\n\t\t}\n\t\treturn d;',
     'if (false && (c.appliedMode == SB_ICL_MODE_USB51 || hwOverridden)) {\n\t\t\td.mode = SB_ICL_MODE_HW_AUTO;\n\t\t}\n\t\treturn d;'),
    ('M6_ignore_killswitch', 'icl',
     'if (!enabled || stopping || c.failed) {',
     'if (stopping || c.failed) {'),
    ('M7_unbounded_drift_fight', 'icl',
     'if (++c.failures >= SCB_ICL_MAX_FAILURES) {\n\t\t\tc.failed = true;\n\t\t\tc.lastError = SWEET_SPMI_VERIFY;',
     'if (false && ++c.failures >= SCB_ICL_MAX_FAILURES) {\n\t\t\tc.failed = true;\n\t\t\tc.lastError = SWEET_SPMI_VERIFY;'),
    ('M8_suspend_drops_configured', 'dwc3',
     'fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentSuspended;\n\t\t\tfUsbMaxMa = 100u;',
     'fUsbConfigured = false; fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentSuspended;\n\t\t\tfUsbMaxMa = 100u;'),
    ('M9_float_wall_clamped_on_suspend', 'icl',
     '(src == SB_SOURCE_FLOAT && !usbConfigured)) {',
     '(false && src == SB_SOURCE_FLOAT && !usbConfigured)) {'),
]

killed = 0
for name, target, old, new in MUTATIONS:
    c_src, i_src, d_src = charger_c, icl_h, dwc3_cpp
    if target == 'charger':
        assert old in c_src, f'missing anchor for {name}'
        c_src = c_src.replace(old, new, 1)
    elif target == 'icl':
        assert old in i_src, f'missing anchor for {name}'
        i_src = i_src.replace(old, new, 1)
    elif target == 'dwc3':
        assert old in d_src, f'missing anchor for {name}'
        d_src = d_src.replace(old, new, 1)
    build_and_run(c_src, i_src, d_src, expect_pass=False, label=name)
    killed += 1

print(f'PASS: {killed}/{len(MUTATIONS)} 0227 mutations killed')
