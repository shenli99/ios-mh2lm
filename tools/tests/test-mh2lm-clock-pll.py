#!/usr/bin/env python3
"""C5-07: start one already-configured, stopped Trion PLL without modifying
L/CAL_L/alpha and without taking over a live or FSM PLL.

Only OS allocation/locking primitives and the backing register map are fixtures:
the provider's PLL handle, admission gates, verdict policy, diagnostics and the
DISPCC Trion PLL start engine are the shipped code compiled under ASan/UBSan.

Usage: test-mh2lm-clock-pll.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

existing = Path(__file__).with_name('test-mh2lm-dispcc-backend.py')
ns = {'__file__': str(existing), '__name__': 'clock_pll_fixture', '__doc__': ''}
head = existing.read_text().split("\narm = Path(sys.argv[1]).resolve()")[0]
exec(compile(head, str(existing), 'exec'), ns)
prelude = ns['prelude']
extra = ns['extra']

arm = Path(sys.argv[1]).resolve() / 'iokit/Kernel/arm'
lease_door_header = re.sub(r'^#include.*\n', '', (arm / 'SweetClockLeaseDoor.h').read_text(), flags=re.M)
lease_door_source = re.sub(r'^#include.*\n', '', (arm / 'SweetClockLeaseDoor.cpp').read_text(), flags=re.M)
clock_header = lease_door_header + '\n' + (arm / 'IOQcomClock.h').read_text()
clock_source = lease_door_source + '\n' + (arm / 'IOQcomClock.cpp').read_text()
disp_door_header = re.sub(r'^#include.*\n', '', (arm / 'SweetDispBranchDoor.h').read_text(), flags=re.M)
disp_door_source = re.sub(r'^#include.*\n', '', (arm / 'SweetDispBranchDoor.cpp').read_text(), flags=re.M)
disp_pll_door_header = re.sub(r'^#include.*\n', '', (arm / 'SweetDispPllDoor.h').read_text(), flags=re.M)
disp_pll_door_source = re.sub(r'^#include.*\n', '', (arm / 'SweetDispPllDoor.cpp').read_text(), flags=re.M)
disp_rcg_door_header = re.sub(r'^#include.*\n', '', (arm / 'SweetDispRcgDoor.h').read_text(), flags=re.M)
disp_rcg_door_source = re.sub(r'^#include.*\n', '', (arm / 'SweetDispRcgDoor.cpp').read_text(), flags=re.M)
disp_domain_door_header = re.sub(r'^#include.*\n', '', (arm / 'SweetDispDomainDoor.h').read_text(), flags=re.M)
disp_domain_door_source = re.sub(r'^#include.*\n', '', (arm / 'SweetDispDomainDoor.cpp').read_text(), flags=re.M)
disp_header = (arm / 'IOQcomDispCC.h').read_text()
disp_original = (arm / 'IOQcomDispCC.cpp').read_text()

# ---- structural invariants on the shipped source text ----
assert clock_header.count('friend class IOQcomClockPllHandle;') == 1
body = clock_header[clock_header.index('class IOQcomClockProvider : public IOService {'):]
body = body[:body.index('\n};')]
for priv in ('copyPllStateInternal', 'admitPllStart', 'startPllInternal', 'diagnosePlls'):
    assert body.index(priv) < body.index('public:'), priv
assert body.index('IOReturn acquirePll(') > body.index('public:')

ctl = clock_header[clock_header.index('class IOQcomClockController : public IOService {'):]
ctl = ctl[:ctl.index('\n};')]
for hook in ('virtual unsigned copyPllIDs(', 'virtual IOReturn copyPllInfo(',
             'virtual IOReturn copyPllState(', 'virtual IOReturn startPll(',
             'virtual bool copyPllName('):
    assert ctl.index('public:') < ctl.index(hook), hook

handle_cls = clock_header[clock_header.index('class IOQcomClockPllHandle : public OSObject {'):]
handle_cls = handle_cls[:handle_cls.index('\n};')]
assert handle_cls.index('uint64_t fGeneration;') < handle_cls.index('public:')
for fn in ('IOReturn copyInfo(IOQcomPllInfo *info);',
           'IOReturn copyState(IOQcomPllState *state);',
           'IOReturn startPll(IOQcomPllStart *attempt);'):
    assert fn in handle_cls, fn

# Verdict policy lives strictly in the provider, never in DISPCC.
assert 'state->verdict' not in disp_original and '.verdict=' not in disp_original
# C5-07 must never write frequency parameters (L, CAL_L, ALPHA).
for forbidden in ('kIOQcomTrionLOffset', 'kIOQcomTrionCalLOffset', 'kIOQcomTrionAlphaOffset'):
    assert not re.search(r'writeRegister\s*\([^;\n]*' + forbidden, disp_original), forbidden
assert 'writeReg(' not in clock_source and 'writeRegister(' not in clock_source
assert 'kIOQcomDispPllCount=1,' in disp_header
assert '"disp_cc_pll1"' in disp_original and '"SweetMDSS"' in disp_original
assert disp_original.count('fPllPartial=true;') >= 5

clock_header = re.sub(r'^#include.*\n', '', clock_header, flags=re.M)
clock_header = clock_header.replace('class IOQcomClockHandle : public OSObject {',
                                    'struct IOQcomClockHandle : public OSObject {')
clock_header = clock_header.replace('class IOQcomClockDomainHandle : public OSObject {',
                                    'struct IOQcomClockDomainHandle : public OSObject {')
clock_header = clock_header.replace('class IOQcomClockPllHandle : public OSObject {',
                                    'struct IOQcomClockPllHandle : public OSObject {')
clock_header = clock_header.replace('class IOQcomClockProvider : public IOService {',
                                    'struct IOQcomClockProvider : public IOService {')
clock_source = re.sub(r'^#include.*\n', '', clock_source, flags=re.M)

disp_header = re.sub(r'^#include.*\n', '', disp_header, flags=re.M)
disp_header = disp_header.replace('class IOQcomDispCC : public IOQcomClockController {',
                                  'struct IOQcomDispCC : public IOQcomClockController {')
disp_header = disp_header.replace('private:', 'public:').replace('protected:', 'public:')
disp_source = re.sub(r'^#include.*\n', '', disp_original, flags=re.M)
disp_source = disp_source.replace('kIOQcomLogBuf', 'kIOQcomDispLogBuf')
disp_source = disp_source.replace(
    'uint32_t observed=*(const volatile uint32_t *)(base+offset/sizeof(uint32_t));',
    'uint32_t observed=readReg((uintptr_t)base,offset);')
disp_source = disp_source.replace('__asm__ volatile("dmb oshld" ::: "memory");', '(void)0;')
disp_source = disp_source.replace('__asm__ volatile("dmb oshst" ::: "memory");', '(void)0;')
disp_source = disp_source.replace('*(volatile uint32_t *)((uintptr_t)base+offset)=value;',
                                  'writeReg((uintptr_t)base,offset,value);')
assert '*(volatile uint32_t *)' not in disp_source
disp_source = '#undef super\n' + disp_source

tests = r'''
static unsigned writes(){unsigned n=0;for(auto&o:trace)if(o.write)++n;return n;}
static unsigned reads(){unsigned n=0;for(auto&o:trace)if(!o.write)++n;return n;}
static unsigned storesTo(uintptr_t address){
 unsigned n=0;for(auto&o:trace)if(o.write&&o.addr==address)++n;return n;}
static bool logged(const std::string&n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static void setReg(uintptr_t pa,uint32_t off,uint32_t v){regs[pa+off]=v;}
static void setData(IOService*s,const char*k,const void*p,unsigned n){
 OSData*d=OSData::withBytes(p,n);assert(d);s->setProperty(k,d);d->release();
}
static IOService*pNub(){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);return n;
}
static IOQcomClockProvider*startP(IOService*n){
 auto*p=fixtureAlloc<IOQcomClockProvider>();assert(p->start(n));return p;
}
static IOService*dispNub(){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1,var=0x8150;
 setData(n,"sweet,dispcc-abi",&abi,4);setData(n,"sweet,dispcc-variant",&var,4);return n;
}
static IOQcomDispCC*startDisp(IOService*n){
 dispccNub=true;dispccLength=0x20000;
 auto*d=fixtureAlloc<IOQcomDispCC>();assert(d->start(n));dispccNub=false;return d;
}
static IOService*pllConsumer(const char*name){auto*c=fixtureAlloc<IOService>();c->setName(name);return c;}

struct PlainController : IOQcomClockController {
 uint32_t id=kIOQcomCCGCC;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo*)APPLE_KEXT_OVERRIDE{return kIOReturnNotFound;}
 IOReturn copyClockState(uint32_t,IOQcomClockState*)APPLE_KEXT_OVERRIDE{return kIOReturnUnsupported;}
};

struct AccessController : IOQcomClockController {
 uint32_t id=kIOQcomCCGCC;
 bool enabled=true;
 uint32_t word=0x80000003u;
 unsigned calls=0;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo*)APPLE_KEXT_OVERRIDE{return kIOReturnNotFound;}
 IOReturn copyClockState(uint32_t,IOQcomClockState*state)APPLE_KEXT_OVERRIDE{
  ++calls;memset(state,0,sizeof *state);
  state->enableBit=enabled;state->raw[0]=word;return kIOReturnSuccess;}
};

struct FakePllController : IOQcomClockController {
 uint32_t id=kIOQcomCCRPMh+1;
 IOQcomPllInfo info={};
 IOQcomPllState state={};
 unsigned stateCalls=0, startCalls=0;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo*)APPLE_KEXT_OVERRIDE{return kIOReturnNotFound;}
 IOReturn copyClockState(uint32_t,IOQcomClockState*)APPLE_KEXT_OVERRIDE{return kIOReturnUnsupported;}
 unsigned copyPllIDs(uint32_t*ids,unsigned max)APPLE_KEXT_OVERRIDE{
  if(ids&&max) ids[0]=info.localID; return info.localID?1:0;}
 IOReturn copyPllInfo(uint32_t localID,IOQcomPllInfo*out)APPLE_KEXT_OVERRIDE{
  if(localID!=info.localID) return kIOReturnNotFound; *out=info; return kIOReturnSuccess;}
 IOReturn copyPllState(uint32_t localID,IOQcomPllState*out)APPLE_KEXT_OVERRIDE{
  ++stateCalls; if(localID!=info.localID) return kIOReturnNotFound; *out=state; return state.readable?kIOReturnSuccess:kIOReturnNotReady;}
 IOReturn startPll(uint32_t localID,IOQcomPllStart*attempt)APPLE_KEXT_OVERRIDE{
  ++startCalls; if(localID!=info.localID) return kIOReturnNotFound;
  attempt->stage="output";attempt->detail="fake-started";return kIOReturnSuccess;}
};

static const uintptr_t kDispPA=0x0af00000ULL;
static const uint32_t kPllOff=kIOQcomDispPll1Offset;

static void seedConfiguredStoppedPll(uint32_t userExtra=0){
 setReg(kDispPA,kPllOff+kIOQcomTrionModeOffset,0x00800004u); /* HW_UPDATE_BYPASS | RESET_N */
 setReg(kDispPA,kPllOff+kIOQcomTrionLOffset,0x1fu);
 setReg(kDispPA,kPllOff+kIOQcomTrionCalLOffset,0x44u);
 setReg(kDispPA,kPllOff+kIOQcomTrionUserCtlOffset,userExtra);
 setReg(kDispPA,kPllOff+kIOQcomTrionOpmodeOffset,0u);
 setReg(kDispPA,kPllOff+kIOQcomTrionAlphaOffset,0x4000u);
}

static unsigned lockDelayCount=0;
static void lockAfterTwoDelays(){
 if (++lockDelayCount==2)
  setReg(kDispPA,kPllOff+kIOQcomTrionModeOffset,0x80800004u); /* LOCK_DET | BYPASS | RESET_N */
}
static void lockImmediatelyOnRead(uintptr_t addr,uint32_t*w){
 if(addr==kDispPA+kPllOff+kIOQcomTrionModeOffset && regs[kDispPA+kPllOff+kIOQcomTrionOpmodeOffset]==1u)
  *w|=kIOQcomTrionLockDet;
}
static void swallowUserCtl(uintptr_t addr,uint32_t*w){
 if(addr==kDispPA+kPllOff+kIOQcomTrionUserCtlOffset) *w=0;
}
static void dropGlobalOut(uintptr_t addr,uint32_t*w){
 if(addr==kDispPA+kPllOff+kIOQcomTrionModeOffset && (*w&kIOQcomTrionOutCtrl))
  *w&=~kIOQcomTrionOutCtrl;
}

static void resetEnv(){
 regs.clear();trace.clear();messages.clear();
 readbackModel=nullptr;waitHook=nullptr;delayHook=nullptr;
 delayCalls=0;delayUsTotal=0;lockDelayCount=0;
 IOService::publishedServices().clear();
}

/* Independent reference rate from vendor alpha_pll_calc_rate (16-bit alpha). */
static uint64_t refTrionRate(uint64_t xo,uint32_t l,uint32_t alpha){
 return xo*(uint64_t)l + ((xo*(uint64_t)(alpha&0xffffu))>>16);
}

int main(){
 bool dump=getenv("MH2LM_PLL_DUMP")!=nullptr;

 /* ---- 1. Defaults, binding refusals, generation voiding, handle tally ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*plain=fixtureAlloc<PlainController>(); assert(p->registerController(plain)==kIOReturnSuccess);
  auto*c=pllConsumer("c507-bind");
  IOQcomClockPllHandle*h=nullptr;
  assert(plain->copyPllIDs(nullptr,4)==0);
  /* Absent controller */
  assert(p->acquirePll(c,kIOQcomCCDispCC,4,&h)==kIOReturnNotReady && !h);
  /* Registered controller with no PLLs */
  assert(p->acquirePll(c,kIOQcomCCGCC,1,&h)==kIOReturnNotFound && !h);
  /* Fake controller with wrong controller echo -> refused */
  auto*fake=fixtureAlloc<FakePllController>();
  fake->info.controller=kIOQcomCCDispCC; fake->info.localID=4; /* mismatch vs id=4 */
  assert(p->registerController(fake)==kIOReturnSuccess);
  assert(p->acquirePll(c,fake->id,4,&h)==kIOReturnNotFound && !h);
  /* Fix echo -> bind succeeds, handle count tracks, withdraw voids handle */
  fake->info.controller=fake->id; fake->info.kind=kIOQcomPllTrion;
  fake->info.capabilities=kIOQcomPllCapQueryState|kIOQcomPllCapStart;
  fake->info.domain=kIOQcomDomainCX; fake->info.owned=true;
  uint64_t beforeHandles=p->fHandles;
  assert(p->acquirePll(c,fake->id,4,&h)==kIOReturnSuccess && h);
  assert(p->fHandles==beforeHandles+1);
  assert(p->withdrawController(fake)==kIOReturnSuccess);
  IOQcomPllInfo info; IOQcomPllState st; IOQcomPllStart stt;
  assert(h->copyInfo(&info)==kIOReturnNotReady);
  assert(h->copyState(&st)==kIOReturnNotReady);
  assert(h->startPll(&stt)==kIOReturnNotReady);
  assert(strcmp(stt.stage,"admission")==0 && strcmp(stt.detail,"controller-absent")==0);
  assert(fake->stateCalls==0 && fake->startCalls==0);
  h->release(); assert(p->fHandles==beforeHandles);
  assert(writes()==0 && reads()==0);
  p->stop(pn); p->release(); pn->release(); plain->release(); fake->release(); c->release();
 }

 /* ---- 2. Provider admission gates for query and start (zero stores) ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*acc=fixtureAlloc<AccessController>(); assert(p->registerController(acc)==kIOReturnSuccess);
  auto*fake=fixtureAlloc<FakePllController>();
  fake->info.controller=fake->id; fake->info.localID=4; fake->info.kind=kIOQcomPllTrion;
  fake->info.registerOffset=0x1000; fake->info.accessController=kIOQcomCCGCC; fake->info.accessLocalID=1;
  fake->info.domain=kIOQcomDomainCX; fake->info.owned=true;
  fake->info.capabilities=0; /* no QueryState, no Start */
  fake->state.readable=true; fake->state.stopped=true;
  assert(p->registerController(fake)==kIOReturnSuccess);
  auto*c=pllConsumer("c507-gates");
  IOQcomClockPllHandle*h=nullptr;
  assert(p->acquirePll(c,fake->id,4,&h)==kIOReturnSuccess && h);
  IOQcomPllState st; IOQcomPllStart stt;
  /* Missing QueryState / Start capabilities */
  assert(h->copyState(&st)==kIOReturnUnsupported && st.verdict==kIOQcomPllUnreadable);
  assert(h->startPll(&stt)==kIOReturnUnsupported && strcmp(stt.detail,"capability-absent")==0);
  assert(fake->stateCalls==0 && fake->startCalls==0);
  /* Missing supply */
  fake->info.capabilities=kIOQcomPllCapQueryState|kIOQcomPllCapStart;
  fake->info.domain=0;
  assert(h->copyState(&st)==kIOReturnNotReady);
  assert(h->startPll(&stt)==kIOReturnNotReady && strcmp(stt.detail,"supply-absent")==0);
  /* Unknown supply: query succeeds with verdict=unknown, start refuses supply-unknown */
  fake->info.domain=99;
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllUnknown);
  assert(h->startPll(&stt)==kIOReturnUnsupported && strcmp(stt.detail,"supply-unknown")==0);
  /* Unowned: start refuses not-owned */
  fake->info.domain=kIOQcomDomainCX; fake->info.owned=false;
  assert(h->startPll(&stt)==kIOReturnUnsupported && strcmp(stt.detail,"not-owned")==0);
  /* Access clock off: both query and start refuse access-absent without touching owner */
  fake->info.owned=true; acc->enabled=false;
  unsigned prevState=fake->stateCalls;
  assert(h->copyState(&st)==kIOReturnNotReady && fake->stateCalls==prevState);
  assert(h->startPll(&stt)==kIOReturnNotReady && strcmp(stt.detail,"access-absent")==0);
  assert(fake->startCalls==0);
  /* Live competing userClass checked BEFORE capability and access clock */
  fake->info.userClass="SweetMDSS"; fake->info.capabilities=0;
  auto*mdss=fixtureAlloc<IOService>(); mdss->setName("SweetMDSS");
  IOService::publishedServices()["SweetMDSS"]=mdss;
  unsigned prevAcc=acc->calls;
  assert(h->startPll(&stt)==kIOReturnBusy && strcmp(stt.stage,"admission")==0 &&
         strcmp(stt.detail,"users-present")==0 && acc->calls==prevAcc && fake->startCalls==0);
  IOService::publishedServices().clear();
  mdss->release();
  h->release();
  p->stop(pn); p->release(); pn->release(); acc->release(); fake->release(); c->release();
 }

 /* ---- 3. Real IOQcomDispCC admission refusals (zero stores, L/alpha untouched) ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*acc=fixtureAlloc<AccessController>(); assert(p->registerController(acc)==kIOReturnSuccess);
  auto*dn=dispNub(); auto*d=startDisp(dn);
  auto*c=pllConsumer("c507-disp-refuse");
  IOQcomClockPllHandle*h=nullptr;
  assert(p->acquirePll(c,kIOQcomCCDispCC,kIOQcomDispPll1,&h)==kIOReturnSuccess && h);
  IOQcomPllState st; IOQcomPllStart stt;
  /* 3a. FSM-controlled PLL -> Unsupported, fsm-controlled, verdict=fsm */
  seedConfiguredStoppedPll();
  setReg(kDispPA,kPllOff+kIOQcomTrionModeOffset,0x00100004u);
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllFsm && st.fsmEnabled);
  assert(h->startPll(&stt)==kIOReturnUnsupported && strcmp(stt.stage,"admission")==0 &&
         strcmp(stt.detail,"fsm-controlled")==0 && stt.stores==0 && writes()==0);
  /* 3b. Already running PLL -> Busy, already-running, verdict=running */
  seedConfiguredStoppedPll(7u);
  setReg(kDispPA,kPllOff+kIOQcomTrionModeOffset,0x80800005u);
  setReg(kDispPA,kPllOff+kIOQcomTrionOpmodeOffset,1u);
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllRunning && st.running);
  assert(st.configuredHz==refTrionRate(19200000ULL,0x1f,0x4000));
  assert(h->startPll(&stt)==kIOReturnBusy && strcmp(stt.stage,"admission")==0 &&
         strcmp(stt.detail,"already-running")==0 && stt.stores==0 && writes()==0);
  /* 3c. Partial/dirty arrival state (OPMODE=1 without lock/outctrl) -> Busy, partial-state */
  seedConfiguredStoppedPll();
  setReg(kDispPA,kPllOff+kIOQcomTrionOpmodeOffset,1u);
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllPartial && st.partial);
  assert(h->startPll(&stt)==kIOReturnBusy && strcmp(stt.stage,"admission")==0 &&
         strcmp(stt.detail,"partial-state")==0 && stt.partial && stt.stores==0 && writes()==0);
  /* 3d. Held in reset (RESET_N=0) -> NotReady, in-reset */
  seedConfiguredStoppedPll();
  setReg(kDispPA,kPllOff+kIOQcomTrionModeOffset,0x00800000u);
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllStopped && !st.configured);
  assert(h->startPll(&stt)==kIOReturnNotReady && strcmp(stt.stage,"admission")==0 &&
         strcmp(stt.detail,"in-reset")==0 && stt.stores==0 && writes()==0);
  /* 3e. Unconfigured (L=0 or CAL_L=0) -> NotReady, not-configured */
  seedConfiguredStoppedPll();
  setReg(kDispPA,kPllOff+kIOQcomTrionLOffset,0u);
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllStopped && !st.configured && st.configuredHz==0);
  assert(h->startPll(&stt)==kIOReturnNotReady && strcmp(stt.stage,"admission")==0 &&
         strcmp(stt.detail,"not-configured")==0 && stt.stores==0 && writes()==0);
  seedConfiguredStoppedPll();
  setReg(kDispPA,kPllOff+kIOQcomTrionCalLOffset,0u);
  assert(h->startPll(&stt)==kIOReturnNotReady && strcmp(stt.detail,"not-configured")==0 && stt.stores==0);
  /* 3f. Config mismatch (PLL0's L/alpha in PLL1 slot) -> Unsupported, config-mismatch */
  seedConfiguredStoppedPll();
  setReg(kDispPA,kPllOff+kIOQcomTrionLOffset,0x47u);
  setReg(kDispPA,kPllOff+kIOQcomTrionAlphaOffset,0xe000u);
  assert(h->copyState(&st)==kIOReturnSuccess && !st.configured &&
         st.configuredHz==refTrionRate(19200000ULL,0x47,0xe000));
  assert(h->startPll(&stt)==kIOReturnUnsupported && strcmp(stt.stage,"admission")==0 &&
         strcmp(stt.detail,"config-mismatch")==0 && stt.stores==0 && writes()==0);
  assert(d->registerWrites()==0);
  h->release();
  d->stop(dn); d->release(); dn->release();
  p->stop(pn); p->release(); pn->release(); acc->release(); c->release();
 }

 /* ---- 4. Real IOQcomDispCC happy path: OPMODE=RUN -> poll LOCK -> USER_CTL -> OUTCTRL ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*acc=fixtureAlloc<AccessController>(); assert(p->registerController(acc)==kIOReturnSuccess);
  auto*dn=dispNub(); auto*d=startDisp(dn);
  auto*c=pllConsumer("c507-start");
  IOQcomClockPllHandle*h=nullptr;
  assert(p->acquirePll(c,kIOQcomCCDispCC,kIOQcomDispPll1,&h)==kIOReturnSuccess && h);
  seedConfiguredStoppedPll(0x00000100u); /* preserve upper bit in USER_CTL */
  IOQcomPllState before;
  assert(h->copyState(&before)==kIOReturnSuccess && before.verdict==kIOQcomPllStopped &&
         before.configured && !before.running && before.configuredHz==600000000ULL);
  trace.clear();
  delayHook=lockAfterTwoDelays;
  IOQcomPllStart stt;
  assert(h->startPll(&stt)==kIOReturnSuccess);
  assert(strcmp(stt.stage,"output")==0 && strcmp(stt.detail,"pll-started")==0);
  assert(stt.started && stt.locked && stt.outputEnabled && !stt.partial && !stt.timedOut);
  assert(stt.stores==3 && stt.polls==3 && delayCalls==2 && delayUsTotal==2);
  assert(stt.configuredHz==600000000ULL);
  assert(stt.beforeMode==0x00800004u && stt.afterMode==0x80800005u);
  assert(stt.beforeOpmode==0u && stt.afterOpmode==1u);
  assert(stt.beforeUser==0x00000100u && stt.afterUser==0x00000107u);
  assert(d->registerWrites()==3 && writes()==3);
  /* Verify exact order of the three stores and zero stores to L/CAL_L/ALPHA */
  std::vector<std::pair<uintptr_t,uint32_t>> stList;
  std::vector<size_t> stIdx;
  for(size_t i=0;i<trace.size();++i) if(trace[i].write){stList.push_back({trace[i].addr,trace[i].value});stIdx.push_back(i);}
  assert(stList.size()==3);
  assert(stList[0].first==kDispPA+kPllOff+kIOQcomTrionOpmodeOffset && stList[0].second==1u);
  assert(stList[1].first==kDispPA+kPllOff+kIOQcomTrionUserCtlOffset && stList[1].second==0x00000107u);
  assert(stList[2].first==kDispPA+kPllOff+kIOQcomTrionModeOffset && stList[2].second==0x80800005u);
  assert(storesTo(kDispPA+kPllOff+kIOQcomTrionLOffset)==0);
  assert(storesTo(kDispPA+kPllOff+kIOQcomTrionCalLOffset)==0);
  assert(storesTo(kDispPA+kPllOff+kIOQcomTrionAlphaOffset)==0);
  /* Three MODE lock-poll loads happened strictly between store 0 and store 1 */
  unsigned pollLoads=0;
  for(size_t i=stIdx[0]+1;i<stIdx[1];++i)
   if(!trace[i].write && trace[i].addr==kDispPA+kPllOff+kIOQcomTrionModeOffset) ++pollLoads;
  assert(pollLoads==3);
  /* Post-start state is running, and a second start refuses as already-running */
  IOQcomPllState after;
  assert(h->copyState(&after)==kIOReturnSuccess && after.verdict==kIOQcomPllRunning &&
         after.running && !after.partial && after.configuredHz==600000000ULL);
  IOQcomPllStart second;
  assert(h->startPll(&second)==kIOReturnBusy && strcmp(second.detail,"already-running")==0 &&
         second.stores==0 && d->registerWrites()==3);
  h->release();
  d->stop(dn); d->release(); dn->release();
  p->stop(pn); p->release(); pn->release(); acc->release(); c->release();
 }

 /* ---- 5. Lock timeout: partial start kept, never rolled back, never reported stopped ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*acc=fixtureAlloc<AccessController>(); assert(p->registerController(acc)==kIOReturnSuccess);
  auto*dn=dispNub(); auto*d=startDisp(dn);
  auto*c=pllConsumer("c507-timeout");
  IOQcomClockPllHandle*h=nullptr;
  assert(p->acquirePll(c,kIOQcomCCDispCC,kIOQcomDispPll1,&h)==kIOReturnSuccess && h);
  seedConfiguredStoppedPll();
  IOQcomPllStart stt;
  assert(h->startPll(&stt)==kIOReturnNotReady);
  assert(strcmp(stt.stage,"lock")==0 && strcmp(stt.detail,"lock-timeout")==0);
  assert(stt.started && !stt.locked && !stt.outputEnabled && stt.partial && stt.timedOut);
  assert(stt.stores==1 && stt.polls==kIOQcomTrionLockPollLimit);
  assert(delayCalls==kIOQcomTrionLockPollLimit-1 && delayUsTotal==kIOQcomTrionLockPollLimit-1);
  /* OPMODE stayed 1 (never rolled back) and USER_CTL/OUTCTRL were never written */
  assert(regs[kDispPA+kPllOff+kIOQcomTrionOpmodeOffset]==1u);
  assert(storesTo(kDispPA+kPllOff+kIOQcomTrionUserCtlOffset)==0);
  assert(storesTo(kDispPA+kPllOff+kIOQcomTrionModeOffset)==0);
  /* Even if hardware register were later cleared, partial latch keeps verdict=partial */
  setReg(kDispPA,kPllOff+kIOQcomTrionOpmodeOffset,0u);
  IOQcomPllState st;
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllPartial && st.partial);
  /* Subsequent start refuses immediately with partial-start-latched, zero stores */
  IOQcomPllStart retry;
  assert(h->startPll(&retry)==kIOReturnBusy && strcmp(retry.stage,"admission")==0 &&
         strcmp(retry.detail,"partial-start-latched")==0 && retry.partial && retry.stores==0);
  assert(d->registerWrites()==1);
  h->release();
  d->stop(dn); d->release(); dn->release();
  p->stop(pn); p->release(); pn->release(); acc->release(); c->release();
 }

 /* ---- 6a. Output-enable failure (USER_CTL swallows store) -> partial latched ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*acc=fixtureAlloc<AccessController>(); assert(p->registerController(acc)==kIOReturnSuccess);
  auto*dn=dispNub(); auto*d=startDisp(dn);
  auto*c=pllConsumer("c507-outfail");
  IOQcomClockPllHandle*h=nullptr;
  assert(p->acquirePll(c,kIOQcomCCDispCC,kIOQcomDispPll1,&h)==kIOReturnSuccess && h);
  seedConfiguredStoppedPll();
  readbackModel=[](uintptr_t addr,uint32_t*w){lockImmediatelyOnRead(addr,w);swallowUserCtl(addr,w);};
  IOQcomPllStart stt;
  assert(h->startPll(&stt)==kIOReturnIOError);
  assert(strcmp(stt.stage,"output")==0 && strcmp(stt.detail,"output-enable-failed")==0);
  assert(stt.started && stt.locked && !stt.outputEnabled && stt.partial);
  assert(stt.stores==2 && storesTo(kDispPA+kPllOff+kIOQcomTrionModeOffset)==0);
  IOQcomPllState st;
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllPartial);
  h->release();
  d->stop(dn); d->release(); dn->release();
  p->stop(pn); p->release(); pn->release(); acc->release(); c->release();
 }

 /* ---- 6b. Global-output failure (MODE drops OUTCTRL) -> partial latched ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*acc=fixtureAlloc<AccessController>(); assert(p->registerController(acc)==kIOReturnSuccess);
  auto*dn=dispNub(); auto*d=startDisp(dn);
  auto*c=pllConsumer("c507-globfail");
  IOQcomClockPllHandle*h=nullptr;
  assert(p->acquirePll(c,kIOQcomCCDispCC,kIOQcomDispPll1,&h)==kIOReturnSuccess && h);
  seedConfiguredStoppedPll();
  readbackModel=[](uintptr_t addr,uint32_t*w){lockImmediatelyOnRead(addr,w);dropGlobalOut(addr,w);};
  IOQcomPllStart stt;
  assert(h->startPll(&stt)==kIOReturnIOError);
  assert(strcmp(stt.stage,"output")==0 && strcmp(stt.detail,"global-output-failed")==0);
  assert(stt.started && stt.locked && !stt.outputEnabled && stt.partial && stt.stores==3);
  IOQcomPllState st;
  assert(h->copyState(&st)==kIOReturnSuccess && st.verdict==kIOQcomPllPartial);
  h->release();
  d->stop(dn); d->release(); dn->release();
  p->stop(pn); p->release(); pn->release(); acc->release(); c->release();
 }

 /* ---- 7. End-to-end diagnosePlls on board shape (live SweetMDSS) + row budget ---- */
 {
  resetEnv();
  auto*pn=pNub(); auto*p=startP(pn);
  auto*acc=fixtureAlloc<AccessController>(); assert(p->registerController(acc)==kIOReturnSuccess);
  auto*dn=dispNub(); auto*d=startDisp(dn);
  /* Seed cold unconfigured PLL1 (expected board boot state before SweetMDSS) */
  setReg(kDispPA,kPllOff+kIOQcomTrionModeOffset,0u);
  setReg(kDispPA,kPllOff+kIOQcomTrionLOffset,0u);
  setReg(kDispPA,kPllOff+kIOQcomTrionCalLOffset,0u);
  setReg(kDispPA,kPllOff+kIOQcomTrionUserCtlOffset,0u);
  setReg(kDispPA,kPllOff+kIOQcomTrionOpmodeOffset,0u);
  setReg(kDispPA,kPllOff+kIOQcomTrionAlphaOffset,0u);
  auto*mdss=fixtureAlloc<IOService>(); mdss->setName("SweetMDSS");
  IOService::publishedServices()["SweetMDSS"]=mdss;
  auto*diag=pllConsumer("sweetclock-diag");
  uint64_t pllStores=99;
  unsigned started=p->diagnosePlls(diag,&pllStores);
  assert(started==0 && pllStores==0 && d->registerWrites()==0 && writes()==0);
  assert(logged("phase=pll-publish result=0 kind=trion offset=0x1000 caps=0x301 supply=0x1 access=cc1:0x1 owned=1 writes=0"));
  assert(logged("phase=pll-bind result=0 generation="));
  assert(logged("phase=pll-query result=0 verdict=stopped mode=0 l=0 cal=0 a=0 op=0 usr=0 hz=0 cfg=0 run=0 fsm=0 reads=6"));
  assert(logged("phase=pll-start result="));
  assert(logged("stage=admission detail=users-present class=SweetMDSS stores=0 polls=0"));
  assert(logged("resource=cc1:0x1 consumer=sweetclock-diag phase=pll-bind result="));
  assert(logged("detail=pll-not-published reads=0"));
  assert(logged("phase=pll-done result=0 detail=start-refused plls=1 queries=1 refusals=1 attempts=1 started=0 start-refusals=1 partial=0 writes=0"));
  /* Every row must fit within the 254-byte console budget (with 7-byte level prefix) */
  for(auto&m:messages){
   std::string s=m; while(!s.empty()&&(s.back()=='\n'||s.back()=='\r')) s.pop_back();
   assert(s.size()+7<=254);
   if(dump && s.find("planID=C5")!=std::string::npos && s.find("phase=pll-")!=std::string::npos) fprintf(stderr,"%s\n",s.c_str());
  }
  IOService::publishedServices().clear();
  mdss->release(); diag->release();
  d->stop(dn); d->release(); dn->release();
  p->stop(pn); p->release(); pn->release(); acc->release();
 }

 printf("PASS: actual C5-07 Trion PLL contract and start engine; zero defaults on plain controllers, "
        "binding/generation/handle accounting, provider admission gates (capability/supply/ownership/access/live-userClass), "
        "all six DISPCC pre-store refusals (fsm-controlled, already-running, partial-state, in-reset, not-configured, config-mismatch) "
        "with zero stores and untouched L/CAL_L/alpha, the verified three-store Trion sequence (OPMODE=RUN -> bounded LOCK_DET poll -> "
        "USER_CTL outputs -> MODE.OUTCTRL with readback), partial-start latching on lock timeout and output failures without rollback "
        "so a partial start is never reported stopped, and the board-shaped diagnosePlls pass under the 254-byte console budget\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c5-pll-') as tmp:
    cpp = Path(tmp) / 'test.cpp'
    binary = Path(tmp) / 'test'
    cpp.write_text('\n'.join([prelude, extra, clock_header, disp_door_header, disp_pll_door_header, disp_rcg_door_header, disp_domain_door_header,
                              clock_source, disp_door_source, disp_pll_door_source, disp_rcg_door_source, disp_domain_door_source, disp_header, disp_source, tests]))
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
