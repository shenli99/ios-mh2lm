#!/usr/bin/env python3
"""G2 host test: IOQcomGPIDMA hardware GSI/GPI DMA engine on QUPv3_2 HLOS GPII 1
(0x00c24000), coordinating IOQcomQupClock + IOQcomSMMU + IOQcomIommuDomain +
IOQcomGpiRing. Verifies 0-write start, secure GPII 0/2 refusal, gIOPowerPlane
attachment & OFF refusal, clock-before-MMIO gate, SMMU 0x07b6 bind before GPII
programming, EV0/CH0/CH1 ALLOCATE -> START -> submit/poll -> STOP -> RESET ->
DE_ALLOC -> EV DE_ALLOC -> SMMU unbind -> clock restore, zero leaks, <= 254 B
log rows, and 6/6 mutations killed.

Usage: test-mh2lm-g2-gpi-dma.py EXTRACTED_XNU
"""
from pathlib import Path
import os, re, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
dom_h = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.h').read_text()
dom_cpp = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.cpp').read_text()
ring_h = (root / 'iokit/Kernel/arm/IOQcomGpiRing.h').read_text()
ring_cpp = (root / 'iokit/Kernel/arm/IOQcomGpiRing.cpp').read_text()
smmu_h = (root / 'iokit/Kernel/arm/IOQcomSMMU.h').read_text()
smmu_cpp = (root / 'iokit/Kernel/arm/IOQcomSMMU.cpp').read_text()
clk_h = (root / 'iokit/Kernel/arm/IOQcomQupClock.h').read_text()
clk_cpp = (root / 'iokit/Kernel/arm/IOQcomQupClock.cpp').read_text()
gpi_h = (root / 'iokit/Kernel/arm/IOQcomGPIDMA.h').read_text()
gpi_cpp = (root / 'iokit/Kernel/arm/IOQcomGPIDMA.cpp').read_text()
files_arm64 = (root / 'iokit/conf/files.arm64').read_text()
cfg_tables = (root / 'iokit/KernelConfigTables.cpp').read_text()
board_c = (root / 'bsd/dev/sweet_board.c').read_text()

assert 'iokit/Kernel/arm/IOQcomGPIDMA.cpp' in files_arm64
assert "'IOClass'         = IOQcomGPIDMA;" in cfg_tables
assert "'IOProviderClass' = IOQcomGPIDMADevice;" in cfg_tables
assert 'sweet_gpi_dma_start()' in board_c
assert 'sweet_gpi_verify_g2()' in board_c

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

def run_test(tu_gpi, label, expect_pass=True):
    s_tu = strip_includes(smmu_cpp)
    s_tu = replace_fn(s_tu, 'smmuRead32', 'return hwRead32(base, off);')
    s_tu = replace_fn(s_tu, 'smmuWrite32', 'hwWrite32(base, off, v);')
    s_tu = replace_fn(s_tu, 'smmuRead64', 'return hwRead64(base, off);')
    s_tu = replace_fn(s_tu, 'smmuWrite64', 'hwWrite64(base, off, v);')
    s_tu = replace_fn(s_tu, 'smmuCleanRange', '(void)va; (void)len;')

    c_tu = strip_includes(clk_cpp)
    c_tu = replace_fn(c_tu, 'qupRead32', 'return hwRead32(base, off);')
    c_tu = replace_fn(c_tu, 'qupWrite32', 'hwWrite32(base, off, v);')

    g_tu = strip_includes(tu_gpi)
    g_tu = replace_fn(g_tu, 'gpiRead32', 'return hwRead32(base, off);')
    g_tu = replace_fn(g_tu, 'gpiWrite32', 'hwWrite32(base, off, v);')
    g_tu = replace_fn(g_tu, 'gpiFlushRange', '(void)va; (void)len;')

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
#define ARM64_BOARD_CONFIG_MH2LM 1
#define PAGE_MASK 0x3fffu
#define trunc_page(x) ((x)&~uintptr_t(PAGE_MASK))
#define round_page(x) (((x)+PAGE_MASK)&~uintptr_t(PAGE_MASK))
#define VM_WIMG_IO 7u
using vm_offset_t = uintptr_t;
using vm_size_t = size_t;
using mach_vm_size_t = size_t;
using IOByteCount = size_t;
using IOPhysicalAddress = uint64_t;
using IOReturn = int;
using IOOptionBits = unsigned;
using IOPMPowerFlags = unsigned long;
static constexpr int kIOReturnSuccess=0, kIOReturnNotReady=1, kIOReturnNotPermitted=2,
    kIOReturnIOError=3, kIOReturnBadArgument=4, kIOReturnNoMemory=5, kIOReturnBusy=6,
    kIOReturnNotFound=7, kIOReturnUnsupported=8, kIOReturnNoResources=9, kIOReturnTimeout=10;
enum : unsigned long {
    kIOPMPowerStateVersion1=1, kIOPMPowerOn=0x00000002, kIOPMDeviceUsable=0x00008000, kIOPMAckImplied=0
};
enum : unsigned {
    kIODirectionInOut=3, kIOMemoryPhysicallyContiguous=0x10,
    kIOMemoryMapperNone=0x20, kIOMapWriteCombineCache=0x40
};
static void *kernel_task = (void *)0x1;
struct IOPMPowerState {
    unsigned long version;
    IOPMPowerFlags capabilityFlags, outputPowerCharacter, inputPowerRequirement;
    unsigned long staticPower, stateOrder, powerToAttain, timeToAttain, settleUpTime, timeToLower, settleDownTime, powerDomainBudget;
};
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define APPLE_KEXT_OVERRIDE override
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
static void delay(unsigned) {}
static void IOSleep(unsigned) {}
static size_t gHeapAllocs = 0, gHeapFrees = 0, gBmdAllocs = 0, gBmdFrees = 0;
static uint64_t gNextDmaPa = 0x88000000ULL;
static void *IOMalloc(size_t sz) { gHeapAllocs++; return std::malloc(sz); }
static void IOFree(void *p, size_t) { if (p) { gHeapFrees++; std::free(p); } }
static std::vector<std::string> gLogs;
static void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gLogs.emplace_back(buf);
}
#define SWEET_LOG_INFO(...) IOLog("[INFO] " __VA_ARGS__)
#define SWEET_LOG_WARN(...) IOLog("[WARN] " __VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog("[ERROR] " __VA_ARGS__)

class IOBufferMemoryDescriptor {
    void *mem_;
    size_t len_;
    uint64_t pa_;
    bool prepared_ = false;
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *, unsigned, mach_vm_size_t sz, uint64_t mask) {
        assert(mask == 0xffffffffULL);
        auto *d = new IOBufferMemoryDescriptor();
        d->mem_ = std::aligned_alloc(4096, sz);
        assert(d->mem_);
        d->len_ = sz;
        d->pa_ = gNextDmaPa;
        gNextDmaPa += ((sz + 4095) & ~size_t(4095));
        gBmdAllocs++;
        return d;
    }
    void *getBytesNoCopy() { return mem_; }
    size_t getLength() { return len_; }
    IOReturn prepare(unsigned) { prepared_ = true; return kIOReturnSuccess; }
    IOReturn complete(unsigned) { assert(prepared_); prepared_ = false; return kIOReturnSuccess; }
    IOPhysicalAddress getPhysicalSegment(size_t, IOByteCount *seg, unsigned) { *seg = len_; return pa_; }
    void release() { assert(!prepared_); std::free(mem_); gBmdFrees++; delete this; }
};

struct IORegistryPlane {};
static IORegistryPlane gPlaneObj;
static const IORegistryPlane *gIOPowerPlane = &gPlaneObj;
struct OSDictionary {};
struct OSObject {
    std::atomic<int> refs{1};
    std::string objName;
    virtual ~OSObject() = default;
    virtual void free() { delete this; }
    void retain() { refs.fetch_add(1); }
    void release() { if (refs.fetch_sub(1) == 1) free(); }
    const char *getName() const { return objName.c_str(); }
    void setName(const char *n) { objName = n ? n : ""; }
};
struct IORegistryEntry : OSObject {
    IORegistryEntry *pmParent = nullptr;
    IORegistryEntry *getParentEntry(const IORegistryPlane *) const { return pmParent; }
};
enum { kIOServiceSynchronous = 1 };
struct IOService : IORegistryEntry {
    static IOService *sPlatform;
    static IOService *sRootDomain;
    static IOService *sSmmu;
    static IOService *sQupClk;
    static IOService *sGpiDma;
    bool pmInited = false, pmJoined = false, pmReg = false;
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    bool attach(IOService *) { return true; }
    void registerService(unsigned = 0);
    static IOService *getPlatform() { return sPlatform; }
    static IOService *getPMRootDomain() { return sRootDomain; }
    void PMinit() { pmInited = true; }
    void joinPMtree(IOService *child) { child->pmJoined = true; child->pmParent = this; }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { pmReg = true; return kIOReturnSuccess; }
    void PMstop() { pmInited = false; pmJoined = false; pmReg = false; pmParent = nullptr; }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
};
IOService *IOService::sPlatform = nullptr;
IOService *IOService::sRootDomain = nullptr;
IOService *IOService::sSmmu = nullptr;
IOService *IOService::sQupClk = nullptr;
IOService *IOService::sGpiDma = nullptr;
#define OSTypeAlloc(T) (new T())

static std::map<uint64_t, uint32_t> gRegs;
static std::vector<std::pair<uint64_t, uint32_t>> gWrites;
static uint32_t gEvState = 0u, gChState[2] = {0u, 0u};
static uint32_t gSrcEvIrq = 0u, gSrcChIrq = 0u, gGlobIrq = 0u, gErrLog = 0u;
static bool gForceCmdTimeout = false;
static bool gInjectGlobErr = false;
static bool gInjectSmmuFault = false;
static std::vector<std::pair<uint32_t, uint32_t>> gCmdSeq; /* (isEv<<8 | ch, op) */

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int) {
    /* CRITICAL HARDWARE ISOLATION:
     * 1) ABL SMMU CB0..CB3 (0x15080000..0x15083fff) MUST NEVER BE MAPPED!
     * 2) Secure GPII 0 (0x00c20000) & GPII 2 (0x00c28000) MUST NEVER BE MAPPED! */
    assert(!(phys >= 0x15080000u && phys < 0x15084000u));
    assert(!(phys >= 0x00c20000u && phys < 0x00c24000u));
    assert(!(phys >= 0x00c28000u && phys < 0x00c2c000u));
    (void)size;
    return phys;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}
extern "C" void flush_dcache(vm_offset_t, unsigned, int) {}

static bool qup2ClocksOn() {
    uint32_t v = gRegs[0x00152014u];
    return (v & 0x16u) == 0x16u;
}

static uint32_t hwRead32(vm_offset_t base, uint32_t off) {
    uint64_t pa = (uint64_t)base + off;
    if (base == 0x00c24000u) {
        /* Clock-before-MMIO hardware invariant! */
        assert(qup2ClocksOn());
        if (off == 0x0000u) return (gRegs[pa] & ~0x00f00000u) | (gChState[0] << 20);
        if (off == 0x0080u) return (gRegs[pa] & ~0x00f00000u) | (gChState[1] << 20);
        if (off == 0x1000u) return (gRegs[pa] & ~0x00f00000u) | (gEvState << 20);
        if (off == 0x3090u) return gSrcChIrq;
        if (off == 0x3094u) return gSrcEvIrq;
        if (off == 0x3100u) return gInjectGlobErr ? 1u : gGlobIrq;
        if (off == 0x3200u) return gErrLog;
        return gRegs[pa];
    }
    if (pa == 0x0011e004u) return 0u;
    if (pa == 0x0011e008u) return 0x80000002u; /* S_AHB HW_CTL */
    if (pa == 0x0011e144u) return (gRegs[0x00152014u] & (1u << 4)) ? 0x00004220u : 0x80004220u;
    if (base >= 0x15084000u && off == 0x7f4u) return 0u;
    if (base >= 0x15084000u && off == 0x58u) return gInjectSmmuFault ? 0x00000402u : 0x00000400u;
    return gRegs[pa];
}

static uint64_t hwRead64(vm_offset_t base, uint32_t off) {
    assert((off & 7u) == 0u);
    return ((uint64_t)hwRead32(base, off + 4u) << 32) | (uint64_t)hwRead32(base, off);
}

static void hwWrite32(vm_offset_t base, uint32_t off, uint32_t val) {
    uint64_t pa = (uint64_t)base + off;
    /* ABL SMMU protection */
    assert(pa != 0x15000000u);
    assert(!(pa >= 0x15000800u && pa < 0x15000818u));
    assert(!(pa >= 0x15000c00u && pa < 0x15000c18u));
    assert(!(pa >= 0x15001000u && pa < 0x15001010u));
    assert(!(pa >= 0x15001800u && pa < 0x15001810u));
    assert(!(pa >= 0x15080000u && pa < 0x15084000u));
    gWrites.push_back({pa, val});

    if (base == 0x00c24000u) {
        assert(qup2ClocksOn());
        /* SMMU SMR[6] for 0x07b6 MUST be programmed before GPII 1 commands! */
        if (off == 0x3010u || off == 0x3008u) {
            assert((gRegs[0x15000818u] & 0x80007fffu) == (0x80000000u | 0x07b6u));
        }
        if (off == 0x3010u) { /* EV_CH_CMD */
            uint32_t op = (val >> 24) & 0xffu;
            gCmdSeq.push_back({0x100u, op});
            if (!gForceCmdTimeout) {
                if (op == 0u) gEvState = 1u;
                /* op == 10 (DE_ALLOC) leaves HW EV state unchanged (gpi.c:1404) */
                gSrcEvIrq |= 1u;
            }
            return;
        }
        if (off == 0x3008u) { /* CH_CMD */
            uint32_t op = (val >> 24) & 0xffu;
            uint32_t ch = val & 0xffu;
            assert(ch < 2u);
            gCmdSeq.push_back({ch, op});
            if (!gForceCmdTimeout) {
                if (op == 0u) gChState[ch] = 1u;
                else if (op == 1u) gChState[ch] = 2u;
                else if (op == 2u) gChState[ch] = 3u;
                else if (op == 9u) gChState[ch] = 1u;
                /* op == 10 (DE_ALLOC) leaves HW CH state unchanged (gpi.c:1218) */
                gSrcChIrq |= (1u << ch);
            }
            return;
        }
        if (off == 0x30a0u) { gSrcChIrq &= ~val; return; }
        if (off == 0x30a4u) { gSrcEvIrq &= ~val; return; }
        if (off == 0x3110u) { gGlobIrq &= ~val; return; }
        if (off == 0x3200u) { gErrLog = val; return; }
        gRegs[pa] = val;
        return;
    }
    gRegs[pa] = val;
}

static void hwWrite64(vm_offset_t base, uint32_t off, uint64_t val) {
    assert((off & 7u) == 0u);
    hwWrite32(base, off, (uint32_t)(val & 0xffffffffULL));
    hwWrite32(base, off + 4u, (uint32_t)(val >> 32));
}
'''

    harness = r'''
void IOService::registerService(unsigned opts) {
    if (opts != kIOServiceSynchronous) return;
    if (objName == "apps-smmu") {
        auto *d = new IOQcomSMMU(); assert(d->init() && d->start(this)); sSmmu = d;
    } else if (objName == "qup2-clock") {
        auto *d = new IOQcomQupClock(); assert(d->init() && d->start(this)); sQupClk = d;
    } else if (objName == "gpi-dma2") {
        auto *d = new IOQcomGPIDMA(); assert(d->init() && d->start(this)); sGpiDma = d;
    }
}

static void seedSilicon() {
    gRegs.clear(); gWrites.clear(); gCmdSeq.clear();
    gEvState = 0u; gChState[0] = 0u; gChState[1] = 0u;
    gSrcEvIrq = 0u; gSrcChIrq = 0u; gGlobIrq = 0u; gErrLog = 0u;
    gForceCmdTimeout = false; gInjectGlobErr = false; gInjectSmmuFault = false;
    gRegs[0x15000000u] = 0x002b0406u;
    gRegs[0x15000020u] = 0x4c017e5eu;
    gRegs[0x15000024u] = 0x60000038u;
    gRegs[0x15000028u] = 0x00005555u;
    gRegs[0x15000048u] = 0x00000000u;
    auto setSmr = [](uint32_t idx, uint32_t sid, uint32_t mask, uint32_t cb) {
        gRegs[0x15000800u + idx * 4u] = 0x80000000u | (mask << 16) | sid;
        gRegs[0x15000c00u + idx * 4u] = cb;
    };
    setSmr(0, 0x06a0u, 0, 0); setSmr(1, 0x06c0u, 0, 0);
    setSmr(2, 0x0300u, 0, 1); setSmr(3, 0x0800u, 0x420u, 2);
    setSmr(4, 0x0140u, 0, 3); setSmr(5, 0x0160u, 0, 3);
    for (uint32_t cb = 0; cb < 4u; ++cb) {
        gRegs[0x15001000u + cb * 4u] = 0x00010000u;
        gRegs[0x15001800u + cb * 4u] = 0x00000001u;
    }
    gRegs[0x00152014u] = 0u; /* QUPv3_2 clocks initially OFF */
}

int main() {
    IOService platform, rootDomain;
    platform.setName("IOPlatformExpert");
    rootDomain.setName("IOPMrootDomain");
    IOService::sPlatform = &platform;
    IOService::sRootDomain = &rootDomain;

    seedSilicon();
    gLogs.clear();
    assert(sweet_smmu_start() == 0);
    assert(sweet_qup2_clock_start() == 0);
    assert(sweet_gpi_dma_start() == 0);
    assert(gWrites.empty()); /* ALL 3 drivers MUST perform 0 MMIO writes at start()! */

    /* T1: Secure GPII 0/2 refusal & HLOS GPII 1/3..7 allowlist */
    assert(!IOQcomGPIDMA::isHlosGpiiAllowed(0u));
    assert(IOQcomGPIDMA::isHlosGpiiAllowed(1u));
    assert(!IOQcomGPIDMA::isHlosGpiiAllowed(2u));
    assert(IOQcomGPIDMA::isHlosGpiiAllowed(3u));
    assert(!IOQcomGPIDMA::isHlosGpiiAllowed(8u));
    assert(!IOQcomGPIDMA::isHlosGpiiAllowed(13u));

    IOQcomGPIDMA *gpi = IOQcomGPIDMA::copyController();
    assert(gpi != nullptr);

    /* T2: Power plane attached to IOPMrootDomain & refuses OFF */
    IOQcomGpiDmaPowerPlaneState pm{};
    assert(gpi->copyPowerPlaneState(&pm) == kIOReturnSuccess);
    assert(pm.registryConnected && std::strcmp(pm.parentName, "IOPMrootDomain") == 0);
    assert(gpi->requestPowerPlaneTransition(0u, &pm) == kIOReturnUnsupported);
    assert(pm.refusedTransitions == 1u);

    /* T3: Full G2 lifecycle (open -> verify EV/CH0/CH1 STARTED + SMMU + clocks -> close) */
    IOQcomGpiDmaG2Report rep{};
    assert(gpi->runG2LifecycleVerification(&rep) == kIOReturnSuccess);
    assert(rep.passed && rep.openInfo.opened && rep.deallocated && rep.clocksRestored);
    assert(rep.openInfo.cb == 4u && rep.openInfo.smr == 6u);
    assert(rep.openInfo.evState == 1u && rep.openInfo.ch0State == 2u && rep.openInfo.ch1State == 2u);
    assert(rep.gfsrAfter == 0u && gRegs[0x00152014u] == 0u);
    assert(gBmdAllocs == gBmdFrees && gHeapAllocs == gHeapFrees);

    /* Verify exact command order:
     * EV ALLOC -> CH0 ALLOC -> CH1 ALLOC -> CH0 START -> CH1 START ->
     * CH1 STOP -> CH1 RESET -> CH1 DE_ALLOC -> CH0 STOP -> CH0 RESET -> CH0 DE_ALLOC -> EV DE_ALLOC */
    std::vector<std::pair<uint32_t, uint32_t>> expectedSeq = {
        {0x100u, 0u}, {0u, 0u}, {1u, 0u}, {0u, 1u}, {1u, 1u},
        {1u, 2u}, {1u, 9u}, {1u, 10u}, {0u, 2u}, {0u, 9u}, {0u, 10u}, {0x100u, 10u}
    };
    assert(gCmdSeq == expectedSeq);
    /* Verify SCRATCH_0 encodings (CH0 pair=1 proto=3 seid=0 -> 0x10030; CH1 pair=0 -> 0x30) */
    assert(gRegs[0x00c24060u] == 0x00010030u);
    assert(gRegs[0x00c240e0u] == 0x00000030u);
    /* Verify interrupts disabled on close */
    assert(gRegs[0x00c27180u] == 0u && gRegs[0x00c27088u] == 0u);

    /* T4: Open -> submit TX/RX TRE -> doorbell rung -> close cleanly */
    IOQcomGpiDmaOpenInfo oi{};
    assert(gpi->openSe17I2c(&oi) == kIOReturnSuccess);
    assert(gpi->openSe17I2c(&oi) == kIOReturnBusy); /* double open refused */
    IOQcomGpiTre tre{};
    IOQcomGpiTreFlags fl{false, false, true, false, false};
    IOQcomGpiI2cGo go{0, 0x20u, kIOQcomGpiI2cOpRead, 4u};
    assert(ioQcomGpiEncodeI2cGo(go, fl, &tre) == kIOReturnSuccess);
    assert(gpi->submitTxTres(&tre, 1u) == kIOReturnSuccess);
    assert(gRegs[0x00c26000u] == 0x00101010u); /* CH0 doorbell updated by 16 B */
    bool clkRest = false;
    assert(gpi->closeSe17I2c(&clkRest) == kIOReturnSuccess && clkRest);
    assert(gBmdAllocs == gBmdFrees && gHeapAllocs == gHeapFrees);

    /* T5: Command timeout cleanly rolls back clocks, SMMU, DMA buffers with zero leaks */
    gForceCmdTimeout = true;
    assert(gpi->openSe17I2c(&oi) == kIOReturnTimeout);
    assert(gRegs[0x00152014u] == 0u); /* clocks released */
    assert((gRegs[0x15000818u] & 0x80000000u) == 0u); /* SMR cleared */
    assert(gBmdAllocs == gBmdFrees && gHeapAllocs == gHeapFrees);
    gForceCmdTimeout = false;

    /* T6: Global GPI error & SMMU fault both fail openSe17I2c cleanly with rollback */
    gInjectGlobErr = true;
    assert(gpi->openSe17I2c(&oi) == kIOReturnIOError);
    assert(gRegs[0x00152014u] == 0u && gBmdAllocs == gBmdFrees && gHeapAllocs == gHeapFrees);
    gInjectGlobErr = false;

    gInjectSmmuFault = true;
    assert(gpi->openSe17I2c(&oi) == kIOReturnIOError);
    assert(gRegs[0x00152014u] == 0u && gBmdAllocs == gBmdFrees && gHeapAllocs == gHeapFrees);
    gInjectSmmuFault = false;

    /* Console row length budget (<= 254 B) */
    for (const auto &row : gLogs) {
        size_t len = row.size();
        if (len && row.back() == '\n') len--;
        assert(len <= 254u);
    }

    gpi->release();
    IOService::sGpiDma->willTerminate(&platform, 0); IOService::sGpiDma->stop(&platform); IOService::sGpiDma->release();
    IOService::sQupClk->willTerminate(&platform, 0); IOService::sQupClk->stop(&platform); IOService::sQupClk->release();
    IOService::sSmmu->willTerminate(&platform, 0); IOService::sSmmu->stop(&platform); IOService::sSmmu->release();

    std::printf("PASS: G2 IOQcomGPIDMA (%s)\n", "''' + label + r'''");
    return 0;
}
'''

    with tempfile.TemporaryDirectory(prefix='mh2lm-g2-') as d:
        src = Path(d) / 'test.cpp'
        binp = Path(d) / 'test'
        src.write_text(
            prelude +
            strip_includes(dom_h) + '\n' + strip_includes(dom_cpp) + '\n' +
            strip_includes(ring_h) + '\n' + strip_includes(ring_cpp) + '\n' +
            strip_includes(smmu_h) + '\n' + s_tu + '\n' +
            strip_includes(clk_h) + '\n' + c_tu + '\n' +
            strip_includes(gpi_h) + '\n' + g_tu + '\n' +
            harness)
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g',
                        '-fsanitize=address,undefined', str(src), '-o', str(binp)], check=True)
        res = subprocess.run([str(binp)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'),
                             capture_output=True, text=True)
        if expect_pass:
            if res.returncode != 0:
                sys.stderr.write(res.stdout + res.stderr)
                raise AssertionError(f'{label} failed rc={res.returncode}')
            print(res.stdout.strip())
        else:
            assert res.returncode != 0, f'MUTATION SURVIVED: {label}'
            print(f'KILLED mutation: {label} (rc={res.returncode})')

run_test(gpi_cpp, 'baseline-T1-T6', expect_pass=True)

mutations = [
    ('M1_allow_secure_gpii0',
     'return ((kIOQcomGpi2HlosMask & (1u << gpii)) != 0u);',
     'return true;'),
    ('M2_skip_ev_alloc_before_ch',
     'rc = sendEvCmdLocked(kIOQcomGpiHwOpAllocate, 1u, true, &info.evState);',
     'rc = kIOReturnSuccess; info.evState = 1u;'),
    ('M3_skip_ch_stop_before_reset',
     'IOReturn r = sendChCmdLocked(u, kIOQcomGpiHwOpStop,',
     'IOReturn r = kIOReturnSuccess; if (false) r = sendChCmdLocked(u, kIOQcomGpiHwOpStop,'),
    ('M4_skip_disable_interrupts_on_close',
     'if (fIrqConfigured) {\n\t\t\tdisableInterruptsLocked();\n\t\t}',
     'if (false && fIrqConfigured) { disableInterruptsLocked(); }'),
    ('M5_ignore_glob_irq_error',
     'if (info.globIrq != 0u || info.smmuGfsr != 0u ||',
     'if (false || info.smmuGfsr != 0u ||'),
    ('M6_wrong_scratch0_pair',
     'uint32_t pair = (ch == 0u) ? 1u : 0u;',
     'uint32_t pair = ch;'),
]
for mname, old, new in mutations:
    assert old in gpi_cpp, f'missing anchor for {mname}'
    run_test(gpi_cpp.replace(old, new, 1), mname, expect_pass=False)

print('ALL G2 IOQcomGPIDMA tests + 6/6 mutations PASSED')
