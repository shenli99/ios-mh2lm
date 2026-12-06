#!/usr/bin/env python3
"""Actual C5-12 clock-lower -> shared-requirement -> corner-lower coordination
contract against the shipped IOQcomClock provider and IOQcomGCC backend.
Usage: test-mh2lm-clock-scale-down.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

# Reuse the C5-10 harness (real kernel IOReturn codes + level-prefixed capture).
existing = Path(__file__).with_name('test-mh2lm-clock-rate-arb.py')
ns = {'__file__': str(existing), '__name__': 'scale_down_fixture', '__doc__': ''}
exec(compile(existing.read_text().split('\ntests = r\'\'\'\n')[0], str(existing), 'exec'), ns)

prelude = ns['prelude']
extra = ns['extra']
header = ns['header']
gcc_header = ns['gcc_header']
provider = ns['provider']
gcc_source = ns['gcc_source']

# Source-level C5-12 invariants.
arm = Path(sys.argv[1]).resolve() / 'iokit/Kernel/arm'
raw_h = (arm / 'IOQcomClock.h').read_text()
raw_cpp = (arm / 'IOQcomClock.cpp').read_text()
assert 'writeReg(' not in raw_cpp and 'writeRegister(' not in raw_cpp
assert 'beginScaledRateDown(' in raw_h and 'advanceScaledRateDown(' in raw_h and 'scaleRateDown(' in raw_h
assert 'sharedDomainRequiredCorner(' in raw_h

tests = r'''
static unsigned writes(){unsigned n=0;for(auto&o:trace)if(o.write)++n;return n;}
static bool logged(const std::string&n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static void clearLogs(){messages.clear();prefixedMessages.clear();}
static void setData(IOService*s,const char*k,const void*b,unsigned n){
 auto*d=OSData::withBytes(b,n);s->setProperty(k,d);d->release();
}
static IOService*clockNub(){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);return n;
}
static IOService*gccNub(){
 auto*n=fixtureAlloc<IOService>();
 uint32_t a=1,v=0x8150;
 setData(n,"sweet,gcc-abi",&a,4);
 setData(n,"sweet,gcc-variant",&v,4);
 return n;
}
static IOQcomClockProvider*startProvider(IOService*n){
 auto*p=fixtureAlloc<IOQcomClockProvider>();assert(p->start(n));return p;
}
static void setReg(uintptr_t pa,uint32_t off,uint32_t v){regs[pa+off]=v;}
static void resetGccRegs(bool startLow=false){
 trace.clear();regs.clear();
 setReg(0x0010b000u,0x00c,0x80000001u);
 setReg(0x0010b000u,0x038,0x00000001u);
 setReg(0x0010b000u,0x048,0x00000001u);
 setReg(0x00133000u,0x008,0x00000001u);
 setReg(0x00133000u,0x00c,0x00000001u);
 setReg(0x00133000u,0x010,0x80000000u);
 setReg(0x00133000u,0x014,startLow?0x00100003u:0x00100000u);
 setReg(0x00143000u,0x008,0x00000001u);
 setReg(0x00162000u,0x000,0x00000000u);
 setReg(0x00162000u,0x004,0x00000000u);
 setReg(0x00162000u,0x008,0x00000001u);
}
static IOQcomGCC*startGcc(IOService*n){
 auto*g=fixtureAlloc<IOQcomGCC>();assert(g->start(n));return g;
}

/* Second CX-domain clock controller used to verify cross-clock shared-domain
 * requirement retention (stage=shared-requirement). */
struct PeerCxController : IOQcomClockController {
 uint64_t hz=19200000ULL;
 uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE { return 4; }
 IOReturn copyClockInfo(uint32_t id,IOQcomClockInfo*info) APPLE_KEXT_OVERRIDE {
  if(id!=2||!info)return kIOReturnNotFound;
  memset(info,0,sizeof *info);
  info->controller=4;info->localID=2;info->kind=kIOQcomClockRCG;info->halt=kIOQcomHaltDelay;
  info->capabilities=kIOQcomCapQueryConfig|kIOQcomCapQueryRate|kIOQcomCapSetRate;
  info->domain=kIOQcomDomainCX;info->possibleCount=1;info->possible[0]={kIOQcomSourceXO,0,0};
  info->cornerMaxHz[0]=9600000ULL;info->cornerMaxHz[1]=19200000ULL;info->cornerMaxHz[2]=60000000ULL;
  return kIOReturnSuccess;
 }
 IOReturn copyClockState(uint32_t id,IOQcomClockState*st) APPLE_KEXT_OVERRIDE {
  if(id!=2||!st)return kIOReturnNotFound;
  memset(st,0,sizeof *st);st->configuredHz=hz;st->rateKnown=true;st->selected.source=kIOQcomSourceXO;
  return kIOReturnSuccess;
 }
 IOReturn setClockRate(uint32_t id,uint64_t target,IOQcomClockRate*r) APPLE_KEXT_OVERRIDE {
  if(id!=2||!r)return kIOReturnNotFound;
  r->fromHz=hz;hz=target;r->toHz=hz;r->parentSource=kIOQcomSourceXO;
  r->stores=2;r->polls=1;r->changed=true;r->completed=true;r->detail="divider-set";
  return kIOReturnSuccess;
 }
};

/* Mock async power-corner provider verifying:
 *  - no cross-provider lock hold (re-entrant calls into IOQcomClockProvider)
 *  - clock is ALREADY at lower frequency BEFORE lowerCorner() is invoked
 *  - separate ownCorner vs aggregateCorner / aggregateRetained reporting
 *  - Pending / Complete / Failed / Uncertain / Submit-failed transitions */
struct MockDownPower : IOQcomPowerCornerProvider {
 IOQcomClockProvider *clockProv=nullptr;
 uint32_t dom=kIOQcomDomainCX;
 bool allowLower=true;
 bool peerHeld=false;
 uint32_t peerCorner=kIOQcomCornerLowSVS;
 IOReturn submitRc=kIOReturnSuccess;
 IOReturn peerRc=kIOReturnSuccess;
 IOReturn statusRc=kIOReturnSuccess;
 uint64_t nextToken=6;
 unsigned requestCalls=0, lowerCalls=0, peerCalls=0, statusCalls=0;
 unsigned pendingBeforeComplete=0;
 uint32_t terminalState=kIOQcomPowerComplete;
 IOReturn terminalRc=kIOReturnSuccess;
 bool terminalUncertain=false;
 uint32_t lastOwn=0;
 uint32_t expectedCfgAtLower=0x00100003u;
 bool checkCfgAtLower=true;

 uint32_t powerDomainID(void) const APPLE_KEXT_OVERRIDE { return dom; }
 bool supportsCorner(uint32_t c) const APPLE_KEXT_OVERRIDE { return c>=kIOQcomCornerLowSVS; }
 IOReturn requestCorner(uint32_t c,uint64_t *token) APPLE_KEXT_OVERRIDE {
  requestCalls++;
  *token=nextToken++;
  lastOwn=c;
  return kIOReturnSuccess;
 }
 bool supportsLowerCorner(uint32_t c) const APPLE_KEXT_OVERRIDE {
  return allowLower&&(c==kIOQcomCornerMinSVS||c==kIOQcomCornerOff);
 }
 IOReturn lowerCorner(uint32_t c,uint64_t *token) APPLE_KEXT_OVERRIDE {
  /* Re-entrant check proves IOQcomClockProvider::fLock is NOT held! */
  if(clockProv){
   IOQcomRateArbitration view{};
   assert(clockProv->inspectRateConstraints(kIOQcomCCGCC,5,&view)==kIOReturnSuccess);
  }
  /* Ordering proof: hardware CFG MUST ALREADY be at lowered divider BEFORE lowerCorner! */
  if(checkCfgAtLower)assert(regs[0x00133014u]==expectedCfgAtLower);
  lowerCalls++;
  if(submitRc!=kIOReturnSuccess)return submitRc;
  lastOwn=c;
  *token=nextToken++;
  return kIOReturnSuccess;
 }
 IOReturn retainSharedPeerCorner(uint32_t c,uint64_t *token) APPLE_KEXT_OVERRIDE {
  peerCalls++;
  if(peerRc!=kIOReturnSuccess)return peerRc;
  peerHeld=true;
  peerCorner=c;
  *token=nextToken++;
  return kIOReturnSuccess;
 }
 IOReturn copyCornerStatus(uint64_t token,IOQcomPowerCornerStatus *st) APPLE_KEXT_OVERRIDE {
  if(clockProv){
   IOQcomRateArbitration view{};
   assert(clockProv->inspectRateConstraints(kIOQcomCCGCC,5,&view)==kIOReturnSuccess);
  }
  statusCalls++;
  memset(st,0,sizeof *st);
  st->token=token;st->domain=dom;
  if(statusRc!=kIOReturnSuccess)return statusRc;
  if(pendingBeforeComplete>0){
   pendingBeforeComplete--;
   st->state=kIOQcomPowerPending;
   st->result=kIOReturnSuccess;
   return kIOReturnSuccess;
  }
  st->state=terminalState;
  st->result=terminalRc;
  st->uncertain=terminalUncertain;
  st->ownCorner=lastOwn;
  st->aggregateCorner=(peerHeld&&peerCorner>lastOwn)?peerCorner:lastOwn;
  st->corner=st->aggregateCorner;
  st->aggregateRetained=(st->aggregateCorner>st->ownCorner);
  st->appliedLevel=(st->aggregateCorner>=kIOQcomCornerLowSVS)?64u:48u;
  st->confirmed=(terminalState==kIOQcomPowerComplete&&terminalRc==kIOReturnSuccess&&!terminalUncertain);
  return kIOReturnSuccess;
 }
};

int main(){
 const bool dumpRows=(getenv("MH2LM_SCALE_DOWN_DUMP")!=nullptr);
 auto*pn=clockNub();auto*prov=startProvider(pn);
 resetGccRegs(false); /* cc1:0x5 arrives at 19.2 MHz (LOW_SVS) */
 auto*gn=gccNub();auto*gcc=startGcc(gn);

 /* ---- T1: pre-gates (zero clock writes, zero power calls) ---- */
 {
  IOQcomRateScaleDownOp op{};
  unsigned w0=writes();
  assert(prov->beginScaledRateDown(1,5,"sd",0,kIOQcomSourceXO,&op)==kIOReturnBadArgument);
  assert(std::string(op.detail)=="invalid-target"&&writes()==w0);
  assert(prov->beginScaledRateDown(7,5,"sd",9600000ULL,kIOQcomSourceXO,&op)==kIOReturnNotReady);
  assert(std::string(op.detail)=="controller-absent"&&writes()==w0);
  assert(prov->beginScaledRateDown(1,99,"sd",9600000ULL,kIOQcomSourceXO,&op)==kIOReturnNotFound);
  assert(std::string(op.detail)=="descriptor-absent"&&writes()==w0);
  /* Upward / same-rate refused as not-downward */
  assert(prov->beginScaledRateDown(1,5,"sd",19200000ULL,kIOQcomSourceXO,&op)==kIOReturnBadArgument);
  assert(std::string(op.detail)=="not-downward"&&writes()==w0);
  assert(prov->beginScaledRateDown(1,5,"sd",60000000ULL,kIOQcomSourceXO,&op)==kIOReturnBadArgument);
  assert(std::string(op.detail)=="not-downward"&&writes()==w0);
  /* No corner drop within same corner ceiling (19.2 -> 14.4 MHz both <= 19.2 LOW_SVS) */
  assert(prov->beginScaledRateDown(1,5,"sd",14400000ULL,kIOQcomSourceXO,&op)==kIOReturnBadArgument);
  assert(std::string(op.detail)=="no-corner-lower"&&writes()==w0);
  /* Missing power provider -> zero clock writes */
  assert(prov->beginScaledRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="power-provider-absent"&&std::string(op.stage)=="corner-lower"&&writes()==w0);
  /* Origin rate unknown -> clockUncertain=true, zero writes */
  regs[0x00133014u]=0x00100100u; /* sel=1 gpll0 (unpriced -> rateKnown=false) */
  assert(prov->beginScaledRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,&op)==kIOReturnNotReady);
  assert(std::string(op.detail)=="origin-rate-unknown"&&op.clockUncertain&&writes()==w0);
  regs[0x00133014u]=0x00100000u;
 }

 auto*pwr=new MockDownPower();pwr->init();pwr->clockProv=prov;
 assert(prov->registerPowerProvider(pwr)==kIOReturnSuccess);

 /* Power provider does not support lowering -> zero clock writes */
 {
  pwr->allowLower=false;
  IOQcomRateScaleDownOp op{};
  unsigned w0=writes();
  assert(prov->beginScaledRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="corner-lower-unsupported"&&writes()==w0&&pwr->lowerCalls==0);
  pwr->allowLower=true;
 }

 /* ---- T2: clock-lower failure / uncertainty FORBIDS corner lowering ---- */
 {
  /* Case 2a: competing C5-10 constraint blocks lowering -> zero writes, zero lowerCalls */
  IOQcomRateConstraint hold{kIOQcomRateConstraintExact,19200000ULL,19200000ULL,kIOQcomSourceXO,false};
  IOQcomRateArbitration arb{};uint32_t holdTok=0;
  assert(prov->requestRateConstraint(1,5,"holder",&holdTok,&hold,&arb)==kIOReturnSuccess);
  IOQcomRateScaleDownOp op{};
  unsigned w0=writes();
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,5,&op)==kIOReturnBusy);
  assert(op.state==kIOQcomScaleDownFailed&&std::string(op.stage)=="clock-lower");
  assert(!op.clockLowered&&!op.powerRequested&&!op.powerLowered&&pwr->lowerCalls==0&&writes()==w0);
  assert(prov->releaseRateConstraint(holdTok,"holder",&arb)==kIOReturnSuccess);

  /* Case 2b: UPDATE timeout leaves clock state uncertain -> FORBID corner lowering */
  gccRateUpdateStuck=true;
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,5,&op)!=kIOReturnSuccess);
  gccRateUpdateStuck=false;
  assert(op.state==kIOQcomScaleDownFailed&&std::string(op.stage)=="clock-lower");
  assert(!op.clockLowered&&op.clockUncertain&&!op.powerRequested&&pwr->lowerCalls==0);
  regs[0x00133010u]=0x80000000u;regs[0x00133014u]=0x00100000u;

  /* Case 2c: CFG readback diverged -> clock state uncertain -> FORBID corner lowering */
  gccRateCfgIgnored=true;
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,5,&op)!=kIOReturnSuccess);
  gccRateCfgIgnored=false;
  assert(op.state==kIOQcomScaleDownFailed&&std::string(op.stage)=="clock-lower");
  assert(!op.clockLowered&&op.clockUncertain&&!op.powerRequested&&pwr->lowerCalls==0);
  regs[0x00133010u]=0x80000000u;regs[0x00133014u]=0x00100000u;
 }

 /* ---- T3: clock-domain shared requirement blocks corner lowering ---- */
 {
  auto*peerCC=new PeerCxController();peerCC->init();
  assert(prov->registerController(peerCC)==kIOReturnSuccess);
  IOQcomRateConstraint peerC{kIOQcomRateConstraintExact,19200000ULL,19200000ULL,kIOQcomSourceXO,false};
  IOQcomRateArbitration peerArb{};uint32_t peerTok=0;
  assert(prov->requestRateConstraint(4,2,"peer-clk",&peerTok,&peerC,&peerArb)==kIOReturnSuccess);
  clearLogs();
  IOQcomRateScaleDownOp op{};
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,5,&op)==kIOReturnSuccess);
  assert(op.state==kIOQcomScaleDownComplete&&op.clockLowered&&op.resolvedHz==9600000ULL);
  assert(op.sharedBlocked&&op.aggregateRetained&&!op.powerRequested&&pwr->lowerCalls==0);
  assert(op.ownCorner==kIOQcomCornerMinSVS&&op.aggregateCorner==kIOQcomCornerLowSVS);
  assert(std::string(op.stage)=="shared-requirement"&&std::string(op.detail)=="shared-clock-requires-corner");
  assert(logged("phase=scale-down-clock result=0 stage=clock-lower detail=clock-lowered"));
  assert(logged("stage=shared-requirement detail=shared-clock-requires-corner domain=cx own=min-svs agg=low-svs retained=1 ptok=0"));
  IOQcomRateArbitration rel{};
  assert(prov->releaseRateConstraint(op.rateToken,"sd",&rel)==kIOReturnSuccess);
  assert(prov->releaseRateConstraint(peerTok,"peer-clk",&rel)==kIOReturnSuccess);
  assert(prov->withdrawController(peerCC)==kIOReturnSuccess);peerCC->release();
  regs[0x00133014u]=0x00100000u;
 }

 /* ---- T4: standalone downward (clock FIRST, then Pending->Complete corner lower) ---- */
 {
  clearLogs();
  pwr->peerHeld=false;pwr->pendingBeforeComplete=2;pwr->lowerCalls=0;
  IOQcomRateScaleDownOp op{};
  assert(prov->beginScaledRateDown(1,5,"scale-down",9600000ULL,kIOQcomSourceXO,&op)==kIOReturnSuccess);
  assert(op.state==kIOQcomScaleDownWaitingPower&&op.clockLowered&&op.resolvedHz==9600000ULL);
  assert(op.powerRequested&&!op.powerLowered&&pwr->lowerCalls==1&&regs[0x00133014u]==0x00100003u);
  /* Pending x2 -> NotReady, clock stays at 9.6 MHz */
  assert(prov->advanceScaledRateDown("scale-down",&op)==kIOReturnNotReady);
  assert(op.state==kIOQcomScaleDownWaitingPower&&!op.powerLowered);
  assert(prov->advanceScaledRateDown("scale-down",&op)==kIOReturnNotReady);
  assert(op.state==kIOQcomScaleDownWaitingPower&&!op.powerLowered);
  /* Complete -> standalone aggregate drops too (retained=0, agg=min-svs, level=48) */
  assert(prov->advanceScaledRateDown("scale-down",&op)==kIOReturnSuccess);
  assert(op.state==kIOQcomScaleDownComplete&&op.powerLowered&&!op.aggregateRetained);
  assert(op.ownCorner==kIOQcomCornerMinSVS&&op.aggregateCorner==kIOQcomCornerMinSVS&&op.appliedLevel==48);
  assert(std::string(op.detail)=="corner-lowered");
  /* Strict ordering proof: rate-store < scale-down-clock < scale-down-power-req < scale-down-power-ack */
  size_t iStore=0,iClk=0,iReq=0,iAck=0;
  for(size_t i=0;i<messages.size();i++){
   if(messages[i].find("phase=rate-store")!=std::string::npos)iStore=i+1;
   if(messages[i].find("phase=scale-down-clock")!=std::string::npos)iClk=i+1;
   if(messages[i].find("phase=scale-down-power-req")!=std::string::npos)iReq=i+1;
   if(messages[i].find("phase=scale-down-power-ack")!=std::string::npos)iAck=i+1;
  }
  assert(iStore>0&&iStore<iClk&&iClk<iReq&&iReq<iAck);
  IOQcomRateArbitration rel{};
  assert(prov->releaseRateConstraint(op.rateToken,"scale-down",&rel)==kIOReturnSuccess);
  regs[0x00133014u]=0x00100000u;
 }

 /* ---- T5: shared power peer retains aggregate while own vote lowers ---- */
 {
  clearLogs();
  pwr->peerHeld=true;pwr->peerCorner=kIOQcomCornerLowSVS;pwr->pendingBeforeComplete=1;
  IOQcomRateScaleDownOp op{};
  assert(prov->scaleRateDown(1,5,"scale-down",9600000ULL,kIOQcomSourceXO,10,&op)==kIOReturnSuccess);
  assert(op.state==kIOQcomScaleDownComplete&&op.clockLowered&&op.powerLowered&&op.aggregateRetained);
  assert(op.ownCorner==kIOQcomCornerMinSVS&&op.aggregateCorner==kIOQcomCornerLowSVS&&op.appliedLevel==64);
  assert(std::string(op.detail)=="corner-lowered-agg-retained");
  assert(logged("own=min-svs agg=low-svs level=64 retained=1"));
  IOQcomRateArbitration rel{};
  assert(prov->releaseRateConstraint(op.rateToken,"scale-down",&rel)==kIOReturnSuccess);
  regs[0x00133014u]=0x00100000u;
 }

 /* ---- T6: corner-lower failures keep known lower clock and mark power uncertain ---- */
 {
  IOQcomRateArbitration rel{};
  /* 6a: submit failure */
  pwr->submitRc=kIOReturnIOError;
  IOQcomRateScaleDownOp op{};
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,5,&op)==kIOReturnIOError);
  assert(op.state==kIOQcomScaleDownFailed&&std::string(op.stage)=="corner-lower");
  assert(op.clockLowered&&op.resolvedHz==9600000ULL&&regs[0x00133014u]==0x00100003u);
  assert(op.powerUncertain&&!op.powerLowered);
  assert(prov->releaseRateConstraint(op.rateToken,"sd",&rel)==kIOReturnSuccess);
  pwr->submitRc=kIOReturnSuccess;regs[0x00133014u]=0x00100000u;

  /* 6b: poll Failed */
  pwr->terminalState=kIOQcomPowerFailed;pwr->terminalRc=kIOReturnIOError;
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,5,&op)==kIOReturnIOError);
  assert(op.state==kIOQcomScaleDownFailed&&std::string(op.stage)=="corner-lower");
  assert(op.clockLowered&&op.resolvedHz==9600000ULL&&regs[0x00133014u]==0x00100003u);
  assert(op.powerUncertain&&!op.powerLowered);
  assert(prov->releaseRateConstraint(op.rateToken,"sd",&rel)==kIOReturnSuccess);
  pwr->terminalState=kIOQcomPowerComplete;pwr->terminalRc=kIOReturnSuccess;regs[0x00133014u]=0x00100000u;

  /* 6c: poll Uncertain */
  pwr->terminalState=kIOQcomPowerUncertain;pwr->terminalUncertain=true;
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,5,&op)==kIOReturnIOError);
  assert(op.clockLowered&&op.resolvedHz==9600000ULL&&op.powerUncertain&&!op.powerLowered);
  assert(std::string(op.detail)=="power-lower-uncertain");
  assert(prov->releaseRateConstraint(op.rateToken,"sd",&rel)==kIOReturnSuccess);
  pwr->terminalState=kIOQcomPowerComplete;pwr->terminalUncertain=false;regs[0x00133014u]=0x00100000u;

  /* 6d: poll Timeout */
  pwr->pendingBeforeComplete=50;
  assert(prov->scaleRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,3,&op)==kIOReturnTimeout);
  assert(op.clockLowered&&op.resolvedHz==9600000ULL&&op.powerUncertain&&!op.powerLowered);
  assert(std::string(op.detail)=="power-lower-timeout");
  assert(prov->releaseRateConstraint(op.rateToken,"sd",&rel)==kIOReturnSuccess);
  pwr->pendingBeforeComplete=0;regs[0x00133014u]=0x00100000u;

  /* 6e: power provider withdrawn mid-wait */
  pwr->pendingBeforeComplete=5;
  assert(prov->beginScaledRateDown(1,5,"sd",9600000ULL,kIOQcomSourceXO,&op)==kIOReturnSuccess);
  assert(prov->withdrawPowerProvider(pwr)==kIOReturnSuccess);
  assert(prov->advanceScaledRateDown("sd",&op)==kIOReturnNotReady);
  assert(op.clockLowered&&op.resolvedHz==9600000ULL&&op.powerUncertain&&!op.powerLowered);
  assert(std::string(op.detail)=="power-provider-withdrawn");
  assert(prov->releaseRateConstraint(op.rateToken,"sd",&rel)==kIOReturnSuccess);
  assert(prov->registerPowerProvider(pwr)==kIOReturnSuccess);
  pwr->pendingBeforeComplete=0;regs[0x00133014u]=0x00100000u;
 }

 /* ---- T7: board-shaped diagnoseRateScaleDown (with MH2LM_SCALE_DOWN_DUMP=1) ---- */
 {
  resetGccRegs(false);
  gcc->fWrites=12; /* match post-C5-11 cumulative writes=12 */
  prov->fNextRateToken=6; /* match post-C5-11 rtok=5 -> C5-12 rtok=6 */
  pwr->nextToken=7; /* token 7 = peer floor, token 8 = own lower vote */
  pwr->peerHeld=false;pwr->pendingBeforeComplete=0;pwr->lowerCalls=0;pwr->peerCalls=0;
  clearLogs();
  auto*diag=fixtureAlloc<IOService>();diag->setName("sweetclock-diag");
  uint64_t stores=0;
  unsigned lowered=prov->diagnoseRateScaleDown(diag,&stores);
  assert(lowered==1&&stores==4&&gcc->fWrites==16&&regs[0x00133014u]==0x00100000u);
  assert(pwr->peerCalls==1&&pwr->lowerCalls==1);
  for(auto&m:prefixedMessages){
   assert(m.size()<=254);
   if(dumpRows)fputs(m.c_str(),stderr);
  }
  assert(logged("phase=scale-down-clock result=0 stage=clock-lower detail=clock-lowered"));
  assert(logged("phase=scale-down-power-req result=0 stage=corner-lower domain=cx corner=low-svs->min-svs ptok=8"));
  assert(logged("phase=scale-down-power-ack result=0 stage=corner-lower domain=cx own=min-svs agg=low-svs level=64 retained=1 ptok=8 polls=1"));
  assert(logged("phase=scale-down-done result=0 detail=down-verified samples=1 ptok=8 own=min-svs agg=low-svs level=64 retained=1 from=19200000 to=9600000 stores=4"));
  diag->release();
 }

 assert(prov->withdrawPowerProvider(pwr)==kIOReturnSuccess);pwr->release();
 gcc->stop(gn);gcc->release();gn->release();
 prov->stop(pn);prov->release();pn->release();
 puts("PASS: actual C5-12 clock-lower -> shared-requirement -> corner-lower coordination contract; downward-only and power-capability pre-gates, zero corner-lower calls on clock conflict/update-timeout/readback-diverged uncertainty, cross-clock shared-domain requirement retention, strict clock-before-power ordering with non-locked re-entrancy, standalone vs shared-peer own/aggregate separation, retained known lower frequency with uncertain power state on submit/fail/uncertain/timeout/withdraw, and board-shaped diagnoseRateScaleDown under the 254-byte console budget");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-scale-down-') as td:
    cpp = Path(td) / 'test.cpp'
    binary = Path(td) / 'test'
    cpp.write_text('\n'.join([prelude, extra, header, gcc_header, provider, gcc_source, tests]))
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
