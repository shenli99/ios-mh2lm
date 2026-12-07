#!/usr/bin/env python3
"""C6-03c end-to-end single-writer handoff test for the final 2 display RSC
branches (branch=8 0x400c disp_cc_mdss_rscc_ahb_clk, branch=9 0x4008
disp_cc_mdss_rscc_vsync_clk, mask=0x300), completing 10/10 display branch
single-writer ownership in IOQcomDispCC with ZERO direct CBCR dp_wr left in
SweetMDSS.

Usage: test-mh2lm-dispcc-rsc-branch-handoff.py EXTRACTED_XNU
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
core_inc = (arm / 'SweetMDSSCore.inc').read_text()
link_inc = (arm / 'SweetMDSSLink.inc').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
disp_h = (arm / 'IOQcomDispCC.h').read_text()
door_h = (arm / 'SweetDispBranchDoor.h').read_text()

for sym in (
    'kSweetDispBranchRsccAhb', '= 8u',
    'kSweetDispBranchRsccVsync', '= 9u',
    'kSweetDispBranchRscMask', '= 0x300u',
    'kSweetDispBranchRscCount', '= 2u',
    'kSweetDispBranchAllMask', '= 0x3ffu',
    'kSweetDispBranchAllCount', '= 10u',
    '0x400cu', '0x4008u',
    'return branch <= kSweetDispBranchRsccVsync;',
):
    assert sym in door_h, f'missing {sym} in SweetDispBranchDoor.h'

for sym in ('kIOQcomDispRsccAhb=13', 'kIOQcomDispRsccVsync=14'):
    assert sym in disp_h, f'missing {sym} in IOQcomDispCC.h'

# ZERO direct CBCR dp_wr left anywhere in SweetMDSSClock.inc / Core / Link!
assert 'dp_wr(dp_dispcc,b.cbcr' not in clock_inc
assert 'dp_wr(dp_dispcc,0x400c' not in clock_inc
assert 'dp_wr(dp_dispcc,0x4008' not in clock_inc
assert 'dp_wr(dp_dispcc,0x4004' not in clock_inc
assert 'dp_wr(dp_dispcc,0x400c' not in core_inc
assert 'dp_wr(dp_dispcc,0x4008' not in core_inc
assert 'dp_wr(dp_dispcc,0x400c' not in link_inc
assert 'dp_wr(dp_dispcc,0x4008' not in link_inc

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'phase=rsc-branch-handoff' in disp_cpp
assert 'rsc-branch-write' in disp_cpp

# ---- Build combined end-to-end harness on top of test-mh2lm-display-core.py ----
here = Path(__file__).resolve().parent
core_script = here / 'test-mh2lm-display-core.py'
core_ns = {'__file__': str(core_script), '__name__': 'c603c_core_fixture'}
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
    'if(b==bases[1]&&o==0x3000)',
    'if(b==bases[1]&&o==0x22c0){trace.push_back({true,b+o,v});regs[b+o]=v;'
    'regs[bases[1]+0x22bc]|=0x10u;return;}\n'
    ' if(b==bases[1]&&(o==0x400c||o==0x4008)){trace.push_back({true,b+o,v});'
    'regs[b+o]=(v&1u)?(v&~0x80000000u):(v|0x80000000u);return;}\n'
    ' if(b==bases[1]&&o==0x3000)',
    1)
prelude = prelude.replace(
    'if(rpmhNub){assert(i<4);',
    'if(dispccNub){assert(i==0);m->customPA=0x0af00000;m->customSize=dispccLength;}\n'
    'if(rpmhNub){assert(i<4);',
    1)

# Disable ALL FIVE fixture doors so ONLY real IOQcomClockProvider + real IOQcomDispCC run!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-03c test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-03c test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-03c test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-03c test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-03c test uses real IOQcomClockProvider */')
assert helpers.count('C6-03c test uses real IOQcomDispCC') == 4
assert helpers.count('C6-03c test uses real IOQcomClockProvider') == 1
helpers = helpers.replace(
    'assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());',
    'assert(!rawBlocks&&subscriptions.empty());')

clock_header = re.sub(r'^#include.*\n', '', (arm / 'IOQcomClock.h').read_text(), flags=re.M)
for cls in ('IOQcomClockHandle : public OSObject',
            'IOQcomClockDomainHandle : public OSObject',
            'IOQcomClockPllHandle : public OSObject',
            'IOQcomClockProvider : public IOService'):
    clock_header = clock_header.replace('class ' + cls + ' {', 'struct ' + cls + ' {')
clock_header = re.sub(r'^\s*(private|protected):\s*$', 'public:', clock_header, flags=re.M)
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
static size_t logPos(const std::string&needle){
 for(size_t i=0;i<messages.size();++i)if(messages[i].find(needle)!=std::string::npos)return i;
 return std::string::npos;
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
  disp->stop(dn);disp->release();dropNub(dn);
  prov->stop(pn);prov->release();dropNub(pn);
  disp=nullptr;dn=nullptr;prov=nullptr;pn=nullptr;started=false;
  assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());
 }
 ~RealDispCC(){stop();}
};
static void checkLogBudget(){
 for(auto&m:messages){
  if(m.find("SWEET CLOCK:")!=std::string::npos||
     m.find("SWEET MDSS CLOCK:")!=std::string::npos){
   assert(m.size()+7<=254);
  }
 }
}

int main(){
 const bool dump=getenv("MH2LM_C603C_DUMP")&&strcmp(getenv("MH2LM_C603C_DUMP"),"1")==0;

 /* ---- 1. Publication order + ownsHandoffClock(13,14) + MH2LM_C603C_DUMP ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  assert(cc.disp->registerWrites()==0u);
  assert(cc.disp->ownsHandoffClock(kIOQcomDispRsccAhb));
  assert(cc.disp->ownsHandoffClock(kIOQcomDispRsccVsync));
  assert(cc.disp->ownsHandoffClock(kIOQcomDispNonGdscAhb)); /* all 10 display branches owned (C6-03/03b/03c/06) */
  assert(!cc.disp->ownsHandoffClock(0u));
  assert(cc.disp->ownsHandoffClock(2u)); /* C6-10: MDP RCG owned for core coordination */
  assert(!cc.disp->ownsHandoffClock(15u));
  assert(!cc.disp->ownsHandoffClock(99u));

  size_t p7=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x5 owner=dispcc phase=branch-handoff result=0 branch=7 cbcr=0x4004 mode=voted writes=0");
  size_t pDsi=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x7 owner=dispcc phase=dsi-branch-handoff result=0 mask=0x7f branches=7 mode=halt writes=0");
  size_t pRsc=logPos("SWEET CLOCK: planID=C6 resource=cc2:0xd owner=dispcc phase=rsc-branch-handoff result=0 mask=0x300 branches=2 mode=halt writes=0");
  size_t pReg=logPos("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=0 controller=cc2:0x0 clocks=2 writes=0");
  assert(p7!=std::string::npos&&p7<pDsi&&pDsi<pRsc&&pRsc<pReg);
  if(dump){
   for(auto&m:messages){
    if(m.find("phase=rsc-branch-handoff")!=std::string::npos)
     fputs(m.c_str(),stderr);
   }
  }
  checkLogBudget();
  cc.stop();
 }

 /* ---- 2. Cold enable=1 & last-user disable=0 on branch=8 (0x400c) and branch=9 (0x4008)
  *         through real SweetMDSS NoC/RSC path -> SweetDispBranchDoor -> IOQcomDispCC ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  {
   Harness h;
   /* Start with branch 7, 8, 9 off (with non-bit0 diagnostic bits preserved!). */
   regs[bases[1]+0x4004]=0x80002000u;
   regs[bases[1]+0x400c]=0x80004000u;
   regs[bases[1]+0x4008]=0x80006000u;
   h.begin();h.until(SweetMDSS::ManagedCore);
   for(unsigned j=0;j<4000&&!h.m->coreReady();++j)h.step();
   assert(h.m->coreReady());
   for(unsigned j=0;j<4000&&h.m->fNoCPhase!=NClock;++j)h.step();
   assert(h.m->fNoCPhase==NClock&&h.m->fNoCRegisterToken);
   uint64_t writesBefore=cc.disp->registerWrites();

   for(unsigned j=0;j<4000&&h.m->fNoCPhase!=NData&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j){
    h.step();
    for(uint32_t off:{0x4004u,0x400cu,0x4008u})
     if(regs[bases[1]+off]&1u) regs[bases[1]+off]&=~0x80000000u;
   }
   assert(h.m->fNoCPhase==NData);
   assert((h.m->fClockOwnedMask&0x380u)==0x380u);
   /* All 3 writes (branch=7, branch=8, branch=9) went exclusively through IOQcomDispCC! */
   assert(cc.disp->registerWrites()==writesBefore+3u);
   for(unsigned i=0;i<SweetClockCount;++i)assert(h.m->fClockDirectWrites[i]==0u);
   /* Unrelated CBCR bits preserved! */
   assert(regs[bases[1]+0x400c]==0x4001u);
   assert(regs[bases[1]+0x4008]==0x6001u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0xd consumer=SweetMDSS phase=rsc-branch-write result=0 branch=8 cbcr=0x400c enable=1 before=0x80004000 want=0x80004001 immediate=0x80004001 stores=1 writes="+std::to_string(writesBefore+2u)));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0xe consumer=SweetMDSS phase=rsc-branch-write result=0 branch=9 cbcr=0x4008 enable=1 before=0x80006000 want=0x80006001 immediate=0x80006001 stores=1 writes="+std::to_string(writesBefore+3u)));

   /* Last-user release disables branch=9, 8, 7 exclusively through IOQcomDispCC! */
   uint64_t rscTok=h.m->fNoCClockToken;
   h.m->fNoCPhase=NData;h.m->fNoCTarget.registerPeak=0;h.m->fNoCCursor=h.m->fNoCCount;
   assert(h.m->releaseLocalClocks(rscTok)==kIOReturnSuccess);
   SweetClockLease st{};
   for(unsigned n=0;n<64;++n){
    if(h.m->localClockStatus(rscTok,&st)==kIOReturnSuccess&&st.state==SweetClockReleased)break;
    fakeTicks+=5000;
    { std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate); SweetMDSS::clockTimerAction(h.m,h.m->fClockTimer); }
    for(uint32_t off:{0x4004u,0x400cu,0x4008u})
     if(!(regs[bases[1]+off]&1u)) regs[bases[1]+off]|=0x80000000u;
   }
   assert(st.state==SweetClockReleased);
   assert(cc.disp->registerWrites()==writesBefore+6u);
   for(unsigned i=0;i<SweetClockCount;++i)assert(h.m->fClockDirectWrites[i]==0u);
   assert(regs[bases[1]+0x400c]==0x80004000u);
   assert(regs[bases[1]+0x4008]==0x80006000u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0xe consumer=SweetMDSS phase=rsc-branch-write result=0 branch=9 cbcr=0x4008 enable=0 before=0x6001 want=0x6000 immediate=0x6000 stores=1 writes="+std::to_string(writesBefore+4u)));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0xd consumer=SweetMDSS phase=rsc-branch-write result=0 branch=8 cbcr=0x400c enable=0 before=0x4001 want=0x4000 immediate=0x4000 stores=1 writes="+std::to_string(writesBefore+5u)));
   checkLogBudget();
  }
  cc.stop();
 }

 /* ---- 3. Zero-fallback refusal when IOQcomDispCC branch door is withdrawn ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  {
   Harness h;
   regs[bases[1]+0x4004]=0x1u; /* branch 7 already on */
   regs[bases[1]+0x400c]=0x80004000u; /* branch 8 needs write */
   regs[bases[1]+0x4008]=0x1u;
   h.begin();h.until(SweetMDSS::ManagedCore);
   for(unsigned j=0;j<4000&&!h.m->coreReady();++j)h.step();
   assert(h.m->coreReady());
   for(unsigned j=0;j<4000&&h.m->fNoCPhase!=NClock;++j)h.step();
   assert(h.m->fNoCPhase==NClock);
   /* Withdraw branch door right before branch 8 write! */
   cc.disp->withdrawBranchHandoff();
   assert(sweet_disp_branch_door()==nullptr);

   for(unsigned n=0;n<64&&h.m->fManagedState!=SweetMDSS::ManagedFault;++n)h.step();
   assert(h.m->fClockFault||h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(regs[bases[1]+0x400c]==0x80004000u); /* untouched! */
   assert(h.m->fClockDirectWrites[8]==0u&&!(h.m->fClockOwnedMask&(1u<<8)));
   assert(logged("SWEET MDSS CLOCK: branch-handoff branch=8 result=")||
          logged("SWEET MDSS CLOCK: admit gate=core-ready"));
  }
  cc.stop();
 }

 /* ---- 4. Out-of-range branch IDs (10, 99) & unmapped window refusals ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  SweetDispBranchOp op={};
  for(uint32_t bad:{10u,11u,99u}){
   assert(cc.disp->voteHandoffBranch(bad,true,&op)==kIOReturnNotFound);
   assert(op.stores==0u&&cc.disp->registerWrites()==0u&&
          strcmp(op.stage,"handoff")==0&&strcmp(op.detail,"branch-not-owned")==0);
  }
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->voteHandoffBranch(kSweetDispBranchRsccAhb,true,&op)==kIOReturnNotReady);
  assert(op.stores==0u&&cc.disp->registerWrites()==0u&&strcmp(op.detail,"window-absent")==0);
  assert(logged("phase=rsc-branch-write result="+std::to_string(kIOReturnNotReady)+" stage=handoff detail=window-absent branch=8 writes=0"));
  cc.disp->fWindow.base=savedBase;
  cc.stop();
 }

 puts("PASS: C6-03c end-to-end RSC branch (8=0x400c, 9=0x4008) single-writer handoff; 10/10 display branches owned by IOQcomDispCC, ZERO direct CBCR dp_wr in SweetMDSS, non-bit0 preservation, enable/disable round-trip, zero-fallback refusal, and out-of-range/window-absent checks");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c603c-') as temp:
    cpp = Path(temp) / 'test.cpp'
    cpp.write_text(
        prelude + '\n' +
        actual['DSI_MEMORY_FIXTURE'] + '\n' +
        actual['pool_fixture'] + '\n' +
        actual['header'] + '\n' +
        actual['source'] + '\n' +
        clock_header + '\n' +
        disp_header + '\n' +
        clock_source + '\n' +
        disp_source + '\n' +
        helpers + '\n' +
        tests)
    binary = Path(temp) / 'test'
    subprocess.run([
        os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
        str(cpp), '-o', str(binary)
    ], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
