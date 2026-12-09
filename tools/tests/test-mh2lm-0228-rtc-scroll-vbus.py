#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + mutation test for 0228:
  - RTC-1: Standard IOKit PM8150 SPMI RTC (IOQcomRTC : public IORTC),
    publishResource("IORTC"), carry-safe 32-bit read, 0 SPMI writes,
    monotonic anchor & software setUTCTimeOfDay offset
  - FBCON-SCROLL: Differential write-only scrolling console in pe_serial.c & sweet_early.c
  - L2-3d: PM8150B VBUS <-> IOQcomDWC3 / QSCRATCH hot-plug session sync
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
    sys.exit('usage: test-mh2lm-0228-rtc-scroll-vbus.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
arm = xnu / 'iokit/Kernel/arm'
dev = xnu / 'bsd/dev'
tools_dir = repo / 'tools'
sys.path.insert(0, str(tools_dir))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', tools_dir / 'mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

rtc_h = (arm / 'IOQcomRTC.h').read_text()
rtc_cpp = (arm / 'IOQcomRTC.cpp').read_text()
pe_cpp = (arm / 'SweetPlatformExpert.cpp').read_text()
spmi_c = (dev / 'sweet_spmi.c').read_text()
files_arm64 = (xnu / 'iokit/conf/files.arm64').read_text()
kcfg = (xnu / 'iokit/KernelConfigTables.cpp').read_text()
pe_serial_c = (xnu / 'pexpert/arm/pe_serial.c').read_text()
sweet_early_c = (xnu / 'osfmk/arm64/sweet_early.c').read_text()
dwc3_h = (arm / 'IOQcomDWC3.h').read_text()
dwc3_cpp = (arm / 'IOQcomDWC3.cpp').read_text()
usb_c = (dev / 'sweet_usb.c').read_text()
batt_cpp = (arm / 'SweetBattery.cpp').read_text()

# ---- 1. Static & ADT invariants ----
assert 'iokit/Kernel/arm/IOQcomRTC.cpp' in files_arm64
assert "'IOClass'         = IOQcomRTC;" in kcfg
assert "'IONameMatch'     = 'qcom,pm8150-rtc';" in kcfg
assert 'publishResource("IORTC", this);' in rtc_cpp
assert 'sweet_spmi_charger_update' not in rtc_cpp
assert '*(volatile' not in rtc_cpp, 'IOQcomRTC must perform 0 MMIO/SPMI writes'
assert '!(sid == 0u && peripheral == 0x60u)' in spmi_c
assert 'sweet_qcom_rtc_get_utc' in pe_cpp and 'sweet_qcom_rtc_set_utc' in pe_cpp
assert 'fbcon_scroll_up(void)' in pe_serial_c and 'sweetfbscroll' in pe_serial_c
assert 'sweet_early_scroll_up(void)' in sweet_early_c
assert 'sweet_dwc3_notify_vbus(' in batt_cpp
assert 'sweet_dwc3_set_vbus_hook(ud_vbus_session);' in usb_c
assert 'planID=L2-3d phase=vbus' in dwc3_cpp

# ADT derivation check: pm8150-rtc present in qupv3_2 and stripped cleanly for ADT_DISPCC
root = adt.Node()
root.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
arm_n = adt.Node()
arm_n.props = [('name', 0, b'arm-io\0'), ('ranges', 0, struct.pack('<QQQ', 0, 0x01000000, 0xff000000))]
gic_n = adt.Node()
gic_n.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
               ('AAPL,phandle', 0, struct.pack('<I', 0x0d)),
               ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x10000))]
arm_n.children.append(gic_n)
root.children.append(arm_n)
base_blob = adt.serialize(root)
disp_blob = mk_adt.derive(base_blob, dispcc=True)
full_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
full_root, _ = adt.parse(full_blob)
full_arm = next(n for n in full_root.children if n.name == 'arm-io')
rtc_node = next(n for n in full_arm.children if n.name == 'pm8150-rtc')
rp = {k: v for k, _f, v in rtc_node.props}
assert rp['compatible'] == b'qcom,pm8150-rtc\0'
assert struct.unpack('<I', rp['sweet,rtc-sid'])[0] == 0
assert struct.unpack('<I', rp['sweet,rtc-base'])[0] == 0x6000
assert struct.unpack('<I', rp['sweet,rtc-abi'])[0] == 1
opt_nodes = {'pdc', 'apps-smmu', 'qup2-clock', 'gpi-dma2', 'usb-dwc3', 'ufshci', 'pm8150-rtc', 'qupv3-2'}
full_arm.children = [n for n in full_arm.children if n.name not in opt_nodes]
assert adt.serialize(full_root) == disp_blob
print('PASS: static 0228 IOQcomRTC, scrolling console, VBUS sync & ADT invariants')


def extract_fbcon(src):
    start = src.index('#define FBCON_SCALE')
    end = src.index('static unsigned int\nfbcon_receive_ready')
    return src[start:end]


STUBS = {
    'mach/clock_types.h': '''#pragma once
#include <stdint.h>
typedef uint64_t clock_sec_t;
typedef uint32_t clock_nsec_t;
''',
    'kern/clock.h': '''#pragma once
#include <stdint.h>
typedef uint64_t clock_sec_t;
typedef uint32_t clock_nsec_t;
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
    'pexpert/pexpert.h': '#pragma once\n#include <stddef.h>\nbool PE_parse_boot_argn(const char *, void *, int);\n',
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
#define __unused __attribute__((unused))
#define OSDeclareDefaultStructors(cls) \\
    public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, super)
typedef uint32_t IOOptionBits;
struct IORegistryPlane {};
extern const IORegistryPlane *gIOPowerPlane;
extern std::vector<std::string> gPublishedResources;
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
    void setProperty(const char *, bool) {}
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
    static void publishResource(const char *key, OSObject * = nullptr) {
        gPublishedResources.emplace_back(key ? key : "");
    }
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
    'IOKit/rtc/IORTCController.h': '''#pragma once
#include <IOKit/IOService.h>
#include <mach/clock_types.h>
class IORTC : public IOService {
public:
    virtual long getGMTTimeOfDay(void) = 0;
    virtual void setGMTTimeOfDay(long secs) = 0;
    virtual void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) {
        *secs = (clock_sec_t)getGMTTimeOfDay(); *nsecs = 0;
    }
    virtual void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t) { setGMTTimeOfDay((long)secs); }
    virtual void setAlarmEnable(IOOptionBits message) = 0;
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
#include <string>
#include <vector>

#include "IOQcomRTC.h"
#include "IOQcomDWC3.h"

/* Real fbcon snippet included directly to test differential scrolling */
unsigned char iso_font[256 * 16];
namespace fbcon_test {
#include "fbcon_snippet.inc"
}

static IORegistryPlane gPlaneInst;
const IORegistryPlane *gIOPowerPlane = &gPlaneInst;
IOService *IOService::gPmRoot = nullptr;
std::vector<std::string> gPublishedResources;
static std::vector<std::string> gLogs;
static uint64_t gNowNs = 1000000000ULL;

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

/* ---- SPMI mock for IOQcomRTC ---- */
static bool gSpmiInitOk = true;
static bool gSpmiReadFail = false;
static uint8_t gRtcType = 0x05u;
static uint8_t gRtcSub = 0x01u;
static uint8_t gRtcCtrl = 0x80u;
static uint32_t gRtcSecs = 86400u;
static bool gInjectRollover = false;
static unsigned gRolloverReads = 0u;

extern "C" int sweet_spmi_init(void) { return gSpmiInitOk ? 0 : -1; }
extern "C" int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out) {
    if (!out || gSpmiReadFail || sid != 0u || (addr >> 8) != 0x60u) return -1;
    unsigned off = addr & 0xffu;
    if (off == 0x04u) { *out = gRtcType; return 0; }
    if (off == 0x05u) { *out = gRtcSub; return 0; }
    if (off == 0x46u) { *out = gRtcCtrl; return 0; }
    if (off >= 0x48u && off <= 0x4bu) {
        if (gInjectRollover) {
            /* Simulate carry during 4-byte read:
             * reads 0..3 return 0x000100ff, then 5th read (LSB re-check) returns 0x00
             * (because counter incremented to 0x00010100), so re-read returns 0x00010100! */
            if (gRolloverReads < 4u) {
                uint32_t pre = 0x000100ffu;
                *out = (uint8_t)((pre >> (8u * (off - 0x48u))) & 0xffu);
            } else {
                uint32_t post = 0x00010100u;
                *out = (uint8_t)((post >> (8u * (off - 0x48u))) & 0xffu);
            }
            gRolloverReads++;
            return 0;
        }
        *out = (uint8_t)((gRtcSecs >> (8u * (off - 0x48u))) & 0xffu);
        return 0;
    }
    return -1;
}

/* ---- MMIO mock for IOQcomDWC3 ---- */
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

static IOService *makeRtcProvider(void) {
    auto *p = new IOService();
    p->setName("pm8150-rtc");
    uint32_t sid = 0u, base = 0x6000u, abi = 1u;
    OSData *d1 = OSData::withBytes(&sid, 4); p->setProperty("sweet,rtc-sid", d1); d1->release();
    OSData *d2 = OSData::withBytes(&base, 4); p->setProperty("sweet,rtc-base", d2); d2->release();
    OSData *d3 = OSData::withBytes(&abi, 4); p->setProperty("sweet,rtc-abi", d3); d3->release();
    return p;
}

static std::vector<int> gVbusHookCalls;
static void testVbusHook(int present) { gVbusHookCalls.push_back(present); }

int main() {
    /* Initialize distinct glyph bit patterns so pixel check verifies exact chars */
    for (unsigned ch = 0; ch < 256u; ++ch) {
        for (unsigned row = 0; row < 16u; ++row) {
            iso_font[ch * 16u + row] = (ch == ' ') ? 0x00u : (uint8_t)((ch ^ row) | 1u);
        }
    }

    /* ---- T1..T6: IOQcomRTC ---- */
    {
        /* T1: Battery-insert counter (< 2020) anchored monotonically at 2024-01-01 + rawSecs */
        gPublishedResources.clear();
        gRtcSecs = 86400u;
        IOService *prov = makeRtcProvider();
        auto *rtc = new IOQcomRTC();
        assert(rtc->init(nullptr) && rtc->start(prov));
        assert(sweet_qcom_rtc_is_active() == 1);
        assert(gPublishedResources.size() == 1 && gPublishedResources[0] == "IORTC");
        clock_sec_t s = 0; clock_nsec_t ns = 99;
        sweet_qcom_rtc_get_utc(&s, &ns);
        assert(s == (clock_sec_t)kIOQcomRtcDefaultAnchor + 86400u && ns == 0);

        /* T2: Carry-safe rollover retry catches 0x000100ff -> 0x00010100 */
        gInjectRollover = true;
        gRolloverReads = 0u;
        sweet_qcom_rtc_get_utc(&s, &ns);
        gInjectRollover = false;
        assert(s == (clock_sec_t)kIOQcomRtcDefaultAnchor + 0x00010100u);
        IOQcomRtcSnapshot snap;
        assert(rtc->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.hwValid && snap.hwEnabled && snap.rolloverRetries == 1u);

        /* T4: setUTCTimeOfDay updates offset cleanly and tracks subsequent HW ticks */
        gRtcSecs = 90000u;
        sweet_qcom_rtc_set_utc(1765270000ULL, 0u);
        gRtcSecs = 90300u;
        sweet_qcom_rtc_get_utc(&s, &ns);
        assert(s == 1765270300ULL && ns == 0);
        assert(rtc->getGMTTimeOfDay() == 1765270300L);

        rtc->stop(prov);
        rtc->release();
        prov->release();
        assert(sweet_qcom_rtc_is_active() == 0);
    }

    {
        /* T3: Real Unix epoch (>= 2020) uses raw seconds directly (offset == 0) */
        gPublishedResources.clear();
        gRtcSecs = 1765270000u;
        IOService *prov = makeRtcProvider();
        auto *rtc = new IOQcomRTC();
        assert(rtc->init(nullptr) && rtc->start(prov));
        clock_sec_t s = 0; clock_nsec_t ns = 0;
        sweet_qcom_rtc_get_utc(&s, &ns);
        assert(s == 1765270000ULL);
        IOQcomRtcSnapshot snap;
        assert(rtc->copySnapshot(&snap) == kIOReturnSuccess && snap.offsetSecs == 0);
        rtc->stop(prov);
        rtc->release();
        prov->release();
    }

    {
        /* T5: Hardware failure still publishes IORTC with monotonic uptime fallback */
        gPublishedResources.clear();
        gSpmiReadFail = true;
        gNowNs = 5000000000ULL;
        IOService *prov = makeRtcProvider();
        auto *rtc = new IOQcomRTC();
        assert(rtc->init(nullptr) && rtc->start(prov));
        assert(gPublishedResources.size() == 1 && gPublishedResources[0] == "IORTC");
        gNowNs = 15000000000ULL;
        clock_sec_t s = 0; clock_nsec_t ns = 0;
        sweet_qcom_rtc_get_utc(&s, &ns);
        assert(s == (clock_sec_t)kIOQcomRtcDefaultAnchor + 10u);
        IOQcomRtcSnapshot snap;
        assert(rtc->copySnapshot(&snap) == kIOReturnSuccess && !snap.hwValid);
        rtc->stop(prov);
        rtc->release();
        prov->release();
        gSpmiReadFail = false;
    }

    /* ---- T7..T8: Real pe_serial.c differential scrolling console ---- */
    {
        const uint32_t W = 128u, H = 160u; /* 8 cols x 5 rows (cell=16x32) */
        std::vector<uint32_t> fb(W * H, 0x11223344u);
        fbcon_test::fbcon_base = fb.data();
        fbcon_test::fbcon_width = W;
        fbcon_test::fbcon_height = H;
        fbcon_test::fbcon_stride = W * 4u;
        fbcon_test::fbcon_scroll_en = 1u;
        fbcon_test::fbcon_init();
        assert(fbcon_test::fbcon_transmit_ready() == 1u);
        assert(fbcon_test::fbcon_cols == 8u && fbcon_test::fbcon_rows == 5u);

        auto puts_fb = [](const char *str) {
            while (*str) fbcon_test::fbcon_transmit_data((uint8_t)*str++);
        };
        /* Write 7 lines into a 5-row screen -> rows 0..3 hold L3..L6, row 4 is cleared blank */
        for (int i = 0; i < 7; ++i) {
            char line[16];
            snprintf(line, sizeof(line), "L%d\n", i);
            puts_fb(line);
        }
        assert(fbcon_test::fbcon_row == 4u && fbcon_test::fbcon_col == 0u);
        assert(fbcon_test::fbcon_chars[0][0] == 'L' && fbcon_test::fbcon_chars[0][1] == '3');
        assert(fbcon_test::fbcon_chars[1][0] == 'L' && fbcon_test::fbcon_chars[1][1] == '4');
        assert(fbcon_test::fbcon_chars[2][0] == 'L' && fbcon_test::fbcon_chars[2][1] == '5');
        assert(fbcon_test::fbcon_chars[3][0] == 'L' && fbcon_test::fbcon_chars[3][1] == '6');
        /* Bottom row must be all spaces AND black pixels in framebuffer */
        for (uint32_t c = 0; c < 8u; ++c) {
            assert(fbcon_test::fbcon_chars[4][c] == ' ');
        }
        for (uint32_t y = 4u * 32u; y < 5u * 32u; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                assert(fb[y * W + x] == 0xff000000u);
            }
        }
        /* Top row cell (0,1) must match glyph '3', NOT '0' */
        uint32_t px_row0_col1 = fb[0 * W + 16];
        uint32_t expected_px = (iso_font['3' * 16u + 0] & 1u) ? 0xffffffffu : 0xff000000u;
        assert(px_row0_col1 == expected_px);

        /* T8: sweetfbscroll=0 falls back cleanly to legacy wrap */
        fbcon_test::fbcon_scroll_en = 0u;
        fbcon_test::fbcon_init();
        for (int i = 0; i < 6; ++i) puts_fb("X\n");
        assert(fbcon_test::fbcon_row == 1u);
    }

    /* ---- T9..T10: IOQcomDWC3 VBUS hot-plug session sync ---- */
    {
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
        gVbusHookCalls.clear();
        sweet_dwc3_set_current_sink(sinkFn, &events);
        sweet_dwc3_set_vbus_hook(testVbusHook);
        sweet_dwc3_notify_gadget(1, 0x20000u);
        sweet_dwc3_notify_config(1, 500u, 0x20000u);
        sweet_dwc3_notify_link(2u, 0xe40c0u); /* suspended */
        assert(events.back().st == kIOQcomDwc3UsbCurrentSuspended && events.back().ma == 100u);

        /* T9: PM8150B VBUS drop clears stale SUSPENDED -> NONE/0 and invokes QSCRATCH hook(0) */
        sweet_dwc3_notify_vbus(0);
        assert(events.back().st == kIOQcomDwc3UsbCurrentNone && events.back().ma == 0u);
        assert(gVbusHookCalls.size() == 1 && gVbusHookCalls.back() == 0);
        IOQcomDwc3Snapshot snap;
        assert(dwc->copySnapshot(&snap) == kIOReturnSuccess);
        assert(!snap.vbusPresent && !snap.usbConfigured && snap.usbCurrentState == kIOQcomDwc3UsbCurrentNone);

        /* T10: PM8150B VBUS rise invokes QSCRATCH hook(1) */
        sweet_dwc3_notify_vbus(1);
        assert(gVbusHookCalls.size() == 2 && gVbusHookCalls.back() == 1);
        assert(dwc->copySnapshot(&snap) == kIOReturnSuccess && snap.vbusPresent);

        /* T11: Spurious DWC3 suspend on VBUS rise (wall charger, state=NONE)
         * must NOT enter USB SUSPENDED (100 mA), and subsequent active stays NONE. */
        size_t evBefore = events.size();
        sweet_dwc3_notify_link(2u, 0xe1fb1u); /* spurious suspend from NONE */
        assert(events.size() == evBefore);
        assert(dwc->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.usbCurrentState == kIOQcomDwc3UsbCurrentNone && snap.usbMaxMa == 0u);
        sweet_dwc3_notify_link(1u, 0x20000u); /* active without host enum */
        assert(events.size() == evBefore);
        assert(dwc->copySnapshot(&snap) == kIOReturnSuccess);
        assert(snap.usbCurrentState == kIOQcomDwc3UsbCurrentNone && snap.usbMaxMa == 0u);

        /* T12: 0231 SM8150 DEPCMD PHY guard (DWC_usb31 §3.2.2):
         * Nested epcmdPhyBegin/End clears BOTH SUSPHY(bit6) and ENBLSLPM(bit8)
         * and restores them only on the outermost epcmdPhyEnd. */
        *(uint32_t *)(gDwcCore + kIOQcomDwc3OffGusb2phycfg) = 0x102540u;
        sweet_dwc3_epcmd_phy_begin();
        assert(*(uint32_t *)(gDwcCore + kIOQcomDwc3OffGusb2phycfg) == 0x102400u);
        sweet_dwc3_epcmd_phy_begin(); /* nested */
        assert(*(uint32_t *)(gDwcCore + kIOQcomDwc3OffGusb2phycfg) == 0x102400u);
        sweet_dwc3_epcmd_phy_end(); /* inner end: must stay cleared */
        assert(*(uint32_t *)(gDwcCore + kIOQcomDwc3OffGusb2phycfg) == 0x102400u);
        sweet_dwc3_epcmd_phy_end(); /* outer end: restores both bits */
        assert(*(uint32_t *)(gDwcCore + kIOQcomDwc3OffGusb2phycfg) == 0x102540u);

        sweet_dwc3_set_current_sink(nullptr, nullptr);
        sweet_dwc3_set_vbus_hook(nullptr);
        dwc->stop(&prov);
        dwc->release();
    }

    printf("PASS: 0228..0231 IOQcomRTC + scrolling fbcon + VBUS/QSCRATCH + DEPCMD PHY guard T1..T12 (%zu log rows <= 254B)\n", gLogs.size());
    return 0;
}
'''


def build_and_run(rtc_src, pe_ser_src, dwc3_src, expect_pass=True, label='baseline'):
    with tempfile.TemporaryDirectory(prefix='mh2lm-0228-') as td:
        d = Path(td)
        inc = d / 'inc'
        for rel, content in STUBS.items():
            p = inc / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        dev_dir = d / 'dev'
        dev_dir.mkdir()
        for fn in ('sweet_spmi.h', 'sweet_log_level.h'):
            (dev_dir / fn).write_text((dev / fn).read_text())

        arm_dir = d / 'arm'
        arm_dir.mkdir()
        (arm_dir / 'IOQcomRTC.h').write_text(rtc_h)
        (arm_dir / 'IOQcomDWC3.h').write_text(dwc3_h)
        rtc_fixed = rtc_src.replace('../../../bsd/dev/sweet_spmi.h', 'sweet_spmi.h').replace(
            '../../../bsd/dev/sweet_log_level.h', 'sweet_log_level.h')
        dwc3_fixed = dwc3_src.replace('../../../bsd/dev/sweet_log_level.h', 'sweet_log_level.h')
        (arm_dir / 'IOQcomRTC.cpp').write_text(rtc_fixed)
        (arm_dir / 'IOQcomDWC3.cpp').write_text(dwc3_fixed)
        (d / 'fbcon_snippet.inc').write_text(extract_fbcon(pe_ser_src))
        (d / 'main.cpp').write_text(TEST_MAIN)

        bin_path = d / 'test'
        cxx = os.environ.get('CXX', 'clang++')
        cmd = [
            cxx, '-std=c++17', '-O1', '-g', '-Wall', '-Werror',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_MH2LM=1', '-DARM64_BOARD_CONFIG_SWEET=1',
            '-I', str(inc), '-I', str(dev_dir), '-I', str(arm_dir), '-I', str(d),
            str(d / 'main.cpp'),
            str(arm_dir / 'IOQcomRTC.cpp'),
            str(arm_dir / 'IOQcomDWC3.cpp'),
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


build_and_run(rtc_cpp, pe_serial_c, dwc3_cpp, expect_pass=True, label='baseline')

MUTATIONS = [
    ('M1_rtc_skip_publish_resource', 'rtc',
     'publishResource("IORTC", this);',
     '/* mutated: skipped publishResource */'),
    ('M2_rtc_skip_rollover_retry', 'rtc',
     'if (lsbAgain < v[0]) {',
     'if (false && lsbAgain < v[0]) {'),
    ('M3_rtc_wrong_epoch_anchor', 'rtc',
     'fOffsetSecs = (rawSecs >= kIOQcomRtcMinEpochSecs) ? 0LL : (int64_t)kIOQcomRtcDefaultAnchor;',
     'fOffsetSecs = 0LL;'),
    ('M4_rtc_ignore_set_offset', 'rtc',
     'fOffsetSecs = (int64_t)secs - (int64_t)rawSecs;',
     '(void)secs;'),
    ('M5_fbcon_skip_scroll', 'fbcon',
     'fbcon_scroll_up();',
     'fbcon_row = 0;'),
    ('M6_fbcon_skip_bottom_clear', 'fbcon',
     "if (fbcon_chars[last][c] != ' ') {\n\t\t\tfbcon_chars[last][c] = ' ';\n\t\t\tfbcon_draw_cell(last, c, ' ');\n\t\t}",
     "if (false && fbcon_chars[last][c] != ' ') {}"),
    ('M7_vbus_keep_stale_usb_state', 'dwc3',
     'if (!present) {\n\t\tfUsbConfigured = false;\n\t\tfUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentNone;\n\t\tfUsbMaxMa = 0u;\n\t}',
     'if (!present) {\n\t\tfUsbConfigured = false;\n\t}'),
    ('M8_vbus_skip_hook', 'dwc3',
     'if (hook) hook(present ? 1 : 0);',
     '(void)hook;'),
    ('M9_suspend_from_none_allowed', 'dwc3',
     'if (fUsbCurrentState == (uint32_t)kIOQcomDwc3UsbCurrentUnconfigured ||\n\t\t    fUsbCurrentState == (uint32_t)kIOQcomDwc3UsbCurrentConfigured) {',
     'if (true) {'),
    ('M10_epcmd_phy_skip_enblslpm', 'dwc3',
     'uint32_t mask = kIOQcomDwc3Gusb2PhySusphy | kIOQcomDwc3Gusb2PhyEnblslpm;',
     'uint32_t mask = kIOQcomDwc3Gusb2PhySusphy;'),
]

killed = 0
for name, target, old, new in MUTATIONS:
    r_s, f_s, d_s = rtc_cpp, pe_serial_c, dwc3_cpp
    if target == 'rtc':
        assert old in r_s, f'missing anchor {name}'
        r_s = r_s.replace(old, new, 1)
    elif target == 'fbcon':
        assert old in f_s, f'missing anchor {name}'
        f_s = f_s.replace(old, new, 1)
    elif target == 'dwc3':
        assert old in d_s, f'missing anchor {name}'
        d_s = d_s.replace(old, new, 1)
    build_and_run(r_s, f_s, d_s, expect_pass=False, label=name)
    killed += 1

print(f'PASS: {killed}/{len(MUTATIONS)} 0228 mutations killed')
