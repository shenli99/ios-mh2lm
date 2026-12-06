#!/usr/bin/env python3
"""Actual C5-10 shared rate constraint arbitration (min/max/exact) and
deterministic zero-write conflict rejection against the shipped IOQcomClock
provider and IOQcomGCC backend.
Usage: test-mh2lm-clock-rate-arb.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

# Reuse the GCC + Clock provider harness up to its own tests string.
existing = Path(__file__).with_name('test-mh2lm-gcc-backend.py')
ns = {'__file__': str(existing), '__name__': 'rate_arb_fixture', '__doc__': ''}
exec(compile(existing.read_text().split('\ntests = r\'\'\'\n')[0], str(existing), 'exec'), ns)

prelude = ns['prelude']
extra = ns['extra']
header = ns['header']
gcc_header = ns['gcc_header']
provider = ns['provider']
gcc_source = ns['gcc_source']

# Replace fixture placeholder IOReturn codes with exact kernel IOReturn.h
# numbers so line-length checks and MH2LM_ARB_DUMP rows match real silicon.
ior_old = (
    'constexpr int kIOReturnSuccess=0,kIOReturnNotReady=1,kIOReturnBadArgument=2,'
    'kIOReturnIOError=3,kIOReturnUnsupported=4,kIOReturnBusy=5,kIOReturnNoMemory=6,'
    'kIOReturnAborted=7,kIOReturnNoResources=8,kIOReturnTimeout=9,kIOReturnNotFound=10,'
    'kIOReturnNotPermitted=11,kIOReturnNotOpen=12,kIOReturnExclusiveAccess=13;'
)
ior_new = (
    'constexpr int kIOReturnSuccess=0,kIOReturnNotReady=-536870184,'
    'kIOReturnBadArgument=-536870206,kIOReturnIOError=-536870198,'
    'kIOReturnUnsupported=-536870201,kIOReturnBusy=-536870187,'
    'kIOReturnNoMemory=-536870211,kIOReturnAborted=-536870165,'
    'kIOReturnNoResources=-536870210,kIOReturnTimeout=-536870186,'
    'kIOReturnNotFound=-536870160,kIOReturnNotPermitted=-536870174,'
    'kIOReturnNotOpen=-536870195,kIOReturnExclusiveAccess=-536870203;'
)
assert ior_old in prelude, 'IOReturn anchor moved in display-service prelude'
prelude = prelude.replace(ior_old, ior_new)

# Record log level beside each message so console budget and WARN/INFO checks
# inspect the exact 7-byte prefix ("[INFO] " / "[WARN] ") the ring carries.
log_old = (
    'static std::vector<std::string> messages;\n'
    'static void quiet(const char*fmt,...){char text[2048];va_list a;va_start(a,fmt);'
    'vsnprintf(text,sizeof(text),fmt,a);va_end(a);messages.push_back(text);}\n'
    '#define IOLog quiet\n'
    '#define SWEET_LOG_INFO quiet\n'
    '#define SWEET_LOG_WARN quiet\n'
    '#define SWEET_LOG_ERROR quiet'
)
log_new = (
    'static std::vector<std::string> messages;\n'
    'static std::vector<std::string> prefixedMessages;\n'
    'static void quietLevel(const char*lvl,const char*fmt,...){char text[2048];va_list a;'
    'va_start(a,fmt);vsnprintf(text,sizeof(text),fmt,a);va_end(a);messages.push_back(text);'
    'prefixedMessages.push_back(std::string(lvl)+text);}\n'
    'static void quiet(const char*fmt,...){char text[2048];va_list a;va_start(a,fmt);'
    'vsnprintf(text,sizeof(text),fmt,a);va_end(a);messages.push_back(text);'
    'prefixedMessages.push_back(std::string("[INFO] ")+text);}\n'
    '#define IOLog quiet\n'
    '#define SWEET_LOG_INFO(...) quietLevel("[INFO] ",__VA_ARGS__)\n'
    '#define SWEET_LOG_WARN(...) quietLevel("[WARN] ",__VA_ARGS__)\n'
    '#define SWEET_LOG_ERROR(...) quietLevel("[ERROR] ",__VA_ARGS__)'
)
assert log_old in prelude, 'SWEET_LOG anchor moved in display-service prelude'
prelude = prelude.replace(log_old, log_new)

# Source-level C5-10 invariants: provider stays MMIO-write-free and exposes the
# arbitration contract and cleanup hooks.
arm = Path(sys.argv[1]).resolve() / 'iokit/Kernel/arm'
raw_h = (arm / 'IOQcomClock.h').read_text()
raw_cpp = (arm / 'IOQcomClock.cpp').read_text()
assert 'writeReg(' not in raw_cpp and 'writeRegister(' not in raw_cpp
assert 'requestRateConstraint(' in raw_h and 'releaseRateConstraint(' in raw_h
assert 'inspectRateConstraints(' in raw_h
assert 'rateConstraintForget(' in raw_cpp
assert 'memset(fRateEntries,0,sizeof fRateEntries);' in raw_cpp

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
static void resetGccRegs(){
 trace.clear();regs.clear();
 setReg(0x0010b000u,0x00c,0x80000001u);
 setReg(0x0010b000u,0x038,0x00000001u);
 setReg(0x0010b000u,0x048,0x00000001u);
 setReg(0x00133000u,0x008,0x00000001u);
 setReg(0x00133000u,0x00c,0x00000001u);
 setReg(0x00133000u,0x010,0x80000000u);
 setReg(0x00133000u,0x014,0x00100000u);
 setReg(0x00143000u,0x008,0x00000001u);
 setReg(0x00162000u,0x000,0x00000000u);
 setReg(0x00162000u,0x004,0x00000000u);
 setReg(0x00162000u,0x008,0x00000001u);
}
static IOQcomGCC*startGcc(IOService*n){
 auto*g=fixtureAlloc<IOQcomGCC>();assert(g->start(n));return g;
}

/* Mock multi-clock controller for dual-parent mux, upstream parent-child tree,
 * pinned/shared/table-full/rounding-violation edge cases. */
struct MockRateClock {
 IOQcomClockInfo info;
 uint64_t hz;
 uint32_t parent;
 bool rateKnown;
 bool allowGpll0;
 bool badRound;
 bool hwFailAfterWrite;
 uint64_t stateReads;
 uint64_t rateWrites;
};
struct MockRateController : IOQcomClockController {
 uint32_t id;
 uint64_t totalWrites=0;
 std::map<uint32_t,MockRateClock> clocks;
 MockRateController(uint32_t cid):id(cid){}
 uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE { return id; }
 uint64_t registerWrites(void) const APPLE_KEXT_OVERRIDE { return totalWrites; }
 IOReturn copyClockInfo(uint32_t localID,IOQcomClockInfo *info) APPLE_KEXT_OVERRIDE {
  auto it=clocks.find(localID);
  if(it==clocks.end()||!info)return kIOReturnNotFound;
  *info=it->second.info;
  return kIOReturnSuccess;
 }
 IOReturn copyClockState(uint32_t localID,IOQcomClockState *state) APPLE_KEXT_OVERRIDE {
  auto it=clocks.find(localID);
  if(it==clocks.end()||!state)return kIOReturnNotFound;
  it->second.stateReads++;
  memset(state,0,sizeof *state);
  state->configuredHz=it->second.hz;
  state->rateKnown=it->second.rateKnown;
  state->selected.source=it->second.parent;
  return kIOReturnSuccess;
 }
 IOReturn setClockRate(uint32_t localID,uint64_t hz,IOQcomClockRate *rate) APPLE_KEXT_OVERRIDE {
  auto it=clocks.find(localID);
  if(it==clocks.end()||!rate)return kIOReturnNotFound;
  auto&ck=it->second;
  uint32_t wanted=rate->parentSource?rate->parentSource:ck.parent;
  if(wanted!=kIOQcomSourceXO&&!(wanted==kIOQcomSourceGPLL0Main&&ck.allowGpll0)){
   rate->detail="no-such-parent";
   return kIOReturnUnsupported;
  }
  if(hz!=19200000ull&&hz!=9600000ull){
   rate->detail="rate-unsupported";
   return kIOReturnUnsupported;
  }
  rate->fromHz=ck.hz;
  rate->parentSource=wanted;
  if(ck.hwFailAfterWrite){
   rate->stores=2;rate->polls=512;totalWrites+=2;ck.rateWrites+=2;
   rate->detail="update-timeout";
   return kIOReturnNotReady;
  }
  if(ck.hz==hz&&ck.parent==wanted){
   rate->toHz=ck.hz;rate->changed=false;rate->completed=true;rate->detail="already-encoded";
   return kIOReturnSuccess;
  }
  ck.hz=ck.badRound?(hz+1000000ull):hz;
  ck.parent=wanted;
  rate->toHz=ck.hz;
  rate->stores=2;rate->polls=1;rate->changed=true;rate->completed=true;
  rate->detail="divider-set";
  totalWrites+=2;ck.rateWrites+=2;
  return kIOReturnSuccess;
 }
};

static MockRateClock makeRcg(uint32_t cc,uint32_t id,uint64_t hz=19200000ull,
 uint32_t parent=kIOQcomSourceXO,bool allowGpll0=true){
 MockRateClock ck{};
 ck.info.controller=cc;ck.info.localID=id;
 ck.info.kind=kIOQcomClockRCG;ck.info.halt=kIOQcomHaltDelay;
 ck.info.capabilities=kIOQcomCapQueryConfig|kIOQcomCapQueryRate|kIOQcomCapSetRate;
 ck.info.possibleCount=allowGpll0?2:1;
 ck.info.possible[0]={kIOQcomSourceXO,0,0};
 if(allowGpll0)ck.info.possible[1]={kIOQcomSourceGPLL0Main,0,0};
 ck.hz=hz;ck.parent=parent;ck.rateKnown=true;ck.allowGpll0=allowGpll0;
 return ck;
}

int main(){
 /* ---- T1: invalid constraints and provider-side gate refusals ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs();auto*gn=gccNub();auto*g=startGcc(gn);
  IOQcomRateConstraint c{};
  IOQcomRateArbitration arb{};
  uint32_t tok=0;
  /* bad arguments */
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",nullptr,&c,&arb)==kIOReturnBadArgument);
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",&tok,nullptr,&arb)==kIOReturnBadArgument);
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",&tok,&c,nullptr)==kIOReturnBadArgument);
  assert(p->requestRateConstraint(0,5,"c",&tok,&c,&arb)==kIOReturnBadArgument);
  assert(p->requestRateConstraint(kIOQcomCCGCC,0,"c",&tok,&c,&arb)==kIOReturnBadArgument);
  /* bad constraint shapes: mode=0, min=0, min>max, exact with min!=max */
  uint64_t readsBefore=g->fReads;
  c={0,9600000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",&tok,&c,&arb)==kIOReturnBadArgument);
  assert(std::string(arb.stage)=="constraints"&&std::string(arb.detail)=="invalid-constraint");
  c={kIOQcomRateConstraintRange,0,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",&tok,&c,&arb)==kIOReturnBadArgument);
  c={kIOQcomRateConstraintRange,19200000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",&tok,&c,&arb)==kIOReturnBadArgument);
  c={kIOQcomRateConstraintExact,9600000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",&tok,&c,&arb)==kIOReturnBadArgument);
  /* absent controller */
  c={kIOQcomRateConstraintExact,19200000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(4,1,"c",&tok,&c,&arb)==kIOReturnNotReady);
  assert(std::string(arb.detail)=="controller-absent");
  /* missing descriptor and non-setRate branch */
  assert(p->requestRateConstraint(kIOQcomCCGCC,0x3f,"c",&tok,&c,&arb)==kIOReturnNotReady);
  assert(std::string(arb.detail)=="descriptor-absent");
  assert(p->requestRateConstraint(kIOQcomCCGCC,1,"c",&tok,&c,&arb)==kIOReturnUnsupported);
  assert(std::string(arb.detail)=="capability-absent");
  /* unknown token on update and release */
  uint32_t bogus=999;
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"c",&bogus,&c,&arb)==kIOReturnNotFound);
  assert(std::string(arb.detail)=="unknown-token"&&bogus==999);
  assert(p->releaseRateConstraint(999,"c",&arb)==kIOReturnNotFound);
  assert(std::string(arb.detail)=="unknown-token");
  assert(g->fReads==readsBefore&&writes()==0&&tok==0);
  /* pinned and sharedWith refusals on mock controller */
  auto*mc=new MockRateController(4);mc->init();
  auto pinnedCk=makeRcg(4,1);pinnedCk.info.pinned=true;mc->clocks[1]=pinnedCk;
  auto sharedCk=makeRcg(4,2);sharedCk.info.sharedWith=3;mc->clocks[2]=sharedCk;
  assert(p->registerController(mc)==kIOReturnSuccess);
  assert(p->requestRateConstraint(4,1,"c",&tok,&c,&arb)==kIOReturnNotPermitted);
  assert(std::string(arb.detail)=="pinned-clock"&&mc->clocks[1].stateReads==0);
  assert(p->requestRateConstraint(4,2,"c",&tok,&c,&arb)==kIOReturnNotPermitted);
  assert(std::string(arb.detail)=="shared-clock"&&mc->clocks[2].stateReads==0);
  assert(p->withdrawController(mc)==kIOReturnSuccess);mc->release();
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T2-T5: real IOQcomGCC arbitration, conflicts, withdrawal, HW apply ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs();auto*gn=gccNub();auto*g=startGcc(gn);
  IOQcomRateConstraint c{};
  IOQcomRateArbitration arb{}, view{};
  uint32_t tokA=0, tokB=0, tokC=0, tokD=0, tokE=0;

  /* Single-consumer range satisfied at arrived 19.2 MHz (0 stores) */
  c={kIOQcomRateConstraintRange,14400000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-a",&tokA,&c,&arb)==kIOReturnSuccess);
  assert(tokA>0&&arb.activeHolders==1&&arb.stores==0&&!arb.changed&&arb.applied);
  assert(arb.resolvedHz==19200000&&arb.effectiveMinHz==14400000&&arb.effectiveMaxHz==19200000);
  assert(std::string(arb.stage)=="arbitration"&&std::string(arb.detail)=="rate-satisfied");

  /* Disjoint min/max range conflict -> zero HW reads AND zero HW writes */
  uint64_t reads0=g->fReads;unsigned writes0=writes();uint32_t cfg0=regs[0x00133014u];
  c={kIOQcomRateConstraintRange,4800000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnBusy);
  assert(tokB==0&&arb.stores==0&&arb.polls==0&&!arb.applied&&!arb.changed);
  assert(std::string(arb.stage)=="no-write-rejection"&&std::string(arb.detail)=="range-conflict");
  assert(arb.activeHolders==1&&arb.effectiveMinHz==14400000&&arb.effectiveMaxHz==19200000);
  assert(g->fReads==reads0&&writes()==writes0&&regs[0x00133014u]==cfg0);

  /* Conflicting exact rate -> zero HW reads AND zero HW writes */
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnBusy);
  assert(tokB==0&&arb.stores==0&&!arb.applied);
  assert(std::string(arb.stage)=="no-write-rejection"&&std::string(arb.detail)=="exact-conflict");
  assert(g->fReads==reads0&&writes()==writes0&&regs[0x00133014u]==cfg0);

  /* Compatible overlapping range joins cleanly (active=2, eff=14.4M..19.2M, 0 stores) */
  c={kIOQcomRateConstraintRange,9600000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnSuccess);
  assert(tokB>0&&tokB!=tokA&&arb.activeHolders==2&&arb.stores==0);
  assert(arb.effectiveMinHz==14400000&&arb.effectiveMaxHz==19200000);

  /* Update by B to conflicting exact 9.6 MHz is rejected AND preserves B's old vote! */
  reads0=g->fReads;
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnBusy);
  assert(std::string(arb.detail)=="exact-conflict"&&arb.stores==0&&g->fReads==reads0);
  assert(arb.activeHolders==2&&arb.effectiveMinHz==14400000&&arb.effectiveMaxHz==19200000);

  /* Fill remaining holder slots (3 and 4) then verify 5th refuses with holders-full */
  c={kIOQcomRateConstraintExact,19200000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-c",&tokC,&c,&arb)==kIOReturnSuccess);
  assert(arb.activeHolders==3&&arb.effectiveMinHz==19200000&&arb.effectiveMaxHz==19200000);
  c={kIOQcomRateConstraintRange,19200000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-d",&tokD,&c,&arb)==kIOReturnSuccess);
  assert(arb.activeHolders==4);
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-e",&tokE,&c,&arb)==kIOReturnNoResources);
  assert(tokE==0&&std::string(arb.detail)=="holders-full"&&arb.activeHolders==4);

  /* Release C, D, and A -> B's preserved [9.6M, 19.2M] remains alone */
  assert(p->releaseRateConstraint(tokC,"arb-c",&arb)==kIOReturnSuccess&&arb.activeHolders==3);
  assert(p->releaseRateConstraint(tokD,"arb-d",&arb)==kIOReturnSuccess&&arb.activeHolders==2);
  assert(p->releaseRateConstraint(tokA,"arb-a",&arb)==kIOReturnSuccess&&arb.activeHolders==1);
  assert(arb.effectiveMinHz==9600000&&arb.effectiveMaxHz==19200000);

  /* Now B's previously conflicting exact 9.6 MHz succeeds on real GCC hardware! */
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnSuccess);
  assert(arb.changed&&arb.applied&&arb.stores==2&&arb.polls==2);
  assert(arb.arrivedHz==19200000&&arb.resolvedHz==9600000);
  assert(std::string(arb.stage)=="arbitration"&&std::string(arb.detail)=="rate-applied");
  assert(regs[0x00133014u]==0x100003u&&(regs[0x00133010u]&1u)==0u);

  /* Range fallback: B asks [14.4M, 19.2M] from 9.6M -> 14.4M unsupported (0 stores)
   * -> falls back to 19.2M and succeeds with 2 stores! */
  c={kIOQcomRateConstraintRange,14400000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnSuccess);
  assert(arb.changed&&arb.stores==2&&arb.arrivedHz==9600000&&arb.resolvedHz==19200000);
  assert(regs[0x00133014u]==0x100000u);

  /* Unsupported range [10M, 12M] fails with zero stores and keeps B's old vote */
  c={kIOQcomRateConstraintRange,10000000,12000000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnUnsupported);
  assert(arb.stores==0&&std::string(arb.stage)=="no-write-rejection");
  assert(p->inspectRateConstraints(kIOQcomCCGCC,5,&view)==kIOReturnSuccess);
  assert(view.activeHolders==1&&view.effectiveMinHz==14400000&&view.effectiveMaxHz==19200000);

  /* Active ledger demand blocks HW rate write with busy-holder and 0 stores */
  uint32_t ltok=0;bool opened=false;
  assert(p->ledgerAcquire(kIOQcomCCGCC,5,"user",&ltok,&opened)==kIOReturnSuccess);
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(kIOQcomCCGCC,5,"arb-b",&tokB,&c,&arb)==kIOReturnBusy);
  assert(arb.stores==0&&std::string(arb.stage)=="no-write-rejection"&&std::string(arb.detail)=="busy-holder");
  assert(regs[0x00133014u]==0x100000u);
  bool last=false;
  assert(p->ledgerRelease(ltok,true,&last)==kIOReturnSuccess&&last);

  assert(p->releaseRateConstraint(tokB,"arb-b",&arb)==kIOReturnSuccess&&arb.activeHolders==0);
  assert(p->inspectRateConstraints(kIOQcomCCGCC,5,&view)==kIOReturnSuccess&&view.activeHolders==0);

  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T6: unauthorized shared-parent mux & upstream parent-child protection ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*mc=new MockRateController(4);mc->init();
  /* Clock 1: dual-parent RCG (XO & GPLL0Main), also parent of Clock 2 */
  mc->clocks[1]=makeRcg(4,1,19200000ull,kIOQcomSourceXO,true);
  /* Clock 2: child RCG whose local parent is cc4:0x1 */
  auto child=makeRcg(4,2,19200000ull,kIOQcomSourceLocal,false);
  child.info.possibleCount=1;
  child.info.possible[0]={kIOQcomSourceLocal,4,1};
  mc->clocks[2]=child;
  assert(p->registerController(mc)==kIOReturnSuccess);

  IOQcomRateConstraint c{};
  IOQcomRateArbitration arb{};
  uint32_t tokA=0, tokB=0, tokChild=0;

  /* Part A: same-clock shared mux change refused unless ALL holders allow it */
  c={kIOQcomRateConstraintRange,9600000,19200000,kIOQcomSourceNone,false};
  assert(p->requestRateConstraint(4,1,"a",&tokA,&c,&arb)==kIOReturnSuccess);
  assert(arb.parentSource==kIOQcomSourceXO);
  uint64_t r0=mc->clocks[1].stateReads, w0=mc->clocks[1].rateWrites;
  /* B asks GPLL0Main without allowParentChange -> refused before HW read/write */
  c={kIOQcomRateConstraintRange,9600000,19200000,kIOQcomSourceGPLL0Main,false};
  assert(p->requestRateConstraint(4,1,"b",&tokB,&c,&arb)==kIOReturnNotPermitted);
  assert(std::string(arb.stage)=="no-write-rejection"&&std::string(arb.detail)=="shared-parent-denied");
  assert(tokB==0&&arb.stores==0&&mc->clocks[1].stateReads==r0&&mc->clocks[1].rateWrites==w0);
  /* B asks GPLL0Main WITH allowParentChange, but A has allowParentChange=false -> still refused pre-read */
  c={kIOQcomRateConstraintRange,9600000,19200000,kIOQcomSourceGPLL0Main,true};
  assert(p->requestRateConstraint(4,1,"b",&tokB,&c,&arb)==kIOReturnNotPermitted);
  assert(std::string(arb.detail)=="shared-parent-denied"&&mc->clocks[1].stateReads==r0&&mc->clocks[1].rateWrites==w0);
  /* A opts in with allowParentChange=true, then B switches mux to GPLL0Main -> succeeds! */
  c={kIOQcomRateConstraintRange,9600000,19200000,kIOQcomSourceNone,true};
  assert(p->requestRateConstraint(4,1,"a",&tokA,&c,&arb)==kIOReturnSuccess);
  c={kIOQcomRateConstraintRange,9600000,19200000,kIOQcomSourceGPLL0Main,true};
  assert(p->requestRateConstraint(4,1,"b",&tokB,&c,&arb)==kIOReturnSuccess);
  assert(arb.changed&&arb.stores==2&&mc->clocks[1].parent==kIOQcomSourceGPLL0Main);
  /* Release A & B, restore parent to XO */
  assert(p->releaseRateConstraint(tokA,"a",&arb)==kIOReturnSuccess);
  assert(p->releaseRateConstraint(tokB,"b",&arb)==kIOReturnSuccess);
  tokA=0;tokB=0;
  c={kIOQcomRateConstraintExact,19200000,19200000,kIOQcomSourceXO,true};
  assert(p->requestRateConstraint(4,1,"a",&tokA,&c,&arb)==kIOReturnSuccess);
  assert(p->releaseRateConstraint(tokA,"a",&arb)==kIOReturnSuccess);tokA=0;

  /* Part B: upstream shared parent rate change refused while child holds constraint */
  c={kIOQcomRateConstraintRange,19200000,19200000,kIOQcomSourceNone,false};
  assert(p->requestRateConstraint(4,2,"child",&tokChild,&c,&arb)==kIOReturnSuccess);
  w0=mc->clocks[1].rateWrites;
  /* Attempt to change parent cc4:0x1 from 19.2M to 9.6M (even with allowParentChange=true) */
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(4,1,"parent-user",&tokA,&c,&arb)==kIOReturnNotPermitted);
  assert(std::string(arb.stage)=="no-write-rejection"&&std::string(arb.detail)=="shared-parent-denied");
  assert(arb.stores==0&&mc->clocks[1].rateWrites==w0&&mc->clocks[1].hz==19200000ull);
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,true};
  assert(p->requestRateConstraint(4,1,"parent-user",&tokA,&c,&arb)==kIOReturnNotPermitted);
  assert(std::string(arb.detail)=="shared-parent-denied"&&mc->clocks[1].rateWrites==w0);
  /* Child opts in -> parent change succeeds */
  c={kIOQcomRateConstraintRange,19200000,19200000,kIOQcomSourceNone,true};
  assert(p->requestRateConstraint(4,2,"child",&tokChild,&c,&arb)==kIOReturnSuccess);
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,true};
  assert(p->requestRateConstraint(4,1,"parent-user",&tokA,&c,&arb)==kIOReturnSuccess);
  assert(arb.changed&&mc->clocks[1].hz==9600000ull);
  assert(p->releaseRateConstraint(tokA,"parent-user",&arb)==kIOReturnSuccess);
  assert(p->releaseRateConstraint(tokChild,"child",&arb)==kIOReturnSuccess);

  /* Part C: bad backend rounding & timeout failure leave prior constraints untouched */
  tokA=0;
  c={kIOQcomRateConstraintExact,9600000,9600000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(4,1,"a",&tokA,&c,&arb)==kIOReturnSuccess);
  mc->clocks[1].badRound=true;
  c={kIOQcomRateConstraintExact,19200000,19200000,kIOQcomSourceXO,false};
  assert(p->requestRateConstraint(4,1,"a",&tokA,&c,&arb)==kIOReturnIOError);
  assert(std::string(arb.stage)=="arbitration"&&std::string(arb.detail)=="rate-out-of-bounds");
  mc->clocks[1].badRound=false;mc->clocks[1].hz=9600000ull;
  mc->clocks[1].hwFailAfterWrite=true;
  assert(p->requestRateConstraint(4,1,"a",&tokA,&c,&arb)==kIOReturnNotReady);
  assert(std::string(arb.stage)=="arbitration"&&std::string(arb.detail)=="update-timeout"&&arb.stores==2);
  mc->clocks[1].hwFailAfterWrite=false;
  /* Unknown origin rate refused cleanly with 0 stores */
  mc->clocks[1].rateKnown=false;
  assert(p->requestRateConstraint(4,1,"a",&tokA,&c,&arb)==kIOReturnUnsupported);
  assert(std::string(arb.stage)=="no-write-rejection"&&std::string(arb.detail)=="origin-rate-unknown"&&arb.stores==0);
  mc->clocks[1].rateKnown=true;

  /* Part D: controller withdrawal forgets constraints; stale token rejected */
  assert(p->withdrawController(mc)==kIOReturnSuccess);
  assert(p->releaseRateConstraint(tokA,"a",&arb)==kIOReturnNotFound);
  assert(p->registerController(mc)==kIOReturnSuccess);
  IOQcomRateArbitration view{};
  assert(p->inspectRateConstraints(4,1,&view)==kIOReturnSuccess&&view.activeHolders==0);
  assert(p->withdrawController(mc)==kIOReturnSuccess);mc->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T9: table capacity (8 entries) and token wrap ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*mc=new MockRateController(4);mc->init();
  for(uint32_t id=1;id<=kIOQcomRateEntries+1;id++)mc->clocks[id]=makeRcg(4,id);
  assert(p->registerController(mc)==kIOReturnSuccess);
  uint32_t toks[kIOQcomRateEntries]{};
  IOQcomRateConstraint c={kIOQcomRateConstraintExact,19200000,19200000,kIOQcomSourceXO,false};
  IOQcomRateArbitration arb{};
  p->fNextRateToken=0xffffffffu;
  for(unsigned i=0;i<kIOQcomRateEntries;i++){
   assert(p->requestRateConstraint(4,i+1,"cap",&toks[i],&c,&arb)==kIOReturnSuccess);
   assert(toks[i]!=0);
  }
  assert(toks[0]==0xffffffffu&&toks[1]==1u);
  uint32_t extraTok=0;
  assert(p->requestRateConstraint(4,kIOQcomRateEntries+1,"cap",&extraTok,&c,&arb)==kIOReturnNoResources);
  assert(extraTok==0&&std::string(arb.detail)=="table-full");
  for(unsigned i=0;i<kIOQcomRateEntries;i++)
   assert(p->releaseRateConstraint(toks[i],"cap",&arb)==kIOReturnSuccess);
  assert(p->withdrawController(mc)==kIOReturnSuccess);mc->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 /* ---- T10: board-shaped diagnoseRateArbitration + 254-byte row budget ---- */
 {
  clearLogs();
  auto*pn=clockNub();auto*p=startProvider(pn);
  resetGccRegs();auto*gn=gccNub();auto*g=startGcc(gn);
  /* Match real boot state: 4 writes already done by C5-04 before C5-10 runs */
  g->fWrites=4;
  clearLogs();trace.clear();
  auto*diag=fixtureAlloc<IOService>();diag->setName("sweetclock-diag");
  uint64_t arbStores=0;
  unsigned applied=p->diagnoseRateArbitration(diag,&arbStores);
  diag->release();
  assert(applied==2&&arbStores==4&&writes()==4);
  assert(regs[0x00133014u]==0x100000u&&(regs[0x00133010u]&1u)==0u);
  assert(counted("phase=arb-req")==7);
  assert(counted("phase=arb-rel")==3);
  assert(counted("phase=arb-done")==1);
  assert(counted("phase=rate-store")==4);
  assert(logged("detail=range-conflict"));
  assert(logged("detail=exact-conflict"));
  assert(logged("detail=shared-parent-denied"));
  assert(logged("phase=arb-done result=0 detail=arb-verified samples=1 requests=7 "
                "refusals=3 applied=2 restored=1 releases=3 stores=4 polls=4 active=0 writes=8"));
  /* Every row including its 7-byte [INFO]/[WARN] prefix must fit inside 254 bytes */
  size_t maxLen=0;
  for(auto&line:prefixedMessages){
   std::string trimmed=line;
   while(!trimmed.empty()&&(trimmed.back()=='\n'||trimmed.back()=='\r'))trimmed.pop_back();
   if(trimmed.size()>maxLen)maxLen=trimmed.size();
   assert(trimmed.size()<=254);
  }
  assert(maxLen>0&&maxLen<=254);
  if(getenv("MH2LM_ARB_DUMP")){
   for(auto&line:prefixedMessages)fprintf(stderr,"%s",line.c_str());
  }
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }

 printf("PASS: actual C5-10 rate constraint arbitration contract; invalid-range/gate/pinned/shared refusals, satisfiable multi-consumer min/max/exact intersection, deterministic zero-read/zero-write rejection on disjoint range, conflicting exact and unauthorized shared-parent mux or upstream parent changes while preserving old constraints and hardware state, re-satisfiability and verified IOQcomGCC divider write after withdrawal, active ledger busy-holder refusal, controller withdrawal cleanup, table/holder caps, token wrap, and board-shaped diagnoseRateArbitration under the 254-byte console budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-arb-') as d:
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
