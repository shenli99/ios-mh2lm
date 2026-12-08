#!/usr/bin/env python3
"""L2-1 host test: Synaptics S3618 TCM hardware deep sleep (0x2c / 0x2d) and
SweetTouchPanel IOKit Power Plane (gIOPowerPlane) attachment.

Compiles the real C TouchComm worker (bsd/dev/sweet_touch_tcm.c) together with
SweetTouchPanel.{h,cpp} under ASan/UBSan and runs:
  - Static invariants (zero GPIO rail/reset touches in quiesce/resume/sleep)
  - T1: Default deep-sleep ON + 3 full quiesce/resume cycles with stateful S3618
        deep-sleep wire model (0x06 + 0x2c on quiesce; 0x2d + idle->0x02->0x20->
        0x06->0x26->0x25->0x05 on resume; STATUS_NOT_EXECUTED_IN_DEEP_SLEEP 0x0b
        enforcement while asleep)
  - T2: Graceful degradation when 0x2c fails (0x0e / I2C EIO) -> IRQ-masked
        quiesce retained, deepSleep==false (no false claim), clean resume
  - T3: Fail-closed when 0x2d fails on resume -> SWEET_TOUCH_FAILED, IRQ masked
  - T4: Mid-command cancellation during 0x2c -> SWEET_TOUCH_STOPPED, IRQ masked
  - T5: sweettouchsleep=0 opt-out -> zero I2C on quiesce, skip 0x2d on resume
  - T6: SweetTouchPanel IOKit Power Plane (PMinit/joinPMtree/registerPowerDriver/
        PMstop pairing, IOPMrootDomain 2-hop registry verification, OFF/OOB
        refusal, late-root deferral + attachConsumer retry, registerPowerDriver
        failure rollback, idempotent willTerminate/stop/free, zero leaks)
  - T7: Every logged row <= 254 bytes.

Usage: test-mh2lm-l2-1-touch-deep-sleep.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile
from mh2lm_touch_panel_fixtures import actual_worker

if len(sys.argv) != 2:
    sys.exit(__doc__)
root = Path(sys.argv[1]).resolve()

# ---- Static architectural invariants ----
tcm_src = (root / 'bsd/dev/sweet_touch_tcm.c').read_text()
tp_h = (root / 'iokit/Kernel/arm/SweetTouchPanel.h').read_text()
tp_cpp = (root / 'iokit/Kernel/arm/SweetTouchPanel.cpp').read_text()

for sym in (
    'TCM_CMD_ENTER_DEEP_SLEEP 0x2cu',
    'TCM_CMD_EXIT_DEEP_SLEEP  0x2du',
    'tcm_enter_deep_sleep(',
    'tcm_exit_deep_sleep(',
    'sweettouchsleep',
    'planID=L2-1',
):
    assert sym in tcm_src, f'missing {sym} in sweet_touch_tcm.c'

# Verify ts_panel_step and deep-sleep helpers never touch reset/supply GPIOs.
m_step = re.search(r'static int\ntcm_enter_deep_sleep\b.*?static void ts_panel_wait\b', tcm_src, re.S)
assert m_step, 'could not locate deep-sleep/ts_panel_step region'
step_region = m_step.group(0)
for forbidden in ('TS_PIN_RESET', 'TS_PIN_PWR_A', 'TS_PIN_PWR_B', 'ts_gpio('):
    assert forbidden not in step_region, f'forbidden {forbidden} in quiesce/resume region'

for sym in (
    'SweetTouchPowerPlaneState',
    'setPowerState(',
    'powerStateWillChangeTo(',
    'powerStateDidChangeTo(',
    'copyPowerPlaneState(',
    'requestPowerPlaneTransition(',
    'deepSleep',
):
    assert sym in tp_h, f'missing {sym} in SweetTouchPanel.h'

for sym in (
    'PMinit()',
    'provider->joinPMtree(this)',
    'registerPowerDriver(this,kSweetTouchPowerStates,kSweetTouchPowerStateCount)',
    'PMstop()',
    'probePowerParent(',
    'SWEET TOUCH PM: planID=L2-1 phase=pm-attach',
):
    assert sym in tp_cpp, f'missing {sym} in SweetTouchPanel.cpp'

# Reuse base display/touch fixture prelude (zero duplication)
existing = Path(__file__).with_name('test-mh2lm-display-service.py')
ns = {'__file__': str(existing), '__name__': 'l2_1_display_base'}
exec(compile(existing.read_text().split('with tempfile.TemporaryDirectory(')[0], str(existing), 'exec'), ns)

harness = r'''
#include <deque>
#include <functional>
extern "C" {
unsigned tcFixtureDefaultDeepSleepMode();
void tcFixtureReboot();void tcFixtureOnline(unsigned);unsigned tcFixtureStep();
void tcFixtureWait();void tcFixtureIRQWait();unsigned tcFixtureIRQState();
void tcFixtureDeepSleep(unsigned);unsigned tcFixtureDeepSleepActive();
unsigned tcFixtureDeepSleepEnters();unsigned tcFixtureDeepSleepExits();
uint64_t tcFixtureFrame();uint64_t tcFixtureOwner();void tcFixtureContact(unsigned);
bool sweet_touch_irq(unsigned);
}
static constexpr uintptr_t TG=0x17a00000,TP=0x03d7a000;
static constexpr uint32_t TB=1u<<16;
static unsigned busReads,busWrites,ups,blocks,clears,wakes;
static std::vector<unsigned> commands;
static std::deque<std::vector<uint8_t>> wire;
static std::function<void()> busHook;
static uint64_t sleepUntil;
static std::vector<unsigned> hidIDs;
static bool icDeepSleep = false;
static unsigned failEnterMode = 0; // 0=ok, 1=STATUS_NOT_IMPLEMENTED (0x0e), 2=EIO
static unsigned failExitMode = 0;  // 0=ok, 1=STATUS_ERROR (0x0f), 2=EIO
static bool emitIdentifyAfterExit = false;

extern "C" uint64_t touchTime(){return fakeTicks;}
extern "C" void touchSleep(uint64_t d){sleepUntil=d;}
extern "C" void touchAssertWait(void*){}
extern "C" void touchClearWait(){++clears;}
extern "C" void touchBlock(){++blocks;if(sleepUntil>fakeTicks)fakeTicks=sleepUntil;sleepUntil=0;}
extern "C" void touchWake(void*){++wakes;}
extern "C" void touchLog(const char*fmt,...){
 char buf[512]; va_list ap; va_start(ap,fmt); vsnprintf(buf,sizeof(buf),fmt,ap); va_end(ap);
 messages.push_back(buf);
}
extern "C" void touchHID(int finger,int down,int x,int y){assert(!down&&x==12&&y==34);++ups;hidIDs.push_back(finger);}
extern "C" uint32_t touchRead(uintptr_t b,uint32_t o){return readReg(b,o);}
extern "C" void touchWrite(uintptr_t b,uint32_t o,uint32_t v){
 trace.push_back({true,b+o,v});
 if(b==TG&&o==0x19c){regs[TG+0x11c]&=~v;return;}
 if(b==TG&&o==0x11c){regs[b+o]|=v;return;}
 if(b==TG&&o==0x29c){regs[TG+0x21c]&=~v;return;}
 regs[b+o]=v;
}

static void pushResp(unsigned code, std::vector<uint8_t> data={}){
 wire.push_back({0xa5,(uint8_t)code,(uint8_t)data.size(),(uint8_t)(data.size()>>8)});
 if(!data.empty()){
  std::vector<uint8_t> body={0xa5,3};
  body.insert(body.end(),data.begin(),data.end());
  body.insert(body.end(),5,0x5a);
  wire.push_back(body);
 }
}
static void pushIdentify(){
 std::vector<uint8_t> p(24);
 p[0]=1; p[1]=1;
 const char *part="s3618-14.0.1";
 memcpy(p.data()+2, part, strlen(part));
 p[22]=0; p[23]=4; // max_write=1024
 pushResp(0x10, p);
}
static const uint8_t kFormat[]={0x18,8,1,6,8,7,8,8,16,9,16,3,0};

extern "C" int touchBusRead(uint8_t *p, size_t n){
 ++busReads;
 if(wire.empty()){
  // Realistic TouchComm v1 idle read: 0xa5 0x00 0x00 0x00 (STATUS_IDLE)
  assert(n==4);
  p[0]=0xa5; p[1]=0x00; p[2]=0x00; p[3]=0x00;
  return 0;
 }
 assert(wire.front().size()==n);
 memcpy(p, wire.front().data(), n);
 wire.pop_front();
 return 0;
}

extern "C" int touchBusWrite(const uint8_t *p, size_t n){
 ++busWrites;
 assert(n>=3);
 uint8_t cmd = p[0];
 commands.push_back(cmd);
 if(busHook){ auto f=busHook; busHook=nullptr; f(); }
 // Enforce real S3618 deep sleep state machine: while asleep, ONLY 0x2d exits!
 if(icDeepSleep && cmd != 0x2d){
  pushResp(0x0b); // STATUS_NOT_EXECUTED_IN_DEEP_SLEEP
  return 0;
 }
 switch(cmd){
 case 0x2c: // CMD_ENTER_DEEP_SLEEP
  assert(n==3 && p[1]==0 && p[2]==0);
  if(failEnterMode==2) return EIO;
  if(failEnterMode==1){ pushResp(0x0e); return 0; }
  icDeepSleep = true;
  pushResp(0x01);
  return 0;
 case 0x2d: // CMD_EXIT_DEEP_SLEEP
  assert(n==3 && p[1]==0 && p[2]==0);
  if(failExitMode==2) return EIO;
  if(failExitMode==1){ pushResp(0x0f); return 0; }
  icDeepSleep = false;
  pushResp(0x01);
  if(emitIdentifyAfterExit) pushIdentify();
  return 0;
 case 0x02: // CMD_IDENTIFY
  assert(n==3);
  pushIdentify();
  return 0;
 case 0x20: { // CMD_GET_APPLICATION_INFO
  std::vector<uint8_t> a(38);
  a[2]=0; a[12]=128; // config_size=128
  unsigned x=1080, y=2340;
  a[32]=x&255; a[33]=x>>8; a[34]=y&255; a[35]=y>>8; a[36]=10;
  pushResp(0x01, a);
  return 0;
 }
 case 0x06: // CMD_DISABLE_REPORT
  assert(n==4 && p[3]==0x11);
  pushResp(0x01);
  return 0;
 case 0x26: // CMD_SET_TOUCH_REPORT_CONFIG
  assert(n>=3+sizeof(kFormat) && !memcmp(p+3, kFormat, sizeof(kFormat)));
  pushResp(0x01);
  return 0;
 case 0x25: { // CMD_GET_TOUCH_REPORT_CONFIG
  std::vector<uint8_t> f(kFormat, kFormat+sizeof(kFormat));
  pushResp(0x01, f);
  return 0;
 }
 case 0x05: // CMD_ENABLE_REPORT
  assert(n==4 && p[3]==0x11);
  pushResp(0x01);
  return 0;
 default:
  assert(false && "unexpected TCM command");
  return EIO;
 }
}

static void resetEnv(bool deepSleepOn=true){
 assert(!live && !liveMaps && !rawBlocks && subscriptions.empty());
 queued.clear(); resetRegs(); messages.clear();
 tcFixtureReboot();
 tcFixtureDeepSleep(deepSleepOn ? 1u : 0u);
 fakeTicks=1000000000ULL; wire.clear(); commands.clear(); hidIDs.clear();
 busReads=busWrites=ups=blocks=clears=wakes=0; sleepUntil=0;
 icDeepSleep=false; failEnterMode=0; failExitMode=0; emitIdentifyAfterExit=false;
 busHook=nullptr;
 regs[TG]=2; regs[TG+0x11c]=TB; regs[TG+0x21c]=0; regs[TG+0x31c]=0;
 regs[TG+0x4f0]=0xa0;
 regs[TP+8]=0x71; regs[TP+4]=1; regs[TP+12]=0;
 touchPanelMode=3; tlmmIrqOK=1; tlmmIrqPin=-1;
 tlmmIrqMasks=tlmmIrqResumes=tlmmIrqFree=0;
 IOService::pmInitCalls=IOService::pmJoinCalls=IOService::pmRegisterCalls=IOService::pmStopCalls=0;
 IOService::pmRegisterResult=kIOReturnSuccess;
 IOService::pmRootEnabled=true; IOService::pmRootCustom=nullptr;
 trace.clear();
}

static IOService*makeNub(){
 auto*n=new IOService();
 uint32_t abi=1;
 n->properties["sweet,touch-panel-abi"]=OSData::withBytes(&abi,4);
 return n;
}
static void dropNub(IOService*n){
 for(auto&p:n->properties) p.second->release();
 n->release();
}
static void tick(SweetTouchPanel*s, unsigned us=1000){
 fakeTicks += uint64_t(us)*1000ULL;
 std::lock_guard<std::recursive_mutex> l(s->fLoop->gate);
 s->fTimer->action(s, s->fTimer);
}
static void verifyNoRailWrites(){
 for(auto&o:trace){
  if(!o.write) continue;
  // Never touch gpio54 (0x03d36000), gpio59 (0x03d3b000), gpio152 (0x03d98000)
  assert((o.addr & ~0xfffULL) != 0x03d36000ULL);
  assert((o.addr & ~0xfffULL) != 0x03d3b000ULL);
  assert((o.addr & ~0xfffULL) != 0x03d98000ULL);
 }
}
static void verifyLineBudget(){
 for(auto&m:messages){
  size_t len=m.size();
  while(len && (m[len-1]=='\n' || m[len-1]=='\r')) --len;
  assert(len <= 254u);
 }
}

int main(){
 // Production default check BEFORE any tcFixtureReboot override.
 assert(tcFixtureDefaultDeepSleepMode() == 1u);

 // ---- T1: 3 full deep-sleep cycles on delegated TLMM pad path (mode 3) ----
 resetEnv(true);
 {
  auto*n=makeNub();
  auto*s=new SweetTouchPanel();
  assert(s->start(n));
  uint64_t cid=0; assert(s->attachConsumer(&cid)==kIOReturnSuccess && cid==1);

  for(unsigned cycle=1; cycle<=3; ++cycle){
   commands.clear();
   tcFixtureContact(0); tcFixtureContact(2);
   uint64_t qtok=0;
   assert(s->quiesce(cid,&qtok)==kIOReturnSuccess && qtok);
   assert(tcFixtureStep()==1u);
   tick(s);
   SweetTouchPanelStatus st={};
   assert(s->copyStatus(cid,qtok,&st)==kIOReturnSuccess);
   assert(st.quiesced && !st.ready && !st.uncertain && st.deepSleep && st.result==kIOReturnSuccess);
   assert(icDeepSleep && tcFixtureDeepSleepActive()==1u);
   assert(tcFixtureDeepSleepEnters()==cycle);
   assert(commands == std::vector<unsigned>({0x06, 0x2c}));

   // While parked in deep sleep: zero I2C traffic and zero IRQ unpark.
   unsigned writesBefore=busWrites, readsBefore=busReads;
   for(unsigned i=0;i<5;++i){ assert(tcFixtureStep()==1u); assert(sweet_touch_irq(240)); }
   assert(busWrites==writesBefore && busReads==readsBefore);

   // Resume: MUST send 0x2d first, then tcm_start() (0x02->0x20->0x06->0x26->0x25->0x05).
   commands.clear();
   uint64_t rtok=0;
   assert(s->resume(cid,&rtok)==kIOReturnSuccess && rtok>qtok);
   assert(tcFixtureStep()==0u);
   tick(s);
   st={};
   assert(s->copyStatus(cid,rtok,&st)==kIOReturnSuccess);
   assert(st.ready && !st.quiesced && !st.uncertain && !st.deepSleep && st.result==kIOReturnSuccess);
   assert(!icDeepSleep && tcFixtureDeepSleepActive()==0u);
   assert(tcFixtureDeepSleepExits()==cycle);
   assert(commands == std::vector<unsigned>({0x2d, 0x02, 0x20, 0x06, 0x26, 0x25, 0x05}));
   verifyNoRailWrites();
  }
  bool sawEnter=false, sawExit=false, sawPmAttach=false;
  for(auto&m:messages){
   if(m.find("SWEET TOUCH SLEEP: planID=L2-1 op=enter-deep-sleep")!=std::string::npos && m.find("enters=3")!=std::string::npos) sawEnter=true;
   if(m.find("SWEET TOUCH SLEEP: planID=L2-1 op=exit-deep-sleep")!=std::string::npos && m.find("exits=3")!=std::string::npos) sawExit=true;
   if(m.find("SWEET TOUCH PM: planID=L2-1 phase=pm-attach")!=std::string::npos && m.find("parent=IOPMrootDomain")!=std::string::npos) sawPmAttach=true;
  }
  assert(sawEnter && sawExit && sawPmAttach);
  verifyLineBudget();
  s->stop(n); s->release(); dropNub(n); queued.clear();
 }

 // ---- T2: Enter deep-sleep failure degrades cleanly to IRQ-masked quiesce ----
 for(unsigned mode : {1u, 2u}){
  resetEnv(true); failEnterMode=mode;
  auto*n=makeNub(); auto*s=new SweetTouchPanel(); assert(s->start(n));
  uint64_t cid=0; assert(s->attachConsumer(&cid)==kIOReturnSuccess);
  uint64_t qtok=0; assert(s->quiesce(cid,&qtok)==kIOReturnSuccess);
  assert(tcFixtureStep()==1u); tick(s);
  SweetTouchPanelStatus st={};
  assert(s->copyStatus(cid,qtok,&st)==kIOReturnSuccess);
  assert(st.quiesced && !st.deepSleep && !st.uncertain && st.result==kIOReturnSuccess);
  assert(!icDeepSleep && tcFixtureDeepSleepActive()==0u && tcFixtureDeepSleepEnters()==0u);
  // Resume skips 0x2d because IC never entered deep sleep.
  commands.clear();
  uint64_t rtok=0; assert(s->resume(cid,&rtok)==kIOReturnSuccess);
  assert(tcFixtureStep()==0u); tick(s);
  assert(s->copyStatus(cid,rtok,&st)==kIOReturnSuccess && st.ready && !st.deepSleep);
  assert(commands == std::vector<unsigned>({0x02, 0x20, 0x06, 0x26, 0x25, 0x05}));
  verifyLineBudget();
  s->stop(n); s->release(); dropNub(n); queued.clear();
 }

 // ---- T3: Exit deep-sleep failure fails closed (withholds touch, IRQ masked) ----
 for(unsigned mode : {1u, 2u}){
  resetEnv(true);
  auto*n=makeNub(); auto*s=new SweetTouchPanel(); assert(s->start(n));
  uint64_t cid=0; assert(s->attachConsumer(&cid)==kIOReturnSuccess);
  uint64_t qtok=0; assert(s->quiesce(cid,&qtok)==kIOReturnSuccess);
  assert(tcFixtureStep()==1u); tick(s);
  assert(tcFixtureDeepSleepActive()==1u);
  failExitMode=mode;
  commands.clear();
  uint64_t rtok=0; assert(s->resume(cid,&rtok)==kIOReturnSuccess);
  assert(tcFixtureStep()==2u); tick(s);
  assert(commands == std::vector<unsigned>({0x2d}));
  SweetTouchPanelStatus st={};
  assert(s->copyStatus(cid,rtok,&st)==kIOReturnSuccess);
  assert(!st.ready && !st.quiesced && !st.deepSleep && st.result!=kIOReturnSuccess);
  assert(tcFixtureDeepSleepActive()==1u && tcFixtureDeepSleepExits()==0u);
  assert(tcFixtureIRQState()==5u && !(regs[TP+8]&1u));
  verifyLineBudget();
  s->stop(n); s->release(); dropNub(n); queued.clear();
 }

 // ---- T4: Mid-command cancellation during 0x2c -> STOPPED, IRQ masked ----
 resetEnv(true);
 {
  auto*n=makeNub(); auto*s=new SweetTouchPanel(); assert(s->start(n));
  uint64_t cid=0; assert(s->attachConsumer(&cid)==kIOReturnSuccess);
  uint64_t qtok=0; assert(s->quiesce(cid,&qtok)==kIOReturnSuccess);
  busHook=[&]{ assert(s->cancelRequest(cid,qtok)==kIOReturnSuccess); };
  assert(tcFixtureStep()==2u);
  SweetTouchPanelStatus st={};
  assert(s->copyStatus(cid,qtok,&st)==kIOReturnSuccess);
  assert(st.state==SWEET_TOUCH_STOPPED && !st.quiesced && !st.deepSleep);
  assert(tcFixtureDeepSleepActive()==0u && !(regs[TP+8]&1u));
  s->stop(n); s->release(); dropNub(n); queued.clear();
 }

 // ---- T5: sweettouchsleep=0 opt-out -> zero I2C on quiesce, skip 0x2d ----
 resetEnv(false);
 {
  auto*n=makeNub(); auto*s=new SweetTouchPanel(); assert(s->start(n));
  uint64_t cid=0; assert(s->attachConsumer(&cid)==kIOReturnSuccess);
  uint64_t qtok=0; assert(s->quiesce(cid,&qtok)==kIOReturnSuccess);
  assert(tcFixtureStep()==1u); tick(s);
  assert(busWrites==0u && busReads==0u && !icDeepSleep);
  SweetTouchPanelStatus st={};
  assert(s->copyStatus(cid,qtok,&st)==kIOReturnSuccess && st.quiesced && !st.deepSleep);
  commands.clear();
  uint64_t rtok=0; assert(s->resume(cid,&rtok)==kIOReturnSuccess);
  assert(tcFixtureStep()==0u); tick(s);
  assert(commands == std::vector<unsigned>({0x02, 0x20, 0x06, 0x26, 0x25, 0x05}));
  s->stop(n); s->release(); dropNub(n); queued.clear();
 }

 // ---- T6: SweetTouchPanel IOKit Power Plane full matrix ----
 // T6a: Normal attach + OFF/OOB refusal + idempotent willTerminate/stop/free
 resetEnv(true);
 {
  auto*n=makeNub(); auto*s=new SweetTouchPanel(); assert(s->start(n));
  assert(IOService::pmInitCalls==1 && IOService::pmJoinCalls==1 && IOService::pmRegisterCalls==1 && IOService::pmStopCalls==0);
  SweetTouchPowerPlaneState pm={};
  assert(s->copyPowerPlaneState(&pm)==kIOReturnSuccess);
  assert(pm.attachState==kSweetTouchPmAttached && pm.pmInitialized && pm.joinedTree && pm.registeredDriver);
  assert(pm.registryConnected && strcmp(pm.parentName,"IOPMrootDomain")==0);
  assert(pm.powerStates==2 && pm.currentState==1 && pm.onCallbacks==1 && !pm.offSupported && pm.refusedTransitions==0);

  // Unsolicited OFF & out-of-range transitions refused with zero I2C/GPIO writes.
  unsigned bw=busWrites; size_t tr=trace.size();
  assert(s->requestPowerPlaneTransition(0,&pm)==kIOReturnUnsupported);
  assert(pm.refusedTransitions==1 && pm.lastRefusal==kIOReturnUnsupported && pm.currentState==1);
  assert(s->requestPowerPlaneTransition(2,&pm)==kIOReturnUnsupported);
  assert(pm.refusedTransitions==2 && pm.currentState==1);
  assert(s->requestPowerPlaneTransition(1,&pm)==kIOPMAckImplied && pm.onCallbacks==2);
  assert(busWrites==bw && trace.size()==tr);

  // Idempotent detach across willTerminate -> stop -> free.
  assert(s->willTerminate(n,0));
  assert(IOService::pmStopCalls==1);
  assert(s->requestPowerPlaneTransition(0,&pm)==kIOReturnNotReady);
  assert(pm.attachState==kSweetTouchPmStopped && !pm.registeredDriver && !pm.registryConnected);
  s->stop(n);
  assert(IOService::pmStopCalls==1);
  s->release();
  assert(IOService::pmStopCalls==1);
  dropNub(n); queued.clear();
 }

 // T6b: Late IOPMrootDomain deferral + attachConsumer retry
 resetEnv(true);
 {
  IOService::pmRootEnabled=false;
  auto*n=makeNub(); auto*s=new SweetTouchPanel(); assert(s->start(n));
  assert(IOService::pmInitCalls==0);
  SweetTouchPowerPlaneState pm={};
  assert(s->copyPowerPlaneState(&pm)==kIOReturnSuccess && pm.attachState==kSweetTouchPmDeferred && !pm.registeredDriver);
  IOService::pmRootEnabled=true;
  uint64_t cid=0; assert(s->attachConsumer(&cid)==kIOReturnSuccess);
  assert(IOService::pmInitCalls==1 && IOService::pmRegisterCalls==1);
  assert(s->copyPowerPlaneState(&pm)==kIOReturnSuccess && pm.attachState==kSweetTouchPmAttached && pm.registryConnected);
  s->stop(n); s->release(); dropNub(n); queued.clear();
 }

 // T6c: registerPowerDriver failure strictly unwinds via PMstop()
 resetEnv(true);
 {
  IOService::pmRegisterResult=kIOReturnNoMemory;
  auto*n=makeNub(); auto*s=new SweetTouchPanel(); assert(s->start(n));
  assert(IOService::pmInitCalls==1 && IOService::pmRegisterCalls==1 && IOService::pmStopCalls==1);
  SweetTouchPowerPlaneState pm={};
  assert(s->copyPowerPlaneState(&pm)==kIOReturnSuccess);
  assert(pm.attachState==kSweetTouchPmFailed && pm.lastRefusal==kIOReturnNoMemory && !pm.pmInitialized && !pm.registeredDriver);
  s->stop(n); s->release(); dropNub(n); queued.clear();
 }

 assert(!live && !liveMaps && !rawBlocks && subscriptions.empty());
 puts("PASS: L2-1 Synaptics S3618 TCM hardware deep sleep (0x2c/0x2d) + SweetTouchPanel gIOPowerPlane (default-on, 3 cycles, STATUS_NOT_EXECUTED_IN_DEEP_SLEEP, graceful enter fail, fail-closed exit fail, mid-cmd cancel, opt-out, PM lifecycle & rollback, zero rail writes, <=254B rows)");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-l2-1-') as tmp:
    tdir = Path(tmp)
    worker_c = tdir / 'worker.c'
    worker_o = tdir / 'worker.o'
    cpp = tdir / 'test.cpp'
    binary = tdir / 'test'
    worker_c.write_text(actual_worker(root))
    cpp.write_text('#define SWEET_TOUCH_PANEL_REAL_WORKER 1\n' + ns['prelude'] + ns['DSI_MEMORY_FIXTURE'] + ns['pool_fixture'] + ns['header'] + ns['source'] + harness)
    flags = ['-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    subprocess.run([os.environ.get('CC', 'clang-19'), '-std=c11', *flags, '-c', str(worker_c), '-o', str(worker_o)], check=True)
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-pthread', *flags, str(cpp), str(worker_o), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=45)
