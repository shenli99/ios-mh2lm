#!/usr/bin/env python3
"""Q1 + Q0b/G0b host test: IOQcomQupClock single-writer GCC QUPv3_2 clock controller
(0x0011e000 + 0x00152000, 0 writes at start, vendor M_AHB->S_AHB(HW_CTL)->S0 enable
& reverse disable order, refcounting, rollback on timeout, Q0b/G0b read-only SE17
& HLOS GPII 1 probe never touching GPII 0/2, gIOPowerPlane, <=254B rows, 6/6 mutations).

Usage: test-mh2lm-q1-qup-clock.py EXTRACTED_XNU
"""
from pathlib import Path
import os, re, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
q_h = (root / 'iokit/Kernel/arm/IOQcomQupClock.h').read_text()
q_cpp = (root / 'iokit/Kernel/arm/IOQcomQupClock.cpp').read_text()
board_c = (root / 'bsd/dev/sweet_board.c').read_text()
files_arm64 = (root / 'iokit/conf/files.arm64').read_text()
cfg_tables = (root / 'iokit/KernelConfigTables.cpp').read_text()

assert 'iokit/Kernel/arm/IOQcomQupClock.cpp' in files_arm64
assert "'IOClass'         = IOQcomQupClock;" in cfg_tables
assert "'IOProviderClass' = IOQcomQupClockDevice;" in cfg_tables
assert 'sweet_qup2_clock_start()' in board_c
assert 'sweet_qup2_probe_clocked()' in board_c
assert board_c.index('sweet_platform_probe_run()') < board_c.index('sweet_qup2_probe_clocked()')
# Never touch secure GPII 0 (0xc20000) or GPII 2 (0xc28000).
for banned in ('0x00c20000', '0xc20000', '0x00c28000', '0xc28000'):
    assert banned not in q_cpp and banned not in q_h, f'secure GPII address {banned} forbidden'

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

def run_test(tu_cpp, label, expect_pass=True):
    tu = strip_includes(tu_cpp)
    tu = replace_fn(tu, 'qupRead32', 'return hwRead(base, off);')
    tu = replace_fn(tu, 'qupWrite32', 'hwWrite(base, off, v);')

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
using IOReturn = int;
using IOOptionBits = unsigned;
using IOPMPowerFlags = unsigned long;
static constexpr int kIOReturnSuccess=0, kIOReturnNotReady=1, kIOReturnNotPermitted=2,
    kIOReturnIOError=3, kIOReturnBadArgument=4, kIOReturnNoMemory=5, kIOReturnBusy=6,
    kIOReturnNotFound=7, kIOReturnUnsupported=8, kIOReturnTimeout=9;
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
    static IOService *sMatchedDriver;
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
IOService *IOService::sMatchedDriver = nullptr;
#define OSTypeAlloc(T) (new T())

static std::map<uint64_t, uint32_t> gRegs;
static std::vector<std::pair<uint64_t, uint32_t>> gWrites;
static bool gForceS0Timeout = false;

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t, unsigned int) {
    /* Verify we never map secure GPII 0 or GPII 2 */
    assert(phys != 0x00c20000u && phys != 0x00c28000u);
    return phys;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}

static uint32_t hwRead(vm_offset_t base, uint32_t off) {
    uint64_t pa = (uint64_t)base + off;
    /* Any QUPv3_2/SE17/GPII 1 read MUST happen with AHB voted ON! */
    if (base == 0x00cc0000u || base == 0x00c80000u || base == 0x00c24000u) {
        uint32_t v2 = gRegs[0x00152014u];
        assert((v2 & 0x6u) == 0x6u);
    }
    auto it = gRegs.find(pa);
    return it == gRegs.end() ? 0u : it->second;
}

static void hwWrite(vm_offset_t base, uint32_t off, uint32_t val) {
    /* Only GCC_APCS_CLOCK_BRANCH_ENA_VOTE_2 (0x00152014) may EVER be written! */
    uint64_t pa = (uint64_t)base + off;
    assert(pa == 0x00152014u);
    gWrites.push_back({pa, val});
    gRegs[pa] = val;
    /* Simulate SM8150 hardware:
     * - M_AHB (0x1e004): CLK_OFF clears when BIT(2) set
     * - S_AHB (0x1e008): HW_CTL bit 1 stays set & CLK_OFF stays 1 while idle!
     * - S0 (0x1e144): CLK_OFF clears when BIT(4) set unless gForceS0Timeout */
    gRegs[0x0011e004u] = (val & (1u << 2)) ? 0x00000000u : 0x80000000u;
    gRegs[0x0011e008u] = 0x80000002u; /* HW_CTL=1, CLK_OFF=1 (exact 0207 real silicon!) */
    if (!gForceS0Timeout && (val & (1u << 4))) {
        gRegs[0x0011e144u] = 0x00004220u;
    } else {
        gRegs[0x0011e144u] = 0x80004220u;
    }
}
'''

    harness = r'''
void IOService::registerService(unsigned opts) {
    if (opts == kIOServiceSynchronous && objName == "qup2-clock") {
        auto *drv = new IOQcomQupClock();
        assert(drv->init());
        if (drv->start(this)) sMatchedDriver = drv;
        else drv->release();
    }
}

static void seedSilicon() {
    gRegs.clear();
    gWrites.clear();
    gForceS0Timeout = false;
    /* Exact 0207 arrival state */
    gRegs[0x0011e004u] = 0x00000000u; /* M_AHB */
    gRegs[0x0011e008u] = 0x80000002u; /* S_AHB (HW_CTL=1, CLK_OFF=1) */
    gRegs[0x0011e144u] = 0x80004220u; /* S0 */
    gRegs[0x0011e148u] = 0x80000000u; /* S0 CMD_RCGR */
    gRegs[0x0011e14cu] = 0x00000000u; /* S0 CFG_RCGR */
    gRegs[0x00152014u] = 0x00000000u; /* VOTE_2 (unrelated bit 12 tested below) */
    /* Simulated SE17 & GPII 1 registers */
    gRegs[0x00cc0004u] = 0x02000100u; /* QUPV3_HW_VER */
    gRegs[0x00c80040u] = 0x00000000u; /* SE17 ST */
    gRegs[0x00c80048u] = 0x00000000u; /* SE17 MCLK */
    gRegs[0x00c80068u] = 0x30010002u; /* proto=3 (I2C) */
    gRegs[0x00c80258u] = 0x00000001u; /* DMA mode */
    gRegs[0x00c80e24u] = 0x00410000u; /* HWP0 */
    gRegs[0x00c80e28u] = 0x00000010u; /* HWP1 */
    gRegs[0x00c24000u] = 0x00000000u; /* GPII 1 CH0 */
    gRegs[0x00c24080u] = 0x00000000u; /* GPII 1 CH1 */
    gRegs[0x00c25000u] = 0x00000000u; /* GPII 1 EV0 */
    gRegs[0x00c27080u] = 0x00000000u; /* TYPE_IRQ */
    gRegs[0x00c27088u] = 0x0000007fu; /* TYPE_IRQ_MSK */
    gRegs[0x00c27100u] = 0x00000000u; /* GLOB_ST */
    gRegs[0x00c27200u] = 0x00000000u; /* ERR_LOG */
}

int main() {
    IOService platform, rootDomain;
    platform.setName("IOPlatformExpert");
    rootDomain.setName("IOPMrootDomain");
    IOService::sPlatform = &platform;
    IOService::sRootDomain = &rootDomain;

    /* T1: Start with 0 writes, Power Plane attached, OFF refused, singleton guard */
    seedSilicon();
    gRegs[0x00152014u] = (1u << 12); /* unrelated bit 12 must be preserved across RMW! */
    gLogs.clear();
    assert(sweet_qup2_clock_start() == 0);
    assert(gWrites.empty());
    IOQcomQupClock *ctrl = IOQcomQupClock::copyController();
    assert(ctrl != nullptr);

    IOQcomQupClkPowerPlaneState pm{};
    assert(ctrl->copyPowerPlaneState(&pm) == kIOReturnSuccess);
    assert(pm.registryConnected && std::strcmp(pm.parentName, "IOPMrootDomain") == 0);
    assert(ctrl->requestPowerPlaneTransition(0, &pm) == kIOReturnUnsupported);

    auto *rival = new IOQcomQupClock();
    assert(rival->init() && !rival->start(&platform));
    rival->release();

    /* T2: Q0b/G0b clocked probe enables M_AHB->S_AHB(HW_CTL)->S0, reads SE17+GPII 1, restores clean */
    IOQcomQup2ProbeResult pr{};
    assert(ctrl->runClockedSe17GpiiProbe(&pr) == kIOReturnSuccess);
    assert(pr.ahbAcquired && pr.s0Acquired && pr.se17Read && pr.gsiRead && pr.restoredClean);
    assert(pr.wrapVer == 0x02000100u && pr.seProto == 3u && pr.seDmaEn == 1u);
    assert(pr.gpiiMsk == 0x7fu);
    /* Unrelated bit 12 in 0x52014 preserved, all QUP2 bits restored to 0 */
    assert(gRegs[0x00152014u] == (1u << 12));
    /* Verify exact vendor enable order (BIT2 -> BIT1 -> BIT4) and reverse disable (BIT4 -> BIT1 -> BIT2) */
    assert(gWrites.size() == 6u);
    assert((gWrites[0].second & 0x16u) == 0x04u); /* M_AHB */
    assert((gWrites[1].second & 0x16u) == 0x06u); /* + S_AHB */
    assert((gWrites[2].second & 0x16u) == 0x16u); /* + S0 */
    assert((gWrites[3].second & 0x16u) == 0x06u); /* - S0 */
    assert((gWrites[4].second & 0x16u) == 0x04u); /* - S_AHB */
    assert((gWrites[5].second & 0x16u) == 0x00u); /* - M_AHB */

    /* T3: Refcounting, bad-bit rejection, unbalanced release refusal, S0 timeout rollback */
    assert(ctrl->acquireClocks(0x01u, "bad-bit") == kIOReturnBadArgument);
    assert(ctrl->releaseClocks(kIOQcomQup2ClkMAhb, "unbalanced") == kIOReturnNotPermitted);
    assert(ctrl->acquireClocks(kIOQcomQup2ClkAhbMask, "c1") == kIOReturnSuccess);
    size_t wAfterC1 = gWrites.size();
    assert(ctrl->acquireClocks(kIOQcomQup2ClkAhbMask, "c2") == kIOReturnSuccess);
    assert(gWrites.size() == wAfterC1); /* second holder writes 0 */
    assert(ctrl->releaseClocks(kIOQcomQup2ClkAhbMask, "c1") == kIOReturnSuccess);
    assert(gWrites.size() == wAfterC1); /* still held by c2 */
    assert(ctrl->releaseClocks(kIOQcomQup2ClkAhbMask, "c2") == kIOReturnSuccess);
    assert((gRegs[0x00152014u] & 0x16u) == 0u);

    /* S0 unhalt timeout rolls back M_AHB/S_AHB cleanly when acquired together */
    gForceS0Timeout = true;
    assert(ctrl->acquireClocks(kIOQcomQup2ClkAllMask, "timeout-all") == kIOReturnTimeout);
    assert((gRegs[0x00152014u] & 0x16u) == 0u);
    /* But Q0b/G0b still succeeds reading SE17 & GPII 1 even if S0 alone times out! */
    assert(ctrl->runClockedSe17GpiiProbe(&pr) == kIOReturnSuccess);
    assert(pr.ahbAcquired && !pr.s0Acquired && pr.se17Read && pr.gsiRead && pr.restoredClean);

    /* Console row length <= 254 B */
    for (const auto &row : gLogs) {
        size_t len = row.size();
        if (len && row.back() == '\n') len--;
        assert(len <= 254u);
    }

    ctrl->release();
    IOService::sMatchedDriver->willTerminate(&platform, 0);
    IOService::sMatchedDriver->stop(&platform);
    IOService::sMatchedDriver->release();
    IOService::sMatchedDriver = nullptr;
    assert(IOQcomQupClock::copyController() == nullptr);

    std::printf("PASS: Q1+Q0b/G0b IOQcomQupClock (%s)\n", "''' + label + r'''");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='mh2lm-q1-clk-') as d:
        src = Path(d) / 'test.cpp'
        binp = Path(d) / 'test'
        src.write_text(prelude + strip_includes(q_h) + '\n' + tu + '\n' + harness)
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

run_test(q_cpp, 'baseline-T1-T3', expect_pass=True)

mutations = [
    ('M1_skip_hwcg_s_ahb',
     'if (bit == kIOQcomQup2ClkSAhb) {',
     'if (false && bit == kIOQcomQup2ClkSAhb) {'),
    ('M2_clobber_unrelated_vote_bits',
     'uint32_t want = cur | bit;',
     'uint32_t want = bit;'),
    ('M3_skip_timeout_rollback',
     'if (newlyEnabled & rbit) disableOneBitLocked(rbit);',
     '(void)rbit;'),
    ('M4_allow_unbalanced_release',
     'if (((mask & kIOQcomQup2ClkMAhb) && fRefMAhb == 0u) ||',
     'if (false && (((mask & kIOQcomQup2ClkMAhb) && fRefMAhb == 0u) ||'),
    ('M5_wrong_enable_order',
     'const uint32_t order[3] = { kIOQcomQup2ClkMAhb, kIOQcomQup2ClkSAhb, kIOQcomQup2ClkS0 };',
     'const uint32_t order[3] = { kIOQcomQup2ClkS0, kIOQcomQup2ClkSAhb, kIOQcomQup2ClkMAhb };'),
    ('M6_allow_off_power_state',
     'if (powerStateOrdinal == kIOQcomQupClkPowerStateOff) {\n\t\tfPmRefusedTransitions++;\n\t\tfPmLastRefusal = kIOReturnUnsupported;\n\t\tIOLockUnlock(fPmLock);\n\t\treturn kIOReturnUnsupported;\n\t}',
     'if (powerStateOrdinal == kIOQcomQupClkPowerStateOff) { fPmCurrentState = 0; IOLockUnlock(fPmLock); return kIOPMAckImplied; }'),
]
for mname, old, new in mutations:
    assert old in q_cpp, f'missing anchor for {mname}'
    if mname == 'M4_allow_unbalanced_release':
        # balance paren cleanly
        old = '((mask & kIOQcomQup2ClkMAhb) && fRefMAhb == 0u)'
        new = 'false'
    run_test(q_cpp.replace(old, new, 1), mname, expect_pass=False)

print('ALL Q1+Q0b/G0b IOQcomQupClock tests + 6/6 mutations PASSED')
