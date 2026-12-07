#!/usr/bin/env python3
"""C6-07 end-to-end single-writer MDSS core GDSC (0x3000) handoff test:
real IOQcomClockProvider + real IOQcomDispCC + all four real single-writer
doors (Branch, PLL, RCG, Domain) + real SweetMDSS (SweetMDSSCore.inc +
SweetMDSSClock.inc).

No fixture doors are used: IOQcomDispCC::start() publishes all four real doors
and SweetMDSS drives MDSS core GDSC (0x3000), disp_cc_pll1 (0x1000),
disp_cc_mdss_ahb_clk_src (0x22bc/0x22c0) and branch=7 (0x4004) solely through
IOQcomDispCC::writeRegister().

Usage: test-mh2lm-dispcc-gdsc-handoff.py EXTRACTED_XNU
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
dom_door_h = (arm / 'SweetDispDomainDoor.h').read_text()
dom_door_cpp = (arm / 'SweetDispDomainDoor.cpp').read_text()

# SweetMDSSCore.inc must have ZERO direct references to GDSCR 0x3000 and must
# reach the MDSS core GDSC exclusively through SweetDispDomainDoor.
core_code = re.sub(r'/\*.*?\*/', '', core_inc, flags=re.S)
assert '0x3000' not in core_code, 'SweetMDSSCore.inc code still references 0x3000 directly!'
assert 'sweet_disp_domain_door_query(kSweetDispDomainMdssCoreGdsc,&' in core_inc
assert 'sweet_disp_domain_door_hold(kSweetDispDomainMdssCoreGdsc,fCoreCold,&op)' in core_inc
core_dom_idx = core_inc.index('case CoreDomain:')
core_wait_idx = core_inc.index('case CoreDomainWait:', core_dom_idx)
assert 'dp_wr(' not in core_inc[core_dom_idx:core_wait_idx], 'dp_wr reachable in CoreDomain!'

# IOQcomDispCC.cpp keeps exactly one volatile store statement inside writeRegister().
assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'kIOQcomDispMdssCoreGdsc=3,' in disp_h
assert 'kSweetDispDomainGdscrOffset = 0x3000u' in dom_door_h
assert 'sweet_disp_domain_door_publish' in dom_door_cpp

# ---- Build combined end-to-end harness ----
here = Path(__file__).resolve().parent
core_script = here / 'test-mh2lm-display-core.py'
core_ns = {'__file__': str(core_script), '__name__': 'c607_core_fixture'}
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
    '   trace.push_back({true,b+o,v});regs[b+o]=v;regs[b+0x22bc]|=0x10u;\n'
    '   return;\n'
    '  }\n'
    '  if(false){',
    1)
helpers = helpers.replace(
    'if(physicalUpdate)regs[root]&=~0xf1u;',
    'if(physicalUpdate&&(regs[root]&1u))regs[root]&=~0xf1u;',
    1)
prelude = prelude.replace(
    'if(rpmhNub){assert(i<4);',
    'if(dispccNub){assert(i==0);m->customPA=0x0af00000;m->customSize=dispccLength;}\n'
    'if(rpmhNub){assert(i<4);',
    1)

# Disable ALL FOUR fixture doors in Harness so ONLY real IOQcomDispCC owns them!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-07 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-07 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-07 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-07 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-07 test uses real IOQcomClockProvider */')
assert helpers.count('C6-07 test uses real IOQcomDispCC') == 4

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
static unsigned gdscTraceWrites(){
 unsigned n=0;
 for(auto&o:trace)if(o.write&&o.addr==bases[1]+0x3000)++n;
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
  /* All four doors must be withdrawn by stop() itself before unmap/release. */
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
 const bool dump=getenv("MH2LM_C607_DUMP")&&strcmp(getenv("MH2LM_C607_DUMP"),"1")==0;

 /* ---- 1. Real 0184 natural boot: GDSC(1) -> PLL1(16) -> AHB RCG(18) -> branch=7(19) ---- */
 {
  messages.clear();trace.clear();offPLLs=2; /* PLL0 inherited, PLL1 cold */
  RealDispCC cc;cc.start();
  assert(cc.disp->registerWrites()==0);
  assert(sweet_disp_domain_door()!=nullptr&&strcmp(sweet_disp_domain_door()->name,"IOQcomDispCC")==0);
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x3 owner=dispcc phase=gdsc-handoff result=0 domain=0 gdscr=0x3000 mode=warm-hold writes=0"));
  assert(logged("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=0 controller=cc2:0x0 clocks=2 writes=0"));
  {
   Harness h;
   /* Exact 0183 arrival words: GDSCR=0xf822f000, PLL1 cold, AHB RCG 0x1, branch=7 0 */
   regs[bases[1]+0x3000]=0xf822f000u;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
   regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
   regs[bases[1]+0x22bc]=0;regs[bases[1]+0x22c0]=1;
   regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
   dropClockWrite=bases[1]+0x4004;
   h.begin();
   for(unsigned j=0;j<4000&&!h.m->coreReady()&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->coreReady());
   assert(cc.disp->registerWrites()==20u); /* 1 GDSC + 15 PLL1 + 2 AHB RCG + 2 MDP RCG */
   assert(gdscTraceWrites()==1u);
   assert(h.m->fCoreDomainDirectWrites==0u);
   assert(regs[bases[1]+0x3000]==0xf822f000u);
   /* Continue through branch=7 (19th write on IOQcomDispCC) and active scanout */
   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
   assert(cc.disp->registerWrites()==21u);
   assert(h.m->fCoreDomainDirectWrites==0u&&h.m->fClockDirectWrites[7]==0u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x3 consumer=SweetMDSS phase=gdsc-hold result=0 domain=0 gdscr=0x3000 cold=0 before=0xf822f000 want=0xf822f000 stores=1 writes=1"));
   assert(logged("SWEET MDSS CORE: gdsc-handoff domain=0 owner=IOQcomDispCC cold=0 before=0xf822f000 want=0xf822f000 after=0xf822f000 direct-writes=0 owner-writes=1"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x4 consumer=SweetMDSS phase=pll-enable result=0 pll=1 mode=0x84800005 user=0x7 opmode=0x1 stores=2 writes=16"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x6 consumer=SweetMDSS phase=rcg-update result=0 root=0 cmd-off=0x22bc before=0x10 want=0x11 stores=1 writes=18"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS phase=branch-write result=0 branch=7 cbcr=0x4004 enable=1 before=0 want=0x1 immediate=0 stores=1 writes=21"));
   checkLogBudget();
   if(dump){
    for(auto&m:messages){
     if(m.find("phase=gdsc-handoff ")!=std::string::npos||
        m.find("phase=gdsc-hold ")!=std::string::npos||
        m.find("SWEET MDSS CORE: gdsc-handoff ")!=std::string::npos){
      fprintf(stderr,"%s",m.c_str());
     }
    }
   }
   dropClockWrite=0;
   cc.stop();
  }
  offPLLs=0;
 }

 /* ---- 2. SW_COLLAPSE bit 0 cleared while all upper 31 bits preserved ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  regs[bases[1]+0x3000]=0xf822f001u; /* PWR_ON=1, SW_COLLAPSE=1 */
  SweetDispDomainQuery q={};
  SweetDispDomainOp op={};
  assert(cc.disp->queryHandoffDomain(0,&q)==kIOReturnSuccess);
  assert(q.readable&&q.powerOn&&!q.poweredOn&&q.swCollapse&&strcmp(q.detail,"collapse-pending")==0);
  assert(cc.disp->holdHandoffDomain(0,false,&op)==kIOReturnSuccess);
  assert(op.stores==1u&&op.before==0xf822f001u&&op.want==0xf822f000u&&regs[bases[1]+0x3000]==0xf822f000u);
  assert(cc.disp->queryHandoffDomain(0,&q)==kIOReturnSuccess&&q.poweredOn&&!q.swCollapse&&strcmp(q.detail,"powered-on")==0);
  checkLogBudget();
  cc.stop();
 }

 /* ---- 3. Single-writer door exclusion & rogue withdrawal refusal ---- */
 {
  messages.clear();
  RealDispCC cc;cc.start();
  SweetDispDomainDoor rogue={"RogueDomain",(void*)0x1,
   [](void*,uint32_t,SweetDispDomainQuery*)->IOReturn{return kIOReturnSuccess;},
   [](void*,uint32_t,bool,SweetDispDomainOp*)->IOReturn{return kIOReturnSuccess;},
   nullptr};
  assert(!sweet_disp_domain_door_publish(&rogue));
  assert(logged("phase=gdsc-handoff result="+std::to_string(kIOReturnExclusiveAccess)+" detail=door-taken owner=IOQcomDispCC"));
  sweet_disp_domain_door_withdraw(&rogue);
  assert(sweet_disp_domain_door()!=nullptr&&strcmp(sweet_disp_domain_door()->name,"IOQcomDispCC")==0);
  cc.stop();
  assert(sweet_disp_domain_door()==nullptr);
 }

 /* ---- 4. Owner absent before preflight & withdrawn before CoreDomain/CoreDomainWait: ZERO fallback ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  /* Absent before preflight */
  assert(sweet_disp_domain_door()==nullptr);
  {
   Harness h;
   trace.clear();
   assert(h.m->beginScanout(h.pool,h.channel)!=0&&gdscTraceWrites()==0&&!writes());
  }
  /* Withdrawn right before CoreDomain -> ZERO 0x3000 writes, zero fallback */
  RealDispCC cc1;cc1.start();
  {
   Harness h;
   h.begin();
   untilCore(h,CoreDomain);
   assert(gdscTraceWrites()==0u);
   cc1.disp->withdrawDomainHandoff();
   assert(sweet_disp_domain_door()==nullptr);
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(gdscTraceWrites()==0u&&h.m->fCoreDomainDirectWrites==0u);
   assert(logged("SWEET MDSS CORE: gdsc-handoff domain=0 result="+std::to_string(kIOReturnNotReady)+" stage=hold detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
   assert(!sourceWritten());
   cc1.stop();
  }
  /* Withdrawn right before CoreDomainWait -> fails CoreFault stage=wait, zero fallback */
  RealDispCC cc2;cc2.start();
  {
   messages.clear();trace.clear();
   Harness h;
   h.begin();
   untilCore(h,CoreDomainWait);
   assert(gdscTraceWrites()==1u);
   cc2.disp->withdrawDomainHandoff();
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&gdscTraceWrites()==1u&&h.m->fCoreDomainDirectWrites==0u);
   assert(logged("SWEET MDSS CORE: gdsc-handoff domain=0 result="+std::to_string(kIOReturnNotReady)+" stage=wait detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
   assert(!sourceWritten());
   cc2.stop();
  }
 }

 /* ---- 5. Direct IOQcomDispCC refusal matrix (all ZERO stores!) + warm-only boundary ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  SweetDispDomainQuery q={};
  SweetDispDomainOp op={};
  /* Unowned domain ID refused with zero stores */
  assert(cc.disp->queryHandoffDomain(1,&q)==kIOReturnNotFound&&strcmp(q.detail,"domain-not-owned")==0);
  assert(cc.disp->holdHandoffDomain(1,false,&op)==kIOReturnNotFound&&strcmp(op.detail,"domain-not-owned")==0&&op.stores==0);
  /* HW_CONTROL refused with zero stores */
  regs[bases[1]+0x3000]=0x80000002u;
  assert(cc.disp->queryHandoffDomain(0,&q)==kIOReturnSuccess&&q.hwControl&&!q.poweredOn&&strcmp(q.detail,"hw-control")==0);
  assert(cc.disp->holdHandoffDomain(0,false,&op)==kIOReturnBusy&&strcmp(op.detail,"hw-control")==0&&op.stores==0);
  assert(cc.disp->holdHandoffDomain(0,true,&op)==kIOReturnBusy&&strcmp(op.detail,"hw-control")==0&&op.stores==0);
  /* SW_OVERRIDE refused with zero stores */
  regs[bases[1]+0x3000]=0x80000004u;
  assert(cc.disp->queryHandoffDomain(0,&q)==kIOReturnSuccess&&q.swOverride&&!q.poweredOn&&strcmp(q.detail,"sw-override")==0);
  assert(cc.disp->holdHandoffDomain(0,false,&op)==kIOReturnBusy&&strcmp(op.detail,"sw-override")==0&&op.stores==0);
  assert(cc.disp->holdHandoffDomain(0,true,&op)==kIOReturnBusy&&strcmp(op.detail,"sw-override")==0&&op.stores==0);
  /* Warm-only boundary: powered-off GDSC refused when allowCold=false with zero stores! */
  regs[bases[1]+0x3000]=0x1u;
  assert(cc.disp->queryHandoffDomain(0,&q)==kIOReturnSuccess&&!q.powerOn&&!q.poweredOn&&strcmp(q.detail,"powered-off")==0);
  assert(cc.disp->holdHandoffDomain(0,false,&op)==kIOReturnNotReady&&strcmp(op.detail,"not-powered-on")==0&&op.stores==0);
  /* Unmapped window refused with zero stores */
  regs[bases[1]+0x3000]=0xf822f000u;
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->queryHandoffDomain(0,&q)==kIOReturnNotReady&&strcmp(q.detail,"window-absent")==0);
  assert(cc.disp->holdHandoffDomain(0,false,&op)==kIOReturnNotReady&&strcmp(op.detail,"window-absent")==0&&op.stores==0);
  cc.disp->fWindow.base=savedBase;
  assert(cc.disp->registerWrites()==0u&&gdscTraceWrites()==0u);
  checkLogBudget();
  cc.stop();
 }

 printf("PASS: actual C6-07 single-writer MDSS core GDSC (0x3000) handoff; real IOQcomDispCC + "
        "SweetDispDomainDoor + SweetMDSSCore end-to-end GDSC(1)+PLL1(16)+AHB-RCG(18)+branch7(19)->"
        "SweetScanoutActive with zero direct MDSS writes, SW_COLLAPSE bit-clear preserving upper 31 bits, "
        "single-writer exclusion, owner-absent/mid-flight-withdraw zero-fallback refusal across "
        "CoreDomain/CoreDomainWait, unowned/HW_CONTROL/SW_OVERRIDE/warm-powered-off/unmapped refusals "
        "(all zero stores), and <=254B log budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c607-handoff-') as temp:
    cpp = Path(temp) / 'test.cpp'
    binary = Path(temp) / 'test'
    cpp.write_text(
        prelude + actual['DSI_MEMORY_FIXTURE'] + actual['pool_fixture'] +
        actual['header'] + actual['source'] + helpers +
        clock_header + disp_header + clock_source + disp_source + tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-c607-kept.cpp').write_text(cpp.read_text())
    subprocess.run(
        [os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)],
        check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
