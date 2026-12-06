#!/usr/bin/env python3
"""C6-09 end-to-end single-writer disp_cc_mdss_ahb_clk_src RCG handoff test:
real IOQcomClockProvider + real IOQcomDispCC + real SweetDispBranchDoor +
real SweetDispPllDoor + real SweetDispRcgDoor + real SweetMDSS
(SweetMDSSCore.inc + SweetMDSSClock.inc).

No fixture doors are used: IOQcomDispCC::start() publishes all three real doors
and SweetMDSS drives disp_cc_pll1 (0x1000), disp_cc_mdss_ahb_clk_src
(0x22bc/0x22c0) and branch=7 (0x4004) solely through IOQcomDispCC::writeRegister().

Usage: test-mh2lm-dispcc-rcg-handoff.py EXTRACTED_XNU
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

# ---- Static source-level single-writer invariants ----
core_inc = (arm / 'SweetMDSSCore.inc').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
disp_h = (arm / 'IOQcomDispCC.h').read_text()
rcg_door_h = (arm / 'SweetDispRcgDoor.h').read_text()
rcg_door_cpp = (arm / 'SweetDispRcgDoor.cpp').read_text()

# Every AHB RCG write phase in SweetMDSSCore.inc must branch on
# fCoreRoot==kSweetDispRcgAhb and keep dp_wr strictly in the else (MDP RCG) branch.
assert 'if (fCoreRoot==kSweetDispRcgAhb)' in core_inc
assert 'sweet_disp_rcg_door_step(kSweetDispRcgAhb,kSweetDispRcgStepProgram,' in core_inc
assert 'sweet_disp_rcg_door_step(kSweetDispRcgAhb,kSweetDispRcgStepUpdate,' in core_inc
assert 'sweet_disp_rcg_door_query(kSweetDispRcgAhb,&' in core_inc
for phase_marker in ('case CoreRoot:', 'case CoreRootUpdate:', 'case CoreRootWait:'):
    p_idx = core_inc.index(phase_marker)
    if_idx = core_inc.index('if (fCoreRoot==kSweetDispRcgAhb)', p_idx)
    else_idx = core_inc.index('} else {', if_idx)
    assert 'dp_wr(' not in core_inc[if_idx:else_idx], f'dp_wr reachable for AHB RCG in {phase_marker}'
assert 'dp_wr(dp_dispcc,0x22bc' not in core_inc
assert 'dp_wr(dp_dispcc,0x22c0' not in core_inc

# IOQcomDispCC.cpp keeps exactly one volatile store statement inside writeRegister().
assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'kIOQcomDispAhbSrc=6,' in disp_h
assert 'kSweetDispRcgAhbCmdOffset = 0x22bcu' in rcg_door_h
assert 'kSweetDispRcgAhbCfgOffset = 0x22c0u' in rcg_door_h
assert 'kSweetDispRcgCfgMask = 0x10371fu' in rcg_door_h
assert 'sweet_disp_rcg_door_publish' in rcg_door_cpp

# ---- Build combined end-to-end harness ----
here = Path(__file__).resolve().parent
core_script = here / 'test-mh2lm-display-core.py'
core_ns = {'__file__': str(core_script), '__name__': 'c609_core_fixture'}
exec(compile(core_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(core_script), 'exec'), core_ns)

prelude = core_ns['prelude']
actual = core_ns['actual']
helpers = core_ns['helpers']

prelude = prelude.replace(
    'static unsigned badMap=99',
    'static bool dispccNub=false;\nstatic size_t dispccLength=0x20000;\nstatic unsigned badMap=99',
    1)
prelude = prelude.replace(
    'void setProperty(const char*,OSObject*){}',
    'void setProperty(const char*k,OSObject*o){if(!o)return;o->retain();'
    'if(properties.count(k))properties[k]->release();properties[k]=o;}',
    1)
prelude = prelude.replace(
    'struct IOService : OSObject {',
    'struct IOService : OSObject {\n'
    ' std::string serviceName;\n'
    ' const char *getName() const { return serviceName.empty()?nullptr:serviceName.c_str(); }\n'
    ' void setName(const char *s) { serviceName=s?s:""; }\n',
    1)
prelude += r'''
template<class T> static T*fixtureAlloc(){return new T();}
using IOPhysicalAddress=uint64_t;
using IOVirtualAddress=uintptr_t;
using IOByteCount=uint64_t;
static unsigned delayCalls=0;
static uint64_t delayUsTotal=0;
static void IODelay(unsigned us){++delayCalls;delayUsTotal+=us;}
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t,thread_call_param_t);
struct FixtureThreadCall { thread_call_func_t fn; thread_call_param_t p; };
typedef FixtureThreadCall *thread_call_t;
static thread_call_t thread_call_allocate(thread_call_func_t fn,thread_call_param_t p){
 return new FixtureThreadCall{fn,p};
}
static bool thread_call_enter_delayed(thread_call_t,uint64_t){return false;}
static bool thread_call_cancel(thread_call_t){return true;}
static bool thread_call_cancel_wait(thread_call_t){return true;}
static void thread_call_free(thread_call_t c){delete c;}
static void clock_interval_to_deadline(uint32_t interval,uint32_t scale,uint64_t *result){
 *result=fakeTicks+uint64_t(interval)*uint64_t(scale);
}
static constexpr uint32_t kMillisecondScale=1000000u;
'''
prelude = prelude.replace(
    'if(o!=0x3000)regs[b+o]|=1u<<26; // autonomous PCAL status may change during MODE writes',
    'if(o!=0x3000)regs[b+o]|=1u<<26; // autonomous PCAL status may change during MODE writes\n'
    '   return;\n'
    '  }\n'
    '  if(o==0x22c0){\n'
    '   /* Real SM8150 hardware sets CMD_DIRTY_CFG (0x10) on CFG_RCGR write (0182 finding). */\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;regs[b+0x22bc]|=0x10u;\n'
    '   return;\n'
    '  }\n'
    '  if(false){',
    1)
assert 'CMD_DIRTY_CFG (0x10)' in prelude
# On real SM8150 hardware, DIRTY_CFG (0x10) stays latched until software writes CMD_UPDATE (bit 0).
helpers = helpers.replace(
    'if(physicalUpdate)regs[root]&=~0xf1u;',
    'if(physicalUpdate&&(regs[root]&1u))regs[root]&=~0xf1u;',
    1)
assert 'if(physicalUpdate&&(regs[root]&1u))regs[root]&=~0xf1u;' in helpers
prelude = prelude.replace(
    'if(rpmhNub){assert(i<4);',
    'if(dispccNub){assert(i==0);m->customPA=0x0af00000;m->customSize=dispccLength;}\n'
    'if(rpmhNub){assert(i<4);',
    1)

# Disable ALL fixture doors in Harness so ONLY real IOQcomDispCC owns them!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-09 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-09 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-09 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-09 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-09 test uses real IOQcomClockProvider */')
assert helpers.count('C6-09 test uses real IOQcomDispCC') == 4

clock_header = re.sub(r'^#include.*\n', '', (arm / 'IOQcomClock.h').read_text(), flags=re.M)
for cls in ('IOQcomClockHandle : public OSObject',
            'IOQcomClockDomainHandle : public OSObject',
            'IOQcomClockPllHandle : public OSObject',
            'IOQcomClockProvider : public IOService'):
    clock_header = clock_header.replace('class ' + cls + ' {', 'struct ' + cls + ' {')
clock_source = '#undef super\n' + re.sub(r'^#include.*\n', '', (arm / 'IOQcomClock.cpp').read_text(), flags=re.M)

disp_header = re.sub(r'^#include.*\n', '', disp_h, flags=re.M)
disp_header = disp_header.replace('class IOQcomDispCC : public IOQcomClockController {',
                                  'struct IOQcomDispCC : public IOQcomClockController {')
disp_header = re.sub(r'^\s*(private|protected):\s*$', 'public:', disp_header, flags=re.M)

disp_source = re.sub(r'^#include.*\n', '', disp_cpp, flags=re.M)
disp_source = disp_source.replace('kIOQcomLogBuf', 'kIOQcomDispLogBuf')
disp_source = disp_source.replace(
    'uint32_t observed=*(const volatile uint32_t *)(base+offset/sizeof(uint32_t));',
    'uint32_t observed=readReg((uintptr_t)base,offset);')
disp_source = disp_source.replace(
    '*(volatile uint32_t *)((uintptr_t)base+offset)=value;',
    'writeReg((uintptr_t)base,offset,value);')
disp_source = disp_source.replace('__asm__ volatile("dmb oshld" ::: "memory");', '(void)0;')
disp_source = disp_source.replace('__asm__ volatile("dmb oshst" ::: "memory");', '(void)0;')
disp_source = '#undef super\n' + disp_source

tests = r'''
static bool logged(const std::string&needle){
 for(auto&m:messages)if(m.find(needle)!=std::string::npos)return true;
 return false;
}
static unsigned ahbRcgTraceWrites(){
 unsigned n=0;
 for(auto&o:trace)if(o.write&&(o.addr==bases[1]+0x22bc||o.addr==bases[1]+0x22c0))++n;
 return n;
}
static unsigned mdpRcgTraceWrites(){
 unsigned n=0;
 for(auto&o:trace)if(o.write&&(o.addr==bases[1]+0x20c8||o.addr==bases[1]+0x20cc))++n;
 return n;
}
static void setData(IOService*s,const char*k,const void*p,unsigned n){
 OSData*d=OSData::withBytes(p,n);assert(d);s->setProperty(k,d);d->release();
}
static IOService*clockProvNub(){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);return n;
}
static IOService*dispCCNode(){
 dispccNub=true;dispccLength=0x20000;
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1,var=0x8150;
 setData(n,"sweet,dispcc-abi",&abi,4);setData(n,"sweet,dispcc-variant",&var,4);return n;
}
struct RealDispCC {
 IOService *pn=nullptr,*dn=nullptr;
 IOQcomClockProvider *prov=nullptr;
 IOQcomDispCC *disp=nullptr;
 bool started=false;
 void start(){
  pn=clockProvNub();prov=fixtureAlloc<IOQcomClockProvider>();assert(prov->start(pn));
  dn=dispCCNode();disp=fixtureAlloc<IOQcomDispCC>();assert(disp->start(dn));
  dispccNub=false;started=true;
 }
 void stop(){
  if(!started)return;
  disp->stop(dn);
  /* All doors must be withdrawn by stop() itself before unmap/release. */
  assert(sweet_disp_domain_door()==nullptr);
  assert(sweet_disp_rcg_door()==nullptr);
  assert(sweet_disp_pll_door()==nullptr);
  assert(sweet_disp_branch_door()==nullptr);
  disp->release();dropNub(dn);
  prov->stop(pn);prov->release();dropNub(pn);
  disp=nullptr;dn=nullptr;prov=nullptr;pn=nullptr;started=false;
 }
 ~RealDispCC(){stop();}
};
static void checkLogBudget(){
 for(auto&m:messages){
  if(m.find("SWEET CLOCK:")!=std::string::npos||
     m.find("SWEET MDSS CORE:")!=std::string::npos||
     m.find("SWEET MDSS CLOCK:")!=std::string::npos){
   assert(m.size()+7<=254);
  }
 }
}
static void untilCore(Harness&h,unsigned phase){
 for(unsigned i=0;i<4000&&h.m->fCorePhase!=phase&&h.m->fManagedState!=SweetMDSS::ManagedFault;++i)h.step();
 assert(h.m->fCorePhase==phase);
}

int main(){
 const bool dump=getenv("MH2LM_C609_DUMP")&&strcmp(getenv("MH2LM_C609_DUMP"),"1")==0;

 /* ---- 1. Real 0182 natural boot: PLL1 (15 writes) -> AHB RCG (16/17) -> branch=7 (18) ---- */
 {
  messages.clear();trace.clear();offPLLs=2; /* PLL0 inherited, PLL1 cold */
  RealDispCC cc;cc.start();
  assert(cc.disp->registerWrites()==0);
  assert(sweet_disp_rcg_door()!=nullptr&&strcmp(sweet_disp_rcg_door()->name,"IOQcomDispCC")==0);
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x6 owner=dispcc phase=rcg-handoff result=0 root=0 cmd=0x22bc cfg=0x22c0 target-hz=75000000 writes=0"));
  assert(logged("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=0 controller=cc2:0x0 clocks=2 writes=0"));
  {
   Harness h;
   /* Exact 0181 arrival words: PLL1 cold, AHB RCG cmd=0 cfg=0x1, branch=7 zero-readback */
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
   regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
   regs[bases[1]+0x22bc]=0;regs[bases[1]+0x22c0]=1;
   regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
   dropClockWrite=bases[1]+0x4004;
   h.begin();
   for(unsigned j=0;j<4000&&!h.m->coreReady()&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->coreReady());
   assert(cc.disp->registerWrites()==18u); /* 1 GDSC + 15 PLL1 + 2 AHB RCG */
   assert(ahbRcgTraceWrites()==2u);
   assert(mdpRcgTraceWrites()==2u);        /* MDP RCG (root=1) still on SweetMDSSCore.inc */
   assert(h.m->fCoreRootDirectWrites[0]==0u&&h.m->fCoreRootDirectWrites[1]==2u);
   assert(h.m->fCorePllDirectWrites[1]==0u);
   assert(regs[bases[1]+0x22c0]==0x40fu&&(regs[bases[1]+0x22bc]&0x800000f1u)==0u);
   SweetDispRcgQuery rq={};
   assert(cc.disp->queryHandoffRcg(0,&rq)==kIOReturnSuccess);
   assert(rq.readable&&!rq.updatePending&&!rq.rootOff&&rq.rateKnown);
   assert(rq.sel==4u&&rq.div==15u&&rq.mode==0u&&rq.decodedHz==75000000ULL);
   /* Continue through branch=7 (19th write on IOQcomDispCC) and active scanout */
   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
   assert(cc.disp->registerWrites()==19u);
   assert(h.m->fClockDirectWrites[7]==0u&&h.m->fCoreRootDirectWrites[0]==0u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x6 consumer=SweetMDSS phase=rcg-program result=0 root=0 cfg-off=0x22c0 before=0x1 want=0x40f sel=4 div=15 hz=75000000 stores=1 writes=17"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x6 consumer=SweetMDSS phase=rcg-update result=0 root=0 cmd-off=0x22bc before=0x10 want=0x11 stores=1 writes=18"));
   assert(logged("SWEET MDSS CORE: rcg-handoff root=0 owner=IOQcomDispCC cmd=0 cfg=0x40f sel=4 div=15 hz=75000000 direct-writes=0 owner-writes=18"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS phase=branch-write result=0 branch=7 cbcr=0x4004 enable=1 before=0 want=0x1 immediate=0 stores=1 writes=19"));
   assert(logged("SWEET MDSS CLOCK: branch-handoff branch=7 owner=IOQcomDispCC enable=1 before=0 want=0x1 immediate=0 direct-writes=0 owner-writes=19"));
   checkLogBudget();
   if(dump){
    for(auto&m:messages){
     if(m.find("phase=rcg-handoff ")!=std::string::npos||
        m.find("phase=rcg-program ")!=std::string::npos||
        m.find("phase=rcg-update ")!=std::string::npos||
        m.find("SWEET MDSS CORE: rcg-handoff ")!=std::string::npos){
      fprintf(stderr,"%s",m.c_str());
     }
    }
   }
   dropClockWrite=0;
   cc.stop();
  }
  offPLLs=0;
 }

 /* ---- 2. Reserved CFG bits outside 0x10371f preserved + verified XO 19.2 MHz rate point ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealDispCC cc;cc.start();
  /* Seed reserved/unrelated bits 0x5a000000u plus stale controlled bits 0x00100301u */
  regs[bases[1]+0x1000]=0x80000005u;regs[bases[1]+0x1038]=1u;regs[bases[1]+0x100c]=7u;
  regs[bases[1]+0x1004]=0x1fu;regs[bases[1]+0x1040]=0x4000u;
  regs[bases[1]+0x22bc]=0u;regs[bases[1]+0x22c0]=0x5a100301u;
  SweetDispRcgOp op={};
  SweetDispRcgQuery q={};
  /* Program 75 MHz: mask 0x10371f cleared, 0x5a000000 preserved -> 0x5a00040f.
   * Hardware sets CMD_DIRTY_CFG (0x10); Update must accept 0x10 and write 0x11. */
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnSuccess);
  assert(op.stores==1u&&op.before==0x5a100301u&&op.want==0x5a00040fu&&op.sel==4u&&op.div==15u&&op.targetHz==75000000ULL);
  assert(regs[bases[1]+0x22c0]==0x5a00040fu&&regs[bases[1]+0x22bc]==0x10u&&cc.disp->registerWrites()==1u);
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepUpdate,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnSuccess);
  assert(op.stores==1u&&op.before==0x10u&&op.want==0x11u&&cc.disp->registerWrites()==2u);
  regs[bases[1]+0x22bc]=0u; /* simulate hardware update completion */
  assert(cc.disp->queryHandoffRcg(0,&q)==kIOReturnSuccess&&q.rateKnown&&q.decodedHz==75000000ULL&&q.cfg==0x5a00040fu);
  /* Program XO 19.2 MHz: preserves 0x5a000000u -> 0x5a000000u */
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,kSweetDispRcgSelXo,19200000ULL,&op)==kIOReturnSuccess);
  assert(op.stores==1u&&op.before==0x5a00040fu&&op.want==0x5a000000u&&op.sel==0u&&op.div==0u&&op.targetHz==19200000ULL);
  regs[bases[1]+0x22bc]=0u;
  assert(cc.disp->queryHandoffRcg(0,&q)==kIOReturnSuccess&&q.rateKnown&&q.decodedHz==19200000ULL);
  checkLogBudget();
  cc.stop();
 }

 /* ---- 3. Single-writer door exclusion & rogue withdrawal refusal ---- */
 {
  messages.clear();
  RealDispCC cc;cc.start();
  SweetDispRcgDoor rogue={"RogueRcg",(void*)0x1,
   [](void*,uint32_t,SweetDispRcgQuery*)->IOReturn{return kIOReturnSuccess;},
   [](void*,uint32_t,uint32_t,uint32_t,uint64_t,SweetDispRcgOp*)->IOReturn{return kIOReturnSuccess;},
   nullptr};
  assert(!sweet_disp_rcg_door_publish(&rogue));
  assert(logged("phase=rcg-handoff result="+std::to_string(kIOReturnExclusiveAccess)+" detail=door-taken owner=IOQcomDispCC"));
  sweet_disp_rcg_door_withdraw(&rogue);
  assert(sweet_disp_rcg_door()!=nullptr&&strcmp(sweet_disp_rcg_door()->name,"IOQcomDispCC")==0);
  cc.stop();
  assert(sweet_disp_rcg_door()==nullptr);
 }

 /* ---- 4. Owner absent before preflight & withdrawn before CoreRoot/Update/Wait: ZERO fallback ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  /* Absent before preflight */
  assert(sweet_disp_rcg_door()==nullptr);
  {
   Harness h;
   trace.clear();
   assert(h.m->beginScanout(h.pool,h.channel)!=0&&ahbRcgTraceWrites()==0&&!writes());
  }
  /* Withdrawn right before CoreRoot (root=0) -> ZERO AHB RCG writes, zero fallback */
  RealDispCC cc1;cc1.start();
  {
   Harness h;
   h.begin();
   untilCore(h,CoreRoot);
   assert(h.m->fCoreRoot==0u&&ahbRcgTraceWrites()==0u);
   cc1.disp->withdrawRcgHandoff();
   assert(sweet_disp_rcg_door()==nullptr);
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(ahbRcgTraceWrites()==0u&&h.m->fCoreRootDirectWrites[0]==0u);
   assert(logged("SWEET MDSS CORE: rcg-handoff root=0 result="+std::to_string(kIOReturnNotReady)+" stage=handoff detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
   assert(!sourceWritten());
   cc1.stop();
  }
  /* Withdrawn right before CoreRootUpdate (root=0) -> only 1 CFG store, zero CMD store, zero fallback */
  RealDispCC cc2;cc2.start();
  {
   messages.clear();trace.clear();
   Harness h;
   h.begin();
   untilCore(h,CoreRootUpdate);
   assert(h.m->fCoreRoot==0u&&ahbRcgTraceWrites()==1u);
   cc2.disp->withdrawRcgHandoff();
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&ahbRcgTraceWrites()==1u&&h.m->fCoreRootDirectWrites[0]==0u);
   assert(!sourceWritten());
   cc2.stop();
  }
  /* Withdrawn right before CoreRootWait (root=0) -> fails CoreFault stage=wait, zero fallback */
  RealDispCC cc3;cc3.start();
  {
   messages.clear();trace.clear();
   Harness h;
   physicalUpdate=false;
   h.begin();
   untilCore(h,CoreRootWait);
   assert(h.m->fCoreRoot==0u&&ahbRcgTraceWrites()==2u);
   cc3.disp->withdrawRcgHandoff();
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&ahbRcgTraceWrites()==2u&&h.m->fCoreRootDirectWrites[0]==0u);
   assert(logged("SWEET MDSS CORE: rcg-handoff root=0 result="+std::to_string(kIOReturnNotReady)+" stage=wait detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
   assert(!sourceWritten());
   physicalUpdate=true;
   cc3.stop();
  }
 }

 /* ---- 5. Direct IOQcomDispCC refusal matrix (all ZERO stores) + CoreRootWait update timeout ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealDispCC cc;cc.start();
  SweetDispRcgOp op={};
  SweetDispRcgQuery q={};
  regs[bases[1]+0x1000]=0x80000005u;regs[bases[1]+0x1038]=1u;regs[bases[1]+0x100c]=7u;
  regs[bases[1]+0x1004]=0x1fu;regs[bases[1]+0x1040]=0x4000u;
  regs[bases[1]+0x22bc]=0u;regs[bases[1]+0x22c0]=1u;
  /* Unowned MDP RCG (root=1) refused with zero stores */
  assert(cc.disp->queryHandoffRcg(1,&q)==kIOReturnNotFound&&strcmp(q.detail,"root-not-owned")==0);
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnNotFound&&op.stores==0);
  /* Unallowed parent selectors (1, 5, 7) refused with zero stores */
  for(uint32_t badSel : {1u, 2u, 5u, 7u}){
   assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,badSel,75000000ULL,&op)==kIOReturnBadArgument);
   assert(strcmp(op.detail,"parent-not-allowed")==0&&op.stores==0);
  }
  /* Unsupported rates refused with zero stores */
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,kSweetDispRcgSelPll1Main,100000000ULL,&op)==kIOReturnBadArgument);
  assert(strcmp(op.detail,"rate-unsupported")==0&&op.stores==0);
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,kSweetDispRcgSelXo,75000000ULL,&op)==kIOReturnBadArgument);
  assert(strcmp(op.detail,"rate-unsupported")==0&&op.stores==0);
  /* Unknown step refused with zero stores */
  assert(cc.disp->stepHandoffRcg(0,99,kSweetDispRcgSelXo,19200000ULL,&op)==kIOReturnBadArgument);
  assert(strcmp(op.detail,"bad-step")==0&&op.stores==0);
  /* Parent PLL1 not locked/ready refused with zero stores */
  regs[bases[1]+0x1000]=0u;regs[bases[1]+0x1038]=0u;
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnNotReady);
  assert(strcmp(op.detail,"parent-not-ready")==0&&op.stores==0);
  regs[bases[1]+0x1000]=0x80000005u;regs[bases[1]+0x1038]=1u;
  /* Pending update refused on both Program and Update with zero stores.
   * On Program, DIRTY_CFG (0x10) is also refused; on Update, DIRTY_CFG alone
   * is expected, while CMD_UPDATE (0x1 / 0x11) or M/N/D dirty (0x20) is refused. */
  regs[bases[1]+0x22bc]=0x10u;
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnBusy);
  assert(strcmp(op.detail,"update-pending")==0&&op.stores==0);
  regs[bases[1]+0x22bc]=0x11u;
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepUpdate,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnBusy);
  assert(strcmp(op.detail,"update-pending")==0&&op.stores==0);
  regs[bases[1]+0x22bc]=0x20u;
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepUpdate,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnBusy);
  assert(strcmp(op.detail,"update-pending")==0&&op.stores==0);
  regs[bases[1]+0x22bc]=0u;
  /* Unmapped window refused with zero stores */
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->queryHandoffRcg(0,&q)==kIOReturnNotReady&&strcmp(q.detail,"window-absent")==0);
  assert(cc.disp->stepHandoffRcg(0,kSweetDispRcgStepProgram,kSweetDispRcgSelPll1Main,75000000ULL,&op)==kIOReturnNotReady&&strcmp(op.detail,"window-absent")==0&&op.stores==0);
  cc.disp->fWindow.base=savedBase;
  assert(cc.disp->registerWrites()==0u&&ahbRcgTraceWrites()==0u);
  /* CoreRootWait update timeout leaves scanout unpinned with zero direct MDSS writes */
  {
   Harness h;
   h.begin();
   untilCore(h,CoreRootUpdate);
   physicalUpdate=false;
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(cc.disp->registerWrites()==3u&&ahbRcgTraceWrites()==2u&&h.m->fCoreRootDirectWrites[0]==0u); /* 1 GDSC + 2 AHB RCG */
   assert(!sourceWritten());
   physicalUpdate=true;
   checkLogBudget();
   cc.stop();
  }
 }

 printf("PASS: actual C6-09 single-writer disp_cc_mdss_ahb_clk_src (0x22bc/0x22c0) handoff; "
        "real IOQcomDispCC + SweetDispRcgDoor + SweetMDSSCore end-to-end PLL1(15)+AHB-RCG(16/17)+"
        "branch7(18)->SweetScanoutActive with zero direct MDSS writes, preserved CFG bits outside "
        "0x10371f, verified 75MHz/19.2MHz points, single-writer exclusion, owner-absent/mid-flight-"
        "withdraw zero-fallback refusal across CoreRoot/Update/Wait, bad-parent/rate/PLL1-unready/"
        "update-pending/unowned/unmapped refusals, update timeout, and <=254B log budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c609-handoff-') as temp:
    cpp = Path(temp) / 'test.cpp'
    binary = Path(temp) / 'test'
    cpp.write_text(
        prelude + actual['DSI_MEMORY_FIXTURE'] + actual['pool_fixture'] +
        actual['header'] + actual['source'] + helpers +
        clock_header + disp_header + clock_source + disp_source + tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-c609-kept.cpp').write_text(cpp.read_text())
    subprocess.run(
        [os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)],
        check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
