/* C6-03 / C6-03b: single-writer handoff door for migrated display clock branches.
 *
 * Mirrors SweetAppsDoor (C3-04): the new display clock controller
 * (IOQcomDispCC) publishes its execution table once its DISPCC MMIO window is
 * mapped and validated, and withdraws it before unmapping on stop. SweetMDSS
 * keeps its existing lease ledger and voted/settle/link rules, but reaches
 * every migrated branch's CBCR register ONLY through this door - never through
 * a direct dp_wr() fallback.
 *
 * Scope:
 *  - C6-03:  branch=7 (disp_cc_mdss_non_gdsc_ahb_clk, CBCR 0x4004, BRANCH_VOTED)
 *  - C6-03b: branches 0..6 (all 7 DSI0 branches, mask=0x7f, BRANCH_HALT):
 *      0: 0x2080 (ahb), 1: 0x200c (mdp), 2: 0x2024 (vsync), 3: 0x2038 (esc0),
 *      4: 0x2028 (byte0), 5: 0x202c (byte0_intf), 6: 0x2004 (pclk0).
 */
#ifndef SWEET_DISP_BRANCH_DOOR_H
#define SWEET_DISP_BRANCH_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

enum : uint32_t {
	kSweetDispBranchAhb             = 0u,
	kSweetDispBranchMdp             = 1u,
	kSweetDispBranchVsync           = 2u,
	kSweetDispBranchEsc0            = 3u,
	kSweetDispBranchByte0           = 4u,
	kSweetDispBranchByte0Intf       = 5u,
	kSweetDispBranchPclk0           = 6u,
	kSweetDispBranchNonGdscAhb      = 7u,
	kSweetDispBranchRsccAhb         = 8u,
	kSweetDispBranchRsccVsync       = 9u,
	kSweetDispBranchDsiMask         = 0x7fu,
	kSweetDispBranchDsiCount        = 7u,
	kSweetDispBranchRscMask         = 0x300u,
	kSweetDispBranchRscCount        = 2u,
	kSweetDispBranchAllMask         = 0x3ffu,
	kSweetDispBranchAllCount        = 10u,
	kSweetDispBranchAhbOffset       = 0x2080u,
	kSweetDispBranchMdpOffset       = 0x200cu,
	kSweetDispBranchVsyncOffset     = 0x2024u,
	kSweetDispBranchEsc0Offset      = 0x2038u,
	kSweetDispBranchByte0Offset     = 0x2028u,
	kSweetDispBranchByte0IntfOffset = 0x202cu,
	kSweetDispBranchPclk0Offset     = 0x2004u,
	kSweetDispBranchNonGdscAhbOffset = 0x4004u,
	kSweetDispBranchRsccAhbOffset   = 0x400cu,
	kSweetDispBranchRsccVsyncOffset = 0x4008u,
};

static inline bool
sweet_disp_branch_is_handoff(uint32_t branch)
{
	return branch <= kSweetDispBranchRsccVsync;
}

static inline uint32_t
sweet_disp_branch_handoff_offset(uint32_t branch)
{
	switch (branch) {
	case kSweetDispBranchAhb:        return kSweetDispBranchAhbOffset;
	case kSweetDispBranchMdp:        return kSweetDispBranchMdpOffset;
	case kSweetDispBranchVsync:      return kSweetDispBranchVsyncOffset;
	case kSweetDispBranchEsc0:       return kSweetDispBranchEsc0Offset;
	case kSweetDispBranchByte0:      return kSweetDispBranchByte0Offset;
	case kSweetDispBranchByte0Intf:  return kSweetDispBranchByte0IntfOffset;
	case kSweetDispBranchPclk0:      return kSweetDispBranchPclk0Offset;
	case kSweetDispBranchNonGdscAhb: return kSweetDispBranchNonGdscAhbOffset;
	case kSweetDispBranchRsccAhb:    return kSweetDispBranchRsccAhbOffset;
	case kSweetDispBranchRsccVsync:  return kSweetDispBranchRsccVsyncOffset;
	default:                         return 0u;
	}
}

struct SweetDispBranchOp {
	uint32_t branch;          /* MDSS branch index (7 = non_gdsc_ahb) */
	uint32_t offset;          /* CBCR offset inside DISPCC (0x4004) */
	uint32_t before;          /* CBCR value read by owner before store */
	uint32_t want;            /* CBCR value written by owner */
	uint32_t immediate;       /* immediate post-write CBCR readback by owner */
	uint64_t physicalAddress; /* owner's validated physical register address */
	uint32_t stores;          /* 1 iff hardware store executed; 0 on refusal */
	uint64_t ownerWrites;     /* owner's cumulative write tally after call */
	bool enable;              /* true = set vote bit 0, false = clear bit 0 */
	bool immediateValid;      /* true iff post-write readback succeeded */
	const char *owner;        /* published owner name ("IOQcomDispCC" / "none") */
	const char *stage;        /* "handoff", "write", or "completion" */
	const char *detail;       /* static reason word */
};

struct SweetDispBranchQuery {
	uint32_t branch;          /* MDSS branch index (0..9) */
	uint32_t offset;          /* CBCR offset inside DISPCC */
	uint32_t cbcr;            /* CBCR register value read by owner */
	uint64_t ownerWrites;     /* owner's cumulative write tally */
	bool readable;            /* true iff hardware read succeeded */
	bool enabled;             /* bit 0 (BRANCH_ENABLE) */
	bool clockOff;            /* bit 31 (CLK_OFF) */
	const char *owner;        /* published owner name ("IOQcomDispCC" / "none") */
	const char *detail;       /* static reason word */
};

struct SweetDispBranchDoor {
	const char *name;
	void *context;
	IOReturn (*voteBranch)(void *context, uint32_t branch, bool enable,
	                       SweetDispBranchOp *op);
	uint64_t (*writes)(void *context);
	IOReturn (*queryBranch)(void *context, uint32_t branch,
	                        SweetDispBranchQuery *out);
};

/* Single-owner publication: fails with ExclusiveAccess if another owner already
 * holds the door. Withdraw only retires the caller's own table and synchronizes
 * with any in-flight voteBranch()/queryBranch() call before unmapping. */
bool sweet_disp_branch_door_publish(const SweetDispBranchDoor *door);
void sweet_disp_branch_door_withdraw(const SweetDispBranchDoor *door);
const SweetDispBranchDoor *sweet_disp_branch_door(void);

/* Read one migrated branch CBCR through the single published owner (zero stores). */
IOReturn sweet_disp_branch_door_query(uint32_t branch,
                                      SweetDispBranchQuery *out);

/* Execute one voted branch register write through the single published owner.
 * Returns kIOReturnNotReady with stores=0 if no owner is published. */
IOReturn sweet_disp_branch_door_vote(uint32_t branch, bool enable,
                                     SweetDispBranchOp *op);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_BRANCH_DOOR_H */
