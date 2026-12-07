#include "SweetDispRscExecutor.h"
#if defined(ARM64_BOARD_CONFIG_MH2LM)

SweetRPMhExecutor::Arm
SweetDispRscExecutor::arm(SweetRPMhExecutor::Ports &ports,
    const SweetRPMhLayout &layout, uint32_t *observedStatus,
    uint32_t *observedEnable)
{
	const uint32_t irq = ports.read(ports.context, layout.irqStatus);
	const uint32_t enabled = ports.read(ports.context, layout.irqEnable);
	if (observedStatus) *observedStatus = irq;
	if (observedEnable) *observedEnable = enabled;
	if (irq == ~0u || enabled == ~0u) return SweetRPMhExecutor::ArmInvalid;
	if (irq & enabled) return SweetRPMhExecutor::ArmStale;
	return SweetRPMhExecutor::ArmReady;
}

SweetRPMhExecutor::Step
SweetDispRscExecutor::step(SweetRPMhExecutor::Ports &ports,
    const SweetRPMhLayout &layout, const SweetRPMhWord &word,
    bool requireSync, bool *issued, uint64_t now, uint64_t deadline,
    uint32_t *observed)
{
	if (!*issued) {
		ports.write(ports.context, word.offset, word.value);
		*issued = true;
	}
	const uint32_t value = ports.read(ports.context,
	    word.w1c ? layout.irqStatus : word.offset);
	if (observed) *observed = value;
	if (requireSync && value != word.value) {
		return now >= deadline
		    ? SweetRPMhExecutor::StepExpired
		    : SweetRPMhExecutor::StepBlocked;
	}
	*issued = false;
	return SweetRPMhExecutor::StepAdvanced;
}

SweetRPMhExecutor::Verdict
SweetDispRscExecutor::verify(SweetRPMhExecutor::Ports &ports,
    const SweetRPMhLayout &layout, uint32_t slot, uint32_t bit,
    unsigned commands, uint32_t issuedMask, uint32_t completeMask,
    SweetDispRscSample *sample, unsigned *unacknowledged)
{
	const uint32_t irq = ports.read(ports.context, layout.irqStatus);
	const uint32_t idle = ports.read(ports.context, slot + layout.status);
	if (sample) {
		sample->irq = irq;
		sample->idle = idle;
	}
	unsigned open = 0;
	for (unsigned c = 0; c < commands; ++c) {
		const uint32_t cmd = ports.read(ports.context,
		    slot + layout.commandStatus + c * layout.commandStride);
		if (sample && c < SweetDispRscSample::kMaxCommands) {
			sample->command[c] = cmd;
		}
		const uint32_t required = issuedMask | (c + 1 == commands ? completeMask : 0u);
		if (cmd == ~0u || (cmd & required) != required) ++open;
	}
	if (unacknowledged) *unacknowledged = open;
	if (irq == ~0u) return SweetRPMhExecutor::VerdictInvalid;
	if (open || !(irq & bit)) return SweetRPMhExecutor::VerdictIncomplete;
	return SweetRPMhExecutor::VerdictComplete;
}

bool
SweetDispRscExecutor::stageCleanup(const SweetRPMhLayout &layout, uint32_t slot,
    SweetRPMhWord *words, unsigned *count, unsigned capacity, uint32_t bit)
{
	if (!words || !count || capacity > kCapacity) return false;
	unsigned n = *count;
	if (n + 3 > capacity) return false;
	words[n++] = { slot + layout.enable, 0u, false };
	words[n++] = { slot + layout.wait, 0u, false };
	words[n++] = { layout.clear, bit, true };
	*count = n;
	return true;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
