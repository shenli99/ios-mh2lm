#!/usr/bin/env python3
"""
Host ASan/UBSan + static-gate + mutation test for 0234 PSCI-2b:
  - Always-on MMIO QTimer Frame 0 (0x17c21000 / GIC SPI 8 = INTID 40) broadcast wakeup
  - 64-bit CNTP_CVAL write ordering (CTL=0 -> LO -> HI -> DSB -> CTL=ENABLE)
  - Earliest-deadline scheduling across 8 CPUs, simultaneous expiry SGI1 fan-out,
    strictly-future rearm, clean disarm on empty
  - cpu 0 C4 (mask=0xff) + timed-core C4 (>= 5 ms residency) + Cluster D1+C4
    (0x41000014, >= 12 ms residency when all CPUs idle)
  - Two-tier Cluster D1+C4 fail-safe (-3 DENIED keeps cluster active; other rc latches off)
  - Boot 2 ms self-test fail-safe (fallback to PSCI-2a mask=0xfe, bcast=0, cluster=0)
"""
import os
import re
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SWEET_CPU = os.path.join(REPO, "dxb/xnu/iokit/Kernel/arm/SweetCPU.cpp")
ARM64_CPU = os.path.join(REPO, "dxb/xnu/osfmk/arm64/cpu.c")
DWC3_CPP = os.path.join(REPO, "dxb/xnu/iokit/Kernel/arm/IOQcomDWC3.cpp")


def check_static_invariants():
    sc = open(SWEET_CPU).read()
    cc = open(ARM64_CPU).read()
    dw = open(DWC3_CPP).read()

    # 1. Verify PSCI-2b constants & safety fences in SweetCPU.cpp
    for needle in (
        "kPsciStateClusterD1C4",
        "0x41000014u",
        "kPsciC4AllCpuMask",
        "0xFFu",
        "kQtimerBcastIntid",
        "40u",
        "kPsciC4MinResidencyTicks",
        "kPsciClusterC4MinResTicks",
        "sweet_qtimer_program_locked",
        "sweet_qtimer_disarm_locked",
        "sweet_qtimer_bcast_arm",
        "sweet_qtimer_bcast_service",
        "sweet_qtimer_bcast_irq_handler",
        "sweet_psci_init_qtimer_broadcast",
        "sweetpscic4bcast",
        "sweetpscic4cpu0",
        "sweetpscic4cluster",
        "planID=PSCI-2b phase=bcast-init",
        "planID=PSCI-2b phase=bcast",
    ):
        assert needle in sc, f"Missing {needle!r} in SweetCPU.cpp"

    # 2. Never encode llcc-off (0x4100c244)
    assert "0x4100c244" not in sc.lower(), "Must not enable unsafe llcc-off 0x4100c244"

    # 3. Verify 64-bit CVAL ordering in sweet_qtimer_program_locked
    m = re.search(r"sweet_qtimer_program_locked\(uint64_t cval\)\s*\{(.*?)\n\}", sc, re.S)
    assert m, "sweet_qtimer_program_locked not found"
    body = m.group(1)
    p_off = body.find("kQtimerOffCntpCtl) = 0u")
    p_lo = body.find("kQtimerOffCntpCvalLo)")
    p_hi = body.find("kQtimerOffCntpCvalHi)")
    p_en = body.find("kQtimerOffCntpCtl) = kQtimerCtlEnable")
    assert 0 <= p_off < p_lo < p_hi < p_en, "QTimer 64-bit CVAL write order violated"

    # 4. Verify sweet_cpu_c4_next_deadline in osfmk/arm64/cpu.c
    for needle in (
        "sweet_cpu_c4_next_deadline(void)",
        "mytimer->has_expired",
        "cdp->idle_timer_deadline",
        "running_timers_deadline(proc)",
        "cdp->rtcPop",
    ):
        assert needle in cc, f"Missing {needle!r} in cpu.c"

    # 5. Verify DWC3 single volatile write site preserved & lazy PDC claim added
    writes = re.findall(r"\*\(volatile\s+uint32_t\s*\*\)\([^)]+\)\s*=", dw)
    assert len(writes) == 1, f"IOQcomDWC3 must keep exactly 1 volatile write site, got {len(writes)}"
    assert "ensurePdcWakeClaimed();" in dw
    assert dw.count("ensurePdcWakeClaimed();") >= 3, "ensurePdcWakeClaimed must be called in start + runtime hooks"
    print("Static invariants: OK")


HARNESS_CPP = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static constexpr unsigned MAX_CPUS_T = 8;
static constexpr uint64_t kEndOfAllTime = UINT64_MAX;
static constexpr uint64_t kC4MinResTicks = 96000ULL;
static constexpr uint64_t kClusterMinResTicks = 230400ULL;
static constexpr uint64_t kMinArmTicks = 192ULL;
static constexpr uint32_t kStateC1 = 0x00000001u;
static constexpr uint32_t kStateD1 = 0x01000011u;
static constexpr uint32_t kStateC4 = 0x40000004u;
static constexpr uint32_t kStateClusterC4 = 0x41000014u;
static constexpr int32_t  kPsciDenied = -3;

struct RegWrite {
	uint32_t off;
	uint32_t val;
};

struct QTimerModel {
	uint64_t cntpct = 1000000ULL;
	uint32_t ctl = 0u;
	uint32_t cvalLo = 0u;
	uint32_t cvalHi = 0u;
	std::vector<RegWrite> log;
	bool spuriousWhileWriting = false;

	void write32(uint32_t off, uint32_t val) {
		log.push_back({off, val});
		if (off == 0x2cu) {
			ctl = val;
		} else if (off == 0x20u) {
			if ((ctl & 1u) != 0u) spuriousWhileWriting = true;
			cvalLo = val;
		} else if (off == 0x24u) {
			if ((ctl & 1u) != 0u) spuriousWhileWriting = true;
			cvalHi = val;
		}
	}
	uint64_t cval() const { return ((uint64_t)cvalHi << 32) | cvalLo; }
	bool irqAsserted() const { return (ctl & 1u) != 0u && cntpct >= cval(); }
};

struct BroadcastEngine {
	QTimerModel hw;
	uint64_t deadlines[MAX_CPUS_T];
	bool armed = false;
	uint64_t armedCval = UINT64_MAX;
	uint32_t bcastActive = 1u;
	uint32_t c4Active = 1u;
	uint32_t c4Mask = 0xFFu;
	uint32_t clusterActive = 1u;
	uint32_t clusterFallback = 0u;
	int32_t  clusterLastErr = 0;
	uint32_t targetCpus = 8u;
	uint32_t idleCount = 0u;
	uint32_t c4InFlight[MAX_CPUS_T] = {};
	uint64_t c4Warm[MAX_CPUS_T] = {};
	uint64_t clusterWarm[MAX_CPUS_T] = {};
	uint64_t clusterDenied = 0;
	uint64_t clusterErrs = 0;
	uint64_t programs = 0;
	uint64_t sgis = 0;
	std::vector<unsigned> sgiTargets;

	BroadcastEngine() {
		for (unsigned i = 0; i < MAX_CPUS_T; i++) deadlines[i] = UINT64_MAX;
	}

	void disarm() {
		hw.write32(0x2cu, 0u);
		armed = false;
		armedCval = UINT64_MAX;
	}

	void program(uint64_t cval) {
#if !defined(MUT_SKIP_DISABLE_BEFORE_CVAL)
		hw.write32(0x2cu, 0u);
#endif
		hw.write32(0x20u, (uint32_t)(cval & 0xFFFFFFFFULL));
		hw.write32(0x24u, (uint32_t)(cval >> 32));
		hw.write32(0x2cu, 1u);
		armed = true;
		armedCval = cval;
		programs++;
	}

	bool arm(unsigned cpu, uint64_t deadlineAbs, uint64_t nowAbs) {
		if (cpu >= MAX_CPUS_T || bcastActive == 0u) return false;
		if (deadlineAbs <= nowAbs) return false;
		uint64_t delta = deadlineAbs - nowAbs;
#if !defined(MUT_IGNORE_MIN_RESIDENCY)
		if (delta < kC4MinResTicks) return false;
#endif
		uint64_t qnow = hw.cntpct;
		uint64_t qtarget = qnow + delta;
		deadlines[cpu] = qtarget;
		uint64_t nextMin = UINT64_MAX;
		for (unsigned i = 0; i < MAX_CPUS_T; i++) {
			if (deadlines[i] < nextMin) nextMin = deadlines[i];
		}
		bool shouldProg = (!armed || nextMin < armedCval);
#if defined(MUT_ALWAYS_REARM_LATEST)
		shouldProg = true;
		nextMin = qtarget;
#endif
		if (nextMin != UINT64_MAX && shouldProg) {
			program(nextMin);
		}
		return true;
	}

	void service(int cancelCpu, unsigned selfCpu) {
		if (cancelCpu >= 0 && cancelCpu < (int)MAX_CPUS_T && deadlines[cancelCpu] != UINT64_MAX) {
			deadlines[cancelCpu] = UINT64_MAX;
		}
		uint64_t qnow = hw.cntpct;
		uint64_t nextMin = UINT64_MAX;
		uint32_t wakeMask = 0u;
		for (unsigned i = 0; i < MAX_CPUS_T; i++) {
			uint64_t dl = deadlines[i];
			if (dl == UINT64_MAX) continue;
			if (dl <= qnow) {
				deadlines[i] = UINT64_MAX;
#if defined(MUT_SEND_SELF_SGI)
				wakeMask |= (1u << i);
#else
				if (i != selfCpu) wakeMask |= (1u << i);
#endif
			} else if (dl < nextMin) {
				nextMin = dl;
			}
		}
		if (nextMin != UINT64_MAX) {
			if (cancelCpu < 0 || !armed || nextMin != armedCval) {
				if (nextMin <= hw.cntpct) nextMin = hw.cntpct + kMinArmTicks;
				program(nextMin);
			}
		} else {
#if !defined(MUT_NO_DISARM_ON_EMPTY)
			if (cancelCpu < 0 || armed) disarm();
#endif
		}
		for (unsigned i = 0; i < MAX_CPUS_T; i++) {
			if ((wakeMask & (1u << i)) != 0u) {
				sgiTargets.push_back(i);
				sgis++;
			}
		}
	}

	uint32_t chooseState(unsigned cpu, uint64_t nextDeadline, uint64_t nowAbs, bool *armedOut) {
		*armedOut = false;
		uint32_t mask = c4Mask;
#if !defined(MUT_ALLOW_CPU0_WITHOUT_BCAST)
		if (bcastActive == 0u) mask &= ~1u;
#endif
		if (c4Active == 0u || ((1u << cpu) & mask) == 0u) return kStateC1;
		bool tryC4 = false;
		if (bcastActive != 0u) {
			if (nextDeadline == kEndOfAllTime) {
				tryC4 = true;
			} else if (nextDeadline != 0ULL) {
				*armedOut = arm(cpu, nextDeadline, nowAbs);
				tryC4 = *armedOut;
			}
		} else {
			tryC4 = (nextDeadline == kEndOfAllTime);
		}
		if (!tryC4) return (idleCount >= targetCpus) ? kStateD1 : kStateC1;
		bool tryCluster = (bcastActive != 0u && clusterActive != 0u && idleCount >= targetCpus &&
		    (nextDeadline == kEndOfAllTime ||
#if defined(MUT_SKIP_CLUSTER_RESIDENCY)
		     true
#else
		     (nextDeadline > nowAbs && (nextDeadline - nowAbs) >= kClusterMinResTicks)
#endif
		    ));
		return tryCluster ? kStateClusterC4 : kStateC4;
	}

	void handleClusterDirectReturn(unsigned cpu, int32_t rc, bool armedBcast) {
		c4InFlight[cpu] = 0u;
		if (armedBcast) service((int)cpu, cpu);
		if (rc == kPsciDenied) {
			clusterDenied++;
#if defined(MUT_DISABLE_CLUSTER_ON_DENIED)
			clusterActive = 0u;
#endif
		} else if (rc != 0) {
			clusterErrs++;
			clusterLastErr = rc;
			clusterFallback = 1u;
#if !defined(MUT_KEEP_CLUSTER_ON_ERR)
			clusterActive = 0u;
#endif
		}
	}

	void handleWarmResume(unsigned cpu) {
		uint32_t was = c4InFlight[cpu];
		c4InFlight[cpu] = 0u;
		if (was == 0u) return;
		if (bcastActive != 0u) service((int)cpu, cpu);
		idleCount--;
		c4Warm[cpu]++;
		if (was == 2u) clusterWarm[cpu]++;
	}
};

int main() {
	// T1: 64-bit CNTP_CVAL write ordering & earliest-deadline selection across 3 CPUs
	{
		BroadcastEngine e;
		assert(e.arm(3, 1000000ULL + 200000ULL, 1000000ULL));
		assert(!e.hw.spuriousWhileWriting);
		assert(e.hw.ctl == 1u);
		assert(e.hw.cval() == 1200000ULL);

		// Later deadline on CPU 5 must NOT overwrite earlier CVAL
		assert(e.arm(5, 1000000ULL + 500000ULL, 1000000ULL));
		assert(e.hw.cval() == 1200000ULL);
		assert(e.programs == 1u);

		// Earlier deadline on CPU 0 MUST reprogram CVAL
		assert(e.arm(0, 1000000ULL + 120000ULL, 1000000ULL));
		assert(!e.hw.spuriousWhileWriting);
		assert(e.hw.cval() == 1120000ULL);
		assert(e.programs == 2u);
	}

	// T2: Residency floor (< 5 ms rejected for C4; 5..12 ms CPU-only C4; >= 12 ms all-idle Cluster D1+C4)
	{
		BroadcastEngine e;
		e.idleCount = 8;
		bool armed = false;
		assert(e.chooseState(2, 1000000ULL + 50000ULL, 1000000ULL, &armed) == kStateD1);
		assert(!armed);
		assert(e.chooseState(2, 1000000ULL + 150000ULL, 1000000ULL, &armed) == kStateC4);
		assert(armed);
		assert(e.chooseState(0, 1000000ULL + 300000ULL, 1000000ULL, &armed) == kStateClusterC4);
		assert(armed);
	}

	// T3: Simultaneous expiration when CPU 0 resumes from C4 -> wakes CPU 3 via SGI1 (NOT self), rearms CPU 5
	{
		BroadcastEngine e;
		e.idleCount = 3;
		assert(e.arm(0, 1000000ULL + 100000ULL, 1000000ULL));
		assert(e.arm(3, 1000000ULL + 100000ULL, 1000000ULL));
		assert(e.arm(5, 1000000ULL + 400000ULL, 1000000ULL));
		e.c4InFlight[0] = 2u; // Cluster D1+C4 warm resume
		e.hw.cntpct = 1100000ULL;
		assert(e.hw.irqAsserted());

		e.handleWarmResume(0);
		assert(e.c4Warm[0] == 1u && e.clusterWarm[0] == 1u);
		assert(e.sgiTargets.size() == 1 && e.sgiTargets[0] == 3u);
		assert(e.hw.cval() == 1400000ULL);
		assert(!e.hw.irqAsserted()); // Level-high SPI 8 deasserted!

		// Now advance to CPU 5's deadline and run ISR on CPU 0
		e.hw.cntpct = 1400000ULL;
		assert(e.hw.irqAsserted());
		e.service(-1, 0);
		assert(e.sgiTargets.size() == 2 && e.sgiTargets[1] == 5u);
		assert(!e.armed && e.hw.ctl == 0u); // Cleanly disarmed when empty!
		assert(!e.hw.irqAsserted());

		// T3b: ISR running on CPU 0 when CPU 0's own deadline is also due must NOT send SGI to self
		e.sgiTargets.clear();
		assert(e.arm(0, 1400000ULL + 100000ULL, 1400000ULL));
		assert(e.arm(4, 1400000ULL + 100000ULL, 1400000ULL));
		e.hw.cntpct = 1500000ULL;
		e.service(-1, 0);
		assert(e.sgiTargets.size() == 1 && e.sgiTargets[0] == 4u);
	}

	// T4: Two-tier fail-safe on Cluster D1+C4 (0x41000014)
	{
		BroadcastEngine e;
		e.idleCount = 8;
		bool armed = false;
		assert(e.chooseState(1, 1000000ULL + 300000ULL, 1000000ULL, &armed) == kStateClusterC4);
		e.c4InFlight[1] = 2u;
		e.handleClusterDirectReturn(1, kPsciDenied, armed);
		assert(e.clusterActive == 1u); // Benign -3 DENIED keeps cluster active!
		assert(e.clusterDenied == 1u);
		assert(!e.armed && e.hw.ctl == 0u);

		// Hard error (-2) latches cluster off while preserving CPU-only C4
		assert(e.chooseState(1, 1000000ULL + 300000ULL, 1000000ULL, &armed) == kStateClusterC4);
		e.c4InFlight[1] = 2u;
		e.handleClusterDirectReturn(1, -2, armed);
		assert(e.clusterActive == 0u && e.clusterFallback == 1u && e.clusterLastErr == -2);
		assert(e.c4Active == 1u);
		assert(e.chooseState(1, 1000000ULL + 300000ULL, 1000000ULL, &armed) == kStateC4);
	}

	// T5: Broadcast disabled / self-test fail -> CPU 0 never enters C4, timed cores stay C1/D1
	{
		BroadcastEngine e;
		e.bcastActive = 0u;
		e.clusterActive = 0u;
		bool armed = false;
		assert(e.chooseState(0, kEndOfAllTime, 1000000ULL, &armed) == kStateC1);
		assert(e.chooseState(2, 1000000ULL + 300000ULL, 1000000ULL, &armed) == kStateC1);
		assert(e.chooseState(2, kEndOfAllTime, 1000000ULL, &armed) == kStateC4);
	}

	printf("ALL PSCI-2b TESTS PASSED!\n");
	return 0;
}
"""

MUTATIONS = [
    "MUT_SKIP_DISABLE_BEFORE_CVAL",
    "MUT_IGNORE_MIN_RESIDENCY",
    "MUT_ALWAYS_REARM_LATEST",
    "MUT_SEND_SELF_SGI",
    "MUT_NO_DISARM_ON_EMPTY",
    "MUT_ALLOW_CPU0_WITHOUT_BCAST",
    "MUT_SKIP_CLUSTER_RESIDENCY",
    "MUT_DISABLE_CLUSTER_ON_DENIED",
    "MUT_KEEP_CLUSTER_ON_ERR",
]


def run_host_tests():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "test_psci2b.cpp")
        with open(src, "w") as f:
            f.write(HARNESS_CPP)
        exe = os.path.join(td, "test_psci2b")
        cmd = [
            "clang++", "-std=c++17", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-Wall", "-Wextra", "-Werror",
            src, "-o", exe,
        ]
        subprocess.run(cmd, check=True)
        r = subprocess.run([exe], capture_output=True, text=True, check=True)
        print(r.stdout.strip())

        killed = 0
        for mut in MUTATIONS:
            mexe = os.path.join(td, f"mut_{mut}")
            subprocess.run(
                ["clang++", "-std=c++17", "-O1", f"-D{mut}", src, "-o", mexe],
                check=True,
            )
            mr = subprocess.run([mexe], capture_output=True, text=True)
            if mr.returncode != 0:
                killed += 1
            else:
                raise AssertionError(f"Mutation SURVIVED: {mut}")
        print(f"Mutation suite: {killed}/{len(MUTATIONS)} killed")


if __name__ == "__main__":
    check_static_invariants()
    run_host_tests()
