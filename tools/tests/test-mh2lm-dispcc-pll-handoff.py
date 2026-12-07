#!/usr/bin/env python3
"""C6-08 end-to-end single-writer disp_cc_pll1 handoff test:
real IOQcomClockProvider + real IOQcomDispCC + real SweetDispBranchDoor +
real SweetDispPllDoor + real SweetMDSS (SweetMDSSCore.inc + SweetMDSSClock.inc).

No fixture doors are used: IOQcomDispCC::start() publishes both real doors and
SweetMDSS drives disp_cc_pll1 (PLL1, base 0x1000) and branch=7 (0x4004) solely
through IOQcomDispCC::writeRegister().

Usage: test-mh2lm-dispcc-pll-handoff.py EXTRACTED_XNU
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
pll_door_h = (arm / 'SweetDispPllDoor.h').read_text()
pll_door_cpp = (arm / 'SweetDispPllDoor.cpp').read_text()

# Every PLL write phase in SweetMDSSCore.inc must branch on fCorePLL==kSweetDispPll1
# and keep dp_wr strictly in the else (PLL0) branch.
assert 'if (fCorePLL==kSweetDispPll1)' in core_inc
for step_call in (
    'sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepConfig,c,&op)',
    'sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepRun,0,&op)',
    'sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepOut,0,&op)',
    'sweet_disp_pll_door_step(fCorePLL,kSweetDispPllStepGlobal,0,&op)',
):
    assert step_call in core_inc, step_call
for phase_marker in ('case CorePLLConfig:', 'case CorePLLRun:', 'case CorePLLOut:', 'case CorePLLGlobal:'):
    p_idx = core_inc.index(phase_marker)
    if_idx = core_inc.index('if (fCorePLL==kSweetDispPll1)', p_idx)
    else_idx = core_inc.index('} else {', if_idx)
    assert 'dp_wr(' not in core_inc[if_idx:else_idx], f'dp_wr reachable for PLL1 in {phase_marker}'

# IOQcomDispCC.cpp keeps exactly one volatile store statement inside writeRegister().
assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'kSweetDispPll1BaseOffset = 0x1000u' in pll_door_h
assert 'sweet_disp_pll_door_publish' in pll_door_cpp
# SM8150-v2: dispPll1Config must never write v1 TEST_CTL_HI (0x24..0x2c).
cfg_block = disp_cpp.split('dispPll1Config[kSweetDispPll1ConfigSteps] = {', 1)[1].split('};', 1)[0]
for v1_off in ('0x24u', '0x28u', '0x2cu'):
    assert not re.search(r'\{\s*' + v1_off, cfg_block), f'v1 TEST_CTL_HI offset {v1_off} in dispPll1Config'

# ---- Build combined end-to-end harness ----
here = Path(__file__).resolve().parent
core_script = here / 'test-mh2lm-display-core.py'
core_ns = {'__file__': str(core_script), '__name__': 'c608_core_fixture'}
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
    'if(rpmhNub){assert(i<4);',
    'if(dispccNub){assert(i==0);m->customPA=0x0af00000;m->customSize=dispccLength;}\n'
    'if(rpmhNub){assert(i<4);',
    1)

# Disable ALL fixture doors in Harness so ONLY real IOQcomDispCC owns them!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-08 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-08 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-08 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-08 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-08 test uses real IOQcomClockProvider */')
assert helpers.count('C6-08 test uses real IOQcomDispCC') == 4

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
static unsigned pll1TraceWrites(){
 unsigned n=0;
 for(auto&o:trace)if(o.write&&o.addr>=bases[1]+0x1000&&o.addr<=bases[1]+0x1040)++n;
 return n;
}
static unsigned pll1V1TestWrites(){
 unsigned n=0;
 for(auto&o:trace)if(o.write&&o.addr>=bases[1]+0x1024&&o.addr<=bases[1]+0x102c)++n;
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
 const bool dump=getenv("MH2LM_C608_DUMP")&&strcmp(getenv("MH2LM_C608_DUMP"),"1")==0;

 /* ---- 1. Real 0180/0181 natural boot: PLL0 inherited, PLL1 cold-configured by IOQcomDispCC,
  *         then branch=7 (0x4004) enabled by IOQcomDispCC -> total 16 writes, 0 direct writes ---- */
 {
  messages.clear();trace.clear();offPLLs=2; /* PLL0 inherited, PLL1 stopped/unconfigured */
  RealDispCC cc;cc.start();
  assert(cc.disp->registerWrites()==0);
  assert(sweet_disp_pll_door()!=nullptr&&strcmp(sweet_disp_pll_door()->name,"IOQcomDispCC")==0);
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x4 owner=dispcc phase=pll-handoff result=0 pll=1 base=0x1000 target-hz=600000000 writes=0"));
  assert(logged("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=0 controller=cc2:0x0 clocks=2 writes=0"));
  {
   Harness h;
   /* Match exact 0175/0180 arrival words for disp_cc_pll1: mode=0 l=0 cal=0 alpha=0 opmode=0 user=1 */
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
   regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
   /* Match 0180 branch=7 zero-readback */
   regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
   dropClockWrite=bases[1]+0x4004;
   h.begin();
   for(unsigned j=0;j<4000&&!h.m->coreReady()&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->coreReady());
   assert(h.m->fCoreInheritedPLL==1u); /* PLL0 inherited, PLL1 programmed */
   assert(cc.disp->registerWrites()==20u); /* 1 GDSC + 15 PLL1 + 2 AHB RCG + 2 MDP RCG */
   assert(pll1TraceWrites()==15u);
   assert(pll1V1TestWrites()==0u);
   assert(h.m->fCorePllDirectWrites[1]==0u&&h.m->fCorePllDirectWrites[0]==0u);
   assert(regs[bases[1]+0x1004]==0x1fu&&regs[bases[1]+0x1008]==0x44u&&regs[bases[1]+0x1040]==0x4000u);
   assert(regs[bases[1]+0x1038]==1u&&(regs[bases[1]+0x100c]&7u)==7u&&(regs[bases[1]+0x1000]&0x80000005u)==0x80000005u);
   /* Continue through branch=7 (19th write on IOQcomDispCC) and active scanout */
   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
   assert(cc.disp->registerWrites()==21u);
   assert(h.m->fClockDirectWrites[7]==0u&&h.m->fCorePllDirectWrites[1]==0u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x4 consumer=SweetMDSS phase=pll-config result=0 pll=1 steps=12 l=0x1f cal=0x44 alpha=0x4000 writes=13"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x4 consumer=SweetMDSS phase=pll-run result=0 pll=1 opmode=0x1 stores=1 writes=14"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x4 consumer=SweetMDSS phase=pll-enable result=0 pll=1 mode=0x84800005 user=0x7 opmode=0x1 stores=2 writes=16"));
   assert(logged("SWEET MDSS CORE: pll-handoff pll=1 owner=IOQcomDispCC inherited=0 steps=15 direct-writes=0 owner-writes=16 mode=0x84800005"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS phase=branch-write result=0 branch=7 cbcr=0x4004 enable=1 before=0 want=0x1 immediate=0 stores=1 writes=21"));
   assert(logged("SWEET MDSS CLOCK: branch-handoff branch=7 owner=IOQcomDispCC enable=1 before=0 want=0x1 immediate=0 direct-writes=0 owner-writes=21"));
   checkLogBudget();
   if(dump){
    for(auto&m:messages){
     if(m.find("phase=pll-handoff ")!=std::string::npos||
        m.find("phase=pll-config ")!=std::string::npos||
        m.find("phase=pll-run ")!=std::string::npos||
        m.find("phase=pll-enable ")!=std::string::npos||
        m.find("SWEET MDSS CORE: pll-handoff ")!=std::string::npos){
      fprintf(stderr,"%s",m.c_str());
     }
    }
   }
   dropClockWrite=0;
   cc.stop();
  }
  offPLLs=0;
 }

 /* ---- 2. Warm preserve: PLL1 arrives already running -> query hits IOQcomDispCC, ZERO writes ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealDispCC cc;cc.start();
  {
   Harness h;
   h.begin();
   for(unsigned j=0;j<4000&&!h.m->coreReady()&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->coreReady());
   assert(h.m->fCoreInheritedPLL==3u);
   assert(cc.disp->registerWrites()==5u&&pll1TraceWrites()==0u&&h.m->fCorePllDirectWrites[1]==0u); /* 1 GDSC + 0 PLL1 + 2 AHB RCG + 2 MDP RCG */
   assert(logged("SWEET MDSS CORE: pll-handoff pll=1 owner=IOQcomDispCC inherited=1 steps=0 direct-writes=0 owner-writes=1 mode=0x80000005"));
   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive);
   checkLogBudget();
   cc.stop();
  }
 }

 /* ---- 3. Single-writer door exclusion & rogue withdrawal refusal ---- */
 {
  messages.clear();
  RealDispCC cc;cc.start();
  SweetDispPllDoor rogue={"RoguePll",(void*)0x1,
   [](void*,uint32_t,SweetDispPllQuery*)->IOReturn{return kIOReturnSuccess;},
   [](void*,uint32_t,uint32_t,uint32_t,SweetDispPllOp*)->IOReturn{return kIOReturnSuccess;},
   nullptr};
  assert(!sweet_disp_pll_door_publish(&rogue));
  assert(logged("phase=pll-handoff result="+std::to_string(kIOReturnExclusiveAccess)+" detail=door-taken owner=IOQcomDispCC"));
  sweet_disp_pll_door_withdraw(&rogue);
  assert(sweet_disp_pll_door()!=nullptr&&strcmp(sweet_disp_pll_door()->name,"IOQcomDispCC")==0);
  cc.stop();
  assert(sweet_disp_pll_door()==nullptr);
 }

 /* ---- 4. Owner absent before preflight & withdrawn mid-flight: ZERO direct MDSS fallback writes ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  assert(sweet_disp_pll_door()==nullptr);
  {
   Harness h;
   trace.clear();
   /* Preflight must fail cleanly when IOQcomDispCC is absent, with zero writes */
   assert(h.m->beginScanout(h.pool,h.channel)!=0&&pll1TraceWrites()==0&&!writes());
  }
  /* Withdrawn right before CorePLLConfig -> zero PLL1 writes, zero fallback */
  RealDispCC cc;cc.start();
  {
   Harness h;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1038]=0;
   h.begin();
   untilCore(h,CorePLLConfig);
   assert(h.m->fCorePLL==1u);
   cc.disp->withdrawPllHandoff();
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(pll1TraceWrites()==0u&&h.m->fCorePllDirectWrites[1]==0u);
   assert(logged("SWEET MDSS CORE: pll-handoff pll=1 result="+std::to_string(kIOReturnNotReady)+" stage=handoff detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
   assert(!sourceWritten());
   cc.stop();
  }
  /* Withdrawn during CorePLLLock -> fails CoreFault with zero Out/Global writes */
  RealDispCC cc2;cc2.start();
  {
   Harness h;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1038]=0;
   physicalLock=false;
   h.begin();
   untilCore(h,CorePLLLock);
   assert(h.m->fCorePLL==1u&&cc2.disp->registerWrites()==14u); /* 1 GDSC + 13 PLL1 */
   cc2.disp->withdrawPllHandoff();
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&pll1TraceWrites()==13u&&h.m->fCorePllDirectWrites[1]==0u);
   physicalLock=true;
   cc2.stop();
  }
  offPLLs=0;
 }

 /* ---- 5. Lock timeout & direct IOQcomDispCC refusals (never retunes live/FSM PLL) ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealDispCC cc;cc.start();
  SweetDispPllOp op={};
  SweetDispPllQuery q={};
  /* Unpublished PLL0 is refused with zero stores */
  /* C6-10: PLL0 is read-only queryable (admissible=false), while stepHandoffPll(0)
   * stays refused with zero stores; out-of-range PLL2 is refused by both. */
  assert(cc.disp->queryHandoffPll(0,&q)==kIOReturnSuccess&&q.readable&&!q.admissible);
  assert(cc.disp->queryHandoffPll(2,&q)==kIOReturnNotFound&&strcmp(q.detail,"pll-not-owned")==0);
  assert(cc.disp->stepHandoffPll(0,kSweetDispPllStepConfig,0,&op)==kIOReturnNotFound&&op.stores==0&&cc.disp->registerWrites()==0);
  /* Invalid cursor / step refused with zero stores */
  assert(cc.disp->stepHandoffPll(1,kSweetDispPllStepConfig,12,&op)==kIOReturnBadArgument&&op.stores==0);
  assert(cc.disp->stepHandoffPll(1,99,0,&op)==kIOReturnBadArgument&&op.stores==0);
  /* Live running PLL1 is refused on config cursor=0 with zero stores (never retunes!) */
  regs[bases[1]+0x1000]=0x80000005u;regs[bases[1]+0x1038]=1u;
  assert(cc.disp->stepHandoffPll(1,kSweetDispPllStepConfig,0,&op)==kIOReturnBusy&&strcmp(op.detail,"already-running")==0&&op.stores==0);
  /* FSM-controlled PLL1 is refused with zero stores */
  regs[bases[1]+0x1000]=(1u<<20);regs[bases[1]+0x1038]=0u;
  assert(cc.disp->stepHandoffPll(1,kSweetDispPllStepConfig,0,&op)==kIOReturnBusy&&strcmp(op.detail,"fsm-controlled")==0&&op.stores==0);
  /* Partial live state refused with zero stores */
  regs[bases[1]+0x1000]=1u;regs[bases[1]+0x1038]=0u;
  assert(cc.disp->stepHandoffPll(1,kSweetDispPllStepConfig,0,&op)==kIOReturnBusy&&strcmp(op.detail,"partial-state")==0&&op.stores==0);
  /* Out/Global refused while not locked with zero stores */
  regs[bases[1]+0x1000]=4u;regs[bases[1]+0x1038]=1u;
  assert(cc.disp->stepHandoffPll(1,kSweetDispPllStepOut,0,&op)==kIOReturnNotReady&&strcmp(op.detail,"not-locked")==0&&op.stores==0);
  assert(cc.disp->stepHandoffPll(1,kSweetDispPllStepGlobal,0,&op)==kIOReturnNotReady&&strcmp(op.detail,"not-locked")==0&&op.stores==0);
  /* Unmapped window refused with zero stores */
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->queryHandoffPll(1,&q)==kIOReturnNotReady&&strcmp(q.detail,"window-absent")==0);
  assert(cc.disp->stepHandoffPll(1,kSweetDispPllStepConfig,0,&op)==kIOReturnNotReady&&strcmp(op.detail,"window-absent")==0&&op.stores==0);
  cc.disp->fWindow.base=savedBase;
  assert(cc.disp->registerWrites()==0u);
  /* Lock timeout after 12 config + 1 run = 13 stores leaves Out/Global untouched */
  {
   Harness h;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1038]=0;
   physicalLock=false;
   h.begin();
   for(unsigned j=0;j<4000&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(cc.disp->registerWrites()==14u&&pll1TraceWrites()==13u&&h.m->fCorePllDirectWrites[1]==0u);
   assert(!(regs[bases[1]+0x1000]&1u));
   assert(!sourceWritten());
   physicalLock=true;
   checkLogBudget();
   cc.stop();
  }
  offPLLs=0;
 }

 printf("PASS: actual C6-08 single-writer disp_cc_pll1 (0x1000) handoff; real IOQcomDispCC + "
        "SweetDispPllDoor + SweetMDSSCore end-to-end 15-store cold start + C6-03 16th store "
        "branch=7 -> SweetScanoutActive with zero direct MDSS writes, zero v1 TEST_CTL_HI writes, "
        "warm preserve zero-write query, single-writer exclusion, owner-absent/mid-flight-withdraw "
        "zero-fallback refusal, live/FSM/partial/not-locked/unmapped refusals, lock timeout, "
        "and <=254B log budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c608-handoff-') as temp:
    cpp = Path(temp) / 'test.cpp'
    binary = Path(temp) / 'test'
    cpp.write_text(
        prelude + actual['DSI_MEMORY_FIXTURE'] + actual['pool_fixture'] +
        actual['header'] + actual['source'] + helpers +
        clock_header + disp_header + clock_source + disp_source + tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-c608-kept.cpp').write_text(cpp.read_text())
    subprocess.run(
        [os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)],
        check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
