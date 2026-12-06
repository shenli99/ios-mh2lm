/* C6-03: single-writer handoff door for migrated display clock branches.
 *
 * Mirrors SweetAppsDoor (C3-04): the new display clock controller
 * (IOQcomDispCC) publishes its execution table once its DISPCC MMIO window is
 * mapped and validated, and withdraws it before unmapping on stop. SweetMDSS
 * keeps its existing lease ledger and voted/settle rules, but reaches the
 * migrated branch's hardware register ONLY through this door - never through
 * a direct dp_wr() fallback.
 *
 * Scope for C6-03: one natural-boot branch, branch=7
 * (disp_cc_mdss_non_gdsc_ahb_clk, CBCR 0x4004, BRANCH_VOTED).
 */
#ifndef SWEET_DISP_BRANCH_DOOR_H
#define SWEET_DISP_BRANCH_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

enum : uint32_t {
	kSweetDispBranchNonGdscAhb = 7u,
	kSweetDispBranchNonGdscAhbOffset = 0x4004u,
};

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

struct SweetDispBranchDoor {
	const char *name;
	void *context;
	IOReturn (*voteBranch)(void *context, uint32_t branch, bool enable,
	                       SweetDispBranchOp *op);
	uint64_t (*writes)(void *context);
};

/* Single-owner publication: fails with ExclusiveAccess if another owner already
 * holds the door. Withdraw only retires the caller's own table and synchronizes
 * with any in-flight voteBranch() call before the owner unmaps its window. */
bool sweet_disp_branch_door_publish(const SweetDispBranchDoor *door);
void sweet_disp_branch_door_withdraw(const SweetDispBranchDoor *door);
const SweetDispBranchDoor *sweet_disp_branch_door(void);

/* Execute one voted branch register write through the single published owner.
 * Returns kIOReturnNotReady with stores=0 if no owner is published. */
IOReturn sweet_disp_branch_door_vote(uint32_t branch, bool enable,
                                     SweetDispBranchOp *op);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_BRANCH_DOOR_H */
