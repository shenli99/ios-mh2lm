/* C6-09: single-writer handoff door for disp_cc_mdss_ahb_clk_src
 * (root=0, CMD_RCGR 0x22bc, CFG_RCGR 0x22c0).
 *
 * Mirrors SweetAppsDoor (C3-04), SweetDispBranchDoor (C6-03) and
 * SweetDispPllDoor (C6-08): IOQcomDispCC publishes its execution table once
 * the DISPCC window is mapped and validated, and withdraws it under the door
 * lock before unmapping on stop.
 *
 * SweetMDSSCore.inc keeps its asynchronous timer-driven CoreRoot /
 * CoreRootUpdate / CoreRootWait machine, but reaches AHB RCG (0x22bc/0x22c0)
 * ONLY through this door - never via a direct dp_wr() fallback. MDP RCG
 * (0x20c8/0x20cc, root=1) stays with SweetMDSSCore.inc until a separate C6-09b.
 */
#ifndef SWEET_DISP_RCG_DOOR_H
#define SWEET_DISP_RCG_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

enum : uint32_t {
	kSweetDispRcgAhb = 0u,
	kSweetDispRcgAhbCmdOffset = 0x22bcu,
	kSweetDispRcgAhbCfgOffset = 0x22c0u,
	kSweetDispRcgMdp = 1u,
	kSweetDispRcgMdpCmdOffset = 0x20c8u,
	kSweetDispRcgMdpCfgOffset = 0x20ccu,
	kSweetDispRcgCfgMask = 0x10371fu, /* preserves unrelated/reserved CFG bits */
};

/* Verified disp_cc parent-map selectors:
 * AHB (root=0): sel=0 (bi_tcxo, 19.2 MHz), sel=4 (disp_cc_pll1_out_main, 600 MHz).
 * MDP (root=1): sel=0 (bi_tcxo, 19.2 MHz), sel=1 (disp_cc_pll0_out_main, 1380 MHz). */
enum : uint32_t {
	kSweetDispRcgSelXo       = 0u,
	kSweetDispRcgSelPll0Main = 1u,
	kSweetDispRcgSelPll1Main = 4u,
};

enum SweetDispRcgStep : uint32_t {
	kSweetDispRcgStepProgram = 1u, /* RMW CFG_RCGR (0x22c0) */
	kSweetDispRcgStepUpdate  = 2u, /* set CMD_UPDATE bit 0 in CMD_RCGR (0x22bc) */
};

struct SweetDispRcgQuery {
	uint32_t root;
	uint32_t cmd, cfg;
	uint32_t sel, div, mode;
	uint64_t decodedHz;
	uint64_t ownerWrites;
	bool readable;
	bool updatePending;
	bool rootOff;
	bool rateKnown;
	const char *owner;
	const char *detail;
};

struct SweetDispRcgOp {
	uint32_t root;
	uint32_t step;        /* SweetDispRcgStep */
	uint32_t offset;      /* DISPCC-relative register offset written */
	uint32_t before;      /* register value read before write */
	uint32_t want;        /* register value written */
	uint32_t sel, div;    /* encoded parent selector and hid_div */
	uint64_t targetHz;    /* verified rate represented by (sel, div) */
	uint32_t stores;      /* 1 iff hardware store executed; 0 on refusal */
	uint64_t ownerWrites; /* owner's cumulative write tally after call */
	const char *owner;    /* published owner name ("IOQcomDispCC" / "none") */
	const char *stage;    /* "handoff", "program", or "update" */
	const char *detail;   /* static reason word */
};

struct SweetDispRcgDoor {
	const char *name;
	void *context;
	IOReturn (*queryRcg)(void *context, uint32_t root, SweetDispRcgQuery *out);
	IOReturn (*stepRcg)(void *context, uint32_t root, uint32_t step,
	                    uint32_t parentSel, uint64_t targetHz,
	                    SweetDispRcgOp *op);
	uint64_t (*writes)(void *context);
};

bool sweet_disp_rcg_door_publish(const SweetDispRcgDoor *door);
void sweet_disp_rcg_door_withdraw(const SweetDispRcgDoor *door);
const SweetDispRcgDoor *sweet_disp_rcg_door(void);

IOReturn sweet_disp_rcg_door_query(uint32_t root, SweetDispRcgQuery *out);
IOReturn sweet_disp_rcg_door_step(uint32_t root, uint32_t step,
                                  uint32_t parentSel, uint64_t targetHz,
                                  SweetDispRcgOp *op);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_RCG_DOOR_H */
