#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for SM8150 IOQcomCpuOsm (P1 zero-polling sched_perfcontrol DVFS)."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) != 2:
    sys.exit("Usage: test-mh2lm-p1-cpu-osm.py <path-to-dxb-xnu>")

xnu = Path(sys.argv[1]).resolve()
arm_dir = xnu / "iokit/Kernel/arm"
osm_h = (arm_dir / "IOQcomCpuOsm.h").read_text()
osm_cpp = (arm_dir / "IOQcomCpuOsm.cpp").read_text()
files_arm64 = (xnu / "iokit/conf/files.arm64").read_text()
kct = (xnu / "iokit/KernelConfigTables.cpp").read_text()
fb_svc = (arm_dir / "SweetFBService.inc").read_text()

# 1. Static invariants
assert "iokit/Kernel/arm/IOQcomCpuOsm.cpp" in files_arm64
assert "'IOClass'         = IOQcomCpuOsm;" in kct
assert "IOQcomCpuOsm::notifyDisplaySleep(true)" in fb_svc
assert "IOQcomCpuOsm::notifyDisplaySleep(false)" in fb_svc
assert "sched_perfcontrol_register_callbacks" in osm_cpp
assert "sched_perfcontrol_update_callback_deadline" in osm_cpp
for forbidden in ("IOSleep(", "IODelay(", "ml_io_map("):
    assert forbidden not in osm_cpp, f"Forbidden {forbidden} in IOQcomCpuOsm.cpp"
# Ensure zero logging inside hot scheduler callbacks
for fn in ("onPerfCsw", "onPerfStateUpdate", "onPerfWorkInterval", "onPerfDeadlinePassed", "evaluateCluster"):
    start = osm_cpp.find(f"IOQcomCpuOsm::{fn}(")
    assert start != -1, f"Missing {fn}"
    end = osm_cpp.find("\n}\n", start)
    assert end != -1
    body = osm_cpp[start:end]
    assert "SWEET_LOG_" not in body and "IOLog(" not in body, f"Log forbidden in scheduler callback {fn}"
print("PASS: P1 static invariants (files.arm64, KernelConfigTables, sched_perfcontrol, zero IOLog in callbacks, zero IOSleep/IODelay/ml_io_map)")

HARNESS = r'''
#define SWEET_CPU_OSM_HOST_TEST 1
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <string>
#include <vector>

using IOReturn = int;
using IOOptionBits = uint32_t;
using vm_offset_t = uintptr_t;
using IOInterruptState = unsigned int;
constexpr IOReturn kIOReturnSuccess = 0;

struct IOSimpleLock { bool locked = false; };
static IOSimpleLock *IOSimpleLockAlloc() { return new IOSimpleLock(); }
static void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) {
    assert(l && !l->locked);
    l->locked = true;
    return 1u;
}
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState s) {
    assert(l && l->locked && s == 1u);
    l->locked = false;
}

static size_t gLongestLog = 0;
static void test_log(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n > gLongestLog) gLongestLog = (size_t)n;
    assert(n < 255);
}
#define SWEET_LOG_INFO(...)  test_log(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  test_log(__VA_ARGS__)
#define SWEET_LOG_ERROR(...) test_log(__VA_ARGS__)
#define OSDeclareDefaultStructors(cls)
#define OSDefineMetaClassAndStructors(cls, sup)
#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)

struct OSObject {
    int refs = 1;
    virtual ~OSObject() = default;
    virtual bool init() { return true; }
    void retain() { ++refs; }
    void release() { if (--refs == 0) delete this; }
};
struct OSDictionary : OSObject {};
struct IOMemoryDescriptor : OSObject {};
struct IOMemoryMap : OSObject {};
struct IOEventSource : OSObject {};
struct IOWorkLoop : OSObject {
    static IOWorkLoop *workLoop() { return new IOWorkLoop(); }
    IOReturn addEventSource(IOEventSource *) { return kIOReturnSuccess; }
    void removeEventSource(IOEventSource *) {}
};
struct IOCommandGate : IOEventSource {
    using Action = IOReturn(*)(OSObject *, void *, void *, void *, void *);
    OSObject *owner;
    static IOCommandGate *commandGate(OSObject *o) { auto *g = new IOCommandGate(); g->owner = o; return g; }
    IOReturn runAction(Action a, void *p0 = nullptr, void *p1 = nullptr, void *p2 = nullptr, void *p3 = nullptr) {
        return a(owner, p0, p1, p2, p3);
    }
};
struct IOTimerEventSource : IOEventSource {
    using Action = void(*)(OSObject *, IOTimerEventSource *);
    OSObject *owner;
    Action action;
    bool armed = false;
    uint32_t timeoutMs = 0;
    static IOTimerEventSource *timerEventSource(OSObject *o, Action a) {
        auto *t = new IOTimerEventSource(); t->owner = o; t->action = a; return t;
    }
    void setTimeoutMS(uint32_t ms) { armed = true; timeoutMs = ms; }
    void cancelTimeout() { armed = false; }
    void fire() { if (armed) { armed = false; action(owner, this); } }
};
struct IOService : OSObject {
    using OSObject::init;
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void free() {}
    void setProperty(const char *, unsigned long long, unsigned) {}
    void registerService() {}
};

#include "IOQcomCpuOsm.h"
#include "IOQcomCpuOsm.cpp"

static uint32_t mkFreqWord(uint32_t src, uint32_t lval, uint32_t coreCount = 0) {
    return ((src & 3u) << 30) | ((coreCount & 7u) << 16) | (lval & 0xFFu);
}

class FakeCpuOsm : public IOQcomCpuOsm {
public:
    uint32_t regs[kIOQcomOsmDomainCount][kIOQcomOsmRegSize / 4] = {};
    uint32_t writeCount[kIOQcomOsmDomainCount] = {};
    uint32_t desiredWrites[kIOQcomOsmDomainCount][4] = {};
    uint32_t mode = kIOQcomOsmModeDvfs;
    uint64_t nowTicks = 19200000ULL; /* 1.0 s at 19.2 MHz */
    uint32_t curCpu = 0u;
    bool perfRegState = false;
    uint32_t perfRegCalls = 0u;
    uint32_t perfUnregCalls = 0u;

    void setupDomain(uint32_t dom, const std::vector<uint32_t> &freqs, bool enabled, bool perCore, uint32_t bootIdx) {
        regs[dom][kIOQcomOsmRegEnable / 4] = enabled ? 1u : 0u;
        regs[dom][kIOQcomOsmRegCoreDcvsCtrl / 4] = perCore ? 1u : 0u;
        regs[dom][kIOQcomOsmRegPerfDesired0 / 4] = bootIdx;
        for (uint32_t i = 0; i < kIOQcomOsmMaxRows; ++i) {
            uint32_t w = (i < freqs.size()) ? freqs[i] : freqs.back();
            regs[dom][(kIOQcomOsmRegFreqBase + i * kIOQcomOsmLutStride) / 4] = w;
            regs[dom][(kIOQcomOsmRegVoltBase + i * kIOQcomOsmLutStride) / 4] = 800u;
        }
    }

    bool hwMapDomain(uint32_t dom, uint64_t, uint32_t) override {
        fDom[dom].mapped = true;
        return true;
    }
    void hwUnmapDomain(uint32_t dom) override { fDom[dom].mapped = false; }
    uint32_t hwRead32(uint32_t dom, uint32_t off) const override {
        assert(dom < kIOQcomOsmDomainCount && off + 4u <= kIOQcomOsmRegSize);
        return regs[dom][off / 4];
    }
    void hwWrite32(uint32_t dom, uint32_t off, uint32_t val) override {
        assert(dom < kIOQcomOsmDomainCount && off + 4u <= kIOQcomOsmRegSize);
        assert(fDom[dom].enabled); /* Must NEVER write to disabled domain! */
        regs[dom][off / 4] = val;
        writeCount[dom]++;
        if (off >= kIOQcomOsmRegPerfDesired0 && off < kIOQcomOsmRegPerfDesired0 + 16u) {
            desiredWrites[dom][(off - kIOQcomOsmRegPerfDesired0) / 4]++;
        }
    }
    uint64_t hwNowTicks() const override { return nowTicks; }
    uint32_t hwCurrentCpu() const override { return curCpu; }
    uint32_t hwParseModeBootArg() const override { return mode; }
    bool hwRegisterPerfControl(bool enable) override {
        perfRegState = enable;
        if (enable) perfRegCalls++; else perfUnregCalls++;
        return IOQcomCpuOsm::hwRegisterPerfControl(enable);
    }

    void advanceMs(uint32_t ms) { nowTicks += hwMsToTicks(ms); }
    void fireProbeTimer() { if (fTimer) fTimer->fire(); }
};

int main() {
    IOService provider;

    // 1. Pure LUT parser + perfclass + L3 decoupling
    {
        uint32_t fw[kIOQcomOsmMaxRows] = {}, vw[kIOQcomOsmMaxRows] = {};
        fw[0] = mkFreqWord(0, 0);          // 300 MHz
        fw[1] = mkFreqWord(1, 36);         // 691.2 MHz (~38%)
        fw[2] = mkFreqWord(1, 65);         // 1248.0 MHz (~70%)
        fw[3] = mkFreqWord(1, 93);         // 1785.6 MHz (all-core max)
        fw[4] = mkFreqWord(1, 126, 1);     // 2419.2 MHz (single-core boost)
        for (uint32_t i = 5; i < kIOQcomOsmMaxRows; ++i) fw[i] = fw[4];
        IOQcomOsmDomainLut lutGold{}, lutPrime{};
        assert(ioQcomCpuOsmParseLut(fw, vw, 3u, &lutGold));
        assert(lutGold.numEntries == 5u);
        assert(lutGold.entries[0].freqKhz == 300000u);
        assert(lutGold.maxIdx == 3u); /* Multi-core skips coreCount==1 boost row */
        assert(lutGold.idleIdx == 1u);
        assert(lutGold.midIdx == 2u);
        assert(ioQcomCpuOsmParseLut(fw, vw, 1u, &lutPrime));
        assert(lutPrime.maxIdx == 4u); /* 1-core Prime uses top row */

        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfIdle) == kIOQcomOsmTierSleep);
        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfBackground) == kIOQcomOsmTierIdle);
        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfUtility) == kIOQcomOsmTierIdle);
        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfNonUi) == kIOQcomOsmTierMid);
        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfKernel) == kIOQcomOsmTierMax);
        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfUi) == kIOQcomOsmTierMax);
        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfAboveUi) == kIOQcomOsmTierMax);
        assert(ioQcomCpuOsmTierForPerfClass(kIOQcomOsmPerfRealtime) == kIOQcomOsmTierMax);

        /* L3 decoupling: Silver alone caps L3 at Mid; Gold/Prime can push L3 to Max; all idle -> Sleep */
        assert(ioQcomCpuOsmL3Tier(kIOQcomOsmTierSleep, kIOQcomOsmTierSleep, kIOQcomOsmTierSleep) == kIOQcomOsmTierSleep);
        assert(ioQcomCpuOsmL3Tier(kIOQcomOsmTierMax, kIOQcomOsmTierSleep, kIOQcomOsmTierSleep) == kIOQcomOsmTierMid);
        assert(ioQcomCpuOsmL3Tier(kIOQcomOsmTierSleep, kIOQcomOsmTierMax, kIOQcomOsmTierSleep) == kIOQcomOsmTierMax);
        assert(ioQcomCpuOsmL3Tier(kIOQcomOsmTierSleep, kIOQcomOsmTierSleep, kIOQcomOsmTierMax) == kIOQcomOsmTierMax);
    }

    // 2. Full zero-polling event-driven lifecycle
    {
        auto *osm = new FakeCpuOsm();
        assert(osm->init());
        osm->setupDomain(kIOQcomOsmDomainL3,     {mkFreqWord(0,0), mkFreqWord(1,28), mkFreqWord(1,54), mkFreqWord(1,77)}, true, false, 0);
        osm->setupDomain(kIOQcomOsmDomainSilver, {mkFreqWord(0,0), mkFreqWord(1,36), mkFreqWord(1,65), mkFreqWord(1,93)}, true, true, 1);
        osm->setupDomain(kIOQcomOsmDomainGold,   {mkFreqWord(1,37), mkFreqWord(1,49), mkFreqWord(1,88), mkFreqWord(1,126)}, true, false, 1);
        osm->setupDomain(kIOQcomOsmDomainPrime,  {mkFreqWord(1,43), mkFreqWord(1,55), mkFreqWord(1,104), mkFreqWord(1,148)}, false, false, 0);

        assert(osm->start(&provider));
        assert(osm->perfControlActive() && osm->perfRegCalls == 1u);
        assert(!osm->domainEnabled(kIOQcomOsmDomainPrime));
        assert(osm->writeCount[kIOQcomOsmDomainPrime] == 0u);
        /* Boot boost writes all 4 Silver cores + L3/Gold, and arms one-shot probe timer ONLY because Prime is pending */
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);
        for (uint32_t c = 0; c < 4u; ++c) {
            assert(osm->desiredWrites[kIOQcomOsmDomainSilver][c] == 1u);
        }
        assert(osm->desiredWrites[kIOQcomOsmDomainGold][0] == 1u);
        assert(osm->desiredWrites[kIOQcomOsmDomainGold][1] == 0u);
        assert(osm->timerRunning()); /* Waiting for Prime only */
        assert(osm->armedDeadline() > osm->nowTicks);

        /* Late-online Prime arrives -> probe timer enables Prime and PERMANENTLY disarms itself (0 Hz!) */
        osm->regs[kIOQcomOsmDomainPrime][kIOQcomOsmRegEnable / 4] = 1u;
        osm->advanceMs(200);
        osm->fireProbeTimer();
        assert(osm->domainEnabled(kIOQcomOsmDomainPrime));
        assert(!osm->timerRunning()); /* 0 Hz polling once all 4 domains online! */

        /* Boot-boost hold expired (200ms > 30ms) -> deadline_passed drops ALL 4 domains to true min OPP (row 0) & clears deadline! */
        osm->onPerfDeadlinePassed(osm->nowTicks);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 0u);
        assert(osm->armedDeadline() == 0ULL);
        assert(!osm->timerRunning());

        /* Background task on Silver (cpu1) -> bumps to idleIdx (1), drops IMMEDIATELY to min (0) on switch to IDLE (0ms hold!) */
        osm->onPerfCsw(1u, osm->nowTicks, kIOQcomOsmPerfBackground);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 1u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 1u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 0u);
        osm->advanceMs(1);
        osm->onPerfCsw(1u, osm->nowTicks, kIOQcomOsmPerfIdle);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 0u);

        /* UI task on Silver (cpu2) -> Silver instantly jumps to Max (3), L3 decoupled to Mid (2)! */
        osm->onPerfCsw(2u, osm->nowTicks, kIOQcomOsmPerfUi);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 2u); /* Decoupled from Silver! */
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 0u);

        /* Switching Silver back to IDLE after 5ms (< 30ms hold) keeps Silver warm and arms callback deadline */
        osm->advanceMs(5);
        osm->onPerfCsw(2u, osm->nowTicks, kIOQcomOsmPerfIdle);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 3u);
        assert(osm->armedDeadline() > osm->nowTicks);

        /* After 30ms hold expires -> deadline_passed drops Silver & L3 to row 0 (300 MHz), clears deadline to 0 */
        osm->advanceMs(30);
        osm->onPerfDeadlinePassed(osm->nowTicks);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 0u);
        assert(osm->armedDeadline() == 0ULL);

        /* Gold UI burst (cpu5) -> Gold AND L3 jump to Max (3); Silver stays at 300 MHz (0)! */
        osm->onPerfCsw(5u, osm->nowTicks, kIOQcomOsmPerfUi);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 0u);

        /* state_update elevates Prime (cpu7) from Utility -> AboveUI -> instant Max (3) */
        osm->onPerfCsw(7u, osm->nowTicks, kIOQcomOsmPerfUtility);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 1u);
        osm->onPerfStateUpdate(7u, osm->nowTicks, kIOQcomOsmPerfAboveUi);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 3u);

        /* Idle both Gold & Prime, expire hold */
        osm->onPerfCsw(5u, osm->nowTicks, kIOQcomOsmPerfIdle);
        osm->onPerfCsw(7u, osm->nowTicks, kIOQcomOsmPerfIdle);
        osm->advanceMs(35);
        osm->onPerfDeadlinePassed(osm->nowTicks);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 0u);

        /* work_interval_notify on Prime (cpu7) boosts Prime & L3 to Max, expires cleanly after 30ms */
        osm->curCpu = 7u;
        osm->onPerfWorkInterval(0xFFFFFFFFu, osm->nowTicks);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 3u);
        assert(osm->armedDeadline() > osm->nowTicks);
        osm->advanceMs(35);
        osm->onPerfDeadlinePassed(osm->nowTicks);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 0u);

        /* Display sleep -> ALL 4 domains drop to min OPP, deadline cleared, csw during sleep causes 0 MMIO writes */
        osm->onPerfCsw(4u, osm->nowTicks, kIOQcomOsmPerfUi);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);
        IOQcomCpuOsm::notifyDisplaySleep(true);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 0u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 0u);
        assert(osm->armedDeadline() == 0ULL);
        assert(!osm->timerRunning());
        uint32_t writesBeforeSleepCsw = osm->writeCount[kIOQcomOsmDomainGold];
        osm->onPerfCsw(4u, osm->nowTicks, kIOQcomOsmPerfUi);
        assert(osm->writeCount[kIOQcomOsmDomainGold] == writesBeforeSleepCsw);

        /* Display wake -> instant boost to Max, arms deadline, still 0 Hz probe timer */
        IOQcomCpuOsm::notifyDisplaySleep(false);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);
        assert(osm->armedDeadline() > osm->nowTicks);
        assert(!osm->timerRunning());

        osm->stop(&provider);
        assert(!osm->perfControlActive() && osm->perfUnregCalls == 1u);
        osm->release();
    }

    // 3. Probe-only mode (sweetcpufreq=1): 0 MMIO writes, no perfcontrol, no timer
    {
        auto *osm = new FakeCpuOsm();
        assert(osm->init());
        osm->mode = kIOQcomOsmModeProbe;
        osm->setupDomain(kIOQcomOsmDomainSilver, {mkFreqWord(0,0), mkFreqWord(1,93)}, true, false, 0);
        assert(osm->start(&provider));
        assert(osm->writeCount[kIOQcomOsmDomainSilver] == 0u);
        assert(!osm->perfControlActive());
        assert(!osm->timerRunning());
        osm->stop(&provider);
        osm->release();
    }

    printf("PASS: P1 IOQcomCpuOsm zero-polling sched_perfcontrol ASan/UBSan (longest_log=%zu/254)\n", gLongestLog);
    return 0;
}
'''

def run_build(work_dir: Path, cpp_text: str) -> int:
    work_dir.mkdir(parents=True, exist_ok=True)
    (work_dir / "IOQcomCpuOsm.h").write_text(osm_h)
    (work_dir / "IOQcomCpuOsm.cpp").write_text(cpp_text)
    (work_dir / "test.cpp").write_text(HARNESS)
    exe = work_dir / "test"
    comp = subprocess.run(
        ["clang++-19", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g",
         "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
         f"-I{work_dir}", str(work_dir / "test.cpp"), "-o", str(exe)],
        capture_output=True, text=True
    )
    if comp.returncode != 0:
        print(comp.stderr)
        return 99
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    res = subprocess.run([str(exe)], env=env, capture_output=True, text=True)
    if res.returncode == 0:
        sys.stdout.write(res.stdout)
    else:
        if res.stderr:
            sys.stderr.write(res.stderr[:500])
    return res.returncode

mutations = [
    ("M1_skip_enable_check",
     "if ((en & 1u) == 0u) {",
     "if (false && (en & 1u) == 0u) {"),
    ("M2_skip_duplicate_terminator",
     "if (i > 0u && khz == out->entries[i - 1u].freqKhz) {",
     "if (false && i > 0u && khz == out->entries[i - 1u].freqKhz) {"),
    ("M3_ignore_per_core_dcvs",
     "uint32_t writers = d.perCoreDcvs ? d.cores : 1u;",
     "uint32_t writers = 1u;"),
    ("M4_skip_sleep_drop",
     "applyAllTierLocked(kIOQcomOsmTierSleep, 0ULL, \"sleep\");",
     "/* mutated: stay max in sleep */"),
    ("M5_couple_l3_to_silver_max",
     "IOQcomOsmTier silverCap = (silver > kIOQcomOsmTierMid) ? kIOQcomOsmTierMid : silver;",
     "IOQcomOsmTier silverCap = silver;"),
    ("M6_skip_allcore_boost_filter",
     "if (out->entries[i].coreCount != 1u) {",
     "if (true) {"),
    ("M7_leak_probe_timer_forever",
     "if (anyPending) {\n\t\tfTimer->setTimeoutMS(kIOQcomOsmProbeRetryMs);",
     "if (anyPending || true) {\n\t\tfTimer->setTimeoutMS(kIOQcomOsmProbeRetryMs);"),
    ("M8_skip_deferred_prime_probe",
     "if (fDom[dom].mapped && fDom[dom].probeRetries < kIOQcomOsmProbeMaxRetries) {",
     "if (false && fDom[dom].mapped && fDom[dom].probeRetries < kIOQcomOsmProbeMaxRetries) {"),
    ("M9_ignore_display_sleep_in_csw",
     "if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&\n\t    !__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) &&\n\t    __atomic_load_n(&d.enabled, __ATOMIC_ACQUIRE)) {",
     "if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&\n\t    __atomic_load_n(&d.enabled, __ATOMIC_ACQUIRE)) {"),
    ("M10_skip_perfcontrol_unregister",
     "(void)hwRegisterPerfControl(false);",
     "/* mutated: leak callback on stop */"),
]

with tempfile.TemporaryDirectory(prefix="p1-cpu-osm-") as td:
    base_rc = run_build(Path(td) / "base", osm_cpp)
    assert base_rc == 0, f"Baseline failed: rc={base_rc}"
    for name, old, new in mutations:
        assert old in osm_cpp, f"Mutation target not found: {name}"
        mutated = osm_cpp.replace(old, new, 1)
        if name == "M9_ignore_display_sleep_in_csw":
            mutated = mutated.replace("__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) ||", "false ||", 1)
        mrc = run_build(Path(td) / name, mutated)
        assert mrc != 0 and mrc != 99, f"SURVIVED or compile-error mutation: {name} (rc={mrc})"
        print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL P1 IOQcomCpuOsm HOST TESTS & {len(mutations)}/{len(mutations)} MUTATIONS PASSED!")
