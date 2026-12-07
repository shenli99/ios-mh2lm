/* C6-08: single-writer handoff door for disp_cc_pll1 (PLL1, base 0x1000).
 *
 * Mirrors SweetAppsDoor (C3-04) and SweetDispBranchDoor (C6-03): IOQcomDispCC
 * publishes its execution table once the DISPCC window is mapped and validated,
 * and withdraws it under the door lock before unmapping on stop.
 *
 * SweetMDSSCore.inc keeps its asynchronous timer-driven phase machine and
 * warm/cold admission checks, but reaches disp_cc_pll1 (0x1000..0x1040) ONLY
 * through this door - never via a direct dp_wr() fallback. PLL0 (0x0000) stays
 * with SweetMDSSCore.inc until a separate C6-08b card.
 */
#ifndef SWEET_DISP_PLL_DOOR_H
#define SWEET_DISP_PLL_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

enum : uint32_t {
	kSweetDispPll0 = 0u,
	kSweetDispPll0BaseOffset = 0x0000u,
	kSweetDispPll1 = 1u,
	kSweetDispPll1BaseOffset = 0x1000u,
	kSweetDispPll1ConfigSteps = 12u,
};

enum SweetDispPllStep : uint32_t {
	kSweetDispPllStepConfig        = 1u, /* 12 bounded Trion v2 config writes (cursor 0..11) */
	kSweetDispPllStepRun           = 2u, /* OPMODE = RUN (0x38 = 1) */
	kSweetDispPllStepOut           = 3u, /* USER_CTL |= 0x7 (branch outputs) */
	kSweetDispPllStepGlobal        = 4u, /* MODE |= 0x1 (global OUTCTRL) */
	/* C5-08: controlled Trion stop steps (exact clk_trion_pll_disable sequence). */
	kSweetDispPllStepDisableGlobal = 5u, /* MODE &= ~0x1 (global OUTCTRL off) */
	kSweetDispPllStepDisableOut    = 6u, /* USER_CTL &= ~0x7 (branch outputs off) */
	kSweetDispPllStepStandby       = 7u, /* OPMODE = STANDBY (0x38 = 0, RESET_N kept 1) */
};

struct SweetDispPllQuery {
	uint32_t pll;
	uint32_t mode, lVal, calVal, userCtl, opmode, alphaVal;
	uint64_t ownerWrites;
	bool readable;
	bool locked;
	bool ready;      /* locked, non-FSM, OUTCTRL+RESET_N, OPMODE=RUN, USER_CTL[0], L=0x1f, ALPHA=0x4000 */
	bool admissible; /* stopped, non-FSM, OPMODE=STANDBY (ready for cold config) */
	const char *owner;
	const char *detail;
};

struct SweetDispPllOp {
	uint32_t pll;
	uint32_t step;        /* SweetDispPllStep */
	uint32_t cursor;      /* 0..11 for Config, 0 otherwise */
	uint32_t offset;      /* DISPCC-relative register offset written */
	uint32_t value;       /* value written */
	uint32_t mode;        /* post-step MODE readback (populated on Global) */
	uint32_t userCtl;     /* post-step USER_CTL readback (populated on Global) */
	uint32_t opmode;      /* post-step OPMODE readback (populated on Global) */
	uint32_t stores;      /* 1 iff hardware store executed; 0 on refusal */
	uint64_t ownerWrites; /* owner's cumulative write tally after call */
	const char *owner;    /* published owner name ("IOQcomDispCC" / "none") */
	const char *stage;    /* "handoff", "config", "run", "out", "global" */
	const char *detail;   /* static reason word */
};

struct SweetDispPllStopOp {
	uint32_t pll;
	uint32_t beforeMode, afterMode;
	uint32_t beforeOpmode, afterOpmode;
	uint32_t beforeUser, afterUser;
	uint32_t blockingRoot, blockingSel, blockingCmd;
	uint32_t stores, polls;
	uint64_t ownerWrites;
	bool stopped, alreadyStopped, timedOut, uncertain;
	const char *owner;
	const char *stage;
	const char *detail;
};

struct SweetDispPllRestartOp {
	uint32_t pll;
	uint32_t beforeMode, afterMode;
	uint32_t afterOpmode, afterUser;
	uint64_t rateHz;
	uint32_t stores, polls;
	uint64_t ownerWrites;
	bool locked, outputEnabled, timedOut, partial;
	const char *owner;
	const char *stage;
	const char *detail;
};

struct SweetDispPllDoor {
	const char *name;
	void *context;
	IOReturn (*queryPll)(void *context, uint32_t pll, SweetDispPllQuery *out);
	IOReturn (*stepPll)(void *context, uint32_t pll, uint32_t step,
	                    uint32_t cursor, SweetDispPllOp *op);
	uint64_t (*writes)(void *context);
	/* C5-08 optional trailing hooks (NULL on legacy pre-C5-08 mock doors;
	 * always populated by real IOQcomDispCC::publishPllHandoff). */
	IOReturn (*stopPll)(void *context, uint32_t pll, SweetDispPllStopOp *op);
	IOReturn (*startPll)(void *context, uint32_t pll, SweetDispPllRestartOp *op);
};

/* Single-owner publication: refuses a second owner with ExclusiveAccess.
 * Withdraw only retires the caller's own table and synchronizes with any
 * in-flight queryPll/stepPll/stopPll/startPll call before the owner unmaps. */
bool sweet_disp_pll_door_publish(const SweetDispPllDoor *door);
void sweet_disp_pll_door_withdraw(const SweetDispPllDoor *door);
const SweetDispPllDoor *sweet_disp_pll_door(void);
bool sweet_disp_pll_door_can_stop(void);

IOReturn sweet_disp_pll_door_query(uint32_t pll, SweetDispPllQuery *out);
IOReturn sweet_disp_pll_door_step(uint32_t pll, uint32_t step, uint32_t cursor,
                                  SweetDispPllOp *op);
IOReturn sweet_disp_pll_door_stop(uint32_t pll, SweetDispPllStopOp *op);
IOReturn sweet_disp_pll_door_start(uint32_t pll, SweetDispPllRestartOp *op);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_PLL_DOOR_H */
