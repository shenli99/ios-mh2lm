#!/usr/bin/env python3
"""P1 + P2 host test: IOQcomPDC single-writer controller (126 SM8150 pins,
0 writes at start, reserved secure-pin refusal, polarity encoding validation,
bounded readback, gIOPowerPlane) + full SweetSpmiInterruptMux & sweet_keys.c
migration (zero direct 0x0b220000 access outside IOQcomPDC).

Usage: test-mh2lm-p1-p2-pdc.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
pdc_h = (root / 'iokit/Kernel/arm/IOQcomPDC.h').read_text()
pdc_cpp = (root / 'iokit/Kernel/arm/IOQcomPDC.cpp').read_text()
mux_cpp = (root / 'iokit/Kernel/arm/SweetSpmiInterruptMux.cpp').read_text()
mux_h = (root / 'bsd/dev/sweet_spmi_mux.h').read_text()
keys_cpp = (root / 'iokit/Kernel/arm/SweetPmicKeys.cpp').read_text()
board_cpp = (root / 'iokit/Kernel/arm/SweetBoard.cpp').read_text()
files_arm64 = (root / 'iokit/conf/files.arm64').read_text()
cfg_tables = (root / 'iokit/KernelConfigTables.cpp').read_text()

# ---- Static P1+P2 single-writer invariants ----
assert 'iokit/Kernel/arm/IOQcomPDC.cpp' in files_arm64
assert "'IOClass'         = IOQcomPDC;" in cfg_tables
assert "'qcom,sm8150-pdc'" in cfg_tables
assert "'IOClass'         = SweetSpmiInterruptMux;" in cfg_tables
assert "'qcom,sm8150-spmi-mux'" in cfg_tables
assert 'IOQcomPDCDevice' not in cfg_tables and 'SweetSpmiMuxDevice' not in cfg_tables
assert 'startPlatform' not in board_cpp and 'startPlatform' not in pdc_cpp and 'startPlatform' not in mux_cpp

# Zero direct 0x0b220000 / MUX_PDC_PA / KEYS_PDC_PA in migrated consumers!
for banned in ('0x0b220000', '0xb220000', 'MUX_PDC_PA', '0x114u'):
    assert banned not in mux_cpp, f'stale {banned} in SweetSpmiInterruptMux.cpp'
for banned in ('0x0b220000', '0xb220000', 'KEYS_PDC_PA', '0x114u'):
    assert banned not in keys_cpp, f'stale {banned} in SweetPmicKeys.cpp'
assert 'IOQcomPDC::copyController()' in mux_cpp
assert 'claimSpi(MUX_INTID, "sweet-spmi-mux"' in mux_cpp
assert 'IOQcomPDC::querySpi(kPmicIntid' in keys_cpp

def strip_includes(txt):
    return re.sub(r'^#include .*$', '', txt, flags=re.M)

def replace_fn(txt, name, new_body):
    m = re.search(r'\n' + re.escape(name) + r'\([^)]*\)\n\{', txt)
    assert m, f'missing {name}'
    brace = m.end() - 1
    end, depth = brace + 1, 1
    while depth:
        depth += (txt[end] == '{') - (txt[end] == '}')
        end += 1
    return txt[:brace] + '{ ' + new_body + ' }' + txt[end:]

pdc_tu = strip_includes(pdc_cpp)
pdc_tu = replace_fn(pdc_tu, 'pdcRead32', 'return hwRead(base, off);')
pdc_tu = replace_fn(pdc_tu, 'pdcWrite32', 'hwWrite(base, off, v);')

mux_tu = strip_includes(mux_cpp)
mux_tu = replace_fn(mux_tu, 'read32', 'return hwRead(base, off);')
mux_tu = replace_fn(mux_tu, 'write32', 'hwWrite(base, off, value);')
mux_tu = replace_fn(mux_tu, 'read64', 'return hwRead(base, off) | (uint64_t(hwRead(base, off + 4)) << 32);')
mux_tu = replace_fn(mux_tu, 'write64', 'hwWrite(base, off, uint32_t(value)); hwWrite(base, off + 4, uint32_t(value >> 32));')

prelude = r'''
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>
#define ARM64_BOARD_CONFIG_MH2LM 1
#define SWEET_DEV_SPMI_CORE_PA 0x0c440000u
#define SWEET_DEV_SPMI_CFG_PA 0x0c40a000u
#define SWEET_DEV_SPMI_OBS_PA 0x0e600000u
#define SWEET_DEV_SPMI_CHNLS_PA 0x0c600000u
#define PAGE_MASK 0x3fffu
#define trunc_page(x) ((x)&~uintptr_t(PAGE_MASK))
#define round_page(x) (((x)+PAGE_MASK)&~uintptr_t(PAGE_MASK))
#define VM_WIMG_IO 7u
using vm_offset_t = uintptr_t;
using vm_size_t = size_t;
using IOReturn = int;
using IOOptionBits = unsigned;
using IOPMPowerFlags = unsigned long;
static constexpr int kIOReturnSuccess=0, kIOReturnNotReady=1, kIOReturnNotPermitted=2,
    kIOReturnIOError=3, kIOReturnBadArgument=4, kIOReturnNoMemory=5, kIOReturnBusy=6,
    kIOReturnNotFound=7, kIOReturnUnsupported=8;
enum : unsigned long {
    kIOPMPowerStateVersion1=1, kIOPMPowerOn=0x00000002, kIOPMDeviceUsable=0x00008000, kIOPMAckImplied=0
};
struct IOPMPowerState {
    unsigned long version;
    IOPMPowerFlags capabilityFlags, outputPowerCharacter, inputPowerRequirement;
    unsigned long staticPower, stateOrder, powerToAttain, timeToAttain, settleUpTime, timeToLower, settleDownTime, powerDomainBudget;
};
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define APPLE_KEXT_OVERRIDE override
#define OSDynamicCast(t, p) dynamic_cast<t *>(p)
#ifndef __unused
#define __unused __attribute__((unused))
#endif
using IOLock = std::mutex;
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *p) { delete p; }
static void IOLockLock(IOLock *p) { p->lock(); }
static void IOLockUnlock(IOLock *p) { p->unlock(); }
using IOSimpleLock = std::mutex;
using IOInterruptState = bool;
static IOSimpleLock *IOSimpleLockAlloc() { return new IOSimpleLock; }
static void IOSimpleLockFree(IOSimpleLock *p) { delete p; }
static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *p) { p->lock(); return false; }
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *p, IOInterruptState) { p->unlock(); }

static std::atomic<int> liveObjects{0};
struct OSObject {
    std::atomic<unsigned> refs{1};
    std::string objName;
    OSObject() { ++liveObjects; }
    virtual ~OSObject() { --liveObjects; }
    virtual bool init() { return true; }
    virtual void free() {}
    void retain() { assert(refs.fetch_add(1) > 0); }
    void release() { if (refs.fetch_sub(1) == 1) { free(); delete this; } }
    const char *getName() const { return objName.empty() ? "IOService" : objName.c_str(); }
    void setName(const char *n) { objName = n ? n : ""; }
};
struct OSDictionary : OSObject {};
struct IONotifier {
    bool removed = false;
    void remove() { removed = true; }
};
static OSObject kTrueObj;
static OSObject *kOSBooleanTrue = &kTrueObj;
static constexpr unsigned kIOServiceSynchronous = 2;

struct IOInterruptEventSource;
struct IOWorkLoop : OSObject {
    std::recursive_mutex gate;
    using Action = IOReturn (*)(OSObject *, void *, void *, void *, void *);
    static IOWorkLoop *workLoop() { return new IOWorkLoop; }
    int addEventSource(IOInterruptEventSource *) { return 0; }
    void removeEventSource(IOInterruptEventSource *) {}
    int runAction(Action a, OSObject *o, void *x=nullptr, void *y=nullptr) {
        std::lock_guard<std::recursive_mutex> lock(gate);
        return a(o, x, y, nullptr, nullptr);
    }
};
struct IOInterruptEventSource : OSObject {
    using Action = void (*)(OSObject *, IOInterruptEventSource *, int);
    OSObject *owner; Action action;
    IOInterruptEventSource(OSObject *o, Action a) : owner(o), action(a) {}
    static IOInterruptEventSource *interruptEventSource(OSObject *o, Action a, void *, int) {
        return new IOInterruptEventSource(o, a);
    }
    void interruptOccurred(void *, void *, int) {}
    void disable() {}
};

struct IORegistryPlane {};
static const IORegistryPlane gIOPowerPlaneObj{};
static const IORegistryPlane *gIOPowerPlane = &gIOPowerPlaneObj;

struct IOPlatformExpert;
struct IOService : OSObject {
    IOService *parent = nullptr;
    IOService *pmParent = nullptr;
    bool pmInited = false;
    bool inactive = false;
    bool isInactive() const { return inactive; }
    std::vector<IOService *> children;
    std::map<std::string, OSObject *> objProps;
    static inline int pmInitCalls=0, pmJoinCalls=0, pmRegisterCalls=0, pmStopCalls=0;
    static inline IOReturn pmRegisterResult = kIOReturnSuccess;
    static inline bool pmRootEnabled = true;

    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
    IOService *getProvider() const { return parent; }
    bool attach(IOService *p) { parent=p; p->children.push_back(this); retain(); return true; }
    void setProperty(const char *k, bool v) { objProps[k] = v ? kOSBooleanTrue : nullptr; }
    void setProperty(const char *, const char *) {}
    void setProperty(const char *, unsigned long long, unsigned) {}
    OSObject *getProperty(const char *k) const { auto it=objProps.find(k); return it==objProps.end()?nullptr:it->second; }
    void registerService(unsigned = 0);
    bool terminate(unsigned) {
        retain();
        while (!children.empty()) children.back()->terminate(2);
        if (parent) {
            auto &v = parent->children;
            v.erase(std::remove(v.begin(), v.end(), this), v.end());
            parent = nullptr; release();
        }
        release();
        return true;
    }
    static IOPlatformExpert *getPlatform();
    static IOService *getPMRootDomain();
    IOService *copyParentEntry(const void *plane) const {
        if (!plane || !pmParent) return nullptr;
        pmParent->retain(); return pmParent;
    }
    void PMinit() { pmInited=true; ++pmInitCalls; }
    void joinPMtree(IOService *driver);
    IOReturn registerPowerDriver(IOService *driver, void *states, unsigned long count) {
        ++pmRegisterCalls;
        if (!pmInited || !driver || !states || count < 2) return kIOReturnBadArgument;
        if (pmRegisterResult != kIOReturnSuccess) return pmRegisterResult;
        (void)driver->setPowerState(1, driver);
        return kIOReturnSuccess;
    }
    void PMstop() {
        if (!pmInited) return;
        pmInited=false; ++pmStopCalls;
        if (pmParent) { pmParent->release(); pmParent=nullptr; }
    }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return 0; }
    virtual IOReturn powerStateWillChangeTo(unsigned long, unsigned long, IOService *) { return 0; }
    virtual IOReturn powerStateDidChangeTo(unsigned long, unsigned long, IOService *) { return 0; }
    void free() override {
        if (pmParent) { pmParent->release(); pmParent=nullptr; }
        OSObject::free();
    }
};
using IORegistryEntry = IOService;
struct IOPlatformExpert : IOService {};
struct IOPMrootDomain : IOService {};
static IOPlatformExpert gPlatform;
IOPlatformExpert *IOService::getPlatform() { return &gPlatform; }
static IOService *defaultPmRoot() {
    static IOPMrootDomain *r = nullptr;
    if (!r) { r = new IOPMrootDomain(); r->setName("IOPMrootDomain"); --liveObjects; }
    return r;
}
IOService *IOService::getPMRootDomain() { return pmRootEnabled ? defaultPmRoot() : nullptr; }
void IOService::joinPMtree(IOService *driver) {
    ++pmJoinCalls;
    IOService *root = getPMRootDomain();
    if (!driver || !root) return;
    if (driver->pmParent) { driver->pmParent->release(); driver->pmParent=nullptr; }
    IOService *conn = new IOService();
    conn->setName("IOPowerConnection");
    root->retain();
    conn->pmParent = root;
    driver->pmParent = conn;
}

static std::vector<std::string> logs;
static void IOLog(const char *fmt, ...) {
    char buf[512]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    logs.push_back(buf);
}
#define SWEET_LOG_INFO  IOLog
#define SWEET_LOG_WARN  IOLog
#define SWEET_LOG_ERROR IOLog
#define SWEET_LOG_DEBUG IOLog
#define SWEET_SPMI_INVALID (-1)
extern "C" int sweet_spmi_init(void) { return 0; }
extern "C" int sweet_spmi_adc5_irq_read(unsigned, uint8_t *v) { *v = 0; return 0; }
static uint64_t fakeNs = 1000000000ULL;
static void clock_get_uptime(uint64_t *v) { *v = fakeNs; }
static void absolutetime_to_nanoseconds(uint64_t v, uint64_t *n) { *n = v; }
static void delay(unsigned) {}

static std::map<uintptr_t, uint32_t> mmio;
static std::map<uintptr_t, unsigned> mapCounts;
static std::map<uintptr_t, size_t> mapSizes;
static unsigned pdcWriteOps = 0, totalMapFails = 0;
static bool dropPdcEnable = false, dropPdcCfg = false;
static std::map<unsigned, uint8_t> pmic;
static std::map<unsigned, unsigned> ppids;

extern "C" bool sweet_spmi_mux_irq(unsigned);
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t a, vm_size_t n, unsigned flags) {
    assert(flags == VM_WIMG_IO);
    if (totalMapFails && --totalMapFails == 0) return 0;
    ++mapCounts[trunc_page(a)];
    mapSizes[trunc_page(a)] = round_page(n + (a & PAGE_MASK));
    return a;
}
extern "C" void ml_io_unmap(vm_offset_t a, vm_size_t n) {
    assert(!(a & PAGE_MASK) && !(n & PAGE_MASK) && n == mapSizes.at(a));
    auto it = mapCounts.find(a); assert(it != mapCounts.end() && it->second > 0);
    if (--it->second == 0) mapCounts.erase(it);
}
extern "C" void sweet_spmi_irq_lock() {}
extern "C" void sweet_spmi_irq_ack_lock() {}
extern "C" void sweet_spmi_irq_unlock() {}
extern "C" int sweet_spmi_rw_poisoned_locked(unsigned) { return 0; }
extern "C" void sweet_spmi_rw_poison_locked(unsigned) {}
extern "C" int sweet_spmi_read(unsigned sid, unsigned a, uint8_t *v) { *v = pmic[(sid<<16)|a]; return 0; }
extern "C" int sweet_spmi_battery_irq_read(unsigned per, unsigned reg, uint8_t *v) { *v = pmic[(2u<<16)|(per<<8)|reg]; return 0; }

static uint32_t hwRead(uintptr_t base, uint32_t off) { return mmio[base + off]; }
static void hwWrite(uintptr_t base, uint32_t off, uint32_t v) {
    uintptr_t a = base + off;
    if (a >= 0x0b220000u && a < 0x0b220400u) {
        ++pdcWriteOps;
        if (dropPdcEnable && off >= 0x10u && off < 0x20u && v != 0) return;
        if (dropPdcCfg && off >= 0x110u) return;
        mmio[a] = v;
        return;
    }
    const uintptr_t gd = 0x17a00000u;
    unsigned spiOff = 4u * (513u / 32u), spiBit = 1u << (513u % 32u);
    if (a == gd + 0x100u + spiOff) { mmio[a] |= v; return; }
    if (a == gd + 0x180u + spiOff) { mmio[gd + 0x100u + spiOff] &= ~v; return; }
    if (a == gd + 0x280u + spiOff) { mmio[gd + 0x200u + spiOff] &= ~v; return; }
    if (a == gd + 0x200u + spiOff) {
        mmio[a] |= v;
        if (mmio[gd + 0x100u + spiOff] & spiBit) sweet_spmi_mux_irq(513u);
        return;
    }
    mmio[a] = v;
    const uintptr_t ch = SWEET_DEV_SPMI_CHNLS_PA, obs = SWEET_DEV_SPMI_OBS_PA;
    if (a >= ch && a < ch + 512ULL * 0x10000ULL) {
        unsigned apid = (unsigned)((a - ch) / 0x10000ULL);
        unsigned reg = (unsigned)((a - ch) % 0x10000ULL);
        if (reg == 0x108u) mmio[ch + apid * 0x10000ULL + 0x104u] &= ~v;
        if (reg == 0u && ppids.count(apid)) {
            unsigned ppid = ppids[apid], byte = (v >> 4) & 255u, n = (v & 7u) + 1u;
            mmio[base + 8u] = 1u;
            uint32_t data = mmio[base + 0x10u];
            for (unsigned i = 0; i < n; ++i) {
                unsigned address = (ppid << 8) | ((byte + i) & 255u);
                unsigned dataByte = (data >> (8u * i)) & 255u;
                if (byte + i == 0x14u) pmic[(ppid << 8) | 0x18u] &= ~dataByte;
                else if (byte + i == 0x15u) pmic[(ppid << 8) | 0x15u] |= dataByte;
                else if (byte + i == 0x16u) pmic[(ppid << 8) | 0x15u] &= ~dataByte;
                else pmic[address] = (uint8_t)dataByte;
            }
        }
    } else if (a >= obs && a < obs + 0x10000ULL && (a - obs) % 0x80ULL == 0) {
        unsigned apid = (unsigned)((a - obs) / 0x80ULL), byte = (v >> 4) & 255u;
        mmio[a + 8u] = 1u;
        mmio[a + 0x18u] = pmic[(ppids[apid] << 8) | byte];
    }
}
'''

tests = r'''
void IOService::registerService(unsigned) {
}

static void resetHw() {
    mmio.clear(); logs.clear(); pdcWriteOps = 0; totalMapFails = 0;
    dropPdcEnable = false; dropPdcCfg = false;
    IOService::pmInitCalls = IOService::pmJoinCalls = IOService::pmRegisterCalls = IOService::pmStopCalls = 0;
    IOService::pmRegisterResult = kIOReturnSuccess;
    IOService::pmRootEnabled = true;
    ppids = {{248,0x008},{261,0x0c5},{266,0x210},{269,0x213},{271,0x215},{273,0x216},{285,0x242},{300,0x240}};
    mmio[SWEET_DEV_SPMI_CORE_PA] = 0x50000000u;
    mmio[SWEET_DEV_SPMI_CORE_PA + 4u] = 512u;
    for (auto e : ppids) mmio[SWEET_DEV_SPMI_CORE_PA + 0x900u + 4u * e.first] = 0x01000000u | (e.second << 8);
    mmio[0x17a00000u + 4u] = 31u;
    mmio[0x17a00000u] = 2u;
    mmio[0x0b220000u + 0x114u] = 4u; /* pin 1 = level-high (SPMI SPI 513) */
    mmio[0x0b220000u + 0x128u] = 4u; /* pin 6 = level-high (USB3 LFPS SPI 518) */
}

static void checkLineBudget() {
    for (auto &ln : logs) {
        size_t n = ln.size();
        while (n && (ln[n-1] == '\n' || ln[n-1] == '\r')) --n;
        assert(n <= 254u);
    }
}

int main() {
    // ---- T1: Static SM8150 pin <-> SPI lookup, reserved pins, trigger validation ----
    uint32_t pin = 999, spi = 999;
    assert(IOQcomPDC::lookupPinForSpi(513u, &pin) && pin == 1u);
    assert(IOQcomPDC::lookupPinForSpi(518u, &pin) && pin == 6u);
    assert(IOQcomPDC::lookupPinForSpi(602u, &pin) && pin == 90u);
    assert(IOQcomPDC::lookupPinForSpi(95u, &pin) && pin == 125u);
    assert(!IOQcomPDC::lookupPinForSpi(999u, &pin));
    assert(IOQcomPDC::lookupSpiForPin(1u, &spi) && spi == 513u);
    assert(IOQcomPDC::lookupSpiForPin(125u, &spi) && spi == 95u);
    assert(!IOQcomPDC::lookupSpiForPin(126u, &spi));
    for (uint32_t r : {2u, 3u, 4u, 5u, 13u, 15u, 17u, 18u, 126u}) assert(IOQcomPDC::isPinReserved(r));
    for (uint32_t ok : {0u, 1u, 6u, 7u, 90u, 125u}) assert(!IOQcomPDC::isPinReserved(ok));
    for (uint32_t t : {0u, 2u, 4u, 6u, 7u}) assert(IOQcomPDC::isValidTrigger(t));
    for (uint32_t bad : {1u, 3u, 5u, 8u, 255u}) assert(!IOQcomPDC::isValidTrigger(bad));

    // ---- T2: Single-writer start (0 writes), Power Plane, competing instance refused ----
    resetHw();
    auto *nub = new IOService();
    nub->setName("pdc");
    assert(nub->init() && nub->attach(&gPlatform));
    auto *pdc = new IOQcomPDC();
    assert(pdc->init() && pdc->attach(nub) && pdc->start(nub));
    assert(pdcWriteOps == 0u); // strictly 0 writes at start!
    assert(IOService::pmInitCalls == 1 && IOService::pmRegisterCalls == 1 && IOService::pmStopCalls == 0);

    IOQcomPdcPowerPlaneState pm = {};
    assert(pdc->copyPowerPlaneState(&pm) == kIOReturnSuccess);
    assert(pm.attachState == kIOQcomPdcPmAttached && pm.registryConnected && strcmp(pm.parentName, "IOPMrootDomain") == 0);
    assert(pm.currentState == 1u && pm.onCallbacks == 1u && !pm.offSupported);
    assert(pdc->requestPowerPlaneTransition(0, &pm) == kIOReturnUnsupported && pm.refusedTransitions == 1u);

    // Competing second IOQcomPDC MUST be refused with 0 MMIO writes.
    auto *pdc2 = new IOQcomPDC();
    assert(pdc2->init() && !pdc2->start(nub));
    pdc2->release();
    assert(pdcWriteOps == 0u);

    // ---- T3: Reserved pin refusal, exclusive claim, wrong-token refusal, enable/disable/trigger ----
    uint64_t tok = 0, tokBad = 0;
    assert(pdc->claimPin(2u, "tz-test", &tok) == kIOReturnNotPermitted && tok == 0);
    assert(pdc->claimPin(17u, "nc-test", &tok) == kIOReturnNotPermitted && tok == 0);
    assert(pdc->claimPin(126u, "oob", &tok) == kIOReturnBadArgument);

    uint32_t usbPin = 0;
    assert(pdc->claimSpi(518u, "usb3-lfps", &usbPin, &tok) == kIOReturnSuccess && usbPin == 6u && tok != 0);
    assert(pdc->claimPin(6u, "thief", &tokBad) == kIOReturnBusy && tokBad == 0);
    assert(pdc->enablePin(6u, tok + 1) == kIOReturnNotPermitted);
    assert(pdc->setPinTrigger(6u, tok, 3u) == kIOReturnBadArgument);

    assert(pdc->setPinTrigger(6u, tok, kIOQcomPdcEdgeRising) == kIOReturnSuccess);
    assert((mmio[0x0b220000u + 0x110u + 6u * 4u] & 7u) == kIOQcomPdcEdgeRising);
    assert(pdc->enablePin(6u, tok) == kIOReturnSuccess);
    assert((mmio[0x0b220000u + 0x10u] & (1u << 6)) != 0);

    // Bounded readback failure on stuck hardware.
    dropPdcCfg = true;
    assert(pdc->setPinTrigger(6u, tok, kIOQcomPdcLevelLow) == kIOReturnIOError);
    dropPdcCfg = false;

    // Release auto-disables pin in hardware.
    assert(pdc->releasePin(6u, tok) == kIOReturnSuccess);
    assert((mmio[0x0b220000u + 0x10u] & (1u << 6)) == 0);

    // ---- T4: C++ diagnostic querySpi helper (used by SweetPmicKeys) ----
    IOQcomPdcPinState qSt = {};
    assert(IOQcomPDC::querySpi(513u, &qSt) == kIOReturnSuccess);
    assert(qSt.pin == 1u && !qSt.enabled && qSt.config == 4u);
    assert(IOQcomPDC::querySpi(999u, &qSt) != kIOReturnSuccess);

    // ---- T5: Real SweetSpmiInterruptMux delegates 100% through IOQcomPDC ----
    auto *muxNub = new IOService();
    muxNub->setName("spmi-mux");
    assert(muxNub->init() && muxNub->attach(&gPlatform));
    auto *mux = new SweetSpmiInterruptMux();
    assert(mux->init() && mux->attach(muxNub) && mux->start(muxNub));
    // Verify pin 1 is now claimed by Mux, still disabled until a consumer attaches.
    IOQcomPdcPinState st = {};
    assert(pdc->queryPin(1u, &st) == kIOReturnSuccess && st.claimed && !st.enabled && st.spi == 513u);
    assert(pdc->claimPin(1u, "competing-mux", &tokBad) == kIOReturnBusy);

    // Attach a consumer route -> Mux enables pin 1 via IOQcomPDC.
    auto *consumer = new IOService();
    auto noop = [](void *, unsigned) {};
    assert(mux->attachConsumer(consumer, SWEET_MUX_KEYS, SWEET_KEYS_IRQ_ALL, noop, consumer) == kIOReturnSuccess);
    assert((mmio[0x0b220000u + 0x10u] & 2u) != 0);
    assert(IOQcomPDC::querySpi(513u, &qSt) == kIOReturnSuccess && qSt.enabled);

    // Detach & stop Mux -> releases pin 1 and disables it via IOQcomPDC.
    mux->detachConsumer(consumer, SWEET_MUX_KEYS, consumer);
    consumer->release();
    assert(mux->willTerminate(muxNub, 0));
    mux->stop(muxNub);
    mux->terminate(kIOServiceSynchronous);
    mux->release();
    muxNub->terminate(kIOServiceSynchronous);
    muxNub->release();
    assert(pdc->queryPin(1u, &st) == kIOReturnSuccess && !st.claimed && !st.enabled);

    // ---- T6: Mux refuses to start if IOQcomPDC pin 1 enable fails or PDC is absent ----
    // 6a: dropPdcEnable -> Mux attachConsumer fails closed and disables hardware.
    bootClaimed = false;
    dropPdcEnable = true;
    muxNub = new IOService();
    muxNub->setName("spmi-mux");
    assert(muxNub->init() && muxNub->attach(&gPlatform));
    mux = new SweetSpmiInterruptMux();
    assert(mux->init() && mux->attach(muxNub) && mux->start(muxNub));
    consumer = new IOService();
    assert(mux->attachConsumer(consumer, SWEET_MUX_KEYS, SWEET_KEYS_IRQ_ALL, noop, consumer) != kIOReturnSuccess);
    consumer->release();
    mux->stop(muxNub);
    mux->terminate(kIOServiceSynchronous);
    mux->release();
    muxNub->terminate(kIOServiceSynchronous);
    muxNub->release();
    dropPdcEnable = false;

    // 6b: Stop IOQcomPDC -> verifies idempotent PMstop & zero MMIO map leaks,
    //     then confirm Mux fails closed with zero raw 0x0b220000 fallback.
    assert(pdc->willTerminate(nub, 0));
    pdc->stop(nub);
    assert(IOService::pmStopCalls == 1);
    pdc->terminate(kIOServiceSynchronous);
    pdc->release();
    nub->terminate(kIOServiceSynchronous);
    nub->release();
    assert(mapCounts.empty());
    assert(IOQcomPDC::copyController() == nullptr);

    bootClaimed = false;
    muxNub = new IOService();
    muxNub->setName("spmi-mux");
    assert(muxNub->init() && muxNub->attach(&gPlatform));
    mux = new SweetSpmiInterruptMux();
    assert(mux->init() && mux->attach(muxNub) && !mux->start(muxNub));
    mux->terminate(kIOServiceSynchronous);
    mux->release();
    muxNub->terminate(kIOServiceSynchronous);
    muxNub->release();
    assert(mapCounts.empty());

    // Verify all logged rows fit <= 254 B console budget.
    bool sawStart = false, sawClaim = false, sawDelegated = false;
    for (auto &ln : logs) {
        if (ln.find("SWEET PDC: planID=P1P2 phase=start") != std::string::npos && ln.find("writes=0") != std::string::npos) sawStart = true;
        if (ln.find("SWEET PDC: planID=P1P2 phase=claim pin=1 spi=513 owner=sweet-spmi-mux") != std::string::npos) sawClaim = true;
        if (ln.find("SWEET MUX: PDC delegated spi=513 pin=1") != std::string::npos) sawDelegated = true;
    }
    assert(sawStart && sawClaim && sawDelegated);
    checkLineBudget();

    puts("PASS: P1+P2 IOQcomPDC single-writer (126 SM8150 pins, 0 writes at start, reserved pin refusal, polarity validation, bounded readback, gIOPowerPlane) + SweetSpmiInterruptMux/sweet_keys.c full delegation (0 raw 0x0b220000 access, fail-closed absent PDC, <=254B rows)");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-p1-p2-pdc-') as tmp:
    tdir = Path(tmp)
    cpp = tdir / 'test.cpp'
    binary = tdir / 'test'
    cpp.write_text(
        prelude + '\n' +
        strip_includes(pdc_h) + '\n' +
        strip_includes(mux_h) + '\n' +
        pdc_tu + '\n' +
        mux_tu + '\n' +
        tests
    )
    flags = ['-std=c++17', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    subprocess.run([os.environ.get('CXX', 'clang++-19'), *flags, str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=30)
