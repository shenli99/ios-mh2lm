#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for SM8150 IOQcomCpuOsm (P1 CPU & L3 DVFS)."""
import os
import re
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
assert "sweet_cpufreq_on_display_sleep(true)" in fb_svc
assert "sweet_cpufreq_on_display_sleep(false)" in fb_svc
for forbidden in ("IOSleep(", "IODelay(", "ml_io_map("):
    assert forbidden not in osm_cpp, f"Forbidden {forbidden} in IOQcomCpuOsm.cpp"
print("PASS: P1 static invariants (files.arm64, KernelConfigTables, display-sleep hook, zero IOSleep/IODelay/ml_io_map)")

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
constexpr IOReturn kIOReturnSuccess = 0;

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
    uint64_t nowNs = 1000000000ULL;
    uint64_t idleTicks[8] = {};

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
    uint64_t hwCpuIdleTicks(uint32_t cpu) const override {
        assert(cpu < 8u);
        return idleTicks[cpu];
    }
    uint64_t hwNowNs() const override { return nowNs; }
    uint32_t hwParseModeBootArg() const override { return mode; }

    void tick(uint64_t stepMs) {
        nowNs += stepMs * 1000000ULL;
        if (fTimer) fTimer->fire();
    }
    void addClusterIdlePct(uint32_t firstCpu, uint32_t cores, uint64_t stepMs, uint32_t idlePct) {
        uint64_t wallTicks = (stepMs * 1000000ULL * (uint64_t)kIOQcomOsmXoKhz) / 1000000ULL;
        uint64_t add = (wallTicks * idlePct) / 100ULL;
        for (uint32_t c = 0; c < cores; ++c) {
            idleTicks[firstCpu + c] += add;
        }
    }
};

int main() {
    IOService provider;

    // 1. Pure LUT parser: Silver (4c), Gold (3c with single-core boost), Prime (1c with single-core boost)
    {
        uint32_t fw[kIOQcomOsmMaxRows] = {}, vw[kIOQcomOsmMaxRows] = {};
        fw[0] = mkFreqWord(0, 0);          // 300 MHz
        fw[1] = mkFreqWord(1, 43);         // 825.6 MHz
        fw[2] = mkFreqWord(1, 70);         // 1344 MHz
        fw[3] = mkFreqWord(1, 93);         // 1785.6 MHz (all-core max)
        fw[4] = mkFreqWord(1, 126, 1);     // 2419.2 MHz (single-core boost!)
        for (uint32_t i = 5; i < kIOQcomOsmMaxRows; ++i) fw[i] = fw[4];
        IOQcomOsmDomainLut lutGold{}, lutPrime{};
        assert(ioQcomCpuOsmParseLut(fw, vw, 3u, &lutGold));
        assert(lutGold.numEntries == 5u);
        assert(lutGold.entries[0].freqKhz == 300000u);
        assert(lutGold.entries[3].freqKhz == 1785600u);
        assert(lutGold.maxIdx == 3u); /* Multi-core skips coreCount==1 boost row */
        assert(ioQcomCpuOsmParseLut(fw, vw, 1u, &lutPrime));
        assert(lutPrime.maxIdx == 4u); /* 1-core Prime uses top row */
    }

    // 2. Full driver lifecycle: disabled domain 0-writes, per-core DCVS writes all cores,
    //    boot boost -> quiet step-down -> busy instant ramp-up -> display sleep 300 MHz + timer stop -> wake boost
    {
        auto *osm = new FakeCpuOsm();
        assert(osm->init());
        osm->setupDomain(kIOQcomOsmDomainL3,     {mkFreqWord(0,0), mkFreqWord(1,35), mkFreqWord(1,55), mkFreqWord(1,77)}, true, false, 0);
        osm->setupDomain(kIOQcomOsmDomainSilver, {mkFreqWord(0,0), mkFreqWord(1,43), mkFreqWord(1,70), mkFreqWord(1,93)}, true, true, 1);
        osm->setupDomain(kIOQcomOsmDomainGold,   {mkFreqWord(0,0), mkFreqWord(1,61), mkFreqWord(1,94), mkFreqWord(1,126)}, true, false, 1);
        osm->setupDomain(kIOQcomOsmDomainPrime,  {mkFreqWord(0,0), mkFreqWord(1,61), mkFreqWord(1,110), mkFreqWord(1,148)}, false, false, 0);

        assert(osm->start(&provider));
        assert(osm->domainEnabled(kIOQcomOsmDomainL3));
        assert(osm->domainEnabled(kIOQcomOsmDomainSilver));
        assert(osm->domainEnabled(kIOQcomOsmDomainGold));
        assert(!osm->domainEnabled(kIOQcomOsmDomainPrime));
        assert(osm->writeCount[kIOQcomOsmDomainPrime] == 0u); /* Disabled domain NEVER written */

        // Boot boost must immediately set L3/Silver/Gold to max row (3), writing all 4 cores on perCore Silver!
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);
        for (uint32_t c = 0; c < 4u; ++c) {
            assert(osm->desiredWrites[kIOQcomOsmDomainSilver][c] == 1u);
        }
        assert(osm->desiredWrites[kIOQcomOsmDomainGold][0] == 1u);
        assert(osm->desiredWrites[kIOQcomOsmDomainGold][1] == 0u);
        assert(osm->timerRunning());

        // Prime idle counters (first tick stays max), then run 6 quiet ticks (98% idle = 2% busy) -> steps down to idle floor!
        osm->addClusterIdlePct(0, 4, 200, 98);
        osm->addClusterIdlePct(4, 3, 200, 98);
        osm->tick(200);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 3u);
        for (int i = 0; i < 6; ++i) {
            osm->addClusterIdlePct(0, 4, 200, 98); // 2% busy
            osm->addClusterIdlePct(4, 3, 200, 98); // 2% busy
            osm->tick(200);
        }
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 1u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 1u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 1u);

        // Busy burst on one Gold core (50% idle = 50% busy >= 20%) -> Gold & L3 instantly jump to max row (3)!
        osm->addClusterIdlePct(0, 4, 200, 98);
        osm->addClusterIdlePct(4, 2, 200, 98);
        osm->addClusterIdlePct(6, 1, 200, 50);
        osm->tick(200);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 1u); /* Silver stays cool at idle floor! */

        // Display sleep -> ALL enabled domains drop to row 0 (300 MHz) & timer stops (0 wakeups)!
        sweet_cpufreq_on_display_sleep(true);
        assert(!osm->timerRunning());
        assert(osm->domainCurrentKhz(kIOQcomOsmDomainL3) == 300000u);
        assert(osm->domainCurrentKhz(kIOQcomOsmDomainSilver) == 300000u);
        assert(osm->domainCurrentKhz(kIOQcomOsmDomainGold) == 300000u);

        // Display wake -> instant boost back to max & timer resumes!
        sweet_cpufreq_on_display_sleep(false);
        assert(osm->timerRunning());
        assert(osm->domainTargetIdx(kIOQcomOsmDomainL3) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);

        // Idle counter stuck at 0 -> safe fallback to active-max (never stuck at low freq!)
        for (int i = 0; i < 6; ++i) {
            osm->tick(200); // 0 idle ticks added
        }
        assert(osm->domainTargetIdx(kIOQcomOsmDomainSilver) == 3u);
        assert(osm->domainTargetIdx(kIOQcomOsmDomainGold) == 3u);

        // Late-online Prime (CPU 7 PSCI CPU_ON finishes after OSM start): stays disabled with 0 writes
        // until en bit 0 asserts, then deferred probe enables Prime and boosts it to max row (3)!
        assert(!osm->domainEnabled(kIOQcomOsmDomainPrime));
        assert(osm->writeCount[kIOQcomOsmDomainPrime] == 0u);
        osm->regs[kIOQcomOsmDomainPrime][kIOQcomOsmRegEnable / 4] = 1u;
        osm->tick(200);
        assert(osm->domainEnabled(kIOQcomOsmDomainPrime));
        assert(osm->domainTargetIdx(kIOQcomOsmDomainPrime) == 3u);

        osm->stop(&provider);
        osm->release();
    }

    // 3. Probe-only mode (sweetcpufreq=1): 0 MMIO writes!
    {
        auto *osm = new FakeCpuOsm();
        assert(osm->init());
        osm->mode = kIOQcomOsmModeProbe;
        osm->setupDomain(kIOQcomOsmDomainSilver, {mkFreqWord(0,0), mkFreqWord(1,93)}, true, false, 0);
        assert(osm->start(&provider));
        assert(osm->writeCount[kIOQcomOsmDomainSilver] == 0u);
        assert(!osm->timerRunning());
        osm->stop(&provider);
        osm->release();
    }

    printf("PASS: P1 IOQcomCpuOsm ASan/UBSan (longest_log=%zu/254)\n", gLongestLog);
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
     "applyAllTierLocked(kIOQcomOsmTierSleep, \"sleep\");",
     "/* mutated: stay max in sleep */"),
    ("M5_keep_timer_in_sleep",
     "if (fTimer) fTimer->cancelTimeout();\n\t\tfTimerArmed = false;",
     "/* mutated: leak timer in sleep */"),
    ("M6_skip_allcore_boost_filter",
     "if (out->entries[i].coreCount != 1u) {",
     "if (true) {"),
    ("M7_check_only_core0_busy",
     "for (uint32_t c = 0u; c < d.cores && c < 4u; ++c) {",
     "for (uint32_t c = 0u; c < 1u; ++c) {"),
    ("M8_skip_deferred_prime_probe",
     "if (fDom[dom].mapped && fDom[dom].probeRetries < 25u) {",
     "if (false && fDom[dom].mapped && fDom[dom].probeRetries < 25u) {"),
]

with tempfile.TemporaryDirectory(prefix="p1-cpu-osm-") as td:
    base_rc = run_build(Path(td) / "base", osm_cpp)
    assert base_rc == 0, f"Baseline failed: rc={base_rc}"
    for name, old, new in mutations:
        assert old in osm_cpp, f"Mutation target not found: {name}"
        mrc = run_build(Path(td) / name, osm_cpp.replace(old, new, 1))
        assert mrc != 0, f"SURVIVED mutation: {name}"
        print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL P1 IOQcomCpuOsm HOST TESTS & {len(mutations)}/{len(mutations)} MUTATIONS PASSED!")
