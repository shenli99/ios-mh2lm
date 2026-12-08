/* SM8150 DISPCC backend: the C6-01 read-only registration candidate.
 *
 * Contract of this candidate, in one place:
 *  - It registers the display clock controller's identity and capability, and
 *    nothing else: two declared resources (the MDSS MDP branch and the RCG it
 *    selects from), each with the parent table, halt class, register-access
 *    dependency and supply domain the vendor tables declare. No rate, no
 *    parent selection and no gate state is claimed here, because this
 *    candidate has not read a single register.
 *  - It maps the vendor cc_base window once and validates the resolved
 *    physical address and the declared length against sm8150.dtsi
 *    (clock_dispcc reg = <0xaf00000 0x20000>, reg-names "cc_base"). The
 *    mapping is kept as the registration's resource handle and is released on
 *    stop. C6-01 derived no virtual base from it and read nothing; C6-02 does
 *    derive one, because a decode that never dereferences is a decode of
 *    nothing, and takes it only for the two offsets its decoder names. There
 *    is still no store anywhere in this translation unit, so "初始化写计数
 *    为零" stays a property of the code rather than a counter that could
 *    drift from it.
 *  - Reads happen only after mapWindow has accepted the address and the
 *    length, go through one bounded helper (alignment, offset+4 <= length, a
 *    single volatile load, then "dmb oshld" before the value is used), and are
 *    counted. A read that the bound refuses is a refusal, never a zero: the
 *    decoder returns NotReady and says so in the ring.
 *  - Reading is admitted because the display node reads these very registers
 *    on this board already: SweetMDSSClock reads CBCR 0x200c and the CMD/CFG
 *    pair at 0x20c8/0x20cc while it admits the MDP branch, and the device ring
 *    shows those raw values before this driver's listing runs. This backend
 *    therefore repeats an access the block's current owner performs every boot
 *    instead of claiming a new one, and its admission prerequisite on GCC is
 *    still declared and enforced by the provider for the write path.
 *  - Every access to the block depends on somebody else's branch: sm8150.dtsi
 *    gives dispcc clock-names "cfg_ahb_clk" / clocks <&clock_gcc
 *    GCC_DISP_AHB_CLK>, and the display driver checks DISPCC_AHB_CBCR before
 *    it touches the window. The descriptor declares that dependency on the GCC
 *    controller and the provider's admission enforces it, refusing the
 *    resource with detail=access while that controller is not registered: a
 *    clock whose registers cannot be reached is reported unavailable, never
 *    ready. The declaration is printed by start; it is deliberately not
 *    re-probed there, because a start-time probe would report boot order
 *    rather than the tree.
 *  - The MDP source's parents are the vendor disp_cc_parent_map_5: TCXO is a
 *    declared fixed source, the three PLL outputs are declared Unknown on
 *    purpose. This candidate publishes no PLL resource, and an unknown parent
 *    must make admission refuse instead of turning into a guessed Ready; the
 *    RCG's supply domain is CX because the vendor table gives it vdd_mm, while
 *    the branch declares no domain because its vendor entry has no vdd_class.
 *  - copyClockState answers Unsupported. Rate/parent/gate decode is C6-02's
 *    card, so QueryRate is not advertised either: a capability this candidate
 *    cannot honour is not claimed.
 *  - C5-01 publishes one power domain, the MDSS core GDSC, from this same
 *    window: its identity, the clock that must be on before its word may be
 *    read, and the state decoded from one read of GDSCR 0x3000.
 *  - C5-02 gives that one domain a switch. It is still the only writer of the
 *    window and still writes one word: the control word of this domain, with
 *    the software-collapse request cleared and every other bit left as the
 *    read found it, followed by a bounded wait for the block's own on-test.
 *    Nothing else gains a write path - no clock enable, no reset, no PLL start -
 *    and the domain is refused before any store when it is not one this side
 *    may switch: hardware control set, software override set, unknown supply,
 *    or a caller that arrives without the access clock on. A domain already on
 *    is not written at all, because a store that changes nothing would still be
 *    a claim that this boot made the state.
 *  - C5-03 adds the opposite direction to that same one word: the collapse
 *    request set, every other bit preserved, then the same bounded wait against
 *    the block's off-test. It also declares the one sharer this backend can see -
 *    the display service, which reads GDSCR itself and treats a collapsed domain
 *    as a refusal to admit any MDSS clock - so the provider can refuse a collapse
 *    while that user is live instead of trusting a caller's word. The backend
 *    still has no second write path and still stores at most one word per call. */
#ifndef IOQCOM_DISPCC_H
#define IOQCOM_DISPCC_H

#include "IOQcomClock.h"
#include "SweetDispBranchDoor.h"
#include "SweetDispPllDoor.h"
#include "SweetDispRcgDoor.h"
#include "SweetDispDomainDoor.h"
#include <IOKit/IOMemoryDescriptor.h>

#if defined(ARM64_BOARD_CONFIG_MH2LM)

/* The ADT ABI of this node: sweet,dispcc-abi 1 and the SoC variant word, the
 * same shape sweet,gcc carries. A tree that states neither is refused instead
 * of being treated as the only variant this driver knows. */
enum : uint32_t { kIOQcomDispAbi=1, kIOQcomDispVariantSm8150=0x8150 };

/* sm8150.dtsi: clock_dispcc reg = <0xaf00000 0x20000>. The 128 KiB window is
 * the vendor's own cc_base range (it covers GDSC 0x3000 and the RSCC block at
 * 0x4000 that the MDSS ledger reads); the display node maps the same pages, so
 * this backend holds a read-only identity copy rather than a second writer. */
enum : uint64_t {
	kIOQcomDispWindowPhysical=0x0af00000ULL,
	kIOQcomDispWindowLength=0x20000ULL,
};

/* Local IDs are this backend's identity space, not vendor clock IDs. The
 * branch is the resource a consumer will ask for; the RCG is published as its
 * parent so that parent is a real registration instead of an Unknown source
 * hiding at the top of the walk. */
enum : uint32_t {
	kIOQcomDispMdp=1,        /* disp_cc_mdss_mdp_clk, CBCR 0x200c */
	kIOQcomDispMdpSrc=2,     /* disp_cc_mdss_mdp_clk_src, RCG 0x20c8 */
	kIOQcomDispClockCount=2,
	/* C5-01: the MDSS core power domain, GDSCR 0x3000. It is a domain, not a
	 * clock, and its ID lives in its own space: asking this backend for a clock
	 * with this ID must fail exactly as asking for a domain with ID 1 does. */
	kIOQcomDispMdssCoreGdsc=3,
	kIOQcomDispDomainCount=1,
	/* C5-07: disp_cc_pll1 (Trion PLL at offset 0x1000). Lives in its own PLL
	 * identity space so clock/domain listings stay unchanged. */
	kIOQcomDispPll1=4,
	kIOQcomDispPllCount=1,
	/* C6-03: disp_cc_mdss_non_gdsc_ahb_clk (BRANCH_VOTED CBCR 0x4004). Lives
	 * in its own handoff identity space so C6-01/C6-02's two-clock listing
	 * stays unchanged while IOQcomDispCC takes single-writer ownership. */
	kIOQcomDispNonGdscAhb=5,
	/* C6-09: disp_cc_mdss_ahb_clk_src (RCG CMD 0x22bc / CFG 0x22c0). Lives
	 * in its own handoff identity space so C6-01/C6-02's two-clock listing
	 * stays unchanged while IOQcomDispCC takes single-writer ownership. */
	kIOQcomDispAhbSrc=6,
	/* C6-03b: DSI0 branch handoff IDs (branches 0 and 2..6; branch 1 reuses
	 * kIOQcomDispMdp=1). Live in the handoff identity space so C6-01/C6-02's
	 * two-clock listing stays unchanged while IOQcomDispCC takes single-writer
	 * ownership of all 7 DSI0 branches (mask 0x7f). */
	kIOQcomDispAhb=7,        /* branch 0: disp_cc_mdss_ahb_clk, CBCR 0x2080 */
	kIOQcomDispVsync=8,      /* branch 2: disp_cc_mdss_vsync_clk, CBCR 0x2024 */
	kIOQcomDispEsc0=9,       /* branch 3: disp_cc_mdss_esc0_clk, CBCR 0x2038 */
	kIOQcomDispByte0=10,     /* branch 4: disp_cc_mdss_byte0_clk, CBCR 0x2028 */
	kIOQcomDispByte0Intf=11, /* branch 5: disp_cc_mdss_byte0_intf_clk, CBCR 0x202c */
	kIOQcomDispPclk0=12,     /* branch 6: disp_cc_mdss_pclk0_clk, CBCR 0x2004 */
	/* C6-03c: remaining display RSC branch handoff IDs (branches 8..9), completing
	 * single-writer ownership of all 10 display branches (0..9, mask 0x3ff). */
	kIOQcomDispRsccAhb=13,   /* branch 8: disp_cc_mdss_rscc_ahb_clk, CBCR 0x400c */
	kIOQcomDispRsccVsync=14, /* branch 9: disp_cc_mdss_rscc_vsync_clk, CBCR 0x4008 */
};

/* The vendor register numbers these two identities name, kept here so the
 * ring, the descriptor and dispcc-sm8150.c can be reconciled without a reader
 * having to trust a comment. Nothing in this candidate dereferences them. */
enum : uint32_t {
	kIOQcomDispMdpEnableOffset=0x200c,
	kIOQcomDispMdpSrcCmdOffset=0x20c8,
	/* C5-01: GDSCR of the MDSS core domain. The same word the display driver
	 * reads and the only one it ever writes, at the same offset. */
	kIOQcomDispGdscrOffset=0x3000,
	/* C5-07: disp_cc_pll1 base offset inside DISPCC (dispcc-sm8150.c:301). */
	kIOQcomDispPll1Offset=0x1000,
	/* C6-03: disp_cc_mdss_non_gdsc_ahb_clk CBCR offset (BRANCH_VOTED). */
	kIOQcomDispNonGdscAhbOffset=kSweetDispBranchNonGdscAhbOffset,
	/* C6-09/C6-09b: disp_cc_mdss_ahb_clk_src & disp_cc_mdss_mdp_clk_src CMD/CFG offsets. */
	kIOQcomDispAhbCmdOffset=kSweetDispRcgAhbCmdOffset,
	kIOQcomDispAhbCfgOffset=kSweetDispRcgAhbCfgOffset,
	kIOQcomDispMdpSrcCfgOffset=kSweetDispRcgMdpCfgOffset,
};

/* C6-02: the field layout of the two registers above, transcribed from the
 * lineage tree's drivers/clk/qcom/clk-branch.h and clk-rcg2.c.
 *  - disp_cc_mdss_mdp_clk is a clk_branch2: enable is bit 0 of its CBCR and
 *    the halt status is bit 31, with halt_check BRANCH_HALT, so that bit is
 *    the hardware's own answer rather than a vote (BRANCH_VOTED, the shape
 *    0x201c has, would put the vote in bit 0).
 *  - disp_cc_mdss_mdp_clk_src declares mnd_width 0 and hid_width 5, so its CFG
 *    register carries a 5-bit hidden divider, a 3-bit selector at bit 8 and a
 *    mode field at bit 12 that its own decoder never reads (clk_rcg2 only
 *    computes mode inside "if (rcg->mnd_width)"). CFG_REG is CMD_REG + 4 and
 *    the rate is clk_rcg2_calc_rate's "parent * 2 / (hid + 1)" whenever the
 *    divider field is non-zero.
 * Nothing here is guessed: every constant is one the vendor decoder reads. */
enum : uint32_t {
	kIOQcomDispBranchEnable=1u<<0,
	kIOQcomDispBranchClockOff=1u<<31,
	kIOQcomDispCmdUpdate=1u<<0,
	kIOQcomDispCmdRootEn=1u<<1,
	kIOQcomDispCmdRootOff=1u<<31,
	kIOQcomDispCfgHiddenWidth=5,
	kIOQcomDispCfgSrcDivMask=(1u<<kIOQcomDispCfgHiddenWidth)-1u,
	kIOQcomDispCfgSrcSelShift=8,
	kIOQcomDispCfgSrcSelMask=0x7u,
	kIOQcomDispCfgModeShift=12,
	kIOQcomDispCfgModeMask=0x3u,
	kIOQcomDispCfgRegOffset=0x4,
};

/* The only parent rate this decoder can name without publishing a PLL: bi_tcxo,
 * the crystal every level of this tree divides down from, at the rate the
 * board's own ADT timebase-frequency states. A selector whose source is a
 * PLL_OUT stays Unknown, and Unknown is reported, not filled in. */
enum : uint64_t { kIOQcomDispXoHz=19200000ULL };

/* disp_cc_parent_map_5 has five entries and the descriptor table is four wide,
 * so the test-PLL source (P_CORE_BI_PLL_TEST_SE, selector 7) is deliberately
 * not declared: it is not a candidate for admission. The branch declares
 * exactly one parent, its own source, because clk_branch2 has no parent_map at
 * all - the parent of disp_cc_mdss_mdp_clk is spelled out in the vendor table
 * (CLK_SET_RATE_PARENT, clk_branch2_ops). */
enum : unsigned { kIOQcomDispMdpParents=1, kIOQcomDispMdpSrcVendorParents=5,
	kIOQcomDispMdpSrcParents=kIOQcomMaxParents };

/* The single source is the vendor RCG's vdd_class = &vdd_mm and its rate_max
 * table (VDD_MIN/VDD_LOWER/VDD_LOW). These are ceilings the vendor states, not
 * measured rates, and this candidate reports them as declarations only. */
enum : uint64_t {
	kIOQcomDispMdpSrcMinHz=19200000ULL,
	kIOQcomDispMdpSrcLowerHz=171428571ULL,
	kIOQcomDispMdpSrcLowHz=300000000ULL,
};

/* C5-01: the field layout of GDSCR, transcribed from the vendor gdsc header the
 * display driver itself is built against. Every field below is one the display
 * driver relies on: its on-test is "gdsc & 0x80000007 == 0x80000000", i.e. power
 * on and none of the three low bits, and its only write clears bit 0 to retract
 * the software collapse request. Nothing else in the word is interpreted. */
enum : uint32_t {
	kIOQcomGdscPowerOn=1u<<31,
	kIOQcomGdscSwOverride=1u<<2,
	kIOQcomGdscHwControl=1u<<1,
	kIOQcomGdscSwCollapse=1u<<0,
	/* The bits the block's own on-test looks at - SweetMDSS's `(gdsc&6u)` and
	 * `(gdsc&0x80000007u)!=0x80000000u` gates: the power bit set and the three
	 * switch bits clear is the only pattern this device calls on. */
	kIOQcomGdscOnMask=kIOQcomGdscPowerOn|kIOQcomGdscHwControl|
	 kIOQcomGdscSwOverride|kIOQcomGdscSwCollapse
};

/* C5-02: how long the one wait lasts. The GDSC's own completion is the power
 * bit with the switch bits clear, and the vendor leaves 1 ms per poll up to a
 * timeout it does not state; this candidate states its budget in polls and in
 * milliseconds so a ring reader can tell a fast transition from an exhausted
 * one, and it never extends the budget on a retry: an exhausted wait keeps the
 * store it already made and says so, rather than un-writing and retrying. */
enum : unsigned {
	kIOQcomGdscPollLimit=32,
	kIOQcomGdscPollSleepMs=1,
};

/* C5-07: Trion PLL register offsets, bit layout and verified disp_cc_pll1
 * configuration, transcribed from clk-alpha-pll.c and dispcc-sm8150.c (v2).
 * C5-07 never writes L/CAL_L/ALPHA/CONFIG_CTL; those constants verify that
 * the PLL arrived in its known stopped configuration before OPMODE=RUN. */
enum : uint32_t {
	kIOQcomTrionModeOffset=0x00,
	kIOQcomTrionLOffset=0x04,
	kIOQcomTrionCalLOffset=0x08,
	kIOQcomTrionUserCtlOffset=0x0c,
	kIOQcomTrionOpmodeOffset=0x38,
	kIOQcomTrionAlphaOffset=0x40,
	kIOQcomTrionOutCtrl=1u<<0,
	kIOQcomTrionResetN=1u<<2,
	kIOQcomTrionOfflineReq=1u<<7,
	kIOQcomTrionFsmEna=1u<<20,
	kIOQcomTrionFsmReset=1u<<21,
	kIOQcomTrionUpdate=1u<<22,
	kIOQcomTrionOfflineAck=1u<<28,
	kIOQcomTrionAckLatch=1u<<29,
	kIOQcomTrionActiveFlag=1u<<30,
	kIOQcomTrionLockDet=1u<<31,
	/* Bits that must all be clear in PLL_MODE for a stopped, non-FSM PLL
	 * (matches SweetMDSSCore.inc corePLLAdmissible). */
	kIOQcomTrionLiveMask=kIOQcomTrionLockDet|kIOQcomTrionActiveFlag|
	 kIOQcomTrionAckLatch|kIOQcomTrionOfflineAck|kIOQcomTrionUpdate|
	 kIOQcomTrionFsmReset|kIOQcomTrionFsmEna|kIOQcomTrionOfflineReq|
	 kIOQcomTrionOutCtrl,
	/* C5-08: Trion PLL_MODE bits that prove the PLL is live, outputting,
	 * updating or FSM-controlled. Excludes sticky Trion status bits (28..30)
	 * observed set on SM8150 hardware (0181: mode=0xd0800005) when checking
	 * configured STANDBY for stop/restart transitions. */
	kIOQcomTrionStandbyLiveMask=kIOQcomTrionLockDet|kIOQcomTrionUpdate|
	 kIOQcomTrionFsmReset|kIOQcomTrionFsmEna|kIOQcomTrionOfflineReq|
	 kIOQcomTrionOutCtrl,
	kIOQcomTrionOutMask=0x7u,
	kIOQcomTrionStandby=0u,
	kIOQcomTrionRun=1u,
	/* Verified SM8150-v2 disp_cc_pll1 parameters: 19.2 MHz * (0x1f + 0x4000/65536) = 600 MHz. */
	kIOQcomDispPll1ExpectedL=0x1fu,
	kIOQcomDispPll1ExpectedCal=0x44u,
	kIOQcomDispPll1ExpectedAlpha=0x4000u,
};
/* Vendor wait_for_pll() budget: 100 polls at 1 us. */
enum : unsigned {
	kIOQcomTrionLockPollLimit=100,
	kIOQcomTrionLockPollDelayUs=1,
};

/* The entry and this backend are independent IOServices and IOKit does not
 * order their start, so the provider is awaited for a bounded time and then
 * named once in a single refusal row. */
enum : unsigned { kIOQcomDispProviderWaitTries=200, kIOQcomDispProviderWaitMs=5 };

class IOQcomDispCC : public IOQcomClockController {
	OSDeclareDefaultStructors(IOQcomDispCC);
	/* One window, one owner: the registration's resource handle. base is the
	 * read-only view the C6-02 decoder takes from it; it is cleared by
	 * unmapWindow together with the mapping so a stale pointer cannot outlive
	 * the pages it names. */
	struct Window {
		uint64_t physical;      /* expected resolved PA (ADT ranges applied) */
		IOByteCount length;     /* observed length, reported as evidence */
		IOMemoryMap *map;       /* owned mapping, released on stop/free */
		const volatile uint32_t *base; /* read-only view, NULL until mapped */
	};
	Window fWindow;
	unsigned fReads, fReadFailures;
	/* C5-02: stores this backend has made, and the last value it wrote. Both
	 * start at zero and stay there unless a caller reached the transition path
	 * with every gate satisfied. */
	unsigned fWrites, fWriteFailures;
	uint32_t fLastWrite;
	/* C5-01: latched once, at this backend's first successful read of the
	 * domain. It is a fact about this side's history - the domain was already on
	 * when this side first looked, and this side has never voted on it - and not
	 * a claim about who powered it, which this driver cannot see. */
	bool fGdscSeen, fGdscInherited;
	/* C5-07: latched once OPMODE=RUN landed and a later stage (lock/output)
	 * failed. Never cleared until stop/restart so a partial start is never
	 * reported as stopped or releasable. */
	bool fPllPartial;
	bool fMapped;
	bool fRegistered;
	/* C6-03: single-writer handoff door published for migrated MDSS branch=7
	 * (disp_cc_mdss_non_gdsc_ahb_clk, 0x4004). Withdrawn before unmapWindow. */
	SweetDispBranchDoor fBranchDoor;
	bool fBranchDoorPublished;
	/* C6-08: single-writer handoff door published for disp_cc_pll1 (PLL1,
	 * base 0x1000). Withdrawn before unmapWindow. */
	SweetDispPllDoor fPllDoor;
	bool fPllDoorPublished;
	/* C6-09: single-writer handoff door published for disp_cc_mdss_ahb_clk_src
	 * (root=0, CMD 0x22bc / CFG 0x22c0). Withdrawn before unmapWindow. */
	SweetDispRcgDoor fRcgDoor;
	bool fRcgDoorPublished;
	/* C6-07: single-writer handoff door published for MDSS core GDSC (domain=0,
	 * GDSCR 0x3000, cc2:0x3). Withdrawn before unmapWindow. */
	SweetDispDomainDoor fDomainDoor;
	bool fDomainDoorPublished;
	bool validateProperties(IOService *provider);
	bool mapWindow(IOService *provider);
	void unmapWindow(void);
	void publishClocks(void);
	/* One bounded load. Refuses (and counts the refusal) rather than returning
	 * a zero for an offset outside the window or an unaligned one. */
	bool readRegister(uint32_t offset, uint32_t *value);
	/* C5-02. One bounded store, with the same offset/alignment/window guards as
	 * the load and a barrier after it. The count is the evidence: the ring
	 * prints it, so "this boot wrote the word" is a number and not a claim. */
	bool writeRegister(uint32_t offset, uint32_t value);
	/* C6-02. Both return Success with rateKnown=false when the registers are
	 * readable but the rate cannot be stated, and NotReady when they are not
	 * readable at all; each refused path names itself in phase=decode. */
	IOReturn decodeBranch(uint32_t localID, IOQcomClockState *state, const char *resource);
	IOReturn decodeSource(uint32_t localID, IOQcomClockState *state, const char *resource);
	/* C5-01. The domain's declared facts come from the table below, the same way
	 * the clock descriptors do; the state is the one read above, decoded into
	 * named bits. This backend never decides a verdict and never names a supply
	 * it has not declared. */
	void publishDomains(void);
	/* C5-07: publish the one Trion PLL descriptor at start (zero stores). */
	void publishPlls(void);
	/* C6-03: publish/withdraw single-writer branch handoff door (zero stores). */
	bool publishBranchHandoff(void);
	void withdrawBranchHandoff(void);
	static IOReturn handoffBranchVoteThunk(void *context,uint32_t branch,bool enable,
	 SweetDispBranchOp *op);
	static IOReturn handoffBranchQueryThunk(void *context,uint32_t branch,
	 SweetDispBranchQuery *out);
	static uint64_t handoffBranchWritesThunk(void *context);
	/* C6-08: publish/withdraw single-writer disp_cc_pll1 handoff door (zero stores). */
	bool publishPllHandoff(void);
	void withdrawPllHandoff(void);
	static IOReturn handoffPllQueryThunk(void *context,uint32_t pll,
	 SweetDispPllQuery *out);
	static IOReturn handoffPllStepThunk(void *context,uint32_t pll,uint32_t step,
	 uint32_t cursor,SweetDispPllOp *op);
	static IOReturn handoffPllStopThunk(void *context,uint32_t pll,
	 SweetDispPllStopOp *op);
	static IOReturn handoffPllStartThunk(void *context,uint32_t pll,
	 SweetDispPllRestartOp *op);
	static uint64_t handoffPllWritesThunk(void *context);
	bool dispPll1ChildrenIdle(uint32_t *blockingRoot,uint32_t *blockingSel,
	 uint32_t *blockingCmd,const char **detailOut);
	/* C6-09: publish/withdraw single-writer AHB RCG handoff door (zero stores). */
	bool publishRcgHandoff(void);
	void withdrawRcgHandoff(void);
	bool dispPll0Ready(uint64_t *rateHzOut);
	static IOReturn handoffRcgQueryThunk(void *context,uint32_t root,
	 SweetDispRcgQuery *out);
	static IOReturn handoffRcgStepThunk(void *context,uint32_t root,uint32_t step,
	 uint32_t parentSel,uint64_t targetHz,SweetDispRcgOp *op);
	static uint64_t handoffRcgWritesThunk(void *context);
	/* C6-07: publish/withdraw single-writer MDSS core GDSC handoff door (zero stores). */
	bool publishDomainHandoff(void);
	void withdrawDomainHandoff(void);
	static IOReturn handoffDomainQueryThunk(void *context,uint32_t domain,
	 SweetDispDomainQuery *out);
	static IOReturn handoffDomainHoldThunk(void *context,uint32_t domain,
	 bool allowCold,SweetDispDomainOp *op);
	static IOReturn handoffDomainCollapseThunk(void *context,uint32_t domain,
	 uint32_t stopped,uint32_t users,SweetDispDomainTransitionOp *op);
	static IOReturn handoffDomainPowerOnThunk(void *context,uint32_t domain,
	 SweetDispDomainTransitionOp *op);
	static uint64_t handoffDomainWritesThunk(void *context);
public:
	uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE;
	bool ownsHandoffClock(uint32_t localID) const APPLE_KEXT_OVERRIDE;
	IOReturn copyClockInfo(uint32_t localID,IOQcomClockInfo *info) APPLE_KEXT_OVERRIDE;
	IOReturn copyClockState(uint32_t localID,IOQcomClockState *state) APPLE_KEXT_OVERRIDE;
	bool copyClockName(uint32_t localID,char *buffer,unsigned size) APPLE_KEXT_OVERRIDE;
	/* C5-01: one domain, published read-only. Nothing in this class powers it
	 * on or off, and the capability word says so. */
	unsigned copyDomainIDs(uint32_t *ids,unsigned max) APPLE_KEXT_OVERRIDE;
	IOReturn copyDomainInfo(uint32_t localID,IOQcomDomainInfo *info) APPLE_KEXT_OVERRIDE;
	IOReturn copyDomainState(uint32_t localID,IOQcomDomainState *state) APPLE_KEXT_OVERRIDE;
	IOReturn powerDomainOn(uint32_t localID,IOQcomDomainPower *power) APPLE_KEXT_OVERRIDE;
	/* C5-03: the collapse, through the same bounded read/store helper and with
	 * the same one-word rule. `userClass` on the domain row is what makes this
	 * safe to publish: the provider refuses before this is reached while that
	 * service is live, so the function itself only has to be correct for a domain
	 * whose users are gone. */
	IOReturn powerDomainOff(uint32_t localID,IOQcomDomainPower *power) APPLE_KEXT_OVERRIDE;
	/* C5-07: Trion PLL query and start of an already-configured stopped PLL. */
	unsigned copyPllIDs(uint32_t *ids,unsigned max) APPLE_KEXT_OVERRIDE;
	IOReturn copyPllInfo(uint32_t localID,IOQcomPllInfo *info) APPLE_KEXT_OVERRIDE;
	IOReturn copyPllState(uint32_t localID,IOQcomPllState *state) APPLE_KEXT_OVERRIDE;
	IOReturn startPll(uint32_t localID,IOQcomPllStart *attempt) APPLE_KEXT_OVERRIDE;
	IOReturn stopPll(uint32_t localID,IOQcomPllStop *attempt) APPLE_KEXT_OVERRIDE;
	bool copyPllName(uint32_t localID,char *buffer,unsigned size) APPLE_KEXT_OVERRIDE;
	/* C6-03 / C6-03b / C6-03c / C6-10: read-only CBCR query and single-writer
	 * branch vote for migrated display branches (0..9). */
	IOReturn queryHandoffBranch(uint32_t branch,SweetDispBranchQuery *out);
	IOReturn voteHandoffBranch(uint32_t branch,bool enable,SweetDispBranchOp *op);
	/* C6-08 / C5-08: read-only query, bounded single-step execution, and
	 * controlled stop/restart for disp_cc_pll1 (PLL1, base 0x1000). */
	IOReturn queryHandoffPll(uint32_t pll,SweetDispPllQuery *out);
	IOReturn stepHandoffPll(uint32_t pll,uint32_t step,uint32_t cursor,
	 SweetDispPllOp *op);
	IOReturn stopHandoffPll(uint32_t pll,SweetDispPllStopOp *op);
	IOReturn startHandoffPll(uint32_t pll,SweetDispPllRestartOp *op);
	/* C6-09: read-only query and bounded single-step execution for
	 * disp_cc_mdss_ahb_clk_src (root=0, CMD 0x22bc / CFG 0x22c0). */
	IOReturn queryHandoffRcg(uint32_t root,SweetDispRcgQuery *out);
	IOReturn stepHandoffRcg(uint32_t root,uint32_t step,uint32_t parentSel,
	 uint64_t targetHz,SweetDispRcgOp *op);
	/* C6-07: read-only GDSCR query and single-writer HLOS non-collapse hold
	 * for the MDSS core GDSC (domain=0, GDSCR 0x3000, cc2:0x3). */
	IOReturn queryHandoffDomain(uint32_t domain,SweetDispDomainQuery *out);
	IOReturn holdHandoffDomain(uint32_t domain,bool allowCold,
	 SweetDispDomainOp *op);
	/* L1-3 / C5-03 / C5-02: gated single-writer GDSC collapse and cold
	 * power-on delegating to powerDomainOff()/powerDomainOn(). */
	IOReturn collapseHandoffDomain(uint32_t domain,uint32_t stopped,
	 uint32_t users,SweetDispDomainTransitionOp *op);
	IOReturn powerOnHandoffDomain(uint32_t domain,
	 SweetDispDomainTransitionOp *op);
	/* The decode's own tally, so a ring reader can tell "no clock was read"
	 * from "a clock was read and reported Unknown". */
	unsigned registerReads(void) const { return fReads; }
	unsigned registerReadFailures(void) const { return fReadFailures; }
	/* The write tally, printed on every power row so a reader does not have to
	 * believe the backend about whether it stored. */
	uint64_t registerWrites(void) const APPLE_KEXT_OVERRIDE { return fWrites; }
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* IOQCOM_DISPCC_H */
