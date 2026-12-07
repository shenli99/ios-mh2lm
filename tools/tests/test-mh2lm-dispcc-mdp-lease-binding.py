#!/usr/bin/env python3
"""C6-05 end-to-end MDP consumer clock-lease migration test:
real IOQcomClockProvider + real IOQcomDispCC + all five real doors (Branch,
PLL, RCG, Domain, ClockLease) + real SweetMDSS.

Verifies that MDP scanout (fMdpClock, client==2, mask=0x7f preserving exact
autorefresh/scanout coverage) and direct SweetClockCore (mask=0x07, 3 handles)
bind real IOQcomClockHandle instances and obtain/validate/release tokens
exclusively through IOQcomClockProvider (> 0x10000) with zero local fallback,
while keeping C6-04 DSI0 leases, SweetClockCore/RSC (C6-06), DMA buffers, and
frame submission policies intact.

Usage: test-mh2lm-dispcc-mdp-lease-binding.py EXTRACTED_XNU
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

# ---- Static source-level C6-05 invariants ----
clock_inc = (arm / 'SweetMDSSClock.inc').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
disp_h = (arm / 'IOQcomDispCC.h').read_text()
prov_cpp = (arm / 'IOQcomClock.cpp').read_text()
prov_h = (arm / 'IOQcomClock.h').read_text()
lease_h = (arm / 'SweetClockLeaseDoor.h').read_text()

for sym in (
    'kSweetClockLeaseMdpCoreMask', '= 0x07u',
    'kSweetClockLeaseMdpCoreCount', '= 3u',
    'kSweetClockLeaseMdpScanMask', '= 0x7fu',
    'kSweetClockLeaseMdpScanCount', '= 7u',
):
    assert sym in lease_h, f'missing {sym} in SweetClockLeaseDoor.h'

assert 'volatile uint32_t' not in prov_cpp
for sym in ('phase=mdp-bind', 'phase=mdp-lease-acquire', 'phase=mdp-lease-release'):
    assert sym in prov_cpp, f'missing {sym} in IOQcomClock.cpp'

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('writeRegister(') == 10

for sym in (
    'IOReturn SweetMDSS::ensureMdpClockBinding(void)',
    'IOReturn SweetMDSS::ensureMdpCoreBinding(void)',
    'mdp-scanout',
    'mdp-core',
    'SweetMDSS-MDP',
    'fMdpClockBinding',
    'fMdpCoreBinding',
):
    assert sym in clock_inc, f'missing {sym} in SweetMDSSClock.inc'

# Ensure retainDisplayClient has ZERO ++fClockNextToken local fallback!
rdc_idx = clock_inc.index('bool SweetMDSS::retainDisplayClient(')
rdc_end = clock_inc.index('bool SweetMDSS::releaseDisplayClient(', rdc_idx)
assert '++fClockNextToken' not in clock_inc[rdc_idx:rdc_end], \
    'retainDisplayClient must not fall back to local ++fClockNextToken!'

# ---- Build combined end-to-end harness on top of test-mh2lm-dsi-link.py ----
here = Path(__file__).resolve().parent
link_script = here / 'test-mh2lm-dsi-link.py'
link_ns = {'__file__': str(link_script), '__name__': 'c605_link_fixture'}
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
prelude = prelude.replace(
    'if(b==bases[1]&&(o==0x2004||o==0x2028||o==0x202c)){',
    'if(b==bases[1]&&(o==0x2080||o==0x200c||o==0x2024||o==0x2038||o==0x2004||o==0x2028||o==0x202c)){',
    1)

# Disable ALL FIVE fixture doors so ONLY real IOQcomClockProvider + real IOQcomDispCC run!
helpers = helpers.replace(
    '  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);',
    '  dispDoorActive=false; /* C6-05 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);',
    '  pllDoorActive=false; /* C6-05 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);',
    '  rcgDoorActive=false; /* C6-05 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);',
    '  domainDoorActive=false; /* C6-05 test uses real IOQcomDispCC */')
helpers = helpers.replace(
    '  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);',
    '  leaseDoorActive=false; /* C6-05 test uses real IOQcomClockProvider */')
assert helpers.count('C6-05 test uses real IOQcomDispCC') == 4
assert helpers.count('C6-05 test uses real IOQcomClockProvider') == 1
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
  disp->stop(dn);disp->release();dropNub(dn);
  disp=nullptr;dn=nullptr;dispStarted=false;
 }
 void stopProvider(){
  if(!provStarted)return;
  prov->stop(pn);prov->release();dropNub(pn);
  prov=nullptr;pn=nullptr;provStarted=false;
 }
 void stop(){
  stopDispCC();stopProvider();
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

int main(){
 const bool dump=getenv("MH2LM_C605_DUMP")&&strcmp(getenv("MH2LM_C605_DUMP"),"1")==0;

 /* ---- 1. 0187-shaped natural boot + scanout hold across command completion
  *         + OFF/ON stop & restore + MH2LM_C605_DUMP=1 ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  assert(cc.prov->fHandles==0u&&cc.disp->registerWrites()==0u);
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
   assert(h.m->fCoreCoordBinding==1u&&h.m->fRscClockBinding==2u&&h.m->fDsiClockBinding==3u&&h.m->fMdpClockBinding==0u);
   assert(cc.prov->fHandles==17u);
   assert(h.m->fCoreCoordToken==65537ULL);
   assert(h.m->fNoCClockToken==65538ULL);
   assert(h.m->fManagedClock==65539ULL);

   /* Prepare DSI0 (65540) -> start MDP scanout (binding=4, token=65541) -> post-enable DSI release */
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(h.m->retainDisplayClient(1,false));
    h.m->fDisplayClientState=SweetMDSS::ClientsPreparing;
    h.m->publishDisplayClients("prepare DSI held; hardware readiness required");
    assert(h.m->fPanelDSIClock==65540ULL);

    assert(h.m->retainDisplayClient(2,false));
    h.m->publishDisplayClients("MDP held before pipeline/IRQ/kickoff; autorefresh retains vote");
    assert(h.m->fMdpClockBinding==4u&&h.m->fMdpClockGeneration==1u);
    assert(h.m->fMdpClock==65541ULL);
    assert(cc.prov->fHandles==24u); /* 6 Core + 4 RSC + 7 DSI0 + 7 MDP real IOQcomClockHandles! */
    assert(h.m->displayClientHeld(65541ULL,2));

    assert(h.m->releaseDisplayClient(1));
    h.m->fDisplayClientState=SweetMDSS::ClientsActive;
    h.m->publishDisplayClients("post-enable DSI released; MDP owns continuous scan");
    assert(h.m->fPanelDSIClock==0u&&h.m->fMdpClock==65541ULL);
    assert(h.m->displayClientHeld(65541ULL,2));

    /* Command transfer acquires/releases dsi0-xfer (65542), while MDP scanout
     * lease 65541 stays continuously valid after command completion! */
    assert(h.m->prepareDSICommandBuffer()==kIOReturnSuccess);
    h.m->fDsiDisplayEngine=true;
    assert(h.m->acquireDSITransfer());
    assert(h.m->fDsiTransferClock==65542ULL&&h.m->displayClientHeld(65541ULL,2));
    assert(h.m->releaseDSITransfer());
    assert(h.m->fDsiTransferClock==0u&&h.m->displayClientHeld(65541ULL,2));
    assert(h.m->localClocksReady());
   }

   /* Verify exact ordered C6-05 product rows! */
   size_t pMdpBind=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x1 consumer=SweetMDSS-MDP phase=mdp-bind result=0 binding=4 generation=1 handles=7 mask=0x7f first-handle=18");
   size_t mMdpBind=logPos("SWEET MDSS CLOCK: mdp-bind owner=IOQcomClockProvider binding=4 generation=1 handles=7 mask=0x7f first-handle=18");
   size_t pMdpAcq=logPos("SWEET CLOCK: planID=C6 resource=cc2:0x1 consumer=SweetMDSS-MDP phase=mdp-lease-acquire result=0 role=mdp-scanout token=65541 generation=1 mask=0x7f holders=1 handles=7");
   size_t mMdpAcq=logPos("SWEET MDSS CLOCK: mdp-lease role=mdp-scanout op=acquire token=65541 owner=IOQcomClockProvider generation=1 holders=1 mask=0x7f");
   size_t cliMdp=logPos("SWEET MDSS CLIENT CLOCK: MDP held before pipeline/IRQ/kickoff; autorefresh retains vote state=1 dsi=65540 mdp=65541 suspended=0; shared core floor retained");
   size_t cliPost=logPos("SWEET MDSS CLIENT CLOCK: post-enable DSI released; MDP owns continuous scan state=2 dsi=0 mdp=65541 suspended=0; shared core floor retained");
   assert(pMdpBind!=std::string::npos&&pMdpBind<mMdpBind&&mMdpBind<pMdpAcq&&pMdpAcq<mMdpAcq&&mMdpAcq<cliMdp&&cliMdp<cliPost);

   if(dump){
    for(auto&m:messages){
     if(m.find("phase=mdp-bind")!=std::string::npos||
        m.find("phase=mdp-lease-")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: mdp-bind")!=std::string::npos||
        m.find("SWEET MDSS CLOCK: mdp-lease")!=std::string::npos||
        m.find("SWEET MDSS CLIENT CLOCK: MDP held")!=std::string::npos||
        m.find("SWEET MDSS CLIENT CLOCK: post-enable")!=std::string::npos||
        m.find("SWEET MDSS DSI CLOCK:")!=std::string::npos||
        m.find("role=dsi0-xfer")!=std::string::npos)
      fputs(m.c_str(),stderr);
    }
   }

   /* OFF/ON stop & restore: pre-disable DSI -> release MDP (holders=0) ->
    * unprepare DSI -> prepare DSI -> restore MDP (holders=1) -> post-enable DSI! */
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    assert(h.m->retainDisplayClient(1,false)); /* 65543 */
    h.m->fDisplayClientState=SweetMDSS::ClientsStopping;
    h.m->publishDisplayClients("pre-disable DSI held before MDP drain");
    assert(h.m->releaseDisplayClient(2)); /* releases 65541, holders=0 */
    assert(h.m->fMdpClock==0u);
    h.m->publishDisplayClients("MDP released after scan/IRQ drain; DSI retained for OFF");
    assert(h.m->releaseDisplayClient(1));
    h.m->fDisplayClientState=SweetMDSS::ClientsOff;

    /* Restore ON */
    assert(h.m->retainDisplayClient(1,false)); /* 65544 */
    h.m->fDisplayClientState=SweetMDSS::ClientsPreparing;
    assert(h.m->retainDisplayClient(2,false)); /* 65545 */
    assert(h.m->fMdpClock==65545ULL&&h.m->displayClientHeld(65545ULL,2));
    assert(h.m->releaseDisplayClient(1));
    h.m->fDisplayClientState=SweetMDSS::ClientsActive;
    assert(h.m->displayClientHeld(65545ULL,2));
   }
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x1 consumer=SweetMDSS-MDP phase=mdp-lease-release result=0 role=mdp-scanout token=65541 generation=1 mask=0x7f holders=0"));
   assert(logged("SWEET MDSS CLOCK: mdp-lease role=mdp-scanout op=release token=65541 owner=IOQcomClockProvider generation=1 holders=0 mask=0x7f"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x1 consumer=SweetMDSS-MDP phase=mdp-lease-acquire result=0 role=mdp-scanout token=65545 generation=1 mask=0x7f holders=1 handles=7"));
   /* New frame still completes cleanly with provider-owned MDP scanout lease! */
   realFrame(h.m);h.scan();
   assert(h.m->fScanoutState==SweetScanoutActive);
   assert(cc.disp->registerWrites()==27u);
   checkLogBudget();
  }
  assert(cc.prov->fHandles==0u); /* stopLocalClocks() unbound DSI0 + MDP! */
  cc.stop();
 }

 /* ---- 2. Direct SweetClockCore (mask=0x07, 3 handles) via provider ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   uint64_t tok=0;
   assert(h.m->retainLocalClocks(SweetClockCore,&tok)==kIOReturnSuccess);
   assert(tok>kSweetClockLeaseTokenBase&&h.m->fMdpCoreBinding!=0u);
   assert(cc.prov->fHandles==3u);
   SweetClockLease st{};
   for(unsigned n=0;n<16;++n){
    if(h.m->localClockStatus(tok,&st)==kIOReturnSuccess&&st.state==SweetClockHeld)break;
    h.step();
   }
   assert(st.state==SweetClockHeld&&st.mask==0x07u);
   assert(logged("phase=mdp-bind result=0 binding=1 generation=1 handles=3 mask=0x7"));
   assert(logged("phase=mdp-lease-acquire result=0 role=mdp-core token=65537 generation=1 mask=0x7 holders=1 handles=3"));
   assert(h.m->releaseLocalClocks(tok)==kIOReturnSuccess);
   for(unsigned n=0;n<16;++n){
    if(h.m->localClockStatus(tok,&st)==kIOReturnSuccess&&st.state==SweetClockReleased)break;
    h.step();
   }
   assert(st.state==SweetClockReleased);
   assert(logged("phase=mdp-lease-release result=0 role=mdp-core token=65537 generation=1 mask=0x7 holders=0"));
   checkLogBudget();
  }
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 /* ---- 3. Zero-fallback refusal when provider or DISPCC is absent ---- */
 {
  /* 3a. Provider absent (door unpublished). */
  messages.clear();trace.clear();offPLLs=2;
  {
   Harness h;initNaturalRegs();
   uint64_t nextBefore=h.m->fClockNextToken;
   uint64_t tok=0;
   assert(h.m->retainLocalClocks(SweetClockCore,&tok)==kIOReturnNotReady);
   assert(tok==0u&&h.m->fClockNextToken==nextBefore);
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(!h.m->retainDisplayClient(2,false)&&h.m->fMdpClock==0u);
    assert(h.m->fClockNextToken==nextBefore);
   }
   assert(logged("SWEET MDSS CLOCK: mdp-bind result="));
  }
  assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());

  /* 3b. Provider started, DISPCC absent (controller-absent). */
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.startProvider();
  {
   Harness h;initNaturalRegs();
   uint64_t nextBefore=h.m->fClockNextToken;
   uint64_t tok=0;
   assert(h.m->retainLocalClocks(SweetClockCore,&tok)==kIOReturnNotReady);
   assert(tok==0u&&h.m->fClockNextToken==nextBefore&&cc.prov->fHandles==0u);
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(!h.m->retainDisplayClient(2,false)&&h.m->fMdpClock==0u);
    assert(h.m->fClockNextToken==nextBefore&&cc.prov->fHandles==0u);
   }
   assert(logged("detail=controller-absent"));
  }
  cc.stop();
 }

 /* ---- 4. Mid-flight DISPCC withdrawal invalidates live MDP scanout lease ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealClockStack cc;cc.start();
  {
   Harness h;initNaturalRegs();
   h.begin();h.finish();
   uint64_t mdpTok=0;
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    h.m->fLifecycleLineage=true;
    assert(h.m->retainDisplayClient(1,false));
    h.m->fDisplayClientState=SweetMDSS::ClientsPreparing;
    assert(h.m->retainDisplayClient(2,false));
    mdpTok=h.m->fMdpClock;
    assert(h.m->releaseDisplayClient(1));
    h.m->fDisplayClientState=SweetMDSS::ClientsActive;
    assert(h.m->displayClientHeld(mdpTok,2)&&h.m->displayClientsValid());
   }
   /* Withdraw IOQcomDispCC mid-scanout! */
   cc.stopDispCC();
   {
    std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
    assert(!h.m->displayClientHeld(mdpTok,2));
    assert(!h.m->displayClientsValid());
    assert(!h.m->localClocksReady());
    SweetClockLeaseOp lop={};
    assert(sweet_clock_lease_door_release(h.m->fMdpClockBinding,mdpTok,"mdp-scanout",false,&lop)==kIOReturnNotReady);
    assert(lop.detail&&strcmp(lop.detail,"generation-stale")==0);
   }
  }
  assert(cc.prov->fHandles==0u);
  cc.stop();
 }

 puts("PASS: C6-05 end-to-end MDP consumer clock-lease migration; 7 real IOQcomClockHandles bound for mdp-scanout (mask=0x7f) + 3 handles for mdp-core (mask=0x07), provider-issued tokens (>65536) continuously held across command completion and OFF/ON stop/restore, zero local fallback, mid-flight DISPCC withdrawal invalidates generation, zero handle leaks");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c605-') as temp:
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
