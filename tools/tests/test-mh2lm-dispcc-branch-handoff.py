#!/usr/bin/env python3
"""C6-03 end-to-end single-writer handoff test: real IOQcomClockProvider +
real IOQcomDispCC + real SweetDispBranchDoor + real SweetMDSS (SweetMDSSClock.inc).

No fixture door is substituted here: IOQcomDispCC::start() publishes the real
SweetDispBranchDoor and SweetMDSS executes branch=7 (0x4004,
disp_cc_mdss_non_gdsc_ahb_clk) solely through IOQcomDispCC::writeRegister().

Usage: test-mh2lm-dispcc-branch-handoff.py EXTRACTED_XNU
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
clock_inc = (arm / 'SweetMDSSClock.inc').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
disp_h = (arm / 'IOQcomDispCC.h').read_text()
door_h = (arm / 'SweetDispBranchDoor.h').read_text()
door_cpp = (arm / 'SweetDispBranchDoor.cpp').read_text()

# SweetMDSSClock.inc must route all 10 display branches (0..9) exclusively through
# SweetDispBranchDoor and must have ZERO direct dp_wr(dp_dispcc,b.cbcr,want) paths!
assert 'if (sweet_disp_branch_is_handoff(i))' in clock_inc
assert 'sweet_disp_branch_door_vote(i,!fClockReleasing,&op)' in clock_inc
assert clock_inc.count('dp_wr(dp_dispcc,b.cbcr,want);') == 0
assert 'dp_wr(dp_dispcc,0x4004' not in clock_inc
branch7_if_idx = clock_inc.index('if (sweet_disp_branch_is_handoff(i))')
branch7_else_idx = clock_inc.index('} else {', branch7_if_idx)
assert 'dp_wr(' not in clock_inc[branch7_if_idx:branch7_else_idx]

# IOQcomDispCC.cpp keeps exactly one volatile device store statement inside writeRegister().
assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'kIOQcomDispNonGdscAhb=5,' in disp_h
assert 'kSweetDispBranchNonGdscAhbOffset = 0x4004u' in door_h
assert 'sweet_disp_branch_door_publish' in door_cpp

# ---- Build combined end-to-end harness: real MDSS + real IOQcomClock + real IOQcomDispCC ----
here = Path(__file__).resolve().parent
core_script = here / 'test-mh2lm-display-core.py'
core_ns = {'__file__': str(core_script), '__name__': 'c603_core_fixture'}
exec(compile(core_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(core_script), 'exec'), core_ns)

# Reuse clock provider OS/thread_call/dispccNub extensions on top of core_ns['prelude'].
clock_prov_script = here / 'test-mh2lm-clock-provider.py'
prov_text = clock_prov_script.read_text()

prelude = core_ns['prelude']
actual = core_ns['actual']
helpers = core_ns['helpers']

# Add the minimal symbols IOQcomClock / IOQcomDispCC expect beyond display-core's prelude.
prelude = prelude.replace(
    'static unsigned badMap=99',
    'static bool dispccNub=false;\nstatic size_t dispccLength=0x20000;\nstatic unsigned badMap=99',
    1)
prelude = prelude.replace(
    'void setProperty(const char*,OSObject*){}',
    'void setProperty(const char*k,OSObject*o){if(!o)return;o->retain();'
    'if(properties.count(k))properties[k]->release();properties[k]=o;}',
    1)
assert 'properties[k]=o;' in prelude
prelude = prelude.replace(
    'struct IOService : OSObject {',
    'struct IOService : OSObject {\n'
    ' std::string serviceName;\n'
    ' const char *getName() const { return serviceName.empty()?nullptr:serviceName.c_str(); }\n'
    ' void setName(const char *s) { serviceName=s?s:""; }\n',
    1)
assert 'serviceName' in prelude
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

# Patch mapDeviceMemoryWithIndex in prelude so dispccNub maps 0x0af00000 length dispccLength.
prelude = prelude.replace(
    'if(rpmhNub){assert(i<4);',
    'if(dispccNub){assert(i==0);m->customPA=0x0af00000;m->customSize=dispccLength;}\n'
    'if(rpmhNub){assert(i<4);',
    1)
assert 'dispccNub' in prelude

# Disable the fixture doors in Harness so ONLY real IOQcomDispCC owns the doors!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-03 test uses real IOQcomDispCC, never a fixture door */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-03 test uses real IOQcomDispCC for PLL1 too */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-03 test uses real IOQcomDispCC for AHB RCG too */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-03 test uses real IOQcomDispCC for GDSC too */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-03 test uses real IOQcomClockProvider */')
assert 'C6-03 test uses real IOQcomDispCC' in helpers
assert 'C6-03 test uses real IOQcomDispCC for PLL1 too' in helpers
assert 'C6-03 test uses real IOQcomDispCC for AHB RCG too' in helpers
assert 'C6-03 test uses real IOQcomDispCC for GDSC too' in helpers

clock_header = re.sub(r'^#include.*\n', '', (arm / 'IOQcomClock.h').read_text(), flags=re.M)
clock_header = clock_header.replace('class IOQcomClockHandle : public OSObject {',
                                    'struct IOQcomClockHandle : public OSObject {')
clock_header = clock_header.replace('class IOQcomClockDomainHandle : public OSObject {',
                                    'struct IOQcomClockDomainHandle : public OSObject {')
clock_header = clock_header.replace('class IOQcomClockPllHandle : public OSObject {',
                                    'struct IOQcomClockPllHandle : public OSObject {')
clock_header = clock_header.replace('class IOQcomClockProvider : public IOService {',
                                    'struct IOQcomClockProvider : public IOService {')
clock_source = re.sub(r'^#include.*\n', '', (arm / 'IOQcomClock.cpp').read_text(), flags=re.M)
clock_source = '#undef super\n' + clock_source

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
assert 'readReg((uintptr_t)base,offset)' in disp_source
assert 'writeReg((uintptr_t)base,offset,value)' in disp_source
assert '*(volatile uint32_t *)' not in disp_source
disp_source = '#undef super\n' + disp_source

tests = r'''
static bool logged(const std::string&needle){
 for(auto&m:messages)if(m.find(needle)!=std::string::npos)return true;
 return false;
}
static unsigned counted(const std::string&needle){
 unsigned n=0;for(auto&m:messages)if(m.find(needle)!=std::string::npos)++n;
 return n;
}
static unsigned branch7TraceWrites(){
 unsigned n=0;for(auto&o:trace)if(o.write&&o.addr==bases[1]+0x4004)++n;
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
  /* Door must be withdrawn by stop() itself before unmap/release, not deferred to free(). */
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

static void externalClocks(bool enable=true,bool halt=true,bool foreign=true){
 const unsigned leaves[]={0x4004,0x400c,0x4008};
 for(unsigned j=0;j<3;++j){auto&v=regs[bases[1]+leaves[j]];
  if(v&1u){if(enable)v&=~0x80000000u;}
  else if(j==0&&foreign)v&=~0x80000000u;
  else if(halt)v|=0x80000000u;
 }
}
static void clockTick(Harness&h,unsigned us=100,bool enable=true,bool halt=true,bool foreign=true){
 fakeTicks+=uint64_t(us)*1000;SweetMDSS::clockTimerAction(h.m,h.m->fClockTimer);
 externalClocks(enable,halt,foreign);
}
static void stepRSC(Harness&h,bool enable=true,bool halt=true,bool foreign=true){
 h.step();externalClocks(enable,halt,foreign);
}
static SweetClockLease clockStatus(Harness&h,uint64_t token){
 SweetClockLease s{};assert(h.m->localClockStatus(token,&s)==0);return s;
}
static void configReady(Harness&h){
 h.begin();h.until(SweetMDSS::ManagedCore);
 for(unsigned j=0;j<4000&&!h.m->coreReady();++j)h.step();
 assert(h.m->coreReady());
 for(unsigned j=0;j<4000&&h.m->fNoCPhase!=NClock;++j)h.step();
 assert(h.m->fNoCPhase==NClock&&h.m->fNoCRegisterToken);
}
static void untilWrite(Harness&h,unsigned leaf,bool enable=false,bool foreign=true){
 for(unsigned j=0;j<4000&&!(h.m->fClockWaiting&&h.m->fClockCursor==leaf);++j)stepRSC(h,enable,false,foreign);
 assert(h.m->fClockWaiting&&h.m->fClockCursor==leaf);
}
static void checkLogBudget(){
 for(auto&m:messages){
  if(m.find("SWEET CLOCK:")!=std::string::npos||m.find("SWEET MDSS CLOCK:")!=std::string::npos){
   assert(m.size()+7<=254);
  }
 }
}

int main(){
 const bool dump=getenv("MH2LM_C603_DUMP")&&strcmp(getenv("MH2LM_C603_DUMP"),"1")==0;

 /* ---- 1. Natural 0179 boot path: branch=7 (0x4004) owned solely by real IOQcomDispCC ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  assert(cc.disp->registerWrites()==0);
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x5 owner=dispcc phase=branch-handoff result=0 branch=7 cbcr=0x4004 mode=voted writes=0"));
  assert(logged("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=0 controller=cc2:0x0 clocks=2 writes=0"));
  assert(sweet_disp_branch_door()!=nullptr);
  assert(strcmp(sweet_disp_branch_door()->name,"IOQcomDispCC")==0);
  /* 0179 real-device shape: branch=7 starts cbcr=0 with zero-readback, siblings 8/9 already ON */
  Harness h;
  regs[bases[1]+0x4004]=0;
  regs[bases[1]+0x400c]=1;
  regs[bases[1]+0x4008]=1;
  dropClockWrite=bases[1]+0x4004;
  configReady(h);
  /* GDSC hold (1) + AHB RCG (2) + MDP RCG (2) = 5 writes during core bring-up; branch=7 has 0 writes so far. */
  assert(cc.disp->registerWrites()==5&&branch7TraceWrites()==0&&h.m->fClockDirectWrites[7]==0);
  for(unsigned j=0;j<4000&&h.m->fNoCPhase!=NData&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)stepRSC(h);
  assert(h.m->fNoCPhase==NData);
  assert(cc.disp->registerWrites()==6);
  assert(branch7TraceWrites()==1);
  assert(h.m->fClockDirectWrites[7]==0);
  assert(h.m->fClockOwnedMask==0x80u&&h.m->fClockIssuedMask==0x80u);
  auto q=clockStatus(h,h.m->fNoCClockToken);
  assert(q.state==SweetClockHeld&&q.mask==0x381u&&!q.uncertain&&q.result==0);
  h.finish();
  assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS phase=branch-write result=0 branch=7 cbcr=0x4004 enable=1 before=0 want=0x1 immediate=0 stores=1 writes=6"));
  assert(logged("SWEET MDSS CLOCK: branch-handoff branch=7 owner=IOQcomDispCC enable=1 before=0 want=0x1 immediate=0 direct-writes=0 owner-writes=6"));
  assert(logged("SWEET MDSS CLOCK: voted branch=7 enable=1; awaiting CLK_OFF clear after issued request"));
  assert(logged("SWEET MDSS CLOCK: voted halt complete branch=7 cbcr=0 request-issued=1; enable readback diagnostic only"));
  checkLogBudget();
  if(dump){
   for(auto&m:messages){
    if(m.find("phase=branch-handoff")!=std::string::npos||
       m.find("phase=branch-write")!=std::string::npos||
       m.find("SWEET MDSS CLOCK: branch-handoff")!=std::string::npos){
     fprintf(stderr,"%s",m.c_str());
    }
   }
  }
  dropClockWrite=0;
  cc.stop();
  assert(sweet_disp_branch_door()==nullptr);
 }

 /* ---- 2. Unrelated CBCR bits preserved, shared refs, last-user release + 10us settle ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  Harness h;
  regs[bases[1]+0x4004]=0x2000u;
  regs[bases[1]+0x400c]=0x80004000u;
  regs[bases[1]+0x4008]=0x80008000u;
  configReady(h);
  for(unsigned j=0;j<4000&&h.m->fNoCPhase!=NData&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)stepRSC(h);
  assert(h.m->fNoCPhase==NData);
  assert(regs[bases[1]+0x4004]==0x2001u);
  /* C6-03c: branch=7, branch=8 (0x400c), and branch=9 (0x4008) all route through IOQcomDispCC! */
  assert(cc.disp->registerWrites()==8&&branch7TraceWrites()==1&&h.m->fClockDirectWrites[7]==0);
  /* Second consumer shares ref: zero extra writes */
  auto tok=h.m->fNoCClockToken;h.m->fNoCPhase=NIdle;
  uint64_t extra=0;assert(h.m->retainLocalClocks(SweetClockRSC,&extra)==0);
  while(h.m->clockBusy())clockTick(h);
  assert(clockStatus(h,extra).state==SweetClockHeld&&h.m->fClockReferences[7]==2);
  assert(cc.disp->registerWrites()==8&&h.m->fClockDirectWrites[7]==0);
  assert(h.m->releaseLocalClocks(extra)==0);
  while(h.m->clockBusy())clockTick(h);
  assert(h.m->fClockReferences[7]==1&&cc.disp->registerWrites()==8&&h.m->fClockDirectWrites[7]==0);
  /* Final release routes through IOQcomDispCC (branch=9 write 9, branch=8 write 10, branch=7 write 11),
   * clears bit 0 preserving 0x2000, honors 10us settle */
  h.m->fNoCPhase=NData;h.m->fNoCTarget.registerPeak=0;h.m->fNoCCursor=h.m->fNoCCount;
  assert(h.m->releaseLocalClocks(tok)==0);
  while(!(h.m->fClockCursor==7&&h.m->fClockWaiting))clockTick(h);
  assert(regs[bases[1]+0x4004]==0x2000u);
  assert(cc.disp->registerWrites()==11&&branch7TraceWrites()==2&&h.m->fClockDirectWrites[7]==0);
  assert(logged("phase=branch-write result=0 branch=7 cbcr=0x4004 enable=0 before=0x2001 want=0x2000 immediate=0x2000 stores=1 writes=11"));
  assert(logged("SWEET MDSS CLOCK: branch-handoff branch=7 owner=IOQcomDispCC enable=0 before=0x2001 want=0x2000 immediate=0x2000 direct-writes=0 owner-writes=11"));
  clockTick(h,0);auto settleAt=h.m->fClockVoteSettleAt;assert(settleAt>fakeTicks);
  clockTick(h,9);assert(h.m->fClockWaiting);
  clockTick(h,1);assert(!h.m->fClockWaiting);
  while(h.m->clockBusy())clockTick(h);
  assert(clockStatus(h,tok).state==SweetClockReleased&&!(h.m->fClockOwnedMask&0x80u));
  assert(h.m->fClockDirectWrites[7]==0);
  checkLogBudget();
  cc.stop();
 }

 /* ---- 3. Single-writer door exclusion & rogue withdrawal refusal ---- */
 {
  messages.clear();
  RealDispCC cc;cc.start();
  SweetDispBranchDoor rogue={"RogueOwner",(void*)0x1,[](void*,uint32_t,bool,SweetDispBranchOp*)->IOReturn{return kIOReturnSuccess;},nullptr};
  assert(!sweet_disp_branch_door_publish(&rogue));
  assert(logged("phase=branch-handoff result="+std::to_string(kIOReturnExclusiveAccess)+" detail=door-taken owner=IOQcomDispCC"));
  /* Rogue withdraw cannot retire IOQcomDispCC's door */
  sweet_disp_branch_door_withdraw(&rogue);
  assert(sweet_disp_branch_door()!=nullptr&&strcmp(sweet_disp_branch_door()->name,"IOQcomDispCC")==0);
  /* Second IOQcomDispCC start fails cleanly without stealing door or leaking map */
  auto*dn2=dispCCNode();auto*d2=fixtureAlloc<IOQcomDispCC>();
  assert(!d2->start(dn2));
  dispccNub=false;
  assert(!d2->fMapped&&!d2->fRegistered&&!d2->fBranchDoorPublished);
  d2->release();dropNub(dn2);
  assert(sweet_disp_branch_door()!=nullptr&&strcmp(sweet_disp_branch_door()->name,"IOQcomDispCC")==0);
  cc.stop();
  assert(sweet_disp_branch_door()==nullptr);
 }

 /* ---- 4. Owner absent on acquire: refused with ZERO direct MDSS fallback write ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  Harness h;
  regs[bases[1]+0x4004]=0x2000u;
  regs[bases[1]+0x400c]=0x80004000u;
  regs[bases[1]+0x4008]=0x80008000u;
  configReady(h);
  /* Step until retainLocalClocks(SweetClockRSC) has admitted and queued the
   * branch=7 clock operation, then withdraw only the branch door right before
   * branch=7 executes its write (keeping coreReady/PLL1/domain doors alive). */
  for(unsigned j=0;j<200&&!h.m->fNoCClockToken;++j)stepRSC(h);
  assert(h.m->fNoCClockToken!=0u&&branch7TraceWrites()==0);
  cc.disp->withdrawBranchHandoff();
  assert(sweet_disp_branch_door()==nullptr);
  for(unsigned j=0;j<4000&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)stepRSC(h);
  assert(h.m->fManagedState==SweetMDSS::ManagedFault);
  assert(branch7TraceWrites()==0);
  assert(regs[bases[1]+0x4004]==0x2000u);
  assert(h.m->fClockDirectWrites[7]==0);
  assert(!(h.m->fClockOwnedMask&0x80u)&&!(h.m->fClockIssuedMask&0x80u));
  auto q=clockStatus(h,h.m->fNoCClockToken);
  assert(q.state==SweetClockFailed&&q.result==int(kIOReturnNotReady));
  /* After C6-10, withdrawing the branch door causes coreReady() (or branch=7 vote)
   * to fail cleanly with zero direct fallback write on branch=7. */
  assert(logged("SWEET MDSS CLOCK: branch-handoff branch=7 result="+std::to_string(kIOReturnNotReady))||
         logged("SWEET MDSS CLOCK: admit gate=core-ready"));
  SweetDispBranchOp bop={};
  assert(sweet_disp_branch_door_vote(7,true,&bop)==kIOReturnNotReady&&bop.stores==0&&strcmp(bop.detail,"owner-absent")==0);
  assert(!sourceWritten());
  checkLogBudget();
  cc.stop();
 }

 /* ---- 5. Owner withdrawn before release: zero fallback write, ownership retained ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  Harness h;
  regs[bases[1]+0x4004]=0x2000u;
  regs[bases[1]+0x400c]=1;
  regs[bases[1]+0x4008]=1;
  configReady(h);
  for(unsigned j=0;j<4000&&h.m->fNoCPhase!=NData;++j)stepRSC(h);
  assert(h.m->fNoCPhase==NData&&cc.disp->registerWrites()==6&&(h.m->fClockOwnedMask&0x80u));
  /* Withdraw branch door before release (keeping PLL1 door alive so release reaches branch=7) */
  cc.disp->withdrawBranchHandoff();
  assert(sweet_disp_branch_door()==nullptr);
  auto tok=h.m->fNoCClockToken;
  h.m->fNoCTarget.registerPeak=0;h.m->fNoCCursor=h.m->fNoCCount;
  IOReturn rrc=h.m->releaseLocalClocks(tok);
  assert(rrc==kIOReturnNotReady||rrc==kIOReturnSuccess);
  if(rrc==kIOReturnSuccess){
   for(unsigned j=0;j<200&&h.m->clockBusy();++j)clockTick(h);
   assert(!h.m->clockBusy());
   auto q=clockStatus(h,tok);
   assert(q.state==SweetClockFailed&&q.result==int(kIOReturnNotReady));
  }
  assert(branch7TraceWrites()==1); /* no release write landed */
  assert(regs[bases[1]+0x4004]==0x2001u); /* hardware untouched */
  assert(h.m->fClockDirectWrites[7]==0);
  assert(h.m->fClockOwnedMask&0x80u); /* uncertain withdrawal ownership retained */
  checkLogBudget();
  cc.stop();
 }

 /* ---- 6. Direct IOQcomDispCC refusals & post-write CLK_OFF timeout retention ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  SweetDispBranchOp op={};
  /* Unpublished out-of-range branch IDs (10, 99) are refused with zero stores */
  assert(cc.disp->voteHandoffBranch(10,true,&op)==kIOReturnNotFound);
  assert(op.stores==0&&cc.disp->registerWrites()==0&&strcmp(op.stage,"handoff")==0&&strcmp(op.detail,"branch-not-owned")==0);
  assert(cc.disp->voteHandoffBranch(99,true,&op)==kIOReturnNotFound);
  assert(op.stores==0&&cc.disp->registerWrites()==0);
  /* Unmapped window is refused with zero stores */
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->voteHandoffBranch(7,true,&op)==kIOReturnNotReady);
  assert(op.stores==0&&cc.disp->registerWrites()==0&&strcmp(op.stage,"handoff")==0&&strcmp(op.detail,"window-absent")==0);
  cc.disp->fWindow.base=savedBase;
  /* Timeout after valid handoff store preserves ownership & readback diagnostics */
  Harness h;
  regs[bases[1]+0x4004]=0x80002000u;
  regs[bases[1]+0x400c]=1;
  regs[bases[1]+0x4008]=1;
  configReady(h);
  untilWrite(h,7,false,false);
  assert(cc.disp->registerWrites()==6&&branch7TraceWrites()==1&&h.m->fClockDirectWrites[7]==0);
  assert(regs[bases[1]+0x4004]==0x80002001u);
  auto tok=h.m->fNoCClockToken;
  fakeTicks=h.m->fClockWaitDeadline;
  clockTick(h,0,false,false,false);
  auto q=clockStatus(h,tok);
  assert(q.state==SweetClockFailed&&q.result==int(kIOReturnTimeout));
  assert(h.m->fClockFault&&(h.m->fClockOwnedMask&0x80u)&&(h.m->fClockIssuedMask&0x80u));
  assert(logged("SWEET MDSS CLOCK READBACK: valid=1 branch=7 pa=0xaf04004 cbcr=0x80002001"));
  checkLogBudget();
  cc.stop();
 }

 printf("PASS: actual C6-03 single-writer branch=7 (0x4004) handoff; real IOQcomDispCC + "
        "SweetDispBranchDoor + SweetMDSS end-to-end acquire/release, zero direct MDSS writes, "
        "0179 zero-readback voted halt completion, preserved unrelated CBCR bits, shared refs, "
        "10us settle, single-writer exclusion, owner-absent zero-fallback refusal on both "
        "acquire and release with retained ownership, unpublished/unmapped refusals, timeout "
        "readback retention, and <=254B log budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c603-handoff-') as temp:
    cpp = Path(temp) / 'test.cpp'
    binary = Path(temp) / 'test'
    cpp.write_text(
        prelude + actual['DSI_MEMORY_FIXTURE'] + actual['pool_fixture'] +
        actual['header'] + actual['source'] + helpers +
        clock_header + disp_header + clock_source + disp_source + tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-c603-kept.cpp').write_text(cpp.read_text())
    subprocess.run(
        [os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)],
        check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
