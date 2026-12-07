/* C6-14: dedicated voter client for one indivisible display BCM/VCD group
 * (MM1 + MM0, shared VCD 4 on SM8150).
 *
 * Scope and invariants:
 *  - Owns ONLY the semantics of the indivisible [MM1, MM0] VCD commit group:
 *    per-lease port[0]/port[1] vote ledger, aggregate fold, scaling/encoding
 *    (MM1: 32 B x 1 port per-port max; MM0: 32 B x 2 ports summed avg / max
 *    peak), dirty / no-write detection, ordered 2-member command group with
 *    WAIT + COMMIT exclusively on the final member (MM0), and commit-on-ACK
 *    ledger advancement.
 *  - Owns NOTHING else: no MMIO, no register mapping, no lock, no allocation,
 *    no IRQ, no TCS choice, no clock lease. Display RSC hardware execution
 *    stays in IOQcomRSCChannel (C6-13). Other display BCM groups (MC0, SH0,
 *    ACV) stay in SweetMDSS's compatibility layer for subsequent instance
 *    cards, and apps CN0 stays in IOQcomRPMhBCM (C4-09).
 *  - Single ledger per group: once bound, SweetMDSS does not maintain a second
 *    MM1/MM0 applied or owned ledger. Failed or uncertain flights never move
 *    the ledger.
 */
#ifndef SWEET_DISP_BCM_H
#define SWEET_DISP_BCM_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetDisplayBackend.h"
#include "SweetRPMh.h"

struct SweetDispBCMCommand {
	unsigned resource;
	uint32_t vcd;
	uint32_t address;
	uint32_t message;
	uint32_t data;
	uint32_t rawWord;
	bool commit;
};

struct SweetDispBCMPlan {
	SweetBandwidth port[2];
	uint32_t rawWord[2];
	unsigned count;
	uint32_t waitMask;
	uint32_t enableMask;
	SweetDispBCMCommand cmd[2];
};

class IOQcomDispBCM {
public:
	enum : unsigned {
		kSlots = 4u,
		kMembers = 2u,
		kMemberMM1 = 0u,
		kMemberMM0 = 1u,
		kMM1BusWidth = 32u,
		kMM1Ports = 1u,
		kMM0BusWidth = 32u,
		kMM0Ports = 2u,
	};
	enum : uint32_t {
		kMsgBase = 8u | (1u << 16),
		kMsgWait = (1u << 8),
		kEnableBit = (1u << 29),
		kCommitBit = (1u << 30),
	};

	IOQcomDispBCM();

	/* Bind to the command-DB rows for MM1 and MM0. Refuses unless both rows
	 * are valid, distinct, non-zero unit/address, and share the exact same
	 * VCD (indivisible commit group). */
	bool init(const SweetBCMInfo *mm1, const SweetBCMInfo *mm0);
	void reset(void);

	bool bound(void) const { return fBound; }
	uint32_t vcd(void) const { return fBound ? fInfo[kMemberMM1].vcd : 0u; }
	bool owned(void) const { return fOwned; }
	uint32_t applied(unsigned member) const { return member < kMembers ? fApplied[member] : 0u; }
	uint32_t address(unsigned member) const { return (fBound && member < kMembers) ? fInfo[member].address : 0u; }
	bool slotActive(unsigned slot) const { return slot < kSlots && fSlotActive[slot]; }

	/* Pure: fold proposal (or release) with every other committed slot,
	 * validate scaling/encoding, and build either count=0 (no-write) or the
	 * indivisible 2-command [MM1, MM0] VCD commit group. Never mutates ledger. */
	IOReturn plan(unsigned slot, const SweetBandwidth proposal[2], bool release,
	              SweetDispBCMPlan *out) const;

	/* Emit the encode or no-write audit row once a request token is assigned. */
	void logPlan(uint64_t token, const SweetDispBCMPlan &plan) const;

	/* Advance the applied/owned group ledger strictly on display RSC ACTIVE
	 * completion ACK for the [MM1, MM0] VCD group. */
	void commitGroup(uint64_t token, const SweetDispBCMPlan &plan);

	/* Advance the per-slot port ledger strictly when the whole bandwidth
	 * transaction succeeds; failed/uncertain attempts leave all slots intact. */
	void retireSlot(unsigned slot, const SweetBandwidth proposal[2], bool release,
	                IOReturn result);

private:
	bool fBound;
	bool fOwned;
	SweetBCMInfo fInfo[kMembers];
	bool fSlotActive[kSlots];
	SweetBandwidth fSlotPorts[kSlots][2];
	uint32_t fApplied[kMembers];
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_BCM_H */
