/* C6-14: indivisible [MM1, MM0] display BCM/VCD group voter client.
 *
 * Pure semantic aggregation, scaling, VCD commit ordering and ACK-only ledger
 * commitment. Performs zero MMIO, zero allocations, zero locking, and never
 * touches channel or MDSS internal state.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomDispBCM.h"
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static void
dispBcmRefuse(unsigned slot, const char *detail, IOReturn result)
{
	SWEET_LOG_ERROR("SWEET DISP BCM: group=mm-vcd slot=%u phase=refuse detail=%s result=%#x; refused before any command, ledger unchanged\n",
	    slot, detail ? detail : "invalid", (unsigned)result);
}

IOQcomDispBCM::IOQcomDispBCM()
{
	reset();
}

void
IOQcomDispBCM::reset(void)
{
	fBound = false;
	fOwned = false;
	memset(fInfo, 0, sizeof(fInfo));
	memset(fSlotActive, 0, sizeof(fSlotActive));
	memset(fSlotPorts, 0, sizeof(fSlotPorts));
	fApplied[kMemberMM1] = 0u;
	fApplied[kMemberMM0] = 0u;
}

bool
IOQcomDispBCM::init(const SweetBCMInfo *mm1, const SweetBCMInfo *mm0)
{
	reset();
	if (!mm1 || !mm0) {
		SWEET_LOG_ERROR("SWEET DISP BCM: group=mm-vcd phase=bind detail=invalid-metadata result=%#x\n",
		    (unsigned)kIOReturnBadArgument);
		return false;
	}
	if (!mm1->address || !mm0->address || mm1->address == mm0->address ||
	    !mm1->unit || !mm0->unit || !mm1->width || !mm0->width ||
	    mm1->enableMask || mm0->enableMask) {
		SWEET_LOG_ERROR("SWEET DISP BCM: group=mm-vcd phase=bind detail=bad-geometry mm1=%#x/u=%u mm0=%#x/u=%u result=%#x\n",
		    mm1->address, mm1->unit, mm0->address, mm0->unit,
		    (unsigned)kIOReturnBadArgument);
		return false;
	}
	if (mm1->vcd != mm0->vcd) {
		SWEET_LOG_ERROR("SWEET DISP BCM: group=mm-vcd phase=bind detail=vcd-mismatch mm1-vcd=%u mm0-vcd=%u result=%#x\n",
		    mm1->vcd, mm0->vcd, (unsigned)kIOReturnUnsupported);
		return false;
	}
	fInfo[kMemberMM1] = *mm1;
	fInfo[kMemberMM0] = *mm0;
	fBound = true;
	SWEET_LOG_INFO("SWEET DISP BCM: group=mm-vcd owner=disp-bcm-mm vcd=%u members=2 mm1=%#x/u=%u mm0=%#x/u=%u; one atomic VCD group, aggregate and encoding folded here\n",
	    fInfo[kMemberMM1].vcd, fInfo[kMemberMM1].address, fInfo[kMemberMM1].unit,
	    fInfo[kMemberMM0].address, fInfo[kMemberMM0].unit);
	return true;
}

IOReturn
IOQcomDispBCM::plan(unsigned slot, const SweetBandwidth proposal[2], bool release,
                    SweetDispBCMPlan *out) const
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fBound) {
		dispBcmRefuse(slot, "unbound", kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (slot >= kSlots || (!release && !proposal)) {
		dispBcmRefuse(slot, "bad-slot", kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}
	SweetBandwidth folded[2] = {};
	for (unsigned n = 0; n < kSlots; ++n) {
		const SweetBandwidth *src = NULL;
		if (n == slot) {
			if (!release) src = proposal;
		} else if (fSlotActive[n]) {
			src = fSlotPorts[n];
		}
		if (!src) continue;
		for (unsigned p = 0; p < 2; ++p) {
			if (src[p].average > src[p].peak) {
				dispBcmRefuse(slot, "avg-gt-peak", kIOReturnBadArgument);
				return kIOReturnBadArgument;
			}
			if (folded[p].average > ~0ULL - src[p].average) {
				dispBcmRefuse(slot, "port-overflow", kIOReturnBadArgument);
				return kIOReturnBadArgument;
			}
			folded[p].average += src[p].average;
			if (folded[p].peak < src[p].peak) folded[p].peak = src[p].peak;
		}
	}
	if (folded[0].average > ~0ULL - folded[1].average) {
		dispBcmRefuse(slot, "sum-overflow", kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}
	const uint64_t sumAvg = folded[0].average + folded[1].average;
	const uint64_t maxPeak = folded[0].peak > folded[1].peak ? folded[0].peak : folded[1].peak;

	unsigned x = 0, y = 0, a = 0, b = 0;
	if (!fInfo[kMemberMM1].scale(folded[0].average, kMM1BusWidth, kMM1Ports, &x) ||
	    !fInfo[kMemberMM1].scale(folded[1].average, kMM1BusWidth, kMM1Ports, &a) ||
	    !fInfo[kMemberMM1].scale(folded[0].peak, kMM1BusWidth, kMM1Ports, &y) ||
	    !fInfo[kMemberMM1].scale(folded[1].peak, kMM1BusWidth, kMM1Ports, &b)) {
		dispBcmRefuse(slot, "mm1-scale", kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}
	if (a > x) x = a;
	if (b > y) y = b;
	const uint32_t mm1Word = ((x || y) ? kEnableBit : 0u) | (x << 14) | y;

	uint32_t mm0Word = 0u;
	if (!fInfo[kMemberMM0].encode(sumAvg, maxPeak, kMM0BusWidth, kMM0Ports, &mm0Word)) {
		dispBcmRefuse(slot, "mm0-encode", kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}

	out->port[0] = folded[0];
	out->port[1] = folded[1];
	out->rawWord[kMemberMM1] = mm1Word;
	out->rawWord[kMemberMM0] = mm0Word;

	const bool dirty = fOwned
	    ? (fApplied[kMemberMM1] != mm1Word || fApplied[kMemberMM0] != mm0Word)
	    : (mm1Word != 0u || mm0Word != 0u);
	if (!dirty) {
		out->count = 0u;
		out->waitMask = 0u;
		out->enableMask = 0u;
		return kIOReturnSuccess;
	}

	const uint32_t v = fInfo[kMemberMM1].vcd;
	out->count = kMembers;
	out->waitMask = 1u << (kMembers - 1u);
	out->enableMask = (1u << kMembers) - 1u;
	/* Member 0 (MM1): non-last, NO wait bit, NO commit bit. */
	out->cmd[kMemberMM1] = {
		SweetBCMMM1, v, fInfo[kMemberMM1].address,
		kMsgBase, mm1Word, mm1Word, false,
	};
	/* Member 1 (MM0): final member of the VCD group, carries WAIT + COMMIT. */
	out->cmd[kMemberMM0] = {
		SweetBCMMM0, v, fInfo[kMemberMM0].address,
		kMsgBase | kMsgWait, mm0Word | kCommitBit, mm0Word, true,
	};
	return kIOReturnSuccess;
}

void
IOQcomDispBCM::logPlan(uint64_t token, const SweetDispBCMPlan &plan) const
{
	if (!fBound) return;
	if (plan.count == 0u) {
		SWEET_LOG_INFO("SWEET DISP BCM: token=%llu group=mm-vcd vcd=%u no-write mm1=%#x mm0=%#x owned=%u count=0; group unchanged, no TCS\n",
		    (unsigned long long)token, fInfo[kMemberMM1].vcd,
		    plan.rawWord[kMemberMM1], plan.rawWord[kMemberMM0],
		    fOwned ? 1u : 0u);
		return;
	}
	SWEET_LOG_INFO("SWEET DISP BCM: token=%llu group=mm-vcd vcd=%u encode count=%u mm1=%#x:%#x mm0=%#x:%#x wait=%#x enable=%#x; atomic VCD commit on mm0\n",
	    (unsigned long long)token, fInfo[kMemberMM1].vcd, plan.count,
	    plan.cmd[kMemberMM1].address, plan.cmd[kMemberMM1].data,
	    plan.cmd[kMemberMM0].address, plan.cmd[kMemberMM0].data,
	    plan.waitMask, plan.enableMask);
}

void
IOQcomDispBCM::commitGroup(uint64_t token, const SweetDispBCMPlan &plan)
{
	if (!fBound || plan.count != kMembers) return;
	fApplied[kMemberMM1] = plan.rawWord[kMemberMM1];
	fApplied[kMemberMM0] = plan.rawWord[kMemberMM0];
	fOwned = true;
	SWEET_LOG_INFO("SWEET DISP BCM: token=%llu group=mm-vcd vcd=%u commit count=%u mm1=%#x mm0=%#x owned=1; ledger moved on display RSC ACK only\n",
	    (unsigned long long)token, fInfo[kMemberMM1].vcd, plan.count,
	    fApplied[kMemberMM1], fApplied[kMemberMM0]);
}

void
IOQcomDispBCM::retireSlot(unsigned slot, const SweetBandwidth proposal[2], bool release,
                          IOReturn result)
{
	if (!fBound || slot >= kSlots || result != kIOReturnSuccess) return;
	fSlotActive[slot] = !release;
	if (release || !proposal) {
		fSlotPorts[slot][0] = {};
		fSlotPorts[slot][1] = {};
	} else {
		fSlotPorts[slot][0] = proposal[0];
		fSlotPorts[slot][1] = proposal[1];
	}
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
