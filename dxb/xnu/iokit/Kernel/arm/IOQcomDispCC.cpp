/* SM8150 DISPCC backend: the C6-01 read-only registration candidate.
 *
 * What this file does, in order: map the one declared window, verify the
 * resolved physical address and the declared length against sm8150.dtsi,
 * register the controller, and publish two descriptors plus the access
 * prerequisite they both carry. C6-02 then added the read half: a bounded
 * load helper and the two decoders behind copyClockState. Every load in this
 * translation unit goes through that one helper and there is still no store,
 * so the card's "初始化写计数为零" is a property of the code rather than a
 * counter that could drift from it.
 *
 * Refusal attribution follows the card's own vocabulary: identity/property
 * failures are phase=register, window failures are phase=map, and the
 * cross-controller access prerequisite is phase=access.
 *
 * Nothing here is an opt-in: an image that carries the sweet,dispcc node gets
 * these rows, and an image that does not gets none of them. There is no write
 * gate to arm because there is no write path to gate. */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomDispCC.h"
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

#define super IOQcomClockController

OSDefineMetaClassAndStructors(IOQcomDispCC,IOQcomClockController);

enum : unsigned { kIOQcomLogBuf=40 };

/* A declared clock. parent[].localID carries, for fixed and unknown sources,
 * the RCG parent-map selector the C6-02 decoder will match against
 * CFG_SRC_SEL; it is never a clock identity and the admission walk ignores it
 * for those sources. */
struct DispClock {
	const char *name;
	uint32_t localID, kind, halt, capabilities, domain, accessDeps;
	unsigned parents;
	IOQcomClockParent parent[kIOQcomMaxParents];
	uint32_t offset;
	uint64_t corner[kIOQcomCornerCount];
	bool pinned;
};

/* Both entries are the vendor dispcc-sm8150.c declarations, and neither is a
 * guess:
 *  - disp_cc_mdss_mdp_clk is a clk_branch2 at CBCR 0x200c with one enable bit,
 *    halt_check BRANCH_HALT, no vdd_class (so no domain) and - unlike most
 *    branch clocks - an explicit parent, disp_cc_mdss_mdp_clk_src.
 *  - disp_cc_mdss_mdp_clk_src is the RCG at cmd_rcgr 0x20c8, hid_width 5,
 *    parent_map disp_cc_parent_map_5 and vdd_class vdd_mm (CX).
 *
 * The register-access prerequisite is declared on both because it belongs to
 * the block, not to one clock: sm8150.dtsi gives dispcc clock-names
 * "cfg_ahb_clk" from GCC_DISP_AHB_CLK, so no register in this window can be
 * read until GCC's branch is on. Declaring it makes the provider refuse the
 * resource with detail=access on a tree whose GCC controller is missing,
 * instead of handing out a handle into an unreachable window.
 *
 * capabilities carries QueryConfig only. QueryRate exists in the contract, and
 * this candidate deliberately does not claim it: copyClockState answers
 * Unsupported until C6-02 implements the decode, and advertising a rate this
 * backend cannot report would be exactly the "能力虚报" the card forbids. */
static const DispClock dispClocks[] = {
	{ "disp_cc_mdss_mdp_clk", kIOQcomDispMdp, kIOQcomClockBranch, kIOQcomHaltCheck,
	  kIOQcomCapQueryConfig, 0, 1u<<kIOQcomCCGCC, kIOQcomDispMdpParents,
	  {{kIOQcomSourceLocal,kIOQcomCCDispCC,kIOQcomDispMdpSrc}},
	  kIOQcomDispMdpEnableOffset, {0,0,0}, true },
	{ "disp_cc_mdss_mdp_clk_src", kIOQcomDispMdpSrc, kIOQcomClockRCG, kIOQcomHaltDelay,
	  kIOQcomCapQueryConfig, kIOQcomDomainCX, 1u<<kIOQcomCCGCC, kIOQcomDispMdpSrcParents,
	  {{kIOQcomSourceXO,0,0},          /* P_BI_TCXO,            sel 0 */
	   {kIOQcomSourceUnknown,0,1},     /* P_DISP_CC_PLL0_OUT_MAIN, sel 1 */
	   {kIOQcomSourceUnknown,0,4},     /* P_DISP_CC_PLL1_OUT_MAIN, sel 4 */
	   {kIOQcomSourceUnknown,0,5}},    /* P_DISP_CC_PLL1_OUT_EVEN, sel 5 */
	  kIOQcomDispMdpSrcCmdOffset,
	  {kIOQcomDispMdpSrcMinHz,kIOQcomDispMdpSrcLowerHz,kIOQcomDispMdpSrcLowHz}, false },
};

static const DispClock *
dispEntry(uint32_t localID)
{
	for (unsigned i=0;i<sizeof dispClocks/sizeof dispClocks[0];i++) {
		if (dispClocks[i].localID==localID) return &dispClocks[i];
	}
	return NULL;
}

/* C5-01. A declared power domain, held to the same rule as a declared clock:
 * every field is one the vendor table or the block's wiring states, and the
 * capability word is what this candidate can honour today.
 *  - The domain is the MDSS core GDSC at 0x3000. It is not this driver's to
 *    switch: owned=false says so, and the provider prints it rather than
 *    inferring ownership from the fact that a state can be read.
 *  - Its supply is CX because the block is in the MM rail; the enum carries one
 *    rail and this is it.
 *  - Its access prerequisite is GCC's disp_cc_ahb_clk, local ID 1 of the GCC
 *    controller: the same branch the two clock rows above declare, spelled the
 *    same way. The domain is declared here so the provider can refuse a query
 *    on a tree whose GCC controller is missing - a domain query is a read of
 *    this window and needs exactly the same gate. */
struct DispDomain {
	uint32_t localID, offset, capabilities, domain, accessController, accessLocalID;
	bool owned;
	/* C5-03: the service class that uses this domain without asking this API.
	 * The display driver reads GDSCR on this board before it admits any MDSS
	 * clock, so while that service is live the domain has a user no quiesce
	 * declaration from a clock consumer could account for. NULL = none known. */
	const char *userClass;
};

static const DispDomain dispDomains[] = {
	/* C5-02 adds the power capability and, with it, the ownership claim: this
	 * backend now holds the switch of this one domain, so `owned` is what the
	 * provider checks before it lets anything be switched. The two facts are
	 * published together on purpose - a candidate that claimed the switch while
	 * offering no transition, or offered the transition while declaring itself
	 * unowned, would be describing two different drivers. */
	{ kIOQcomDispMdssCoreGdsc, kIOQcomDispGdscrOffset,
	  kIOQcomDomainCapQueryState|kIOQcomDomainCapPowerOn|kIOQcomDomainCapPowerOff,
	  kIOQcomDomainCX, kIOQcomCCGCC, 1, true, "SweetMDSS" },
};

static const DispDomain *
dispDomainEntry(uint32_t localID)
{
	for (unsigned i=0;i<sizeof dispDomains/sizeof dispDomains[0];i++) {
		if (dispDomains[i].localID==localID) return &dispDomains[i];
	}
	return NULL;
}

/* C5-07: one Trion PLL in the already-mapped DISPCC window: disp_cc_pll1 at
 * offset 0x1000 (600 MHz verified config: L=0x1f, CAL_L=0x44, ALPHA=0x4000).
 * SweetMDSSCore.inc still owns DISPCC PLL0/PLL1 until C6-08, so userClass names
 * "SweetMDSS" and keeps live display boots from racing the core bring-up. */
struct DispPll {
	const char *name;
	uint32_t localID, kind, offset, capabilities, domain;
	uint32_t accessController, accessLocalID;
	uint64_t parentHz;
	uint32_t expectedL, expectedCal, expectedAlpha;
	bool owned;
	const char *userClass;
};

static const DispPll dispPlls[] = {
	{ "disp_cc_pll1", kIOQcomDispPll1, kIOQcomPllTrion, kIOQcomDispPll1Offset,
	  kIOQcomPllCapQueryState|kIOQcomPllCapStart|kIOQcomPllCapStop, kIOQcomDomainCX,
	  kIOQcomCCGCC, 1, kIOQcomDispXoHz, kIOQcomDispPll1ExpectedL,
	  kIOQcomDispPll1ExpectedCal, kIOQcomDispPll1ExpectedAlpha, true,
	  "SweetMDSS" },
};

static const DispPll *
dispPllEntry(uint32_t localID)
{
	for (unsigned i=0;i<sizeof dispPlls/sizeof dispPlls[0];i++) {
		if (dispPlls[i].localID==localID) return &dispPlls[i];
	}
	return NULL;
}

/* Vendor alpha_pll_calc_rate() for TRION_PLL (16-bit fractional alpha):
 * configured rate derived from L and ALPHA, never a measured frequency. */
static uint64_t
trionCalcRate(uint64_t parentHz,uint32_t lVal,uint32_t alphaVal)
{
	if (!parentHz||!lVal) return 0;
	uint64_t alpha=alphaVal&0xffffu;
	return parentHz*(uint64_t)lVal+((parentHz*alpha)>>16);
}

/* planID=C6 rows name the controller as "dispcc" and a resource exactly as the
 * provider spells one, "cc2:0x<localID>": a reader has to be able to join the
 * C1 row for a clock to the C6 row that introduced it, and two spellings for
 * one clock would make that a guess. */
static void
dispResource(char *buffer,unsigned size,uint32_t localID)
{
	if (localID) snprintf(buffer,size,"cc%u:0x%x",(unsigned)kIOQcomCCDispCC,localID);
	else snprintf(buffer,size,"dispcc");
}

bool
IOQcomDispCC::validateProperties(IOService *provider)
{
	if (!provider) return false;
	/* Identity first: an ABI this driver does not know means the node was
	 * written for a different candidate, and mapping its window to find out
	 * how different would be the wrong order. */
	OSData *abi=OSDynamicCast(OSData,provider->getProperty("sweet,dispcc-abi"));
	if (!abi||abi->getLength()!=4||memcmp(abi->getBytesNoCopy(),"\1\0\0\0",4)) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=%d detail=missing-dispcc-abi\n",
		 kIOReturnBadArgument);
		return false;
	}
	OSData *variant=OSDynamicCast(OSData,provider->getProperty("sweet,dispcc-variant"));
	if (!variant||variant->getLength()!=4) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=%d detail=missing-variant\n",
		 kIOReturnBadArgument);
		return false;
	}
	uint32_t observed=0;
	memcpy(&observed,variant->getBytesNoCopy(),4);
	if (observed!=kIOQcomDispVariantSm8150) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=%d detail=variant-mismatch observed=%#x required=%#x\n",
		 kIOReturnUnsupported,observed,(unsigned)kIOQcomDispVariantSm8150);
		return false;
	}
	return true;
}

/* The mapping is the whole resource claim of this candidate: it proves the
 * firmware translated this node's reg to the controller the vendor tree names,
 * and it is the handle registration hands back to stop. The read-only view is
 * taken here and only here, after both the address and the length have been
 * accepted, so no decode can reach a window this driver did not validate. */
bool
IOQcomDispCC::mapWindow(IOService *provider)
{
	fWindow.physical=kIOQcomDispWindowPhysical;
	fWindow.length=0;
	fWindow.map=provider?provider->mapDeviceMemoryWithIndex(0):NULL;
	if (!fWindow.map) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=map result=%d detail=window-absent\n",
		 kIOReturnNotReady);
		return false;
	}
	uint64_t observed=fWindow.map->getPhysicalAddress();
	uint64_t length=fWindow.map->getLength();
	if (observed!=kIOQcomDispWindowPhysical) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=map result=%d detail=address-mismatch observed=%#llx required=%#llx\n",
		 kIOReturnBadArgument,(unsigned long long)observed,
		 (unsigned long long)kIOQcomDispWindowPhysical);
		return false;
	}
	if (length<kIOQcomDispWindowLength) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=map result=%d detail=length-short observed=%#llx required=%#llx\n",
		 kIOReturnBadArgument,(unsigned long long)length,
		 (unsigned long long)kIOQcomDispWindowLength);
		return false;
	}
	fWindow.length=length;
	/* The mapping is created at offset 0 of the declared range, so the view
	 * starts at the window base and every decode offset below is a vendor
	 * cc_base offset, not a page-relative one. */
	fWindow.base=(const volatile uint32_t *)fWindow.map->getVirtualAddress();
	if (!fWindow.base) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=map result=%d detail=base-absent\n",
		 kIOReturnNotReady);
		return false;
	}
	/* view= is a boolean, not an address: the ring records that the view of the
	 * window exists, and the address itself would be neither evidence nor
	 * stable enough to compare across boots. Since C5-02 the view carries both
	 * directions of access: the decode's loads and the one domain store. */
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=dispcc phase=map result=0 physical=%#llx length=%#llx view=%d\n",
	 (unsigned long long)kIOQcomDispWindowPhysical,(unsigned long long)length,1);
	return true;
}

void
IOQcomDispCC::unmapWindow(void)
{
	OSSafeReleaseNULL(fWindow.map);
	fWindow.base=NULL;
	fWindow.length=0;
	fMapped=false;
}

/* C6-02, the only load in this file. The two guards that matter are the ones
 * the compiler cannot supply: the offset must be word aligned and the last
 * byte of the load must still be inside the validated window. A refusal is
 * counted and reported by the caller, never turned into a zero value that a
 * decoder would then interpret as a real register. */
bool
IOQcomDispCC::readRegister(uint32_t offset,uint32_t *value)
{
	if (!value) return false;
	const volatile uint32_t *base=fWindow.base;
	if (!base||(offset&3u)||(uint64_t)offset+sizeof(uint32_t)>fWindow.length) {
		fReadFailures++;
		return false;
	}
	uint32_t observed=*(const volatile uint32_t *)(base+offset/sizeof(uint32_t));
	__asm__ volatile("dmb oshld" ::: "memory");
	fReads++;
	*value=observed;
	return true;
}

/* C5-02, the only store in this file and the only one this controller will ever
 * make. It is bounded exactly like the load: the offset must be word aligned and
 * the whole word must be inside the window that was validated at map time, so a
 * table entry with a bad offset turns into a counted refusal instead of a write
 * to whatever follows the window. The barrier completes the store before the
 * caller's next load, which is what makes the wait that follows read the effect
 * of this write rather than the state before it. */
bool
IOQcomDispCC::writeRegister(uint32_t offset,uint32_t value)
{
	const volatile uint32_t *base=fWindow.base;
	if (!base||(offset&3u)||(uint64_t)offset+sizeof(uint32_t)>fWindow.length) {
		fWriteFailures++;
		return false;
	}
	*(volatile uint32_t *)((uintptr_t)base+offset)=value;
	__asm__ volatile("dmb oshst" ::: "memory");
	fWrites++;
	fLastWrite=value;
	return true;
}

/* The access prerequisite is declared, not probed, and that is deliberate:
 * the entry publishes itself and the GCC controller starts when IOKit gets to
 * it, so a probe in this backend's start would report whatever the boot order
 * happened to be - a false "dependency absent" on the exact boot where the
 * dependency was a few milliseconds late. The provider owns the check: every
 * admission of either resource walks accessDeps and refuses with
 * detail=access, and the C1 listing prints the verdict in deps/depReason once
 * both controllers are up. This candidate therefore prints the declaration it
 * ships and leaves enforcement where it already lives. */
void
IOQcomDispCC::publishClocks(void)
{
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=dispcc phase=access result=0 declared=cc%u:0x0 bit=%#x gate=admission\n",
	 (unsigned)kIOQcomCCGCC,(unsigned)(1u<<kIOQcomCCGCC));
	for (unsigned i=0;i<sizeof dispClocks/sizeof dispClocks[0];i++) {
		char resource[kIOQcomLogBuf];
		dispResource(resource,sizeof resource,dispClocks[i].localID);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=dispcc phase=clock kind=%u halt=%u caps=%#x parents=%u domain=%#x access=%#x offset=%#x pinned=%u\n",
		 resource,dispClocks[i].kind,dispClocks[i].halt,dispClocks[i].capabilities,
		 dispClocks[i].parents,dispClocks[i].domain,dispClocks[i].accessDeps,
		 dispClocks[i].offset,dispClocks[i].pinned?1:0);
	}
}

/* C5-01. The declaration row only. It prints the domain's own table entry and
 * the gate it depends on, in the same hex spelling the C6 clock rows use for
 * declarations, so the field a reader compares is the field that was declared -
 * the resolved name of the supply and the verdict belong to the provider's query
 * row, which is the row that knows whether the gate was satisfied at the time. */
void
IOQcomDispCC::publishDomains(void)
{
	for (unsigned i=0;i<sizeof dispDomains/sizeof dispDomains[0];i++) {
		char resource[kIOQcomLogBuf];
		dispResource(resource,sizeof resource,dispDomains[i].localID);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s owner=dispcc phase=domain-publish result=0 gdscr=%#x caps=%#x supply=%#x access=cc%u:0x%x owned=%u writes=%llu\n",
		 resource,dispDomains[i].offset,dispDomains[i].capabilities,
		 dispDomains[i].domain,dispDomains[i].accessController,
		 dispDomains[i].accessLocalID,dispDomains[i].owned?1:0,
		 (unsigned long long)fWrites);
	}
}

void
IOQcomDispCC::publishPlls(void)
{
	for (unsigned i=0;i<sizeof dispPlls/sizeof dispPlls[0];i++) {
		char resource[kIOQcomLogBuf];
		dispResource(resource,sizeof resource,dispPlls[i].localID);
		SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s owner=dispcc phase=pll-publish result=0 kind=trion offset=%#x caps=%#x supply=%#x access=cc%u:0x%x owned=%u writes=%llu\n",
		 resource,dispPlls[i].offset,dispPlls[i].capabilities,
		 dispPlls[i].domain,dispPlls[i].accessController,
		 dispPlls[i].accessLocalID,dispPlls[i].owned?1:0,
		 (unsigned long long)fWrites);
	}
}

/* ----------------------------------- C6-03 / C6-03b branch handoff (0..7) */

struct DispHandoffBranch {
	uint32_t branch, localID, offset;
	bool voted;
};

/* Migrated display clock branches exclusively owned by IOQcomDispCC (all 10, 0..9):
 *  - C6-03b (branches 0..6, mask=0x7f): all 7 DSI0 branches (BRANCH_HALT)
 *  - C6-03  (branch 7): disp_cc_mdss_non_gdsc_ahb_clk (0x4004, BRANCH_VOTED)
 *  - C6-03c (branches 8..9, mask=0x300): disp_cc_mdss_rscc_{ahb,vsync}_clk (BRANCH_HALT) */
static const DispHandoffBranch dispHandoffBranches[] = {
	{ kSweetDispBranchAhb,        kIOQcomDispAhb,        kSweetDispBranchAhbOffset,        false },
	{ kSweetDispBranchMdp,        kIOQcomDispMdp,        kSweetDispBranchMdpOffset,        false },
	{ kSweetDispBranchVsync,      kIOQcomDispVsync,      kSweetDispBranchVsyncOffset,      false },
	{ kSweetDispBranchEsc0,       kIOQcomDispEsc0,       kSweetDispBranchEsc0Offset,       false },
	{ kSweetDispBranchByte0,      kIOQcomDispByte0,      kSweetDispBranchByte0Offset,      false },
	{ kSweetDispBranchByte0Intf,  kIOQcomDispByte0Intf,  kSweetDispBranchByte0IntfOffset,  false },
	{ kSweetDispBranchPclk0,      kIOQcomDispPclk0,      kSweetDispBranchPclk0Offset,      false },
	{ kSweetDispBranchNonGdscAhb, kIOQcomDispNonGdscAhb, kSweetDispBranchNonGdscAhbOffset, true  },
	{ kSweetDispBranchRsccAhb,    kIOQcomDispRsccAhb,    kSweetDispBranchRsccAhbOffset,    false },
	{ kSweetDispBranchRsccVsync,  kIOQcomDispRsccVsync,  kSweetDispBranchRsccVsyncOffset,  false },
};

static const DispHandoffBranch *
findHandoffBranch(uint32_t branch)
{
	for (unsigned i=0;i<sizeof dispHandoffBranches/sizeof dispHandoffBranches[0];i++) {
		if (dispHandoffBranches[i].branch==branch) return &dispHandoffBranches[i];
	}
	return NULL;
}

IOReturn
IOQcomDispCC::handoffBranchVoteThunk(void *context,uint32_t branch,bool enable,
 SweetDispBranchOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->voteHandoffBranch(branch,enable,op);
}

IOReturn
IOQcomDispCC::handoffBranchQueryThunk(void *context,uint32_t branch,
 SweetDispBranchQuery *out)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->queryHandoffBranch(branch,out);
}

uint64_t
IOQcomDispCC::handoffBranchWritesThunk(void *context)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	return self?self->registerWrites():0ULL;
}

bool
IOQcomDispCC::publishBranchHandoff(void)
{
	fBranchDoor.name="IOQcomDispCC";
	fBranchDoor.context=this;
	fBranchDoor.voteBranch=IOQcomDispCC::handoffBranchVoteThunk;
	fBranchDoor.writes=IOQcomDispCC::handoffBranchWritesThunk;
	fBranchDoor.queryBranch=IOQcomDispCC::handoffBranchQueryThunk;
	if (!sweet_disp_branch_door_publish(&fBranchDoor)) {
		memset(&fBranchDoor,0,sizeof fBranchDoor);
		fBranchDoorPublished=false;
		return false;
	}
	fBranchDoorPublished=true;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispNonGdscAhb);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s owner=dispcc phase=branch-handoff result=0 branch=%u cbcr=%#x mode=voted writes=%llu\n",
	 resource,(unsigned)kSweetDispBranchNonGdscAhb,
	 (unsigned)kIOQcomDispNonGdscAhbOffset,(unsigned long long)fWrites);
	dispResource(resource,sizeof resource,kIOQcomDispAhb);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s owner=dispcc phase=dsi-branch-handoff result=0 mask=%#x branches=%u mode=halt writes=%llu\n",
	 resource,(unsigned)kSweetDispBranchDsiMask,
	 (unsigned)kSweetDispBranchDsiCount,(unsigned long long)fWrites);
	dispResource(resource,sizeof resource,kIOQcomDispRsccAhb);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s owner=dispcc phase=rsc-branch-handoff result=0 mask=%#x branches=%u mode=halt writes=%llu\n",
	 resource,(unsigned)kSweetDispBranchRscMask,
	 (unsigned)kSweetDispBranchRscCount,(unsigned long long)fWrites);
	return true;
}

void
IOQcomDispCC::withdrawBranchHandoff(void)
{
	if (!fBranchDoorPublished) return;
	sweet_disp_branch_door_withdraw(&fBranchDoor);
	fBranchDoorPublished=false;
	memset(&fBranchDoor,0,sizeof fBranchDoor);
}

/* C6-10: read-only CBCR query for migrated display branches (0..9), zero stores. */
IOReturn
IOQcomDispCC::queryHandoffBranch(uint32_t branch,SweetDispBranchQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->branch=branch;
	out->owner="IOQcomDispCC";
	out->ownerWrites=fWrites;
	const DispHandoffBranch *entry=findHandoffBranch(branch);
	if (!entry) {
		out->detail="branch-not-owned";
		return kIOReturnNotFound;
	}
	out->offset=entry->offset;
	if (!fRegistered||!fMapped||!fWindow.base) {
		out->detail="window-absent";
		return kIOReturnNotReady;
	}
	uint32_t cbcr=0;
	if (!readRegister(entry->offset,&cbcr)) {
		out->detail="read-refused";
		return kIOReturnNotReady;
	}
	out->cbcr=cbcr;
	out->readable=true;
	out->enabled=(cbcr&1u)!=0;
	out->clockOff=(cbcr&0x80000000u)!=0;
	out->detail="queried";
	return kIOReturnSuccess;
}

/* C6-03 / C6-03b single-writer execution for migrated display branches (0..7).
 * Every load goes through the bounded load helper and the single store goes
 * through the bounded store helper, preserving all unrelated CBCR bits and
 * returning the immediate post-write readback word as diagnostic evidence. */
IOReturn
IOQcomDispCC::voteHandoffBranch(uint32_t branch,bool enable,SweetDispBranchOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->branch=branch;
	op->enable=enable;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	char resource[kIOQcomLogBuf];
	const DispHandoffBranch *entry=findHandoffBranch(branch);
	if (!entry) {
		dispResource(resource,sizeof resource,kIOQcomDispNonGdscAhb);
		op->stage="handoff";
		op->detail="branch-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=branch-write result=%d stage=handoff detail=branch-not-owned branch=%u writes=%llu\n",
		 resource,kIOReturnNotFound,branch,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	dispResource(resource,sizeof resource,entry->localID);
	const char *phase=entry->voted?"branch-write":"dsi-branch-write";
	if (entry->branch>=kSweetDispBranchRsccAhb) phase="rsc-branch-write";
	op->offset=entry->offset;
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="handoff";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=%s result=%d stage=handoff detail=window-absent branch=%u writes=%llu\n",
		 resource,phase,kIOReturnNotReady,branch,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	uint32_t before=0;
	if (!readRegister(entry->offset,&before)) {
		op->stage="write";
		op->detail="read-refused";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=%s result=%d stage=write detail=read-refused branch=%u writes=%llu\n",
		 resource,phase,kIOReturnNotReady,branch,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	const uint32_t want=enable?(before|kIOQcomDispBranchEnable)
	                          :(before&~kIOQcomDispBranchEnable);
	op->before=before;
	op->want=want;
	if (!writeRegister(entry->offset,want)) {
		op->stage="write";
		op->detail="write-refused";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=%s result=%d stage=write detail=write-refused branch=%u writes=%llu\n",
		 resource,phase,kIOReturnNotReady,branch,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	op->stores=1u;
	op->ownerWrites=fWrites;
	op->physicalAddress=fWindow.physical+entry->offset;
	uint32_t immediate=0;
	if (readRegister(entry->offset,&immediate)) {
		op->immediate=immediate;
		op->immediateValid=true;
	}
	op->stage="completion";
	op->detail=entry->voted?(enable?"voted-enable":"voted-disable")
	                       :(enable?"branch-enable":"branch-disable");
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=%s result=0 branch=%u cbcr=%#x enable=%u before=%#x want=%#x immediate=%#x stores=%u writes=%llu\n",
	 resource,phase,branch,(unsigned)entry->offset,enable?1u:0u,
	 before,want,op->immediate,op->stores,(unsigned long long)fWrites);
	return kIOReturnSuccess;
}

/* ------------------------------------------- C6-08 disp_cc_pll1 handoff (0x1000) */

struct DispPllConfigStep {
	uint32_t offset, value, setMask, clearMask;
};

/* SM8150-v2 Trion configuration sequence for disp_cc_pll1 (600 MHz: L=0x1f,
 * CAL_L=0x44, ALPHA=0x4000). Reuses the verified SweetMDSSCore.inc sequence
 * verbatim without touching v1 TEST_CTL_HI (0x24..0x2c) or adding frequencies. */
static const DispPllConfigStep dispPll1Config[kSweetDispPll1ConfigSteps] = {
	{ 0x04u, kIOQcomDispPll1ExpectedL,     0u,                 0u },
	{ 0x08u, kIOQcomDispPll1ExpectedCal,   0u,                 0u },
	{ 0x40u, kIOQcomDispPll1ExpectedAlpha, 0u,                 0u },
	{ 0x18u, 0x20485699u,                  0u,                 0u },
	{ 0x1cu, 0x2267u,                      0u,                 0u },
	{ 0x20u, 0x24u,                        0u,                 0u },
	{ 0x10u, 0x805u,                       0u,                 0u },
	{ 0x14u, 0xd0u,                        0u,                 0u },
	{ 0x00u, 0u,                           1u<<23,             0u },
	{ 0x00u, 0u,                           0u,                 kIOQcomTrionOutCtrl },
	{ 0x38u, kIOQcomTrionStandby,          0u,                 0u },
	{ 0x00u, 0u,                           kIOQcomTrionResetN, 0u },
};

IOReturn
IOQcomDispCC::handoffPllQueryThunk(void *context,uint32_t pll,SweetDispPllQuery *out)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->queryHandoffPll(pll,out);
}

IOReturn
IOQcomDispCC::handoffPllStepThunk(void *context,uint32_t pll,uint32_t step,
 uint32_t cursor,SweetDispPllOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->stepHandoffPll(pll,step,cursor,op);
}

IOReturn
IOQcomDispCC::handoffPllStopThunk(void *context,uint32_t pll,SweetDispPllStopOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->stopHandoffPll(pll,op);
}

IOReturn
IOQcomDispCC::handoffPllStartThunk(void *context,uint32_t pll,SweetDispPllRestartOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->startHandoffPll(pll,op);
}

uint64_t
IOQcomDispCC::handoffPllWritesThunk(void *context)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	return self?self->registerWrites():0ULL;
}

/* C5-08: verify all four SM8150 DISPCC RCGs whose parent map includes
 * disp_cc_pll1_out_main (sel=4) or disp_cc_pll1_out_even (sel=5) have left
 * PLL1 (and AHB RCG has no pending update) before stopping disp_cc_pll1. */
bool
IOQcomDispCC::dispPll1ChildrenIdle(uint32_t *blockingRoot,uint32_t *blockingSel,
 uint32_t *blockingCmd,const char **detailOut)
{
	static const uint32_t kPll1Roots[4]={ 0x22bcu, 0x22a4u, 0x20c8u, 0x20e0u };
	if (blockingRoot) *blockingRoot=0;
	if (blockingSel) *blockingSel=0;
	if (blockingCmd) *blockingCmd=0;
	if (detailOut) *detailOut="children-idle";
	for (unsigned i=0;i<4u;i++) {
		uint32_t cmd=0,cfg=0;
		if (!readRegister(kPll1Roots[i],&cmd)||
		 !readRegister(kPll1Roots[i]+kIOQcomDispCfgRegOffset,&cfg)) {
			if (blockingRoot) *blockingRoot=kPll1Roots[i];
			if (detailOut) *detailOut="child-read-refused";
			return false;
		}
		const uint32_t sel=(cfg>>kIOQcomDispCfgSrcSelShift)&kIOQcomDispCfgSrcSelMask;
		if (sel==4u||sel==5u) {
			if (blockingRoot) *blockingRoot=kPll1Roots[i];
			if (blockingSel) *blockingSel=sel;
			if (blockingCmd) *blockingCmd=cmd;
			if (detailOut) *detailOut="child-using-pll";
			return false;
		}
		if (kPll1Roots[i]==kIOQcomDispAhbCmdOffset&&(cmd&0xf1u)) {
			if (blockingRoot) *blockingRoot=kPll1Roots[i];
			if (blockingSel) *blockingSel=sel;
			if (blockingCmd) *blockingCmd=cmd;
			if (detailOut) *detailOut="child-update-pending";
			return false;
		}
	}
	return true;
}

bool
IOQcomDispCC::publishPllHandoff(void)
{
	fPllDoor.name="IOQcomDispCC";
	fPllDoor.context=this;
	fPllDoor.queryPll=IOQcomDispCC::handoffPllQueryThunk;
	fPllDoor.stepPll=IOQcomDispCC::handoffPllStepThunk;
	fPllDoor.writes=IOQcomDispCC::handoffPllWritesThunk;
	fPllDoor.stopPll=IOQcomDispCC::handoffPllStopThunk;
	fPllDoor.startPll=IOQcomDispCC::handoffPllStartThunk;
	if (!sweet_disp_pll_door_publish(&fPllDoor)) {
		memset(&fPllDoor,0,sizeof fPllDoor);
		fPllDoorPublished=false;
		return false;
	}
	fPllDoorPublished=true;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispPll1);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s owner=dispcc phase=pll-handoff result=0 pll=%u base=%#x target-hz=%llu writes=%llu\n",
	 resource,(unsigned)kSweetDispPll1,(unsigned)kIOQcomDispPll1Offset,
	 (unsigned long long)trionCalcRate(kIOQcomDispXoHz,kIOQcomDispPll1ExpectedL,
	  kIOQcomDispPll1ExpectedAlpha),
	 (unsigned long long)fWrites);
	return true;
}

void
IOQcomDispCC::withdrawPllHandoff(void)
{
	if (!fPllDoorPublished) return;
	sweet_disp_pll_door_withdraw(&fPllDoor);
	fPllDoorPublished=false;
	memset(&fPllDoor,0,sizeof fPllDoor);
}

IOReturn
IOQcomDispCC::queryHandoffPll(uint32_t pll,SweetDispPllQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->pll=pll;
	out->owner="IOQcomDispCC";
	out->ownerWrites=fWrites;
	if (pll!=kSweetDispPll0&&pll!=kSweetDispPll1) {
		out->detail="pll-not-owned";
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		out->detail="window-absent";
		return kIOReturnNotReady;
	}
	const bool isPll0=(pll==kSweetDispPll0);
	const uint32_t baseOff=isPll0?kSweetDispPll0BaseOffset:kIOQcomDispPll1Offset;
	const uint32_t wantL=isPll0?0x47u:kIOQcomDispPll1ExpectedL;
	const uint32_t wantAlpha=isPll0?0xe000u:kIOQcomDispPll1ExpectedAlpha;
	uint32_t mode=0,lVal=0,calVal=0,userCtl=0,opmode=0,alphaVal=0;
	if (!readRegister(baseOff+kIOQcomTrionModeOffset,&mode)||
	 !readRegister(baseOff+kIOQcomTrionLOffset,&lVal)||
	 !readRegister(baseOff+kIOQcomTrionCalLOffset,&calVal)||
	 !readRegister(baseOff+kIOQcomTrionUserCtlOffset,&userCtl)||
	 !readRegister(baseOff+kIOQcomTrionOpmodeOffset,&opmode)||
	 !readRegister(baseOff+kIOQcomTrionAlphaOffset,&alphaVal)) {
		out->detail="read-refused";
		return kIOReturnNotReady;
	}
	out->mode=mode;
	out->lVal=lVal;
	out->calVal=calVal;
	out->userCtl=userCtl;
	out->opmode=opmode;
	out->alphaVal=alphaVal;
	out->readable=true;
	out->locked=(mode&kIOQcomTrionLockDet)!=0;
	const bool noFsmOrUpdate=(mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset|
	 kIOQcomTrionUpdate|kIOQcomTrionOfflineReq))==0;
	out->ready=out->locked&&noFsmOrUpdate&&
	 (mode&(kIOQcomTrionOutCtrl|kIOQcomTrionResetN))==(kIOQcomTrionOutCtrl|kIOQcomTrionResetN)&&
	 opmode==kIOQcomTrionRun&&(userCtl&1u)!=0&&
	 lVal==wantL&&alphaVal==wantAlpha;
	/* C6-10: PLL0 write handoff is not real-device verified; query stays
	 * read-only and never authorizes cold PLL0 programming (admissible=false). */
	out->admissible=(!isPll0)&&(mode&kIOQcomTrionLiveMask)==0&&opmode==kIOQcomTrionStandby;
	if (isPll0) {
		out->detail=out->ready?"ready-readonly":"write-unverified";
	} else {
		out->detail=out->ready?"ready":(out->admissible?"admissible":"not-admissible");
	}
	return kIOReturnSuccess;
}

/* C6-08 single-writer execution for disp_cc_pll1 (PLL1, base 0x1000). Every
 * register load goes through the bounded load helper and every store goes
 * through the single bounded store helper in this file. Never retunes a live
 * or FSM-controlled PLL, never writes v1 TEST_CTL_HI, and never rolls back a
 * partial run. */
IOReturn
IOQcomDispCC::stepHandoffPll(uint32_t pll,uint32_t step,uint32_t cursor,
 SweetDispPllOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->pll=pll;
	op->step=step;
	op->cursor=cursor;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispPll1);
	if (pll!=kSweetDispPll1) {
		op->stage="handoff";
		op->detail="pll-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-handoff-op result=%d stage=handoff detail=pll-not-owned pll=%u writes=%llu\n",
		 resource,kIOReturnNotFound,pll,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="handoff";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-handoff-op result=%d stage=handoff detail=window-absent pll=%u writes=%llu\n",
		 resource,kIOReturnNotReady,pll,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	uint32_t regOff=0, want=0;
	const char *stageName="handoff";
	switch (step) {
	case kSweetDispPllStepConfig: {
		stageName="config";
		if (cursor>=kSweetDispPll1ConfigSteps) {
			op->stage=stageName;
			op->detail="bad-cursor";
			return kIOReturnBadArgument;
		}
		if (cursor==0) {
			uint32_t mode=0, opmode=0;
			if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&mode)||
			 !readRegister(kIOQcomDispPll1Offset+kIOQcomTrionOpmodeOffset,&opmode)) {
				op->stage=stageName;
				op->detail="read-refused";
				return kIOReturnNotReady;
			}
			if (mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset)) {
				op->stage=stageName;
				op->detail="fsm-controlled";
				SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-handoff-op result=%d stage=config detail=fsm-controlled pll=%u writes=%llu\n",
				 resource,kIOReturnBusy,pll,(unsigned long long)fWrites);
				return kIOReturnBusy;
			}
			if ((mode&kIOQcomTrionLockDet)&&(mode&kIOQcomTrionOutCtrl)&&opmode==kIOQcomTrionRun) {
				op->stage=stageName;
				op->detail="already-running";
				SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-handoff-op result=%d stage=config detail=already-running pll=%u writes=%llu\n",
				 resource,kIOReturnBusy,pll,(unsigned long long)fWrites);
				return kIOReturnBusy;
			}
			if ((mode&kIOQcomTrionLiveMask)||opmode!=kIOQcomTrionStandby) {
				op->stage=stageName;
				op->detail="partial-state";
				SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-handoff-op result=%d stage=config detail=partial-state pll=%u writes=%llu\n",
				 resource,kIOReturnBusy,pll,(unsigned long long)fWrites);
				return kIOReturnBusy;
			}
		}
		const DispPllConfigStep &s=dispPll1Config[cursor];
		regOff=s.offset;
		if (s.setMask||s.clearMask) {
			uint32_t cur=0;
			if (!readRegister(kIOQcomDispPll1Offset+regOff,&cur)) {
				op->stage=stageName;
				op->detail="read-refused";
				return kIOReturnNotReady;
			}
			want=(cur&~s.clearMask)|s.setMask;
		} else {
			want=s.value;
		}
		break;
	}
	case kSweetDispPllStepRun: {
		stageName="run";
		uint32_t mode=0;
		if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&mode)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		if (mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset)) {
			op->stage=stageName;
			op->detail="fsm-controlled";
			return kIOReturnBusy;
		}
		regOff=kIOQcomTrionOpmodeOffset;
		want=kIOQcomTrionRun;
		break;
	}
	case kSweetDispPllStepOut: {
		stageName="out";
		uint32_t mode=0, user=0;
		if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&mode)||
		 !readRegister(kIOQcomDispPll1Offset+kIOQcomTrionUserCtlOffset,&user)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		if (!(mode&kIOQcomTrionLockDet)) {
			op->stage=stageName;
			op->detail="not-locked";
			return kIOReturnNotReady;
		}
		regOff=kIOQcomTrionUserCtlOffset;
		want=user|kIOQcomTrionOutMask;
		break;
	}
	case kSweetDispPllStepGlobal: {
		stageName="global";
		uint32_t mode=0;
		if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&mode)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		if (!(mode&kIOQcomTrionLockDet)) {
			op->stage=stageName;
			op->detail="not-locked";
			return kIOReturnNotReady;
		}
		regOff=kIOQcomTrionModeOffset;
		want=mode|kIOQcomTrionOutCtrl;
		break;
	}
	case kSweetDispPllStepDisableGlobal: {
		stageName="disable-output";
		if (fPllPartial) {
			op->stage=stageName;
			op->detail="partial-start-latched";
			return kIOReturnBusy;
		}
		const char *childDetail=NULL;
		if (!dispPll1ChildrenIdle(NULL,NULL,NULL,&childDetail)) {
			op->stage="children";
			op->detail=childDetail?childDetail:"child-using-pll";
			return strcmp(op->detail,"child-read-refused")==0?kIOReturnNotReady:kIOReturnBusy;
		}
		uint32_t mode=0;
		if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&mode)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		if (mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset)) {
			op->stage=stageName;
			op->detail="fsm-controlled";
			return kIOReturnUnsupported;
		}
		regOff=kIOQcomTrionModeOffset;
		want=mode&~kIOQcomTrionOutCtrl;
		break;
	}
	case kSweetDispPllStepDisableOut: {
		stageName="disable-output";
		uint32_t mode=0, user=0;
		if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&mode)||
		 !readRegister(kIOQcomDispPll1Offset+kIOQcomTrionUserCtlOffset,&user)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		if (mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset)) {
			op->stage=stageName;
			op->detail="fsm-controlled";
			return kIOReturnUnsupported;
		}
		if (mode&kIOQcomTrionOutCtrl) {
			op->stage=stageName;
			op->detail="global-still-enabled";
			return kIOReturnBusy;
		}
		regOff=kIOQcomTrionUserCtlOffset;
		want=user&~kIOQcomTrionOutMask;
		break;
	}
	case kSweetDispPllStepStandby: {
		stageName="stop-wait";
		uint32_t mode=0, user=0;
		if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&mode)||
		 !readRegister(kIOQcomDispPll1Offset+kIOQcomTrionUserCtlOffset,&user)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		if (mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset)) {
			op->stage=stageName;
			op->detail="fsm-controlled";
			return kIOReturnUnsupported;
		}
		if ((mode&kIOQcomTrionOutCtrl)||(user&kIOQcomTrionOutMask)) {
			op->stage=stageName;
			op->detail="output-still-enabled";
			return kIOReturnBusy;
		}
		if (!(mode&kIOQcomTrionResetN)) {
			op->stage=stageName;
			op->detail="in-reset";
			return kIOReturnNotReady;
		}
		regOff=kIOQcomTrionOpmodeOffset;
		want=kIOQcomTrionStandby;
		break;
	}
	default:
		op->stage="handoff";
		op->detail="bad-step";
		return kIOReturnBadArgument;
	}

	const uint32_t fullOff=kIOQcomDispPll1Offset+regOff;
	op->offset=fullOff;
	op->value=want;
	op->stage=stageName;
	if (!writeRegister(fullOff,want)) {
		op->detail="write-refused";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-handoff-op result=%d stage=%s detail=write-refused pll=%u writes=%llu\n",
		 resource,kIOReturnNotReady,stageName,pll,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	op->stores=1u;
	op->ownerWrites=fWrites;
	if (step==kSweetDispPllStepConfig) {
		op->detail=(cursor+1u==kSweetDispPll1ConfigSteps)?"config-complete":"config-step";
		if (cursor+1u==kSweetDispPll1ConfigSteps) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-config result=0 pll=%u steps=%u l=%#x cal=%#x alpha=%#x writes=%llu\n",
			 resource,pll,(unsigned)kSweetDispPll1ConfigSteps,
			 (unsigned)kIOQcomDispPll1ExpectedL,(unsigned)kIOQcomDispPll1ExpectedCal,
			 (unsigned)kIOQcomDispPll1ExpectedAlpha,(unsigned long long)fWrites);
		}
	} else if (step==kSweetDispPllStepRun) {
		op->detail="run-issued";
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-run result=0 pll=%u opmode=%#x stores=1 writes=%llu\n",
		 resource,pll,want,(unsigned long long)fWrites);
	} else if (step==kSweetDispPllStepOut) {
		op->detail="output-enabled";
	} else if (step==kSweetDispPllStepGlobal) {
		uint32_t backMode=0, backUser=0, backOp=0;
		(void)readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&backMode);
		(void)readRegister(kIOQcomDispPll1Offset+kIOQcomTrionUserCtlOffset,&backUser);
		(void)readRegister(kIOQcomDispPll1Offset+kIOQcomTrionOpmodeOffset,&backOp);
		op->mode=backMode;
		op->userCtl=backUser;
		op->opmode=backOp;
		op->detail="global-enabled";
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=pll-enable result=0 pll=%u mode=%#x user=%#x opmode=%#x stores=2 writes=%llu\n",
		 resource,pll,backMode,backUser,backOp,(unsigned long long)fWrites);
	} else if (step==kSweetDispPllStepDisableGlobal) {
		op->detail="global-disabled";
	} else if (step==kSweetDispPllStepDisableOut) {
		op->detail="output-disabled";
	} else if (step==kSweetDispPllStepStandby) {
		op->detail="standby-issued";
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomDispCC::stopHandoffPll(uint32_t pll,SweetDispPllStopOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->pll=pll;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispPll1);
	if (pll!=kSweetDispPll1) {
		op->stage="admission";
		op->detail="pll-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-stop result=%d stage=admission detail=pll-not-owned pll=%u stores=0 polls=0 writes=%llu\n",
		 resource,kIOReturnNotFound,pll,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="admission";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-stop result=%d stage=admission detail=window-absent pll=%u stores=0 polls=0 writes=%llu\n",
		 resource,kIOReturnNotReady,pll,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	IOQcomPllStop st={};
	IOReturn rc=stopPll(kIOQcomDispPll1,&st);
	op->beforeMode=st.beforeMode;
	op->afterMode=st.afterMode;
	op->beforeOpmode=st.beforeOpmode;
	op->afterOpmode=st.afterOpmode;
	op->beforeUser=st.beforeUser;
	op->afterUser=st.afterUser;
	op->blockingRoot=st.blockingRoot;
	op->blockingSel=st.blockingSel;
	op->blockingCmd=st.blockingCmd;
	op->stores=st.stores;
	op->polls=st.polls;
	op->ownerWrites=fWrites;
	op->stopped=st.stopped;
	op->alreadyStopped=st.alreadyStopped;
	op->timedOut=st.timedOut;
	op->uncertain=st.uncertain;
	op->stage=st.stage?st.stage:"admission";
	op->detail=st.detail?st.detail:"unnamed";
	if (rc!=kIOReturnSuccess) {
		if (st.blockingRoot) {
			SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-stop result=%d stage=%s detail=%s root=%#x sel=%u cmd=%#x stores=%u polls=%u unc=%u writes=%llu\n",
			 resource,rc,op->stage,op->detail,op->blockingRoot,op->blockingSel,
			 op->blockingCmd,op->stores,op->polls,op->uncertain?1u:0u,
			 (unsigned long long)fWrites);
		} else {
			SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-stop result=%d stage=%s detail=%s mode=%#x->%#x op=%#x->%#x usr=%#x->%#x stores=%u polls=%u unc=%u writes=%llu\n",
			 resource,rc,op->stage,op->detail,op->beforeMode,op->afterMode,
			 op->beforeOpmode,op->afterOpmode,op->beforeUser,op->afterUser,
			 op->stores,op->polls,op->uncertain?1u:0u,(unsigned long long)fWrites);
		}
		return rc;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-stop result=0 stage=%s detail=%s mode=%#x->%#x op=%#x->%#x usr=%#x->%#x stores=%u polls=%u writes=%llu\n",
	 resource,op->stage,op->detail,op->beforeMode,op->afterMode,
	 op->beforeOpmode,op->afterOpmode,op->beforeUser,op->afterUser,
	 op->stores,op->polls,(unsigned long long)fWrites);
	return kIOReturnSuccess;
}

IOReturn
IOQcomDispCC::startHandoffPll(uint32_t pll,SweetDispPllRestartOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->pll=pll;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispPll1);
	if (pll!=kSweetDispPll1) {
		op->stage="admission";
		op->detail="pll-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-restart result=%d stage=admission detail=pll-not-owned pll=%u stores=0 polls=0 writes=%llu\n",
		 resource,kIOReturnNotFound,pll,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="admission";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-restart result=%d stage=admission detail=window-absent pll=%u stores=0 polls=0 writes=%llu\n",
		 resource,kIOReturnNotReady,pll,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	IOQcomPllStart st={};
	IOReturn rc=startPll(kIOQcomDispPll1,&st);
	op->beforeMode=st.beforeMode;
	op->afterMode=st.afterMode;
	op->afterOpmode=st.afterOpmode;
	op->afterUser=st.afterUser;
	op->rateHz=st.configuredHz;
	op->stores=st.stores;
	op->polls=st.polls;
	op->ownerWrites=fWrites;
	op->locked=st.locked;
	op->outputEnabled=st.outputEnabled;
	op->timedOut=st.timedOut;
	op->partial=st.partial;
	op->stage=st.stage?st.stage:"admission";
	op->detail=st.detail?st.detail:"unnamed";
	if (rc!=kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-restart result=%d stage=%s detail=%s mode=%#x->%#x op=%#x usr=%#x stores=%u polls=%u part=%u writes=%llu\n",
		 resource,rc,op->stage,op->detail,op->beforeMode,op->afterMode,
		 op->afterOpmode,op->afterUser,op->stores,op->polls,op->partial?1u:0u,
		 (unsigned long long)fWrites);
		return rc;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=pll-restart result=0 stage=%s detail=%s mode=%#x->%#x op=%#x usr=%#x hz=%llu stores=%u polls=%u lock=%u out=%u writes=%llu\n",
	 resource,op->stage,op->detail,op->beforeMode,op->afterMode,
	 op->afterOpmode,op->afterUser,(unsigned long long)op->rateHz,
	 op->stores,op->polls,op->locked?1u:0u,op->outputEnabled?1u:0u,
	 (unsigned long long)fWrites);
	return kIOReturnSuccess;
}

/* ------------------------------------------- C6-09 AHB RCG handoff (0x22bc) */

struct DispRcgRate {
	uint32_t parentSel, div, cfgBits;
	uint64_t hz;
};

/* Verified disp_cc_mdss_ahb_clk_src parent-map and rate points from
 * dispcc-sm8150.c (ftbl_disp_cc_mdss_ahb_clk_src):
 *   - sel=0 (bi_tcxo, 19.2 MHz), hid_div=0  -> 19.2 MHz (CFG bits 0x000)
 *   - sel=4 (disp_cc_pll1_out_main, 600 MHz), hid_div=15 -> 75 MHz (CFG 0x40f)
 * No M/N/D mode or new parent selectors are admitted in C6-09. */
static const DispRcgRate dispAhbRcgRates[] = {
	{ kSweetDispRcgSelXo,       0u,  0x000u, kIOQcomDispXoHz },
	{ kSweetDispRcgSelPll1Main, 15u, 0x40fu, 75000000ULL },
};

/* Verified disp_cc_mdss_mdp_clk_src parent-map and rate points from
 * dispcc-sm8150.c (ftbl_disp_cc_mdss_mdp_clk_src):
 *   - sel=0 (bi_tcxo, 19.2 MHz), hid_div=0, HW_CLK_CTRL_MODE -> 19.2 MHz (CFG 0x100000)
 *   - sel=1 (disp_cc_pll0_out_main, 1380 MHz), hid_div=5, HW_CLK_CTRL_MODE -> 460 MHz (CFG 0x100105)
 * No M/N/D mode or new parent selectors are admitted in C6-09b. */
static const DispRcgRate dispMdpRcgRates[] = {
	{ kSweetDispRcgSelXo,       0u,  0x100000u, kIOQcomDispXoHz },
	{ kSweetDispRcgSelPll0Main, 5u,  0x100105u, 460000000ULL },
};

bool
IOQcomDispCC::dispPll0Ready(uint64_t *rateHzOut)
{
	if (rateHzOut) *rateHzOut=0;
	if (!fRegistered||!fMapped||!fWindow.base) return false;
	uint32_t mode=0, lVal=0, userCtl=0, opmode=0, alphaVal=0;
	if (!readRegister(0x0000u,&mode)||!readRegister(0x0004u,&lVal)||
	 !readRegister(0x000cu,&userCtl)||!readRegister(0x0038u,&opmode)||
	 !readRegister(0x0040u,&alphaVal)) return false;
	if (!(mode&0x80000000u)||(mode&0x00700080u)) return false;
	if ((mode&5u)!=5u||opmode!=1u||!(userCtl&1u)||lVal!=0x47u||alphaVal!=0xe000u)
		return false;
	uint64_t hz=trionCalcRate(kIOQcomDispXoHz,lVal,alphaVal);
	if (!hz) return false;
	if (rateHzOut) *rateHzOut=hz;
	return true;
}

IOReturn
IOQcomDispCC::handoffRcgQueryThunk(void *context,uint32_t root,SweetDispRcgQuery *out)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->queryHandoffRcg(root,out);
}

IOReturn
IOQcomDispCC::handoffRcgStepThunk(void *context,uint32_t root,uint32_t step,
 uint32_t parentSel,uint64_t targetHz,SweetDispRcgOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->stepHandoffRcg(root,step,parentSel,targetHz,op);
}

uint64_t
IOQcomDispCC::handoffRcgWritesThunk(void *context)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	return self?self->registerWrites():0ULL;
}

bool
IOQcomDispCC::publishRcgHandoff(void)
{
	fRcgDoor.name="IOQcomDispCC";
	fRcgDoor.context=this;
	fRcgDoor.queryRcg=IOQcomDispCC::handoffRcgQueryThunk;
	fRcgDoor.stepRcg=IOQcomDispCC::handoffRcgStepThunk;
	fRcgDoor.writes=IOQcomDispCC::handoffRcgWritesThunk;
	if (!sweet_disp_rcg_door_publish(&fRcgDoor)) {
		memset(&fRcgDoor,0,sizeof fRcgDoor);
		fRcgDoorPublished=false;
		return false;
	}
	fRcgDoorPublished=true;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispAhbSrc);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s owner=dispcc phase=rcg-handoff result=0 root=%u cmd=%#x cfg=%#x target-hz=75000000 writes=%llu\n",
	 resource,(unsigned)kSweetDispRcgAhb,(unsigned)kIOQcomDispAhbCmdOffset,
	 (unsigned)kIOQcomDispAhbCfgOffset,(unsigned long long)fWrites);
	dispResource(resource,sizeof resource,kIOQcomDispMdpSrc);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s owner=dispcc phase=mdp-rcg-handoff result=0 root=%u cmd=%#x cfg=%#x target-hz=460000000 writes=%llu\n",
	 resource,(unsigned)kSweetDispRcgMdp,(unsigned)kIOQcomDispMdpSrcCmdOffset,
	 (unsigned)kIOQcomDispMdpSrcCfgOffset,(unsigned long long)fWrites);
	return true;
}

void
IOQcomDispCC::withdrawRcgHandoff(void)
{
	if (!fRcgDoorPublished) return;
	sweet_disp_rcg_door_withdraw(&fRcgDoor);
	fRcgDoorPublished=false;
	memset(&fRcgDoor,0,sizeof fRcgDoor);
}

IOReturn
IOQcomDispCC::queryHandoffRcg(uint32_t root,SweetDispRcgQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->root=root;
	out->owner="IOQcomDispCC";
	out->ownerWrites=fWrites;
	if (root!=kSweetDispRcgAhb&&root!=kSweetDispRcgMdp) {
		out->detail="root-not-owned";
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		out->detail="window-absent";
		return kIOReturnNotReady;
	}
	const bool isMdp=(root==kSweetDispRcgMdp);
	const uint32_t cmdOff=isMdp?kIOQcomDispMdpSrcCmdOffset:kIOQcomDispAhbCmdOffset;
	const uint32_t cfgOff=isMdp?kIOQcomDispMdpSrcCfgOffset:kIOQcomDispAhbCfgOffset;
	uint32_t cmd=0, cfg=0;
	if (!readRegister(cmdOff,&cmd)||!readRegister(cfgOff,&cfg)) {
		out->detail="read-refused";
		return kIOReturnNotReady;
	}
	out->cmd=cmd;
	out->cfg=cfg;
	out->sel=(cfg>>kIOQcomDispCfgSrcSelShift)&kIOQcomDispCfgSrcSelMask;
	out->div=cfg&kIOQcomDispCfgSrcDivMask;
	out->mode=(cfg>>kIOQcomDispCfgModeShift)&kIOQcomDispCfgModeMask;
	out->readable=true;
	out->updatePending=(cmd&0xf1u)!=0;
	out->rootOff=(cmd&kIOQcomDispCmdRootOff)!=0;
	if (out->updatePending) {
		out->detail="update-pending";
		return kIOReturnSuccess;
	}
	if (out->mode!=0) {
		out->detail="mode-unsupported";
		return kIOReturnSuccess;
	}
	if (out->sel==kSweetDispRcgSelXo) {
		uint64_t parentHz=kIOQcomDispXoHz;
		out->decodedHz=out->div?(parentHz*2ULL)/(out->div+1u):parentHz;
		out->rateKnown=true;
		out->detail="configured";
		return kIOReturnSuccess;
	}
	if (!isMdp&&out->sel==kSweetDispRcgSelPll1Main) {
		SweetDispPllQuery pq={};
		if (queryHandoffPll(kSweetDispPll1,&pq)==kIOReturnSuccess&&
		 pq.readable&&pq.locked&&pq.lVal) {
			uint64_t parentHz=trionCalcRate(kIOQcomDispXoHz,pq.lVal,pq.alphaVal);
			if (parentHz) {
				out->decodedHz=out->div?(parentHz*2ULL)/(out->div+1u):parentHz;
				out->rateKnown=true;
				out->detail="configured";
				return kIOReturnSuccess;
			}
		}
		out->detail="parent-not-ready";
		return kIOReturnSuccess;
	}
	if (isMdp&&out->sel==kSweetDispRcgSelPll0Main) {
		uint64_t parentHz=0;
		if (dispPll0Ready(&parentHz)&&parentHz) {
			out->decodedHz=out->div?(parentHz*2ULL)/(out->div+1u):parentHz;
			out->rateKnown=true;
			out->detail="configured";
			return kIOReturnSuccess;
		}
		out->detail="parent-not-ready";
		return kIOReturnSuccess;
	}
	out->detail="src-unknown";
	return kIOReturnSuccess;
}

/* C6-09 single-writer execution for disp_cc_mdss_ahb_clk_src (root=0,
 * CMD 0x22bc, CFG 0x22c0). Every load goes through the bounded load helper
 * and every store goes through the single bounded store helper in this file.
 * Preserves CFG bits outside kSweetDispRcgCfgMask (0x10371f) and refuses
 * unverified parents, unsupported rates, unready PLL1 or pending updates with
 * zero stores. */
IOReturn
IOQcomDispCC::stepHandoffRcg(uint32_t root,uint32_t step,uint32_t parentSel,
 uint64_t targetHz,SweetDispRcgOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->root=root;
	op->step=step;
	op->targetHz=targetHz;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	const bool isMdp=(root==kSweetDispRcgMdp);
	const uint32_t localID=isMdp?kIOQcomDispMdpSrc:kIOQcomDispAhbSrc;
	const uint32_t cmdOff=isMdp?kIOQcomDispMdpSrcCmdOffset:kIOQcomDispAhbCmdOffset;
	const uint32_t cfgOff=isMdp?kIOQcomDispMdpSrcCfgOffset:kIOQcomDispAhbCfgOffset;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,localID);
	if (root!=kSweetDispRcgAhb&&root!=kSweetDispRcgMdp) {
		op->stage="handoff";
		op->detail="root-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=handoff detail=root-not-owned root=%u writes=%llu\n",
		 resource,kIOReturnNotFound,root,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="handoff";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=handoff detail=window-absent root=%u writes=%llu\n",
		 resource,kIOReturnNotReady,root,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	uint32_t fullOff=0, before=0, want=0;
	const char *stageName="handoff";
	switch (step) {
	case kSweetDispRcgStepProgram: {
		stageName="program";
		const uint32_t pllSel=isMdp?kSweetDispRcgSelPll0Main:kSweetDispRcgSelPll1Main;
		if (parentSel!=kSweetDispRcgSelXo&&parentSel!=pllSel) {
			op->stage=stageName;
			op->detail="parent-not-allowed";
			SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=program detail=parent-not-allowed root=%u sel=%u hz=%llu writes=%llu\n",
			 resource,kIOReturnBadArgument,root,parentSel,
			 (unsigned long long)targetHz,(unsigned long long)fWrites);
			return kIOReturnBadArgument;
		}
		const DispRcgRate *table=isMdp?dispMdpRcgRates:dispAhbRcgRates;
		const unsigned tableCount=isMdp?(unsigned)(sizeof dispMdpRcgRates/sizeof dispMdpRcgRates[0])
		                               :(unsigned)(sizeof dispAhbRcgRates/sizeof dispAhbRcgRates[0]);
		const DispRcgRate *rate=NULL;
		for (unsigned i=0;i<tableCount;i++) {
			if (table[i].parentSel==parentSel&&table[i].hz==targetHz) {
				rate=&table[i];
				break;
			}
		}
		if (!rate) {
			op->stage=stageName;
			op->detail="rate-unsupported";
			SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=program detail=rate-unsupported root=%u sel=%u hz=%llu writes=%llu\n",
			 resource,kIOReturnBadArgument,root,parentSel,
			 (unsigned long long)targetHz,(unsigned long long)fWrites);
			return kIOReturnBadArgument;
		}
		uint32_t cmd=0;
		if (!readRegister(cmdOff,&cmd)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		if (cmd&0xf1u) {
			op->stage=stageName;
			op->detail="update-pending";
			SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=program detail=update-pending root=%u cmd=%#x writes=%llu\n",
			 resource,kIOReturnBusy,root,cmd,(unsigned long long)fWrites);
			return kIOReturnBusy;
		}
		if (!isMdp&&parentSel==kSweetDispRcgSelPll1Main) {
			SweetDispPllQuery pq={};
			if (queryHandoffPll(kSweetDispPll1,&pq)!=kIOReturnSuccess||!pq.ready) {
				op->stage=stageName;
				op->detail="parent-not-ready";
				SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=program detail=parent-not-ready root=%u sel=%u writes=%llu\n",
				 resource,kIOReturnNotReady,root,parentSel,(unsigned long long)fWrites);
				return kIOReturnNotReady;
			}
		} else if (isMdp&&parentSel==kSweetDispRcgSelPll0Main) {
			if (!dispPll0Ready(NULL)) {
				op->stage=stageName;
				op->detail="parent-not-ready";
				SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=program detail=parent-not-ready root=%u sel=%u writes=%llu\n",
				 resource,kIOReturnNotReady,root,parentSel,(unsigned long long)fWrites);
				return kIOReturnNotReady;
			}
		}
		if (!readRegister(cfgOff,&before)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		fullOff=cfgOff;
		want=(before&~kSweetDispRcgCfgMask)|rate->cfgBits;
		op->sel=rate->parentSel;
		op->div=rate->div;
		op->targetHz=rate->hz;
		break;
	}
	case kSweetDispRcgStepUpdate: {
		stageName="update";
		if (!readRegister(cmdOff,&before)) {
			op->stage=stageName;
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		/* SM8150 hardware sets CMD_DIRTY_CFG (bit 4, 0x10) as soon as CFG_RCGR
		 * is written (observed on 0182: cmd=0x10 right after program).
		 * Refuse an already-pending CMD_UPDATE (bit 0) or unexpected M/N/D
		 * dirty bits (bits 7:5), while allowing DIRTY_CFG (0x10) to be latched
		 * by setting CMD_UPDATE (bit 0). */
		if (before&0xe1u) {
			op->stage=stageName;
			op->detail="update-pending";
			SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=update detail=update-pending root=%u cmd=%#x writes=%llu\n",
			 resource,kIOReturnBusy,root,before,(unsigned long long)fWrites);
			return kIOReturnBusy;
		}
		fullOff=cmdOff;
		want=before|kIOQcomDispCmdUpdate;
		break;
	}
	default:
		op->stage="handoff";
		op->detail="bad-step";
		return kIOReturnBadArgument;
	}

	op->offset=fullOff;
	op->before=before;
	op->want=want;
	op->stage=stageName;
	if (!writeRegister(fullOff,want)) {
		op->detail="write-refused";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-handoff-op result=%d stage=%s detail=write-refused root=%u writes=%llu\n",
		 resource,kIOReturnNotReady,stageName,root,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	op->stores=1u;
	op->ownerWrites=fWrites;
	if (step==kSweetDispRcgStepProgram) {
		op->detail="cfg-programmed";
		if (isMdp) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=mdp-rcg-program result=0 root=%u cfg-off=%#x before=%#x want=%#x sel=%u div=%u hz=%llu stores=1 writes=%llu\n",
			 resource,root,fullOff,before,want,op->sel,op->div,
			 (unsigned long long)op->targetHz,(unsigned long long)fWrites);
		} else {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-program result=0 root=%u cfg-off=%#x before=%#x want=%#x sel=%u div=%u hz=%llu stores=1 writes=%llu\n",
			 resource,root,fullOff,before,want,op->sel,op->div,
			 (unsigned long long)op->targetHz,(unsigned long long)fWrites);
		}
	} else {
		op->detail="update-issued";
		if (isMdp) {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=mdp-rcg-update result=0 root=%u cmd-off=%#x before=%#x want=%#x stores=1 writes=%llu\n",
			 resource,root,fullOff,before,want,(unsigned long long)fWrites);
		} else {
			SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=rcg-update result=0 root=%u cmd-off=%#x before=%#x want=%#x stores=1 writes=%llu\n",
			 resource,root,fullOff,before,want,(unsigned long long)fWrites);
		}
	}
	return kIOReturnSuccess;
}

/* ------------------------------------------- C6-07 MDSS core GDSC handoff (0x3000) */

IOReturn
IOQcomDispCC::handoffDomainQueryThunk(void *context,uint32_t domain,
 SweetDispDomainQuery *out)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->queryHandoffDomain(domain,out);
}

IOReturn
IOQcomDispCC::handoffDomainHoldThunk(void *context,uint32_t domain,
 bool allowCold,SweetDispDomainOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->holdHandoffDomain(domain,allowCold,op);
}

IOReturn
IOQcomDispCC::handoffDomainCollapseThunk(void *context,uint32_t domain,
 uint32_t stopped,uint32_t users,SweetDispDomainTransitionOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->collapseHandoffDomain(domain,stopped,users,op);
}

IOReturn
IOQcomDispCC::handoffDomainPowerOnThunk(void *context,uint32_t domain,
 SweetDispDomainTransitionOp *op)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	if (!self) return kIOReturnNotReady;
	return self->powerOnHandoffDomain(domain,op);
}

uint64_t
IOQcomDispCC::handoffDomainWritesThunk(void *context)
{
	IOQcomDispCC *self=(IOQcomDispCC *)context;
	return self?self->registerWrites():0ULL;
}

bool
IOQcomDispCC::publishDomainHandoff(void)
{
	fDomainDoor.name="IOQcomDispCC";
	fDomainDoor.context=this;
	fDomainDoor.queryDomain=IOQcomDispCC::handoffDomainQueryThunk;
	fDomainDoor.holdDomain=IOQcomDispCC::handoffDomainHoldThunk;
	fDomainDoor.collapseDomain=IOQcomDispCC::handoffDomainCollapseThunk;
	fDomainDoor.powerOnDomain=IOQcomDispCC::handoffDomainPowerOnThunk;
	fDomainDoor.writes=IOQcomDispCC::handoffDomainWritesThunk;
	if (!sweet_disp_domain_door_publish(&fDomainDoor)) {
		memset(&fDomainDoor,0,sizeof fDomainDoor);
		fDomainDoorPublished=false;
		return false;
	}
	fDomainDoorPublished=true;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispMdssCoreGdsc);
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s owner=dispcc phase=gdsc-handoff result=0 domain=%u gdscr=%#x mode=warm-hold writes=%llu\n",
	 resource,(unsigned)kSweetDispDomainMdssCoreGdsc,
	 (unsigned)kIOQcomDispGdscrOffset,(unsigned long long)fWrites);
	return true;
}

void
IOQcomDispCC::withdrawDomainHandoff(void)
{
	if (!fDomainDoorPublished) return;
	sweet_disp_domain_door_withdraw(&fDomainDoor);
	fDomainDoorPublished=false;
	memset(&fDomainDoor,0,sizeof fDomainDoor);
}

IOReturn
IOQcomDispCC::queryHandoffDomain(uint32_t domain,SweetDispDomainQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->domain=domain;
	out->owner="IOQcomDispCC";
	out->ownerWrites=fWrites;
	if (domain!=kSweetDispDomainMdssCoreGdsc) {
		out->detail="domain-not-owned";
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		out->detail="window-absent";
		return kIOReturnNotReady;
	}
	uint32_t gdscr=0;
	if (!readRegister(kIOQcomDispGdscrOffset,&gdscr)) {
		out->detail="read-refused";
		return kIOReturnNotReady;
	}
	out->gdscr=gdscr;
	out->readable=true;
	out->powerOn=(gdscr&kSweetDispGdscPowerOn)!=0;
	out->hwControl=(gdscr&kSweetDispGdscHwControl)!=0;
	out->swOverride=(gdscr&kSweetDispGdscSwOverride)!=0;
	out->swCollapse=(gdscr&kSweetDispGdscSwCollapse)!=0;
	out->poweredOn=(gdscr&kSweetDispGdscOnMask)==kSweetDispGdscPowerOn;
	if (out->hwControl) out->detail="hw-control";
	else if (out->swOverride) out->detail="sw-override";
	else if (out->poweredOn) out->detail="powered-on";
	else if (out->powerOn) out->detail="collapse-pending";
	else out->detail="powered-off";
	return kIOReturnSuccess;
}

/* C6-07 single-writer execution for the MDSS core GDSC (domain=0, GDSCR 0x3000,
 * cc2:0x3). Transfers SweetMDSSCore.inc's existing HLOS non-collapse vote
 * (before & ~SW_COLLAPSE) onto IOQcomDispCC's single bounded store helper while
 * refusing HW_CONTROL, SW_OVERRIDE, unowned domains, unmapped windows and
 * (in warm-only production mode) powered-off states with zero stores. */
IOReturn
IOQcomDispCC::holdHandoffDomain(uint32_t domain,bool allowCold,
 SweetDispDomainOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->domain=domain;
	op->allowCold=allowCold;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispMdssCoreGdsc);
	if (domain!=kSweetDispDomainMdssCoreGdsc) {
		op->stage="handoff";
		op->detail="domain-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=gdsc-handoff-op result=%d stage=handoff detail=domain-not-owned domain=%u writes=%llu\n",
		 resource,kIOReturnNotFound,domain,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	op->offset=kIOQcomDispGdscrOffset;
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="handoff";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=gdsc-handoff-op result=%d stage=handoff detail=window-absent domain=%u writes=%llu\n",
		 resource,kIOReturnNotReady,domain,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	uint32_t before=0;
	if (!readRegister(kIOQcomDispGdscrOffset,&before)) {
		op->stage="hold";
		op->detail="read-refused";
		return kIOReturnNotReady;
	}
	op->before=before;
	if (before&kSweetDispGdscHwControl) {
		op->stage="hold";
		op->detail="hw-control";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=gdsc-handoff-op result=%d stage=hold detail=hw-control domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	if (before&kSweetDispGdscSwOverride) {
		op->stage="hold";
		op->detail="sw-override";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=gdsc-handoff-op result=%d stage=hold detail=sw-override domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	if (!allowCold&&!(before&kSweetDispGdscPowerOn)) {
		op->stage="hold";
		op->detail="not-powered-on";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=gdsc-handoff-op result=%d stage=hold detail=not-powered-on domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnNotReady,domain,before,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	const uint32_t want=before&~kSweetDispGdscSwCollapse;
	op->want=want;
	op->stage="hold";
	if (!writeRegister(kIOQcomDispGdscrOffset,want)) {
		op->detail="write-refused";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=gdsc-handoff-op result=%d stage=hold detail=write-refused domain=%u writes=%llu\n",
		 resource,kIOReturnNotReady,domain,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	op->stores=1u;
	op->ownerWrites=fWrites;
	op->detail=allowCold?"cold-hold":"warm-hold";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s consumer=SweetMDSS phase=gdsc-hold result=0 domain=%u gdscr=%#x cold=%u before=%#x want=%#x stores=1 writes=%llu\n",
	 resource,domain,(unsigned)kIOQcomDispGdscrOffset,allowCold?1u:0u,
	 before,want,(unsigned long long)fWrites);
	return kIOReturnSuccess;
}

/* L1-3 / C5-03: single-writer MDSS core GDSC collapse (0x3000, cc2:0x3) after
 * all display clocks, RCGs and PLL1 are quiescent and no live users remain.
 * Delegates the single GDSCR store to powerDomainOff() (zero new store sites)
 * and explicitly polls PWR_ON (bit 31) == 0 before returning success so the
 * caller never lowers ARC while the GDSC headswitch is still closing. */
IOReturn
IOQcomDispCC::collapseHandoffDomain(uint32_t domain,uint32_t stopped,
 uint32_t users,SweetDispDomainTransitionOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->domain=domain;
	op->stopped=stopped;
	op->users=users;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispMdssCoreGdsc);
	if (domain!=kSweetDispDomainMdssCoreGdsc) {
		op->stage="handoff";
		op->detail="domain-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=handoff detail=domain-not-owned domain=%u writes=%llu\n",
		 resource,kIOReturnNotFound,domain,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	op->offset=kIOQcomDispGdscrOffset;
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="handoff";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=handoff detail=window-absent domain=%u writes=%llu\n",
		 resource,kIOReturnNotReady,domain,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	if (stopped!=kIOQcomDomainQuiesceAll) {
		op->stage="quiesce";
		op->detail="quiesce-incomplete";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=quiesce detail=quiesce-incomplete domain=%u stopped=%#x users=%u writes=%llu\n",
		 resource,kIOReturnBusy,domain,stopped,users,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	if (users!=0u) {
		op->stage="quiesce";
		op->detail="live-users";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=quiesce detail=live-users domain=%u stopped=%#x users=%u writes=%llu\n",
		 resource,kIOReturnBusy,domain,stopped,users,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	/* Hardware-truth quiescence gate inside DISPCC before cutting domain power:
	 * PLL1 must be unlocked with output disabled, AHB & MDP RCGs parked on XO
	 * with no dirty/update pending, and all 10 display branches halted/unvoted. */
	uint32_t pll1Mode=0;
	if (!readRegister(kIOQcomDispPll1Offset+kIOQcomTrionModeOffset,&pll1Mode)) {
		op->stage="quiesce";
		op->detail="read-refused";
		return kIOReturnNotReady;
	}
	if (pll1Mode&(kIOQcomTrionLockDet|kIOQcomTrionOutCtrl)) {
		op->stage="quiesce";
		op->detail="pll1-active";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=quiesce detail=pll1-active domain=%u mode=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,pll1Mode,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	static const uint32_t kCoreRcgs[2]={ kIOQcomDispAhbCmdOffset, kIOQcomDispMdpSrcCmdOffset };
	for (unsigned i=0;i<2u;i++) {
		uint32_t cmd=0,cfg=0;
		if (!readRegister(kCoreRcgs[i],&cmd)||
		 !readRegister(kCoreRcgs[i]+kIOQcomDispCfgRegOffset,&cfg)) {
			op->stage="quiesce";
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		const uint32_t sel=(cfg>>kIOQcomDispCfgSrcSelShift)&kIOQcomDispCfgSrcSelMask;
		if ((cmd&0xf1u)||sel!=0u) {
			op->stage="quiesce";
			op->detail="rcg-active";
			SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=quiesce detail=rcg-active domain=%u rcg=%#x cmd=%#x sel=%u writes=%llu\n",
			 resource,kIOReturnBusy,domain,kCoreRcgs[i],cmd,sel,(unsigned long long)fWrites);
			return kIOReturnBusy;
		}
	}
	for (unsigned b=0;b<10u;b++) {
		const DispHandoffBranch *br=findHandoffBranch(b);
		uint32_t cbcr=0;
		if (!br||!readRegister(br->offset,&cbcr)) {
			op->stage="quiesce";
			op->detail="read-refused";
			return kIOReturnNotReady;
		}
		const bool bad=br->voted?((cbcr&kIOQcomDispBranchEnable)!=0u)
		                        :((cbcr&(kIOQcomDispBranchClockOff|kIOQcomDispBranchEnable))!=kIOQcomDispBranchClockOff);
		if (bad) {
			op->stage="quiesce";
			op->detail="branch-active";
			SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=quiesce detail=branch-active domain=%u branch=%u cbcr=%#x writes=%llu\n",
			 resource,kIOReturnBusy,domain,b,cbcr,(unsigned long long)fWrites);
			return kIOReturnBusy;
		}
	}
	uint32_t before=0;
	if (!readRegister(kIOQcomDispGdscrOffset,&before)) {
		op->stage="collapse";
		op->detail="read-refused";
		return kIOReturnNotReady;
	}
	op->before=before;
	op->after=before;
	op->powerOn=(before&kSweetDispGdscPowerOn)!=0u;
	if (before&kSweetDispGdscHwControl) {
		op->stage="collapse";
		op->detail="hw-control";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=collapse detail=hw-control domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	if (before&kSweetDispGdscSwOverride) {
		op->stage="collapse";
		op->detail="sw-override";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=collapse detail=sw-override domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	if (!(before&kSweetDispGdscPowerOn)) {
		op->stage="collapse";
		op->detail="already-off";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=collapse detail=already-off domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnNotReady,domain,before,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	if (before&kSweetDispGdscSwCollapse) {
		op->stage="collapse";
		op->detail="collapse-pending";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=collapse detail=collapse-pending domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	IOQcomDomainPower power={};
	IOReturn rc=powerDomainOff(kIOQcomDispMdssCoreGdsc,&power);
	op->stage="collapse";
	op->before=power.before;
	op->want=power.control;
	op->after=power.after;
	op->stores=power.stores;
	op->polls=power.polls;
	op->ownerWrites=fWrites;
	op->transitioned=power.transitioned;
	op->powerOn=(power.after&kSweetDispGdscPowerOn)!=0u;
	if (rc!=kIOReturnSuccess||power.stores!=1u) {
		op->completed=false;
		op->timedOut=power.timedOut;
		op->detail=power.detail?power.detail:"collapse-failed";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=collapse detail=%s domain=%u before=%#x want=%#x after=%#x stores=%u polls=%u writes=%llu\n",
		 resource,rc!=kIOReturnSuccess?rc:kIOReturnIOError,op->detail,domain,
		 op->before,op->want,op->after,op->stores,op->polls,(unsigned long long)fWrites);
		return rc!=kIOReturnSuccess?rc:kIOReturnIOError;
	}
	/* powerDomainOff() checks the off-test (PWR_ON|SW_COLLAPSE != PWR_ON),
	 * which holds as soon as SW_COLLAPSE=1 is latched even before hardware
	 * opens the headswitch. Poll explicitly until PWR_ON (bit 31) clears. */
	uint32_t after=power.after;
	if (after&kSweetDispGdscPowerOn) {
		for (unsigned i=1;i<=500u;i++) {
			IODelay(10);
			uint32_t word=0;
			if (!readRegister(kIOQcomDispGdscrOffset,&word)) break;
			op->polls++;
			after=word;
			if (!(word&kSweetDispGdscPowerOn)) break;
		}
	}
	op->after=after;
	op->powerOn=(after&kSweetDispGdscPowerOn)!=0u;
	if (op->powerOn) {
		op->completed=false;
		op->timedOut=true;
		op->detail="pwr-on-stuck";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=%d stage=collapse detail=pwr-on-stuck domain=%u before=%#x want=%#x after=%#x pwr-on=1 stores=%u polls=%u writes=%llu\n",
		 resource,kIOReturnNotReady,domain,op->before,op->want,op->after,
		 op->stores,op->polls,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	op->completed=true;
	op->timedOut=false;
	op->detail="cold-collapse";
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-collapse result=0 domain=%u gdscr=%#x stopped=%#x users=%u before=%#x want=%#x after=%#x pwr-on=0 stores=%u polls=%u writes=%llu\n",
	 resource,domain,(unsigned)kIOQcomDispGdscrOffset,stopped,users,
	 op->before,op->want,op->after,op->stores,op->polls,(unsigned long long)fWrites);
	return kIOReturnSuccess;
}

/* L1-3 / C5-02: single-writer cold power-on of the collapsed MDSS core GDSC
 * (0x3000, cc2:0x3). Refuses an already-powered domain with zero stores, then
 * delegates the single store + PWR_ON completion poll to powerDomainOn(). */
IOReturn
IOQcomDispCC::powerOnHandoffDomain(uint32_t domain,SweetDispDomainTransitionOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->domain=domain;
	op->owner="IOQcomDispCC";
	op->ownerWrites=fWrites;
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,kIOQcomDispMdssCoreGdsc);
	if (domain!=kSweetDispDomainMdssCoreGdsc) {
		op->stage="handoff";
		op->detail="domain-not-owned";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-power-on result=%d stage=handoff detail=domain-not-owned domain=%u writes=%llu\n",
		 resource,kIOReturnNotFound,domain,(unsigned long long)fWrites);
		return kIOReturnNotFound;
	}
	op->offset=kIOQcomDispGdscrOffset;
	if (!fRegistered||!fMapped||!fWindow.base) {
		op->stage="handoff";
		op->detail="window-absent";
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-power-on result=%d stage=handoff detail=window-absent domain=%u writes=%llu\n",
		 resource,kIOReturnNotReady,domain,(unsigned long long)fWrites);
		return kIOReturnNotReady;
	}
	uint32_t before=0;
	if (!readRegister(kIOQcomDispGdscrOffset,&before)) {
		op->stage="power-on";
		op->detail="read-refused";
		return kIOReturnNotReady;
	}
	op->before=before;
	op->after=before;
	op->powerOn=(before&kSweetDispGdscPowerOn)!=0u;
	if (before&kSweetDispGdscHwControl) {
		op->stage="power-on";
		op->detail="hw-control";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-power-on result=%d stage=power-on detail=hw-control domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	if (before&kSweetDispGdscSwOverride) {
		op->stage="power-on";
		op->detail="sw-override";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-power-on result=%d stage=power-on detail=sw-override domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	if (before&kSweetDispGdscPowerOn) {
		op->stage="power-on";
		op->detail="already-on";
		SWEET_LOG_WARN("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-power-on result=%d stage=power-on detail=already-on domain=%u gdscr=%#x writes=%llu\n",
		 resource,kIOReturnBusy,domain,before,(unsigned long long)fWrites);
		return kIOReturnBusy;
	}
	IOQcomDomainPower power={};
	IOReturn rc=powerDomainOn(kIOQcomDispMdssCoreGdsc,&power);
	op->stage="power-on";
	op->before=power.before;
	op->want=power.control;
	op->after=power.after;
	op->stores=power.stores;
	op->polls=power.polls;
	op->ownerWrites=fWrites;
	op->transitioned=power.transitioned;
	op->completed=power.completed;
	op->timedOut=power.timedOut;
	op->powerOn=(power.after&kSweetDispGdscPowerOn)!=0u;
	op->detail=power.detail?power.detail:"cold-transition";
	if (rc!=kIOReturnSuccess||!power.completed||power.stores!=1u||!op->powerOn) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-power-on result=%d stage=power-on detail=%s domain=%u before=%#x want=%#x after=%#x pwr-on=%u stores=%u polls=%u writes=%llu\n",
		 resource,rc!=kIOReturnSuccess?rc:kIOReturnNotReady,op->detail,domain,
		 op->before,op->want,op->after,op->powerOn?1u:0u,op->stores,op->polls,
		 (unsigned long long)fWrites);
		return rc!=kIOReturnSuccess?rc:kIOReturnNotReady;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C5 resource=%s consumer=SweetMDSS phase=gdsc-power-on result=0 domain=%u gdscr=%#x before=%#x want=%#x after=%#x pwr-on=1 detail=%s stores=%u polls=%u writes=%llu\n",
	 resource,domain,(unsigned)kIOQcomDispGdscrOffset,op->before,op->want,op->after,
	 op->detail,op->stores,op->polls,(unsigned long long)fWrites);
	return kIOReturnSuccess;
}

unsigned
IOQcomDispCC::copyDomainIDs(uint32_t *ids,unsigned max)
{
	unsigned count=sizeof dispDomains/sizeof dispDomains[0];
	if (ids) {
		for (unsigned i=0;i<count&&i<max;i++) ids[i]=dispDomains[i].localID;
	}
	return count;
}

IOReturn
IOQcomDispCC::copyDomainInfo(uint32_t localID,IOQcomDomainInfo *info)
{
	if (!info) return kIOReturnBadArgument;
	memset(info,0,sizeof *info);
	const DispDomain *entry=dispDomainEntry(localID);
	if (!entry) return kIOReturnNotFound;
	info->controller=kIOQcomCCDispCC;
	info->localID=entry->localID;
	info->registerOffset=entry->offset;
	info->capabilities=entry->capabilities;
	info->accessController=entry->accessController;
	info->accessLocalID=entry->accessLocalID;
	info->domain=entry->domain;
	info->owned=entry->owned;
	info->userClass=entry->userClass;
	return kIOReturnSuccess;
}

/* C5-01, one load of GDSCR through the same bounded helper the clock decode
 * uses. Nothing here sets a verdict and nothing here names a supply: this
 * function reports what the word says, and the provider decides whether that is
 * enough to call the domain on. A refused load is NotReady with readable=false,
 * never a zero raw value that a reader would take for "the domain is off". */
IOReturn
IOQcomDispCC::copyDomainState(uint32_t localID,IOQcomDomainState *state)
{
	if (!state) return kIOReturnBadArgument;
	const DispDomain *entry=dispDomainEntry(localID);
	if (!entry) return kIOReturnNotFound;
	uint32_t raw=0;
	if (!readRegister(entry->offset,&raw)) {
		state->readable=false;
		state->reads=fReads;
		return kIOReturnNotReady;
	}
	state->raw=raw;
	state->powerOn=(raw&kIOQcomGdscPowerOn)!=0;
	state->hwControl=(raw&kIOQcomGdscHwControl)!=0;
	state->swOverride=(raw&kIOQcomGdscSwOverride)!=0;
	state->swCollapse=(raw&kIOQcomGdscSwCollapse)!=0;
	state->deviceOn=(raw&kIOQcomGdscOnMask)==kIOQcomGdscPowerOn;
	state->readable=true;
	/* Latched at the first read this side ever takes: "the domain was already on
	 * when I first looked, and I have never voted on it". A second read must not
	 * move it, or the field would report the order of the queries. */
	if (!fGdscSeen) {
		fGdscSeen=true;
		fGdscInherited=state->deviceOn;
	}
	state->inherited=fGdscInherited;
	state->reads=fReads;
	return kIOReturnSuccess;
}

/* C5-02, one transition from off to on, in the order the block requires it:
 * read the word, stop if this side may not switch it, stop without a store when
 * it is already on, otherwise clear the software-collapse request with every
 * other bit preserved, then wait for the block's own on-test.
 *
 * The two refusals before the store are the vendor's boundary bits. HW_CONTROL
 * means the switch belongs to hardware, so a software collapse write is either
 * ignored or a fight this candidate does not implement; SW_OVERRIDE means
 * software already took the switch by a route this candidate has not been
 * verified to have taken. Both end the attempt and name the bit.
 *
 * The wait is bounded and its exhaustion is not undoable: once the word has
 * been told to power up, retracting it would leave a domain mid-transition with
 * nothing on the ring admitting it. So an exhausted budget keeps the store and
 * reports `timedOut`, which is a partial power-on and the caller says exactly
 * that instead of calling the write a failure.
 *
 * `power->polls` counts the loads spent waiting, and `reads` is this window's
 * cumulative tally, so a ring reader can separate "polled twice and it was up"
 * from "polled to the limit and it never came up" without trusting a duration.
 */
IOReturn
IOQcomDispCC::powerDomainOn(uint32_t localID,IOQcomDomainPower *power)
{
	if (!power) return kIOReturnBadArgument;
	memset(power,0,sizeof *power);
	const DispDomain *entry=dispDomainEntry(localID);
	if (!entry) return kIOReturnNotFound;
	uint32_t raw=0;
	if (!readRegister(entry->offset,&raw)) {
		power->reads=fReads;
		power->detail="read-refused";
		return kIOReturnNotReady;
	}
	power->before=raw;
	power->after=raw;
	power->reads=fReads;
	if (raw&kIOQcomGdscHwControl) {
		power->detail="hardware-control";
		return kIOReturnUnsupported;
	}
	if (raw&kIOQcomGdscSwOverride) {
		power->detail="software-override";
		return kIOReturnUnsupported;
	}
	/* Already on. The honest answer is that the transition had nothing to do:
	 * no store at all, because writing the word it already holds would turn a
	 * boot that inherited a state into a boot that claims to have made one. */
	if ((raw&kIOQcomGdscOnMask)==kIOQcomGdscPowerOn) {
		power->completed=true;
		power->transitioned=false;
		power->detail="already-on";
		return kIOReturnSuccess;
	}
	power->transitioned=true;
	const uint32_t control=raw&~kIOQcomGdscSwCollapse;
	if (!writeRegister(entry->offset,control)) {
		power->reads=fReads;
		power->detail="write-refused";
		return kIOReturnNotReady;
	}
	power->control=control;
	power->stores=1;
	power->reads=fReads;
	/* Poll the way the block completes: the on-test on a fresh load, never a
	 * cached bit. The first load happens immediately - a GDSC that is already
	 * up costs no sleep - and every later one is separated by the stated
	 * interval, so the budget is a duration a reader can compute. */
	for (unsigned i=1;i<=kIOQcomGdscPollLimit;i++) {
		if (i>1) IOSleep(kIOQcomGdscPollSleepMs);
		uint32_t word=0;
		if (!readRegister(entry->offset,&word)) break;
		power->polls++;
		power->after=word;
		power->reads=fReads;
		if ((word&kIOQcomGdscOnMask)==kIOQcomGdscPowerOn) {
			power->completed=true;
			power->detail="cold-transition";
			return kIOReturnSuccess;
		}
	}
	power->timedOut=!power->completed;
	power->detail=power->completed?"cold-transition":"no-completion";
	return power->completed?kIOReturnSuccess:kIOReturnNotReady;
}

/* C5-03, the mirror: one transition from on to off, in the order the block
 * requires it. The two boundary bits are checked exactly as the on path checks
 * them and for the same reasons; an already-collapsed domain gets no store; the
 * store is the on-path store with the software-collapse request set instead of
 * cleared, every other bit preserved, so a word this side never wrote cannot be
 * rewritten by accident; and the wait is for the block's own off-test.
 *
 * The wait is honest about what it can prove. Because the store above guarantees
 * the off-test holds on the very next load unless something puts the word back,
 * `polls=1` is the expected value and is not evidence of a shutdown that took
 * time. The word carries no independent completion handshake - PWR_ON clears when
 * the switch opens, and that is all this window can observe - so a poll loop that
 * outlives one load can only catch a competing writer. That is what it is for:
 * `no-collapse` means somebody put the domain back or the block refused the
 * request, and `completed` is a statement about this bit, never about the rail.
 *
 * On exhaustion the store is kept. Retracting it would leave the domain in a
 * third state that nothing on the ring admits, exactly as on the on path. */
IOReturn
IOQcomDispCC::powerDomainOff(uint32_t localID,IOQcomDomainPower *power)
{
	if (!power) return kIOReturnBadArgument;
	memset(power,0,sizeof *power);
	const DispDomain *entry=dispDomainEntry(localID);
	if (!entry) return kIOReturnNotFound;
	uint32_t raw=0;
	if (!readRegister(entry->offset,&raw)) {
		power->reads=fReads;
		power->detail="read-refused";
		return kIOReturnNotReady;
	}
	power->before=raw;
	power->after=raw;
	power->reads=fReads;
	if (raw&kIOQcomGdscHwControl) {
		power->detail="hardware-control";
		return kIOReturnUnsupported;
	}
	if (raw&kIOQcomGdscSwOverride) {
		power->detail="software-override";
		return kIOReturnUnsupported;
	}
	/* Already collapsed by the block's own test. No store: writing the collapse
	 * request it already satisfies would turn a boot that found the domain off
	 * into a boot that claims to have switched it off. */
	if ((raw&kIOQcomGdscOnMask)!=kIOQcomGdscPowerOn) {
		power->completed=true;
		power->transitioned=false;
		power->detail="already-off";
		return kIOReturnSuccess;
	}
	power->transitioned=true;
	const uint32_t control=raw|kIOQcomGdscSwCollapse;
	if (!writeRegister(entry->offset,control)) {
		power->reads=fReads;
		power->detail="write-refused";
		return kIOReturnNotReady;
	}
	power->control=control;
	power->stores=1;
	power->reads=fReads;
	for (unsigned i=1;i<=kIOQcomGdscPollLimit;i++) {
		if (i>1) IOSleep(kIOQcomGdscPollSleepMs);
		uint32_t word=0;
		if (!readRegister(entry->offset,&word)) break;
		power->polls++;
		power->after=word;
		power->reads=fReads;
		if ((word&kIOQcomGdscOnMask)!=kIOQcomGdscPowerOn) {
			power->completed=true;
			power->detail="cold-collapse";
			return kIOReturnSuccess;
		}
	}
	power->timedOut=!power->completed;
	power->detail=power->completed?"cold-collapse":"no-collapse";
	return power->completed?kIOReturnSuccess:kIOReturnNotReady;
}

/* ------------------------------------------------------ Trion PLL, C5-07 */

unsigned
IOQcomDispCC::copyPllIDs(uint32_t *ids,unsigned max)
{
	unsigned count=sizeof dispPlls/sizeof dispPlls[0];
	if (ids) {
		for (unsigned i=0;i<count&&i<max;i++) ids[i]=dispPlls[i].localID;
	}
	return count;
}

bool
IOQcomDispCC::copyPllName(uint32_t localID,char *buffer,unsigned size)
{
	if (!buffer||!size) return false;
	const DispPll *entry=dispPllEntry(localID);
	if (!entry||!entry->name) return false;
	snprintf(buffer,size,"%s",entry->name);
	return true;
}

IOReturn
IOQcomDispCC::copyPllInfo(uint32_t localID,IOQcomPllInfo *info)
{
	if (!info) return kIOReturnBadArgument;
	memset(info,0,sizeof *info);
	const DispPll *entry=dispPllEntry(localID);
	if (!entry) return kIOReturnNotFound;
	info->controller=kIOQcomCCDispCC;
	info->localID=entry->localID;
	info->kind=entry->kind;
	info->registerOffset=entry->offset;
	info->capabilities=entry->capabilities;
	info->accessController=entry->accessController;
	info->accessLocalID=entry->accessLocalID;
	info->domain=entry->domain;
	info->parentHz=entry->parentHz;
	info->expectedL=entry->expectedL;
	info->expectedCal=entry->expectedCal;
	info->expectedAlpha=entry->expectedAlpha;
	info->owned=entry->owned;
	info->userClass=entry->userClass;
	return kIOReturnSuccess;
}

/* C5-07 read-only decode of one Trion PLL. Six bounded loads through
 * readRegister; zero stores; no verdict assignment (the provider owns verdicts). */
IOReturn
IOQcomDispCC::copyPllState(uint32_t localID,IOQcomPllState *state)
{
	if (!state) return kIOReturnBadArgument;
	const DispPll *entry=dispPllEntry(localID);
	if (!entry) return kIOReturnNotFound;
	uint32_t mode=0,lVal=0,calVal=0,userCtl=0,opmode=0,alphaVal=0;
	if (!readRegister(entry->offset+kIOQcomTrionModeOffset,&mode)||
	 !readRegister(entry->offset+kIOQcomTrionLOffset,&lVal)||
	 !readRegister(entry->offset+kIOQcomTrionCalLOffset,&calVal)||
	 !readRegister(entry->offset+kIOQcomTrionUserCtlOffset,&userCtl)||
	 !readRegister(entry->offset+kIOQcomTrionOpmodeOffset,&opmode)||
	 !readRegister(entry->offset+kIOQcomTrionAlphaOffset,&alphaVal)) {
		state->readable=false;
		state->reads=fReads;
		return kIOReturnNotReady;
	}
	state->mode=mode;
	state->lVal=lVal;
	state->calVal=calVal;
	state->userCtl=userCtl;
	state->opmode=opmode;
	state->alphaVal=alphaVal;
	state->lockDet=(mode&kIOQcomTrionLockDet)!=0;
	state->activeFlag=(mode&kIOQcomTrionActiveFlag)!=0;
	state->fsmEnabled=(mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset))!=0;
	state->resetN=(mode&kIOQcomTrionResetN)!=0;
	state->outCtrl=(mode&kIOQcomTrionOutCtrl)!=0;
	state->outEnabled=(userCtl&kIOQcomTrionOutMask)==kIOQcomTrionOutMask;
	state->configured=lVal!=0&&calVal!=0&&state->resetN&&!state->fsmEnabled&&
	 lVal==entry->expectedL&&calVal==entry->expectedCal&&
	 (alphaVal&0xffffu)==entry->expectedAlpha;
	state->running=state->lockDet&&state->outCtrl&&
	 opmode==kIOQcomTrionRun&&state->outEnabled&&!state->fsmEnabled;
	state->stopped=(mode&kIOQcomTrionLiveMask)==0&&opmode==kIOQcomTrionStandby;
	state->partial=fPllPartial||(!state->fsmEnabled&&!state->running&&!state->stopped);
	state->configuredHz=trionCalcRate(entry->parentHz,lVal,alphaVal);
	state->readable=true;
	state->reads=fReads;
	return kIOReturnSuccess;
}

/* C5-07 Trion PLL start: clk_trion_pll_enable() without touching L, CAL_L,
 * ALPHA or CONFIG_CTL. Sequence: verify stopped + configured + non-FSM ->
 * write OPMODE=RUN (stage=start) -> poll MODE.LOCK_DET within 100x1 us
 * (stage=lock) -> enable USER_CTL outputs and MODE.OUTCTRL with readback
 * verification (stage=output). Any failure after OPMODE=RUN latches fPllPartial
 * and leaves OPMODE untouched so a partial start is never treated as stopped. */
IOReturn
IOQcomDispCC::startPll(uint32_t localID,IOQcomPllStart *attempt)
{
	if (!attempt) return kIOReturnBadArgument;
	memset(attempt,0,sizeof *attempt);
	const DispPll *entry=dispPllEntry(localID);
	if (!entry) {
		attempt->stage="admission";
		attempt->detail="pll-not-published";
		return kIOReturnNotFound;
	}
	if (fPllPartial) {
		attempt->partial=true;
		attempt->reads=fReads;
		attempt->stage="admission";
		attempt->detail="partial-start-latched";
		return kIOReturnBusy;
	}
	uint32_t mode=0,lVal=0,calVal=0,userCtl=0,opmode=0,alphaVal=0;
	if (!readRegister(entry->offset+kIOQcomTrionModeOffset,&mode)||
	 !readRegister(entry->offset+kIOQcomTrionLOffset,&lVal)||
	 !readRegister(entry->offset+kIOQcomTrionCalLOffset,&calVal)||
	 !readRegister(entry->offset+kIOQcomTrionUserCtlOffset,&userCtl)||
	 !readRegister(entry->offset+kIOQcomTrionOpmodeOffset,&opmode)||
	 !readRegister(entry->offset+kIOQcomTrionAlphaOffset,&alphaVal)) {
		attempt->reads=fReads;
		attempt->stage="admission";
		attempt->detail="read-refused";
		return kIOReturnNotReady;
	}
	attempt->beforeMode=mode;
	attempt->afterMode=mode;
	attempt->beforeOpmode=opmode;
	attempt->afterOpmode=opmode;
	attempt->beforeUser=userCtl;
	attempt->afterUser=userCtl;
	attempt->lVal=lVal;
	attempt->calVal=calVal;
	attempt->alphaVal=alphaVal;
	attempt->configuredHz=trionCalcRate(entry->parentHz,lVal,alphaVal);
	attempt->reads=fReads;
	/* Never take over an FSM-controlled PLL. */
	if (mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset)) {
		attempt->stage="admission";
		attempt->detail="fsm-controlled";
		return kIOReturnUnsupported;
	}
	/* Never take over a live PLL or one already in a half-started state. */
	if ((mode&kIOQcomTrionLockDet)&&(mode&kIOQcomTrionOutCtrl)&&
	 opmode==kIOQcomTrionRun&&(userCtl&kIOQcomTrionOutMask)==kIOQcomTrionOutMask) {
		attempt->stage="admission";
		attempt->detail="already-running";
		return kIOReturnBusy;
	}
	if ((mode&kIOQcomTrionStandbyLiveMask)||opmode!=kIOQcomTrionStandby) {
		attempt->partial=true;
		attempt->stage="admission";
		attempt->detail="partial-state";
		return kIOReturnBusy;
	}
	/* A PLL still held in reset is not in standby; C5-07 does not run cold
	 * calibration or program L/alpha. */
	if (!(mode&kIOQcomTrionResetN)) {
		attempt->stage="admission";
		attempt->detail="in-reset";
		return kIOReturnNotReady;
	}
	if (!lVal||!calVal) {
		attempt->stage="admission";
		attempt->detail="not-configured";
		return kIOReturnNotReady;
	}
	if (lVal!=entry->expectedL||calVal!=entry->expectedCal||
	 (alphaVal&0xffffu)!=entry->expectedAlpha) {
		attempt->stage="admission";
		attempt->detail="config-mismatch";
		return kIOReturnUnsupported;
	}
	/* Stage 1 (start): transition OPMODE from STANDBY (0) to RUN (1). */
	if (!writeRegister(entry->offset+kIOQcomTrionOpmodeOffset,kIOQcomTrionRun)) {
		attempt->reads=fReads;
		attempt->stage="start";
		attempt->detail="opmode-write-failed";
		return kIOReturnNotReady;
	}
	attempt->stores++;
	attempt->started=true;
	attempt->afterOpmode=kIOQcomTrionRun;
	/* Stage 2 (lock): bounded poll of PLL_MODE.LOCK_DET (vendor 100 x 1 us). */
	for (unsigned i=1;i<=kIOQcomTrionLockPollLimit;i++) {
		if (i>1) IODelay(kIOQcomTrionLockPollDelayUs);
		uint32_t word=0;
		if (!readRegister(entry->offset+kIOQcomTrionModeOffset,&word)) {
			fPllPartial=true;
			attempt->partial=true;
			attempt->reads=fReads;
			attempt->stage="lock";
			attempt->detail="lock-read-failed";
			return kIOReturnNotReady;
		}
		attempt->polls++;
		attempt->afterMode=word;
		attempt->reads=fReads;
		if (word&kIOQcomTrionLockDet) {
			attempt->locked=true;
			break;
		}
	}
	if (!attempt->locked) {
		fPllPartial=true;
		attempt->partial=true;
		attempt->timedOut=true;
		attempt->stage="lock";
		attempt->detail="lock-timeout";
		return kIOReturnNotReady;
	}
	/* Stage 3 (output): enable branch outputs in USER_CTL and read back. */
	const uint32_t wantUser=userCtl|kIOQcomTrionOutMask;
	if (!writeRegister(entry->offset+kIOQcomTrionUserCtlOffset,wantUser)) {
		fPllPartial=true;
		attempt->partial=true;
		attempt->reads=fReads;
		attempt->stage="output";
		attempt->detail="output-write-failed";
		return kIOReturnNotReady;
	}
	attempt->stores++;
	uint32_t backUser=0;
	if (!readRegister(entry->offset+kIOQcomTrionUserCtlOffset,&backUser)||
	 (backUser&kIOQcomTrionOutMask)!=kIOQcomTrionOutMask) {
		fPllPartial=true;
		attempt->partial=true;
		attempt->afterUser=backUser;
		attempt->reads=fReads;
		attempt->stage="output";
		attempt->detail="output-enable-failed";
		return kIOReturnIOError;
	}
	attempt->afterUser=backUser;
	/* Stage 4 (output): enable global output (PLL_OUTCTRL) in MODE and verify
	 * LOCK_DET, RESET_N and OUTCTRL all hold without FSM takeover. */
	const uint32_t wantMode=attempt->afterMode|kIOQcomTrionOutCtrl;
	if (!writeRegister(entry->offset+kIOQcomTrionModeOffset,wantMode)) {
		fPllPartial=true;
		attempt->partial=true;
		attempt->reads=fReads;
		attempt->stage="output";
		attempt->detail="global-write-failed";
		return kIOReturnNotReady;
	}
	attempt->stores++;
	uint32_t backMode=0;
	const uint32_t wantMask=kIOQcomTrionLockDet|kIOQcomTrionResetN|kIOQcomTrionOutCtrl;
	if (!readRegister(entry->offset+kIOQcomTrionModeOffset,&backMode)||
	 (backMode&wantMask)!=wantMask||(backMode&kIOQcomTrionFsmEna)) {
		fPllPartial=true;
		attempt->partial=true;
		attempt->afterMode=backMode;
		attempt->reads=fReads;
		attempt->stage="output";
		attempt->detail="global-output-failed";
		return kIOReturnIOError;
	}
	attempt->afterMode=backMode;
	attempt->reads=fReads;
	attempt->outputEnabled=true;
	attempt->partial=false;
	attempt->stage="output";
	attempt->detail="pll-started";
	return kIOReturnSuccess;
}

/* C5-08: controlled Trion PLL stop (exact SM8150 clk_trion_pll_disable sequence:
 * clear MODE.OUTCTRL -> clear USER_CTL[2:0] -> write OPMODE=STANDBY while keeping
 * RESET_N=1 so L/CAL_L/ALPHA stay intact -> bounded poll !LOCK_DET). Every store
 * routes through stepHandoffPll() and the single bounded store helper, keeping
 * the single volatile store invariant intact. */
IOReturn
IOQcomDispCC::stopPll(uint32_t localID,IOQcomPllStop *attempt)
{
	if (!attempt) return kIOReturnBadArgument;
	memset(attempt,0,sizeof *attempt);
	const DispPll *entry=dispPllEntry(localID);
	if (!entry) {
		attempt->stage="admission";
		attempt->detail="pll-not-published";
		return kIOReturnNotFound;
	}
	if (!fRegistered||!fMapped||!fWindow.base) {
		attempt->stage="admission";
		attempt->detail="window-absent";
		return kIOReturnNotReady;
	}
	if (fPllPartial) {
		attempt->uncertain=true;
		attempt->reads=fReads;
		attempt->stage="admission";
		attempt->detail="partial-start-latched";
		return kIOReturnBusy;
	}
	uint32_t mode=0,lVal=0,calVal=0,userCtl=0,opmode=0,alphaVal=0;
	if (!readRegister(entry->offset+kIOQcomTrionModeOffset,&mode)||
	 !readRegister(entry->offset+kIOQcomTrionLOffset,&lVal)||
	 !readRegister(entry->offset+kIOQcomTrionCalLOffset,&calVal)||
	 !readRegister(entry->offset+kIOQcomTrionUserCtlOffset,&userCtl)||
	 !readRegister(entry->offset+kIOQcomTrionOpmodeOffset,&opmode)||
	 !readRegister(entry->offset+kIOQcomTrionAlphaOffset,&alphaVal)) {
		attempt->reads=fReads;
		attempt->stage="admission";
		attempt->detail="read-refused";
		return kIOReturnNotReady;
	}
	attempt->beforeMode=mode;
	attempt->afterMode=mode;
	attempt->beforeOpmode=opmode;
	attempt->afterOpmode=opmode;
	attempt->beforeUser=userCtl;
	attempt->afterUser=userCtl;
	attempt->reads=fReads;
	if (mode&(kIOQcomTrionFsmEna|kIOQcomTrionFsmReset)) {
		attempt->stage="admission";
		attempt->detail="fsm-controlled";
		return kIOReturnUnsupported;
	}
	const char *childDetail=NULL;
	if (!dispPll1ChildrenIdle(&attempt->blockingRoot,&attempt->blockingSel,
	 &attempt->blockingCmd,&childDetail)) {
		attempt->reads=fReads;
		attempt->stage="children";
		attempt->detail=childDetail?childDetail:"child-using-pll";
		return strcmp(attempt->detail,"child-read-refused")==0?kIOReturnNotReady:kIOReturnBusy;
	}
	if ((mode&kIOQcomTrionStandbyLiveMask)==0&&opmode==kIOQcomTrionStandby&&
	 (userCtl&kIOQcomTrionOutMask)==0) {
		attempt->reads=fReads;
		attempt->stopped=true;
		attempt->outputDisabled=true;
		attempt->alreadyStopped=true;
		attempt->stage="admission";
		attempt->detail="already-stopped";
		return kIOReturnSuccess;
	}
	if (!(mode&kIOQcomTrionResetN)) {
		attempt->stage="admission";
		attempt->detail="in-reset";
		return kIOReturnNotReady;
	}
	if (!lVal||!calVal) {
		attempt->stage="admission";
		attempt->detail="not-configured";
		return kIOReturnNotReady;
	}
	if (lVal!=entry->expectedL||calVal!=entry->expectedCal||
	 (alphaVal&0xffffu)!=entry->expectedAlpha) {
		attempt->stage="admission";
		attempt->detail="config-mismatch";
		return kIOReturnUnsupported;
	}
	/* Stage 1 (disable-output): clear global MODE.OUTCTRL and read back. */
	if (mode&kIOQcomTrionOutCtrl) {
		SweetDispPllOp sop={};
		IOReturn sra=stepHandoffPll(kSweetDispPll1,kSweetDispPllStepDisableGlobal,0,&sop);
		if (sra!=kIOReturnSuccess) {
			attempt->reads=fReads;
			attempt->stage="disable-output";
			attempt->detail=sop.detail?sop.detail:"global-disable-failed";
			return sra;
		}
		attempt->stores+=sop.stores;
		uint32_t backMode=0;
		if (!readRegister(entry->offset+kIOQcomTrionModeOffset,&backMode)||
		 (backMode&kIOQcomTrionOutCtrl)) {
			fPllPartial=true;
			attempt->uncertain=true;
			attempt->afterMode=backMode;
			attempt->reads=fReads;
			attempt->stage="disable-output";
			attempt->detail="global-disable-verify-failed";
			return kIOReturnIOError;
		}
		attempt->afterMode=backMode;
	}
	/* Stage 2 (disable-output): clear USER_CTL[2:0] preserving upper bits. */
	if (userCtl&kIOQcomTrionOutMask) {
		SweetDispPllOp sop={};
		IOReturn srb=stepHandoffPll(kSweetDispPll1,kSweetDispPllStepDisableOut,0,&sop);
		if (srb!=kIOReturnSuccess) {
			if (attempt->stores) { fPllPartial=true; attempt->uncertain=true; }
			attempt->reads=fReads;
			attempt->stage="disable-output";
			attempt->detail=sop.detail?sop.detail:"output-disable-failed";
			return srb;
		}
		attempt->stores+=sop.stores;
		uint32_t backUser=0;
		if (!readRegister(entry->offset+kIOQcomTrionUserCtlOffset,&backUser)||
		 (backUser&kIOQcomTrionOutMask)) {
			fPllPartial=true;
			attempt->uncertain=true;
			attempt->afterUser=backUser;
			attempt->reads=fReads;
			attempt->stage="disable-output";
			attempt->detail="output-disable-verify-failed";
			return kIOReturnIOError;
		}
		attempt->afterUser=backUser;
	}
	attempt->outputDisabled=true;
	/* Stage 3 (stop-wait): write OPMODE=STANDBY (0) keeping RESET_N=1, then
	 * bounded poll until LOCK_DET clears. Never roll back on timeout. */
	{
		SweetDispPllOp sop={};
		IOReturn src=stepHandoffPll(kSweetDispPll1,kSweetDispPllStepStandby,0,&sop);
		if (src!=kIOReturnSuccess) {
			if (attempt->stores) { fPllPartial=true; attempt->uncertain=true; }
			attempt->reads=fReads;
			attempt->stage="stop-wait";
			attempt->detail=sop.detail?sop.detail:"standby-write-failed";
			return src;
		}
		attempt->stores+=sop.stores;
		attempt->afterOpmode=kIOQcomTrionStandby;
	}
	bool unlocked=false;
	for (unsigned i=1;i<=kIOQcomTrionLockPollLimit;i++) {
		if (i>1) IODelay(kIOQcomTrionLockPollDelayUs);
		uint32_t word=0;
		if (!readRegister(entry->offset+kIOQcomTrionModeOffset,&word)) {
			fPllPartial=true;
			attempt->uncertain=true;
			attempt->reads=fReads;
			attempt->stage="stop-wait";
			attempt->detail="unlock-read-failed";
			return kIOReturnNotReady;
		}
		attempt->polls++;
		attempt->afterMode=word;
		attempt->reads=fReads;
		if (!(word&kIOQcomTrionLockDet)) {
			unlocked=true;
			break;
		}
	}
	if (!unlocked) {
		fPllPartial=true;
		attempt->uncertain=true;
		attempt->timedOut=true;
		attempt->stage="stop-wait";
		attempt->detail="unlock-timeout";
		return kIOReturnNotReady;
	}
	uint32_t backOp=0;
	if (!readRegister(entry->offset+kIOQcomTrionOpmodeOffset,&backOp)||
	 backOp!=kIOQcomTrionStandby||!(attempt->afterMode&kIOQcomTrionResetN)||
	 (attempt->afterMode&kIOQcomTrionStandbyLiveMask)) {
		fPllPartial=true;
		attempt->uncertain=true;
		attempt->afterOpmode=backOp;
		attempt->reads=fReads;
		attempt->stage="stop-wait";
		attempt->detail="stop-verify-failed";
		return kIOReturnIOError;
	}
	attempt->afterOpmode=backOp;
	attempt->reads=fReads;
	attempt->stopped=true;
	attempt->uncertain=false;
	attempt->stage="stop-wait";
	attempt->detail="pll-stopped";
	return kIOReturnSuccess;
}

bool
IOQcomDispCC::start(IOService *provider)
{
	if (fRegistered||fMapped) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=%d detail=already-started\n",
		 kIOReturnBusy);
		return false;
	}
	if (!provider||!super::start(provider)) return false;
	/* The decode tally belongs to this start: it is zeroed before any window
	 * exists, so a ring reader's "reads=0" means the decoder never ran rather
	 * than ran and found nothing. A refused restart returns above and leaves
	 * the running instance's counts alone. */
	fReads=0;
	fWriteFailures=0;
	fWrites=0;
	fLastWrite=0;
	fReadFailures=0;
	fGdscSeen=false;
	fGdscInherited=false;
	fPllPartial=false;
	fBranchDoorPublished=false;
	memset(&fBranchDoor,0,sizeof fBranchDoor);
	fPllDoorPublished=false;
	memset(&fPllDoor,0,sizeof fPllDoor);
	fRcgDoorPublished=false;
	memset(&fRcgDoor,0,sizeof fRcgDoor);
	fDomainDoorPublished=false;
	memset(&fDomainDoor,0,sizeof fDomainDoor);
	if (!validateProperties(provider)) return false;
	if (!mapWindow(provider)) {
		unmapWindow();
		return false;
	}
	fMapped=true;
	/* The entry and this backend are independent IOServices; IOKit does not
	 * order their start. Wait a bounded time for the entry to publish itself,
	 * then refuse with a single line instead of registering into nothing. */
	IOQcomClockProvider *entry=NULL;
	for (unsigned i=0;i<kIOQcomDispProviderWaitTries;i++) {
		entry=IOQcomClockProvider::publishedProvider();
		if (entry) break;
		IOSleep(kIOQcomDispProviderWaitMs);
	}
	if (!entry) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=%d detail=provider-absent\n",
		 kIOReturnNotReady);
		unmapWindow();
		return false;
	}
	IOReturn result=entry->registerController(this);
	if (result!=kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=%d detail=registration-refused\n",
		 result);
		unmapWindow();
		return false;
	}
	fRegistered=true;
	publishClocks();
	publishDomains();
	publishPlls();
	if (!publishBranchHandoff()) {
		entry->withdrawController(this);
		fRegistered=false;
		unmapWindow();
		return false;
	}
	if (!publishPllHandoff()) {
		withdrawBranchHandoff();
		entry->withdrawController(this);
		fRegistered=false;
		unmapWindow();
		return false;
	}
	if (!publishRcgHandoff()) {
		withdrawPllHandoff();
		withdrawBranchHandoff();
		entry->withdrawController(this);
		fRegistered=false;
		unmapWindow();
		return false;
	}
	if (!publishDomainHandoff()) {
		withdrawRcgHandoff();
		withdrawPllHandoff();
		withdrawBranchHandoff();
		entry->withdrawController(this);
		fRegistered=false;
		unmapWindow();
		return false;
	}
	/* One aggregate row, and the number it prints is the provider's own sum over
	 * every registered backend, not this driver's opinion of itself. */
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=0 controller=cc%u:0x0 clocks=%u writes=%llu\n",
	 (unsigned)kIOQcomCCDispCC,(unsigned)kIOQcomDispClockCount,
	 (unsigned long long)entry->registeredWrites());
	return true;
}

void
IOQcomDispCC::stop(IOService *provider)
{
	unsigned released=fMapped?1:0;
	unsigned withdrawn=0;
	withdrawDomainHandoff();
	withdrawRcgHandoff();
	withdrawPllHandoff();
	withdrawBranchHandoff();
	if (fRegistered) {
		IOQcomClockProvider *entry=IOQcomClockProvider::publishedProvider();
		if (entry&&entry->withdrawController(this)==kIOReturnSuccess) withdrawn=1;
		fRegistered=false;
	}
	unmapWindow();
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=dispcc phase=stop result=0 released=%u withdrawn=%u\n",
	 released,withdrawn);
	super::stop(provider);
}

void
IOQcomDispCC::free(void)
{
	withdrawDomainHandoff();
	withdrawRcgHandoff();
	withdrawPllHandoff();
	withdrawBranchHandoff();
	unmapWindow();
	super::free();
}

uint32_t
IOQcomDispCC::clockControllerID(void) const
{
	return kIOQcomCCDispCC;
}

bool
IOQcomDispCC::ownsHandoffClock(uint32_t localID) const
{
	if (!fRegistered||!fMapped||!fWindow.base) return false;
	for (unsigned i=0;i<sizeof dispHandoffBranches/sizeof dispHandoffBranches[0];i++) {
		if (dispHandoffBranches[i].localID==localID)
			return true;
	}
	/* C6-10: core coordination public handles cover migrated GDSC, PLL1, AHB RCG,
	 * and MDP RCG in addition to the 10 display branches above (zero MMIO). */
	if (localID==kIOQcomDispMdpSrc||localID==kIOQcomDispMdssCoreGdsc||
	    localID==kIOQcomDispPll1||localID==kIOQcomDispAhbSrc)
		return true;
	return false;
}

IOReturn
IOQcomDispCC::copyClockInfo(uint32_t localID,IOQcomClockInfo *info)
{
	if (!info) return kIOReturnBadArgument;
	const DispClock *entry=dispEntry(localID);
	if (!entry) return kIOReturnNotFound;
	memset(info,0,sizeof *info);
	info->controller=kIOQcomCCDispCC;
	info->localID=entry->localID;
	info->kind=entry->kind;
	info->halt=entry->halt;
	info->capabilities=entry->capabilities;
	info->accessDeps=entry->accessDeps;
	info->domain=entry->domain;
	info->possibleCount=entry->parents;
	for (unsigned i=0;i<entry->parents;i++) info->possible[i]=entry->parent[i];
	for (unsigned i=0;i<kIOQcomCornerCount;i++) info->cornerMaxHz[i]=entry->corner[i];
	info->pinned=entry->pinned;
	/* Nothing in this candidate reads the window, so no enable bit was
	 * observed. Setting this from a guess would make the first real decode
	 * look like a confirmation of it. */
	info->inheritedOn=false;
	return kIOReturnSuccess;
}

/* C6-02: the decode the card asked for, in the shape C2-02 already established
 * - read the registers the vendor decoder reads, decode the fields it decodes,
 * and state a rate only when every operand of the vendor formula is known.
 *
 * The branch decode reads two registers: its own CBCR, and the CFG of the
 * source it declares as its parent. That second read is not a shortcut across
 * an ownership boundary: the source is this backend's own published resource
 * with its own descriptor, and clk_branch2 has no divider of its own, so the
 * branch's rate is its parent's rate by construction. What the read does not
 * do is publish that rate as a capability: QueryRate stays unadvertised,
 * because a PLL-selected source makes it Unknown on this board, and a
 * capability that answers Unknown most of the time is not one this candidate
 * can honour.
 *
 * Both decoders report their own refusals. A read the window bound refuses is
 * NotReady; a field combination the vendor decoder has no meaning for (a
 * selector outside parent_map_5, a non-zero mode field on an mnd_width 0 RCG)
 * is BadArgument. Neither is a guess, and neither is a crash.
 *
 * Ordering note, so a later reader does not "fix" it: stop() withdraws the
 * controller from the provider before unmapWindow() clears the view, so no
 * handle can be decoded through a released window. The read helper re-reads
 * the view into a local before its bound check, so the worst a stop racing a
 * decode can produce is one refused read, reported as NotReady. */
IOReturn
IOQcomDispCC::copyClockState(uint32_t localID,IOQcomClockState *state)
{
	if (!state) return kIOReturnBadArgument;
	const DispClock *entry=dispEntry(localID);
	if (!entry) return kIOReturnNotFound;
	memset(state,0,sizeof *state);
	char resource[kIOQcomLogBuf];
	dispResource(resource,sizeof resource,entry->localID);
	if (!fMapped||!fWindow.base) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s phase=query result=%d detail=window-absent\n",
		 resource,kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (entry->kind==kIOQcomClockRCG) return decodeSource(entry->localID,state,resource);
	return decodeBranch(entry->localID,state,resource);
}

/* clk_branch2: enable in bit 0, halt status in bit 31, and halt_check
 * BRANCH_HALT means the bit is the hardware's answer. The rate comes from the
 * source this branch declares, decoded with the same fields
 * clk_rcg2_recalc_rate reads; a source selected from a PLL is Unknown and is
 * reported as Unknown with the raw fields that would let C6-05 name it. */
IOReturn
IOQcomDispCC::decodeBranch(uint32_t localID,IOQcomClockState *state,const char *resource)
{
	const DispClock *entry=dispEntry(localID);
	if (!entry) return kIOReturnNotFound;
	uint32_t cbcr=0;
	if (!readRegister(entry->offset,&cbcr)) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s phase=decode result=%d detail=register-read-failed offset=%#x\n",
		 resource,kIOReturnNotReady,entry->offset);
		return kIOReturnNotReady;
	}
	state->raw[0]=cbcr;
	state->enableBit=(cbcr&kIOQcomDispBranchEnable)!=0;
	state->clockOffBit=(cbcr&kIOQcomDispBranchClockOff)!=0;
	state->haltTrusted=(entry->halt==kIOQcomHaltCheck);
	if (!entry->parents) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s phase=decode result=0 detail=no-parent enable=%u off=%u raw=%#x known=0\n",
		 resource,state->enableBit?1u:0u,state->clockOffBit?1u:0u,cbcr);
		return kIOReturnSuccess;
	}
	state->selected=entry->parent[0];
	unsigned sel=0,div=0;
	uint64_t hz=0;
	bool known=false;
	if (entry->parent[0].source==kIOQcomSourceLocal) {
		/* The declared parent is this backend's own source: decode it from its
		 * own registers instead of assuming what it was last asked for. */
		const DispClock *src=dispEntry(entry->parent[0].localID);
		uint32_t cmd=0,cfg=0;
		if (!src||src->kind!=kIOQcomClockRCG||
		 !readRegister(src->offset,&cmd)||
		 !readRegister(src->offset+kIOQcomDispCfgRegOffset,&cfg)) {
			SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s phase=decode result=%d detail=source-read-failed offset=%#x\n",
			 resource,kIOReturnNotReady,src?src->offset:0u);
			return kIOReturnNotReady;
		}
		sel=(cfg>>kIOQcomDispCfgSrcSelShift)&kIOQcomDispCfgSrcSelMask;
		div=cfg&kIOQcomDispCfgSrcDivMask;
		for (unsigned i=0;i<src->parents;i++) {
			if (src->parent[i].localID!=sel) continue;
			if (src->parent[i].source==kIOQcomSourceXO) {
				uint64_t parentHz=kIOQcomDispXoHz;
				hz=div?(parentHz*2)/(div+1):parentHz;
				known=true;
			}
			break;
		}
	} else if (entry->parent[0].source==kIOQcomSourceXO) {
		hz=kIOQcomDispXoHz;
		known=true;
	}
	if (known) {
		state->configuredHz=hz;
		state->rateKnown=true;
	}
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s phase=decode result=0 detail=%s enable=%u off=%u raw=%#x src-sel=%u src-div=%u hz=%llu known=%u\n",
	 resource,known?"configured":"parent-rate-unknown",state->enableBit?1u:0u,
	 state->clockOffBit?1u:0u,cbcr,sel,div,(unsigned long long)state->configuredHz,
	 state->rateKnown?1u:0u);
	return kIOReturnSuccess;
}

/* clk_rcg2 with mnd_width 0 and hid_width 5. The vendor decoder reads exactly
 * three things out of CFG here - the hidden divider, the source selector and
 * (only when mnd_width is non-zero) the mode field - so a non-zero mode on this
 * clock is a configuration this descriptor does not describe, not a divider
 * this decoder should invent an interpretation for. */
IOReturn
IOQcomDispCC::decodeSource(uint32_t localID,IOQcomClockState *state,const char *resource)
{
	const DispClock *entry=dispEntry(localID);
	if (!entry) return kIOReturnNotFound;
	uint32_t cmd=0,cfg=0;
	if (!readRegister(entry->offset,&cmd)||
	 !readRegister(entry->offset+kIOQcomDispCfgRegOffset,&cfg)) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=%s phase=decode result=%d detail=register-read-failed offset=%#x\n",
		 resource,kIOReturnNotReady,entry->offset);
		return kIOReturnNotReady;
	}
	state->raw[0]=cmd;
	state->raw[1]=cfg;
	state->updatePending=(cmd&kIOQcomDispCmdUpdate)!=0;
	state->rootOff=(cmd&kIOQcomDispCmdRootOff)!=0;
	state->enableBit=(cmd&kIOQcomDispCmdRootEn)!=0;
	state->clockOffBit=state->rootOff;
	/* clk_rcg2 has no branch halt status: ROOT_OFF alone is not a halt poll
	 * and this backend never claims a stopped source from it. */
	state->haltTrusted=false;
	unsigned div=cfg&kIOQcomDispCfgSrcDivMask;
	/* clk_rcg2_calc_rate divides only when the field is non-zero. */
	state->divX2=div?(div+1):0;
	unsigned sel=(cfg>>kIOQcomDispCfgSrcSelShift)&kIOQcomDispCfgSrcSelMask;
	unsigned mode=(cfg>>kIOQcomDispCfgModeShift)&kIOQcomDispCfgModeMask;
	const IOQcomClockParent *match=NULL;
	for (unsigned i=0;i<entry->parents;i++) {
		if (entry->parent[i].localID==sel) { match=&entry->parent[i]; break; }
	}
	if (!match) {
		/* Selectors 2, 3, 6 and 7 are not in disp_cc_parent_map_5 and 7 is the
		 * test selector: a source this descriptor cannot name. */
		state->selected.source=kIOQcomSourceUnknown;
		state->selected.controller=0;
		state->selected.localID=sel;
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s phase=decode result=%d detail=src-invalid sel=%u raw=%#x,%#x\n",
		 resource,kIOReturnBadArgument,sel,cmd,cfg);
		return kIOReturnBadArgument;
	}
	state->selected=*match;
	if (mode!=0) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=%s phase=decode result=%d detail=mode-unsupported mode=%u raw=%#x,%#x\n",
		 resource,kIOReturnBadArgument,mode,cmd,cfg);
		return kIOReturnBadArgument;
	}
	if (state->updatePending) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s phase=decode result=0 detail=update-pending sel=%u div=%u raw=%#x,%#x known=0\n",
		 resource,sel,div,cmd,cfg);
		return kIOReturnSuccess;
	}
	uint64_t parentHz=0;
	if (match->source!=kIOQcomSourceXO) {
		SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s phase=decode result=0 detail=parent-rate-unknown sel=%u div=%u raw=%#x,%#x known=0\n",
		 resource,sel,div,cmd,cfg);
		return kIOReturnSuccess;
	}
	parentHz=kIOQcomDispXoHz;
	state->configuredHz=state->divX2?(parentHz*2)/state->divX2:parentHz;
	state->rateKnown=true;
	SWEET_LOG_INFO("SWEET CLOCK: planID=C6 resource=%s phase=decode result=0 detail=configured sel=%u div=%u div2=%u hz=%llu raw=%#x,%#x known=1\n",
	 resource,sel,div,state->divX2,(unsigned long long)state->configuredHz,cmd,cfg);
	return kIOReturnSuccess;
}

bool
IOQcomDispCC::copyClockName(uint32_t localID,char *buffer,unsigned size)
{
	if (!buffer||!size) return false;
	const DispClock *entry=dispEntry(localID);
	if (!entry) return false;
	snprintf(buffer,size,"%s",entry->name);
	return true;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
