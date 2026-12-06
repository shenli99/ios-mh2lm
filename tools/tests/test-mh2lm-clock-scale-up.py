#!/usr/bin/env python3
"""Actual C5-11 corner-raise -> clock-rate-raise coordination contract against
the shipped IOQcomClock provider and IOQcomGCC backend.
Usage: test-mh2lm-clock-scale-up.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

# Reuse the C5-10 harness (which already patches real kernel IOReturn codes
# and level-prefixed message capture) up to its tests string.
existing = Path(__file__).with_name('test-mh2lm-clock-rate-arb.py')
ns = {'__file__': str(existing), '__name__': 'scale_up_fixture', '__doc__': ''}
exec(compile(existing.read_text().split('\ntests = r\'\'\'\n')[0], str(existing), 'exec'), ns)

prelude = ns['prelude']
extra = ns['extra']
header = ns['header']
gcc_header = ns['gcc_header']
provider = ns['provider']
gcc_source = ns['gcc_source']

# Source-level C5-11 invariants.
arm = Path(sys.argv[1]).resolve() / 'iokit/Kernel/arm'
raw_h = (arm / 'IOQcomClock.h').read_text()
raw_cpp = (arm / 'IOQcomClock.cpp').read_text()
raw_gcc = (arm / 'IOQcomGCC.cpp').read_text()
assert 'writeReg(' not in raw_cpp and 'writeRegister(' not in raw_cpp
assert 'registerPowerProvider(' in raw_h and 'withdrawPowerProvider(' in raw_h
assert 'beginScaledRateUp(' in raw_h and 'advanceScaledRateUp(' in raw_h and 'scaleRateUp(' in raw_h
assert '{9600000ULL,19200000ULL,60000000ULL}' in raw_gcc

tests = r'''
static unsigned writes(){unsigned n=0;for(auto&o:trace)if(o.write)++n;return n;}
static bool logged(const std::string&n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static unsigned counted(const std::string&n){unsigned c=0;for(auto&m:messages)if(m.find(n)!=std::string::npos)++c;return c;}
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

/* Mock async power-corner provider verifying:
 *  - no cross-provider lock hold (re-entrantly calls provider->inspectRateConstraints)
 *  - Pending/Complete/Failed/Uncertain transitions
 *  - zero lower calls on clock-apply failure */
struct MockPowerProvider : IOQcomPowerCornerProvider {
 IOQcomClockProvider *clockProv=nullptr;
 uint32_t dom=kIOQcomDomainCX;
 bool allowLowSVS=true;
 IOReturn submitRc=kIOReturnSuccess;
 uint64_t nextToken=6;
 uint32_t lastRequestedCorner=0;
 unsigned requestCalls=0, lowerCalls=0, statusCalls=0;
 unsigned pendingBeforeComplete=0;
 uint32_t terminalState=kIOQcomPowerComplete;
 IOReturn terminalRc=kIOReturnSuccess;
 uint32_t appliedLevel=64;
 bool terminalUncertain=false;
 unsigned writesAtAck=0;

 uint32_t powerDomainID(void) const APPLE_KEXT_OVERRIDE { return dom; }
 bool supportsCorner(uint32_t corner) const APPLE_KEXT_OVERRIDE {
  return allowLowSVS && corner>=kIOQcomCornerLowSVS && corner<=kIOQcomCornerTurbo;
 }
 IOReturn requestCorner(uint32_t corner,uint64_t *token) APPLE_KEXT_OVERRIDE {
  /* Re-entrant check proves IOQcomClockProvider::fLock is NOT held here! */
  if(clockProv){
   IOQcomRateArbitration view{};
   assert(clockProv->inspectRateConstraints(kIOQcomCCGCC,5,&view)==kIOReturnSuccess);
  }
  requestCalls++;
  if(corner<lastRequestedCorner)lowerCalls++;
  if(submitRc!=kIOReturnSuccess)return submitRc;
  lastRequestedCorner=corner;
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
  st->token=token;st->domain=dom;st->corner=lastRequestedCorner;
  if(pendingBeforeComplete>0){
   pendingBeforeComplete--;
   st->state=kIOQcomPowerPending;
   st->result=kIOReturnSuccess;
   return kIOReturnSuccess;
  }
  st->state=terminalState;
  st->result=terminalRc;
  st->uncertain=terminalUncertain;
  st->appliedLevel=(terminalState==kIOQcomPowerComplete)?appliedLevel:0;
  st->confirmed=(terminalState==kIOQcomPowerComplete&&!terminalUncertain&&terminalRc==kIOReturnSuccess);
  if(st->confirmed)writesAtAck=writes();
  return kIOReturnSuccess;
 }
};

int main(){
 /* ---- T1: missing power provider, vendor corner table, and upward-only gates ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs(/*startLow=*/true); /* cc1:0x5 at 9.6 MHz (VDD_MIN) */
  auto*gn=gccNub();auto*g=startGcc(gn);
  /* Verify vendor rate_max table was published on cc1:0x5 */
  IOQcomClockInfo info{};
  assert(g->copyClockInfo(5,&info)==kIOReturnSuccess);
  assert(info.domain==kIOQcomDomainCX);
  assert(info.cornerMaxHz[0]==9600000ull&&info.cornerMaxHz[1]==19200000ull&&info.cornerMaxHz[2]==60000000ull);
  IOQcomClockInfo br{};
  assert(g->copyClockInfo(1,&br)==kIOReturnSuccess&&br.cornerMaxHz[0]==0);

  IOQcomRateScaleOp op{};
  /* No power provider -> MUST refuse before any clock write */
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,&op)==kIOReturnUnsupported);
  assert(std::string(op.stage)=="power-request"&&std::string(op.detail)=="power-provider-absent");
  assert(writes()==0&&regs[0x00133014u]==0x100003u);

  /* Wrong domain power provider -> power-provider-absent */
  auto*wrongDom=new MockPowerProvider();wrongDom->init();wrongDom->dom=2;wrongDom->clockProv=p;
  assert(p->registerPowerProvider(wrongDom)==kIOReturnSuccess);
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="power-provider-absent"&&writes()==0);
  /* Duplicate registration refused with Busy */
  auto*mp=new MockPowerProvider();mp->init();mp->clockProv=p;
  assert(p->registerPowerProvider(mp)==kIOReturnBusy);
  assert(p->withdrawPowerProvider(wrongDom)==kIOReturnSuccess);wrongDom->release();

  /* Register valid CX provider */
  assert(p->registerPowerProvider(mp)==kIOReturnSuccess);
  /* Unsupported corner */
  mp->allowLowSVS=false;
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="corner-unsupported"&&mp->requestCalls==0&&writes()==0);
  mp->allowLowSVS=true;

  /* Non-upward (equal or downward) refused */
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",9600000,kIOQcomSourceXO,&op)==kIOReturnBadArgument);
  assert(std::string(op.detail)=="not-upward"&&mp->requestCalls==0);
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",4800000,kIOQcomSourceXO,&op)==kIOReturnBadArgument);
  assert(std::string(op.detail)=="not-upward"&&mp->requestCalls==0);

  /* Rate above declared cornerMaxHz table (> 60 MHz) refused */
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",75000000,kIOQcomSourceXO,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="rate-above-table"&&mp->requestCalls==0);

  /* Clock without setRate / corner table refused */
  assert(p->beginScaledRateUp(kIOQcomCCGCC,1,"c",19200000,kIOQcomSourceXO,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="capability-absent"&&mp->requestCalls==0);

  /* Power submit failure -> zero clock writes */
  mp->submitRc=kIOReturnBusy;
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,&op)==kIOReturnBusy);
  assert(std::string(op.stage)=="power-request"&&std::string(op.detail)=="power-request-failed"&&writes()==0);
  mp->submitRc=kIOReturnSuccess;

  assert(p->withdrawPowerProvider(mp)==kIOReturnSuccess);mp->release();
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T2: Async Pending -> Complete ordering (power ACK strictly before clock write) ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs(/*startLow=*/true);
  auto*gn=gccNub();auto*g=startGcc(gn);
  auto*mp=new MockPowerProvider();mp->init();mp->clockProv=p;
  mp->pendingBeforeComplete=3;
  assert(p->registerPowerProvider(mp)==kIOReturnSuccess);

  IOQcomRateScaleOp op{};
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"scale-up",19200000,kIOQcomSourceXO,&op)==kIOReturnSuccess);
  assert(op.state==kIOQcomScaleWaitingPower&&op.powerRequested&&!op.powerConfirmed&&!op.clockApplied);
  assert(op.powerToken==6&&writes()==0&&regs[0x00133014u]==0x100003u);

  /* 3 Pending polls -> ZERO clock writes! */
  for(unsigned i=0;i<3;i++){
   assert(p->advanceScaledRateUp("scale-up",&op)==kIOReturnNotReady);
   assert(op.state==kIOQcomScaleWaitingPower&&std::string(op.detail)=="power-pending");
   assert(writes()==0&&regs[0x00133014u]==0x100003u);
  }
  /* 4th poll completes power -> THEN writes clock divider! */
  assert(p->advanceScaledRateUp("scale-up",&op)==kIOReturnSuccess);
  assert(op.state==kIOQcomScaleComplete&&op.powerConfirmed&&op.clockApplied&&op.powerHeld);
  assert(op.resolvedHz==19200000&&op.stores==2&&op.appliedLevel==64&&op.powerPolls==4);
  assert(mp->writesAtAck==0&&writes()==2&&regs[0x00133014u]==0x100000u);
  /* Verify log line order: scale-power-req < scale-power-ack < rate-store < scale-apply */
  size_t idxReq=0, idxAck=0, idxStore=0, idxApply=0;
  for(size_t i=0;i<messages.size();i++){
   if(messages[i].find("phase=scale-power-req")!=std::string::npos)idxReq=i+1;
   if(messages[i].find("phase=scale-power-ack")!=std::string::npos)idxAck=i+1;
   if(messages[i].find("phase=rate-store")!=std::string::npos&&!idxStore)idxStore=i+1;
   if(messages[i].find("phase=scale-apply")!=std::string::npos)idxApply=i+1;
  }
  assert(idxReq>0&&idxReq<idxAck&&idxAck<idxStore&&idxStore<idxApply);

  IOQcomRateArbitration rel{};
  assert(p->releaseRateConstraint(op.rateToken,"scale-up",&rel)==kIOReturnSuccess);
  assert(p->withdrawPowerProvider(mp)==kIOReturnSuccess);mp->release();
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T3: Power Failed / Uncertain / Timeout / Withdrawn -> ZERO clock writes ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs(/*startLow=*/true);
  auto*gn=gccNub();auto*g=startGcc(gn);
  auto*mp=new MockPowerProvider();mp->init();mp->clockProv=p;
  assert(p->registerPowerProvider(mp)==kIOReturnSuccess);

  IOQcomRateScaleOp op{};
  /* Failed */
  mp->terminalState=kIOQcomPowerFailed;mp->terminalRc=kIOReturnIOError;
  assert(p->scaleRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,5,&op)==kIOReturnIOError);
  assert(op.state==kIOQcomScaleFailed&&std::string(op.stage)=="power-wait"&&std::string(op.detail)=="power-failed");
  assert(!op.powerConfirmed&&!op.clockApplied&&writes()==0&&regs[0x00133014u]==0x100003u);

  /* Uncertain */
  mp->terminalState=kIOQcomPowerUncertain;mp->terminalUncertain=true;mp->terminalRc=kIOReturnTimeout;
  assert(p->scaleRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,5,&op)==kIOReturnTimeout);
  assert(op.state==kIOQcomScaleFailed&&op.powerUncertain&&std::string(op.detail)=="power-uncertain");
  assert(writes()==0&&regs[0x00133014u]==0x100003u);

  /* Timeout while pending */
  mp->terminalState=kIOQcomPowerComplete;mp->terminalUncertain=false;mp->terminalRc=kIOReturnSuccess;
  mp->pendingBeforeComplete=10;
  assert(p->scaleRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,3,&op)==kIOReturnTimeout);
  assert(op.state==kIOQcomScaleFailed&&op.powerUncertain&&op.powerPolls==3&&std::string(op.detail)=="power-timeout");
  assert(writes()==0&&regs[0x00133014u]==0x100003u);

  /* Withdrawn mid-wait */
  mp->pendingBeforeComplete=5;
  assert(p->beginScaledRateUp(kIOQcomCCGCC,5,"c",19200000,kIOQcomSourceXO,&op)==kIOReturnSuccess);
  assert(p->withdrawPowerProvider(mp)==kIOReturnSuccess);
  assert(p->advanceScaledRateUp("c",&op)==kIOReturnNotReady);
  assert(std::string(op.detail)=="power-provider-withdrawn"&&op.powerUncertain&&writes()==0);
  mp->release();

  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T4: Clock-apply failure after power ACK NEVER lowers power ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs(/*startLow=*/true);
  auto*gn=gccNub();auto*g=startGcc(gn);
  auto*mp=new MockPowerProvider();mp->init();mp->clockProv=p;
  assert(p->registerPowerProvider(mp)==kIOReturnSuccess);

  /* Blocker holds Exact 9.6 MHz -> C5-10 rejects 19.2 MHz after power ACK */
  uint32_t blockTok=0;
  IOQcomRateConstraint bc={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,false};
  IOQcomRateArbitration barb{};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"blocker",&blockTok,&bc,&barb)==kIOReturnSuccess);

  IOQcomRateScaleOp op{};
  assert(p->scaleRateUp(kIOQcomCCGCC,5,"scale-up",19200000,kIOQcomSourceXO,5,&op)==kIOReturnBusy);
  assert(op.state==kIOQcomScaleFailed&&std::string(op.stage)=="clock-apply"&&std::string(op.detail)=="exact-conflict");
  assert(op.powerConfirmed&&op.powerHeld&&!op.clockApplied&&op.stores==0);
  assert(mp->lowerCalls==0&&regs[0x00133014u]==0x100003u);

  assert(p->releaseRateConstraint(blockTok,"blocker",&barb)==kIOReturnSuccess);

  /* HW update timeout during clock-apply -> powerHeld=true, ZERO power lowering */
  gccRateUpdateStuck=true;
  assert(p->scaleRateUp(kIOQcomCCGCC,5,"scale-up",19200000,kIOQcomSourceXO,5,&op)==kIOReturnNotReady);
  assert(op.state==kIOQcomScaleFailed&&std::string(op.stage)=="clock-apply"&&std::string(op.detail)=="update-timeout");
  assert(op.powerConfirmed&&op.powerHeld&&!op.clockApplied&&op.stores==2&&mp->lowerCalls==0);
  gccRateUpdateStuck=false;

  assert(p->withdrawPowerProvider(mp)==kIOReturnSuccess);mp->release();
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T6: Board-shaped diagnoseRateScaleUp + 254-byte row budget ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs(/*startLow=*/false);
  auto*gn=gccNub();auto*g=startGcc(gn);
  auto*mp=new MockPowerProvider();mp->init();mp->clockProv=p;
  mp->pendingBeforeComplete=1;
  mp->nextToken=6;
  assert(p->registerPowerProvider(mp)==kIOReturnSuccess);
  /* Match real boot post-C5-04 + C5-10 state: 8 writes already recorded */
  g->fWrites=8;
  clearLogs();trace.clear();
  auto*diag=fixtureAlloc<IOService>();diag->setName("sweetclock-diag");
  uint64_t scaleStores=0;
  unsigned scaled=p->diagnoseRateScaleUp(diag,&scaleStores);
  diag->release();
  assert(scaled==1&&scaleStores==4&&writes()==4);
  assert(regs[0x00133014u]==0x100000u&&(regs[0x00133010u]&1u)==0u);
  assert(counted("phase=scale-power-req")==1);
  assert(counted("phase=scale-power-ack")==1);
  assert(counted("phase=scale-apply")==1);
  assert(counted("phase=scale-done")==1);
  assert(counted("phase=rate-store")==4);
  assert(logged("phase=scale-done result=0 detail=scale-verified samples=1 ptok=6 "
                "corner=min-svs->low-svs level=64 from=9600000 to=19200000 "
                "stores=4 polls=4 power-held=1 writes=12"));
  /* Every prefixed row strictly <= 254 bytes */
  size_t maxLen=0;
  for(auto&line:prefixedMessages){
   std::string t=line;
   while(!t.empty()&&(t.back()=='\n'||t.back()=='\r'))t.pop_back();
   if(t.size()>maxLen)maxLen=t.size();
   assert(t.size()<=254);
  }
  assert(maxLen>0&&maxLen<=254);
  if(getenv("MH2LM_SCALE_DUMP")){
   for(auto&line:prefixedMessages)fprintf(stderr,"%s",line.c_str());
  }
  assert(p->withdrawPowerProvider(mp)==kIOReturnSuccess);mp->release();
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 printf("PASS: actual C5-11 corner-raise -> clock-rate-raise coordination contract; vendor CX cornerMaxHz table on cc1:0x5, power-provider-absent/corner-unsupported/not-upward/rate-above-table/submit-failed zero-write refusals, asynchronous Pending->Complete ordering with verified non-locked cross-provider calls and power-ack strictly before clock write, zero clock writes on power Failed/Uncertain/Timeout/Withdrawn, retained power (zero lowering) on clock-apply conflict or update-timeout, and board-shaped diagnoseRateScaleUp under the 254-byte console budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-scale-') as d:
    src = Path(d) / 'test.cpp'
    bin_path = Path(d) / 'test'
    src.write_text(
        prelude + '\n' + extra + '\n' + header + '\n' + gcc_header + '\n' +
        provider + '\n' + gcc_source + '\n' + tests
    )
    cmd = ['clang++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined',
           '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Wno-unused-function',
           '-Wno-unused-parameter', '-Wno-mismatched-tags',
           '-DARM64_BOARD_CONFIG_MH2LM=1',
           str(src), '-o', str(bin_path)]
    compiled = subprocess.run(cmd, capture_output=True, text=True)
    if compiled.returncode != 0:
        sys.stderr.write(compiled.stdout + compiled.stderr)
        sys.exit(compiled.returncode)
    ran = subprocess.run([str(bin_path)], capture_output=True, text=True)
    if ran.stderr:
        sys.stderr.write(ran.stderr)
    sys.stdout.write(ran.stdout)
    sys.exit(ran.returncode)
