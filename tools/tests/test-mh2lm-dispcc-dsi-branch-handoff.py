#!/usr/bin/env python3
"""C6-03b end-to-end single-writer handoff test for all 7 DSI0 branches (0..6):
real IOQcomClockProvider + real IOQcomDispCC + all four real doors (Branch,
PLL, RCG, Domain) + real SweetMDSS (SweetMDSSLink.inc + SweetMDSSCore.inc +
SweetMDSSClock.inc).

No fixture doors are substituted here: IOQcomDispCC::start() publishes all four
real doors and SweetMDSS executes all 7 DSI0 branches (0x2080, 0x200c, 0x2024,
0x2038, 0x2028, 0x202c, 0x2004) plus branch=7 (0x4004) solely through
IOQcomDispCC::writeRegister().

Usage: test-mh2lm-dispcc-dsi-branch-handoff.py EXTRACTED_XNU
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
door_cpp = (arm / 'SweetDispBranchDoor.cpp').read_text()

# 1. SweetDispBranchDoor.h defines all 8 migrated branches (0..7) and helpers.
for sym in (
    'kSweetDispBranchAhb', 'kSweetDispBranchMdp', 'kSweetDispBranchVsync',
    'kSweetDispBranchEsc0', 'kSweetDispBranchByte0', 'kSweetDispBranchByte0Intf',
    'kSweetDispBranchPclk0', 'kSweetDispBranchNonGdscAhb',
    'kSweetDispBranchDsiMask', 'kSweetDispBranchDsiCount',
    '0x2080u', '0x200cu', '0x2024u', '0x2038u', '0x2028u', '0x202cu', '0x2004u', '0x4004u',
    'sweet_disp_branch_is_handoff', 'sweet_disp_branch_handoff_offset',
):
    assert sym in door_h, f'missing {sym} in SweetDispBranchDoor.h'

# 2. IOQcomDispCC.h defines all 6 new handoff branch IDs (reusing kIOQcomDispMdp=1).
for sym in (
    'kIOQcomDispAhb=7', 'kIOQcomDispVsync=8', 'kIOQcomDispEsc0=9',
    'kIOQcomDispByte0=10', 'kIOQcomDispByte0Intf=11', 'kIOQcomDispPclk0=12',
):
    assert sym in disp_h, f'missing {sym} in IOQcomDispCC.h'

# 3. SweetMDSSClock.inc routes 0..7 exclusively to SweetDispBranchDoor.
assert 'if (sweet_disp_branch_is_handoff(i))' in clock_inc
assert clock_inc.count('dp_wr(dp_dispcc,b.cbcr,want);') == 1
if_idx = clock_inc.index('if (sweet_disp_branch_is_handoff(i))')
else_idx = clock_inc.index('} else {', if_idx)
wr_idx = clock_inc.index('dp_wr(dp_dispcc,b.cbcr,want);')
assert if_idx < else_idx < wr_idx
assert 'dp_wr(' not in clock_inc[if_idx:else_idx]

# 4. SweetMDSSCore.inc CoreBranches has ZERO direct dp_wr to 0x2080/0x200c.
cb_idx = core_inc.index('case CoreBranches:')
cb_end = core_inc.index('default:', cb_idx)
cb_block = re.sub(r'/\*.*?\*/', '', core_inc[cb_idx:cb_end], flags=re.S)
assert 'sweet_disp_branch_door_vote(i,true,&op)' in cb_block
assert 'dp_wr(' not in cb_block, 'SweetMDSSCore.inc CoreBranches still has direct dp_wr!'

# 5. SweetMDSSLink.inc has ZERO direct dp_wr to 0x2038/0x2028/0x202c/0x2004.
assert 'dp_wr(dp_dispcc,0x2038' not in link_inc
assert 'dp_wr(dp_dispcc,0x2028' not in link_inc
assert 'dp_wr(dp_dispcc,0x202c' not in link_inc
assert 'dp_wr(dp_dispcc,0x2004' not in link_inc
assert 'dp_wr(dp_dispcc,b,' not in link_inc
assert 'dp_wr(dp_dispcc,linkGates' not in link_inc
assert link_inc.count('linkHandoffBranch(') >= 5  # def + 4 call sites
assert 'sweet_disp_branch_door_vote(branch,enable,&op)' in link_inc

# 6. IOQcomDispCC.cpp keeps exactly one volatile device store in writeRegister().
assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'phase=dsi-branch-handoff' in disp_cpp
assert 'dsi-branch-write' in disp_cpp

# ---- Build combined end-to-end harness on top of test-mh2lm-dsi-link.py ----
here = Path(__file__).resolve().parent
link_script = here / 'test-mh2lm-dsi-link.py'
link_ns = {'__file__': str(link_script), '__name__': 'c603b_link_fixture'}
exec(compile(link_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(link_script), 'exec'), link_ns)

prelude = link_ns['prelude']
actual = link_ns['actual']
helpers = link_ns['helpers']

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

# Model SM8150 CMD_DIRTY_CFG (0x10) on AHB CFG_RCGR write (0x22c0) for C6-09.
prelude = prelude.replace(
    'if(b==bases[1]&&o==0x3000)',
    'if(b==bases[1]&&o==0x22c0){trace.push_back({true,b+o,v});regs[b+o]=v;'
    'regs[bases[1]+0x22bc]|=0x10u;return;}\n'
    ' if(b==bases[1]&&o==0x3000)',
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

# Also model CBCR CLK_OFF transitions for branches 0..3 (0x2080, 0x200c, 0x2024, 0x2038).
prelude = prelude.replace(
    'if(b==bases[1]&&(o==0x2004||o==0x2028||o==0x202c)){',
    'if(b==bases[1]&&(o==0x2080||o==0x200c||o==0x2024||o==0x2038||o==0x2004||o==0x2028||o==0x202c)){',
    1)

# Disable ALL FOUR fixture doors in Harness so ONLY real IOQcomDispCC owns them!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-03b test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-03b test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-03b test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-03b test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-03b test uses real IOQcomClockProvider */')
assert helpers.count('C6-03b test uses real IOQcomDispCC') == 4
helpers = helpers.replace(
    'assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());',
    'assert(!rawBlocks&&subscriptions.empty()); /* IOQcomDispCC owns live objects/map until cc.stop() */')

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
static size_t logPos(const std::string&needle){
 for(size_t i=0;i<messages.size();++i)if(messages[i].find(needle)!=std::string::npos)return i;
 return std::string::npos;
}
static unsigned regWrites(uint32_t off){
 unsigned n=0;
 for(auto&o:trace)if(o.write&&o.addr==bases[1]+off)++n;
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
  assert(sweet_disp_domain_door()==nullptr);
  assert(sweet_disp_rcg_door()==nullptr);
  assert(sweet_disp_pll_door()==nullptr);
  assert(sweet_disp_branch_door()==nullptr);
  disp->release();dropNub(dn);
  prov->stop(pn);prov->release();dropNub(pn);
  disp=nullptr;dn=nullptr;prov=nullptr;pn=nullptr;started=false;
  assert(!liveMaps&&!rawBlocks&&subscriptions.empty());
 }
 ~RealDispCC(){stop();}
};
static void checkLogBudget(){
 for(auto&m:messages){
  if(m.find("SWEET CLOCK:")!=std::string::npos||
     m.find("SWEET MDSS CORE:")!=std::string::npos||
     m.find("SWEET MDSS CLOCK:")!=std::string::npos||
     m.find("SWEET MDSS LINK:")!=std::string::npos){
   assert(m.size()+7<=254);
  }
 }
}
static void untilLink(Harness&h,unsigned phase){
 for(unsigned i=0;i<6000&&h.m->fLinkPhase!=phase&&h.m->fManagedState!=SweetMDSS::ManagedFault;++i)h.step();
 assert(h.m->fLinkPhase==phase);
}
static void untilManaged(Harness&h,unsigned state){
 for(unsigned i=0;i<6000&&h.m->fManagedState!=state&&h.m->fManagedState!=SweetMDSS::ManagedFault;++i)h.step();
 assert(h.m->fManagedState==state);
}

int main(){
 const bool dump=getenv("MH2LM_C603B_DUMP")&&strcmp(getenv("MH2LM_C603B_DUMP"),"1")==0;

 /* ---- 1. 0185-shaped full natural boot: GDSC(1) + PLL1(15) + AHB RCG(2) +
  *         branch7(1) + Link OFF 5,6,4(3) + Link ON 4,6,5(3) = 25 writes ---- */
 {
  messages.clear();trace.clear();offPLLs=2; /* PLL0 inherited, PLL1 cold */
  RealDispCC cc;cc.start();
  assert(cc.disp->registerWrites()==0);
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x5 owner=dispcc phase=branch-handoff result=0 branch=7 cbcr=0x4004 mode=voted writes=0"));
  assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x7 owner=dispcc phase=dsi-branch-handoff result=0 mask=0x7f branches=7 mode=halt writes=0"));
  assert(logPos("phase=branch-handoff")<logPos("phase=dsi-branch-handoff"));
  assert(logPos("phase=dsi-branch-handoff")<logPos("phase=register result=0 controller=cc2:0x0 clocks=2 writes=0"));

  {
   Harness h;
   /* Natural 0184/0185 initial hardware shape: PLL0 warm, PLL1 cold, GDSC warm,
    * branch=7 off, DSI0 link branches on with preserved unrelated bit 0x2000. */
   regs[bases[1]+0x3000]=0xf822f000u;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
   regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
   regs[bases[1]+0x22bc]=0;regs[bases[1]+0x22c0]=1;
   regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
   regs[bases[1]+0x2028]=0x1u;
   regs[bases[1]+0x202c]=0x1u;
   regs[bases[1]+0x2004]=0x1u;

   h.begin();
   h.finish();
   assert(h.m->coreReady());
   assert(h.m->fLinkPhase==SweetMDSS::LinkReady);
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());

   /* Total IOQcomDispCC writes = 1(GDSC) + 15(PLL1) + 2(AHB RCG) + 1(branch7) + 6(link branches) = 25 */
   assert(cc.disp->registerWrites()==25u);
   for(unsigned i=0;i<=7;++i)assert(h.m->fClockDirectWrites[i]==0u);
   assert(regWrites(0x202c)==2u&&regWrites(0x2004)==2u&&regWrites(0x2028)==2u);
   assert(regs[bases[1]+0x2028]==0x1u&&regs[bases[1]+0x202c]==0x1u&&regs[bases[1]+0x2004]==0x1u);

   /* Exact ordered C6-03b rows: OFF 5->6->4 (writes 20,21,22), ON 4->6->5 (writes 23,24,25) */
   size_t p20=logPos("SWEET CLOCK: planID=C6 resource=cc2:0xb consumer=SweetMDSS phase=dsi-branch-write result=0 branch=5 cbcr=0x202c enable=0 before=0x1 want=0 immediate=0 stores=1 writes=20");
   size_t m20=logPos("SWEET MDSS LINK: branch-handoff branch=5 owner=IOQcomDispCC enable=0 before=0x1 want=0 immediate=0 direct-writes=0 owner-writes=20");
   size_t p21=logPos("SWEET CLOCK: planID=C6 resource=cc2:0xc consumer=SweetMDSS phase=dsi-branch-write result=0 branch=6 cbcr=0x2004 enable=0 before=0x1 want=0 immediate=0 stores=1 writes=21");
   size_t m21=logPos("SWEET MDSS LINK: branch-handoff branch=6 owner=IOQcomDispCC enable=0 before=0x1 want=0 immediate=0 direct-writes=0 owner-writes=21");
   size_t p22=logPos("SWEET CLOCK: planID=C6 resource=cc2:0xa consumer=SweetMDSS phase=dsi-branch-write result=0 branch=4 cbcr=0x2028 enable=0 before=0x1 want=0 immediate=0 stores=1 writes=22");
   size_t m22=logPos("SWEET MDSS LINK: branch-handoff branch=4 owner=IOQcomDispCC enable=0 before=0x1 want=0 immediate=0 direct-writes=0 owner-writes=22");
   size_t p23=logPos("SWEET CLOCK: planID=C6 resource=cc2:0xa consumer=SweetMDSS phase=dsi-branch-write result=0 branch=4 cbcr=0x2028 enable=1 before=0x80000000 want=0x80000001 immediate=0x80000001 stores=1 writes=23");
   size_t m23=logPos("SWEET MDSS LINK: branch-handoff branch=4 owner=IOQcomDispCC enable=1 before=0x80000000 want=0x80000001 immediate=0x80000001 direct-writes=0 owner-writes=23");
   size_t p24=logPos("SWEET CLOCK: planID=C6 resource=cc2:0xc consumer=SweetMDSS phase=dsi-branch-write result=0 branch=6 cbcr=0x2004 enable=1 before=0x80000000 want=0x80000001 immediate=0x80000001 stores=1 writes=24");
   size_t m24=logPos("SWEET MDSS LINK: branch-handoff branch=6 owner=IOQcomDispCC enable=1 before=0x80000000 want=0x80000001 immediate=0x80000001 direct-writes=0 owner-writes=24");
   size_t p25=logPos("SWEET CLOCK: planID=C6 resource=cc2:0xb consumer=SweetMDSS phase=dsi-branch-write result=0 branch=5 cbcr=0x202c enable=1 before=0x80000000 want=0x80000001 immediate=0x80000001 stores=1 writes=25");
   size_t m25=logPos("SWEET MDSS LINK: branch-handoff branch=5 owner=IOQcomDispCC enable=1 before=0x80000000 want=0x80000001 immediate=0x80000001 direct-writes=0 owner-writes=25");
   assert(p20!=std::string::npos&&p20<m20&&m20<p21&&p21<m21&&m21<p22&&p22<m22);
   assert(m22<p23&&p23<m23&&m23<p24&&p24<m24&&m24<p25&&p25<m25);
   checkLogBudget();
   if(dump){
    for(auto&m:messages){
     if(m.find("phase=dsi-branch-handoff")!=std::string::npos||
        m.find("phase=dsi-branch-write")!=std::string::npos||
        m.find("SWEET MDSS LINK: branch-handoff")!=std::string::npos)
      fputs(m.c_str(),stderr);
    }
   }
  }
  cc.stop();
 }

 /* ---- 2. Branches 0 (ahb 0x2080), 1 (mdp 0x200c), 2 (vsync 0x2024), 3 (esc0 0x2038)
  *         end-to-end through real IOQcomDispCC (CoreBranches + Clock + Link ESC0) ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealDispCC cc;cc.start();
  {
   Harness h;
   /* 2a. ESC0 (branch=3, 0x2038, cc2:0x9) disable & enable via SweetMDSSLink::linkHandoffBranch */
   regs[bases[1]+0x2038]=0x1001u;
   IOReturn rc=kIOReturnIOError;
   assert(h.m->linkHandoffBranch(kSweetDispBranchEsc0,false,&rc)&&rc==kIOReturnSuccess);
   assert(regs[bases[1]+0x2038]==0x1000u&&cc.disp->registerWrites()==1u&&h.m->fClockDirectWrites[3]==0u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x9 consumer=SweetMDSS phase=dsi-branch-write result=0 branch=3 cbcr=0x2038 enable=0 before=0x1001 want=0x1000 immediate=0x1000 stores=1 writes=1"));
   assert(logged("SWEET MDSS LINK: branch-handoff branch=3 owner=IOQcomDispCC enable=0 before=0x1001 want=0x1000 immediate=0x1000 direct-writes=0 owner-writes=1"));
   regs[bases[1]+0x2038]=0x80001000u;
   assert(h.m->linkHandoffBranch(kSweetDispBranchEsc0,true,&rc)&&rc==kIOReturnSuccess);
   assert(regs[bases[1]+0x2038]==0x80001001u&&cc.disp->registerWrites()==2u&&h.m->fClockDirectWrites[3]==0u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x9 consumer=SweetMDSS phase=dsi-branch-write result=0 branch=3 cbcr=0x2038 enable=1 before=0x80001000 want=0x80001001 immediate=0x80001001 stores=1 writes=2"));

   /* 2b. VSYNC (branch=2, 0x2024, cc2:0x8) enable & release via SweetMDSSClock */
   regs[bases[1]+0x2038]=0x1001u;
   regs[bases[4]+0x288]=0;regs[bases[4]+0x2b4]=0;
   h.m->fIrqState=SweetMDSS::IrqIdle;
   assert(h.m->releaseLocalClocks(h.m->fClockBootToken)==0);
   for(unsigned i=0;i<64&&h.m->clockBusy();++i)h.step();
   assert(!h.m->clockBusy());
   regs[bases[1]+0x2024]=0x80000400u;
   regs[bases[1]+0x20f8]=0x80000000u;
   uint64_t vsyncTok=0;
   assert(h.m->retainLocalClocks(SweetClockCore,&vsyncTok)==0&&vsyncTok);
   for(unsigned i=0;i<64&&h.m->clockBusy();++i){
    h.step();
    if(regs[bases[1]+0x2024]&1u){regs[bases[1]+0x2024]&=~0x80000000u;regs[bases[1]+0x20f8]=0;}
   }
   assert(!h.m->clockBusy()&&regs[bases[1]+0x2024]==0x401u);
   assert(cc.disp->registerWrites()==3u&&h.m->fClockDirectWrites[2]==0u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x8 consumer=SweetMDSS phase=dsi-branch-write result=0 branch=2 cbcr=0x2024 enable=1 before=0x80000400 want=0x80000401 immediate=0x80000401 stores=1 writes=3"));
   assert(h.m->releaseLocalClocks(vsyncTok)==0);
   for(unsigned i=0;i<64&&h.m->clockBusy();++i){
    h.step();
    if(!(regs[bases[1]+0x2024]&1u)){regs[bases[1]+0x2024]|=0x80000000u;regs[bases[1]+0x20f8]=0x80000000u;}
   }
   assert(!h.m->clockBusy()&&regs[bases[1]+0x2024]==0x80000400u);
   assert(cc.disp->registerWrites()==4u&&h.m->fClockDirectWrites[2]==0u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x8 consumer=SweetMDSS phase=dsi-branch-write result=0 branch=2 cbcr=0x2024 enable=0 before=0x401 want=0x400 immediate=0x400 stores=1 writes=4"));

   /* 2c. AHB (branch=0, 0x2080, cc2:0x7) and MDP (branch=1, 0x200c, cc2:0x1) via direct door */
   regs[bases[1]+0x2080]=0x80000200u;
   regs[bases[1]+0x200c]=0x80000220u;
   SweetDispBranchOp op={};
   assert(sweet_disp_branch_door_vote(kSweetDispBranchAhb,true,&op)==kIOReturnSuccess&&op.stores==1u);
   assert(op.offset==0x2080u&&op.before==0x80000200u&&op.want==0x80000201u&&cc.disp->registerWrites()==5u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x7 consumer=SweetMDSS phase=dsi-branch-write result=0 branch=0 cbcr=0x2080 enable=1 before=0x80000200 want=0x80000201 immediate=0x80000201 stores=1 writes=5"));
   assert(sweet_disp_branch_door_vote(kSweetDispBranchMdp,true,&op)==kIOReturnSuccess&&op.stores==1u);
   assert(op.offset==0x200cu&&op.before==0x80000220u&&op.want==0x80000221u&&cc.disp->registerWrites()==6u);
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x1 consumer=SweetMDSS phase=dsi-branch-write result=0 branch=1 cbcr=0x200c enable=1 before=0x80000220 want=0x80000221 immediate=0x80000221 stores=1 writes=6"));
   checkLogBudget();
  }
  cc.stop();
 }

 /* ---- 3. Cold CoreBranches (0x2080 & 0x200c) through real IOQcomDispCC ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  IOService *n=nub();SweetRPMh *r=make(n);SweetMDSS *m=new SweetMDSS();
  m->fLoop=IOWorkLoop::workLoop();m->fGate=IOCommandGate::commandGate(m);
  assert(m->fLoop->addEventSource(m->fGate)==0);m->fGateAdded=true;
  m->fClockTimer=IOTimerEventSource::timerEventSource(m,SweetMDSS::clockTimerAction);
  assert(m->fLoop->addEventSource(m->fClockTimer)==0);m->fClockTimerAdded=true;
  m->dp_gcc=bases[0];m->dp_dispcc=bases[1];m->fClockEnabled=true;m->fCoreProfile=2;m->fAccepting=true;
  m->fRPMh=r;r->retain();assert(r->attachConsumer(&m->fRPMhConsumer)==0);
  assert(r->requestDisplayPower(m->fRPMhConsumer,SweetDisplayTurbo,&m->fManagedARC)==0);
  for(unsigned i=0;i<1500&&r->fBusy;++i)::step(m,r);
  assert(!r->fBusy);
  regs[bases[1]+0x3000]=1;
  for(unsigned pll=0;pll<2;++pll){regs[bases[1]+pll*0x1000]=0;regs[bases[1]+pll*0x1000+0x38]=0;}
  const unsigned roots[]={0x22bc,0x20c8,0x22a4,0x20e0};
  for(auto root:roots){regs[bases[1]+root]=0x80000000;regs[bases[1]+root+4]=1;}
  regs[bases[1]+0x2080]=0x80000000u;regs[bases[1]+0x200c]=0x80000220u;
  trace.clear();
  {std::lock_guard<std::recursive_mutex>l(m->fLoop->gate);assert(m->beginCoreResources(SweetCoreCold)==0);}
  for(unsigned i=0;i<4000&&m->coreBusy();++i){
   ::step(m,r);physical(m);
   if(regs[bases[1]+0x2080]&1u)regs[bases[1]+0x2080]&=~0x80000000u;
   if(regs[bases[1]+0x200c]&1u)regs[bases[1]+0x200c]&=~0x80000000u;
  }
  assert(m->fCorePhase==CoreReady&&m->coreReady());
  /* 1 GDSC + 15 PLL1 + 2 AHB RCG + 2 CoreBranches (0x2080, 0x200c) = 20 */
  assert(cc.disp->registerWrites()==20u);
  assert(m->fClockDirectWrites[0]==0u&&m->fClockDirectWrites[1]==0u);
  assert(logged("SWEET MDSS CORE: branch-handoff branch=0 owner=IOQcomDispCC enable=1 before=0x80000000 want=0x80000001 immediate=0x80000001 direct-writes=0 owner-writes=19"));
  assert(logged("SWEET MDSS CORE: branch-handoff branch=1 owner=IOQcomDispCC enable=1 before=0x80000220 want=0x80000221 immediate=0x80000221 direct-writes=0 owner-writes=20"));
  checkLogBudget();
  m->stop(n);m->release();queued.clear();destroy(r,n);dropNub(n);rpmhOwner=0;
  cc.stop();
 }

 /* ---- 4. Owner withdrawn before LinkLaneIdle: zero fallback write ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealDispCC cc;cc.start();
  {
   Harness h;
   regs[bases[1]+0x3000]=0xf822f000u;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
   regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
   regs[bases[1]+0x22bc]=0;regs[bases[1]+0x22c0]=1;
   regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
   regs[bases[1]+0x2028]=0x1u;regs[bases[1]+0x202c]=0x1u;regs[bases[1]+0x2004]=0x1u;
   h.begin();
   untilLink(h,SweetMDSS::LinkLaneIdle);
   /* Core + branch7 completed (19 writes); now withdraw branch door before link OFF */
   assert(cc.disp->registerWrites()==19u);
   cc.disp->withdrawBranchHandoff();
   assert(sweet_disp_branch_door()==nullptr);
   for(unsigned i=0;i<2000&&h.m->fScanoutState!=SweetScanoutFailed;++i)h.step();
   assert(h.m->fScanoutState==SweetScanoutFailed&&h.m->fLinkPhase==SweetMDSS::LinkFault);
   assert(cc.disp->registerWrites()==19u);
   assert(regWrites(0x202c)==0u&&regWrites(0x2004)==0u&&regWrites(0x2028)==0u);
   assert(regs[bases[1]+0x202c]==1u&&regs[bases[1]+0x2004]==1u&&regs[bases[1]+0x2028]==1u);
   assert(h.m->fClockDirectWrites[4]==0u&&h.m->fClockDirectWrites[5]==0u&&h.m->fClockDirectWrites[6]==0u);
   assert(logged("SWEET MDSS LINK: branch-handoff branch=5 result="+std::to_string(kIOReturnNotReady)+" stage=handoff detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
   checkLogBudget();
  }
  cc.stop();
 }

 /* ---- 5. Owner withdrawn mid-flight before LinkRootWait gate re-enable ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealDispCC cc;cc.start();
  {
   Harness h;
   regs[bases[1]+0x3000]=0xf822f000u;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
   regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
   regs[bases[1]+0x22bc]=0;regs[bases[1]+0x22c0]=1;
   regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
   regs[bases[1]+0x2028]=0x1u;regs[bases[1]+0x202c]=0x1u;regs[bases[1]+0x2004]=0x1u;
   h.begin();
   untilLink(h,SweetMDSS::LinkRoots);
   /* 3 OFF writes already landed via IOQcomDispCC (writes=22); withdraw before ON */
   assert(cc.disp->registerWrites()==22u);
   cc.disp->withdrawBranchHandoff();
   for(unsigned i=0;i<2000&&h.m->fScanoutState!=SweetScanoutFailed;++i)h.step();
   assert(h.m->fScanoutState==SweetScanoutFailed&&h.m->fLinkPhase==SweetMDSS::LinkFault);
   assert(cc.disp->registerWrites()==22u);
   /* Still exactly 1 write each (the OFF writes); ZERO fallback ON writes! */
   assert(regWrites(0x2028)==1u&&regWrites(0x2004)==1u&&regWrites(0x202c)==1u);
   assert((regs[bases[1]+0x2028]&1u)==0u&&(regs[bases[1]+0x2004]&1u)==0u&&(regs[bases[1]+0x202c]&1u)==0u);
   assert(logged("SWEET MDSS LINK: branch-handoff branch=4 result="+std::to_string(kIOReturnNotReady)+" stage=handoff detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
   checkLogBudget();
  }
  cc.stop();
 }

 /* ---- 6. Owner absent on cold CoreBranches & SweetMDSSClock: zero fallback ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  IOService *n=nub();SweetRPMh *r=make(n);SweetMDSS *m=new SweetMDSS();
  m->fLoop=IOWorkLoop::workLoop();m->fGate=IOCommandGate::commandGate(m);
  assert(m->fLoop->addEventSource(m->fGate)==0);m->fGateAdded=true;
  m->fClockTimer=IOTimerEventSource::timerEventSource(m,SweetMDSS::clockTimerAction);
  assert(m->fLoop->addEventSource(m->fClockTimer)==0);m->fClockTimerAdded=true;
  m->dp_gcc=bases[0];m->dp_dispcc=bases[1];m->fClockEnabled=true;m->fCoreProfile=2;m->fAccepting=true;
  m->fRPMh=r;r->retain();assert(r->attachConsumer(&m->fRPMhConsumer)==0);
  assert(r->requestDisplayPower(m->fRPMhConsumer,SweetDisplayTurbo,&m->fManagedARC)==0);
  for(unsigned i=0;i<1500&&r->fBusy;++i)::step(m,r);
  regs[bases[1]+0x3000]=1;
  for(unsigned pll=0;pll<2;++pll){regs[bases[1]+pll*0x1000]=0;regs[bases[1]+pll*0x1000+0x38]=0;}
  const unsigned roots[]={0x22bc,0x20c8,0x22a4,0x20e0};
  for(auto root:roots){regs[bases[1]+root]=0x80000000;regs[bases[1]+root+4]=1;}
  regs[bases[1]+0x2080]=0x80000000u;regs[bases[1]+0x200c]=0x80000000u;
  cc.disp->withdrawBranchHandoff();
  trace.clear();
  {std::lock_guard<std::recursive_mutex>l(m->fLoop->gate);assert(m->beginCoreResources(SweetCoreCold)==0);}
  for(unsigned i=0;i<4000&&m->coreBusy();++i){::step(m,r);physical(m);}
  assert(m->fCorePhase==CoreFault&&regWrites(0x2080)==0u&&regWrites(0x200c)==0u);
  assert(regs[bases[1]+0x2080]==0x80000000u&&m->fClockDirectWrites[0]==0u);
  assert(logged("SWEET MDSS CORE: branch-handoff branch=0 result="+std::to_string(kIOReturnNotReady)+" stage=handoff detail=owner-absent owner=none direct-writes=0 owner-writes=0"));
  checkLogBudget();
  m->stop(n);m->release();queued.clear();destroy(r,n);dropNub(n);rpmhOwner=0;
  cc.stop();
 }

 /* ---- 7. Unmigrated RSC branches (8, 9, 10) & unmapped window refusals ---- */
 {
  messages.clear();trace.clear();
  RealDispCC cc;cc.start();
  SweetDispBranchOp op={};
  for(uint32_t bad:{8u,9u,10u,99u}){
   assert(cc.disp->voteHandoffBranch(bad,true,&op)==kIOReturnNotFound);
   assert(op.stores==0u&&cc.disp->registerWrites()==0u&&
          strcmp(op.stage,"handoff")==0&&strcmp(op.detail,"branch-not-owned")==0);
  }
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->voteHandoffBranch(kSweetDispBranchByte0,true,&op)==kIOReturnNotReady);
  assert(op.stores==0u&&cc.disp->registerWrites()==0u&&
         strcmp(op.stage,"handoff")==0&&strcmp(op.detail,"window-absent")==0);
  assert(logged("phase=dsi-branch-write result="+std::to_string(kIOReturnNotReady)+" stage=handoff detail=window-absent branch=4 writes=0"));
  cc.disp->fWindow.base=savedBase;
  checkLogBudget();
  cc.stop();
 }

 printf("PASS: actual C6-03b single-writer DSI0 7-branch (0..6, mask=0x7f) handoff; real IOQcomDispCC + "
        "all 4 real doors + SweetMDSSLink/Core/Clock end-to-end 25-write natural warm boot "
        "(GDSC 1 + PLL1 15 + AHB RCG 2 + branch7 1 + link OFF 5,6,4 + link ON 4,6,5 -> SweetScanoutActive), "
        "branches 0/1/2/3/4/5/6 zero direct MDSS writes, preserved unrelated CBCR bits, cold CoreBranches "
        "handoff, owner-absent/mid-flight-withdraw zero-fallback refusal across Link/Core, unmigrated "
        "branch 8/9/10 & unmapped window refusals, and <=254B log budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-dispcc-dsi-branch-') as tmp:
    temp = Path(tmp)
    cpp = temp / 'test.cpp'
    binary = temp / 'test'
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
        tests
    )
    flags = ['-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    cxx = os.environ.get('CXX', 'clang++-19')
    subprocess.run([cxx, '-std=c++17', *flags, '-Wno-format', '-Wno-format-security',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = 'detect_leaks=0'
    subprocess.run([str(binary)], check=True, env=env, timeout=45)
