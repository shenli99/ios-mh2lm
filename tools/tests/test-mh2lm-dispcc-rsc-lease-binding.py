#!/usr/bin/env python3
"""C6-06 end-to-end host test: display RSC access-clock lease binding through
IOQcomClockProvider's public clock-handle interface with strict access-fence
verification and zero fallback to local token minting.

Compiles the real IOQcomClockProvider, IOQcomDispCC, SweetClockLeaseDoor,
SweetDispBranchDoor, SweetDispPllDoor, SweetDispRcgDoor, SweetDispDomainDoor,
and SweetMDSS together under ASan/UBSan (ZERO fixture doors).

Usage: test-mh2lm-dispcc-rsc-lease-binding.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

xnu = Path(sys.argv[1]).resolve()
arm = xnu / 'iokit/Kernel/arm'

lease_h = (arm / 'SweetClockLeaseDoor.h').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
prov_cpp = (arm / 'IOQcomClock.cpp').read_text()
mdss_cpp = (arm / 'SweetMDSS.cpp').read_text()
mdss_clk = (arm / 'SweetMDSSClock.inc').read_text()
mdss_noc = (arm / 'SweetMDSSNoC.inc').read_text()

# ---- Static architectural & unidirectional-dependency assertions ----
for sym in (
    'kSweetClockLeaseRscMask          = 0x381u',
    'kSweetClockLeaseRscCount         = 4u',
    'kSweetDispClockLocalNonGdscAhb   = 5u',
    'kSweetDispClockLocalRsccAhb      = 13u',
    'kSweetDispClockLocalRsccVsync    = 14u',
):
    assert sym in lease_h, f'missing {sym} in SweetClockLeaseDoor.h'

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'if (dispHandoffBranches[i].localID==localID)' in disp_cpp

# Unidirectional dependency: clock provider & DISPCC never depend on display RSC or SweetMDSS.
for bad in ('fNoCRSC', 'fNoCTCSBase', 'fNoCWrapper', '0x0af20000', '0x0af21c00', '0x0af30000'):
    assert bad not in prov_cpp, f'dependency cycle: {bad} in IOQcomClock.cpp'
    assert bad not in disp_cpp, f'dependency cycle: {bad} in IOQcomDispCC.cpp'
assert 'volatile uint32_t' not in prov_cpp

for sym in (
    'phase=rsc-bind result=0 binding=%u generation=%llu handles=%u mask=%#x first-handle=%llu',
    'phase=rsc-lease-acquire result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u handles=%u',
    'phase=rsc-lease-release result=0 role=%s token=%llu generation=%llu mask=%#x holders=%u',
):
    assert sym in prov_cpp, f'missing {sym} in IOQcomClock.cpp'

for sym in (
    'IOReturn ensureRscClockBinding(void);',
    'bool rscClockLeaseProviderValid(uint64_t) const;',
):
    assert sym in mdss_cpp, f'missing {sym} in SweetMDSS.cpp'

for sym in (
    'IOReturn SweetMDSS::ensureRscClockBinding(void)',
    'bool SweetMDSS::rscClockLeaseProviderValid(uint64_t token) const',
    'sweet_clock_lease_door_bind(this,"SweetMDSS-RSC"',
    'sweet_clock_lease_door_acquire(s->fRscClockBinding,"rsc-access",mask,false,&lop)',
    'SWEET MDSS CLOCK: rsc-bind owner=%s binding=%u generation=%llu handles=%u mask=%#x first-handle=%llu',
    'SWEET MDSS CLOCK: rsc-lease role=rsc-access op=acquire token=%llu owner=%s generation=%llu holders=%u mask=%#x',
    'SWEET MDSS CLOCK: rsc-lease role=rsc-access op=release token=%llu owner=%s generation=%llu holders=%u mask=%#x',
    'sweet_clock_lease_door_unbind(fRscClockBinding);',
):
    assert sym in mdss_clk, f'missing {sym} in SweetMDSSClock.inc'

for sym in (
    'if (!rscClockLeaseProviderValid(fNoCClockToken)) {',
    'SWEET MDSS NOC ADMIT: gate=clock-provider-lease token=%llu binding=%u',
    'if (!noCClocksReady()) return kIOReturnNotPermitted;',
):
    assert sym in mdss_noc, f'missing {sym} in SweetMDSSNoC.inc'

# ---- Reuse RealClockStack + Harness infrastructure from C6-05 test ----
here = Path(__file__).resolve().parent
c605_script = here / 'test-mh2lm-dispcc-mdp-lease-binding.py'
c605_ns = {'__file__': str(c605_script), '__name__': 'c606_base'}
exec(compile(c605_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(c605_script), 'exec'), c605_ns)

base_cpp_header = c605_ns['tests'].split('int main(){', 1)[0]

c606_main = r'''
static size_t rscOpCount(){
 size_t n=0;
 for(auto&o:trace){
  if(o.addr>=DR&&o.addr<DW+0x4000)++n;
 }
 return n;
}

int main(){
 const bool dump=getenv("MH2LM_C606_DUMP")&&strcmp(getenv("MH2LM_C606_DUMP"),"1")==0;

 /* ---- 1. 0189-shaped natural boot + display TCS bandwidth ACK + full release
  *         after TCS_USE_OK returned + MH2LM_C606_DUMP=1 ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  assert(cc.prov->fHandles==0u&&cc.disp->registerWrites()==0u);
  assert(rscOpCount()==0u); /* Provider + DISPCC start never touch display RSC! */

  /* All 4 RSC branches (5, 7, 13, 14) + C6-10 core resources (2,3,4,6) are owned; unowned IDs refused. */
  const uint32_t rscIds[4]={5u,7u,13u,14u};
  for(uint32_t id:rscIds)assert(cc.disp->ownsHandoffClock(id));
  for(uint32_t bad:{0u,15u,99u})assert(!cc.disp->ownsHandoffClock(bad));

  {
   Harness h;initNaturalRegs();
   assert(h.m->fClockBootToken==1u);
   assert(h.m->fRscClockBinding==0u&&h.m->fNoCClockToken==0u);
   assert(cc.prov->fHandles==0u);
   assert(rscOpCount()==0u);

   /* Step through begin() until fNoCClockToken is held, asserting zero RSC
    * window accesses on every step BEFORE the provider-backed RSC clock lease
    * transitions to Held! */
   h.begin();
   bool sawHeld=false;
   for(unsigned n=0;n<2000;++n){
    if(h.m->fNoCClockToken){
     SweetClockLease st{};
     if(h.m->localClockStatus(h.m->fNoCClockToken,&st)==kIOReturnSuccess&&st.state==SweetClockHeld){
      sawHeld=true;
      break;
     }
    }
    assert(rscOpCount()==0u); /* Zero RSC reads/writes while lease is not yet Held! */
    /* Advance clocks separately so we can assert rscOpCount()==0 at the exact
     * instant the lease transitions to Held, before noCTimerAction even runs! */
    if(h.m->fNoCClockToken&&h.m->clockBusy()){
     fakeTicks+=100000;
     std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
     SweetMDSS::clockTimerAction(h.m,h.m->fClockTimer);
     continue;
    }
    h.step();
   }
   assert(sawHeld);
   assert(h.m->fCoreCoordBinding==1u&&h.m->fCoreCoordToken==65537ULL);
   assert(h.m->fRscClockBinding==2u&&h.m->fRscClockGeneration==1u);
   assert(h.m->fNoCClockToken==65538ULL);
   assert(h.m->rscClockLeaseProviderValid(65538ULL));
   assert(cc.prov->fHandles==10u); /* 6 Core + 4 RSC real IOQcomClockHandle objects */
   assert(rscOpCount()==0u); /* Still zero RSC accesses at the exact instant lease reaches Held! */

   /* Complete takeover: display RSC enters CLK, writes TCS commands, completes
    * data bandwidth vote, returns TCS_USE_OK, and finishes scanout takeover. */
   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
   assert(rscOpCount()>0u); /* Display RSC/TCS operations actually ran after lease Held! */
   assert(h.m->fDsiClockBinding==3u&&h.m->fManagedClock==65539ULL);
   assert(cc.prov->fHandles==17u); /* 6 Core + 4 RSC + 7 DSI0 */
   assert(cc.disp->registerWrites()==27u);
   for(unsigned i=0;i<SweetClockCount;++i)assert(h.m->fClockDirectWrites[i]==0u);

   /* Verify exact ordered boot product rows:
    * rsc-bind -> rsc-lease-acquire -> branch=7 vote -> token=65538 Held ->
    * RSC enter CLK -> TCS completion -> TCS_USE_OK returned -> NOC ACK! */
   size_t pRscBind=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS-RSC phase=rsc-bind result=0 binding=2 generation=1 handles=4 mask=0x381 first-handle=7");
   size_t mRscBind=logPos("SWEET MDSS CLOCK: rsc-bind owner=IOQcomClockProvider binding=2 generation=1 handles=4 mask=0x381 first-handle=7");
   size_t pRscAcq=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS-RSC phase=rsc-lease-acquire result=0 role=rsc-access token=65538 generation=1 mask=0x381 holders=1 handles=4");
   size_t mRscAcq=logPos("SWEET MDSS CLOCK: rsc-lease role=rsc-access op=acquire token=65538 owner=IOQcomClockProvider generation=1 holders=1 mask=0x381");
   size_t br7Write=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS phase=branch-write result=0 branch=7 cbcr=0x4004 enable=1");
   size_t tokHeld=logPos("SWEET MDSS CLOCK: token=65538 state=2 mask=0x381 owned=0x80;");
   size_t rscEnter=logPos("SWEET MDSS RSC: enter CLK");
   size_t nocIrq=logPos("SWEET MDSS NOC IRQ: fresh ACTIVE completion");
   size_t tcsRet=logPos("SWEET MDSS RSC: TCS_USE_OK returned; CLK state retained");
   size_t nocAck=logPos("SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e;");
   assert(pRscBind!=std::string::npos&&pRscBind<mRscBind&&mRscBind<pRscAcq&&pRscAcq<mRscAcq);
   assert(mRscAcq<br7Write&&br7Write<tokHeld&&tokHeld<rscEnter&&rscEnter<nocIrq&&nocIrq<tcsRet&&tcsRet<nocAck);

   /* Quiesce scanout/IRQ hardware state (clockCanGate) and release the data
    * bandwidth lease (target.registerPeak==0 -> triggers releaseLocalClocks
    * for fNoCClockToken strictly AFTER TCS_USE_OK returned!). */
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fIrqState=SweetMDSS::IrqIdle;
    regs[bases[4]+0x288]=0;regs[bases[4]+0x2b4]=0;regs[bases[6]+8]=0;
    assert(h.m->fManagedBandwidth==1u);
    assert(h.m->releaseBandwidth(h.m->fManagedBandwidth)==kIOReturnSuccess);
   }
   for(unsigned n=0;n<2000&&h.m->noCBusy();++n)h.step();
   assert(!h.m->noCBusy()&&!h.m->fNoCFault);
   assert(h.m->fNoCClockToken==0u);
   assert(!h.m->rscClockLeaseProviderValid(65538ULL));

   /* Verify release happened strictly AFTER TCS_USE_OK returned! */
   size_t lastTcsRet=std::string::npos;
   for(size_t i=0;i<messages.size();++i)
    if(messages[i].find("SWEET MDSS RSC: TCS_USE_OK returned; CLK state retained")!=std::string::npos)
     lastTcsRet=i;
   size_t pRscRel=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS-RSC phase=rsc-lease-release result=0 role=rsc-access token=65538 generation=1 mask=0x381 holders=0");
   size_t mRscRel=logPos("SWEET MDSS CLOCK: rsc-lease role=rsc-access op=release token=65538 owner=IOQcomClockProvider generation=1 holders=0 mask=0x381");
   size_t tokRel=logPos("SWEET MDSS CLOCK: token=65538 state=4 mask=0x381 owned=0;");
   assert(lastTcsRet!=std::string::npos&&pRscRel!=std::string::npos&&lastTcsRet<pRscRel&&pRscRel<mRscRel&&mRscRel<tokRel);

   if(dump){
    for(auto&m:messages){
     if(m.find("phase=rsc-bind")!=std::string::npos||
        m.find("phase=rsc-lease-")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: rsc-bind")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: rsc-lease")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: token=65538")!=std::string::npos||
        m.find("SWEET MDSS RSC: enter CLK")!=std::string::npos||
        m.find("SWEET MDSS RSC: TCS_USE_OK returned")!=std::string::npos||
        m.find("SWEET MDSS NOC: token=1")!=std::string::npos)
      fputs(m.c_str(),stderr);
    }
   }

   checkLogBudget();
  }
  /* After SweetMDSS::stop(), stopLocalClocks() unbound RSC + DSI0 -> 0 leaked handles! */
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 2. Access-fence: missing provider / absent DISPCC / no lease -> ZERO RSC MMIO ---- */
 {
  /* 2a. Provider absent when NClock runs (SweetClockLeaseDoor withdrawn). */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   h.begin();
   for(unsigned n=0;n<1000&&h.m->fNoCPhase!=NAppsRaise;++n){
    assert(rscOpCount()==0u);
    h.step();
   }
   assert(h.m->fNoCPhase==NAppsRaise&&!h.m->fNoCClockToken);
   /* Withdraw the clock lease door before NClock tries to acquire SweetClockRSC! */
   cc.prov->withdrawClockLeaseDoor();
   uint64_t nextBefore=h.m->fClockNextToken;
   trace.clear();messages.clear();
   for(unsigned n=0;n<128&&h.m->noCBusy();++n)h.step();
   assert(!h.m->noCBusy()&&h.m->fNoCFault);
   assert(h.m->fNoCClockToken==0u&&h.m->fClockNextToken==nextBefore&&h.m->fRscClockBinding==0u);
   assert(logged("SWEET MDSS CLOCK: rsc-bind result=")||
          logged("SWEET MDSS CLOCK: admit gate=core-ready"));
   assert(logged("SWEET MDSS NOC ADMIT: gate=clock-retain"));
   assert(rscOpCount()==0u);
   /* Direct RSC admission/takeover/IRQ prep with no lease -> ZERO RSC MMIO. */
   assert(!h.m->noCClocksReady());
   assert(!h.m->noCAdmission());
   assert(h.m->takeNoCRSC()==kIOReturnNotPermitted);
   assert(h.m->prepareNoCIRQ()==kIOReturnNotPermitted);
   assert(rscOpCount()==0u);
   /* Unbind Core group on provider since door was manually withdrawn mid-test. */
   if(h.m->fCoreCoordBinding)cc.prov->unbindConsumerClockGroup(h.m->fCoreCoordBinding);
  }
  cc.stop();
  assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());

  /* 2b. Provider started, DISPCC absent when NClock runs (controller-absent). */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc2;cc2.start();
  {
   Harness h;initNaturalRegs();
   h.begin();
   for(unsigned n=0;n<1000&&h.m->fNoCPhase!=NAppsRaise;++n){
    assert(rscOpCount()==0u);
    h.step();
   }
   assert(h.m->fNoCPhase==NAppsRaise&&!h.m->fNoCClockToken);
   cc2.prov->withdrawController(cc2.disp);
   uint64_t nextBefore=h.m->fClockNextToken;
   trace.clear();messages.clear();
   for(unsigned n=0;n<128&&h.m->noCBusy();++n)h.step();
   assert(!h.m->noCBusy()&&h.m->fNoCFault);
   assert(h.m->fNoCClockToken==0u&&h.m->fClockNextToken==nextBefore&&cc2.prov->fHandles==6u);
   assert(logged("detail=controller-absent")||logged("SWEET MDSS CLOCK: admit gate=core-ready"));
   assert(rscOpCount()==0u);
   assert(!h.m->noCAdmission());
   assert(rscOpCount()==0u);
  }
  cc2.stop();
 }

 /* ---- 3. Access-fence: expired/revoked provider lease (DISPCC withdrawn or
  *         provider stopped) & forged non-provider lease -> ZERO RSC MMIO ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   assert(h.m->fNoCClockToken==65538ULL);
   assert(h.m->noCClocksReady());

   /* 3a. Forged non-provider slot (providerOwned=false) must fail access-fence with 0 RSC MMIO! */
   unsigned rscSlot=6;
   for(unsigned i=0;i<6;++i)if(h.m->fClockLeases[i].token==h.m->fNoCClockToken)rscSlot=i;
   assert(rscSlot<6&&h.m->fClockProviderOwned[rscSlot]);
   h.m->fClockProviderOwned[rscSlot]=false;
   trace.clear();messages.clear();
   assert(!h.m->rscClockLeaseProviderValid(h.m->fNoCClockToken));
   assert(!h.m->noCClocksReady());
   assert(!h.m->noCAdmission());
   assert(h.m->takeNoCRSC()==kIOReturnNotPermitted);
   assert(h.m->noCQueueGroup()==kIOReturnNotReady);
   assert(rscOpCount()==0u);
   assert(logged("SWEET MDSS NOC ADMIT: gate=clock-provider-lease")||
          logged("SWEET MDSS CLOCK: admit gate=core-ready"));
   h.m->fClockProviderOwned[rscSlot]=true;
   assert(h.m->noCClocksReady());

   /* 3b. Mid-flight IOQcomDispCC controller withdrawal invalidates generation
    *     (expired provider lease -> hits gate=clock-provider-lease with 0 RSC MMIO)! */
   cc.prov->withdrawController(cc.disp);
   trace.clear();messages.clear();
   assert(!h.m->rscClockLeaseProviderValid(h.m->fNoCClockToken));
   assert(!h.m->noCClocksReady());
   assert(!h.m->noCAdmission());
   assert(h.m->takeNoCRSC()==kIOReturnNotPermitted);
   assert(h.m->noCQueueGroup()==kIOReturnNotReady);
   assert(rscOpCount()==0u);
   assert(logged("SWEET MDSS NOC ADMIT: gate=clock-provider-lease")||
          logged("SWEET MDSS CLOCK: admit gate=core-ready"));
   /* Release against stale generation also fails cleanly with generation-stale. */
   SweetClockLeaseOp lop={};
   assert(sweet_clock_lease_door_release(h.m->fRscClockBinding,h.m->fNoCClockToken,"rsc-access",false,&lop)==kIOReturnNotReady);
   assert(lop.detail&&strcmp(lop.detail,"generation-stale")==0);
   /* Full stopDispCC() also keeps RSC access completely closed with 0 RSC MMIO. */
   cc.stopDispCC();
   trace.clear();
   assert(!h.m->noCAdmission()&&rscOpCount()==0u);
  }
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 4. Access-fence: parent clock lost while provider lease is held -> ZERO RSC MMIO ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   assert(h.m->noCClocksReady());

   /* 4a. AHB RCG root halted (0x22bc bit31). */
   uint32_t savedCmd=regs[bases[1]+0x22bc];
   regs[bases[1]+0x22bc]=0x80000000u;
   trace.clear();
   assert(!h.m->noCClocksReady());
   assert(!h.m->noCAdmission());
   assert(h.m->takeNoCRSC()==kIOReturnNotPermitted);
   assert(rscOpCount()==0u);
   regs[bases[1]+0x22bc]=savedCmd;

   /* 4b. AHB RCG parent switched to illegal source (sel=7). */
   uint32_t savedCfg=regs[bases[1]+0x22c0];
   regs[bases[1]+0x22c0]=0x701u;
   trace.clear();
   assert(!h.m->noCClocksReady());
   assert(!h.m->noCAdmission());
   assert(rscOpCount()==0u);
   regs[bases[1]+0x22c0]=savedCfg;

   /* 4c. RSCC_AHB branch (0x400c) halted while lease held. */
   uint32_t savedRscc=regs[bases[1]+0x400c];
   regs[bases[1]+0x400c]=0x80000000u;
   trace.clear();
   assert(!h.m->noCClocksReady());
   assert(!h.m->noCAdmission());
   assert(rscOpCount()==0u);
   regs[bases[1]+0x400c]=savedRscc;

   /* Restored -> admission succeeds again. */
   assert(h.m->noCClocksReady());
  }
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 5. Partial bind with unowned clock ID rolls back with 0 leaked handles ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  const uint32_t badRscIds[4]={5u,7u,13u,99u};
  SweetClockLeaseBindOp bop={};
  assert(sweet_clock_lease_door_bind(cc.dn,"SweetMDSS-RSC",
         kSweetClockLeaseControllerDispCC,badRscIds,4u,0x381u,&bop)==kIOReturnNotFound);
  assert(bop.bindingID==0u&&cc.prov->fHandles==0u);
  assert(bop.detail&&strcmp(bop.detail,"clock-not-owned")==0);
  cc.stop();
 }

 printf("PASS: C6-06 end-to-end display RSC access-clock lease binding; 4 real IOQcomClockHandles bound via IOQcomClockProvider (cc2:0x5/0x7/0xd/0xe, mask=0x381), lease Held strictly before RSC/TCS access and released strictly after TCS_USE_OK, zero RSC MMIO on missing/forged/expired/parent-lost leases, unidirectional dependency verified\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c606-') as td:
    td = Path(td)
    src = td / 'test.cpp'
    binary = td / 'test'
    src.write_text(
        c605_ns['prelude'] + '\n' +
        c605_ns['actual']['DSI_MEMORY_FIXTURE'] + '\n' +
        c605_ns['actual']['pool_fixture'] + '\n' +
        c605_ns['actual']['header'] + '\n' +
        c605_ns['actual']['source'] + '\n' +
        c605_ns['clock_header'] + '\n' +
        c605_ns['disp_header'] + '\n' +
        c605_ns['clock_source'] + '\n' +
        c605_ns['disp_source'] + '\n' +
        c605_ns['helpers'] + '\n' +
        base_cpp_header + '\n' +
        c606_main)
    cmd = ['clang++-19', '-std=c++17', '-g', '-O1', '-pthread',
           '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
           str(src), '-o', str(binary)]
    subprocess.run(cmd, check=True)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='print_stacktrace=1:halt_on_error=1')
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
