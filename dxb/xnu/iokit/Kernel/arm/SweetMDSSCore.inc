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
bool SweetMDSS::corePLLReady(unsigned pll)
{
 if (pll>1) return false;
 bool configured=(fCoreProgrammedPLL&(1u<<pll))!=0;
 if (pll==kSweetDispPll1) {
  /* C6-08: disp_cc_pll1 (0x1000) is owned by IOQcomDispCC via SweetDispPllDoor. */
  SweetDispPllQuery q={};
  if (sweet_disp_pll_door_query(pll,&q)!=kIOReturnSuccess || !q.readable) return false;
  if (!(q.mode&0x80000000u) || (q.mode&0x00700080u)) return false;
  if (configured) {
   observeLineageValue("core-pll-mode",kSweetDispPll1BaseOffset,5u,q.mode,5u,false);
   observeLineageValue("core-pll-opmode",kSweetDispPll1BaseOffset+0x38u,1u,q.opmode,~0u,false);
   observeLineageValue("core-pll-output",kSweetDispPll1BaseOffset+0xcu,1u,q.userCtl,1u,false);
   observeLineageValue("core-pll-L",kSweetDispPll1BaseOffset+4u,0x1fu,q.lVal,~0u,false);
   observeLineageValue("core-pll-alpha",kSweetDispPll1BaseOffset+0x40u,0x4000u,q.alphaVal,~0u,false);
   return true;
  }
  return q.ready;
 }
 uint32_t b=pll*0x1000u, mode=dp_rd(dp_dispcc,b);
 if (!(mode&0x80000000u) || (mode&0x00700080u)) return false;
 if (configured) {
  observeLineage("core-pll-mode",dp_dispcc,b,5u,5u);
  observeLineage("core-pll-opmode",dp_dispcc,b+0x38,1u);
  observeLineage("core-pll-output",dp_dispcc,b+0xc,1u,1u);
  observeLineage("core-pll-L",dp_dispcc,b+4,pll ? 0x1fu : 0x47u);
  observeLineage("core-pll-alpha",dp_dispcc,b+0x40,pll ? 0x4000u : 0xe000u);
  return true;
 }
 return (mode&5u)==5u && dp_rd(dp_dispcc,b+0x38)==1u && (dp_rd(dp_dispcc,b+0xc)&1u) &&
     dp_rd(dp_dispcc,b+4)==(pll ? 0x1fu : 0x47u) && dp_rd(dp_dispcc,b+0x40)==(pll ? 0x4000u : 0xe000u);
}
bool SweetMDSS::corePLLAdmissible(unsigned pll)
{
 if (corePLLReady(pll)) return true; /* Keep a live PLL; never retune it. */
 if (pll==kSweetDispPll1) {
  SweetDispPllQuery q={};
  if (sweet_disp_pll_door_query(pll,&q)!=kIOReturnSuccess || !q.readable || !q.admissible) return false;
 } else {
  uint32_t b=pll*0x1000u, mode=dp_rd(dp_dispcc,b);
  /* Partially running/FSM-controlled/unknown state is not a cold PLL. */
  if ((mode&0xf0700081u) || dp_rd(dp_dispcc,b+0x38)!=0) return false;
 }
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
 if (fCorePhase!=CoreReady || !coreConfigAccessible() ||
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
 const uint32_t branches[]={0x2080,0x200c};
 for (unsigned i=0;i<2;++i) {
  uint32_t v=dp_rd(dp_dispcc,branches[i]);
  if (v&CBCR_OFF) return false;
  observeLineage("core-branch-request",dp_dispcc,branches[i],1u,1u);
 }
 return true;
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
 /* Warm admission already checked GCC access, domain and idle. Read only
  * the DISPCC local context before this operation changes core resources.
  * Never add this diagnostic register access to the cold-domain path. */
 fClockWarmLocal={};
 if (!cold) captureClockLocal(fClockWarmLocal);
 fCoreCold=cold; fCorePhase=CoreConfigVote;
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
 if (!coreConfigAccessible() || !fRPMh || !fRPMhConsumer) {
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
  uint32_t b=fCorePLL*0x1000u;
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
     /* TRION v2: no v1 TEST_CTL_HI=2 write. One bounded write per timer.
      * Configure only STANDBY/output-disabled PLLs; never reset a live parent. */
     const uint32_t offsets[]={4,8,0x40,0x18,0x1c,0x20,0x10,0x14,0,0,0x38,0};
     const uint32_t values[]={0x47u,0x44u,0xe000u,0x20485699u,0x2267u,0x24u,0x805u,0xd0u,0,0,0,0};
     uint32_t value=values[c];
     if (c==8) value=dp_rd(dp_dispcc,b)|(1u<<23);
     if (c==9) value=dp_rd(dp_dispcc,b)&~1u;
     if (c==11) value=dp_rd(dp_dispcc,b)|4u;
     fClockTouched=true; dp_wr(dp_dispcc,b+offsets[c],value);
     ++fCorePllDirectWrites[fCorePLL];
     /* Configuration readback is diagnostic; LOCK remains the completion. */
     uint32_t mask=c==8 ? 1u<<23 : (c==9 ? 1u : (c==11 ? 4u : ~0u));
     observeLineage("core-pll-write",dp_dispcc,b+offsets[c],value,mask,true);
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
     fClockTouched=true; dp_wr(dp_dispcc,b+0x38,1u);
     ++fCorePllDirectWrites[fCorePLL];
     observeLineage("core-pll-run",dp_dispcc,b+0x38,1u,~0u,true);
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
     if (dp_rd(dp_dispcc,b)&0x80000000u) fCorePhase=CorePLLOut;
     else if (now>=fCoreStepDeadline) { finishCoreResources(kIOReturnTimeout); return; }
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
     dp_wr(dp_dispcc,b+0xc,dp_rd(dp_dispcc,b+0xc)|7u);
     ++fCorePllDirectWrites[fCorePLL];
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
     dp_wr(dp_dispcc,b,dp_rd(dp_dispcc,b)|1u);
     ++fCorePllDirectWrites[fCorePLL];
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
    const uint32_t branches[]={0x2080,0x200c};
    unsigned i=fCoreCursor/2; uint32_t off=branches[i], v=dp_rd(dp_dispcc,off);
    if (!(fCoreCursor&1u)) {
     if (!(v&1u)) {
      if (!fCoreCold || !(v&CBCR_OFF)) { finishCoreResources(kIOReturnNotReady); return; }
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
     if ((v&CBCR_OFF) || (rootCmd&0x800000f1u)) {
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
 } else {
  SWEET_LOG_INFO("SWEET MDSS CORE: profile2 GDSC held, PLL0=1380MHz PLL1=600MHz inherited-mask=%#x AHB=75MHz MDP=460MHz cold=%u; PHY/link outside this operation\n",
      fCoreInheritedPLL,fCoreCold);
 }
 setProperty("SweetDisplayCoreState",(unsigned long long)fCorePhase,32);
 setProperty("SweetDisplayCoreFault",rc!=kIOReturnSuccess);
}
void SweetMDSS::stopCoreResources(void)
{
 if (fCorePhase!=CoreIdle && fCorePhase!=CoreFault && fCorePhase!=CoreStopped) {
  fCorePhase=CoreStopped; fCoreResult=kIOReturnAborted;
  setProperty("SweetDisplayCoreState",(unsigned long long)fCorePhase,32);
 }
 /* Parent votes and hardware are retained until a full link teardown exists. */
}
