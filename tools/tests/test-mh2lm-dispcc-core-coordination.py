#!/usr/bin/env python3
"""C6-10 end-to-end host test: core resource coordination through public
IOQcomClockProvider handles & token + IOQcomDispCC single-writer doors.

Compiles real IOQcomClockProvider, IOQcomDispCC, all 5 real doors (ClockLease,
DispBranch, DispPll, DispRcg, DispDomain — ZERO fixture doors), and real
SweetMDSS together under ASan/UBSan.

Usage: test-mh2lm-dispcc-core-coordination.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

xnu = Path(sys.argv[1]).resolve()
arm = xnu / 'iokit/Kernel/arm'

core_inc = (arm / 'SweetMDSSCore.inc').read_text()
core_code = re.sub(r'/\*.*?\*/', '', core_inc, flags=re.S)
disp_h = (arm / 'IOQcomDispCC.h').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
clk_cpp = (arm / 'IOQcomClock.cpp').read_text()
br_h = (arm / 'SweetDispBranchDoor.h').read_text()
br_cpp = (arm / 'SweetDispBranchDoor.cpp').read_text()
pll_h = (arm / 'SweetDispPllDoor.h').read_text()
lease_h = (arm / 'SweetClockLeaseDoor.h').read_text()

# ---- Static C6-10 single-writer & zero-direct-write invariants ----
assert core_code.count('dp_wr(') == 0, f'SweetMDSSCore.inc still has direct dp_wr()!'
for bad_rd in ('dp_rd(dp_dispcc,0x0', 'dp_rd(dp_dispcc,0x1000', 'dp_rd(dp_dispcc,b',
               'dp_rd(dp_dispcc,0x2080', 'dp_rd(dp_dispcc,0x200c', 'dp_rd(dp_dispcc,branches',
               'dp_rd(dp_dispcc,off', 'dp_rd(dp_dispcc,0x20c8', 'dp_rd(dp_dispcc,0x20cc',
               'dp_rd(dp_dispcc,0x22bc', 'dp_rd(dp_dispcc,0x22c0', 'dp_rd(dp_dispcc,0x3000'):
    assert bad_rd not in core_code, f'SweetMDSSCore.inc still has direct {bad_rd}!'

assert 'sweet_disp_branch_door_query(' in core_code
assert 'sweet_disp_pll_door_query(' in core_code
assert 'sweet_disp_rcg_door_query(' in core_code
assert 'sweet_disp_domain_door_query(' in core_code
assert 'ensureCoreCoordBinding()' in core_code
assert 'coreCoordLeaseValid()' in core_code
assert 'releaseCoreCoordLease(' in core_code

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'IOQcomDispCC::queryHandoffBranch(' in disp_cpp
assert 'kSweetDispPll0 = 0u' in pll_h
assert 'kSweetClockLeaseCoreCoordMask    = 0x3fu' in lease_h
assert 'kSweetClockLeaseCoreCoordCount   = 6u' in lease_h
assert 'sweet_disp_branch_door_query(' in br_h and 'sweet_disp_branch_door_query(' in br_cpp
assert 'phase=core-bind result=0' in clk_cpp
assert 'phase=core-lease-acquire result=0' in clk_cpp
assert 'phase=core-lease-release result=0' in clk_cpp

# ---- Reuse RealClockStack + Harness from test-mh2lm-dispcc-dsi-lease-binding.py ----
here = Path(__file__).resolve().parent
c604_script = here / 'test-mh2lm-dispcc-dsi-lease-binding.py'
c604_ns = {'__file__': str(c604_script), '__name__': 'c610_base'}
exec(compile(c604_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(c604_script), 'exec'), c604_ns)

base_cpp_header = c604_ns['tests'].split('int main(){', 1)[0]

c610_main = r'''
int main(){
 const bool dump=getenv("MH2LM_C610_DUMP")&&strcmp(getenv("MH2LM_C610_DUMP"),"1")==0;

 /* ---- 1. 0191-shaped natural warm boot: public core-bind (binding=1, 6 handles)
  *         + core-warm token=65537 -> GDSC(1) -> PLL0(RO) -> PLL1(16) -> AHB(18)
  *         -> MDP(20) -> core-coord op=ready -> CoreReady -> RSC(2,65538,br7=21)
  *         -> DSI0(3,65539,warm=22..27) -> SweetScanoutActive + MH2LM_C610_DUMP=1 ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  assert(cc.prov->fHandles==0u&&cc.disp->registerWrites()==0u);

  /* All 6 core resources are owned by IOQcomDispCC via ownsHandoffClock(). */
  const uint32_t coreIds[6]={3u,4u,6u,2u,7u,1u};
  for(uint32_t id:coreIds)assert(cc.disp->ownsHandoffClock(id));
  for(uint32_t bad:{0u,15u,99u})assert(!cc.disp->ownsHandoffClock(bad));

  {
   Harness h;initNaturalRegs();
   assert(h.m->fCoreCoordBinding==0u&&h.m->fCoreCoordToken==0u);
   assert(!h.m->coreCoordLeaseValid());

   h.begin();
   /* Step strictly until CoreReady: verify CoreReady is reached via public
    * core-coord token=65537 BEFORE final scanout completion (CoreReady != consumer done!). */
   for(unsigned n=0;n<4000&&h.m->fCorePhase!=CoreReady&&h.m->fManagedState!=SweetMDSS::ManagedFault;++n)h.step();
   assert(h.m->fCorePhase==CoreReady&&h.m->coreReady());
   assert(h.m->fCoreCoordBinding==1u&&h.m->fCoreCoordGeneration==1u);
   assert(h.m->fCoreCoordToken==65537ULL&&h.m->coreCoordLeaseValid());
   assert(h.m->fCoreInheritedPLL==1u); /* PLL0 inherited read-only via IOQcomDispCC */
   assert(cc.prov->fHandles==6u); /* 6 real IOQcomClockHandle objects for Core */
   assert(cc.disp->registerWrites()==20u); /* 1 GDSC + 15 PLL1 + 2 AHB RCG + 2 MDP RCG */
   assert(!sourceWritten()&&h.m->fScanoutState!=SweetScanoutActive); /* CoreReady != final consumer complete! */

   /* Continue to final consumer completion (RSC -> DSI0 -> SweetScanoutActive). */
   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
   assert(h.m->fCoreCoordBinding==1u&&h.m->fCoreCoordToken==65537ULL);
   assert(h.m->fRscClockBinding==2u&&h.m->fNoCClockToken==65538ULL);
   assert(h.m->fDsiClockBinding==3u&&h.m->fManagedClock==65539ULL);
   assert(cc.prov->fHandles==17u); /* 6 Core + 4 RSC + 7 DSI0 */
   assert(cc.disp->registerWrites()==27u);
   assert(h.m->fCoreDomainDirectWrites==0u&&
          h.m->fCorePllDirectWrites[0]==0u&&h.m->fCorePllDirectWrites[1]==0u&&
          h.m->fCoreRootDirectWrites[0]==0u&&h.m->fCoreRootDirectWrites[1]==0u);

   /* Verify exact ordered C6-10 product rows! */
   size_t pBind=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x3 consumer=SweetMDSS-Core phase=core-bind result=0 binding=1 generation=1 handles=6 mask=0x3f first-handle=1");
   size_t mBind=logPos("SWEET MDSS CORE: core-bind owner=IOQcomClockProvider binding=1 generation=1 handles=6 mask=0x3f first-handle=1");
   size_t pAcq=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x3 consumer=SweetMDSS-Core phase=core-lease-acquire result=0 role=core-warm token=65537 generation=1 mask=0x3f holders=1 handles=6");
   size_t mBeg=logPos("SWEET MDSS CORE: core-coord op=begin role=core-warm token=65537 owner=IOQcomClockProvider binding=1 generation=1 handles=6 mask=0x3f");
   size_t gdscMdss=logPos("SWEET MDSS CORE: gdsc-handoff domain=0 owner=IOQcomDispCC");
   size_t pllMdss=logPos("SWEET MDSS CORE: pll-handoff pll=1 owner=IOQcomDispCC");
   size_t ahbMdss=logPos("SWEET MDSS CORE: rcg-handoff root=0 owner=IOQcomDispCC");
   size_t mdpMdss=logPos("SWEET MDSS CORE: mdp-rcg-handoff root=1 owner=IOQcomDispCC");
   size_t mRdy=logPos("SWEET MDSS CORE: core-coord op=ready token=65537 owner=IOQcomClockProvider binding=1 generation=1 handles=6 direct-writes=0 owner-writes=20");
   size_t coreDone=logPos("SWEET MDSS CORE: profile2 GDSC held, PLL0=1380MHz PLL1=600MHz inherited-mask=0x1 AHB=75MHz MDP=460MHz cold=0");
   size_t rscBind=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS-RSC phase=rsc-bind result=0 binding=2");
   assert(pBind!=std::string::npos&&pBind<mBind&&mBind<pAcq&&pAcq<mBeg);
   assert(mBeg<gdscMdss&&gdscMdss<pllMdss&&pllMdss<ahbMdss&&ahbMdss<mdpMdss&&mdpMdss<mRdy&&mRdy<coreDone&&coreDone<rscBind);

   if(dump){
    for(auto&m:messages){
     if(m.find("phase=core-bind ")!=std::string::npos||
        m.find("phase=core-lease-acquire ")!=std::string::npos||
        m.find("SWEET MDSS CORE: core-bind ")!=std::string::npos||
        m.find("SWEET MDSS CORE: core-coord op=begin ")!=std::string::npos||
        m.find("SWEET MDSS CORE: core-coord op=ready ")!=std::string::npos)
      fputs(m.c_str(),stderr);
    }
   }
   checkLogBudget();
  }
  /* Teardown released core-warm token=65537 and unbound all groups -> zero leaked handles! */
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x3 consumer=SweetMDSS-Core phase=core-lease-release result=0 role=core-warm token=65537 generation=1 mask=0x3f holders=0"));
  assert(logged("SWEET MDSS CORE: core-coord op=release role=core-warm token=65537 owner=IOQcomClockProvider binding=1 generation=1 holders=0"));
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 2. Unverified PLL0 cold write stays strictly disabled (read-only query OK, write refused) ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealClockStack cc;cc.start();
  regs[bases[1]+0x0000]=0x80000005u;regs[bases[1]+0x0004]=0x47u;
  regs[bases[1]+0x000c]=7u;regs[bases[1]+0x0038]=1u;regs[bases[1]+0x0040]=0xe000u;
  SweetDispPllQuery pq={};
  assert(cc.disp->queryHandoffPll(kSweetDispPll0,&pq)==kIOReturnSuccess);
  assert(pq.readable&&pq.locked&&pq.ready&&!pq.admissible&&strcmp(pq.detail,"ready-readonly")==0);
  regs[bases[1]+0x0000]=0u;regs[bases[1]+0x0038]=0u;
  assert(cc.disp->queryHandoffPll(kSweetDispPll0,&pq)==kIOReturnSuccess);
  assert(pq.readable&&!pq.ready&&!pq.admissible&&strcmp(pq.detail,"write-unverified")==0);
  SweetDispPllOp pop={};
  assert(cc.disp->stepHandoffPll(kSweetDispPll0,kSweetDispPllStepConfig,0,&pop)==kIOReturnNotFound&&pop.stores==0u);
  assert(cc.disp->registerWrites()==0u);
  /* Full SweetMDSS takeover with cold PLL0 (offPLLs=1) is refused cleanly before any write! */
  {
   offPLLs=1;Harness h;initNaturalRegs();
   regs[bases[1]+0x0000]=0u;regs[bases[1]+0x0038]=0u;
   assert(h.m->beginScanout(h.pool,h.channel)!=kIOReturnSuccess);
   assert(h.m->fCoreCoordToken==0u&&cc.disp->registerWrites()==0u&&!sourceWritten());
   offPLLs=0;
  }
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 3. queryHandoffBranch read-only + refusal matrix (zero stores) ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealClockStack cc;cc.start();
  regs[bases[1]+0x2080]=0x201u;regs[bases[1]+0x200c]=0x80000220u;
  SweetDispBranchQuery bq={};
  assert(cc.disp->queryHandoffBranch(kSweetDispBranchAhb,&bq)==kIOReturnSuccess);
  assert(bq.readable&&bq.enabled&&!bq.clockOff&&bq.cbcr==0x201u&&bq.offset==0x2080u);
  assert(cc.disp->queryHandoffBranch(kSweetDispBranchMdp,&bq)==kIOReturnSuccess);
  assert(bq.readable&&!bq.enabled&&bq.clockOff&&bq.cbcr==0x80000220u&&bq.offset==0x200cu);
  for(uint32_t bad:{10u,99u}){
   assert(cc.disp->queryHandoffBranch(bad,&bq)==kIOReturnNotFound&&strcmp(bq.detail,"branch-not-owned")==0);
  }
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->queryHandoffBranch(kSweetDispBranchAhb,&bq)==kIOReturnNotReady&&strcmp(bq.detail,"window-absent")==0);
  cc.disp->fWindow.base=savedBase;
  assert(cc.disp->registerWrites()==0u);
  cc.stop();
 }

 /* ---- 4. Missing provider / absent DISPCC / mid-flight withdrawal / stop (zero fallback, no reverse wait) ---- */
 {
  /* 4a. Provider door unpublished: beginCoreResources refuses with zero writes and zero local token! */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  cc.prov->withdrawClockLeaseDoor();
  assert(sweet_clock_lease_door()==nullptr);
  {
   Harness h;initNaturalRegs();
   h.begin();
   for(unsigned n=0;n<2000&&h.m->fScanoutState!=SweetScanoutFailed;++n)h.step();
   assert(h.m->fScanoutState==SweetScanoutFailed&&h.m->fCoreCoordBinding==0u&&h.m->fCoreCoordToken==0u);
   assert(cc.disp->registerWrites()==0u&&!sourceWritten());
   assert(logged("SWEET MDSS CORE: core-bind result="));
  }
  cc.stop();

  /* 4b. Mid-flight DISPCC withdrawal during CorePLLConfig: coreCoordLeaseValid() aborts immediately
   *     with zero further writes and no deadlock across provider gate! */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc2;cc2.start();
  {
   Harness h;initNaturalRegs();
   h.begin();
   for(unsigned n=0;n<4000&&h.m->fCorePhase!=CorePLLConfig;++n)h.step();
   assert(h.m->fCorePhase==CorePLLConfig&&h.m->fCoreCoordToken==65537ULL);
   size_t traceBefore=trace.size();
   cc2.stopDispCC();
   assert(!h.m->coreCoordLeaseValid());
   for(unsigned n=0;n<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++n)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(h.m->fCoreCoordToken==0u);
   for(size_t i=traceBefore;i<trace.size();++i)
    assert(!(trace[i].write&&trace[i].addr>=bases[1]&&trace[i].addr<bases[1]+0x20000));
   assert(!sourceWritten());
  }
  assert(cc2.prov->fHandles==0u);
  cc2.stop();

  /* 4c. Mid-flight stopCoreResources() cleanly transitions to CoreStopped and releases token/handles! */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc3;cc3.start();
  {
   Harness h;initNaturalRegs();
   h.begin();
   for(unsigned n=0;n<4000&&h.m->fCorePhase!=CorePLLConfig;++n)h.step();
   assert(h.m->fCorePhase==CorePLLConfig&&h.m->fCoreCoordToken==65537ULL&&cc3.prov->fHandles==6u);
   uint64_t writesBefore=cc3.disp->registerWrites();
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->stopCoreResources();
   }
   assert(h.m->fCorePhase==CoreStopped&&h.m->fCoreCoordToken==0u&&h.m->fCoreCoordBinding==0u);
   assert(cc3.prov->fHandles==0u&&cc3.disp->registerWrites()==writesBefore);
  }
  cc3.stop();

  /* 4d. Mid-flight provider lease-door withdrawal while DISPCC doors stay LIVE:
   *     ONLY coreCoordLeaseValid() in advanceCoreResources() catches it (zero further DISPCC writes)! */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc4;cc4.start();
  {
   Harness h;initNaturalRegs();
   h.begin();
   for(unsigned n=0;n<4000&&h.m->fCorePhase!=CorePLLConfig;++n)h.step();
   assert(h.m->fCorePhase==CorePLLConfig&&h.m->fCoreCoordToken==65537ULL);
   uint64_t writesBefore=cc4.disp->registerWrites();
   cc4.prov->withdrawClockLeaseDoor();
   for(unsigned n=0;n<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++n)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(cc4.disp->registerWrites()==writesBefore);
   assert(!sourceWritten());
   if(h.m->fCoreCoordBinding)cc4.prov->unbindConsumerClockGroup(h.m->fCoreCoordBinding);
  }
  assert(cc4.prov->fHandles==0u);
  cc4.stop();

  /* 4e. After CoreReady, provider lease-door withdrawal (while DISPCC doors stay LIVE)
   *     must immediately make coreReady() return false! */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc5;cc5.start();
  {
   Harness h;initNaturalRegs();
   h.begin();
   for(unsigned n=0;n<4000&&h.m->fCorePhase!=CoreReady;++n)h.step();
   assert(h.m->fCorePhase==CoreReady&&h.m->coreReady());
   cc5.prov->withdrawClockLeaseDoor();
   assert(!h.m->coreReady());
   if(h.m->fCoreCoordBinding)cc5.prov->unbindConsumerClockGroup(h.m->fCoreCoordBinding);
  }
  assert(cc5.prov->fHandles==0u);
  cc5.stop();
 }

 printf("PASS: C6-10 core resource coordination through public IOQcomClockProvider handles & token (binding=1, 6 handles, token=65537) + IOQcomDispCC doors; ZERO dp_wr in SweetMDSSCore.inc, PLL0 read-only query & write disabled, CoreBranches door query, CoreReady != consumer complete, mid-flight withdrawal & stop zero-fallback/zero-leak\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c610-') as td:
    td = Path(td)
    src = td / 'test.cpp'
    binary = td / 'test'
    src.write_text(
        c604_ns['prelude'] + '\n' +
        c604_ns['actual']['DSI_MEMORY_FIXTURE'] + '\n' +
        c604_ns['actual']['pool_fixture'] + '\n' +
        c604_ns['actual']['header'] + '\n' +
        c604_ns['actual']['source'] + '\n' +
        c604_ns['clock_header'] + '\n' +
        c604_ns['disp_header'] + '\n' +
        c604_ns['clock_source'] + '\n' +
        c604_ns['disp_source'] + '\n' +
        c604_ns['helpers'] + '\n' +
        base_cpp_header + '\n' +
        c610_main)
    subprocess.run([
        os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-O1', '-pthread',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
        str(src), '-o', str(binary)
    ], check=True)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
