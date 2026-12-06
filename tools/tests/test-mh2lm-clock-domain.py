#!/usr/bin/env python3
"""C5-02: the one local power domain gains its switch.
Only OS allocation/locking primitives are fixtures: the provider's domain
gate, the handle, the verdict policy and the DISPCC owner table are the
shipped code. Every case also asserts that no store happened anywhere.
Usage: test-mh2lm-clock-domain.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
# The C6 backend fixture already carries the whole splice for this harness: the
# fake kernel prelude (with the delayed-thread-call queue and the DISPCC nub),
# the entry, and the DISPCC backend. Executing its setup keeps one copy of it.
existing = Path(__file__).with_name('test-mh2lm-dispcc-backend.py')
ns = {'__file__': str(existing), '__name__': 'clock_domain_fixture', '__doc__': ''}
# The anchor is longer than the one that file splits on itself: splitting on the
# short form would cut the middle of its own string literal.
head = existing.read_text().split("\narm = Path(sys.argv[1]).resolve()")[0]
exec(compile(head, str(existing), 'exec'), ns)
prelude = ns['prelude']
extra = ns['extra']

arm = Path(sys.argv[1]).resolve()/'iokit/Kernel/arm'
lease_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.h').read_text(), flags=re.M)
lease_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.cpp').read_text(), flags=re.M)
clock_header = lease_door_header + '\n' + (arm/'IOQcomClock.h').read_text()
clock_source = lease_door_source + '\n' + (arm/'IOQcomClock.cpp').read_text()
disp_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispBranchDoor.h').read_text(), flags=re.M)
disp_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispBranchDoor.cpp').read_text(), flags=re.M)
disp_pll_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispPllDoor.h').read_text(), flags=re.M)
disp_pll_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispPllDoor.cpp').read_text(), flags=re.M)
disp_rcg_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispRcgDoor.h').read_text(), flags=re.M)
disp_rcg_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispRcgDoor.cpp').read_text(), flags=re.M)
disp_domain_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispDomainDoor.h').read_text(), flags=re.M)
disp_domain_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispDomainDoor.cpp').read_text(), flags=re.M)
disp_header = (arm/'IOQcomDispCC.h').read_text()
disp_original = (arm/'IOQcomDispCC.cpp').read_text()

# ---- the access rule this harness widens, asserted on the shipped text ----
# The domain handle reaches the entry's private gate with friendship, not with
# a public door; if the friend line goes away the kernel build breaks and the
# only place that can be seen is here.
assert clock_header.count('friend class IOQcomClockDomainHandle;') == 1
assert clock_header.count('friend class IOQcomClockHandle;') == 1
# The harness pokes the live-handle tally, which the kernel keeps private: the
# fixture widens by type (class -> struct), and it says so by pinning the two
# things that make the real build legal - the declaration and the friendship.
assert 'uint64_t fNextGeneration, fNextToken, fHandles;' in clock_header
body = clock_header[clock_header.index('class IOQcomClockProvider : public IOService {'):]
body = body[:body.index('\n};')]
assert body.index('copyDomainStateInternal') < body.index('public:')
assert body.index('diagnoseDomains') < body.index('public:')
assert body.index('IOReturn acquireDomain(') > body.index('public:')
# The three owner hooks are part of the public contract, not an extension.
ctl = clock_header[clock_header.index('class IOQcomClockController : public IOService {'):]
ctl = ctl[:ctl.index('\n};')]
for hook in ('virtual unsigned copyDomainIDs(', 'virtual IOReturn copyDomainInfo(',
             'virtual IOReturn copyDomainState('):
    assert ctl.index('public:') < ctl.index(hook)
# The handle exposes identity and the three calls that are allowed to fail; the
# fields it stores are private exactly like the clock handle's.
handle = clock_header[clock_header.index('class IOQcomClockDomainHandle : public OSObject {'):]
handle = handle[:handle.index('\n};')]
assert handle.index('uint64_t fGeneration;') < handle.index('public:')
assert 'IOReturn powerOn(IOQcomDomainPower *power);' in handle
# C5-03 replaces the placeholder with the real off direction, and the direction is
# only reachable with a declaration: the argument is a pointer the gate refuses
# when it is absent, so "collapse this domain" cannot be said in one word.
assert 'IOReturn powerOff(const IOQcomDomainQuiesce *quiesce,IOQcomDomainPower *power);' in handle
assert 'IOReturn powerOff(void);' not in handle
# Both directions are owner hooks, so the backend pair stays symmetric and a
# backend that published the capability without the code is refused by the gate.
for hook in ('virtual IOReturn powerDomainOn(uint32_t localID,IOQcomDomainPower *power);',
             'virtual IOReturn powerDomainOff(uint32_t localID,IOQcomDomainPower *power);'):
    assert hook in ctl, hook
assert 'powerDomainOff' in clock_header and 'powerDomainOff' in clock_source
assert 'powerDomainOff' in disp_header and 'powerDomainOff' in disp_original
# The quiesce declaration is an interface, not a convenience: four named contracts
# and a user count, with "cannot count" spelled as a value of its own so no caller
# can reach a store by leaving a field zero by accident.
q = clock_header[clock_header.index('enum IOQcomDomainQuiesceBit'):]
q = q[:q.index('\n};')]
for bit in ('kIOQcomDomainQuiesceDma=1u<<0', 'kIOQcomDomainQuiesceInterrupt=1u<<1',
            'kIOQcomDomainQuiesceClock=1u<<2', 'kIOQcomDomainQuiesceReset=1u<<3'):
    assert bit in q, bit
assert '#define kIOQcomDomainQuiesceAll' in q
assert '#define kIOQcomDomainUsersUnknown 0xffffffffu' in q
assert 'uint32_t stopped;' in q and 'uint32_t users;' in q
# The verdict policy lives in the provider only: the owner that reads the word
# never assigns a verdict. The capability word does move - the owner publishes the
# two bits it can now honour, and only those two.
assert 'state->verdict' not in disp_original and '.verdict=' not in disp_original
assert disp_original.count('kIOQcomDomainCapPowerOn') == 1
assert disp_original.count('kIOQcomDomainCapPowerOff') == 1
assert 'kIOQcomDomainCapPowerOn|kIOQcomDomainCapPowerOff' in disp_original
assert 'kIOQcomDomainCapPowerOff' not in disp_header
assert 'kIOQcomDomainCapPowerOn' in clock_source
# The domain's declared sharer travels with the row and is copied on the way out:
# an owner that named a class and a provider that never read it would be the same
# as no declaration at all.
assert 'const char *userClass;' in clock_header
assert 'kIOQcomDomainCX, kIOQcomCCGCC, 1, true, "SweetMDSS"' in disp_original
assert 'info->userClass=entry->userClass;' in disp_original
assert 'info->userClass=entry->userClass;' in disp_original
# The provider never stores: it has no view to store through, which is why the
# gate has to be there rather than in the caller.
assert 'writeReg(' not in clock_source and 'writeRegister(' not in clock_source
assert disp_original.count('state->deviceOn=') == 1
# The owner's tests are written once each and used by every step that needs them:
# the on-test by the read, the already-on short circuit and the wait, the off-test
# by the already-off short circuit and its own wait. A second spelling of either
# would be a second idea of what "on" means.
assert disp_original.count('kIOQcomGdscOnMask') == 5
assert '{ kIOQcomDispMdssCoreGdsc, kIOQcomDispGdscrOffset,' in disp_original
assert 'kIOQcomDomainCapQueryState|kIOQcomDomainCapPowerOn|' in disp_original
# One published domain, not a table that happens to hold one row.
assert 'kIOQcomDispDomainCount=1,' in disp_header
assert disp_original.count('fGdscSeen=true;') == 1

clock_header = re.sub(r'^#include.*\n', '', clock_header, flags=re.M)
clock_header = clock_header.replace('class IOQcomClockHandle : public OSObject {',
                                    'struct IOQcomClockHandle : public OSObject {')
clock_header = clock_header.replace('class IOQcomClockDomainHandle : public OSObject {',
                                    'struct IOQcomClockDomainHandle : public OSObject {')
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
# C5-02's store is preceded by the matching completion barrier; a host build has
# no such instruction, and the trace records the store either way.
disp_source = disp_source.replace('__asm__ volatile("dmb oshst" ::: "memory");', '(void)0;')
assert 'uint32_t observed=readReg((uintptr_t)base,offset);' in disp_source
assert 'const volatile uint32_t *)(base' not in disp_source
# The store is the one device access this candidate adds, and the fixture has to
# see it as a store, not execute it against host memory: the backing store is a
# map here, so it is spliced the same way the load is and the splice is pinned.
assert disp_source.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
disp_source = disp_source.replace('*(volatile uint32_t *)((uintptr_t)base+offset)=value;',
                                  'writeReg((uintptr_t)base,offset,value);')
assert 'writeReg((uintptr_t)base,offset,value);' in disp_source
assert '*(volatile uint32_t *)' not in disp_source
disp_source = '#undef super\n' + disp_source

tests = r'''
static unsigned writes(){unsigned n=0;for(auto&o:trace)if(o.write)++n;return n;}
static unsigned reads(){unsigned n=0;for(auto&o:trace)if(!o.write)++n;return n;}
static unsigned readsAt(uintptr_t address){unsigned n=0;for(auto&o:trace)if(!o.write&&o.addr==address)++n;return n;}
static bool logged(const std::string&n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static unsigned counted(const std::string&n){unsigned c=0;for(auto&m:messages)if(m.find(n)!=std::string::npos)++c;return c;}
static void setReg(uintptr_t pa,uint32_t off,uint32_t v){regs[pa+off]=v;}
static void setData(IOService*s,const char*k,const void*p,unsigned n){
 OSData*d=OSData::withBytes(p,n);assert(d);s->setProperty(k,d);d->release();
}
static IOService*pNub(bool diag=false){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);
 if(diag){uint32_t one=1;setData(n,"sweet,clock-diag",&one,4);}
 return n;
}
static IOQcomClockProvider*startP(IOService*n){
 auto*p=fixtureAlloc<IOQcomClockProvider>();assert(p->start(n));return p;
}
static IOService*domConsumer(const char*name){auto*c=fixtureAlloc<IOService>();c->setName(name);return c;}
/* Every caller that may ask for a collapse has to say what it stopped and how
 * many users it knows of; the fixture spells the three readings once each. */
static IOQcomDomainQuiesce allStopped(){IOQcomDomainQuiesce q;q.stopped=kIOQcomDomainQuiesceAll;q.users=0;return q;}
static IOQcomDomainQuiesce nothingStopped(){IOQcomDomainQuiesce q;q.stopped=0;q.users=0;return q;}
/* A block that will not hold the collapse request: every load answers with the on
 * word, so the bounded wait can only end by spending its budget. */
static void holdsPowerOn(uintptr_t address,uint32_t*w){if(address==0x0af03000)*w=0x80000000u;}
/* The device is what completes a transition, so the fixture makes the block
 * answer: installed as the sleep hook, it flips the GDSCR to the on word after
 * the first interval and leaves it alone afterwards. */
static unsigned coldPolls=0;
static void completeAfterOneSleep(){
 if (++coldPolls==1) setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
}
static uint32_t storesTo(uintptr_t address){
 uint32_t n=0;for(auto&o:trace)if(o.write&&o.addr==address)++n;return n;}

/* A controller that implements nothing beyond the clock contract, which is
 * what every backend written before C5-01 looks like. */
struct PlainController : IOQcomClockController {
 uint32_t id=kIOQcomCCGCC;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo*)APPLE_KEXT_OVERRIDE{return kIOReturnNotFound;}
 IOReturn copyClockState(uint32_t,IOQcomClockState*)APPLE_KEXT_OVERRIDE{return kIOReturnUnsupported;}
};

/* The clock the domain's access word belongs to. Only copyClockState matters:
 * the gate reads one enable bit and, when it is set, the word behind it. */
struct AccessController : IOQcomClockController {
 uint32_t id=kIOQcomCCGCC;
 bool enabled=true;
 uint32_t word=0x80000003u;	/* ENABLE|OFF|1, the device's own gcc_disp_ahb_clk */
 unsigned calls=0;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo*)APPLE_KEXT_OVERRIDE{return kIOReturnNotFound;}
 IOReturn copyClockState(uint32_t,IOQcomClockState*state)APPLE_KEXT_OVERRIDE{
  ++calls;memset(state,0,sizeof *state);
  state->enableBit=enabled;state->raw[0]=word;return kIOReturnSuccess;}
};

/* An owner with a table of its own: one descriptor per domain, one word for the
 * whole instance so a case can move the state without rebuilding anything. */
struct DomainController : IOQcomClockController {
 uint32_t id=kIOQcomCCRPMh+1;	/* cc4: not a backend this build hardcodes */
 std::vector<uint32_t> domainIDs;
 std::map<uint32_t,IOQcomDomainInfo> domains;
 uint32_t raw=0;
 bool readable=true,inherited=false,echoIdentity=false;
 uint32_t echoController=0;
 unsigned domainReads=0,infoReads=0,idQueries=0;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo*)APPLE_KEXT_OVERRIDE{return kIOReturnNotFound;}
 IOReturn copyClockState(uint32_t,IOQcomClockState*)APPLE_KEXT_OVERRIDE{return kIOReturnUnsupported;}
 unsigned copyDomainIDs(uint32_t*ids,unsigned max)APPLE_KEXT_OVERRIDE{
  ++idQueries;
  for (unsigned i=0;i<domainIDs.size()&&i<max;i++) if (ids) ids[i]=domainIDs[i];
  return (unsigned)domainIDs.size();
 }
 IOReturn copyDomainInfo(uint32_t localID,IOQcomDomainInfo*info)APPLE_KEXT_OVERRIDE{
  ++infoReads;
  std::map<uint32_t,IOQcomDomainInfo>::const_iterator it=domains.find(localID);
  if (it==domains.end()) return kIOReturnNotFound;
  *info=it->second;
  if (echoIdentity) info->controller=echoController;
  return kIOReturnSuccess;
 }
 IOReturn copyDomainState(uint32_t localID,IOQcomDomainState*state)APPLE_KEXT_OVERRIDE{
  ++domainReads;
  if (domains.find(localID)==domains.end()) return kIOReturnNotFound;
  state->raw=raw;
  state->powerOn=(raw&0x80000000u)!=0;
  state->hwControl=(raw&0x2u)!=0;
  state->swOverride=(raw&0x4u)!=0;
  state->swCollapse=(raw&0x1u)!=0;
  state->deviceOn=(raw&0x80000007u)==0x80000000u;
  state->inherited=inherited;
  state->readable=readable;
  state->reads=domainReads;
  return readable?kIOReturnSuccess:kIOReturnNotReady;
 }
 /* The provider gate decides whether this is reached at all, so the fake's job
  * is only to say whether it was, and to echo the word it was shown. */
 IOReturn powerDomainOn(uint32_t localID,IOQcomDomainPower*power)APPLE_KEXT_OVERRIDE{
  ++powerCalls;poweredID=localID;
  if (domains.find(localID)==domains.end()) return kIOReturnNotFound;
  if (power) {memset(power,0,sizeof *power);
   power->before=raw;power->after=raw;power->detail="fake";}
  return powerResult;
 }
 unsigned powerCalls=0;
 uint32_t poweredID=0;
 IOReturn powerResult=kIOReturnSuccess;
};
static IOQcomDomainInfo descriptor(uint32_t controller,uint32_t localID,
 uint32_t caps=kIOQcomDomainCapQueryState,uint32_t supply=kIOQcomDomainCX,
 uint32_t accessController=kIOQcomCCGCC,uint32_t accessLocalID=1,bool owned=false){
 IOQcomDomainInfo info;memset(&info,0,sizeof info);
 info.controller=controller;info.localID=localID;info.registerOffset=0x1234;
 info.capabilities=caps;info.domain=supply;
 info.accessController=accessController;info.accessLocalID=accessLocalID;
 info.owned=owned;
 return info;
}
/* Every refusal has to leave the caller's structure exactly as the gate found
 * it: unreadable, no word, no tally. A zero here is never a state. */
/* `resolved` says whether the gate got as far as the identity: a refusal that
 * happens before the owner is asked cannot have filled it in, and a zero there
 * is the honest answer rather than a missing field. */
static void expectUnread(IOQcomDomainState&s,uint32_t localID,bool resolved=true)
{
 assert(s.verdict==kIOQcomDomainUnreadable);
 assert(!s.readable&&s.raw==0&&s.reads==0&&!s.powerOn&&!s.deviceOn);
 assert(s.identity.localID==(resolved?localID:0u));
 assert(s.accessRaw==0||s.accessEnable==0);
}

int main(){
 assert(writes()==0&&reads()==0&&regs.empty());

 /* ---- the contract's own default: a backend that publishes nothing ---- */
 {
  messages.clear();
  auto*pn=pNub();auto*p=startP(pn);
  auto*c=fixtureAlloc<PlainController>();
  assert(p->registerController(c)==kIOReturnSuccess);
  uint32_t ids[4]={0xdeadbeefu,0xdeadbeefu,0xdeadbeefu,0xdeadbeefu};
  assert(c->copyDomainIDs(ids,kIOQcomDomainMax)==0);
  assert(ids[0]==0xdeadbeefu);
  IOQcomDomainInfo info;memset(&info,1,sizeof info);
  assert(c->copyDomainInfo(1,&info)==kIOReturnUnsupported);
  IOQcomDomainState state;memset(&state,1,sizeof state);
  assert(c->copyDomainState(1,&state)==kIOReturnUnsupported);
  auto*n=domConsumer("plain");
  IOQcomClockDomainHandle*h=NULL;
  assert(p->acquireDomain(n,kIOQcomCCGCC,1,&h)==kIOReturnNotFound&&h==NULL);
  assert(logged("resource=cc1:0x1 consumer=plain phase=domain-bind result="+
                std::to_string(kIOReturnNotFound)));
  assert(logged("detail=domain-not-published reads=0"));
  /* publishing nothing must not even be asked for a word */
  assert(!logged("phase=domain-query")&&!logged("phase=domain-publish"));
  assert(p->fHandles==0);
  p->withdrawController(c);c->release();
  n->release();p->stop(pn);p->release();pn->release();
  assert(!live);
 }

 /* ---- the gate's order, the verdict policy and the accounting ---- */
 {
  messages.clear();
  auto*pn=pNub();auto*p=startP(pn);
  auto*access=fixtureAlloc<AccessController>();
  assert(p->registerController(access)==kIOReturnSuccess);
  auto*owner=fixtureAlloc<DomainController>();
  owner->id=kIOQcomCCRPMh+1;
  owner->domainIDs.push_back(3);
  owner->domains[3]=descriptor(owner->id,3);
  owner->inherited=true;
  assert(p->registerController(owner)==kIOReturnSuccess);
  auto*n=domConsumer("domtest");
  IOQcomClockDomainHandle*h=NULL;

  /* no such controller: refused before anything is allocated or read */
  messages.clear();
  assert(p->acquireDomain(n,5,3,&h)==kIOReturnNotReady&&h==NULL);
  assert(logged("resource=cc5:0x3 consumer=domtest phase=domain-bind result="+
                std::to_string(kIOReturnNotReady)));
  assert(logged("detail=controller-absent reads=0"));
  assert(p->fHandles==0);

  /* the malformed-binding family, none of which reaches an owner */
  unsigned readsBefore=owner->domainReads;
  assert(p->acquireDomain(NULL,owner->id,3,&h)==kIOReturnBadArgument&&h==NULL);
  assert(p->acquireDomain(n,0,3,&h)==kIOReturnBadArgument&&h==NULL);
  assert(p->acquireDomain(n,kIOQcomCCMax,3,&h)==kIOReturnBadArgument&&h==NULL);
  assert(p->acquireDomain(n,owner->id,0,&h)==kIOReturnBadArgument&&h==NULL);
  assert(p->acquireDomain(n,owner->id,3,NULL)==kIOReturnBadArgument);
  assert(owner->domainReads==readsBefore);

  /* a published domain binds without touching its word */
  messages.clear();
  assert(p->acquireDomain(n,owner->id,3,&h)==kIOReturnSuccess&&h);
  assert(h->controller()==owner->id&&h->localID()==3&&h->generation()!=0);
  assert(logged("planID=C5 resource=cc4:0x3 consumer=domtest phase=domain-bind result=0 generation="));
  assert(logged("access=cc1:0x1 supply=cx caps=0x1 owned=0 reads=0"));
  assert(p->fHandles==1);
  assert(owner->domainReads==0);
  IOQcomDomainInfo info;memset(&info,0,sizeof info);
  assert(h->copyInfo(&info)==kIOReturnSuccess);
  assert(info.controller==owner->id&&info.localID==3&&info.registerOffset==0x1234);
  assert(info.capabilities==kIOQcomDomainCapQueryState&&info.domain==kIOQcomDomainCX);
  assert(info.accessController==kIOQcomCCGCC&&info.accessLocalID==1&&!info.owned);
  assert(owner->domainReads==0);		/* declared facts, no hardware access */
  assert(h->copyInfo(NULL)==kIOReturnBadArgument);
  assert(h->copyState(NULL)==kIOReturnBadArgument);

  /* 1: the owner publishes no state, so the query is not a refusal of the
   * handle - it is a capability the candidate does not have */
  owner->domains[3]=descriptor(owner->id,3,0);
  messages.clear();
  readsBefore=owner->domainReads;
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnUnsupported);expectUnread(s,3);}
  assert(logged("detail=capability-absent caps=0 reads=0"));
  assert(owner->domainReads==readsBefore);

  /* 2: no declared supply means there is nothing the switch state could be
   * attributed to, so it is refused rather than answered with a local bit */
  owner->domains[3]=descriptor(owner->id,3,kIOQcomDomainCapQueryState,0);
  messages.clear();
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotReady);expectUnread(s,3);}
  assert(logged("detail=supply-absent reads=0"));
  assert(owner->domainReads==readsBefore);

  /* 3: the access clock is off - the gate is what refuses, and the word is
   * never read while the block it lives in is not reachable */
  owner->domains[3]=descriptor(owner->id,3);
  access->enabled=false;
  unsigned accessCalls=access->calls,dispReads=0;
  messages.clear();
  dispReads=readsAt(0x0af03000);
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotReady);expectUnread(s,3);}
  assert(access->calls==accessCalls+1);
  assert(logged("detail=access-absent access=cc1:0x1 enable=0 reads=0"));
  assert(owner->domainReads==readsBefore);
  assert(readsAt(0x0af03000)==dispReads);
  access->enabled=true;

  /* 4: the access controller itself is gone; the gate answers the same way */
  assert(p->withdrawController(access)==kIOReturnSuccess);
  messages.clear();
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotReady);expectUnread(s,3);}
  assert(logged("detail=access-absent access=cc1:0x1 enable=0 reads=0"));
  assert(owner->domainReads==readsBefore);
  assert(p->registerController(access)==kIOReturnSuccess);

  /* 5: the owner read fails - a refusal, never a zero that reads as "off" */
  owner->readable=false;
  messages.clear();
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotReady);
   assert(!s.readable&&s.raw==0&&s.verdict==kIOQcomDomainUnreadable);
   assert(s.identity.localID==3);}
  assert(logged("detail=domain-unreadable reads="+std::to_string(owner->domainReads)));
  owner->readable=true;

  /* 6: the verdict matrix. The word says what it says; only the provider
   * decides what it may be called, and it never calls an unattributable state
   * on. */
  struct {uint32_t raw;uint32_t verdict;bool powerOn;bool deviceOn;const char*detail;} matrix[]={
   {0x80000000u,kIOQcomDomainOn,    true, true, "verdict=on pwr=1 dev=1"},
   {0x00000000u,kIOQcomDomainOff,   false,false,"verdict=off pwr=0 dev=0"},
   {0x80000002u,kIOQcomDomainUnknown,true,false,"verdict=unknown pwr=1 dev=0"},
   {0x80000004u,kIOQcomDomainUnknown,true,false,"verdict=unknown pwr=1 dev=0"},
   /* the device's own on-test fails here even though the power bit is set:
    * bit 31 alone is not "on", and calling it unknown would hide a collapse */
   {0x80000001u,kIOQcomDomainOff,   true, false,"verdict=off pwr=1 dev=0"},
  };
  for (auto&c:matrix) {
   owner->raw=c.raw;
   messages.clear();
   IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnSuccess);
   assert(s.readable&&s.verdict==c.verdict);
   assert(s.raw==c.raw&&s.powerOn==c.powerOn&&s.deviceOn==c.deviceOn);
   assert(s.inherited);			/* the fake latched it: echoed, not derived */
   assert(s.accessEnable==1&&s.accessRaw==0x80000003u);
   assert(s.reads==owner->domainReads&&s.identity.localID==3);
   assert(logged(c.detail));
   assert(logged("access=cc1:0x1 enable=1 access-raw=0x80000003 raw="));
  }
  /* a supply this build does not name is never called on, whatever the bit says */
  owner->raw=0x80000000u;
  owner->domains[3]=descriptor(owner->id,3,kIOQcomDomainCapQueryState,0x99u);
  messages.clear();
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnSuccess);
   assert(s.verdict==kIOQcomDomainUnknown&&s.powerOn&&s.deviceOn);
   assert(logged("verdict=unknown")&&logged("supply=unknown"));}
  owner->domains[3]=descriptor(owner->id,3);

  /* 7: an owner that answers for another controller's slot is not published */
  owner->echoIdentity=true;owner->echoController=kIOQcomCCRPMh;
  messages.clear();
  readsBefore=owner->domainReads;
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotFound);expectUnread(s,3,false);}
  assert(logged("detail=domain-not-published reads=0"));
  assert(owner->domainReads==readsBefore);
  owner->echoIdentity=false;

  /* 8: two owners, the same local ID. The identity is the pair, so both
   * handles answer for their own table and nothing is shared. */
  auto*second=fixtureAlloc<DomainController>();
  second->id=kIOQcomCCRPMh;
  second->domainIDs.push_back(3);
  second->domains[3]=descriptor(second->id,3,kIOQcomDomainCapQueryState,
                                kIOQcomDomainCX,kIOQcomCCGCC,1,true);
  second->raw=0x00000000u;
  assert(p->registerController(second)==kIOReturnSuccess);
  IOQcomClockDomainHandle*other=NULL;
  assert(p->acquireDomain(n,second->id,3,&other)==kIOReturnSuccess&&other);
  assert(other->controller()==kIOQcomCCRPMh&&other->localID()==3);
  IOQcomDomainInfo otherInfo;memset(&otherInfo,0,sizeof otherInfo);
  assert(other->copyInfo(&otherInfo)==kIOReturnSuccess&&otherInfo.owned);
  assert(otherInfo.controller==kIOQcomCCRPMh);
  IOQcomDomainState ours,theirs;
  assert(h->copyState(&ours)==kIOReturnSuccess&&ours.verdict==kIOQcomDomainOn);
  assert(other->copyState(&theirs)==kIOReturnSuccess&&theirs.verdict==kIOQcomDomainOff);
  assert(!theirs.inherited&&theirs.accessEnable==1);
  assert(p->fHandles==2);
  other->release();
  assert(p->fHandles==1);

  /* 9: the card's own boundary. This handle's owner publishes QueryState only,
   * so the switch is refused before the owner is asked and before any load; the
   * off direction does not exist at all, for a reason the caller can read. */
  unsigned allWrites=writes(),allReads=reads(),allPower=owner->powerCalls;
  IOQcomDomainPower noCap;memset(&noCap,0xaa,sizeof noCap);
  messages.clear();
  assert(h->powerOn(&noCap)==kIOReturnUnsupported);
  assert(owner->powerCalls==allPower);		/* the owner never heard of it */
  assert(reads()==allReads&&writes()==allWrites);
  /* a refusal clears the caller's structure rather than leaving a stale word:
   * an unread zero here is the answer, not a missing field */
  assert(noCap.before==0&&noCap.after==0&&noCap.control==0&&noCap.detail==NULL);
  assert(noCap.stores==0&&noCap.polls==0&&noCap.reads==0);
  assert(!noCap.transitioned&&!noCap.completed&&!noCap.timedOut);
  assert(logged("detail=capability-absent caps=0x1"));
  /* the off direction is refused for the same reason: with the declaration
   * complete it is still the missing capability bit that answers, and it answers
   * with the same word, so a reader cannot tell the two directions apart by the
   * reason a backend is not able - only by the phase */
  {IOQcomDomainQuiesce q=allStopped();IOQcomDomainPower offPower;
   memset(&offPower,0xaa,sizeof offPower);
   assert(h->powerOff(&q,&offPower)==kIOReturnUnsupported);
   assert(offPower.before==0&&offPower.after==0&&offPower.stores==0&&offPower.detail==NULL);
   assert(counted("detail=capability-absent caps=0x1")==2);}
  assert(writes()==allWrites);

  /* 10: a withdrawn registration voids the handle it handed out, and the
   * replacement keeps its own era */
  uint64_t era=h->generation();
  assert(p->withdrawController(owner)==kIOReturnSuccess);
  messages.clear();
  readsBefore=owner->domainReads;
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotReady);expectUnread(s,3,false);}
  assert(logged("detail=controller-absent reads=0"));
  assert(owner->domainReads==readsBefore);
  IOQcomDomainInfo gone;memset(&gone,0,sizeof gone);
  assert(h->copyInfo(&gone)==kIOReturnNotReady);
  assert(p->registerController(owner)==kIOReturnSuccess);
  /* the replacement registration is a different era: the old handle is refused
   * for the same reason a withdrawn one is, and it is not the same refusal as
   * "this owner never published it" */
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotReady);expectUnread(s,3,false);}
  IOQcomClockDomainHandle*fresh=NULL;
  assert(p->acquireDomain(n,owner->id,3,&fresh)==kIOReturnSuccess&&fresh);
  assert(fresh->generation()!=era);
  assert(p->fHandles==2);		/* the old handle is still counted until freed */
  fresh->release();
  h->release();
  assert(p->fHandles==0);

  /* 12: a refused acquisition leaves the tally alone, and the entry reports
   * zero stores on this boot because the owner publishes no switch*/
  assert(p->withdrawController(second)==kIOReturnSuccess);
  IOQcomClockDomainHandle*refused=NULL;
  assert(p->acquireDomain(n,second->id,3,&refused)==kIOReturnNotReady);
  assert(refused==NULL&&p->fHandles==0);
  assert(p->registeredWrites()==0);
  assert(writes()==0);

  p->withdrawController(access);access->release();
  p->withdrawController(owner);owner->release();
  second->release();
  n->release();p->stop(pn);p->release();pn->release();
  assert(!live);
 }

 /* ---- the same gate over the opt-in listing, as the device runs it ---- */
 {
  messages.clear();
  auto*pn=pNub(true);auto*p=startP(pn);
  auto*access=fixtureAlloc<AccessController>();
  assert(p->registerController(access)==kIOReturnSuccess);
  auto*owner=fixtureAlloc<DomainController>();
  owner->id=kIOQcomCCRPMh+1;
  owner->domainIDs.push_back(3);
  owner->domains[3]=descriptor(owner->id,3);
  owner->raw=0x80000000u;
  owner->inherited=true;
  assert(p->registerController(owner)==kIOReturnSuccess);
  fireDelayed();
  assert(logged("planID=C5 resource=cc4:0x3 consumer=sweetclock-diag phase=domain-bind result=0 generation="));
  assert(logged("phase=domain-query result=0 verdict=on pwr=1 dev=1"));
  /* the deliberate refusal: cc1 is the first controller that publishes no
   * domain, so its local ID 1 is a clock in the clock table and no domain at
   * all - the same pair, a different resource type */
  assert(logged("resource=cc1:0x1 consumer=sweetclock-diag phase=domain-bind result="+
                std::to_string(kIOReturnNotFound)));
  assert(counted("phase=domain-bind")==2);
  assert(counted("phase=domain-query")==1);
  /* The pass attempts the switch on the domain it found before it queries it,
   * and this owner publishes QueryState only: the attempt is refused by name
   * and the ring costs no store. An attempt is not a query, so the two
   * counters move independently and the done row says which happened. */
  assert(logged("resource=cc4:0x3 consumer=sweetclock-diag phase=domain-power result="+
                std::to_string(kIOReturnUnsupported)+" detail=capability-absent caps=0x1 "
                "stores=0 polls=0"));
  assert(logged("phase=domain-done result=0 detail=inherited-on domains=1 queries=1 "
                "refusals=1 writes=0 attempts=1 powered=0 transitions=0"));
  assert(counted("phase=domain-done")==1);
  /* the pass released every reference it took and stored nothing */
  assert(p->fHandles==0);
  assert(writes()==0);
  assert(logged("phase=diag-done result=0 detail=zero-writes"));
  p->withdrawController(access);access->release();
  p->withdrawController(owner);owner->release();
  p->stop(pn);p->release();pn->release();
  assert(!live);
 }

 /* ---- 11: the gate's order, seen from the owner's side ---- */
 /* Every refusal below is a different fix, so each one has to be reachable and
  * distinguishable from the outside. The owner counts the calls it receives: a
  * gate that ran in the wrong order would show up as a call that should not
  * have happened, which is the failure this block is for. */
 {
  messages.clear();
  auto*pn=pNub();auto*p=startP(pn);
  auto*access=fixtureAlloc<AccessController>();
  assert(p->registerController(access)==kIOReturnSuccess);
  auto*owner=fixtureAlloc<DomainController>();
  owner->id=kIOQcomCCRPMh;owner->domainIDs.push_back(3);
  owner->raw=0x00000000u;			/* off, and it would complete */
  owner->domains[3]=descriptor(owner->id,3,kIOQcomDomainCapQueryState,0x99u);
  assert(p->registerController(owner)==kIOReturnSuccess);
  auto*n=domConsumer("powergate");
  IOQcomClockDomainHandle*h=NULL;
  assert(p->acquireDomain(n,owner->id,3,&h)==kIOReturnSuccess&&h);

  /* an undeclared supply and an unnamed one are separate refusals, and neither
   * asks the owner for a switch */
  struct {uint32_t supply;int result;const char*detail;} supplies[]={
   {0,            kIOReturnNotReady,   "detail=supply-absent"},
   {0x99u,        kIOReturnUnsupported,"detail=supply-unknown supply=0x99"},
  };
  for (auto&c:supplies) {
   /* the capability bit is satisfied here on purpose: the supply gate is the
    * one under test, and it sits behind the capability, not beside it */
   owner->domains[3]=descriptor(owner->id,3,
    kIOQcomDomainCapQueryState|kIOQcomDomainCapPowerOn,c.supply,kIOQcomCCGCC,1,true);
   messages.clear();
   IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==c.result);
   assert(owner->powerCalls==0&&reads()==0&&writes()==0);
   assert(pw.stores==0&&!pw.transitioned);
   assert(logged(c.detail));
  }
  /* a supply this build names is still not permission: the capability bit is,
   * and it is granted per domain */
  owner->domains[3]=descriptor(owner->id,3,kIOQcomDomainCapQueryState,kIOQcomDomainCX);
  messages.clear();
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnUnsupported);
   assert(owner->powerCalls==0);
   assert(logged("detail=capability-absent caps=0x1"));}
  /* ... and neither is the bit on its own: the owner has to be the one that
   * took the domain from the firmware */
  owner->powerResult=kIOReturnSuccess;
  owner->domains[3]=descriptor(owner->id,3,
   kIOQcomDomainCapQueryState|kIOQcomDomainCapPowerOn,kIOQcomDomainCX);
  messages.clear();
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnUnsupported);
   assert(owner->powerCalls==0);
   assert(logged("detail=not-owned"));}
  /* the access prerequisite is read live, after the ownership gate, from the
   * controller the descriptor names - and a stale earlier read does not count */
  owner->domains[3]=descriptor(owner->id,3,
   kIOQcomDomainCapQueryState|kIOQcomDomainCapPowerOn,kIOQcomDomainCX,kIOQcomCCGCC,1,true);
  messages.clear();
  access->enabled=false;
  unsigned before=access->calls;
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnNotReady);
   assert(owner->powerCalls==0&&writes()==0);
   assert(access->calls==before+1);		/* asked again, not remembered */
   assert(logged("detail=access-absent access=cc1:0x1 enable=0"));}
  /* all four gates satisfied: the owner is asked once, with the identity the
   * handle was bound to, and its answer is what the caller gets back */
  access->enabled=true;
  messages.clear();
  owner->raw=0x80000000u;
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnSuccess);
   assert(owner->powerCalls==1&&owner->poweredID==3);
   assert(pw.before==0x80000000u&&pw.stores==0);
   assert(logged("phase=domain-power result=0 detail=fake"));
   /* the handle has no consumer name of its own - it says what it is, the same
    * word the C5-01 query row uses */
   assert(logged("consumer=handle"));}
  /* and the owner's failure is passed through unchanged, not retried */
  owner->powerResult=kIOReturnNotReady;
  messages.clear();
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnNotReady);
   assert(owner->powerCalls==2);
   assert(logged("phase=domain-power result="+std::to_string(kIOReturnNotReady)+
                 " detail=fake"));}
  owner->powerResult=kIOReturnSuccess;
  /* the same gate refuses a voided handle before it asks anything */
  uint64_t era=h->generation();
  assert(p->withdrawController(owner)==kIOReturnSuccess);
  unsigned callsAfter=owner->powerCalls;
  messages.clear();
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnNotReady);
   assert(owner->powerCalls==callsAfter&&writes()==0);
   assert(pw.stores==0&&pw.detail==NULL);
   assert(logged("detail=controller-absent"));}
  (void)era;
  h->release();
  assert(p->fHandles==0);
  owner->release();			/* withdrawn above; the reference is ours */
  p->withdrawController(access);access->release();
  n->release();
  p->stop(pn);p->release();pn->release();
  assert(!live);
 }

 /* ---- the real owner: DISPCC publishing MDSS core GDSCR 0x3000 ---- */
 {
  messages.clear();
  auto*pn=pNub(true);auto*p=startP(pn);
  auto*access=fixtureAlloc<AccessController>();
  assert(p->registerController(access)==kIOReturnSuccess);
  dispccNub=true;
  auto*dn=fixtureAlloc<IOService>();
  {uint32_t abi=1;setData(dn,"sweet,dispcc-abi",&abi,4);}
  {uint32_t variant=0x8150;setData(dn,"sweet,dispcc-variant",&variant,4);}
  auto*d=fixtureAlloc<IOQcomDispCC>();
  assert(d->start(dn));
  /* the row that says what the owner declared, before anything is asked */
  /* C5-02 moves exactly two fields of this row: the owner now publishes the
   * power bit it can honour, and it says it took the domain from the firmware.
   * The window is still untouched at publish time, so the store tally is 0. */
  /* C5-03 moves one field of this row: the owner now publishes the off bit it can
   * honour as well, so the capability word is the three bits the card needs and
   * nothing else. */
  assert(logged("planID=C5 resource=cc2:0x3 owner=dispcc phase=domain-publish result=0 "
                "gdscr=0x3000 caps=0x301 supply=0x1 access=cc1:0x1 owned=1 writes=0"));
  assert(counted("phase=domain-publish")==1);

  auto*n=domConsumer("dispdomain");
  IOQcomClockDomainHandle*h=NULL;
  assert(p->acquireDomain(n,kIOQcomCCDispCC,kIOQcomDispMdssCoreGdsc,&h)==kIOReturnSuccess&&h);
  assert(h->controller()==kIOQcomCCDispCC&&h->localID()==kIOQcomDispMdssCoreGdsc);
  IOQcomDomainInfo info;memset(&info,0,sizeof info);
  assert(h->copyInfo(&info)==kIOReturnSuccess);
  assert(info.controller==kIOQcomCCDispCC&&info.localID==kIOQcomDispMdssCoreGdsc);
  assert(info.registerOffset==kIOQcomDispGdscrOffset&&info.registerOffset==0x3000);
  assert(info.capabilities==(kIOQcomDomainCapQueryState|kIOQcomDomainCapPowerOn|
                             kIOQcomDomainCapPowerOff));
  assert(info.domain==kIOQcomDomainCX&&info.owned);
  assert(info.accessController==kIOQcomCCGCC&&info.accessLocalID==1);

  /* one load through the bounded helper, under a satisfied gate */
  unsigned baseline=readsAt(0x0af03000);
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
  IOQcomDomainState state;memset(&state,0xaa,sizeof state);
  unsigned writesBefore=writes();
  assert(h->copyState(&state)==kIOReturnSuccess);
  assert(state.readable&&state.verdict==kIOQcomDomainOn);
  assert(state.raw==0x80000000u&&state.powerOn&&state.deviceOn&&!state.hwControl);
  assert(state.inherited);		/* on at the first look, and never voted */
  assert(state.accessEnable==1&&state.accessRaw==0x80000003u);
  assert(state.identity.controller==kIOQcomCCDispCC);
  assert(state.reads>=1u);
  assert(readsAt(0x0af03000)==baseline+1);
  assert(writes()==writesBefore);
  assert(logged("verdict=on pwr=1 dev=1"));
  assert(logged("access=cc1:0x1 enable=1 access-raw=0x80000003 raw=0x80000000"));

  /* the gate is the only thing that stops the read: with the access clock off
   * the word is not loaded at all, and the answer is a refusal, not "off" */
  baseline=readsAt(0x0af03000);
  access->enabled=false;
  messages.clear();
  {IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnNotReady);
   assert(s.verdict==kIOQcomDomainUnreadable&&s.raw==0&&s.reads==0&&!s.readable);
   assert(s.identity.localID==kIOQcomDispMdssCoreGdsc);}
  assert(readsAt(0x0af03000)==baseline);
  assert(logged("detail=access-absent access=cc1:0x1 enable=0 reads=0"));
  access->enabled=true;

  /* the two words the device never calls on, and the collapse-pending one
   * that bit 31 alone would have called on */
  struct {uint32_t raw;uint32_t verdict;bool powerOn;bool deviceOn;} words[]={
   {0x80000002u,kIOQcomDomainUnknown,true,false},
   {0x80000004u,kIOQcomDomainUnknown,true,false},
   {0x80000001u,kIOQcomDomainOff,    true,false},
  };
  for (auto&w:words) {
   setReg(0x0af00000,kIOQcomDispGdscrOffset,w.raw);
   IOQcomDomainState s;memset(&s,0xaa,sizeof s);
   assert(h->copyState(&s)==kIOReturnSuccess);
   assert(s.raw==w.raw&&s.verdict==w.verdict);
   assert(s.powerOn==w.powerOn&&s.deviceOn==w.deviceOn);
   assert(s.inherited);			/* latched at the first read, not moved */
  }
  /* off now, and the latch still reports the state the domain was found in */
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x0u);
  IOQcomDomainState off;memset(&off,0xaa,sizeof off);
  assert(h->copyState(&off)==kIOReturnSuccess);
  assert(off.verdict==kIOQcomDomainOff&&!off.powerOn&&!off.deviceOn&&off.inherited);


  /* ---- C5-02: the transition this card is about ---- */
  /* Every case below goes through the handle, which is the only door the card
   * allows, so the gate that C5-01 proved is satisfied on every one of them. */
  unsigned storesBefore=writes(),failedBefore=d->fWriteFailures;

  /* 1: a domain that is already on is not written. The word it holds is the
   * answer, and writing it back would make a boot that inherited a state claim
   * to have produced one. */
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnSuccess);
   assert(pw.before==0x80000000u&&pw.after==0x80000000u);
   assert(pw.stores==0&&pw.polls==0&&!pw.transitioned&&pw.completed&&!pw.timedOut);
   assert(std::string(pw.detail)=="already-on");
   assert(writes()==storesBefore&&storesTo(0x0af03000)==0);}

  /* 2: the two boundary bits the vendor reserves are refusals before the store,
   * and each names the bit that stopped it - software may not fight hardware,
   * and it may not re-take a switch it is not verified to hold */
  struct {uint32_t raw;const char*detail;} locked[]={
   {0x80000002u,"hardware-control"},
   {0x80000004u,"software-override"},
  };
  for (auto&c:locked) {
   setReg(0x0af00000,kIOQcomDispGdscrOffset,c.raw);
   IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnUnsupported);
   assert(pw.before==c.raw&&pw.after==c.raw&&pw.stores==0&&pw.polls==0);
   assert(!pw.transitioned&&!pw.completed&&std::string(pw.detail)==c.detail);
   assert(writes()==storesBefore&&storesTo(0x0af03000)==0);
  }

  /* 3: the card's own case. A collapsed word - SW_COLLAPSE set, power off -
   * becomes one store of `before & ~SW_COLLAPSE`, then the bounded wait, and the
   * completion is decided by the device's on-test on a fresh load, not by the
   * wait ending. The interval is the stated one and it is run exactly once. */
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x00000001u);
  coldPolls=0;waitHook=completeAfterOneSleep;
  uint64_t ticksBefore=fakeTicks;
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnSuccess);
   assert(pw.before==0x00000001u&&std::string(pw.detail)=="cold-transition");
   assert(pw.control==0x00000000u);		/* collapse cleared, nothing else */
   assert(pw.stores==1&&pw.transitioned&&pw.completed&&!pw.timedOut);
   assert(pw.polls==2&&pw.after==0x80000000u);
   assert(fakeTicks-ticksBefore==(uint64_t)kIOQcomGdscPollSleepMs*1000u);
   assert(writes()==storesBefore+1);}
  waitHook=NULL;
  assert(storesTo(0x0af03000)==1);
  {uint32_t stored=0xffffffffu;
   for (auto&o:trace) if(o.write&&o.addr==0x0af03000) stored=o.value;
   assert(stored==0x00000000u);}		/* the value the ring is believed on */
  assert(d->fWriteFailures==failedBefore);
  assert(regs[0x0af03000]==0x80000000u);

  /* 4: the wait is bounded and its exhaustion is not undoable. Nothing ever
   * completes, so the budget is spent exactly, the store stays where it was put
   * - a domain told to come up and left mid-transition is reported, not
   * retracted - and the verdict is a partial power-on, not a clean failure. */
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x00000001u);
  waitHook=NULL;
  unsigned w4=writes();
  ticksBefore=fakeTicks;
  {IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h->powerOn(&pw)==kIOReturnNotReady);
   assert(pw.stores==1&&pw.polls==kIOQcomGdscPollLimit&&pw.timedOut&&!pw.completed);
   assert(pw.transitioned&&pw.after==0x00000000u);
   assert(std::string(pw.detail)=="no-completion");
   assert(fakeTicks-ticksBefore==(uint64_t)(kIOQcomGdscPollLimit-1)*
                                 kIOQcomGdscPollSleepMs*1000u);
   assert(writes()==w4+1);}
  assert(regs[0x0af03000]==0x00000000u);	/* the store was kept, not undone */

  /* an ID this owner does not publish is refused by the owner's own table */
  IOQcomClockDomainHandle*none=NULL;
  assert(p->acquireDomain(n,kIOQcomCCDispCC,kIOQcomDispDomainCount+3,&none)==kIOReturnNotFound);
  assert(none==NULL);
  assert(logged("resource=cc2:0x4 consumer=dispdomain phase=domain-bind result="+
                std::to_string(kIOReturnNotFound)));

  /* the device listing reads the same domain through the same gate; the
   * fixture's own reference is dropped first so the tally it leaves behind is
   * the pass's own, which has to be zero */
  h->release();
  assert(p->fHandles==0);
  messages.clear();		/* only the pass's own rows from here on */
  unsigned passStores=writes();
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
  fireDelayed();
  assert(logged("planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-bind result=0"));
  assert(logged("planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-query result=0 verdict=on"));
  /* The device found the domain on and said so: the attempt is on the ring as a
   * success with zero stores, and the pass reports the inheritance instead of
   * claiming a transition it did not make. */
  /* the reads column is the window's running tally, not the attempt's, so it is
   * only asserted to be present: the money is before/after/control/stores/polls */
  assert(logged("consumer=sweetclock-diag phase=domain-power result=0 detail=already-on "
                "before=0x80000000 after=0x80000000 control=0 stores=0 polls=0 reads="));
  assert(logged("transitioned=0 completed=1"));
  assert(counted("phase=domain-power")==1);
  /* C5-03 asks for the collapse in the same pass and is refused by its own
   * empty declaration: this pass stopped nothing, and the gate says which. No
   * row of the pass claims a collapse and the pass wrote nothing. */
  assert(counted("phase=domain-off")==1);
                /* %#x prints a bare 0 for zero: this row says `stopped=0` */
  assert(logged("consumer=sweetclock-diag phase=domain-off result="+
                std::to_string(kIOReturnNotReady)+
                " detail=quiesce-incomplete stopped=0 want=0xf stores=0 polls=0"));
  /* `powered` counts attempts that ended with the domain usable - an inherited
   * on is one of them - while `transitions` counts the stores. Those two words
   * are what keeps "it works" and "I made it work" from being confused. */
  assert(logged("phase=domain-done result=0 detail=inherited-on domains=1 queries=1 "
                "refusals=1 writes=0 attempts=1 powered=1 transitions=0 "
                "off-attempts=1 off-refusals=1"));
  assert(p->fHandles==0);
  /* the pass added no store of its own: the two the earlier cases made are
   * still on the window and still counted by the owner */
  assert(writes()==passStores);
  assert(d->registerWrites()==2);

  /* ---- the card's own sequence: transition, then the allowed access ---- */
  /* Same pass, cold domain: the store is the one C5-02 permits, the wait is the
   * one it budgets, and the read-only access the card asks for comes after the
   * transition on the ring, not before it. */
  messages.clear();
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x00000001u);
  coldPolls=0;waitHook=completeAfterOneSleep;
  unsigned poweredStores=writes();
  auto*dc=domConsumer("sweetclock-diag");
  p->diagnoseDomains(dc);
  dc->release();
  waitHook=NULL;
  assert(logged("consumer=sweetclock-diag phase=domain-power result=0 detail=cold-transition "
                "before=0x1 after=0x80000000 control=0 stores=1 polls=2 reads="));
  assert(writes()==poweredStores+1);
  assert(d->registerWrites()==3);
  {auto idx=[&](const char*n){for(size_t i=0;i<messages.size();i++)
    if(messages[i].find(n)!=std::string::npos)return i;return messages.size();};
   assert(idx("phase=domain-power")<idx("phase=domain-query"));
   assert(idx("phase=domain-query")<idx("phase=domain-done"));}
  assert(logged("phase=domain-query result=0 verdict=on pwr=1 dev=1"));
  /* ... and only now does the pass call the boot a transition: the word changed
   * because this boot wrote it, which is exactly the claim C5-01 could not make */
  assert(logged("phase=domain-done result=0 detail=powered domains=1 queries=1 refusals=1 "
                "writes=1 attempts=1 powered=1 transitions=1 "
                "off-attempts=1 off-refusals=1"));
  assert(p->fHandles==0);

  /* the store helper is bounded by the window and by the word: a refused store
   * is counted as a failure and never reaches the device */
  unsigned storeTries=writes();
  assert(!d->writeRegister(0x20000u,0x0u));	/* one word past the window */
  assert(!d->writeRegister(kIOQcomDispGdscrOffset+1u,0x0u));	/* not aligned */
  assert(writes()==storeTries);
  assert(d->fWriteFailures==failedBefore+2);

  /* ---- C5-03: the collapse, and what may not be faked to get it ---- */
  /* The off direction has its own door and its own argument, and every case below
   * is a reason not to store. The accounting is the on path's: one row, no
   * lifetime left behind, and on refusal not even a load of the word. */
  IOQcomClockDomainHandle*h3=NULL;
  assert(p->acquireDomain(n,kIOQcomCCDispCC,kIOQcomDispMdssCoreGdsc,&h3)==kIOReturnSuccess&&h3);
  unsigned offBase=writes(),offReads=readsAt(0x0af03000);

  /* 1: the display service is live. This is the state the 0170 ring showed - MDSS
   * is scanning out and treats this core domain as a hard admission prerequisite -
   * so this is the case the real board takes, and the row names the class rather
   * than saying "cannot". Nothing is loaded: the gate answers from the declared
   * user, before the capability word and long before the window. */
  auto*liveUser=fixtureAlloc<IOService>();
  IOService::publishedServices()["SweetMDSS"]=liveUser;
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
  messages.clear();
  {IOQcomDomainQuiesce q=allStopped();IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h3->powerOff(&q,&pw)==kIOReturnBusy);
   assert(pw.before==0&&pw.after==0&&pw.control==0&&pw.stores==0&&pw.polls==0);
   assert(pw.reads==0&&!pw.transitioned&&!pw.completed&&pw.detail==NULL);}
  assert(logged("phase=domain-off result="+std::to_string(kIOReturnBusy)+
                " detail=users-present class=SweetMDSS stores=0 polls=0"));
  assert(writes()==offBase&&readsAt(0x0af03000)==offReads);
  /* The probe retained the service it matched and released it again: the count
   * back at one is the proof, and the fake's allocator at the end of the case is
   * the proof nothing else kept a reference. */
  assert(liveUser->refs.load()==1);
  IOService::publishedServices().erase("SweetMDSS");
  liveUser->release();

  /* 2..5: the declaration itself, weighed before the capability word. An absent
   * one, a partial one, and the two different ways of counting users each answer
   * with their own name, and none of them touches the device. */
  IOQcomDomainQuiesce partial=nothingStopped();
  partial.stopped=kIOQcomDomainQuiesceDma|kIOQcomDomainQuiesceInterrupt;
  IOQcomDomainQuiesce unknownUsers=allStopped();
  unknownUsers.users=kIOQcomDomainUsersUnknown;
  IOQcomDomainQuiesce twoUsers=allStopped();
  twoUsers.users=2;
  struct {const IOQcomDomainQuiesce *quiesce;int result;std::string detail;} declarations[]={
   {NULL,         kIOReturnBadArgument,"detail=quiesce-absent"},
   {&partial,     kIOReturnNotReady,   "detail=quiesce-incomplete stopped=0x3 want=0xf"},
   {&unknownUsers,kIOReturnNotReady,   "detail=users-unknown"},
   {&twoUsers,    kIOReturnBusy,       "detail=users-remaining users=2"},
  };
  for (auto&c:declarations) {
   messages.clear();
   IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h3->powerOff(c.quiesce,&pw)==c.result);
   assert(pw.stores==0&&pw.polls==0&&pw.reads==0&&!pw.transitioned&&!pw.completed);
   assert(pw.before==0&&pw.after==0&&pw.detail==NULL);	/* the caller's struct is left zeroed */
   assert(logged(c.detail));
   assert(writes()==offBase&&readsAt(0x0af03000)==offReads);
  }

  /* 6: the two boundary bits are the same refusals in this direction, and they
   * come before the store for the same two reasons */
  struct {uint32_t raw;const char*detail;} lockedOff[]={
   {0x80000002u,"hardware-control"},
   {0x80000004u,"software-override"},
  };
  for (auto&c:lockedOff) {
   setReg(0x0af00000,kIOQcomDispGdscrOffset,c.raw);
   messages.clear();
   IOQcomDomainQuiesce q=allStopped();
   IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h3->powerOff(&q,&pw)==kIOReturnUnsupported);
   assert(pw.before==c.raw&&pw.after==c.raw&&pw.stores==0&&pw.polls==0);
   assert(!pw.transitioned&&!pw.completed&&!pw.timedOut);
   assert(std::string(pw.detail)==c.detail);
   assert(writes()==offBase);
  }

  /* 7: an already-off domain is not written, in both shapes that mean off - the
   * one that never asked and the one still waiting to collapse. Writing the
   * request it already satisfies would turn a boot that found the domain off into
   * a boot that claims to have switched it off. */
  uint32_t offWords[]={0x00000000u,0x80000001u};
  for (uint32_t raw:offWords) {
   setReg(0x0af00000,kIOQcomDispGdscrOffset,raw);
   messages.clear();
   IOQcomDomainQuiesce q=allStopped();
   IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h3->powerOff(&q,&pw)==kIOReturnSuccess);
   assert(pw.before==raw&&pw.after==raw&&pw.control==0);
   assert(pw.stores==0&&pw.polls==0&&pw.transitioned==false&&pw.completed&&!pw.timedOut);
   assert(std::string(pw.detail)=="already-off");
   assert(writes()==offBase);
   assert(logged("phase=domain-off result=0 detail=already-off"));
  }

  /* 8: the card's own off case. One store of `before | collapse`, the request set
   * and every other bit preserved, then one poll - because the store is itself the
   * request and the device answers on the next load. That is a property of this
   * word, not a claim that a shutdown was fast: nothing in the window is an
   * independent off handshake, so `polls=1` is the floor, not a measurement. */
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
  coldPolls=0;waitHook=NULL;
  unsigned offStoreBase=writes(),offTicks=fakeTicks;
  messages.clear();
  {IOQcomDomainQuiesce q=allStopped();IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h3->powerOff(&q,&pw)==kIOReturnSuccess);
   assert(pw.before==0x80000000u&&pw.after==0x80000001u);
   assert(pw.control==0x80000001u);	/* the request, with the power bit kept */
   assert(pw.stores==1&&pw.polls==1&&pw.transitioned&&pw.completed&&!pw.timedOut);
   assert(std::string(pw.detail)=="cold-collapse");}
  assert(fakeTicks==offTicks);		/* the first load decides; no interval is slept */
  assert(writes()==offStoreBase+1);
  assert(logged("phase=domain-off result=0 detail=cold-collapse before=0x80000000 "
                "after=0x80000001 control=0x80000001 stores=1 polls=1"));
  assert(regs[0x0af03000]==0x80000001u);

  /* 9: a block that will not hold the request. The wait is bounded, the store is
   * kept - a domain told to go down and left mid-collapse is reported, not
   * retracted - and the word coming back up is the device's answer, not ours. */
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
  readbackModel=holdsPowerOn;
  coldPolls=0;
  offStoreBase=writes();offTicks=fakeTicks;
  messages.clear();
  {IOQcomDomainQuiesce q=allStopped();IOQcomDomainPower pw;memset(&pw,0xaa,sizeof pw);
   assert(h3->powerOff(&q,&pw)==kIOReturnNotReady);
   assert(pw.stores==1&&pw.polls==kIOQcomGdscPollLimit&&pw.timedOut&&!pw.completed);
   assert(pw.after==0x80000000u);	/* what the device kept saying */
   assert(pw.transitioned&&std::string(pw.detail)=="no-collapse");
   assert(fakeTicks-offTicks==(uint64_t)(kIOQcomGdscPollLimit-1)*
                              kIOQcomGdscPollSleepMs*1000u);}
  readbackModel=NULL;
  assert(writes()==offStoreBase+1);
  assert(regs[0x0af03000]==0x80000001u);	/* the store was kept, not undone */
  assert(logged("phase=domain-off result="+std::to_string(kIOReturnNotReady)));

  h3->release();
  assert(p->fHandles==0);
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);

  d->stop(dn);
  p->withdrawController(access);access->release();
  d->release();dn->release();
  n->release();p->stop(pn);p->release();pn->release();
  dispccNub=false;
  assert(!live&&!liveMaps);
 }
 /* The whole run's store ledger, asserted once at the end: the two directions
  * between them add exactly two kinds of write - the MDSS GDSCR word with the
  * collapse request cleared, and the same word with it set - so every store this
  * harness ever made is one of those, and nothing else may appear anywhere. The
  * three on stores are the completed transition, the timed-out one and the one
  * the diagnostic pass made; the two off stores are the collapse and the one the
  * block would not hold. Every already-* case, both boundary bits, the whole
  * declaration ladder and every refusal wrote nothing. */
 {unsigned other=0,on=0,off=0,odd=0;
  for (auto&o:trace) if (o.write) {
   if (o.addr!=0x0af03000) {++other;continue;}
   /* Two shapes now, and only two: an on store is the word with the request
    * cleared, an off store is the word with it set. Both keep every other bit,
    * so the collapsed word is the only one that has bit 0 - and a value that is
    * neither the on word nor that one is a rewrite this driver must never make. */
   if (o.value&1u) ++off; else ++on;
   if (o.value!=0x00000000u&&o.value!=0x80000001u) ++odd;
  }
  assert(other==0&&odd==0);
  assert(on==3);	/* the completed, the exhausted, and the pass's */
  assert(off==2);	/* the collapse, and the one the block would not hold */}
 assert(!live);
 printf("PASS: actual C5-02 local power domain transition and the C5-03 collapse it mirrors; "
        "the contract's zero default for a "
        "backend that publishes none, refused bindings that never reach an owner (absent "
        "controller, unpublished ID, owner answering for another slot), the gate order "
        "(capability, supply, access clock, ownership) with an untouched caller structure and "
        "no load at all on every refusal, the verdict matrix (on/off/unknown supply/hardware "
        "control/override/collapse-pending) with the device's own on-test deciding, the "
        "inherited latch, the pair identity across two owners of the same local ID, generation "
        "voiding after a withdrawal, exact live-handle accounting, the read-only diagnostic "
        "pass, and - on the real DISPCC MDSS domain - one store of before&~collapse, the "
        "bounded wait on a fresh load (completing once, exhausting once without undo), the "
        "refusals that never reach a store, and an already-on word that is never written; and, "
        "going down, the same bounded wait with the store kept when the block will not hold the "
        "request, one store of before|collapse with every other bit preserved, no store at all "
        "for an already-off word, the same two boundary refusals, the registry probe that names "
        "a live sharer instead of guessing, and the declaration ladder (absent, partial, "
        "users-unknown, users-remaining) that is weighed before the capability word and never "
        "loads the word it cannot yet be trusted with\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c5-domain-') as temp:
    cpp = Path(temp)/'test.cpp'
    cpp.write_text(prelude+extra+clock_header+disp_door_header+disp_pll_door_header+disp_rcg_door_header+disp_domain_door_header+clock_source+disp_door_source+disp_pll_door_source+disp_rcg_door_source+disp_domain_door_source+disp_header+disp_source+tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-c5-domain-kept.cpp').write_text(cpp.read_text())
    binary = Path(temp)/'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '')+':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '')+':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)