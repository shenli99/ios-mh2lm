#!/usr/bin/env python3
"""
Host ASan/UBSan + static-invariant + mutation test for 0235 D1:
  - Hardware A/B double-buffer page-flip (SweetMDSS::submitFlip + queryFlipStatus)
  - MDP_TOP PP0_TX_DONE (bit 8) one-shot completion IRQ after CTL_FLUSH VIG0 latch
  - Native 60 Hz pipelining (RD_PTR latch -> PP0_TX_DONE complete -> immediate flushPendingFrame)
  - Real bounded SwapWait wakeup on completion and display OFF
  - Display OFF/ON & pipeline rebuild preserving activeScanoutPhys() (A or B)
  - Bounded 100 ms timeout + storm (>200/s) fail-safe back to single-buffer
"""
import os
import re
import subprocess
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ARM = os.path.join(REPO, "dxb/xnu/iokit/Kernel/arm")


def read(name):
    return open(os.path.join(ARM, name)).read()


def check_static_invariants():
    hdr = read("SweetDisplayBackend.h")
    mdss = read("SweetMDSS.cpp")
    irq = read("SweetMDSSIRQ.inc")
    scan = read("SweetMDSSScanout.inc")
    pipe = read("SweetMDSSPipeline.inc")
    life = read("SweetMDSSLifecycle.inc")
    fb = read("SweetFramebuffer.cpp")
    fbscan = read("SweetFBScanout.inc")
    fbvs = read("SweetFBVsync.inc")
    fbsvc = read("SweetFBService.inc")
    fbperf = read("SweetFBPerf.inc")

    for needle in ("struct SweetFlipStatus", "submitFlip(", "queryFlipStatus(", "flipEvent"):
        assert needle in hdr, f"Missing {needle} in SweetDisplayBackend.h"
    for needle in ("activeScanoutPhys(void)", "sweetfbflip", "completeFlipLocked"):
        assert needle in mdss, f"Missing {needle} in SweetMDSS.cpp"
    for needle in ("MDSS_PP0_DONE_BIT", "completeFlipLocked(top)", "SWEET MDSS FLIP: planID=D1 phase=timeout"):
        assert needle in irq, f"Missing {needle} in SweetMDSSIRQ.inc"
    for needle in ("SweetMDSS::submitFlip(", "SweetMDSS::flipSubmitAction(", "SweetMDSS::queryFlipStatus("):
        assert needle in scan, f"Missing {needle} in SweetMDSSScanout.inc"

    # Pipeline rebuild & lifecycle resume MUST use activeScanoutPhys() so wake preserves front A/B
    assert "activeScanoutPhys()" in pipe, "SweetMDSSPipeline.inc must use activeScanoutPhys()"
    assert "fHardwarePool->physical(0)" not in pipe, "SweetMDSSPipeline.inc still hardcodes physical(0)"
    assert "activeScanoutPhys()" in life, "SweetMDSSLifecycle.inc must use activeScanoutPhys()"
    assert "fHardwarePool->physical(0)" not in life, "SweetMDSSLifecycle.inc still hardcodes physical(0)"

    # Hot-path completeFlip() must NOT allocate OSNumber via setProperty 60x/sec
    m = re.search(r"AppleCLCD::completeFlip\(.*?\n\}", fbscan, re.S)
    assert m, "AppleCLCD::completeFlip not found"
    assert "setProperty" not in m.group(0), "completeFlip must not call setProperty on 60 Hz hot path"

    # SwapWait must use bounded commandSleep
    assert "commandSleep(" in fb and "kSweetFBSwapWait" in fb
    assert "flushPendingFrame();" in fb and "flushPendingFrame();" in fbvs
    assert "resetFlipInFlight();" in fbsvc
    assert "SWEET FB FLIP: planID=D1 phase=stats" in fbperf

    # Verify new log format strings are safely <= 254 bytes
    for txt in (irq, fbscan, fb, fbperf):
        for s in re.findall(r'"(SWEET [A-Z ]+: planID=D1[^"]*)"', txt):
            assert len(s) <= 220, f"Log format too long ({len(s)}): {s}"

    print("Static invariants: OK")


HARNESS_CPP = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>

static constexpr uint64_t kBufA = 0xc3d44000ULL;
static constexpr uint64_t kBufB = 0xc47fc000ULL;
static constexpr uint64_t kBufBytes = 11225088ULL;
static constexpr uint32_t kRdPtrBit = 1u << 2;
static constexpr uint32_t kPpDoneBit = 1u << 8;

struct MdpHw {
	uint32_t ssppAddr = (uint32_t)kBufA;
	uint32_t activeAddr = (uint32_t)kBufA;
	uint32_t ctlFlush = 0u;
	uint32_t mdpIntrEn = 0u;
	uint32_t mdpIntrStatus = 0u;
	uint32_t tearIntrStatus = 0u;
	bool ppDoneIrqArmedCount = false;

	void onTeEdge() {
		tearIntrStatus |= kRdPtrBit;
		if (ctlFlush & 1u) {
			activeAddr = ssppAddr;
			ctlFlush &= ~1u;
		}
	}
	void onPpDone() {
		mdpIntrStatus |= kPpDoneBit;
	}
};

struct FlipModel {
	MdpHw hw;
	bool scanoutActive = true;
	bool flipEnabled = true;
	bool flipFallback = false;
	bool displayOn = true;
	bool mdssInFlight = false;
	bool mdssLatched = false;
	uint64_t activePA = kBufA;
	uint64_t pendingPA = 0;
	uint64_t nextSeq = 0;
	uint64_t pendingSeq = 0;
	uint64_t completedSeq = 0;
	uint64_t frameCount = 1;
	uint64_t latchFrame = 0;
	uint64_t deadlineNs = 0;
	uint64_t nowNs = 1000000000ULL;
	uint64_t mdssFlips = 0;
	uint64_t ppDoneIrqs = 0;
	uint64_t timeouts = 0;

	// Consumer (AppleCLCD) state
	bool fbFlipActive = true;
	bool fbInFlight = false;
	uint32_t fbFrontIdx = 0;
	uint32_t fbPendingIdx = 0;
	uint64_t fbSubmittedSeq = 0;
	uint64_t fbCompletedSeq = 0;
	uint64_t fbFlips = 0;
	uint64_t fbVsyncNotifies = 0;
	uint32_t swapSubmittedID = 0;
	uint32_t swapInFlightID = 0;
	uint32_t swapCompletedID = 0;
	bool fbDirty = false;
	bool fbPendingHasPixels = false;
	uint32_t fbPendingSwapID = 0;
	uint32_t waitWakes = 0;

	uint64_t bufPa(uint32_t idx) const { return idx == 0 ? kBufA : kBufB; }

	int submitFlip(uint64_t pa, uint32_t stride, uint32_t cx, uint32_t cy, uint64_t *seqOut) {
		if (!flipEnabled) return -1;
		if (flipFallback || !scanoutActive || !displayOn) return -2;
		if (mdssInFlight) return -3;
		if (!pa || (pa & 4095u) || pa >= 0x100000000ULL ||
#if !defined(MUT_ALLOW_ABL_ALIAS)
		    (pa < 0x9e400000ULL && 0x9d200000ULL < pa + kBufBytes) ||
#endif
		    stride != 4608u || cx != 22u || cy != 48u)
			return -4;

		hw.ssppAddr = (uint32_t)pa;
		hw.ctlFlush = 1u;
#if defined(MUT_ARM_PPDONE_TOO_EARLY)
		hw.mdpIntrEn |= kPpDoneBit;
#endif
		mdssInFlight = true;
		mdssLatched = false;
		pendingPA = pa;
		pendingSeq = ++nextSeq;
		latchFrame = 0;
		deadlineNs = nowNs + 100000000ULL;
		*seqOut = pendingSeq;
		return 0;
	}

	void completeFlipLocked() {
#if !defined(MUT_LEAVE_PPDONE_ENABLED)
		hw.mdpIntrEn &= ~kPpDoneBit;
#endif
		hw.mdpIntrStatus &= ~kPpDoneBit;
		mdssInFlight = false;
		mdssLatched = false;
		activePA = pendingPA;
		completedSeq = pendingSeq;
		mdssFlips++;
	}

	void deliverToFb(uint64_t frame, uint64_t fseq, bool flipEvent) {
		if (fseq > fbCompletedSeq) {
			fbCompletedSeq = fseq;
			if (fbInFlight && fbCompletedSeq >= fbSubmittedSeq) {
				fbInFlight = false;
				fbFrontIdx = fbPendingIdx;
				swapCompletedID = swapInFlightID;
				fbFlips++;
				waitWakes++;
			}
			if (flipEvent) {
#if !defined(MUT_SKIP_FLUSH_ON_PPDONE)
				flushPending();
#endif
#if !defined(MUT_DOUBLE_VSYNC_ON_FLIP)
				return;
#endif
			}
		}
		(void)frame;
		fbVsyncNotifies++;
		flushPending();
	}

	void irqAction() {
		bool rdptr = (hw.tearIntrStatus & kRdPtrBit) != 0;
		bool ppDone = ((hw.mdpIntrEn & kPpDoneBit) != 0) && ((hw.mdpIntrStatus & kPpDoneBit) != 0);
		if (!rdptr && !ppDone) return;
		bool flipCompleted = false;
		if (ppDone) {
			ppDoneIrqs++;
#if defined(MUT_COMPLETE_BEFORE_LATCH)
			if (mdssInFlight) {
				completeFlipLocked();
				flipCompleted = true;
			}
#else
			if (mdssInFlight && mdssLatched && !(hw.ctlFlush & 1u)) {
				completeFlipLocked();
				flipCompleted = true;
			} else {
				hw.mdpIntrEn &= ~kPpDoneBit;
				hw.mdpIntrStatus &= ~kPpDoneBit;
			}
#endif
		}
		if (rdptr) {
			hw.tearIntrStatus &= ~kRdPtrBit;
			frameCount++;
			if (mdssInFlight && !mdssLatched && !(hw.ctlFlush & 1u)) {
				mdssLatched = true;
				latchFrame = frameCount;
				hw.mdpIntrStatus &= ~kPpDoneBit;
				hw.mdpIntrEn |= kPpDoneBit;
			}
		}
		if (rdptr) deliverToFb(frameCount, completedSeq, false);
		else if (flipCompleted) deliverToFb(frameCount, completedSeq, true);
	}

	void timerCheck() {
		if (mdssInFlight && nowNs >= deadlineNs) {
			hw.mdpIntrEn &= ~kPpDoneBit;
			hw.mdpIntrStatus &= ~kPpDoneBit;
			mdssInFlight = false;
			mdssLatched = false;
#if !defined(MUT_NO_TIMEOUT_FALLBACK)
			flipFallback = true;
#endif
			timeouts++;
		}
	}

	void pauseDisplay() {
		displayOn = false;
#if !defined(MUT_SKIP_PAUSE_MASK_PPDONE)
		hw.mdpIntrEn &= ~kPpDoneBit;
		hw.mdpIntrStatus &= ~kPpDoneBit;
#endif
		mdssInFlight = false;
		mdssLatched = false;
		if (fbInFlight) {
			fbInFlight = false;
			waitWakes++;
		}
	}

	void userSwap(uint32_t id, bool hasPixels) {
		swapSubmittedID = id;
		fbPendingSwapID = id;
		fbPendingHasPixels = hasPixels;
		fbDirty = true;
		if (fbFlipActive && !fbInFlight && displayOn) {
			flushPending();
		}
	}

	void flushPending() {
		if (!fbFlipActive || fbInFlight || !displayOn || !fbDirty) return;
		fbDirty = false;
#if !defined(MUT_FLIP_ON_EMPTY_SWAP)
		if (!fbPendingHasPixels) return;
#endif
		uint32_t back = 1u - fbFrontIdx;
		uint64_t seq = 0;
		int rc = submitFlip(bufPa(back), 4608u, 22u, 48u, &seq);
		if (rc == 0) {
			fbInFlight = true;
			fbPendingIdx = back;
			fbSubmittedSeq = seq;
			swapInFlightID = fbPendingSwapID;
		} else if (rc == -1 || rc == -2) {
			fbFlipActive = false;
		}
	}

	bool swapWaitComplete(uint32_t wantID) const {
		if (wantID == 0u) wantID = swapSubmittedID;
		return !fbInFlight || (int32_t)(swapCompletedID - wantID) >= 0;
	}
};

int main() {
	// T1: Stale old-frame PP0_TX_DONE ignored; fresh post-latch PP0_TX_DONE completes flip & masks IRQ
	{
		FlipModel m;
		m.userSwap(1, true);
		assert(m.fbInFlight && m.mdssInFlight && !m.mdssLatched);
		assert((m.hw.mdpIntrEn & kPpDoneBit) == 0); // NOT armed before latch!

		// Old frame finishes before next TE -> must NOT complete flip or fire IRQ
		m.hw.onPpDone();
		m.irqAction();
		assert(m.mdssInFlight && m.fbInFlight && m.mdssFlips == 0);

		// Defense-in-depth: even if PP0_TX_DONE enable bit were somehow set before CTL_FLUSH clears,
		// irqAction must NOT complete flip before latch and must clear/mask bit 8
		m.hw.mdpIntrEn |= kPpDoneBit;
		m.hw.onPpDone();
		m.irqAction();
		assert(m.mdssInFlight && !m.mdssLatched && m.mdssFlips == 0 && (m.hw.mdpIntrEn & kPpDoneBit) == 0);

		// Next TE latches B -> arms PP0_TX_DONE
		m.hw.onTeEdge();
		m.irqAction();
		assert(m.mdssLatched && (m.hw.mdpIntrEn & kPpDoneBit) != 0);
		assert(m.hw.activeAddr == (uint32_t)kBufB);
		assert(m.fbVsyncNotifies == 1);

		// B transfer completes -> PP0_TX_DONE completes flip, masks bit 8, does NOT double-vsync
		m.hw.onPpDone();
		m.irqAction();
		assert(!m.mdssInFlight && !m.fbInFlight);
		assert((m.hw.mdpIntrEn & kPpDoneBit) == 0);
		assert(m.activePA == kBufB && m.fbFrontIdx == 1);
		assert(m.swapCompletedID == 1 && m.swapWaitComplete(1));
		assert(m.fbVsyncNotifies == 1); // No duplicate vsync!
	}

	// T2: Sustained 60.0 fps A<->B pipelining (10 frames in 10 TE edges)
	{
		FlipModel m;
		uint64_t expectedPa = kBufB;
		for (uint32_t f = 1; f <= 10; f++) {
			// CA submits frame f during the previous scan window (typical 60Hz timing)
			m.userSwap(f, true);
			m.nowNs += 6000000ULL;
			m.hw.onTeEdge();
			m.irqAction();
			m.nowNs += 10000000ULL;
			m.hw.onPpDone();
			// Queue next frame BEFORE PP0_TX_DONE to exercise immediate flushPending on PP0_TX_DONE
			if (f < 10) {
				m.fbDirty = true;
				m.fbPendingHasPixels = true;
				m.fbPendingSwapID = f + 1;
				m.swapSubmittedID = f + 1;
			}
			m.irqAction();
			assert(m.activePA == expectedPa);
			assert(m.fbFlips == f);
			if (f < 10) assert(m.fbInFlight); // Immediately queued next frame for next TE!
			expectedPa = (expectedPa == kBufB) ? kBufA : kBufB;
		}
		assert(m.fbFlips == 10 && m.fbVsyncNotifies == 10);
	}

	// T3: Address/ABL-alias/geometry/busy validation
	{
		FlipModel m;
		uint64_t seq = 0;
		assert(m.submitFlip(0x9d200000ULL, 4608u, 22u, 48u, &seq) == -4); // ABL alias refused
		assert(m.submitFlip(0x9de00000ULL, 4608u, 22u, 48u, &seq) == -4); // Inside 18MiB ABL
		assert(m.submitFlip(kBufB + 4ULL, 4608u, 22u, 48u, &seq) == -4);  // Unaligned
		assert(m.submitFlip(0x100000000ULL, 4608u, 22u, 48u, &seq) == -4);// >= 4GiB
		assert(m.submitFlip(kBufB, 4320u, 22u, 48u, &seq) == -4);         // Wrong stride
		assert(m.submitFlip(kBufB, 4608u, 22u, 48u, &seq) == 0);
		assert(m.submitFlip(kBufA, 4608u, 22u, 48u, &seq) == -3);         // Busy in-flight
	}

	// T4: Display OFF clears PP0_TX_DONE enable, wakes SwapWait, preserves active front B
	{
		FlipModel m;
		m.userSwap(1, true);
		m.hw.onTeEdge(); m.irqAction();
		m.hw.onPpDone(); m.irqAction();
		assert(m.activePA == kBufB && m.fbFrontIdx == 1);

		m.userSwap(2, true);
		m.hw.onTeEdge(); m.irqAction();
		assert((m.hw.mdpIntrEn & kPpDoneBit) != 0);
		uint32_t wakesBefore = m.waitWakes;
		m.pauseDisplay();
		assert((m.hw.mdpIntrEn & kPpDoneBit) == 0);
		assert(!m.mdssInFlight && !m.fbInFlight);
		assert(m.activePA == kBufB); // Wake rebuild targets latest completed front B!
		assert(m.waitWakes == wakesBefore + 1);
	}

	// T5: 100 ms flip timeout latches fallback cleanly
	{
		FlipModel m;
		m.userSwap(1, true);
		m.nowNs += 100000000ULL;
		m.timerCheck();
		assert(m.flipFallback && !m.mdssInFlight && m.timeouts == 1);
		assert((m.hw.mdpIntrEn & kPpDoneBit) == 0);
	}

	// T6: Empty swap (no drawn layer) must NOT flip to stale back buffer
	{
		FlipModel m;
		m.userSwap(1, false);
		assert(!m.mdssInFlight && !m.fbInFlight && m.mdssFlips == 0);
	}

	printf("ALL D1 HW-FLIP TESTS PASSED!\n");
	return 0;
}
"""

MUTATIONS = [
    "MUT_ALLOW_ABL_ALIAS",
    "MUT_ARM_PPDONE_TOO_EARLY",
    "MUT_LEAVE_PPDONE_ENABLED",
    "MUT_SKIP_FLUSH_ON_PPDONE",
    "MUT_DOUBLE_VSYNC_ON_FLIP",
    "MUT_COMPLETE_BEFORE_LATCH",
    "MUT_NO_TIMEOUT_FALLBACK",
    "MUT_SKIP_PAUSE_MASK_PPDONE",
    "MUT_FLIP_ON_EMPTY_SWAP",
]


def run_host_tests():
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "test_d1_flip.cpp")
        with open(src, "w") as f:
            f.write(HARNESS_CPP)
        exe = os.path.join(td, "test_d1_flip")
        subprocess.run(
            [
                "clang++", "-std=c++17", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-Wall", "-Wextra", "-Werror",
                src, "-o", exe,
            ],
            check=True,
        )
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
