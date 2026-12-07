#!/usr/bin/env python3
"""C5-08 end-to-end host test: controlled stop of owned disp_cc_pll1 (cc2:0x4)
after all downstream RCG consumers leave it, plus C5-07 restart from configured
STANDBY and full-stack SweetMDSS parkCorePll1() / unparkCorePll1() lifecycle.

Compiles the real IOQcomClockProvider, IOQcomDispCC, all 5 real single-writer
doors (ClockLease, DispBranch, DispPll, DispRcg, DispDomain — ZERO fixture
doors), and real SweetMDSS together under ASan/UBSan.

Usage: test-mh2lm-clock-pll-stop.py EXTRACTED_XNU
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

# ---- Static C5-08 invariants ----
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
disp_h = (arm / 'IOQcomDispCC.h').read_text()
clk_h = (arm / 'IOQcomClock.h').read_text()
clk_cpp = (arm / 'IOQcomClock.cpp').read_text()
pll_h = (arm / 'SweetDispPllDoor.h').read_text()
pll_cpp = (arm / 'SweetDispPllDoor.cpp').read_text()
core_inc = (arm / 'SweetMDSSCore.inc').read_text()
core_code = re.sub(r'/\*.*?\*/', '', core_inc, flags=re.S)
supply_inc = (arm / 'SweetMDSSPanelSupply.inc').read_text()
life_inc = (arm / 'SweetMDSSLifecycle.inc').read_text()

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert core_code.count('dp_wr(') == 0
assert 'volatile uint32_t' not in clk_cpp
assert 'kIOQcomPllCapStop=1u<<9' in clk_h
assert 'IOQcomClockProvider::admitPllStop(' in clk_cpp
assert 'IOQcomClockProvider::stopPllInternal(' in clk_cpp
assert 'IOQcomDispCC::dispPll1ChildrenIdle(' in disp_cpp
assert 'IOQcomDispCC::stopPll(' in disp_cpp
assert 'IOQcomDispCC::stopHandoffPll(' in disp_cpp
assert 'IOQcomDispCC::startHandoffPll(' in disp_cpp
for root_off in ('0x22bcu', '0x22a4u', '0x20c8u', '0x20e0u'):
    assert root_off in disp_cpp, f'missing candidate PLL1 root {root_off}'
for sym in ('sweet_disp_pll_door_can_stop', 'sweet_disp_pll_door_stop',
            'sweet_disp_pll_door_start'):
    assert sym in pll_h and sym in pll_cpp, f'missing {sym}'
assert ('parkCorePll1()' in supply_inc or 'SweetPanelCorePark' in supply_inc) and 'parkCorePll1(' in core_code
assert 'unparkCorePll1()' in life_inc and 'unparkCorePll1(' in core_code
assert 'coreReadyParked()' in core_code

# ---- Reuse RealClockStack + Harness from test-mh2lm-dispcc-dsi-lease-binding.py ----
here = Path(__file__).resolve().parent
c604_script = here / 'test-mh2lm-dispcc-dsi-lease-binding.py'
c604_ns = {'__file__': str(c604_script), '__name__': 'c508_base'}
exec(compile(c604_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(c604_script), 'exec'), c604_ns)

base_cpp_header = c604_ns['tests'].split('int main(){', 1)[0]

# Hook readReg / writeReg inside c604_ns['prelude'] so Trion PLL1 OPMODE=0 clears
# LOCK_DET after configurable polls (modeling SM8150 sticky bits 30 & 28 in STANDBY),
# OPMODE=1 sets LOCK_DET, and AHB RCG CMD_UPDATE clears on readReg.
prelude = c604_ns['prelude']
c508_state_decl = r'''
static bool c508Pll1UnlockStuck = false;
static bool c508Pll1GlobalStuck = false;
static bool c508Pll1UserStuck = false;
static bool c508Pll1ResetLost = false;
static bool c508AhbUpdateStuck = false;
static unsigned c508Pll1UnlockDelay = 1;
static unsigned c508Pll1UnlockCountdown = 0;
static uint32_t c508StandbyStickyBits = 0x50000000u; /* bits 30 & 28 observed in 0181 mode=0xd0800005 */

static void c508ResetHooks(){
 c508Pll1UnlockStuck=false;c508Pll1GlobalStuck=false;c508Pll1UserStuck=false;
 c508Pll1ResetLost=false;c508AhbUpdateStuck=false;c508Pll1UnlockDelay=1;c508Pll1UnlockCountdown=0;
 c508StandbyStickyBits=0x50000000u;
}
'''

# Inject state globals right before readReg() and hook readReg() / writeReg()
assert 'static uint32_t readReg(' in prelude and 'static void writeReg(' in prelude
prelude = prelude.replace(
    'static uint32_t readReg(',
    c508_state_decl + '\nstatic uint32_t readReg(',
    1,
)
# Hook readReg: advance PLL1 unlock countdown on 0x1000 read BEFORE reading regs[b+o],
# and auto-clear AHB RCG CMD_UPDATE (0x22bc) after CMD|=1 write so switchAhbRcgSync completes!
assert 'uint32_t v=regs[b+o];' in prelude
prelude = prelude.replace(
    'uint32_t v=regs[b+o];',
    'if(b==bases[1]&&o==0x1000u&&c508Pll1UnlockCountdown>0){\n'
    '  --c508Pll1UnlockCountdown;\n'
    '  if(c508Pll1UnlockCountdown==0&&!c508Pll1UnlockStuck){\n'
    '   regs[b+o]=(regs[b+o]&~0x80000001u)|c508StandbyStickyBits|(c508Pll1ResetLost?0u:4u);\n'
    '   if(c508Pll1ResetLost)regs[b+o]&=~4u;\n'
    '  }\n'
    ' }\n'
    ' if(b==bases[1]&&o==0x22bcu&&!c508AhbUpdateStuck&&(regs[b+o]&1u))regs[b+o]&=~0xf1u;\n'
    ' uint32_t v=regs[b+o];',
    1,
)
# Hook writeReg BEFORE the early o==0x1000 return in test-mh2lm-display-core.py.
assert 'if(o==0x3000||o==0||o==0x1000){' in prelude
prelude = prelude.replace(
    'if(o==0x3000||o==0||o==0x1000){',
    'if(o==0x1000u&&c508Pll1GlobalStuck&&(v&1u)==0u){v|=1u;}\n'
    '  if(o==0x100cu&&c508Pll1UserStuck&&(v&7u)==0u){v|=7u;}\n'
    '  if(o==0x1038u&&v==0u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;\n'
    '   if(!c508Pll1UnlockStuck)c508Pll1UnlockCountdown=c508Pll1UnlockDelay;\n'
    '   return;\n'
    '  }\n'
    '  if(o==0x1038u&&v==1u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;\n'
    '   regs[bases[1]+0x1000u]|=0x80000000u|c508StandbyStickyBits;\n'
    '   return;\n'
    '  }\n'
    '  if(o==0x22c0u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;\n'
    '   regs[bases[1]+0x22bcu]|=0x10u;\n'
    '   return;\n'
    '  }\n'
    '  if(o==0x3000||o==0||o==0x1000){',
    1,
)

c508_extra = r'''
class C508AccessGcc : public IOQcomClockController {
public:
 bool enableBit=true;
 uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE { return kIOQcomCCGCC; }
 IOReturn copyClockInfo(uint32_t id,IOQcomClockInfo *info) APPLE_KEXT_OVERRIDE {
  if(id!=1u||!info)return kIOReturnNotFound;
  memset(info,0,sizeof *info);info->controller=kIOQcomCCGCC;info->localID=1u;
  info->kind=kIOQcomClockBranch;info->capabilities=kIOQcomCapQueryConfig;return kIOReturnSuccess;
 }
 IOReturn copyClockState(uint32_t id,IOQcomClockState *st) APPLE_KEXT_OVERRIDE {
  if(id!=1u||!st)return kIOReturnNotFound;
  memset(st,0,sizeof *st);st->enableBit=enableBit;st->raw[0]=enableBit?0x80000003u:0x80000000u;
  return kIOReturnSuccess;
 }
};

class C508FakePllCC : public IOQcomClockController {
public:
 IOQcomPllInfo info;
 C508FakePllCC(){
  memset(&info,0,sizeof info);
  info.controller=kIOQcomCCDiagnostic;info.localID=1u;info.kind=kIOQcomPllTrion;
  info.registerOffset=0x1000u;info.capabilities=kIOQcomPllCapQueryState|kIOQcomPllCapStart;
  info.accessController=kIOQcomCCGCC;info.accessLocalID=1u;info.domain=kIOQcomDomainCX;
  info.owned=true;info.userClass=NULL;
 }
 uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE { return kIOQcomCCDiagnostic; }
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo *) APPLE_KEXT_OVERRIDE { return kIOReturnNotFound; }
 IOReturn copyClockState(uint32_t,IOQcomClockState *) APPLE_KEXT_OVERRIDE { return kIOReturnNotFound; }
 unsigned copyPllIDs(uint32_t *ids,unsigned max) APPLE_KEXT_OVERRIDE { if(ids&&max)ids[0]=1u; return 1u; }
 IOReturn copyPllInfo(uint32_t id,IOQcomPllInfo *out) APPLE_KEXT_OVERRIDE {
  if(id!=1u||!out)return kIOReturnNotFound; *out=info; return kIOReturnSuccess;
 }
};

static void seedPll1Running(uint32_t mode=0xd0800005u,uint32_t user=0x807u){
 regs[bases[1]+0x1000u]=mode;
 regs[bases[1]+0x1004u]=0x1fu;
 regs[bases[1]+0x1008u]=0x44u;
 regs[bases[1]+0x100cu]=user;
 regs[bases[1]+0x1038u]=1u;
 regs[bases[1]+0x1040u]=0x4000u;
 /* All four candidate RCGs initially off PLL1. */
 regs[bases[1]+0x22bcu]=0u; regs[bases[1]+0x22c0u]=0x0u;      /* AHB on XO */
 regs[bases[1]+0x22a4u]=0x80000000u; regs[bases[1]+0x22a8u]=0x0u;
 regs[bases[1]+0x20c8u]=0u; regs[bases[1]+0x20ccu]=0x100105u; /* MDP on PLL0 */
 regs[bases[1]+0x20e0u]=0x80000000u; regs[bases[1]+0x20e4u]=0x0u;
}

static size_t c508LogPos(const char *needle,size_t from=0){
 for(size_t i=from;i<messages.size();++i)
  if(messages[i].find(needle)!=std::string::npos)return i;
 return std::string::npos;
}

static void c508CheckLogBudget(){
 for(auto &m:messages){
  std::string line=m;
  while(!line.empty()&&(line.back()=='\n'||line.back()=='\r'))line.pop_back();
  assert(line.size()+7u<=254u);
 }
}
'''

c508_main = r'''
int main(){
 const bool dump=getenv("MH2LM_C508_DUMP")&&strcmp(getenv("MH2LM_C508_DUMP"),"1")==0;

 /* ---- 1. Public IOQcomClockPllHandle::stopPll() gate ladder + Trion stop/restart ---- */
 {
  messages.clear();trace.clear();c508ResetHooks();
  RealClockStack cc;cc.start();
  {
  auto *gcc=fixtureAlloc<C508AccessGcc>();
  assert(cc.prov->registerController(gcc)==kIOReturnSuccess);
  auto *fake=fixtureAlloc<C508FakePllCC>();
  assert(cc.prov->registerController(fake)==kIOReturnSuccess);
  IOService diagConsumer;

  /* 1a. Fake controller missing kIOQcomPllCapStop -> capability-absent, 0 stores. */
  IOQcomClockPllHandle *fh=nullptr;
  assert(cc.prov->acquirePll(&diagConsumer,kIOQcomCCDiagnostic,1u,&fh)==kIOReturnSuccess&&fh);
  IOQcomPllStop st={};
  assert(fh->stopPll(&st)==kIOReturnUnsupported&&strcmp(st.detail,"capability-absent")==0&&st.stores==0);

  /* 1b. Supply-absent, supply-unknown, not-owned, access-absent -> all 0 stores. */
  fake->info.capabilities|=kIOQcomPllCapStop;
  fake->info.domain=0;
  assert(fh->stopPll(&st)==kIOReturnNotReady&&strcmp(st.detail,"supply-absent")==0&&st.stores==0);
  fake->info.domain=0x99u;
  assert(fh->stopPll(&st)==kIOReturnUnsupported&&strcmp(st.detail,"supply-unknown")==0&&st.stores==0);
  fake->info.domain=kIOQcomDomainCX;fake->info.owned=false;
  assert(fh->stopPll(&st)==kIOReturnUnsupported&&strcmp(st.detail,"not-owned")==0&&st.stores==0);
  fake->info.owned=true;gcc->enableBit=false;
  assert(fh->stopPll(&st)==kIOReturnNotReady&&strcmp(st.detail,"access-absent")==0&&st.stores==0);
  gcc->enableBit=true;
  /* Owner base default returns owner-unsupported. */
  assert(fh->stopPll(&st)==kIOReturnUnsupported&&strcmp(st.detail,"owner-unsupported")==0&&st.stores==0);
  /* Stale generation after withdrawal -> controller-absent. */
  assert(cc.prov->withdrawController(fake)==kIOReturnSuccess);
  assert(fh->stopPll(&st)==kIOReturnNotReady&&strcmp(st.detail,"controller-absent")==0&&st.stores==0);
  fh->release();fake->release();

  /* 1c. Real IOQcomDispCC disp_cc_pll1 via public handle. */
  IOQcomClockPllHandle *dh=nullptr;
  assert(cc.prov->acquirePll(&diagConsumer,kIOQcomCCDispCC,kIOQcomDispPll1,&dh)==kIOReturnSuccess&&dh);
  IOQcomPllInfo pinfo={};
  assert(dh->copyInfo(&pinfo)==kIOReturnSuccess);
  assert(pinfo.capabilities==(kIOQcomPllCapQueryState|kIOQcomPllCapStart|kIOQcomPllCapStop));

  /* Owner pre-write refusals: FSM, in-reset, not-configured, config-mismatch, already-stopped. */
  seedPll1Running();
  regs[bases[1]+0x1000u]=0xd0900005u; /* FSM_ENA */
  assert(dh->stopPll(&st)==kIOReturnUnsupported&&strcmp(st.stage,"admission")==0&&
         strcmp(st.detail,"fsm-controlled")==0&&st.stores==0&&cc.disp->registerWrites()==0);

  seedPll1Running();
  regs[bases[1]+0x1000u]=0x80800001u; /* RESET_N=0 */
  assert(dh->stopPll(&st)==kIOReturnNotReady&&strcmp(st.detail,"in-reset")==0&&st.stores==0&&cc.disp->registerWrites()==0);

  seedPll1Running();
  regs[bases[1]+0x1004u]=0u; /* L=0 */
  assert(dh->stopPll(&st)==kIOReturnNotReady&&strcmp(st.detail,"not-configured")==0&&st.stores==0&&cc.disp->registerWrites()==0);

  seedPll1Running();
  regs[bases[1]+0x1004u]=0x20u; /* L mismatch */
  assert(dh->stopPll(&st)==kIOReturnUnsupported&&strcmp(st.detail,"config-mismatch")==0&&st.stores==0&&cc.disp->registerWrites()==0);

  /* Already cleanly stopped (with SM8150 sticky bits 30 & 28 still set in STANDBY!) -> 0 stores. */
  seedPll1Running(0x50800004u,0x800u);regs[bases[1]+0x1038u]=0u;
  assert(dh->stopPll(&st)==kIOReturnSuccess&&st.alreadyStopped&&st.stopped&&st.stores==0&&cc.disp->registerWrites()==0);

  /* 1d. ALL FOUR SM8150 candidate RCG child gates (sel=4 and sel=5, plus AHB updatePending). */
  const uint32_t candRoots[4]={0x22bcu,0x22a4u,0x20c8u,0x20e0u};
  for(unsigned ri=0;ri<4u;++ri){
   for(uint32_t sel:{4u,5u}){
    seedPll1Running();
    regs[bases[1]+candRoots[ri]+4u]=(sel<<8)|0xfu;
    assert(dh->stopPll(&st)==kIOReturnBusy&&strcmp(st.stage,"children")==0&&
           strcmp(st.detail,"child-using-pll")==0&&st.blockingRoot==candRoots[ri]&&
           st.blockingSel==sel&&st.stores==0&&cc.disp->registerWrites()==0);
   }
  }
  seedPll1Running();
  c508AhbUpdateStuck=true;
  regs[bases[1]+0x22bcu]=0x11u; /* AHB update pending while sel=0 */
  assert(dh->stopPll(&st)==kIOReturnBusy&&strcmp(st.stage,"children")==0&&
         strcmp(st.detail,"child-update-pending")==0&&st.blockingRoot==0x22bcu&&
         st.stores==0&&cc.disp->registerWrites()==0);
  c508AhbUpdateStuck=false;

  /* 1e. Real 3-store Trion stop (3 unlock polls, sticky bits 30/28 preserved, USER_CTL 0x800 preserved)
   *     followed immediately by C5-07 startPll() from configured STANDBY! */
  seedPll1Running(0xd0800005u,0x807u);
  c508Pll1UnlockDelay=3;
  uint64_t wBefore=cc.disp->registerWrites();
  size_t trBefore=trace.size();
  assert(dh->stopPll(&st)==kIOReturnSuccess);
  assert(st.stopped&&st.outputDisabled&&!st.alreadyStopped&&!st.timedOut&&!st.uncertain);
  assert(st.stores==3u&&st.polls==3u&&cc.disp->registerWrites()==wBefore+3u);
  assert(st.beforeMode==0xd0800005u&&(st.afterMode&0x80000001u)==0u&&(st.afterMode&0x4u)==0x4u);
  assert(st.beforeOpmode==1u&&st.afterOpmode==0u);
  assert(st.beforeUser==0x807u&&st.afterUser==0x800u); /* upper bit 0x800 preserved! */
  assert(regs[bases[1]+0x1004u]==0x1fu&&regs[bases[1]+0x1008u]==0x44u&&regs[bases[1]+0x1040u]==0x4000u);
  /* Verify exact write order: 0x1000 (MODE) -> 0x100c (USER_CTL) -> 0x1038 (OPMODE). */
  std::vector<uint32_t> pllOffs;
  for(size_t i=trBefore;i<trace.size();++i)
   if(trace[i].write&&trace[i].addr>=bases[1]+0x1000u&&trace[i].addr<bases[1]+0x1044u)
    pllOffs.push_back((uint32_t)(trace[i].addr-bases[1]));
  assert(pllOffs.size()==3u&&pllOffs[0]==0x1000u&&pllOffs[1]==0x100cu&&pllOffs[2]==0x1038u);

  /* Immediately restart via C5-07 startPll() from configured STANDBY (with sticky bits 30/28!). */
  IOQcomPllStart sta={};
  assert(dh->startPll(&sta)==kIOReturnSuccess);
  assert(sta.started&&sta.locked&&sta.outputEnabled&&!sta.partial&&sta.stores==3u&&sta.polls>=1u);
  assert(sta.configuredHz==600000000ULL&&(sta.afterMode&0x80000005u)==0x80000005u);
  assert(sta.afterOpmode==1u&&sta.afterUser==0x807u);
  assert(cc.disp->registerWrites()==wBefore+6u);

  /* 1f. Unlock timeout -> latches fPllPartial/uncertain, NO rollback, subsequent stop/start refused! */
  seedPll1Running(0xd0800005u,0x807u);
  c508Pll1UnlockStuck=true;
  assert(dh->stopPll(&st)==kIOReturnNotReady&&st.timedOut&&st.uncertain&&!st.stopped);
  assert(st.stores==3u&&st.polls==100u&&strcmp(st.stage,"stop-wait")==0&&strcmp(st.detail,"unlock-timeout")==0);
  assert(regs[bases[1]+0x1038u]==0u); /* NO rollback to RUN! */
  c508Pll1UnlockStuck=false;
  uint64_t wLatched=cc.disp->registerWrites();
  assert(dh->stopPll(&st)==kIOReturnBusy&&strcmp(st.detail,"partial-start-latched")==0&&st.stores==0&&cc.disp->registerWrites()==wLatched);
  assert(dh->startPll(&sta)==kIOReturnBusy&&strcmp(sta.detail,"partial-start-latched")==0&&sta.stores==0&&cc.disp->registerWrites()==wLatched);

  dh->release();
  assert(cc.prov->withdrawController(gcc)==kIOReturnSuccess);
  gcc->release();
  }
  cc.stop();
  c508CheckLogBudget();
 }

 /* ---- 2. Verify global-disable & output-disable readback failure latches uncertain ---- */
 for(int modeFail=0;modeFail<2;++modeFail){
  messages.clear();trace.clear();c508ResetHooks();
  RealClockStack cc;cc.start();
  seedPll1Running(0xd0800005u,0x807u);
  if(modeFail==0)c508Pll1GlobalStuck=true;else c508Pll1UserStuck=true;
  SweetDispPllStopOp sop={};
  assert(sweet_disp_pll_door_stop(kSweetDispPll1,&sop)==kIOReturnIOError&&sop.uncertain&&!sop.stopped);
  assert(strcmp(sop.detail,modeFail==0?"global-disable-verify-failed":"output-disable-verify-failed")==0);
  c508ResetHooks();
  assert(sweet_disp_pll_door_stop(kSweetDispPll1,&sop)==kIOReturnBusy&&strcmp(sop.detail,"partial-start-latched")==0&&sop.stores==0);
  cc.stop();
  c508CheckLogBudget();
 }

 /* ---- 3. Full-stack SweetMDSS + IOQcomDispCC + IOQcomClockProvider + 5 real doors:
  *         warm boot -> parkCorePll1() (AHB->XO + PLL1 stop) -> parked invariants ->
  *         unparkCorePll1() (PLL1 C5-07 restart + AHB->PLL1 75MHz) -> coreReady() ---- */
 {
  messages.clear();trace.clear();c508ResetHooks();offPLLs=2;
  RealClockStack cc;cc.start();
  assert(sweet_disp_pll_door_can_stop());
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&h.m->coreReady());
   assert(h.m->fCorePll1StopCapable&&!h.m->fCorePll1Parked);
   /* Software latch invariant: even while hardware regs are still running,
    * fCorePll1Parked==true MUST make coreReady() return false. */
   h.m->fCorePll1Parked=true;
   assert(!h.m->coreReady());
   h.m->fCorePll1Parked=false;
   assert(h.m->coreReady());
   assert(cc.disp->registerWrites()==27u);
   assert(h.m->fCorePllDirectWrites[1]==0u&&h.m->fCoreRootDirectWrites[0]==0u);

   /* Put SweetMDSS into the exact post-SupplyPark parked state (operation=2 end). */
   regs[h.m->dp_intf1+0x288u]&=~(1u<<20); /* TE off */
   regs[h.m->dp_intf1+0x2b4u]=0u;         /* autorefresh off */
   regs[h.m->dp_dsi+0x8u]&=~6u;           /* DSI idle */
   h.m->fIrqState=SweetMDSS::IrqIdle;
   h.m->fManagedState=SweetMDSS::ManagedParked;
   h.m->fManagedClock=0;h.m->fManagedBandwidth=0;h.m->fManagedToken=0;
   h.m->fManagedRails=12u;
   h.m->fLifecycle.operation=SweetPanelDisplayOff;
   h.m->fLifecycle.phase=SweetPanelSupplyPark;
   h.m->fLifecycle.resourcesParked=true;
   h.m->fLifecycle.linkPoweredDown=true;
   h.m->fLifecycle.panelVotesParked=true;
   h.m->fLifecycle.panelReleasedMask=3u;
   h.m->fLifecycle.resetHeldLow=true;
   h.m->fLinkPhase=SweetMDSS::LinkDormant;
   h.m->fHostPhase=SweetMDSS::HostDormant;
   regs[bases[1]+0x1000u]=0xd0800005u; /* real SM8150 PLL1 running word */
   regs[bases[1]+0x100cu]=0x807u;

   /* 3a. Orphan root 0x20e0 selecting PLL1 refuses park after AHB->XO? Wait:
    *     test child refusal directly before parking, then restore 0x20e0. */
   regs[bases[1]+0x20e4u]=(4u<<8); /* orphan root selecting PLL1_OUT_MAIN */
   uint64_t wPreRefuse=cc.disp->registerWrites();
   assert(h.m->parkCorePll1()==kIOReturnBusy);
   /* AHB switched to XO (+2 writes), but PLL1 stop refused with 0 PLL stores! */
   assert(!h.m->fCorePll1Parked&&cc.disp->registerWrites()==wPreRefuse+2u);
   assert((regs[bases[1]+0x1000u]&0x80000005u)==0x80000005u&&regs[bases[1]+0x1038u]==1u);
   /* Restore AHB back to 75 MHz and clear orphan root to test clean park! */
   regs[bases[1]+0x20e4u]=0u;
   assert(h.m->switchAhbRcgSync(kSweetDispRcgSelPll1Main,75000000ULL,nullptr)==kIOReturnSuccess);
   assert(h.m->coreReady());

   /* 3b. Clean parkCorePll1(): AHB 75->19.2 MHz (+2) then PLL1 3-store stop (+3). */
   messages.clear();
   uint64_t wPark0=cc.disp->registerWrites();
   c508Pll1UnlockDelay=2;
   assert(h.m->parkCorePll1()==kIOReturnSuccess);
   assert(h.m->fCorePll1Parked);
   assert(cc.disp->registerWrites()==wPark0+5u);
   assert(h.m->fCorePllDirectWrites[1]==0u&&h.m->fCoreRootDirectWrites[0]==0u);
   /* Active coreReady() and default clockPrerequisites() MUST be false while parked,
    * while coreReadyParked(), explicitly parked clockPrerequisites(), and the real
    * wake-admission gate managedRetainedResources() MUST succeed (0197 regression). */
   assert(!h.m->coreReady());
   assert(h.m->coreReadyParked());
   assert(!h.m->clockPrerequisites());
   assert(h.m->clockPrerequisites(SweetMDSS::ClockSilent,true));
   /* Mirror exact post-complete-operation=2 parked state seen on wake admission. */
   h.m->fLifecycle.phase=SweetPanelComplete;
   h.m->fLifecycleParked=true;
   h.m->fLifecycleLineage=true;
   h.m->fLifecycleLinkCycle=true;
   h.m->fLifecycleDataParking=true;
   h.m->fLifecycleSupplyCycle=true;
   h.m->fLinkSuspendedMask=h.m->linkParkedMask();
   for(unsigned bi=3u;bi<=6u;++bi){
    regs[bases[1]+mdssClockBranches[bi].cbcr]=0x80000000u; /* CBCR_OFF while dormant */
    h.m->fClockReferences[bi]=1u;
   }
   regs[bases[1]+0x2098u]=0x80000000u;
   regs[bases[1]+0x2110u]=0x80000000u;
   regs[h.m->dp_dsi+0x110u]&=~(1u<<24);
   /* Provide a valid held config-only NoC lease for managedConfigHeld(). */
   h.m->fManagedConfigBandwidth=999ULL;
   h.m->fNoCLeases[0].active=true;
   h.m->fNoCLeases[0].status.token=999ULL;
   h.m->fNoCLeases[0].status.state=SweetNoCHeld;
   h.m->fNoCLeases[0].status.result=kIOReturnSuccess;
   h.m->fNoCLeases[0].status.uncertain=false;
   h.m->fNoCLeases[0].vote={};
   h.m->fNoCLeases[0].vote.registerPeak=300000000ULL;
   /* Release non-boot DSI clock leases and recompute exact fClockReferences[]. */
   for(unsigned bi=0u;bi<SweetClockCount;++bi) h.m->fClockReferences[bi]=0u;
   for(unsigned si=0;si<SweetMDSS::ClockLeaseSlots;++si){
    if(h.m->fClockLeases[si].token&&h.m->fClockLeases[si].token!=h.m->fClockBootToken)
     h.m->fClockLeases[si].state=SweetClockReleased;
    if(h.m->fClockLeases[si].state==SweetClockHeld)
     for(unsigned bi=0u;bi<SweetClockCount;++bi)
      if(h.m->fClockLeases[si].mask&(1u<<bi)) h.m->fClockReferences[bi]++;
   }
   h.m->fPanelDSIClock=0;h.m->fMdpClock=0;
   h.m->fDisplayClientState=SweetMDSS::ClientsOff;
   assert(h.m->lifecycleLinkAccessible());
   assert(h.m->displayClientsValid());
   assert(h.m->lifecyclePanelRailsValid());
   assert(h.m->managedConfigHeld());
   assert(h.m->linkDormantConfiguration());
   assert(h.m->managedRetainedResources());
   SweetScanoutSnapshot snap={};
   assert(SweetMDSS::scanoutInspectAction(h.m,&snap,nullptr,nullptr,nullptr)==kIOReturnSuccess);
   assert((regs[bases[1]+0x22c0u]&0x10371fu)==0x0u);
   assert((regs[bases[1]+0x1000u]&0x80000001u)==0u&&(regs[bases[1]+0x1000u]&0x4u)==0x4u);
   assert(regs[bases[1]+0x1038u]==0u&&(regs[bases[1]+0x100cu]&0x7u)==0u);
   assert(regs[bases[1]+0x100cu]==0x800u);

   /* 3c. Clean unparkCorePll1(): PLL1 C5-07 3-store restart (+3) then AHB 19.2->75 MHz (+2). */
   uint64_t wUnpark0=cc.disp->registerWrites();
   assert(h.m->unparkCorePll1()==kIOReturnSuccess);
   assert(!h.m->fCorePll1Parked);
   assert(cc.disp->registerWrites()==wUnpark0+5u);
   assert(h.m->coreReady()&&!h.m->coreReadyParked());
   assert((regs[bases[1]+0x22c0u]&0x10371fu)==0x40fu);
   assert((regs[bases[1]+0x1000u]&0x80000005u)==0x80000005u&&regs[bases[1]+0x1038u]==1u);
   assert(regs[bases[1]+0x100cu]==0x807u);
   assert(h.m->fCorePllDirectWrites[1]==0u&&h.m->fCoreRootDirectWrites[0]==0u);

   if(dump){
    for(auto &m:messages){
     if(m.find("phase=pll-stop ")!=std::string::npos||
        m.find("phase=pll-restart ")!=std::string::npos||
        m.find("phase=rcg-program ")!=std::string::npos||
        m.find("phase=rcg-update ")!=std::string::npos||
        m.find("SWEET MDSS CORE: pll1-park ")!=std::string::npos)
      fputs(m.c_str(),stderr);
    }
   }
   /* Verify exact ordered C5-08 product rows! */
   size_t pProg1=c508LogPos("SWEET CLOCK: planID=C6 resource=cc2:0x6 consumer=SweetMDSS phase=rcg-program result=0 root=0 cfg-off=0x22c0 before=0x40f want=0 sel=0 div=0 hz=19200000 stores=1 ");
   size_t pUpd1=c508LogPos("SWEET CLOCK: planID=C6 resource=cc2:0x6 consumer=SweetMDSS phase=rcg-update result=0 root=0 cmd-off=0x22bc before=0x10 want=0x11 stores=1 ");
   size_t pStop=c508LogPos("SWEET CLOCK: planID=C5 resource=cc2:0x4 consumer=SweetMDSS phase=pll-stop result=0 stage=stop-wait detail=pll-stopped ");
   size_t mStop=c508LogPos("SWEET MDSS CORE: pll1-park op=stop ahb-sel=0 ahb-hz=19200000 ");
   size_t pRest=c508LogPos("SWEET CLOCK: planID=C5 resource=cc2:0x4 consumer=SweetMDSS phase=pll-restart result=0 stage=output detail=pll-started ");
   size_t pProg2=c508LogPos("SWEET CLOCK: planID=C6 resource=cc2:0x6 consumer=SweetMDSS phase=rcg-program result=0 root=0 cfg-off=0x22c0 before=0 want=0x40f sel=4 div=15 hz=75000000 stores=1 ");
   size_t pUpd2=c508LogPos("SWEET CLOCK: planID=C6 resource=cc2:0x6 consumer=SweetMDSS phase=rcg-update result=0 root=0 cmd-off=0x22bc before=0x10 want=0x11 stores=1 ",pProg2);
   size_t mRest=c508LogPos("SWEET MDSS CORE: pll1-park op=restart ahb-sel=4 ahb-hz=75000000 ");
   assert(pProg1!=std::string::npos&&pProg1<pUpd1&&pUpd1<pStop&&pStop<mStop);
   assert(mStop<pRest&&pRest<pProg2&&pProg2<pUpd2&&pUpd2<mRest);
   c508CheckLogBudget();

   /* 3d. Re-park cleanly, then withdraw IOQcomDispCC: unparkCorePll1() MUST fail closed! */
   assert(h.m->parkCorePll1()==kIOReturnSuccess&&h.m->fCorePll1Parked);
   cc.stopDispCC();
   assert(h.m->unparkCorePll1()==kIOReturnNotReady&&h.m->fCorePll1Parked);
   assert(h.m->fCorePllDirectWrites[1]==0u&&h.m->fCoreRootDirectWrites[0]==0u);
  }
  cc.stop();
 }

 /* ---- 4. Withdrawing IOQcomDispCC BEFORE parkCorePll1() fails closed (zero fallback) ---- */
 {
  messages.clear();trace.clear();c508ResetHooks();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   assert(h.m->fCorePll1StopCapable);
   h.m->fManagedState=SweetMDSS::ManagedParked;
   h.m->fManagedClock=0;h.m->fManagedBandwidth=0;h.m->fManagedToken=0;
   h.m->fManagedRails=12u;
   h.m->fLifecycle.resourcesParked=true;h.m->fLifecycle.linkPoweredDown=true;
   h.m->fLifecycle.panelVotesParked=true;h.m->fLifecycle.panelReleasedMask=3u;
   h.m->fLifecycle.resetHeldLow=true;
   cc.stopDispCC();
   assert(h.m->parkCorePll1()==kIOReturnNotReady&&!h.m->fCorePll1Parked);
   assert(h.m->fCorePllDirectWrites[1]==0u&&h.m->fCoreRootDirectWrites[0]==0u);
  }
  cc.stop();
 }

 printf("PASS: C5-08 disp_cc_pll1 controlled stop, 4-root child gate, sticky STANDBY restart, and SweetMDSS park/unpark\n");
 return 0;
}
'''

full_cpp = (
    prelude + '\n' +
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
    c508_extra + '\n' +
    c508_main
)

with tempfile.TemporaryDirectory(prefix='mh2lm-c508-pll-stop-') as td:
    td_path = Path(td)
    src = td_path / 'test.cpp'
    exe = td_path / 'test'
    src.write_text(full_cpp)
    cxx = os.environ.get('CXX', 'clang++-19')
    cmd = [
        cxx, '-std=c++17', '-pthread', '-g', '-O1',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
        str(src), '-o', str(exe),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout + r.stderr)
        sys.exit(r.returncode)
    run_env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0',
                   UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    r2 = subprocess.run([str(exe)], env=run_env, capture_output=True, text=True, timeout=60)
    sys.stdout.write(r2.stdout)
    sys.stderr.write(r2.stderr)
    sys.exit(r2.returncode)
