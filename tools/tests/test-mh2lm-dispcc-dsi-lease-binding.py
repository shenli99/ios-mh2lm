#!/usr/bin/env python3
"""C6-04 end-to-end DSI0 consumer clock-lease migration test:
real IOQcomClockProvider + real IOQcomDispCC + all five real doors (Branch,
PLL, RCG, Domain, ClockLease) + real SweetMDSS (SweetMDSSLink.inc +
SweetMDSSCore.inc + SweetMDSSClock.inc + SweetMDSSDSI.inc +
SweetMDSSResources.inc + SweetMDSSLifecycle.inc).

No fixture doors are substituted: IOQcomClockProvider::start() publishes the
real SweetClockLeaseDoor, IOQcomDispCC::start() publishes all four real DISPCC
doors and registers as controller cc2:0x0, and SweetMDSS acquires all runtime
DSI0 leases (dsi0-managed, dsi0-panel, dsi0-xfer) exclusively through the
unified clock-provider entry with 7 real IOQcomClockHandle bindings and zero
fallback to local token minting.

Usage: test-mh2lm-dispcc-dsi-lease-binding.py EXTRACTED_XNU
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

# ---- Static source-level C6-04 invariants ----
clock_inc = (arm / 'SweetMDSSClock.inc').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
disp_h = (arm / 'IOQcomDispCC.h').read_text()
prov_cpp = (arm / 'IOQcomClock.cpp').read_text()
prov_h = (arm / 'IOQcomClock.h').read_text()
lease_h = (arm / 'SweetClockLeaseDoor.h').read_text()
lease_cpp = (arm / 'SweetClockLeaseDoor.cpp').read_text()

# 1. SweetClockLeaseDoor.h defines DSI0 constants, local IDs, and door router.
for sym in (
    'kSweetClockLeaseControllerDispCC', '= 2u',
    'kSweetClockLeaseDsiMask', '= 0x7fu',
    'kSweetClockLeaseDsiCount', '= 7u',
    'kSweetClockLeaseTokenBase = 0x10000ULL',
    'kSweetDispClockLocalAhb',
    'kSweetDispClockLocalMdp',
    'kSweetDispClockLocalVsync',
    'kSweetDispClockLocalEsc0',
    'kSweetDispClockLocalByte0',
    'kSweetDispClockLocalByte0Intf',
    'kSweetDispClockLocalPclk0',
    'sweet_clock_lease_door_publish',
    'sweet_clock_lease_door_withdraw',
    'sweet_clock_lease_door_bind',
    'sweet_clock_lease_door_unbind',
    'sweet_clock_lease_door_acquire',
    'sweet_clock_lease_door_release',
    'sweet_clock_lease_door_validate',
):
    assert sym in lease_h, f'missing {sym} in SweetClockLeaseDoor.h'

# 2. IOQcomDispCC ownsHandoffClock() only admits the 7 non-voted DSI0 branches,
#    and preserves the single volatile device store invariant.
assert 'ownsHandoffClock(uint32_t localID) const' in disp_h
assert 'IOQcomDispCC::ownsHandoffClock(uint32_t localID) const' in disp_cpp
assert 'if (!dispHandoffBranches[i].voted&&dispHandoffBranches[i].localID==localID)' in disp_cpp
assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10

# 3. IOQcomClock.cpp performs zero MMIO writes, keeps stop() deadlock-free,
#    and logs C6-04 dsi-bind / dsi-lease-acquire / dsi-lease-release rows.
assert 'volatile uint32_t' not in prov_cpp
for sym in (
    'IOQcomClockProvider::acquireClockHandle(',
    'IOQcomClockProvider::bindConsumerClockGroup(',
    'IOQcomClockProvider::unbindConsumerClockGroup(',
    'IOQcomClockProvider::acquireConsumerLease(',
    'IOQcomClockProvider::releaseConsumerLease(',
    'IOQcomClockProvider::validateConsumerLease(',
    'phase=dsi-bind',
    'phase=dsi-lease-acquire',
    'phase=dsi-lease-release',
    'publishClockLeaseDoor();',
    'withdrawClockLeaseDoor();',
    'consumerLeaseForget(',
):
    assert sym in prov_cpp, f'missing {sym} in IOQcomClock.cpp'
stop_idx = prov_cpp.index('void IOQcomClockProvider::stop(')
stop_end = prov_cpp.index('void IOQcomClockProvider::free(', stop_idx)
stop_body = prov_cpp[stop_idx:stop_end]
assert stop_body.index('withdrawClockLeaseDoor();') < stop_body.index('IOLockLock(fLock);')
assert stop_body.index('IOLockUnlock(fLock);') < stop_body.index('OSSafeReleaseNULL(deadHandles[i])')

# 4. SweetMDSSClock.inc routes all 3 runtime DSI0 lease roles through
#    SweetClockLeaseDoor with zero local fallback; MDP (client==2) & RSC untouched.
for sym in (
    'IOReturn SweetMDSS::ensureDsiClockBinding(void)',
    'sweet_clock_lease_door_bind(',
    'sweet_clock_lease_door_unbind(',
    'sweet_clock_lease_door_acquire(',
    'sweet_clock_lease_door_release(',
    'sweet_clock_lease_door_validate(',
    'dsi0-managed',
    'dsi0-panel',
    'dsi0-xfer',
):
    assert sym in clock_inc, f'missing {sym} in SweetMDSSClock.inc'
# Ensure retainDSITransferClock never increments fClockNextToken.
xfer_idx = clock_inc.index('bool SweetMDSS::retainDSITransferClock(void)')
xfer_end = clock_inc.index('bool SweetMDSS::releaseDSITransferClock(void)', xfer_idx)
assert '++fClockNextToken' not in clock_inc[xfer_idx:xfer_end]

# ---- Build combined end-to-end harness on top of test-mh2lm-dsi-link.py ----
here = Path(__file__).resolve().parent
link_script = here / 'test-mh2lm-dsi-link.py'
link_ns = {'__file__': str(link_script), '__name__': 'c604_link_fixture'}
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

# Model CBCR CLK_OFF transitions for all 7 DSI0 branches (0..6).
prelude = prelude.replace(
    'if(b==bases[1]&&(o==0x2004||o==0x2028||o==0x202c)){',
    'if(b==bases[1]&&(o==0x2080||o==0x200c||o==0x2024||o==0x2038||o==0x2004||o==0x2028||o==0x202c)){',
    1)

# Disable ALL FIVE fixture doors in Harness so ONLY real IOQcomClockProvider &
# real IOQcomDispCC own them!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-04 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-04 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-04 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-04 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-04 test uses real IOQcomClockProvider */')
assert helpers.count('C6-04 test uses real IOQcomDispCC') == 4
assert helpers.count('C6-04 test uses real IOQcomClockProvider') == 1
helpers = helpers.replace(
    'assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());',
    'assert(!rawBlocks&&subscriptions.empty()); /* real provider/dispcc own objects until cc.stop() */')

clock_header = re.sub(r'^#include.*\n', '', prov_h, flags=re.M)
for cls in ('IOQcomClockHandle : public OSObject',
            'IOQcomClockDomainHandle : public OSObject',
            'IOQcomClockPllHandle : public OSObject',
            'IOQcomClockProvider : public IOService'):
    clock_header = clock_header.replace('class ' + cls + ' {', 'struct ' + cls + ' {')
clock_header = re.sub(r'^\s*(private|protected):\s*$', 'public:', clock_header, flags=re.M)
clock_source = '#undef super\n' + re.sub(r'^#include.*\n', '', prov_cpp, flags=re.M)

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
static size_t logPos(const std::string&needle,size_t from=0){
 for(size_t i=from;i<messages.size();++i)if(messages[i].find(needle)!=std::string::npos)return i;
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
struct RealClockStack {
 IOService *pn=nullptr,*dn=nullptr;
 IOQcomClockProvider *prov=nullptr;
 IOQcomDispCC *disp=nullptr;
 bool provStarted=false, dispStarted=false;
 void startProvider(){
  pn=clockProvNub();prov=fixtureAlloc<IOQcomClockProvider>();assert(prov->start(pn));
  provStarted=true;
 }
 void startDispCC(){
  dn=dispCCNode();disp=fixtureAlloc<IOQcomDispCC>();assert(disp->start(dn));
  dispccNub=false;dispStarted=true;
 }
 void start(){ startProvider(); startDispCC(); }
 void stopDispCC(){
  if(!dispStarted)return;
  disp->stop(dn);
  assert(sweet_disp_domain_door()==nullptr);
  assert(sweet_disp_rcg_door()==nullptr);
  assert(sweet_disp_pll_door()==nullptr);
  assert(sweet_disp_branch_door()==nullptr);
  disp->release();dropNub(dn);
  disp=nullptr;dn=nullptr;dispStarted=false;
 }
 void stopProvider(){
  if(!provStarted)return;
  prov->stop(pn);
  assert(sweet_clock_lease_door()==nullptr);
  prov->release();dropNub(pn);
  prov=nullptr;pn=nullptr;provStarted=false;
 }
 void stop(){
  stopDispCC();
  stopProvider();
  assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());
 }
 ~RealClockStack(){stop();}
};
static void initNaturalRegs(){
 regs[bases[1]+0x3000]=0xf822f000u;
 regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
 regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
 regs[bases[1]+0x22bc]=0;regs[bases[1]+0x22c0]=1;
 regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
 regs[bases[1]+0x2028]=0x1u;
 regs[bases[1]+0x202c]=0x1u;
 regs[bases[1]+0x2004]=0x1u;
}
static void checkLogBudget(){
 for(auto&m:messages){
  if(m.find("SWEET CLOCK:")!=std::string::npos||
     m.find("SWEET MDSS CLOCK:")!=std::string::npos||
     m.find("SWEET MDSS CLIENT CLOCK:")!=std::string::npos||
     m.find("SWEET MDSS DSI CLOCK:")!=std::string::npos){
   assert(m.size()+7<=254);
  }
 }
}
static void runDcsAck(Harness&h){
 /* Ensure DSI command-mode FIFO/IRQ registers look idle/acked for real dcsWrite(). */
 regs[bases[5]+0x04]=0x103u;   /* DSI_CTRL: EN + CMD_MODE_EN + CLK_EN */
 regs[bases[5]+0x08]=0u;       /* DSI_STATUS: idle */
 regs[bases[5]+0x0c]=0u;       /* DSI_FIFO_STATUS: empty */
 regs[bases[5]+0x110]=0x1u;    /* DSI_INT_CTRL: CMD_MODE_DMA_DONE_STAT */
 (void)h;
}

int main(){
 const bool dump=getenv("MH2LM_C604_DUMP")&&strcmp(getenv("MH2LM_C604_DUMP"),"1")==0;

 /* ---- 1. 0186-shaped natural boot + brightness + panel OFF/ON DCS ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  assert(sweet_clock_lease_door()!=nullptr);
  assert(cc.disp->registerWrites()==0);
  assert(cc.prov->fHandles==0);
  /* Verify ownsHandoffClock() strictly admits only the 7 DSI0 branches. */
  const uint32_t dsiIds[7]={7u,1u,8u,9u,10u,11u,12u};
  for(uint32_t id:dsiIds)assert(cc.disp->ownsHandoffClock(id));
  assert(!cc.disp->ownsHandoffClock(5u));  /* voted non-GDSC AHB is not a DSI0 branch */
  assert(!cc.disp->ownsHandoffClock(0u));
  assert(!cc.disp->ownsHandoffClock(2u));
  assert(!cc.disp->ownsHandoffClock(99u));

  {
   Harness h;
   initNaturalRegs();
   /* Before managed scanout begins, only early fClockBootToken=1 exists. */
   assert(h.m->fClockBootToken==1u);
   assert(h.m->fDsiClockBinding==0u);
   assert(cc.prov->fHandles==0u);

   h.begin();
   h.finish();
   assert(h.m->coreReady());
   assert(h.m->fLinkPhase==SweetMDSS::LinkReady);
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());

   /* All 7 DSI0 branches bound into 7 real IOQcomClockHandle objects! */
   assert(h.m->fDsiClockBinding==1u);
   assert(h.m->fDsiClockGeneration==1u);
   assert(cc.prov->fHandles==7u);
   /* Managed DSI0 token came exclusively from IOQcomClockProvider (> 0x10000). */
   assert(h.m->fManagedClock==kSweetClockLeaseTokenBase+1u);
   assert(h.m->fManagedClock==65537ULL);
   /* Panel DSI0 client prepare -> MDP local start -> post-enable DSI release,
    * matching the exact 0186 boot takeover sequence! */
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(h.m->retainDisplayClient(1,false));
    h.m->fDisplayClientState=SweetMDSS::ClientsPreparing;
    h.m->publishDisplayClients("prepare DSI held; hardware readiness required");
    assert(h.m->fPanelDSIClock==65538ULL);
    assert(h.m->retainDisplayClient(2,false));
    h.m->publishDisplayClients("MDP held before pipeline/IRQ/kickoff; autorefresh retains vote");
    assert(h.m->fMdpClock==3ULL); /* small local token (< 65536), C6-05 untouched */
    assert(h.m->releaseDisplayClient(1));
    h.m->fDisplayClientState=SweetMDSS::ClientsActive;
    h.m->publishDisplayClients("post-enable DSI released; MDP owns continuous scan");
    assert(h.m->fPanelDSIClock==0u&&h.m->fMdpClock==3ULL);
   }
   assert(cc.disp->registerWrites()==25u);
   for(unsigned i=0;i<=7;++i)assert(h.m->fClockDirectWrites[i]==0u);

   /* Brightness DCS transfer via real acquireDSITransfer/releaseDSITransfer +
    * setBrightness/setPanelPower: acquires & releases dsi0-xfer (token=65539)
    * via IOQcomClockProvider, zero extra DISPCC MMIO writes! */
   runDcsAck(h);
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    assert(h.m->prepareDSICommandBuffer()==kIOReturnSuccess);
    h.m->fDsiDisplayEngine=true;
    assert(h.m->acquireDSITransfer());
    assert(h.m->fDsiTransferClock==65539ULL&&h.m->dsiTransferClockReady());
    assert(h.m->releaseDSITransfer());
    assert(h.m->fDsiTransferClock==0u);
    /* Re-clear fLifecycleLineage for direct legacy DCS brightness/panel power check
     * (whose hardware FIFO regs are already mocked in runDcsAck). */
    h.m->fLifecycleLineage=false;
   }
   assert(h.m->setBrightness(0x3ffu)==kIOReturnSuccess);
   assert(h.m->setPanelPower(false)==kIOReturnSuccess);
   assert(h.m->setPanelPower(true)==kIOReturnSuccess);
   assert(h.m->fDsiTransferClock==0u);
   assert(h.m->fManagedClock==65537ULL);
   assert(cc.disp->registerWrites()==25u);

   /* Verify exact ordered C6-04 log trajectory! */
   size_t pBind=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x7 consumer=SweetMDSS phase=dsi-bind result=0 binding=1 generation=1 handles=7 mask=0x7f first-handle=");
   size_t mBind=logPos("SWEET MDSS CLOCK: dsi-bind owner=IOQcomClockProvider binding=1 generation=1 handles=7 mask=0x7f first-handle=");
   size_t pMan=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x7 consumer=SweetMDSS phase=dsi-lease-acquire result=0 role=dsi0-managed token=65537 generation=1 mask=0x7f holders=1 handles=7");
   size_t mMan=logPos("SWEET MDSS CLOCK: dsi-lease role=dsi0-managed op=acquire token=65537 owner=IOQcomClockProvider generation=1 holders=1 mask=0x7f");
   size_t pPanAcq=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x7 consumer=SweetMDSS phase=dsi-lease-acquire result=0 role=dsi0-panel token=65538 generation=1 mask=0x7f holders=2 handles=7");
   size_t mPanAcq=logPos("SWEET MDSS CLOCK: dsi-lease role=dsi0-panel op=acquire token=65538 owner=IOQcomClockProvider generation=1 holders=2 mask=0x7f");
   size_t mCliPrep=logPos("SWEET MDSS CLIENT CLOCK: prepare DSI held; hardware readiness required state=1 dsi=65538 mdp=0");
   size_t mMdpRet=logPos("SWEET MDSS CLIENT CLOCK: MDP held before pipeline/IRQ/kickoff; autorefresh retains vote state=1 dsi=65538 mdp=3");
   size_t pPanRel=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x7 consumer=SweetMDSS phase=dsi-lease-release result=0 role=dsi0-panel token=65538 generation=1 mask=0x7f holders=1");
   size_t mPanRel=logPos("SWEET MDSS CLOCK: dsi-lease role=dsi0-panel op=release token=65538 owner=IOQcomClockProvider generation=1 holders=1 mask=0x7f");
   size_t mCliPost=logPos("SWEET MDSS CLIENT CLOCK: post-enable DSI released; MDP owns continuous scan state=2 dsi=0 mdp=3");
   size_t pXferAcq=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x7 consumer=SweetMDSS phase=dsi-lease-acquire result=0 role=dsi0-xfer token=65539 generation=1 mask=0x7f holders=2 handles=7");
   size_t mXferAcq=logPos("SWEET MDSS CLOCK: dsi-lease role=dsi0-xfer op=acquire token=65539 owner=IOQcomClockProvider generation=1 holders=2 mask=0x7f");
   size_t mDsiAcq=logPos("SWEET MDSS DSI CLOCK: acquired token=65539 mask=0x7f");
   size_t pXferRel=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x7 consumer=SweetMDSS phase=dsi-lease-release result=0 role=dsi0-xfer token=65539 generation=1 mask=0x7f holders=1");
   size_t mXferRel=logPos("SWEET MDSS CLOCK: dsi-lease role=dsi0-xfer op=release token=65539 owner=IOQcomClockProvider generation=1 holders=1 mask=0x7f");
   size_t mDsiRel=logPos("SWEET MDSS DSI CLOCK: released token=65539 after command idle");
   assert(pBind!=std::string::npos&&pBind<mBind&&mBind<pMan&&pMan<mMan);
   assert(mMan<pPanAcq&&pPanAcq<mPanAcq&&mPanAcq<mCliPrep&&mCliPrep<mMdpRet);
   assert(mMdpRet<pPanRel&&pPanRel<mPanRel&&mPanRel<mCliPost&&mCliPost<pXferAcq&&pXferAcq<mXferAcq&&mXferAcq<mDsiAcq);
   assert(mDsiAcq<pXferRel&&pXferRel<mXferRel&&mXferRel<mDsiRel);
   /* No warnings or errors on any C6-04 path. */
   for(auto&m:messages){
    assert(m.find("SWEET MDSS CLOCK: dsi-bind result=") == std::string::npos);
    assert(m.find("SWEET MDSS CLOCK: dsi-lease role=") == std::string::npos ||
           m.find("result=") == std::string::npos);
   }
   checkLogBudget();
   if(dump){
    for(auto&m:messages){
     if(m.find("phase=dsi-bind")!=std::string::npos||
        m.find("phase=dsi-lease-")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: dsi-bind")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: dsi-lease")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: token=65537")!=std::string::npos||
        m.find("SWEET MDSS CLIENT CLOCK:")!=std::string::npos||
        m.find("SWEET MDSS DSI CLOCK:")!=std::string::npos)
      fputs(m.c_str(),stderr);
    }
   }
  }
  /* After SweetMDSS::stop(), stopLocalClocks() unbound DSI0 and released all 7 handles! */
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 2. OFF/ON lifecycle, cancel/pause, and quiet-cap regression ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   uint64_t origManaged=h.m->fManagedClock;
   assert(origManaged==65537ULL);
   uint64_t writesBefore=cc.disp->registerWrites();

   /* Exercise explicit display client acquire/release (DSI0 vs MDP). */
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(h.m->retainDisplayClient(1,false));
    h.m->fDisplayClientState=SweetMDSS::ClientsPreparing;
    uint64_t panTok=h.m->fPanelDSIClock;
    assert(panTok>kSweetClockLeaseTokenBase&&h.m->displayClientHeld(panTok,1));
    assert(h.m->retainDisplayClient(2,false));
    uint64_t mdpTok=h.m->fMdpClock;
    assert(mdpTok>0&&mdpTok<kSweetClockLeaseTokenBase&&h.m->displayClientHeld(mdpTok,2));
    /* Cancel/pause a DSI transfer command while display clients are held. */
    assert(h.m->retainDSITransferClock());
    uint64_t xferTok=h.m->fDsiTransferClock;
    assert(xferTok>kSweetClockLeaseTokenBase&&h.m->dsiTransferClockReady());
    /* While fDsiPinned (command in flight/paused), releaseDSITransferClock must refuse! */
    h.m->fDsiPinned=true;
    assert(!h.m->releaseDSITransferClock());
    assert(h.m->fDsiTransferClock==xferTok&&h.m->dsiTransferClockReady());
    h.m->fDsiPinned=false;
    assert(h.m->releaseDSITransferClock()&&h.m->fDsiTransferClock==0u);
    assert(h.m->releaseDisplayClient(2)&&h.m->fMdpClock==0u);
    assert(h.m->releaseDisplayClient(1)&&h.m->fPanelDSIClock==0u);
    h.m->fDisplayClientState=SweetMDSS::ClientsBoot;
   }

   /* Exercise managed DSI0 lease release (holders=0) and re-acquire (holders=1),
    * matching panel OFF/ON resource parking without touching hardware writes. */
   assert(h.m->releaseLocalClocks(origManaged)==kIOReturnSuccess);
   for(unsigned n=0;n<16;++n){
    SweetClockLease st={};
    if(h.m->localClockStatus(origManaged,&st)==kIOReturnSuccess&&st.state==SweetClockReleased)break;
    h.step();
   }
   assert(logged("phase=dsi-lease-release result=0 role=dsi0-managed token=65537 generation=1 mask=0x7f holders=0"));
   uint64_t nextManaged=0;
   assert(h.m->retainLocalClocks(SweetClockDSI0,&nextManaged)==kIOReturnSuccess);
   assert(nextManaged>origManaged);
   SweetClockLease st{};
   for(unsigned n=0;n<16;++n){
    if(h.m->localClockStatus(nextManaged,&st)==kIOReturnSuccess&&st.state==SweetClockHeld)break;
    h.step();
   }
   assert(h.m->localClockStatus(nextManaged,&st)==kIOReturnSuccess&&st.state==SweetClockHeld);
   h.m->fManagedClock=nextManaged;

   /* Exercise 12 rapid xfer acquire/release cycles while MDP client is active to
    * verify quiet suppression after 8 logged cycles keeps issuing/releasing real
    * provider tokens cleanly. */
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    assert(h.m->retainDisplayClient(2,false));
    h.m->fDisplayClientState=SweetMDSS::ClientsActive;
    size_t msgsBefore=messages.size();
    for(unsigned i=0;i<12;++i){
     assert(h.m->retainDSITransferClock());
     assert(h.m->fDsiTransferClock>kSweetClockLeaseTokenBase);
     assert(h.m->releaseDSITransferClock());
     assert(h.m->fDsiTransferClock==0u);
    }
    /* Silent mode after fDsiClockLogged>=8 caps console traffic. */
    assert(h.m->fDsiClockLogged==8u);
    assert(messages.size()-msgsBefore<=48u);
    assert(h.m->releaseDisplayClient(2)&&h.m->fMdpClock==0u);
    h.m->fDisplayClientState=SweetMDSS::ClientsBoot;
   }
   assert(h.m->releaseLocalClocks(nextManaged)==kIOReturnSuccess);
   for(unsigned n=0;n<16;++n){
    if(h.m->localClockStatus(nextManaged,&st)==kIOReturnSuccess&&st.state==SweetClockReleased)break;
    h.step();
   }
   assert(cc.disp->registerWrites()==writesBefore);
   checkLogBudget();
  }
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 3. Zero-fallback refusal when provider or DISPCC is absent ---- */
 {
  /* 3a. No IOQcomClockProvider at all (door unpublished). */
  messages.clear();trace.clear();offPLLs=2;
  assert(sweet_clock_lease_door()==nullptr);
  {
   Harness h;initNaturalRegs();
   uint64_t nextBefore=h.m->fClockNextToken;
   assert(h.m->fClockBootToken==1u); /* early warm admission unaffected */
   uint64_t tok=0;
   assert(h.m->retainLocalClocks(SweetClockDSI0,&tok)==kIOReturnNotReady);
   assert(tok==0u&&h.m->fClockNextToken==nextBefore);
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(!h.m->retainDisplayClient(1,false)&&h.m->fPanelDSIClock==0u);
    assert(h.m->fClockNextToken==nextBefore);
    /* MDP (client==2, C6-05) still uses local ledger independently of DSI0 door!
     * Keep MDP held so retainDSITransferClock() passes dsiClockContextReady()
     * and genuinely hits ensureDsiClockBinding() zero-fallback refusal! */
    assert(h.m->retainDisplayClient(2,false)&&h.m->fMdpClock>0&&h.m->fMdpClock<kSweetClockLeaseTokenBase);
    h.m->fDisplayClientState=SweetMDSS::ClientsActive;
    uint64_t afterMdp=h.m->fClockNextToken;
    assert(!h.m->retainDSITransferClock()&&h.m->fDsiTransferClock==0u);
    assert(h.m->fClockNextToken==afterMdp);
    assert(h.m->releaseDisplayClient(2)&&h.m->fMdpClock==0u);
    h.m->fDisplayClientState=SweetMDSS::ClientsBoot;
   }
   assert(logged("SWEET MDSS CLOCK: dsi-bind result="));
  }
  assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());

  /* 3b. Provider started, but IOQcomDispCC NOT registered (controller-not-ready). */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.startProvider();
  assert(sweet_clock_lease_door()!=nullptr);
  {
   Harness h;initNaturalRegs();
   uint64_t nextBefore=h.m->fClockNextToken;
   uint64_t tok=0;
   assert(h.m->retainLocalClocks(SweetClockDSI0,&tok)==kIOReturnNotReady);
   assert(tok==0u&&h.m->fClockNextToken==nextBefore&&cc.prov->fHandles==0u);
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(!h.m->retainDisplayClient(1,false)&&h.m->fPanelDSIClock==0u);
    assert(h.m->fClockNextToken==nextBefore&&cc.prov->fHandles==0u);
    assert(h.m->retainDisplayClient(2,false));
    h.m->fDisplayClientState=SweetMDSS::ClientsActive;
    uint64_t afterMdp=h.m->fClockNextToken;
    assert(!h.m->retainDSITransferClock()&&h.m->fDsiTransferClock==0u);
    assert(h.m->fClockNextToken==afterMdp&&cc.prov->fHandles==0u);
    assert(h.m->releaseDisplayClient(2)&&h.m->fMdpClock==0u);
    h.m->fDisplayClientState=SweetMDSS::ClientsBoot;
   }
   assert(logged("detail=controller-absent"));
  }
  cc.stop();
 }

 /* ---- 4. IOQcomDispCC withdrawn mid-flight (generation-stale) ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   uint64_t panTok=0, xferTok=0;
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(h.m->retainDisplayClient(1,false));
    h.m->fDisplayClientState=SweetMDSS::ClientsPreparing;
    panTok=h.m->fPanelDSIClock;
    assert(h.m->displayClientHeld(panTok,1));
    assert(h.m->retainDSITransferClock());
    xferTok=h.m->fDsiTransferClock;
    assert(h.m->dsiTransferClockReady());
   }
   /* Withdraw IOQcomDispCC while leases are live! */
   cc.stopDispCC();
   /* Existing provider tokens MUST immediately fail generation validation! */
   uint64_t genOut=99;
   assert(cc.prov->validateConsumerLease(h.m->fDsiClockBinding,h.m->fManagedClock,&genOut)==kIOReturnNotReady);
   assert(genOut==0u);
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    assert(!h.m->dsiTransferClockReady());
    assert(!h.m->displayClientHeld(panTok,1));
    /* New acquire against stale binding must refuse with generation-stale! */
    SweetClockLeaseOp lop={};
    assert(sweet_clock_lease_door_acquire(h.m->fDsiClockBinding,"dsi0-xfer",0x7fu,false,&lop)==kIOReturnNotReady);
    assert(lop.detail&&strcmp(lop.detail,"generation-stale")==0);
    /* Release against stale binding also reports generation-stale cleanly. */
    assert(sweet_clock_lease_door_release(h.m->fDsiClockBinding,xferTok,"dsi0-xfer",false,&lop)==kIOReturnNotReady);
    assert(lop.detail&&strcmp(lop.detail,"generation-stale")==0);
   }
  }
  /* After SweetMDSS::stop() unbinds, all 7 retained handles are cleanly freed. */
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 5. Provider negative contract, zero-leak rollback & door exclusion ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  /* 5a. Partial bind with voted/unowned branch 5 fails cleanly with 0 leaked handles. */
  const uint32_t badIds[7]={7u,1u,8u,9u,10u,11u,5u};
  SweetClockLeaseBindOp bop={};
  assert(sweet_clock_lease_door_bind(cc.dn,"BadConsumer",
         kSweetClockLeaseControllerDispCC,badIds,7u,0x7fu,&bop)==kIOReturnNotFound);
  assert(bop.bindingID==0u&&cc.prov->fHandles==0u);
  assert(bop.detail&&strcmp(bop.detail,"clock-not-owned")==0);

  /* 5b. Valid bind + mask-mismatch + token-not-found + single-owner door exclusion. */
  const uint32_t goodIds[7]={7u,1u,8u,9u,10u,11u,12u};
  assert(sweet_clock_lease_door_bind(cc.dn,"TestConsumer",
         kSweetClockLeaseControllerDispCC,goodIds,7u,0x7fu,&bop)==kIOReturnSuccess);
  assert(bop.bindingID!=0u&&bop.handleCount==7u&&cc.prov->fHandles==7u);
  SweetClockLeaseOp lop={};
  assert(sweet_clock_lease_door_acquire(bop.bindingID,"dsi0-xfer",0x07u,false,&lop)==kIOReturnBadArgument);
  assert(lop.detail&&strcmp(lop.detail,"mask-mismatch")==0);
  assert(sweet_clock_lease_door_release(bop.bindingID,999999ULL,"dsi0-xfer",false,&lop)==kIOReturnNotFound);
  assert(lop.detail&&strcmp(lop.detail,"token-not-found")==0);

  /* Single-owner SweetClockLeaseDoor rejects second publisher & forged withdraw. */
  SweetClockLeaseDoor imposter=*sweet_clock_lease_door();
  imposter.name="Imposter";
  assert(!sweet_clock_lease_door_publish(&imposter));
  sweet_clock_lease_door_withdraw(&imposter);
  assert(sweet_clock_lease_door()!=nullptr&&strcmp(sweet_clock_lease_door()->name,"IOQcomClockProvider")==0);

  /* Stopping provider while binding is still live releases all 7 handles deadlock-free! */
  cc.stop();
 }

 puts("PASS: C6-04 end-to-end DSI0 consumer clock-lease migration; 7 real IOQcomClockHandles bound via IOQcomClockProvider, all 3 DSI0 roles (managed/panel/xfer) exclusively provider-issued (>65536) with zero local fallback, MDP/RSC isolation preserved, brightness/OFF-ON/cancel-pause/quiet-cap verified, mid-flight DISPCC withdrawal invalidates generation, zero-leak rollback and single-owner door exclusion");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c604-') as temp:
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
