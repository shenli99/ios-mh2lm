#!/usr/bin/env python3
"""Actual C4-01 RPMhCC backend, driven against the real SweetRPMh owner and a
command DB built the way the device's page is laid out.
Usage: test-mh2lm-rpmhcc-backend.py EXTRACTED_XNU

What this proves, and why it is the whole card:
 * the node's identity is refused before any resource is looked at, so a wrong
   variant or a malformed name cannot reach the DB walk;
 * the three-way agreement (vendor table, node class, command DB) refuses each
   disagreement on its own row instead of substituting a default;
 * one declared rate is answered with rate-source=declared and no readback, and
   no store, mapping or TCS is taken by this translation unit at all;
 * the provider sees exactly one more controller and one more probe, and the
   registered write sum stays zero.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

here = Path(__file__).with_name
# The C1 fixture patches the primitives the shipping backends depend on
# (zero-filled OSObject storage, a storing setProperty, a re-lock that fails
# instead of deadlocking); the display-service fixture supplies SweetRPMh and
# its MMIO/cmd-DB page.
clock = here('test-mh2lm-clock-provider.py')
ns = {'__file__': str(clock), '__name__': 'rpmhcc_clock', '__doc__': ''}
exec(compile(clock.read_text().split('arm = Path(sys.argv[1])')[0], str(clock), 'exec'), ns)
prelude = ns['prelude']
extra = ns['extra']
# The C1 fixture's extra block carries its own OSData, and the display-service
# fixture supplies the kernel's OSData with the DSI memory objects. One class,
# one definition: keep the thread-call half of extra and take OSData from the
# display fixture.
head, _, extra = extra.partition('using thread_call_param_t')
assert 'struct OSData' in head and 'thread_call_param_t' not in head
extra = 'using thread_call_param_t' + extra

# The diagnostic entry is a 5 s delayed thread call on the device; queue it so
# the listing runs after this backend has registered.
extra = extra.replace('''/* The diagnostic entry is armed with a delay so a backend that starts later
   can register first; this fixture runs it in place but keeps the deadline,
   which is the only observable the delay arithmetic has. */
static std::vector<uint64_t> delayedDeadlines;
static bool thread_call_enter_delayed(thread_call_t c,uint64_t when){
 delayedDeadlines.push_back(when);c->fn(c->p,nullptr);return false;}''',
 '''/* The diagnostic entry is a 5 s delayed thread call on the device. Queue it
   so a case can register a real backend first and then run the listing. */
static std::vector<uint64_t> delayedDeadlines;
static bool thread_call_enter_delayed(thread_call_t c,uint64_t when){
 delayedDeadlines.push_back(when);delayedCalls.push_back(c);return false;}
static void fireDelayed(){auto list=delayedCalls;delayedCalls.clear();
 for(auto*c:list)c->fn(c->p,nullptr);}''')
extra = extra.replace('static void thread_call_free(thread_call_t c){delete c;}',
 '''/* queued delayed calls: a freed entry must not stay reachable */
static std::vector<FixtureThreadCall*> delayedCalls;
static void thread_call_free(thread_call_t c){
 delayedCalls.erase(std::remove(delayedCalls.begin(),delayedCalls.end(),c),delayedCalls.end());
 delete c;}''')
assert 'delayedCalls.push_back' in extra and 'fireDelayed()' in extra
# IOQcomRPMhCC.h declares no window, but the provider's own types still need the
# kernel scalar names.
prelude += ('\nusing IOPhysicalAddress=uint64_t;using IOVirtualAddress=uintptr_t;'
            'using IOByteCount=uint64_t;\n')

# IOService matching, the part of IOKit this backend calls: serviceMatching
# stores the class name and copyMatchingService returns the first published,
# non-inactive instance of it, retained. The fixture's registerService is a
# no-op, so a case publishes its owner by class name - the device has exactly
# one sweet,rpmh node holding the one firmware page.
prelude = prelude.replace(
 ' static OSDictionary*serviceMatching(const char*){return new OSDictionary;}',
 ''' static std::map<std::string,IOService*>&publishedServices(){
  static std::map<std::string,IOService*> table;return table;}
 static std::string&matchingClass(){static std::string name;return name;}
 static OSDictionary*serviceMatching(const char*name){matchingClass()=name?name:"";return new OSDictionary;}
 static IOService*copyMatchingService(OSDictionary*){
  auto it=publishedServices().find(matchingClass());
  if(it==publishedServices().end()||it->second->isInactive())return nullptr;
  it->second->retain();return it->second;}''')
assert 'copyMatchingService' in prelude and 'publishedServices()' in prelude

# The display-service fixture holds the real SweetRPMh and the page fixtures,
# so its namespace is read separately instead of through the C1 one.
disp = here('test-mh2lm-display-service.py')
dn = {'__file__': str(disp), '__name__': 'rpmhcc_display', '__doc__': ''}
exec(compile(disp.read_text().split('with tempfile.TemporaryDirectory(')[0], str(disp), 'exec'), dn)
assert 'SweetRPMh' in dn['source']

arm = Path(sys.argv[1])/'iokit'/'Kernel'/'arm'
def sourceless(text):
    # The kernel's own headers are not on a host's include path; every include
    # in the extracted tree is replaced by the fixture's primitives.
    return re.sub(r'^#include.*\n', '', text, flags=re.M)

clock_header = sourceless((arm/'IOQcomClock.h').read_text())
provider = sourceless((arm/'IOQcomClock.cpp').read_text())
rpmhcc_header = sourceless((arm/'IOQcomRPMhCC.h').read_text())
# Each of these units opens with its own `super` and closes with an include
# guard, so the concatenation must not carry one unit's macro into the next.
for unit in ('clock_header', 'provider', 'rpmhcc_header'):
    globals()[unit] = globals()[unit] + '\n#undef super\n'
raw = (arm/'IOQcomRPMhCC.cpp').read_text()

# A vote clock is the one descriptor kind whose only interface is a command
# array: there is no register to load, so the file must contain neither a store
# nor a mapping nor an engine barrier, and it must not claim an operation it
# cannot perform.
assert '*(volatile' not in raw and 'volatile' not in raw
assert 'mapDeviceMemoryWithIndex' not in raw and 'getPhysicalAddress' not in raw
assert 'registerWrites' not in raw and '__asm__' not in raw
assert 'enableClock' not in raw and 'disableClock' not in raw and 'setRate' not in raw
assert raw.count('kIOQcomCapQueryRate') == 2	# the descriptor row and the info struct
assert 'kIOQcomCapEnable' not in raw and 'kIOQcomCapDisable' not in raw
# Two bounded waits, both of them IOSleep loops with a fixed try count: the
# owner lookup and the provider lookup.
assert raw.count('IOSleep(') == 2 and raw.count('copyMatchingService(') == 1
# One class lookup, one call: the owner is an independent service and this
# backend never creates one.
assert raw.count('serviceMatching(') == 1
assert 'sweet,rpmhcc-abi' in raw and 'sweet,rpmhcc-variant' in raw
assert 'sweet,rpmhcc-clock-name' in raw and 'sweet,rpmhcc-clock-class' in raw
# The one rate lives in the header's declared table. The only other mention is
# the comment that cites the vendor DEFINE_CLK_RPMH_ARC line, so the check is
# on code with the comments removed: no rate literal survives in a statement.
code = re.sub(r'/\*.*?\*/', '', raw, flags=re.S)
code = re.sub(r'//[^\n]*', '', code)
assert '19200000' not in code and '19200000ULL' in rpmhcc_header
assert code.count('kIOQcomRpmXoHz') == 1	# the table entry, and nothing re-derives it
assert rpmhcc_header.count('kIOQcomRpmClockCount=1') == 1
assert rpmhcc_header.count('APPLE_KEXT_OVERRIDE') == 7
assert 'bool pinned;' in rpmhcc_header
assert raw.count('#if defined(ARM64_BOARD_CONFIG_MH2LM)') == 1
assert raw.count('#endif /* ARM64_BOARD_CONFIG_MH2LM */') == 1
rpmhcc_source = sourceless(raw)
# A string literal may not contain a raw newline: the extracted tree is also
# what the kernel compiles, so a broken literal is a build break, not a fixture
# artifact. SweetRPMh.cpp's clock path is checked the same way.
for name in ('SweetRPMh.cpp', 'IOQcomRPMhCC.cpp'):
    for number, line in enumerate((arm/name).read_text().split('\n'), 1):
        code = line.strip()
        if code.startswith('*') or code.startswith('/*') or code.startswith('//'):
            continue
        assert len(re.findall(r'(?<!\\)"', line)) % 2 == 0, (name, number, line)
# One translation unit each in the kernel, two in this harness.
rpmhcc_source = rpmhcc_source.replace('kIOQcomLogBuf', 'kIOQcomRpmLogBuf')
rpmhcc_source = '#undef super\n' + rpmhcc_source + '\n#undef super\n'
assert 'mapDeviceMemoryWithIndex' not in rpmhcc_source

# The rail/cmd-DB fixtures and the owner lifecycle are the same ones
# test-mh2lm-rpmh-resources.py already drives the real SweetRPMh with; the
# clock entry is appended to that page rather than replacing it.
resources = here('test-mh2lm-rpmh-resources.py')
rpmh_helpers = resources.read_text().split("tests = r'''", 1)[1].split('static void arcStage(')[0]
assert 'static void arcFixtures()' in rpmh_helpers and 'static SweetRPMh*make(' in rpmh_helpers

tests = r'''
/* writes() comes from the rail fixture above; reads() is the other half. */
static unsigned reads(){unsigned n=0;for(auto&o:trace)if(!o.write)++n;return n;}
static bool logged(const std::string&n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static unsigned counted(const std::string&n){unsigned c=0;for(auto&m:messages)if(m.find(n)!=std::string::npos)++c;return c;}
static void setData(IOService*s,const char*k,const void*p,unsigned n){
 OSData*d=OSData::withBytes(p,n);assert(d);s->setProperty(k,d);d->release();
}
static void unsetData(IOService*s,const char*k){
 auto it=s->properties.find(k);
 if(it==s->properties.end())return;
 it->second->release();s->properties.erase(it);}

/* ---- the command DB page the clock walk reads ---------------------------- */
/* arcFixtures() already puts the three real rails and their ladders on the
 * page. xo.lvl goes into a second ARC header with its own entry and ladder,
 * because that is how the shipped page is laid out: one header per slave class,
 * each with its own entry array and aux base. */
/* Every page image starts from nothing: a case that omits the entry must not
 * inherit the entry of the case before it. */
static void clockFixtures(){regs.clear();arcFixtures();regs[LOC+4]=768;}
/* The RPMh service refuses to start unless the tree asks for the resource set
 * (sweetdisplayresources=1..2). The C4 sample runs on the same resource set the
 * display rails already use, so it sets the same request the rail fixture does,
 * and a start that writes nothing is still part of making the owner. */
static SweetRPMh*ownerMake(IOService*n){
 resourceMode=1;auto*s=new SweetRPMh();assert(s->start(n));assert(!writes());return s;}
static void clockEntry(uint32_t address=0x30008,unsigned bytes=8,unsigned first=0,
 bool descending=false,bool present=true,bool duplicate=false,unsigned headerSlave=3){
 clockFixtures();if(!present)return;
 uintptr_t e=DB+144+360;
 regs[DB+40]=headerSlave|(360<<16);	/* slave, entries offset */
 regs[DB+44]=416|((duplicate?2u:1u)<<16);	/* aux offset, entry count */
 uint32_t key[2]={};const char*name="xo.lvl";
 for(unsigned k=0;k<7;++k)key[k/4]|=uint32_t(uint8_t(name[k]))<<(8*(k%4));
 regs[e]=key[0];regs[e+4]=key[1];
 regs[e+16]=address;regs[e+20]=bytes;
 const unsigned levels[4]={first,0x40,0x80,0xc0};
 for(unsigned k=0;k<4;k+=2){
  unsigned lo=levels[k],hi=levels[k+1];
  if(descending&&k){lo=levels[1];hi=levels[0];}
  regs[DB+560+2*k]=lo|(hi<<16);
 }
 if(duplicate){uintptr_t d=e+24;regs[d]=key[0];regs[d+4]=key[1];
  regs[d+16]=address;regs[d+20]=bytes|(8<<16);
  for(unsigned k=0;k<4;k+=2)regs[DB+568+2*k]=levels[k]|(levels[k+1]<<16);}
}

/* ---- the node this backend is matched against --------------------------- */
static IOService*rpmhccNub(const char*name="xo.lvl",uint32_t variant=0x8150,
 uint32_t klass=3,bool haveAbi=true,unsigned abiLength=4,uint32_t abiValue=1,
 bool haveVariant=true,bool haveName=true,bool haveClass=true,
 unsigned nameLength=0,const char*nameBytes=nullptr){
 auto*n=fixtureAlloc<IOService>();
 if(haveAbi)setData(n,"sweet,rpmhcc-abi",&abiValue,abiLength);
 if(haveVariant)setData(n,"sweet,rpmhcc-variant",&variant,4);
 if(haveName){
  if(nameBytes)setData(n,"sweet,rpmhcc-clock-name",nameBytes,nameLength);
  else setData(n,"sweet,rpmhcc-clock-name",name,unsigned(strlen(name)+1));
 }
 if(haveClass)setData(n,"sweet,rpmhcc-clock-class",&klass,4);
 return n;
}
static IOQcomRPMhCC*rpmhcc(){return fixtureAlloc<IOQcomRPMhCC>();}
/* The owner is published under the class name copyMatchingService asks for. */
static void publishOwner(SweetRPMh*s){IOService::publishedServices()["SweetRPMh"]=s;}
static void unpublishOwner(){IOService::publishedServices().erase("SweetRPMh");}

/* ---- the C1 provider ---------------------------------------------------- */
static IOService*clockNub(bool diag=false){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);
 if(diag){uint32_t one=1;setData(n,"sweet,clock-diag",&one,4);}
 return n;
}
static IOQcomClockProvider*startProvider(IOService*n){
 auto*p=fixtureAlloc<IOQcomClockProvider>();assert(p->start(n));return p;
}

/* A refusal is one row with its own verdict, one lifetime, and no side effect:
 * no declaration, no descriptor, no store. */
static void refused(IOService*n,const std::string&result,const std::string&detail){
 messages.clear();
 auto*b=rpmhcc();
 assert(!b->start(n));
 assert(logged("planID=C4 resource=rpmh phase=register result="+result+" detail="+detail));
 assert(!logged("phase=access")&&!logged("phase=clock")&&!logged("phase=decode"));
 assert(!logged("result=failed"));
 assert(writes()==0&&reads()==0);
 b->release();
 unsetData(n,"sweet,rpmhcc-abi");unsetData(n,"sweet,rpmhcc-variant");
 unsetData(n,"sweet,rpmhcc-clock-name");unsetData(n,"sweet,rpmhcc-clock-class");
 n->release();
}

int main(){
 const std::string badArgument=std::to_string(kIOReturnBadArgument);
 const std::string unsupported=std::to_string(kIOReturnUnsupported);
 const std::string notReady=std::to_string(kIOReturnNotReady);
 const std::string notFound=std::to_string(kIOReturnNotFound);

 /* --- identity and name, before anything is looked up ------------------- */
 refused(rpmhccNub("xo.lvl",0x8150,3,false),badArgument,"missing-rpmhcc-abi");
 refused(rpmhccNub("xo.lvl",0x8150,3,true,3),badArgument,"missing-rpmhcc-abi");
 refused(rpmhccNub("xo.lvl",0x8150,3,true,4,2),badArgument,"missing-rpmhcc-abi");
 refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,false),badArgument,"missing-variant");
 /* A different variant is a different tree, not a supported one. */
 refused(rpmhccNub("xo.lvl",0x8151),unsupported,
  "variant-mismatch observed=0x8151 required=0x8150");
 refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,false),badArgument,"missing-clock-name");
 /* One byte is a truncated name, not a short one. */
 {const char empty[1]={0};refused(rpmhccNub("",0x8150,3,true,4,1,true,true,true,1,empty),
   badArgument,"missing-clock-name");}
 /* Nine bytes cannot be a command-DB key: the key is exactly eight. */
 refused(rpmhccNub("ox.lvl_xo.",0x8150,3,true,4,1,true,true,true,10),badArgument,"missing-clock-name");
 /* Eight bytes with no terminator, and a terminating NUL in the middle: both
  * would be matched on something other than the name they spell. */
 {const char bytes[8]={'x','o','.','l','v','l','x','x'};
  refused(rpmhccNub("",0x8150,3,true,4,1,true,true,true,8,bytes),badArgument,
   "clock-name-unterminated length=8");}
 {const char bytes[6]={'x','o',0,'v','l',0};
  refused(rpmhccNub("",0x8150,3,true,4,1,true,true,true,6,bytes),badArgument,
   "clock-name-embedded length=6");}
 refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,true,false),badArgument,"missing-clock-class");
 /* The slave class is a command address' top byte. */
 refused(rpmhccNub("xo.lvl",0x8150,0x100),badArgument,"class-malformed observed=0x100");

 /* A well-formed name this image's table does not know is refused before the
  * DB is walked, so an unimplemented resource never becomes an assumed one. */
 {messages.clear();auto*n=rpmhccNub("xo.lvlxy");auto*b=rpmhcc();
  assert(!b->start(n));
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvlxy phase=register result="+unsupported+
   " detail=unknown-resource"));
  assert(!logged("phase=access")&&writes()==0&&reads()==0);
  /* A class the node claims but the vendor table does not: refused on the
   * disagreement itself, before the owner or the DB is involved. */
  auto*c=rpmhccNub("xo.lvl",0x8150,4);messages.clear();
  auto*d=rpmhcc();assert(!d->start(c));
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=register result="+unsupported+
   " detail=class-mismatch observed=4 declared=3"));
  assert(!logged("channel-absent")&&writes()==0&&reads()==0);
  b->release();d->release();n->release();c->release();
  assert(!live&&!liveMaps);}

 /* --- no owner published: a bounded wait, then an attributable refusal --- */
 {messages.clear();auto*n=rpmhccNub();auto*b=rpmhcc();
  uint64_t before=fakeTicks;
  assert(!b->start(n));
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=register result="+
   notReady+" detail=channel-absent"));
  /* The wait is bounded and was actually spent: 200 x 5 ms, no unbounded spin. */
  assert(fakeTicks-before==200ull*5ull*1000ull);
  assert(!logged("phase=access")&&writes()==0&&reads()==0);
  /* A service of another class under that name is not this owner either. */
  auto*stranger=fixtureAlloc<IOService>();
  publishOwner(nullptr);IOService::publishedServices()["SweetRPMh"]=stranger;
  messages.clear();uint64_t second=fakeTicks;
  assert(!b->start(n));
  /* A published match of another class is an anomaly, not an early boot: it is
   * refused on the first inspection rather than waiting out the whole budget,
   * and the loop is still bounded by its try count. */
  assert(logged("detail=channel-absent")&&fakeTicks==second);
  unpublishOwner();stranger->release();
  b->release();n->release();assert(!live&&!liveMaps);}

 /* --- the real owner, on a page that carries the entry ------------------ */
 clockEntry();
 auto*ownerNub=nub();auto*owner=ownerMake(ownerNub);publishOwner(owner);

 /* The owner and the page are fine but no provider has started yet: the DB
  * verdict is reached and only then does the wait for the entry fail. */
 {messages.clear();auto*n=rpmhccNub();auto*b=rpmhcc();
  assert(!b->start(n));
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=access result=0 slave=3 "
   "address=0x30008 levels=4 offset=0 on=0x3 off=0 declared-hz=19200000 "
   "rate-source=declared readback=none"));
  assert(logged("planID=C4 resource=rpmh phase=register result="+notReady+
   " detail=provider-absent"));
  assert(!logged("phase=clock")&&!logged("phase=decode"));
  /* Nothing was voted, nothing was written, and the page was only read. */
  assert(writes()==0);
  b->release();n->release();}

 /* --- the happy path --------------------------------------------------- */
 auto*pn=clockNub(true);
 messages.clear();
 auto*provider=startProvider(pn);
 auto*node=rpmhccNub();
 auto*backend=rpmhcc();
 assert(backend->start(node));
 /* Two rows and one aggregate: what was agreed, what the entry looks like to a
  * consumer, and what the registration cost. */
 assert(logged("planID=C4 resource=rpmh phase=access result=0 channel=sweet-rpmh tcs=0 map=0 writes=0"));
 assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=access result=0 slave=3 "
  "address=0x30008 levels=4 offset=0 on=0x3 off=0 declared-hz=19200000 "
  "rate-source=declared readback=none"));
 assert(logged("planID=C4 resource=cc3:0x1 consumer=rpmh phase=clock kind=3 halt=0 caps=0x2 "
  "parents=0 domain=0 access=0 pinned=1"));
 assert(logged("planID=C4 resource=rpmh phase=register result=0 controller=cc3:0x0 clocks=1 writes=0"));
 assert(!logged("result=failed"));
 /* This translation unit has no writable path: not during the DB walk, not
  * during registration. */
 assert(writes()==0);

 /* Descriptor: a vote with no halt bit and a declared rate, and nothing else. */
 IOQcomClockInfo info;
 assert(backend->copyClockInfo(1,&info)==kIOReturnSuccess);
 assert(info.controller==kIOQcomCCRPMh&&info.localID==1);
 assert(info.kind==kIOQcomClockVote&&info.halt==kIOQcomHaltNone);
 assert(info.capabilities==kIOQcomCapQueryRate);
 assert(info.possibleCount==0&&info.accessDeps==0&&info.domain==0);
 for(unsigned i=0;i<kIOQcomCornerCount;++i)assert(info.cornerMaxHz[i]==0);
 assert(info.pinned&&!info.inheritedOn);
 /* Nothing else is a clock of this controller. */
 IOQcomClockInfo other;
 memset(&other,0x5a,sizeof other);IOQcomClockInfo scratch=other;
 assert(backend->copyClockInfo(2,&other)==kIOReturnNotFound);
 assert(!memcmp(&other,&scratch,sizeof other));	/* a refusal writes nothing */
 assert(backend->copyClockInfo(0,&other)==kIOReturnNotFound);
 assert(backend->copyClockInfo(1,nullptr)==kIOReturnBadArgument);

 /* State: the vendor table's declared rate, with no register able to disagree
  * and therefore no readback column. */
 messages.clear();
 IOQcomClockState state;
 memset(&state,0x5a,sizeof state);
 assert(backend->copyClockState(1,&state)==kIOReturnSuccess);
 assert(state.rateKnown&&state.configuredHz==19200000ull);
 assert(state.raw[0]==0&&state.raw[1]==0);
 assert(!state.enableBit&&!state.clockOffBit&&!state.haltTrusted&&!state.rootOff);
 assert(!state.updatePending&&state.divX2==0);
 assert(state.selected.source==0&&state.selected.controller==0&&state.selected.localID==0);
 assert(logged("planID=C4 resource=cc3:0x1 phase=decode result=0 detail=vote-declared "
  "clock=xo.lvl slave=3 address=0x30008 levels=4 offset=0 on=0x3 off=0 hz=19200000 "
  "rate-source=declared readback=none"));
 IOQcomClockState ostate;
 memset(&ostate,0x5a,sizeof ostate);IOQcomClockState ostateCopy=ostate;
 assert(backend->copyClockState(2,&ostate)==kIOReturnNotFound);
 assert(!memcmp(&ostate,&ostateCopy,sizeof ostate));
 /* The name is the command-DB key, not the node's spelling of it. */
 {char name[32];memset(name,0,sizeof name);
  assert(backend->copyClockName(1,name,sizeof name)&&!strcmp(name,"xo.lvl"));
  memset(name,0,sizeof name);
  assert(!backend->copyClockName(2,name,sizeof name)&&!*name);}

 /* The vote's own limits: the provider's admission walk accepts the pair, but
  * this controller offers no transition, so enabling it is a refusal that
  * leaves the hardware alone rather than a silent success. */
 {auto*cns=fixtureAlloc<IOService>();cns->setName("rpmh-c4-consumer");
  const char*key="xo.lvl";
  std::vector<unsigned char> nb;for(const char*pch=key;*pch;++pch)nb.push_back((unsigned char)*pch);
  nb.push_back(0);
  const uint32_t pair[2]={kIOQcomCCRPMh,1u};
  std::vector<unsigned char> pb;
  for(unsigned k=0;k<2;++k)for(unsigned i=0;i<4;++i)pb.push_back((unsigned char)(pair[k]>>(8*i)));
  setData(cns,"sweet,clock-names",nb.data(),(unsigned)nb.size());
  setData(cns,"sweet,clocks",pb.data(),(unsigned)pb.size());
  IOQcomClockHandle*h=nullptr;
  assert(provider->acquireClock(cns,key,&h)==kIOReturnSuccess&&h);
  IOQcomClockInfo held;
  assert(h->copyInfo(&held)==kIOReturnSuccess&&held.kind==kIOQcomClockVote);
  assert(h->enable()==kIOReturnUnsupported);
  /* Enabling is unsupported (a vote has no register to set) and disabling is
   * not permitted on a handle that never enabled the clock. */
  assert(h->disable()==kIOReturnNotPermitted);
  assert(writes()==0);
  h->release();cns->release();}

 /* Re-entry is refused rather than repeated: one controller, one lifetime. */
 messages.clear();
 assert(!backend->start(node));
 assert(logged("planID=C4 resource=rpmh phase=register result="+std::to_string(kIOReturnBusy)+
  " detail=already-started"));
 assert(provider->registeredControllers()==1&&provider->registeredWrites()==0);

 /* --- the opt-in listing ----------------------------------------------- */
 messages.clear();
 fireDelayed();
 assert(logged("planID=C1 resource=cc3:0x1 consumer=xo.lvl "));	/* the name is the DB key */
 /* The listing's enable column is this backend's refusal, and the run itself
  * added no writer: the whole card is read-only. */
 assert(logged("phase=diag result=0 info=0 state=0 deps=0 depReason=ready enable="+unsupported+
  " caps=0x2 parents=0 domain=0"));
 assert(logged("detail=capability-absent"));
 assert(logged("phase=diag-done result=0 detail=zero-writes writes=0 controllers=2 probes=5"));
 assert(!logged("result=failed")&&writes()==0);

 /* --- the DB verdicts -------------------------------------------------- */
 /* Each case is a fresh owner over a different page image: the entry is what
  * decides, never a default address. The card's own provider entry is
  * withdrawn first, because the owner it retained holds the maps the next
  * lifetime needs freed, and because re-entry was already faced above. */
 messages.clear();
 backend->stop(node);
 /* The stop row counts what was let go: the page, the provider node and the
  * one retained owner reference, so nothing of this card outlives its stop. */
 assert(logged("planID=C4 resource=rpmh phase=stop result=0 released=1 withdrawn=1"));
 assert(provider->registeredWrites()==0);
 backend->release();
 backend=nullptr;
 auto dropOwner=[&](){destroy(owner,ownerNub);ownerNub->release();unpublishOwner();reboot();};
 auto dbCase=[&](const char*expect,const std::string&detail,unsigned sample){
  dropOwner();
  /* One page per disagreement in the pair (address, ladder): no entry, an
   * address of another class, and two candidate entries. The header-class gate
   * is not sampled here: it refuses the whole page, rails included, so it
   * belongs to the C3 owner that already proves it. */
  clockEntry(sample==3?0x40008u:0x30008u,8,0,false,sample!=4,sample==5);
  ownerNub=nub();owner=ownerMake(ownerNub);publishOwner(owner);
  messages.clear();
  auto*n=rpmhccNub();auto*b=rpmhcc();
  assert(!b->start(n));
  assert(logged(std::string("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=register result=")
   +expect+" detail="+detail));
  assert(!logged("phase=clock")&&writes()==0);
  b->release();n->release();
 };
 dbCase(notFound.c_str(),"resource-absent",4);		/* the page has no such entry */
 dbCase(unsupported.c_str(),"resource-absent",3);	/* address names another class */
 dbCase(notReady.c_str(),"resource-absent",5);		/* two entries, no single answer */
 dropOwner();
 clockEntry(0x30008,8,0x10);		/* a ladder that does not start at zero */
 ownerNub=nub();owner=ownerMake(ownerNub);publishOwner(owner);
 {messages.clear();auto*n=rpmhccNub();auto*b=rpmhcc();
  assert(!b->start(n));
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=register result="+
   badArgument+" detail=resource-absent"));
  assert(!logged("phase=clock")&&writes()==0);
  b->release();n->release();}
 dropOwner();
 clockEntry(0x30008,2);		/* two bytes cannot hold the two levels a vote needs */
 ownerNub=nub();owner=ownerMake(ownerNub);publishOwner(owner);
 {messages.clear();auto*n=rpmhccNub();auto*b=rpmhcc();
  assert(!b->start(n));
  assert(logged("phase=register result="+badArgument+" detail=resource-absent"));
  assert(writes()==0);
  b->release();n->release();}

 /* --- teardown --------------------------------------------------------- */
 assert(provider->registeredWrites()==0);
 provider->stop(pn);provider->release();
 dropOwner();
 node->release();pn->release();
 assert(!live&&!liveMaps);
 printf("PASS: actual C4-01 RPMhCC backend; identity/name/class refusals before any lookup, "
        "a bounded owner wait, one declared rate with rate-source=declared and no readback, "
        "the three-way agreement's own rows for every DB disagreement, one extra controller "
        "and probe in the opt-in listing, and zero stores by construction\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-rpmhcc-') as temp:
    cpp = Path(temp)/'test.cpp'
    cpp.write_text(prelude + extra + dn['DSI_MEMORY_FIXTURE'] + dn['pool_fixture'] +
                   dn['header'] + dn['source'] + clock_header + provider +
                   rpmhcc_header + rpmhcc_source + rpmh_helpers + tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-rpmhcc-kept.cpp').write_text(cpp.read_text())
    binary = Path(temp)/'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    completed = subprocess.run([str(binary)], capture_output=True, text=True, env=env)
    sys.stderr.write(completed.stderr)
    sys.stdout.write(completed.stdout)
    if completed.returncode:
        sys.exit(completed.returncode)