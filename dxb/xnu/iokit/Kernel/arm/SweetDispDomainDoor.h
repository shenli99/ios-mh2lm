/* C6-07: single-writer handoff door for the MDSS core GDSC power domain
 * (domain=0, GDSCR 0x3000, IOQcomDispCC resource cc2:0x3).
 *
 * Mirrors SweetAppsDoor (C3-04), SweetDispBranchDoor (C6-03), SweetDispPllDoor
 * (C6-08) and SweetDispRcgDoor (C6-09): IOQcomDispCC publishes its execution
 * table once the DISPCC window is mapped and validated, and withdraws it under
 * the door lock before unmapping on stop.
 *
 * Scope boundary: transfers the existing MDSS CoreDomain / CoreDomainWait
 * HLOS non-collapse hold (gdsc & ~SW_COLLAPSE) and GDSCR status queries ONLY.
 * Does NOT add cold power-on or collapse/sleep paths, and does NOT force
 * unverified C5-02/C5-03 transitions.
 */
#ifndef SWEET_DISP_DOMAIN_DOOR_H
#define SWEET_DISP_DOMAIN_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

enum : uint32_t {
	kSweetDispDomainMdssCoreGdsc = 0u,
	kSweetDispDomainGdscrOffset = 0x3000u,
	kSweetDispGdscPowerOn = 1u << 31,
	kSweetDispGdscSwOverride = 1u << 2,
	kSweetDispGdscHwControl = 1u << 1,
	kSweetDispGdscSwCollapse = 1u << 0,
	kSweetDispGdscBoundaryMask = kSweetDispGdscHwControl | kSweetDispGdscSwOverride,
	kSweetDispGdscOnMask = kSweetDispGdscPowerOn | kSweetDispGdscBoundaryMask |
	                       kSweetDispGdscSwCollapse,
};

struct SweetDispDomainQuery {
	uint32_t domain;
	uint32_t gdscr;
	uint64_t ownerWrites;
	bool readable;
	bool powerOn;     /* PWR_ON bit 31 set */
	bool poweredOn;   /* (gdscr & 0x80000007u) == 0x80000000u */
	bool hwControl;   /* HW_CONTROL bit 1 set */
	bool swOverride;  /* SW_OVERRIDE bit 2 set */
	bool swCollapse;  /* SW_COLLAPSE bit 0 set */
	const char *owner;
	const char *detail;
};

struct SweetDispDomainOp {
	uint32_t domain;
	uint32_t offset;      /* DISPCC-relative register offset (0x3000) */
	uint32_t before;      /* GDSCR read before write */
	uint32_t want;        /* GDSCR written (before & ~SW_COLLAPSE) */
	uint32_t stores;      /* 1 iff hardware store executed; 0 on refusal */
	uint64_t ownerWrites; /* owner's cumulative write tally after call */
	bool allowCold;       /* false for production warm-only takeover */
	const char *owner;    /* published owner name ("IOQcomDispCC" / "none") */
	const char *stage;    /* "handoff" or "hold" */
	const char *detail;   /* static reason word */
};

struct SweetDispDomainTransitionOp {
	uint32_t domain;
	uint32_t offset;      /* DISPCC-relative register offset (0x3000) */
	uint32_t before;      /* GDSCR read before write */
	uint32_t want;        /* GDSCR written */
	uint32_t after;       /* GDSCR read after poll completion */
	uint32_t stores;      /* 1 iff hardware store executed; 0 on refusal */
	uint32_t polls;       /* bounded status poll count */
	uint32_t stopped;     /* quiesce contract mask (0xf on collapse) */
	uint32_t users;       /* live user count declared by caller (0 on collapse) */
	uint64_t ownerWrites; /* owner's cumulative write tally after call */
	bool powerOn;         /* final PWR_ON bit 31 observed */
	bool transitioned;    /* true iff store transitioned domain */
	bool completed;       /* true iff hardware reached target PWR_ON state */
	bool timedOut;        /* true iff poll exhausted after store */
	const char *owner;    /* published owner name ("IOQcomDispCC" / "none") */
	const char *stage;    /* "handoff", "quiesce", "collapse", or "power-on" */
	const char *detail;   /* static reason word */
};

struct SweetDispDomainDoor {
	const char *name;
	void *context;
	IOReturn (*queryDomain)(void *context, uint32_t domain,
	                        SweetDispDomainQuery *out);
	IOReturn (*holdDomain)(void *context, uint32_t domain, bool allowCold,
	                       SweetDispDomainOp *op);
	IOReturn (*collapseDomain)(void *context, uint32_t domain,
	                           uint32_t stopped, uint32_t users,
	                           SweetDispDomainTransitionOp *op);
	IOReturn (*powerOnDomain)(void *context, uint32_t domain,
	                          SweetDispDomainTransitionOp *op);
	uint64_t (*writes)(void *context);
};

bool sweet_disp_domain_door_publish(const SweetDispDomainDoor *door);
void sweet_disp_domain_door_withdraw(const SweetDispDomainDoor *door);
const SweetDispDomainDoor *sweet_disp_domain_door(void);

IOReturn sweet_disp_domain_door_query(uint32_t domain, SweetDispDomainQuery *out);
IOReturn sweet_disp_domain_door_hold(uint32_t domain, bool allowCold,
                                     SweetDispDomainOp *op);
IOReturn sweet_disp_domain_door_collapse(uint32_t domain, uint32_t stopped,
                                         uint32_t users,
                                         SweetDispDomainTransitionOp *op);
IOReturn sweet_disp_domain_door_power_on(uint32_t domain,
                                         SweetDispDomainTransitionOp *op);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_DOMAIN_DOOR_H */
