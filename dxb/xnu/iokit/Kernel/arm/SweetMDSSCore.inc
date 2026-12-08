/* SM8150-v2 core resources, under the existing MDSS clock owner/gate/timer.
 * Register facts: LG gdsc-regulator.c, dispcc-sm8150.c, clk-alpha-pll.c and
 * clk-rcg2.c. This is an original asynchronous implementation, not Linux CCF.
 * No PHY PLL, pixel root, reset, solver, automatic collapse or rail withdrawal.
 */
bool SweetMDSS::coreBusy(void) const
{ return fCorePhase>CoreIdle && fCorePhase<CoreReady; }
bool SweetMDSS::coreConfigAccessible(void)
{
 /* LG's GDSC ahb_clk is GCC_DISP_AHB, outside the switchable MDSS domain.
  * Requiring DISPCC_AHB/MDP here would make a powered-off domain impossible
  * to enable. Do not read MDSS, DSI, display RSC or PHY through this check. */
 return dp_gcc && dp_dispcc && (dp_rd(dp_gcc,GCC_DISP_AHB)&CBCR_ENABLE);
}
IOReturn SweetMDSS::ensureCoreCoordBinding(void)
{
 if (fCoreCoordBinding) return kIOReturnSuccess;
 const uint32_t ids[kSweetClockLeaseCoreCoordCount]={
  kSweetDispClockLocalMdssGdsc,
  kSweetDispClockLocalPll1,
  kSweetDispClockLocalAhbSrc,
  kSweetDispClockLocalMdpSrc,
  kSweetDispClockLocalAhb,
  kSweetDispClockLocalMdp,
 };
 SweetClockLeaseBindOp bop={};
 IOReturn rc=sweet_clock_lease_door_bind(this,"SweetMDSS-Core",
     kSweetClockLeaseControllerDispCC,ids,kSweetClockLeaseCoreCoordCount,
     kSweetClockLeaseCoreCoordMask,&bop);
 if (rc!=kIOReturnSuccess || !bop.bindingID ||
     bop.handleCount!=kSweetClockLeaseCoreCoordCount) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: core-bind result=%d detail=%s owner=%s handles=%u mask=%#x\n",
      (int)rc,bop.detail?bop.detail:"bind-refused",bop.owner?bop.owner:"none",
      bop.handleCount,(unsigned)kSweetClockLeaseCoreCoordMask);
  return rc!=kIOReturnSuccess ? rc : kIOReturnNotReady;
 }
 fCoreCoordBinding=bop.bindingID;
 fCoreCoordGeneration=bop.generation;
 fCoreCoordFirstHandle=bop.firstHandleToken;
 SWEET_LOG_INFO("SWEET MDSS CORE: core-bind owner=%s binding=%u generation=%llu handles=%u mask=%#x first-handle=%llu\n",
     bop.owner?bop.owner:"unknown",fCoreCoordBinding,
     (unsigned long long)fCoreCoordGeneration,bop.handleCount,bop.mask,
     (unsigned long long)fCoreCoordFirstHandle);
 return kIOReturnSuccess;
}

bool SweetMDSS::coreCoordLeaseValid(void) const
{
 if (!fCoreCoordBinding || fCoreCoordToken<=kSweetClockLeaseTokenBase) return false;
 return sweet_clock_lease_door_validate(fCoreCoordBinding,fCoreCoordToken)==kIOReturnSuccess;
}

void SweetMDSS::releaseCoreCoordLease(bool unbind)
{
 if (fCoreCoordToken && fCoreCoordBinding) {
  const char *role=fCoreCold ? "core-cold" : "core-warm";
  SweetClockLeaseOp lop={};
  IOReturn rc=sweet_clock_lease_door_release(fCoreCoordBinding,fCoreCoordToken,role,false,&lop);
  if (rc==kIOReturnSuccess) {
   SWEET_LOG_INFO("SWEET MDSS CORE: core-coord op=release role=%s token=%llu owner=%s binding=%u generation=%llu holders=%u\n",
       role,(unsigned long long)fCoreCoordToken,lop.owner?lop.owner:"unknown",
       fCoreCoordBinding,(unsigned long long)lop.generation,lop.holders);
  }
  fCoreCoordToken=0;
 }
 if (unbind && fCoreCoordBinding) {
  sweet_clock_lease_door_unbind(fCoreCoordBinding);
  fCoreCoordBinding=0;
  fCoreCoordGeneration=0;
  fCoreCoordFirstHandle=0;
 }
}

bool SweetMDSS::corePLLReady(unsigned pll)
{
 if (pll>1) return false;
 bool configured=(fCoreProgrammedPLL&(1u<<pll))!=0;
 /* C6-08/C6-10: both disp_cc_pll0 (read-only) and disp_cc_pll1 (read/write)
  * are queried solely through IOQcomDispCC via SweetDispPllDoor. */
 SweetDispPllQuery q={};
 if (sweet_disp_pll_door_query(pll,&q)!=kIOReturnSuccess || !q.readable) return false;
 if (!(q.mode&0x80000000u) || (q.mode&0x00700080u)) return false;
 if (configured) {
  const uint32_t baseOff=(pll==kSweetDispPll1)?kSweetDispPll1BaseOffset:kSweetDispPll0BaseOffset;
  observeLineageValue("core-pll-mode",baseOff,5u,q.mode,5u,false);
  observeLineageValue("core-pll-opmode",baseOff+0x38u,1u,q.opmode,~0u,false);
  observeLineageValue("core-pll-output",baseOff+0xcu,1u,q.userCtl,1u,false);
  observeLineageValue("core-pll-L",baseOff+4u,pll ? 0x1fu : 0x47u,q.lVal,~0u,false);
  observeLineageValue("core-pll-alpha",baseOff+0x40u,pll ? 0x4000u : 0xe000u,q.alphaVal,~0u,false);
  return true;
 }
 return q.ready;
}
bool SweetMDSS::corePLLAdmissible(unsigned pll)
{
 if (corePLLReady(pll)) return true; /* Keep a live PLL; never retune it. */
 SweetDispPllQuery q={};
 if (sweet_disp_pll_door_query(pll,&q)!=kIOReturnSuccess || !q.readable || !q.admissible) return false;
 /* All DISPCC roots which can select these core PLLs, per LG's parent maps.
  * An enabled orphan root is a fault, not permission to restart its parent. */
 const uint32_t roots[]={0x22bc,0x22a4,0x20c8,0x20e0};
 for (unsigned i=0;i<4;++i) {
  uint32_t cmd=0;
  unsigned source=0;
  if (i==0 || i==2) {
   /* C6-09/C6-09b: disp_cc_mdss_ahb_clk_src (0x22bc/0x22c0) and
    * disp_cc_mdss_mdp_clk_src (0x20c8/0x20cc) are owned by IOQcomDispCC. */
   SweetDispRcgQuery rq={};
   uint32_t handoffRoot=(i==0) ? kSweetDispRcgAhb : kSweetDispRcgMdp;
   if (sweet_disp_rcg_door_query(handoffRoot,&rq)!=kIOReturnSuccess || !rq.readable) return false;
   cmd=rq.cmd; source=rq.sel;
  } else {
   cmd=dp_rd(dp_dispcc,roots[i]);
   source=(dp_rd(dp_dispcc,roots[i]+4)>>8)&7u;
  }
  bool selected=pll ? source==4 || source==5 : (i>=2 && source==1);
  if (selected && (!(cmd&0x80000000u) || (cmd&0xf3u))) return false;
 }
 return true;
}
bool SweetMDSS::corePreflight(void)
{
 if (fCoreProfile!=2 || !coreConfigAccessible() || clockBusy() || noCBusy() || dsiBusy()) return false;
 /* C6-07: MDSS core GDSC (0x3000) is owned by IOQcomDispCC via SweetDispDomainDoor. */
 SweetDispDomainQuery dq={};
 if (sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq)!=kIOReturnSuccess ||
     !dq.readable || dq.hwControl || dq.swOverride) return false;
 for (unsigned pll=0;pll<2;++pll) if (!corePLLAdmissible(pll)) return false;
 SweetDispRcgQuery rq={};
 if (sweet_disp_rcg_door_query(kSweetDispRcgAhb,&rq)!=kIOReturnSuccess || !rq.readable || rq.updatePending) return false;
 if (sweet_disp_rcg_door_query(kSweetDispRcgMdp,&rq)!=kIOReturnSuccess || !rq.readable || rq.updatePending) return false;
 return true;
}
bool SweetMDSS::coreReady(void)
{
 SweetDispDomainQuery dq={};
 if (fCorePhase!=CoreReady || fCorePll1Parked || fCoreGdscCollapsed || !coreCoordLeaseValid() || !coreConfigAccessible() ||
     sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq)!=kIOReturnSuccess ||
     !dq.readable || !dq.poweredOn ||
     !corePLLReady(0) || !corePLLReady(1)) return false;
 {
  SweetDispRcgQuery rq={};
  if (sweet_disp_rcg_door_query(kSweetDispRcgAhb,&rq)!=kIOReturnSuccess || !rq.readable) return false;
  if (rq.cmd&0x800000f1u) return false;
  observeLineageValue("core-ready-root",kSweetDispRcgAhbCfgOffset,0x40fu,rq.cfg,0x10371fu,false);
  if (sweet_disp_rcg_door_query(kSweetDispRcgMdp,&rq)!=kIOReturnSuccess || !rq.readable) return false;
  if (rq.cmd&0x800000f1u) return false;
  observeLineageValue("core-ready-root",kSweetDispRcgMdpCfgOffset,0x100105u,rq.cfg,0x10371fu,false);
 }
 for (unsigned i=0;i<2;++i) {
  SweetDispBranchQuery bq={};
  if (sweet_disp_branch_door_query(i,&bq)!=kIOReturnSuccess || !bq.readable || bq.clockOff) return false;
  observeLineageValue("core-branch-request",bq.offset,1u,bq.cbcr,1u,false);
 }
 return true;
}
/* C5-08: strict parked-core invariant while disp_cc_pll1 is stopped in
 * configured STANDBY and disp_cc_mdss_ahb_clk_src is parked on XO 19.2 MHz. */
bool SweetMDSS::coreReadyParked(void)
{
 SweetDispDomainQuery dq={};
 if (fCorePhase!=CoreReady || !fCorePll1Parked || !coreCoordLeaseValid() || !coreConfigAccessible() ||
     sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq)!=kIOReturnSuccess ||
     !dq.readable || !dq.poweredOn || !corePLLReady(0)) return false;
 SweetDispPllQuery pq={};
 if (sweet_disp_pll_door_query(kSweetDispPll1,&pq)!=kIOReturnSuccess || !pq.readable ||
     pq.locked || (pq.mode&0x80700081u) || !(pq.mode&0x4u) ||
     pq.opmode!=0u || (pq.userCtl&0x7u)!=0u ||
     pq.lVal!=0x1fu || pq.calVal!=0x44u || (pq.alphaVal&0xffffu)!=0x4000u) return false;
 SweetDispRcgQuery rq={};
 if (sweet_disp_rcg_door_query(kSweetDispRcgAhb,&rq)!=kIOReturnSuccess || !rq.readable ||
     (rq.cmd&0x800000f1u) || rq.sel!=kSweetDispRcgSelXo ||
     !rq.rateKnown || rq.decodedHz!=19200000ULL) return false;
 if (sweet_disp_rcg_door_query(kSweetDispRcgMdp,&rq)!=kIOReturnSuccess || !rq.readable ||
     (rq.cmd&0x800000f1u)) return false;
 for (unsigned i=0;i<2;++i) {
  SweetDispBranchQuery bq={};
  if (sweet_disp_branch_door_query(i,&bq)!=kIOReturnSuccess || !bq.readable || bq.clockOff) return false;
 }
 return true;
}
/* L1-2: strict quiescent-core invariant while CN0=0, SweetMDSS-RSC released,
 * MDP & AHB RCGs parked on XO 19.2 MHz, disp_cc_pll1 in configured STANDBY,
 * and branches {0,1,2,8,9} halted (CBCR_OFF) + branch 7 vote cleared.
 * DISPCC-only reads via single-writer doors: ZERO reads to 0xae00000 (MDSS/DSI). */
bool SweetMDSS::coreReadyQuiescent(void)
{
 SweetDispDomainQuery dq={};
 if (fCoreProfile!=2 || fCorePhase!=CoreReady || !fCoreQuiescentParked || !fCorePll1Parked ||
     fCoreGdscCollapsed ||
     !coreCoordLeaseValid() || !coreConfigAccessible() ||
     fManagedState!=ManagedParked || fManagedConfigBandwidth || fNoCClockToken ||
     fManagedClock || fManagedBandwidth || fManagedToken ||
     sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq)!=kIOReturnSuccess ||
     !dq.readable || !dq.poweredOn || !corePLLReady(0)) return false;
 SweetDispPllQuery pq={};
 if (sweet_disp_pll_door_query(kSweetDispPll1,&pq)!=kIOReturnSuccess || !pq.readable ||
     pq.locked || (pq.mode&0x80700081u) || !(pq.mode&0x4u) ||
     pq.opmode!=0u || (pq.userCtl&0x7u)!=0u ||
     pq.lVal!=0x1fu || pq.calVal!=0x44u || (pq.alphaVal&0xffffu)!=0x4000u) return false;
 SweetDispRcgQuery rq={};
 /* When all child branches of AHB/MDP RCG are OFF, hardware may assert ROOT_OFF
  * (bit 31); verify no dirty/update bits (0xf1) and XO 19.2 MHz selected. */
 if (sweet_disp_rcg_door_query(kSweetDispRcgAhb,&rq)!=kIOReturnSuccess || !rq.readable ||
     (rq.cmd&0xf1u) || rq.sel!=kSweetDispRcgSelXo ||
     !rq.rateKnown || rq.decodedHz!=19200000ULL) return false;
 if (sweet_disp_rcg_door_query(kSweetDispRcgMdp,&rq)!=kIOReturnSuccess || !rq.readable ||
     (rq.cmd&0xf1u) || rq.sel!=kSweetDispRcgSelXo ||
     !rq.rateKnown || rq.decodedHz!=19200000ULL) return false;
 static const uint32_t kQuiescentOffBranches[5]={0u,1u,2u,8u,9u};
 for (unsigned i=0;i<5;++i) {
  SweetDispBranchQuery bq={};
  if (sweet_disp_branch_door_query(kQuiescentOffBranches[i],&bq)!=kIOReturnSuccess ||
      !bq.readable || !bq.clockOff || (bq.cbcr&1u)) return false;
 }
 SweetDispBranchQuery vq={};
 if (sweet_disp_branch_door_query(kSweetDispBranchNonGdscAhb,&vq)!=kIOReturnSuccess ||
     !vq.readable || (vq.cbcr&1u)) return false;
 return true;
}
/* L1-3: strict collapsed-core invariant while MDSS Core GDSC is collapsed
 * (PWR_ON=0, SW_COLLAPSE=1), display ARC is lowered off Turbo, CN0=0,
 * SweetMDSS-RSC released, MDP/AHB RCGs on XO, disp_cc_pll1 in STANDBY, and
 * branches {0,1,2,8,9} halted + branch 7 vote cleared. DISPCC-only reads via
 * single-writer doors: ZERO reads to MDSS/DSI/RSC while collapsed. */
bool SweetMDSS::coreReadyCollapsed(void)
{
 SweetDispDomainQuery dq={};
 if (fCoreProfile!=2 || fCorePhase!=CoreReady || !fCoreGdscCollapsed || !fCoreArcParked ||
     !fCoreQuiescentParked || !fCorePll1Parked || fManagedARC ||
     !coreCoordLeaseValid() || !coreConfigAccessible() ||
     fManagedState!=ManagedParked || fManagedConfigBandwidth || fNoCClockToken ||
     fManagedClock || fManagedBandwidth || fManagedToken ||
     sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq)!=kIOReturnSuccess ||
     !dq.readable || dq.powerOn || dq.hwControl || dq.swOverride || !dq.swCollapse ||
     !corePLLReady(0)) return false;
 SweetDispPllQuery pq={};
 if (sweet_disp_pll_door_query(kSweetDispPll1,&pq)!=kIOReturnSuccess || !pq.readable ||
     pq.locked || (pq.mode&0x80700081u) || !(pq.mode&0x4u) ||
     pq.opmode!=0u || (pq.userCtl&0x7u)!=0u ||
     pq.lVal!=0x1fu || pq.calVal!=0x44u || (pq.alphaVal&0xffffu)!=0x4000u) return false;
 SweetDispRcgQuery rq={};
 if (sweet_disp_rcg_door_query(kSweetDispRcgAhb,&rq)!=kIOReturnSuccess || !rq.readable ||
     (rq.cmd&0xf1u) || rq.sel!=kSweetDispRcgSelXo ||
     !rq.rateKnown || rq.decodedHz!=19200000ULL) return false;
 if (sweet_disp_rcg_door_query(kSweetDispRcgMdp,&rq)!=kIOReturnSuccess || !rq.readable ||
     (rq.cmd&0xf1u) || rq.sel!=kSweetDispRcgSelXo ||
     !rq.rateKnown || rq.decodedHz!=19200000ULL) return false;
 static const uint32_t kQuiescentOffBranches[5]={0u,1u,2u,8u,9u};
 for (unsigned i=0;i<5;++i) {
  SweetDispBranchQuery bq={};
  if (sweet_disp_branch_door_query(kQuiescentOffBranches[i],&bq)!=kIOReturnSuccess ||
      !bq.readable || !bq.clockOff || (bq.cbcr&1u)) return false;
 }
 SweetDispBranchQuery vq={};
 if (sweet_disp_branch_door_query(kSweetDispBranchNonGdscAhb,&vq)!=kIOReturnSuccess ||
     !vq.readable || (vq.cbcr&1u)) return false;
 return true;
}
IOReturn SweetMDSS::switchAhbRcgSync(uint32_t parentSel,uint64_t targetHz,SweetDispRcgQuery *postOut)
{
 if (postOut) *postOut={};
 SweetDispRcgOp op={};
 IOReturn rc=sweet_disp_rcg_door_step(kSweetDispRcgAhb,kSweetDispRcgStepProgram,parentSel,targetHz,&op);
 if (rc!=kIOReturnSuccess) return rc;
 op={};
 rc=sweet_disp_rcg_door_step(kSweetDispRcgAhb,kSweetDispRcgStepUpdate,parentSel,targetHz,&op);
 if (rc!=kIOReturnSuccess) return rc;
 SweetDispRcgQuery rq={};
 bool done=false;
 for (unsigned i=1;i<=512u;++i) {
  if (i>1u) delay(1);
  if (sweet_disp_rcg_door_query(kSweetDispRcgAhb,&rq)!=kIOReturnSuccess || !rq.readable)
   return kIOReturnNotReady;
  if (!rq.updatePending && !(rq.cmd&0xf1u)) { done=true; break; }
 }
 if (!done || (rq.cmd&0x800000f1u) || rq.sel!=parentSel || !rq.rateKnown || rq.decodedHz!=targetHz)
  return done ? kIOReturnIOError : kIOReturnTimeout;
 if (postOut) *postOut=rq;
 return kIOReturnSuccess;
}
IOReturn SweetMDSS::switchMdpRcgSync(uint32_t parentSel,uint64_t targetHz,SweetDispRcgQuery *postOut)
{
 if (postOut) *postOut={};
 SweetDispRcgOp op={};
 IOReturn rc=sweet_disp_rcg_door_step(kSweetDispRcgMdp,kSweetDispRcgStepProgram,parentSel,targetHz,&op);
 if (rc!=kIOReturnSuccess) return rc;
 op={};
 rc=sweet_disp_rcg_door_step(kSweetDispRcgMdp,kSweetDispRcgStepUpdate,parentSel,targetHz,&op);
 if (rc!=kIOReturnSuccess) return rc;
 SweetDispRcgQuery rq={};
 bool done=false;
 for (unsigned i=1;i<=512u;++i) {
  if (i>1u) delay(1);
  if (sweet_disp_rcg_door_query(kSweetDispRcgMdp,&rq)!=kIOReturnSuccess || !rq.readable)
   return kIOReturnNotReady;
  if (!rq.updatePending && !(rq.cmd&0xf1u)) { done=true; break; }
 }
 if (!done || (rq.cmd&0x800000f1u) || rq.sel!=parentSel || !rq.rateKnown || rq.decodedHz!=targetHz)
  return done ? kIOReturnIOError : kIOReturnTimeout;
 if (postOut) *postOut=rq;
 return kIOReturnSuccess;
}
IOReturn SweetMDSS::setCoreBranchSync(uint32_t branch,bool enable,SweetDispBranchQuery *postOut)
{
 if (postOut) *postOut={};
 SweetDispBranchOp op={};
 IOReturn rc=sweet_disp_branch_door_vote(branch,enable,&op);
 if (rc!=kIOReturnSuccess || op.stores!=1u) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: core-branch-park branch=%u enable=%u result=%d stage=%s detail=%s owner=%s direct-writes=0 owner-writes=%llu\n",
      branch,enable?1u:0u,(int)rc,op.stage?op.stage:"handoff",op.detail?op.detail:"refused",
      op.owner?op.owner:"none",(unsigned long long)op.ownerWrites);
  return rc!=kIOReturnSuccess ? rc : kIOReturnIOError;
 }
 SweetDispBranchQuery bq={};
 bool done=false;
 for (unsigned i=1;i<=512u;++i) {
  if (i>1u) delay(1);
  if (sweet_disp_branch_door_query(branch,&bq)!=kIOReturnSuccess || !bq.readable)
   return kIOReturnNotReady;
  if (enable ? (!bq.clockOff && (bq.cbcr&1u)) : (bq.clockOff && !(bq.cbcr&1u))) { done=true; break; }
 }
 if (!done) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: core-branch-park branch=%u enable=%u result=%d detail=halt-timeout after=%#x direct-writes=0 owner-writes=%llu\n",
      branch,enable?1u:0u,(int)kIOReturnTimeout,bq.cbcr,(unsigned long long)op.ownerWrites);
  return kIOReturnTimeout;
 }
 SWEET_LOG_INFO("SWEET MDSS CORE: core-branch-park branch=%u enable=%u before=%#x want=%#x after=%#x direct-writes=0 owner-writes=%llu\n",
     branch,enable?1u:0u,op.before,op.want,bq.cbcr,(unsigned long long)op.ownerWrites);
 if (postOut) *postOut=bq;
 return kIOReturnSuccess;
}
IOReturn SweetMDSS::parkCorePll1(void)
{
 if (fCoreProfile!=2 || fCorePhase!=CoreReady || fCorePll1Parked || !coreReady() ||
     fManagedState!=ManagedParked || fManagedClock || fManagedBandwidth ||
     !fLifecycle.resourcesParked || !fLifecycle.linkPoweredDown ||
     !fLifecycle.panelVotesParked || !fLifecycle.resetHeldLow ||
     !clockCanGate() || clockBusy() || noCBusy() || coreBusy()) return kIOReturnNotReady;
 SweetDispRcgQuery ahb={};
 IOReturn rc=switchAhbRcgSync(kSweetDispRcgSelXo,19200000ULL,&ahb);
 if (rc!=kIOReturnSuccess) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=ahb-xo result=%d; PLL1 left running\n",(int)rc);
  return rc;
 }
 SweetDispPllStopOp sop={};
 rc=sweet_disp_pll_door_stop(kSweetDispPll1,&sop);
 if (rc!=kIOReturnSuccess || !sop.stopped) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=stop result=%d stage=%s detail=%s stores=%u polls=%u unc=%u\n",
      (int)rc,sop.stage?sop.stage:"unknown",sop.detail?sop.detail:"unnamed",
      sop.stores,sop.polls,sop.uncertain?1u:0u);
  return rc!=kIOReturnSuccess ? rc : kIOReturnIOError;
 }
 fCorePll1Parked=true;
 setProperty("SweetDisplayCorePll1Parked",true);
 SWEET_LOG_INFO("SWEET MDSS CORE: pll1-park op=stop ahb-sel=%u ahb-hz=%llu mode=%#x->%#x opmode=%#x usr=%#x stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
     ahb.sel,(unsigned long long)ahb.decodedHz,sop.beforeMode,sop.afterMode,
     sop.afterOpmode,sop.afterUser,sop.stores,sop.polls,
     fCorePllDirectWrites[1],(unsigned long long)sop.ownerWrites);
 return kIOReturnSuccess;
}
IOReturn SweetMDSS::unparkCorePll1(void)
{
 if (fCoreProfile!=2 || fCorePhase!=CoreReady || !fCorePll1Parked || !coreReadyParked())
  return kIOReturnNotReady;
 SweetDispPllRestartOp rop={};
 IOReturn rc=sweet_disp_pll_door_start(kSweetDispPll1,&rop);
 if (rc!=kIOReturnSuccess || !rop.locked || !rop.outputEnabled) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=restart result=%d stage=%s detail=%s stores=%u polls=%u part=%u\n",
      (int)rc,rop.stage?rop.stage:"unknown",rop.detail?rop.detail:"unnamed",
      rop.stores,rop.polls,rop.partial?1u:0u);
  return rc!=kIOReturnSuccess ? rc : kIOReturnIOError;
 }
 SweetDispRcgQuery ahb={};
 rc=switchAhbRcgSync(kSweetDispRcgSelPll1Main,75000000ULL,&ahb);
 if (rc!=kIOReturnSuccess) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=ahb-pll1 result=%d\n",(int)rc);
  return rc;
 }
 fCorePll1Parked=false;
 setProperty("SweetDisplayCorePll1Parked",false);
 if (!coreReady()) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=restart result=%d detail=core-not-ready\n",(int)kIOReturnIOError);
  return kIOReturnIOError;
 }
 SWEET_LOG_INFO("SWEET MDSS CORE: pll1-park op=restart ahb-sel=%u ahb-hz=%llu mode=%#x->%#x opmode=%#x usr=%#x stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
     ahb.sel,(unsigned long long)ahb.decodedHz,rop.beforeMode,rop.afterMode,
     rop.afterOpmode,rop.afterUser,rop.stores,rop.polls,
     fCorePllDirectWrites[1],(unsigned long long)ahb.ownerWrites);
 return kIOReturnSuccess;
}
/* L1-2: after CN0=0 and SweetMDSS-RSC (branch=7) are released during
 * SweetPanelCorePark, park MDP RCG -> XO, AHB RCG -> XO, stop disp_cc_pll1
 * into configured STANDBY, and gate OFF branches {9,8,2,1,0} strictly through
 * IOQcomDispCC single-writer doors. ZERO 0xae00000 (MDSS/DSI) reads here. */
IOReturn SweetMDSS::parkCoreQuiescentClocks(void)
{
 if (fCoreProfile!=2 || fCorePhase!=CoreReady || fCoreQuiescentParked || fCorePll1Parked || !coreReady() ||
     fManagedState!=ManagedParked || fManagedConfigBandwidth || fNoCClockToken ||
     fManagedClock || fManagedBandwidth || fManagedToken ||
     !fLifecycle.resourcesParked || !fLifecycle.linkPoweredDown ||
     !fLifecycle.panelVotesParked || !fLifecycle.resetHeldLow ||
     clockBusy() || noCBusy() || coreBusy()) return kIOReturnNotReady;
 SweetDispRcgQuery mdp={};
 IOReturn rc=switchMdpRcgSync(kSweetDispRcgSelXo,19200000ULL,&mdp);
 if (rc!=kIOReturnSuccess) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: quiescent-park op=mdp-xo result=%d\n",(int)rc);
  return rc;
 }
 SweetDispRcgQuery ahb={};
 rc=switchAhbRcgSync(kSweetDispRcgSelXo,19200000ULL,&ahb);
 if (rc!=kIOReturnSuccess) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: quiescent-park op=ahb-xo result=%d\n",(int)rc);
  return rc;
 }
 SweetDispPllStopOp sop={};
 rc=sweet_disp_pll_door_stop(kSweetDispPll1,&sop);
 if (rc!=kIOReturnSuccess || !sop.stopped) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=stop result=%d stage=%s detail=%s stores=%u polls=%u unc=%u\n",
      (int)rc,sop.stage?sop.stage:"unknown",sop.detail?sop.detail:"unnamed",
      sop.stores,sop.polls,sop.uncertain?1u:0u);
  return rc!=kIOReturnSuccess ? rc : kIOReturnIOError;
 }
 SWEET_LOG_INFO("SWEET MDSS CORE: pll1-park op=stop ahb-sel=%u ahb-hz=%llu mode=%#x->%#x opmode=%#x usr=%#x stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
     ahb.sel,(unsigned long long)ahb.decodedHz,sop.beforeMode,sop.afterMode,
     sop.afterOpmode,sop.afterUser,sop.stores,sop.polls,
     fCorePllDirectWrites[1],(unsigned long long)sop.ownerWrites);
 static const uint32_t kParkBranches[5]={9u,8u,2u,1u,0u};
 SweetDispBranchQuery lastBq={};
 for (unsigned i=0;i<5;++i) {
  rc=setCoreBranchSync(kParkBranches[i],false,&lastBq);
  if (rc!=kIOReturnSuccess) return rc;
 }
 fCorePll1Parked=true;
 fCoreQuiescentParked=true;
 fCoreQuiescentSuspendedMask=0x387u;
 setProperty("SweetDisplayCorePll1Parked",true);
 setProperty("SweetDisplayCoreQuiescentParked",true);
 if (!coreReadyQuiescent()) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: quiescent-park op=park result=%d detail=quiescent-verify-failed\n",(int)kIOReturnIOError);
  return kIOReturnIOError;
 }
 SWEET_LOG_INFO("SWEET MDSS CORE: quiescent-park op=park mdp-sel=%u mdp-hz=%llu ahb-sel=%u ahb-hz=%llu branches-off=%#x pll1-mode=%#x direct-writes=0 owner-writes=%llu\n",
     mdp.sel,(unsigned long long)mdp.decodedHz,ahb.sel,(unsigned long long)ahb.decodedHz,
     fCoreQuiescentSuspendedMask,sop.afterMode,(unsigned long long)lastBq.ownerWrites);
 return kIOReturnSuccess;
}
/* L1-2 wake step 1 (DISPCC-only, ZERO 0xae00000 reads): re-enable branches
 * {0,1,2,8,9} on XO, restart disp_cc_pll1 from STANDBY via C5-07 3-store,
 * switch AHB RCG -> PLL1 75 MHz and MDP RCG -> PLL0 460 MHz.
 * CN0 and SweetMDSS-RSC (branch=7) restore immediately afterward in
 * SweetPanelCoreUnpark before any MDSS/DSI register access. */
IOReturn SweetMDSS::unparkCoreQuiescentClocks(void)
{
 if (!coreReadyQuiescent()) return kIOReturnNotReady;
 static const uint32_t kUnparkBranches[5]={0u,1u,2u,8u,9u};
 for (unsigned i=0;i<5;++i) {
  IOReturn brc=setCoreBranchSync(kUnparkBranches[i],true,NULL);
  if (brc!=kIOReturnSuccess) return brc;
 }
 SweetDispPllRestartOp rop={};
 IOReturn rc=sweet_disp_pll_door_start(kSweetDispPll1,&rop);
 if (rc!=kIOReturnSuccess || !rop.locked || !rop.outputEnabled) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=restart result=%d stage=%s detail=%s stores=%u polls=%u part=%u\n",
      (int)rc,rop.stage?rop.stage:"unknown",rop.detail?rop.detail:"unnamed",
      rop.stores,rop.polls,rop.partial?1u:0u);
  return rc!=kIOReturnSuccess ? rc : kIOReturnIOError;
 }
 SweetDispRcgQuery ahb={};
 rc=switchAhbRcgSync(kSweetDispRcgSelPll1Main,75000000ULL,&ahb);
 if (rc!=kIOReturnSuccess) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: pll1-park op=ahb-pll1 result=%d\n",(int)rc);
  return rc;
 }
 SWEET_LOG_INFO("SWEET MDSS CORE: pll1-park op=restart ahb-sel=%u ahb-hz=%llu mode=%#x->%#x opmode=%#x usr=%#x stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
     ahb.sel,(unsigned long long)ahb.decodedHz,rop.beforeMode,rop.afterMode,
     rop.afterOpmode,rop.afterUser,rop.stores,rop.polls,
     fCorePllDirectWrites[1],(unsigned long long)ahb.ownerWrites);
 SweetDispRcgQuery mdp={};
 rc=switchMdpRcgSync(kSweetDispRcgSelPll0Main,460000000ULL,&mdp);
 if (rc!=kIOReturnSuccess) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: quiescent-park op=mdp-pll0 result=%d\n",(int)rc);
  return rc;
 }
 fCorePll1Parked=false;
 fCoreQuiescentSuspendedMask=0x80u; /* branch=7 remains off until SweetPanelCoreUnpark */
 setProperty("SweetDisplayCorePll1Parked",false);
 if (!coreReady()) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: quiescent-park op=unpark-clocks result=%d detail=core-not-ready\n",(int)kIOReturnIOError);
  return kIOReturnIOError;
 }
 SWEET_LOG_INFO("SWEET MDSS CORE: quiescent-park op=unpark-clocks mdp-sel=%u mdp-hz=%llu ahb-sel=%u ahb-hz=%llu branches-on=0x307 pll1-mode=%#x direct-writes=0 owner-writes=%llu\n",
     mdp.sel,(unsigned long long)mdp.decodedHz,ahb.sel,(unsigned long long)ahb.decodedHz,
     rop.afterMode,(unsigned long long)mdp.ownerWrites);
 return kIOReturnSuccess;
}
/* L1-3 / C5-03: collapse MDSS core GDSC through IOQcomDispCC single-writer
 * door after all clocks, RCGs, PLL1, RSC and CN0 are quiescent. Resets the
 * Display RSC init latch so wake re-runs v2 init after hardware POR (C8-07). */
IOReturn SweetMDSS::collapseCoreGdsc(void)
{
 if (fCoreGdscCollapsed || fCoreArcParked || !coreReadyQuiescent()) return kIOReturnNotReady;
 SweetDispDomainTransitionOp op={};
 IOReturn rc=sweet_disp_domain_door_collapse(kSweetDispDomainMdssCoreGdsc,0xfu,0u,&op);
 if (rc!=kIOReturnSuccess || !op.completed || op.stores!=1u || op.powerOn) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: gdsc-park op=collapse domain=%u result=%d stage=%s detail=%s before=%#x want=%#x after=%#x pwr-on=%u stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
      (unsigned)kSweetDispDomainMdssCoreGdsc,(int)rc,op.stage?op.stage:"collapse",
      op.detail?op.detail:"refused",op.before,op.want,op.after,op.powerOn?1u:0u,
      op.stores,op.polls,fCoreDomainDirectWrites,(unsigned long long)op.ownerWrites);
  return rc!=kIOReturnSuccess ? rc : kIOReturnIOError;
 }
 fCoreGdscCollapsed=true;
 fNoCRSCInitialized=false;
 fNoCRSCInitCursor=0;
 fNoCSlotsOwned=0;
 setProperty("SweetDisplayCoreGdscCollapsed",true);
 SWEET_LOG_INFO("SWEET MDSS CORE: gdsc-park op=collapse domain=%u before=%#x want=%#x after=%#x pwr-on=0 stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
     (unsigned)kSweetDispDomainMdssCoreGdsc,op.before,op.want,op.after,
     op.stores,op.polls,fCoreDomainDirectWrites,(unsigned long long)op.ownerWrites);
 return kIOReturnSuccess;
}
/* L1-3 / C5-02: cold power-on of MDSS core GDSC through IOQcomDispCC single-
 * writer door AFTER display ARC has returned to Turbo and BEFORE core clocks
 * are unparked. Latches fCoreColdRebuildPending so wake logs C8-07 lost-state
 * and verifies Display RSC / pipeline cold rebuild. */
IOReturn SweetMDSS::powerOnCoreGdsc(void)
{
 if (fCoreProfile!=2 || fCorePhase!=CoreReady || !fCoreGdscCollapsed || fCoreArcParked ||
     !fManagedARC || !fCoreQuiescentParked || !fCorePll1Parked ||
     !coreCoordLeaseValid() || !coreConfigAccessible()) return kIOReturnNotReady;
 SweetDispDomainTransitionOp op={};
 IOReturn rc=sweet_disp_domain_door_power_on(kSweetDispDomainMdssCoreGdsc,&op);
 if (rc!=kIOReturnSuccess || !op.completed || op.stores!=1u || !op.powerOn) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: gdsc-park op=power-on domain=%u result=%d stage=%s detail=%s before=%#x want=%#x after=%#x pwr-on=%u stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
      (unsigned)kSweetDispDomainMdssCoreGdsc,(int)rc,op.stage?op.stage:"power-on",
      op.detail?op.detail:"refused",op.before,op.want,op.after,op.powerOn?1u:0u,
      op.stores,op.polls,fCoreDomainDirectWrites,(unsigned long long)op.ownerWrites);
  return rc!=kIOReturnSuccess ? rc : kIOReturnIOError;
 }
 fCoreGdscCollapsed=false;
 fCoreColdRebuildPending=true;
 setProperty("SweetDisplayCoreGdscCollapsed",false);
 SWEET_LOG_INFO("SWEET MDSS CORE: gdsc-park op=power-on domain=%u before=%#x want=%#x after=%#x pwr-on=1 detail=%s stores=%u polls=%u direct-writes=%u owner-writes=%llu\n",
     (unsigned)kSweetDispDomainMdssCoreGdsc,op.before,op.want,op.after,
     op.detail?op.detail:"cold-transition",op.stores,op.polls,
     fCoreDomainDirectWrites,(unsigned long long)op.ownerWrites);
 return kIOReturnSuccess;
}
/* L1-3 / C8-07: read-only post-collapse hardware observation once core clocks,
 * CN0 (300 MB/s) and Display RSC are restored and lifecycleLinkAccessible() is
 * authorized. Records pre-collapse vs post-POR DISP_INTF_SEL and CTL0_TOP. */
void SweetMDSS::observeColdRebuildState(void)
{
 if (!fCoreColdRebuildPending || !fMaps[9] || !dp_ctl) return;
 uint32_t postIntfSel=dp_rd(fMaps[9]->getVirtualAddress(),0x1004);
 uint32_t postCtlTop=dp_rd(dp_ctl,0x14);
 SWEET_LOG_INFO("SWEET MDSS CORE: cold-rebuild domain=%u intf-sel=%#x->%#x ctl-top=%#x->%#x rsc-reinit=%u\n",
     (unsigned)kSweetDispDomainMdssCoreGdsc,fCorePreCollapseIntfSel,postIntfSel,
     fCorePreCollapseCtlTop,postCtlTop,fNoCRSCInitialized?1u:0u);
 fCoreColdRebuildPending=false;
}
IOReturn SweetMDSS::beginCoreResources(SweetCoreStart kind)
{
 /* Internal typed lifecycle entry; all callers run on the MDSS gate. Cold
  * bring-up is reserved for a future link-init entry, never loss recovery of
  * an existing splash/DMA. The current real takeover calls warm only. */
 if (!fAccepting || isInactive() || fCorePhase!=CoreIdle || !fClockEnabled ||
     !fRPMh || !fRPMhConsumer || (kind!=SweetCoreWarm && kind!=SweetCoreCold)) return kIOReturnNotReady;
 SweetDisplayPowerStatus power={};
 if (!fManagedARC || fRPMh->copyDisplayPowerStatus(fRPMhConsumer,fManagedARC,&power)!=kIOReturnSuccess ||
     power.state!=SweetRPMhComplete || power.corner!=SweetDisplayTurbo) return kIOReturnNotReady;
 bool cold=kind==SweetCoreCold;
 if (cold) {
  /* No domain-register idle reads while powered off. Refuse ANY previous
   * clock/DMA/IRQ ownership; this is not a resume or failed-transfer retry. */
  if (fClockTouched || fIrqClaimed || fGicTouched || fSourceOwned || fDsiPoisoned ||
      fClockKnownMask || fClockBootToken || fScanoutUsed ||
      fDsiPinned || fDsiPrepared || dsiBusy() || fIrqPhase || fHardwarePool) return kIOReturnBusy;
 } else {
  if (!corePreflight()) return kIOReturnNotReady;
  SweetDispDomainQuery dq={};
  if (sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq)!=kIOReturnSuccess ||
      !dq.readable || !dq.poweredOn || !clockCanGate()) return kIOReturnBusy;
 }
 /* C6-10: bind and acquire public core resource coordination handles & token
  * from IOQcomClockProvider strictly before starting any core hardware phase.
  * Zero local token fallback when the provider is absent or withdrawn. */
 IOReturn brc=ensureCoreCoordBinding();
 if (brc!=kIOReturnSuccess) return brc;
 const char *role=cold ? "core-cold" : "core-warm";
 SweetClockLeaseOp lop={};
 IOReturn lrc=sweet_clock_lease_door_acquire(fCoreCoordBinding,role,
     kSweetClockLeaseCoreCoordMask,false,&lop);
 if (lrc!=kIOReturnSuccess || lop.token<=kSweetClockLeaseTokenBase) {
  SWEET_LOG_ERROR("SWEET MDSS CORE: core-coord op=begin role=%s result=%d detail=%s owner=%s binding=%u\n",
      role,(int)lrc,lop.detail?lop.detail:"acquire-refused",
      lop.owner?lop.owner:"none",fCoreCoordBinding);
  return lrc!=kIOReturnSuccess ? lrc : kIOReturnNotReady;
 }
 fCoreCoordToken=lop.token;
 SWEET_LOG_INFO("SWEET MDSS CORE: core-coord op=begin role=%s token=%llu owner=%s binding=%u generation=%llu handles=%u mask=%#x\n",
     role,(unsigned long long)fCoreCoordToken,lop.owner?lop.owner:"unknown",
     fCoreCoordBinding,(unsigned long long)lop.generation,lop.handleCount,lop.mask);
 /* Warm admission already checked GCC access, domain and idle. Read only
  * the DISPCC local context before this operation changes core resources.
  * Never add this diagnostic register access to the cold-domain path. */
 fClockWarmLocal={};
 if (!cold) captureClockLocal(fClockWarmLocal);
 fCoreCold=cold; fCorePll1Parked=false; fCorePll1StopCapable=sweet_disp_pll_door_can_stop();
 fCoreQuiescentParked=false; fCoreParkConfigToken=0; fCoreQuiescentSuspendedMask=0;
 fCoreGdscCollapsed=false; fCoreArcParked=false; fCoreColdRebuildPending=false;
 fCoreParkArcToken=0; fCorePreCollapseIntfSel=0; fCorePreCollapseCtlTop=0;
 fCorePhase=CoreConfigVote;
 fCoreDeadline=scanout_now()+500000000ULL; fCoreResult=kIOReturnSuccess;
 fCoreWait=0; fCorePLL=fCoreCursor=fCoreRoot=0;
 fCorePllDirectWrites[0]=fCorePllDirectWrites[1]=0;
 fCoreRootDirectWrites[0]=fCoreRootDirectWrites[1]=0;
 fCoreDomainDirectWrites=0; fCoreDomainBefore=fCoreDomainWant=0;
 fClockTimer->setTimeoutUS(1);
 setProperty("SweetDisplayCoreState",(unsigned long long)fCorePhase,32);
 return kIOReturnSuccess;
}
void SweetMDSS::advanceCoreResources(void)
{
 if (!coreBusy()) return;
 uint64_t now=scanout_now();
 if (now>=fCoreDeadline) { finishCoreResources(kIOReturnTimeout); return; }
 if (!coreCoordLeaseValid() || !coreConfigAccessible() || !fRPMh || !fRPMhConsumer) {
  finishCoreResources(kIOReturnNotReady); return;
 }
 SweetDisplayPowerStatus power={};
 if (fRPMh->copyDisplayPowerStatus(fRPMhConsumer,fManagedARC,&power)!=kIOReturnSuccess ||
     power.state!=SweetRPMhComplete || power.corner!=SweetDisplayTurbo) {
  finishCoreResources(kIOReturnNotReady); return;
 }
 if (now<fCoreWait) { fClockTimer->setTimeoutUS(1); return; }
 if (fCorePhase==CoreConfigVote) {
  if (!fCoreCN0) {
   IOReturn rc=fRPMh->requestRegisterBandwidth(fRPMhConsumer,300000000ULL,&fCoreCN0);
   if (rc!=kIOReturnSuccess) { finishCoreResources(rc); return; }
  }
  SweetRegisterBandwidthStatus v={};
  IOReturn rc=fRPMh->copyRegisterBandwidthStatus(fRPMhConsumer,fCoreCN0,&v);
  if (rc!=kIOReturnSuccess || v.state==SweetRPMhFailed) {
   finishCoreResources(rc ? rc : kIOReturnNotReady); return;
  }
  if (v.state!=SweetRPMhComplete) { fClockTimer->setTimeoutUS(100); return; }
  if (v.bytesPerSecond<300000000ULL) { finishCoreResources(kIOReturnNotReady); return; }
  /* Cold GDSC/PLL accesses start only AFTER both actual upstream ACKs. */
  if (!corePreflight()) {
   finishCoreResources(kIOReturnNotReady); return;
  }
  if (fCoreCold) {
   SweetDispDomainQuery dq={};
   if (sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq)!=kIOReturnSuccess ||
       !dq.readable || dq.powerOn) {
    finishCoreResources(kIOReturnNotReady); return;
   }
  }
  fCorePhase=CoreDomain;
 } else {
  /* CN0 cannot be overwritten/withdrawn while operating on this config path.
   * After CoreReady the NoC module replaces this same consumer's CN0 request
   * with an equal floor and owns its newer status token. */
  SweetRegisterBandwidthStatus v={};
  if (fRPMh->copyRegisterBandwidthStatus(fRPMhConsumer,fCoreCN0,&v)!=kIOReturnSuccess ||
      v.state!=SweetRPMhComplete || v.bytesPerSecond<300000000ULL) {
   finishCoreResources(kIOReturnNotReady); return;
  }
  SweetDispDomainQuery dq={};
  IOReturn qrc=sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq);
  if (qrc!=kIOReturnSuccess || !dq.readable ||
      dq.hwControl || dq.swOverride || (!fCoreCold && !dq.powerOn)) {
   if (fCorePhase==CoreDomain || fCorePhase==CoreDomainWait) {
    SWEET_LOG_ERROR("SWEET MDSS CORE: gdsc-handoff domain=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
        (unsigned)kSweetDispDomainMdssCoreGdsc,(int)(qrc!=kIOReturnSuccess ? qrc : kIOReturnNotReady),
        fCorePhase==CoreDomain ? "hold" : "wait",
        dq.detail?dq.detail:"query-refused",dq.owner?dq.owner:"none",
        fCoreDomainDirectWrites,(unsigned long long)dq.ownerWrites);
   }
   finishCoreResources(qrc!=kIOReturnSuccess ? qrc : kIOReturnNotReady); return;
  }
  if (fCorePhase>=CoreStable && !dq.poweredOn) {
   finishCoreResources(kIOReturnNotReady); return;
  }
  switch (fCorePhase) {
   case CoreDomain: {
    /* C6-07: MDSS core GDSC (0x3000) writes execute solely through IOQcomDispCC
     * via SweetDispDomainDoor. Any refusal fails core bring-up with zero direct
     * MDSS fallback write. */
    SweetDispDomainOp op={};
    IOReturn drc=sweet_disp_domain_door_hold(kSweetDispDomainMdssCoreGdsc,fCoreCold,&op);
    if (drc!=kIOReturnSuccess || op.stores!=1u) {
     SWEET_LOG_ERROR("SWEET MDSS CORE: gdsc-handoff domain=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
         (unsigned)kSweetDispDomainMdssCoreGdsc,(int)drc,op.stage?op.stage:"hold",
         op.detail?op.detail:"refused",op.owner?op.owner:"none",
         fCoreDomainDirectWrites,(unsigned long long)op.ownerWrites);
     finishCoreResources(drc!=kIOReturnSuccess ? drc : kIOReturnIOError); return;
    }
    fCoreDomainBefore=op.before;
    fCoreDomainWant=op.want;
    fClockTouched=true;
    fCorePhase=CoreDomainWait; fCoreStepDeadline=now+100000ULL;
    fCoreWait=now+1000ULL; break; /* >=8 XO cycles before first PWR_ON poll. */
   }
   case CoreDomainWait:
    if (!dq.poweredOn) {
     if (now>=fCoreStepDeadline) { finishCoreResources(kIOReturnTimeout); return; }
     break;
    }
    SWEET_LOG_INFO("SWEET MDSS CORE: gdsc-handoff domain=%u owner=%s cold=%u before=%#x want=%#x after=%#x direct-writes=%u owner-writes=%llu\n",
        (unsigned)kSweetDispDomainMdssCoreGdsc,dq.owner?dq.owner:"unknown",
        fCoreCold?1u:0u,fCoreDomainBefore,fCoreDomainWant,dq.gdscr,
        fCoreDomainDirectWrites,(unsigned long long)dq.ownerWrites);
    fCorePhase=CoreStable; fCoreWait=now+2000ULL; break;
   case CoreStable:
    fCorePhase=CorePLL; break;
   case CorePLL:
    if (corePLLReady(fCorePLL)) {
     fCoreInheritedPLL|=1u<<fCorePLL;
     if (fCorePLL==kSweetDispPll1) {
      SweetDispPllQuery q={};
      (void)sweet_disp_pll_door_query(fCorePLL,&q);
      SWEET_LOG_INFO("SWEET MDSS CORE: pll-handoff pll=%u owner=%s inherited=1 steps=0 direct-writes=%u owner-writes=%llu mode=%#x\n",
          fCorePLL,q.owner?q.owner:"unknown",fCorePllDirectWrites[fCorePLL],
          (unsigned long long)q.ownerWrites,q.mode);
     }
     if (++fCorePLL==2) { fCorePLL=0; fCorePhase=CoreRoot; }
    } else if (!corePLLAdmissible(fCorePLL)) { finishCoreResources(kIOReturnNotReady); return; }
    else { fCoreProgrammedPLL|=1u<<fCorePLL; fCorePhase=CorePLLConfig; fCoreCursor=0; }
    break;
   case CorePLLConfig: {
    unsigned c=fCoreCursor;
    if (fCorePLL==kSweetDispPll1) {
     /* C6-08: disp_cc_pll1 (0x1000) writes execute solely through IOQcomDispCC.
      * Any refusal fails core bring-up with zero direct MDSS fallback write. */
     SweetDispPllOp op={};
     IOReturn prc=sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepConfig,c,&op);
     if (prc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCorePLL,(int)prc,op.stage?op.stage:"config",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCorePllDirectWrites[fCorePLL],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(prc!=kIOReturnSuccess ? prc : kIOReturnIOError); return;
     }
     fClockTouched=true;
     uint32_t mask=c==8 ? 1u<<23 : (c==9 ? 1u : (c==11 ? 4u : ~0u));
     observeLineageValue("core-pll-write",op.offset,op.value,op.value,mask,true);
    } else {
     /* C6-10: unverified PLL0 write path remains disabled; zero direct dp_wr. */
     SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=config detail=write-unverified-disabled owner=IOQcomDispCC direct-writes=%u owner-writes=0\n",
         fCorePLL,(int)kIOReturnUnsupported,fCorePllDirectWrites[fCorePLL]);
     finishCoreResources(kIOReturnUnsupported); return;
    }
    if (++fCoreCursor==12) fCorePhase=CorePLLRun;
    break;
   }
   case CorePLLRun:
    if (fCorePLL==kSweetDispPll1) {
     SweetDispPllOp op={};
     IOReturn prc=sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepRun,0,&op);
     if (prc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCorePLL,(int)prc,op.stage?op.stage:"run",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCorePllDirectWrites[fCorePLL],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(prc!=kIOReturnSuccess ? prc : kIOReturnIOError); return;
     }
     fClockTouched=true;
     observeLineageValue("core-pll-run",op.offset,1u,op.value,~0u,true);
    } else {
     SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=run detail=write-unverified-disabled owner=IOQcomDispCC direct-writes=%u owner-writes=0\n",
         fCorePLL,(int)kIOReturnUnsupported,fCorePllDirectWrites[fCorePLL]);
     finishCoreResources(kIOReturnUnsupported); return;
    }
    fCorePhase=CorePLLLock; fCoreStepDeadline=now+1000000ULL; break;
   case CorePLLLock:
    if (fCorePLL==kSweetDispPll1) {
     SweetDispPllQuery q={};
     IOReturn prc=sweet_disp_pll_door_query(fCorePLL,&q);
     if (prc!=kIOReturnSuccess || !q.readable) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=lock detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCorePLL,(int)prc,q.detail?q.detail:"query-refused",
          q.owner?q.owner:"none",fCorePllDirectWrites[fCorePLL],
          (unsigned long long)q.ownerWrites);
      finishCoreResources(prc!=kIOReturnSuccess ? prc : kIOReturnNotReady); return;
     }
     if (q.locked) fCorePhase=CorePLLOut;
     else if (now>=fCoreStepDeadline) { finishCoreResources(kIOReturnTimeout); return; }
    } else {
     finishCoreResources(kIOReturnUnsupported); return;
    }
    break;
   case CorePLLOut:
    if (fCorePLL==kSweetDispPll1) {
     SweetDispPllOp op={};
     IOReturn prc=sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepOut,0,&op);
     if (prc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCorePLL,(int)prc,op.stage?op.stage:"out",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCorePllDirectWrites[fCorePLL],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(prc!=kIOReturnSuccess ? prc : kIOReturnIOError); return;
     }
    } else {
     SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=out detail=write-unverified-disabled owner=IOQcomDispCC direct-writes=%u owner-writes=0\n",
         fCorePLL,(int)kIOReturnUnsupported,fCorePllDirectWrites[fCorePLL]);
     finishCoreResources(kIOReturnUnsupported); return;
    }
    fCorePhase=CorePLLGlobal; break;
   case CorePLLGlobal:
    if (fCorePLL==kSweetDispPll1) {
     SweetDispPllOp op={};
     IOReturn prc=sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepGlobal,0,&op);
     if (prc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCorePLL,(int)prc,op.stage?op.stage:"global",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCorePllDirectWrites[fCorePLL],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(prc!=kIOReturnSuccess ? prc : kIOReturnIOError); return;
     }
     SWEET_LOG_INFO("SWEET MDSS CORE: pll-handoff pll=%u owner=%s inherited=0 steps=15 direct-writes=%u owner-writes=%llu mode=%#x\n",
         fCorePLL,op.owner?op.owner:"unknown",fCorePllDirectWrites[fCorePLL],
         (unsigned long long)op.ownerWrites,op.mode);
    } else {
     SWEET_LOG_ERROR("SWEET MDSS CORE: pll-handoff pll=%u result=%d stage=global detail=write-unverified-disabled owner=IOQcomDispCC direct-writes=%u owner-writes=0\n",
         fCorePLL,(int)kIOReturnUnsupported,fCorePllDirectWrites[fCorePLL]);
     finishCoreResources(kIOReturnUnsupported); return;
    }
    if (!corePLLReady(fCorePLL)) { finishCoreResources(kIOReturnIOError); return; }
    if (++fCorePLL==2) { fCorePLL=0; fCorePhase=CoreRoot; }
    else fCorePhase=CorePLL;
    break;
   case CoreRoot: {
    if (!corePLLReady(0) || !corePLLReady(1)) { finishCoreResources(kIOReturnNotReady); return; }
    if (fCoreRoot==kSweetDispRcgAhb) {
     /* C6-09: disp_cc_mdss_ahb_clk_src (root=0, 0x22bc/0x22c0) writes execute
      * solely through IOQcomDispCC via SweetDispRcgDoor. Any refusal fails
      * core bring-up with zero direct MDSS fallback write. */
     SweetDispRcgOp op={};
     IOReturn rrc=sweet_disp_rcg_door_step(kSweetDispRcgAhb,kSweetDispRcgStepProgram,
         kSweetDispRcgSelPll1Main,75000000ULL,&op);
     if (rrc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: rcg-handoff root=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCoreRoot,(int)rrc,op.stage?op.stage:"program",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCoreRootDirectWrites[fCoreRoot],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(rrc!=kIOReturnSuccess ? rrc : kIOReturnIOError); return;
     }
     fCoreRootCFG=op.want;
     fClockTouched=true;
     observeLineageValue("core-rcg-config",op.offset,fCoreRootCFG,op.want,~0u,true);
    } else if (fCoreRoot==kSweetDispRcgMdp) {
     /* C6-09b: disp_cc_mdss_mdp_clk_src (root=1, 0x20c8/0x20cc, 460 MHz from
      * PLL0 with HW_CLK_CTRL_MODE) writes execute solely through IOQcomDispCC.
      * Zero direct MDSS fallback write. */
     SweetDispRcgOp op={};
     IOReturn rrc=sweet_disp_rcg_door_step(kSweetDispRcgMdp,kSweetDispRcgStepProgram,
         kSweetDispRcgSelPll0Main,460000000ULL,&op);
     if (rrc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: mdp-rcg-handoff root=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCoreRoot,(int)rrc,op.stage?op.stage:"program",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCoreRootDirectWrites[fCoreRoot],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(rrc!=kIOReturnSuccess ? rrc : kIOReturnIOError); return;
     }
     fCoreRootCFG=op.want;
     fClockTouched=true;
     observeLineageValue("core-rcg-config",op.offset,fCoreRootCFG,op.want,~0u,true);
    } else {
     finishCoreResources(kIOReturnNotFound); return;
    }
    fCorePhase=CoreRootUpdate; break;
   }
   case CoreRootUpdate: {
    if (fCoreRoot==kSweetDispRcgAhb) {
     SweetDispRcgOp op={};
     IOReturn rrc=sweet_disp_rcg_door_step(kSweetDispRcgAhb,kSweetDispRcgStepUpdate,
         kSweetDispRcgSelPll1Main,75000000ULL,&op);
     if (rrc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: rcg-handoff root=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCoreRoot,(int)rrc,op.stage?op.stage:"update",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCoreRootDirectWrites[fCoreRoot],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(rrc!=kIOReturnSuccess ? rrc : kIOReturnIOError); return;
     }
    } else if (fCoreRoot==kSweetDispRcgMdp) {
     SweetDispRcgOp op={};
     IOReturn rrc=sweet_disp_rcg_door_step(kSweetDispRcgMdp,kSweetDispRcgStepUpdate,
         kSweetDispRcgSelPll0Main,460000000ULL,&op);
     if (rrc!=kIOReturnSuccess || op.stores!=1u) {
      SWEET_LOG_ERROR("SWEET MDSS CORE: mdp-rcg-handoff root=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
          fCoreRoot,(int)rrc,op.stage?op.stage:"update",op.detail?op.detail:"refused",
          op.owner?op.owner:"none",fCoreRootDirectWrites[fCoreRoot],
          (unsigned long long)op.ownerWrites);
      finishCoreResources(rrc!=kIOReturnSuccess ? rrc : kIOReturnIOError); return;
     }
    } else {
     finishCoreResources(kIOReturnNotFound); return;
    }
    fCoreStepDeadline=now+500000ULL; fCorePhase=CoreRootWait; break;
   }
   case CoreRootWait: {
    uint32_t root=fCoreRoot ? kSweetDispRcgMdpCmdOffset : kSweetDispRcgAhbCmdOffset;
    if (fCoreRoot==kSweetDispRcgAhb || fCoreRoot==kSweetDispRcgMdp) {
     const bool isMdp=(fCoreRoot==kSweetDispRcgMdp);
     SweetDispRcgQuery q={};
     IOReturn rrc=sweet_disp_rcg_door_query(fCoreRoot,&q);
     if (rrc!=kIOReturnSuccess || !q.readable) {
      if (isMdp) {
       SWEET_LOG_ERROR("SWEET MDSS CORE: mdp-rcg-handoff root=%u result=%d stage=wait detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
           fCoreRoot,(int)rrc,q.detail?q.detail:"query-refused",
           q.owner?q.owner:"none",fCoreRootDirectWrites[fCoreRoot],
           (unsigned long long)q.ownerWrites);
      } else {
       SWEET_LOG_ERROR("SWEET MDSS CORE: rcg-handoff root=%u result=%d stage=wait detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
           fCoreRoot,(int)rrc,q.detail?q.detail:"query-refused",
           q.owner?q.owner:"none",fCoreRootDirectWrites[fCoreRoot],
           (unsigned long long)q.ownerWrites);
      }
      finishCoreResources(rrc!=kIOReturnSuccess ? rrc : kIOReturnNotReady); return;
     }
     if (q.updatePending) {
      if (now>=fCoreStepDeadline) { finishCoreResources(kIOReturnTimeout); return; }
      break;
     }
     observeLineageValue("core-rcg-updated",
         isMdp?kSweetDispRcgMdpCfgOffset:kSweetDispRcgAhbCfgOffset,
         fCoreRootCFG,q.cfg,~0u,false);
     if (!fCoreCold && q.rootOff) {
      finishCoreResources(kIOReturnNotReady); return;
     }
     if (isMdp) {
      SWEET_LOG_INFO("SWEET MDSS CORE: mdp-rcg-handoff root=%u owner=%s cmd=%#x cfg=%#x sel=%u div=%u hz=%llu direct-writes=%u owner-writes=%llu\n",
          fCoreRoot,q.owner?q.owner:"unknown",q.cmd,q.cfg,q.sel,q.div,
          (unsigned long long)q.decodedHz,fCoreRootDirectWrites[fCoreRoot],
          (unsigned long long)q.ownerWrites);
     } else {
      SWEET_LOG_INFO("SWEET MDSS CORE: rcg-handoff root=%u owner=%s cmd=%#x cfg=%#x sel=%u div=%u hz=%llu direct-writes=%u owner-writes=%llu\n",
          fCoreRoot,q.owner?q.owner:"unknown",q.cmd,q.cfg,q.sel,q.div,
          (unsigned long long)q.decodedHz,fCoreRootDirectWrites[fCoreRoot],
          (unsigned long long)q.ownerWrites);
     }
    } else {
     finishCoreResources(kIOReturnNotFound); return;
    }
    /* Deliberately commit ONLY this controlled root to existing leases.
     * Other parent changes are diagnosed; retain each requested snapshot. */
    for (unsigned i=0;i<SweetClockCount;++i)
     if ((fClockKnownMask&(1u<<i)) && mdssClockBranches[i].root==root) {
      fClockParents[i][0]=fCoreRootCFG; fClockParents[i][5]=(fCoreRootCFG>>8)&7u;
     }
    if (++fCoreRoot==2) { fCorePhase=CoreBranches; fCoreCursor=0; break; }
    fCorePhase=CoreRoot; break;
   }
   case CoreBranches: {
    unsigned i=fCoreCursor/2;
    SweetDispBranchQuery bq={};
    IOReturn qrc=sweet_disp_branch_door_query(i,&bq);
    if (qrc!=kIOReturnSuccess || !bq.readable) {
     SWEET_LOG_ERROR("SWEET MDSS CORE: branch-handoff branch=%u result=%d stage=handoff detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
         i,(int)(qrc!=kIOReturnSuccess ? qrc : kIOReturnNotReady),
         bq.detail?bq.detail:"query-refused",bq.owner?bq.owner:"none",
         fClockDirectWrites[i],(unsigned long long)bq.ownerWrites);
     finishCoreResources(qrc!=kIOReturnSuccess ? qrc : kIOReturnNotReady); return;
    }
    if (!(fCoreCursor&1u)) {
     if (!bq.enabled) {
      if (!fCoreCold || !bq.clockOff) { finishCoreResources(kIOReturnNotReady); return; }
      /* C6-03b: single-writer handoff for AHB (0, 0x2080) and MDP (1, 0x200c).
       * Never fall back to a direct dp_wr(). */
      SweetDispBranchOp op={};
      IOReturn hrc=sweet_disp_branch_door_vote(i,true,&op);
      if (hrc!=kIOReturnSuccess || op.stores!=1u) {
       SWEET_LOG_ERROR("SWEET MDSS CORE: branch-handoff branch=%u result=%d stage=%s detail=%s owner=%s direct-writes=%u owner-writes=%llu\n",
           i,(int)hrc,op.stage?op.stage:"handoff",op.detail?op.detail:"refused",
           op.owner?op.owner:"none",fClockDirectWrites[i],
           (unsigned long long)op.ownerWrites);
       if (op.stores) { fCoreOwnedBranches|=1u<<i; fClockTouched=true; }
       finishCoreResources(hrc!=kIOReturnSuccess ? hrc : kIOReturnIOError); return;
      }
      fCoreOwnedBranches|=1u<<i; fClockTouched=true;
      SWEET_LOG_INFO("SWEET MDSS CORE: branch-handoff branch=%u owner=%s enable=1 before=%#x want=%#x immediate=%#x direct-writes=%u owner-writes=%llu\n",
          i,op.owner?op.owner:"unknown",op.before,op.want,op.immediate,
          fClockDirectWrites[i],(unsigned long long)op.ownerWrites);
     }
     ++fCoreCursor; fCoreStepDeadline=now+10000000ULL;
    } else {
     uint32_t rootCmd=0;
     {
      SweetDispRcgQuery q={};
      uint32_t handoffRoot=(i==0) ? kSweetDispRcgAhb : kSweetDispRcgMdp;
      if (sweet_disp_rcg_door_query(handoffRoot,&q)!=kIOReturnSuccess || !q.readable) {
       finishCoreResources(kIOReturnNotReady); return;
      }
      rootCmd=q.cmd;
     }
     if (bq.clockOff || (rootCmd&0x800000f1u)) {
      if (now>=fCoreStepDeadline) { finishCoreResources(kIOReturnTimeout); return; }
      break;
     }
     if (++fCoreCursor==4) { finishCoreResources(kIOReturnSuccess); return; }
    }
    break;
   }
   default: finishCoreResources(kIOReturnIOError); return;
  }
 }
 setProperty("SweetDisplayCoreState",(unsigned long long)fCorePhase,32);
 fClockTimer->setTimeoutUS(1); /* Asynchronous, no busy wait under the gate. */
}
void SweetMDSS::finishCoreResources(IOReturn rc)
{
 unsigned phase=fCorePhase;
 if (fClockTimer) fClockTimer->cancelTimeout();
 if (rc==kIOReturnSuccess) {
  fCorePhase=CoreReady;
  /* Both core branches, physical roots, PLLs and domain must be live.
   * This does not claim that DSI/PHY or a framebuffer is initialized. */
  if (!coreReady()) rc=kIOReturnNotReady;
 }
 fCoreResult=rc;
 if (rc!=kIOReturnSuccess) {
  fCorePhase=CoreFault; fClockFault=true;
  SWEET_LOG_ERROR("SWEET MDSS CORE: failed phase=%u rc=%#x pll=%u root=%u; votes/partial effects retained, no reset/rollback/collapse\n",
      phase,(unsigned)rc,fCorePLL,fCoreRoot);
  releaseCoreCoordLease(false);
 } else {
  SweetDispDomainQuery dq={};
  (void)sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&dq);
  unsigned directWrites=fCoreDomainDirectWrites+fCorePllDirectWrites[0]+
      fCorePllDirectWrites[1]+fCoreRootDirectWrites[0]+fCoreRootDirectWrites[1];
  SWEET_LOG_INFO("SWEET MDSS CORE: core-coord op=ready token=%llu owner=IOQcomClockProvider binding=%u generation=%llu handles=%u direct-writes=%u owner-writes=%llu\n",
      (unsigned long long)fCoreCoordToken,fCoreCoordBinding,
      (unsigned long long)fCoreCoordGeneration,(unsigned)kSweetClockLeaseCoreCoordCount,
      directWrites,(unsigned long long)dq.ownerWrites);
  SWEET_LOG_INFO("SWEET MDSS CORE: profile2 GDSC held, PLL0=1380MHz PLL1=600MHz inherited-mask=%#x AHB=75MHz MDP=460MHz cold=%u; PHY/link outside this operation\n",
      fCoreInheritedPLL,fCoreCold);
 }
 setProperty("SweetDisplayCoreState",(unsigned long long)fCorePhase,32);
 setProperty("SweetDisplayCoreFault",rc!=kIOReturnSuccess);
}
void SweetMDSS::stopCoreResources(void)
{
 fCorePll1Parked=false; fCorePll1StopCapable=false;
 fCoreQuiescentParked=false; fCoreParkConfigToken=0; fCoreQuiescentSuspendedMask=0;
 fCoreGdscCollapsed=false; fCoreArcParked=false; fCoreColdRebuildPending=false;
 fCoreParkArcToken=0; fCorePreCollapseIntfSel=0; fCorePreCollapseCtlTop=0;
 if (fCorePhase!=CoreIdle && fCorePhase!=CoreFault && fCorePhase!=CoreStopped) {
  fCorePhase=CoreStopped; fCoreResult=kIOReturnAborted;
  setProperty("SweetDisplayCoreState",(unsigned long long)fCorePhase,32);
 }
 releaseCoreCoordLease(true);
 /* Parent votes and hardware are retained until a full link teardown exists. */
}
