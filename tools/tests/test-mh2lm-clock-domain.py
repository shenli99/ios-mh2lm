#!/usr/bin/env python3
"""C5-01: a local power domain as a read-only resource.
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
clock_header = (arm/'IOQcomClock.h').read_text()
clock_source = (arm/'IOQcomClock.cpp').read_text()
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
# The handle exposes identity and the two calls that are allowed to fail; the
# fields it stores are private exactly like the clock handle's.
handle = clock_header[clock_header.index('class IOQcomClockDomainHandle : public OSObject {'):]
handle = handle[:handle.index('\n};')]
assert handle.index('uint64_t fGeneration;') < handle.index('public:')
assert 'IOReturn powerOn(void);' in handle and 'IOReturn powerOff(void);' in handle
# The verdict policy lives in the provider only: the owner that reads the word
# never assigns a verdict and never claims a power capability.
assert 'state->verdict' not in disp_original and '.verdict=' not in disp_original
assert 'kIOQcomDomainCapPowerOn' not in disp_original
assert 'kIOQcomDomainCapPowerOff' not in disp_original
assert 'kIOQcomDomainCapPowerOn' not in clock_source
assert 'writeReg(' not in clock_source
assert disp_original.count('state->deviceOn=') == 1
assert disp_original.count('kIOQcomGdscOnMask') == 1
assert '{ kIOQcomDispMdssCoreGdsc, kIOQcomDispGdscrOffset, kIOQcomDomainCapQueryState,' in disp_original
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
assert 'uint32_t observed=readReg((uintptr_t)base,offset);' in disp_source
assert 'const volatile uint32_t *)(base' not in disp_source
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

  /* 9: the pair the card does not have yet answers honestly, and neither
   * call reaches a register */
  unsigned allWrites=writes();
  assert(h->powerOn()==kIOReturnUnsupported);
  assert(h->powerOff()==kIOReturnUnsupported);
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

  /* 11: a refused acquisition leaves the tally alone, and the entry reports
   * zero stores because the domain path can only read */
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
  assert(logged("phase=domain-done result=0 detail=read-only-reference domains=1 queries=1 refusals=1 writes=0"));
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
  assert(logged("planID=C5 resource=cc2:0x3 owner=dispcc phase=domain-publish result=0 "
                "gdscr=0x3000 caps=0x1 supply=0x1 access=cc1:0x1 owned=0 writes=0"));
  assert(counted("phase=domain-publish")==1);

  auto*n=domConsumer("dispdomain");
  IOQcomClockDomainHandle*h=NULL;
  assert(p->acquireDomain(n,kIOQcomCCDispCC,kIOQcomDispMdssCoreGdsc,&h)==kIOReturnSuccess&&h);
  assert(h->controller()==kIOQcomCCDispCC&&h->localID()==kIOQcomDispMdssCoreGdsc);
  IOQcomDomainInfo info;memset(&info,0,sizeof info);
  assert(h->copyInfo(&info)==kIOReturnSuccess);
  assert(info.controller==kIOQcomCCDispCC&&info.localID==kIOQcomDispMdssCoreGdsc);
  assert(info.registerOffset==kIOQcomDispGdscrOffset&&info.registerOffset==0x3000);
  assert(info.capabilities==kIOQcomDomainCapQueryState);
  assert(info.domain==kIOQcomDomainCX&&!info.owned);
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
  setReg(0x0af00000,kIOQcomDispGdscrOffset,0x80000000u);
  fireDelayed();
  assert(logged("planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-bind result=0"));
  assert(logged("planID=C5 resource=cc2:0x3 consumer=sweetclock-diag phase=domain-query result=0 verdict=on"));
  assert(logged("phase=domain-done result=0 detail=read-only-reference domains=1 queries=1 refusals=1"));
  assert(p->fHandles==0);
  assert(writes()==0);

  d->stop(dn);
  p->withdrawController(access);access->release();
  d->release();dn->release();
  n->release();p->stop(pn);p->release();pn->release();
  dispccNub=false;
  assert(!live&&!liveMaps);
 }
 assert(writes()==0);
 assert(!live);
 printf("PASS: actual C5-01 local power domain; the contract's zero default for a backend that "
        "publishes none, refused bindings that never reach an owner (absent controller, unpub"
        "lished ID, owner answering for another slot), the gate order (capability, supply, "
        "access clock, owner read) with an untouched caller structure and no load at all on "
        "every refusal, the verdict matrix (on/off/unknown supply/hardware control/override/"
        "collapse-pending) with the device's own on-test deciding, the inherited latch, the "
        "pair identity across two owners of the same local ID, generation voiding after a "
        "withdrawal, the unsupported power pair, exact live-handle accounting, the read-only "
        "diagnostic pass, and the real DISPCC MDSS domain read one word at a time through its "
        "own bounded helper - with zero stores by construction\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c5-domain-') as temp:
    cpp = Path(temp)/'test.cpp'
    cpp.write_text(prelude+extra+clock_header+clock_source+disp_header+disp_source+tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-c5-domain-kept.cpp').write_text(cpp.read_text())
    binary = Path(temp)/'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '')+':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '')+':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)