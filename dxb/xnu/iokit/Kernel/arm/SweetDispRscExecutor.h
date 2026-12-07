/* C6-12: SM8150 display RSC (MDSS RSCC, DRV0) ACTIVE transaction mechanics.
 *
 * Mirrors C3-03 SweetRPMhExecutor while preserving every display-channel
 * hardware difference (masked IRQ pre-trigger check, Lineage pre-trigger
 * CONTROL-only write synchronization, per-VCD final-command COMPLETE mask, and
 * CONTROL-preserving ACTIVE cleanup tail).
 *
 * SweetMDSS stays the sole hardware owner throughout C6-12: it selects the
 * display TCS slot, holds the IOQcomClockProvider display RSC access-clock
 * lease, owns INTID 161 / GIC and deadlines, and supplies MMIO ports. No
 * function here maps hardware, claims an IRQ, aggregates BCM votes, or retains
 * state between calls.
 */
#ifndef SWEET_DISP_RSC_EXECUTOR_H
#define SWEET_DISP_RSC_EXECUTOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetRPMhExecutor.h"

struct SweetDispRscSample {
	static constexpr unsigned kMaxCommands = 16;
	uint32_t irq;
	uint32_t idle;
	uint32_t command[kMaxCommands];
};

class SweetDispRscExecutor {
public:
	/* Room for a full display VCD batch (pre-mask + up to 5 commands * 3 words
	 * + wait/enable + 3 control words + unmask = 22 words, plus cleanup tail). */
	static constexpr unsigned kCapacity = 24;

	/* Pre-trigger quiet check on display RSC: reads IRQStatus then IRQEnable in
	 * exact display order, refusing ~0 on either word (ArmInvalid) or any
	 * pending enabled interrupt bit (ArmStale). */
	static SweetRPMhExecutor::Arm arm(SweetRPMhExecutor::Ports &ports,
	    const SweetRPMhLayout &layout, uint32_t *observedStatus,
	    uint32_t *observedEnable);

	/* Issue one queued display TCS word and read back its confirmation word
	 * (irqStatus for w1c clears, word.offset otherwise). Synchronizes strictly
	 * when requireSync is true (Lineage's three pre-trigger CONTROL writes);
	 * plain writes advance immediately after capturing readback. */
	static SweetRPMhExecutor::Step step(SweetRPMhExecutor::Ports &ports,
	    const SweetRPMhLayout &layout, const SweetRPMhWord &word,
	    bool requireSync, bool *issued, uint64_t now, uint64_t deadline,
	    uint32_t *observed);

	/* Verify a display ACTIVE completion in exact display read order: IRQStatus,
	 * per-TCS status (idle), then each command's status word. Display VCD groups
	 * require issuedMask on every command and completeMask on the final command. */
	static SweetRPMhExecutor::Verdict verify(SweetRPMhExecutor::Ports &ports,
	    const SweetRPMhLayout &layout, uint32_t slot, uint32_t bit,
	    unsigned commands, uint32_t issuedMask, uint32_t completeMask,
	    SweetDispRscSample *sample, unsigned *unacknowledged);

	/* Stage the display ACTIVE cleanup tail: ENABLE=0, WAIT=0, IRQClear=bit
	 * (w1c). Preserves CONTROL (AMC + trigger) for the next reuse cycle. */
	static bool stageCleanup(const SweetRPMhLayout &layout, uint32_t slot,
	    SweetRPMhWord *words, unsigned *count, unsigned capacity,
	    uint32_t bit);
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_RSC_EXECUTOR_H */
