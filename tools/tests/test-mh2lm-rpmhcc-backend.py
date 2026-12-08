#!/usr/bin/env python3
"""Actual C4-03 RPMhCC backend, driven against the real SweetRPMh owner and a
command DB built the way the device's page is laid out.
Usage: test-mh2lm-rpmhcc-backend.py EXTRACTED_XNU

What this proves, and why it is the whole card:
 * the node's identity is refused before any resource is looked at, so a wrong
   variant or a malformed name cannot reach the DB walk;
 * the three-way agreement (vendor table, node class, command DB) refuses each
   disagreement on its own row instead of substituting a default;
 * one declared rate is answered with rate-source=declared and no readback, and
   this translation unit still takes no store, no mapping and no TCS of its own;
 * one enable request becomes one ACTIVE vote through the shared channel, and it
   is complete only when the channel reports its own command complete: a
   mismatched echo, a deadline that passes, and an answer without a completion
   each end in their own refusal with applied left alone;
 * one disable request retires exactly that vote by submitting one more command
   carrying the descriptor's declared off rung, and nothing else: a withdrawal
   with no held vote is refused before the channel is touched, a withdrawal the
   channel does not confirm leaves the vote recorded as held, and the write sum
   this file reports stays zero throughout;
 * the provider sees exactly one more controller and one more probe, the opt-in
   listing shows the vote it cast, and the registered write sum stays zero.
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
# C5-03 moved this registry into the shared prelude, because the clock provider
# reads it too; this fixture keeps its own view but no longer builds a second
# copy - a replace() that stopped matching would leave two implementations and
# only one of them exercised.
assert 'copyMatchingService' in prelude and 'publishedServices()' in prelude
assert 'static OSDictionary*serviceMatching(const char*name){' in prelude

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
# C4-02 turned the descriptor's Enable claim into one real method and C4-03 does
# the same for retiring that vote: one method each, and neither grows a lever
# this backend does not have. setRate and reset stay absent.
assert raw.count('enableClock') == 1 and raw.count('disableClock') == 1
assert 'setRate' not in raw and 'resetClock' not in raw
# One mask, and every row comes out of it. The C4-03 ring found the registration
# row still printing C4-02's pair while the handle answered with three bits, so
# the invariant is no longer "each bit appears N times" but "the bits appear
# once, in one expression, and every row that reports them evaluates it". C4-04
# publishes a second clock row and adds no capability bit: the alias is a
# structural fact, not an operation, so the count grows by that one row and the
# bit counts below do not move.
assert raw.count('kIOQcomRPMhCapabilities') == 4	# one definition, three readers
assert raw.count('kIOQcomCapQueryRate') == 1
assert raw.count('kIOQcomCapEnable') == 1
assert raw.count('kIOQcomCapDisable') == 1
assert raw.count('caps=%#x') == 2	# the two published clock rows, one per name
assert 'capabilities=kIOQcomRPMhCapabilities' in raw
# The withdrawal is the channel's own retire command, not a second mechanism: one
# submission through the owner's public entry, and the refusal that names a
# caller with nothing to give back.
assert raw.count('requestClockWithdrawal(') == 1
assert raw.count('no-held-vote') == 1 and 'kind=withdraw' in raw
# C4-05 answers a repeated request without sending anything, and it does it in
# both directions off the one field the channel fills in - a cached reply still
# runs the encoding check and still names the command that supplied its state,
# so neither branch may quietly become a second submit path. The withdrawal's
# branch cannot be executed on any boot today: the completion that confirms the
# off rung is the completion that clears the record a hit would be answered
# from, so its words are pinned here as source text, the same way the header's
# access control is, and the row it would print says "no retire command sent"
# rather than borrowing the vote's sentence.
assert raw.count('if (status.cached)') == 2
assert 'verdict=cache-hit; confirmed state reused, no command sent' in raw
assert 'verdict=cache-hit; confirmed state reused, no retire command sent' in raw
assert raw.count('verdict=cache-hit; confirmed state reused, no command sent') == 1
assert raw.count('verdict=cache-hit; confirmed state reused, no retire command sent') == 1
# Four bounded waits, each an IOSleep loop with a fixed try count: the owner
# lookup, the provider lookup, and the one vote or withdrawal this controller
# may be waiting on.
assert raw.count('IOSleep(') == 4 and raw.count('copyMatchingService(') == 1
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
assert code.count('kIOQcomRpmXoHz') == 2	# one table entry per vendor name, nothing re-derives it
assert rpmhcc_header.count('kIOQcomRpmClockCount=2') == 1
# Ten of these are C4-01..C4-06; 11-12 are C8-01's software-only setSleepDemand()
# and copySleepState(); 13-14 are C8-02's setWakeDemand() and copyWakeState();
# 15-20 are C8-04's IOKit Power Plane methods (copyPmState, requestPmTransition,
# setPowerState, powerStateWillChangeTo, powerStateDidChangeTo, willTerminate).
assert rpmhcc_header.count('APPLE_KEXT_OVERRIDE') == 20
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
 * (sweetdisplayresources=1..2), and only mode 2 owns the trigger and the
 * completion line. C4-02's vote needs both, so this fixture starts the owner in
 * the same mode the rail fixtures drive it in; a start that writes nothing is
 * still part of making the owner. */
static SweetRPMh*ownerMake(IOService*n){
 resourceMode=2;auto*s=new SweetRPMh();assert(s->start(n));assert(!writes());return s;}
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
 unsigned nameLength=0,const char*nameBytes=nullptr,
 bool haveAlias=true,const char*aliasName="xo.lvl.ao",unsigned aliasLength=0,
 const char*aliasBytes=nullptr){
 auto*n=fixtureAlloc<IOService>();
 if(haveAbi)setData(n,"sweet,rpmhcc-abi",&abiValue,abiLength);
 if(haveVariant)setData(n,"sweet,rpmhcc-variant",&variant,4);
 if(haveName){
  if(nameBytes)setData(n,"sweet,rpmhcc-clock-name",nameBytes,nameLength);
  else setData(n,"sweet,rpmhcc-clock-name",name,unsigned(strlen(name)+1));
 }
 if(haveClass)setData(n,"sweet,rpmhcc-clock-class",&klass,4);
 if(haveAlias){
  if(aliasBytes)setData(n,"sweet,rpmhcc-alias-name",aliasBytes,aliasLength);
  else setData(n,"sweet,rpmhcc-alias-name",aliasName,unsigned(strlen(aliasName)+1));
 }
 return n;
}
static IOQcomRPMhCC*rpmhcc(){return fixtureAlloc<IOQcomRPMhCC>();}
/* One consumer property pair: the name it asks for and the (controller, id) it
 * expects, which is how the provider binds a clock a consumer declares. */
static IOService*clockConsumer(const char*who,const char*key,uint32_t local){
 auto*c=fixtureAlloc<IOService>();c->setName(who);
 std::vector<unsigned char> nb;for(const char*pch=key;*pch;++pch)nb.push_back((unsigned char)*pch);
 nb.push_back(0);
 const uint32_t pair[2]={kIOQcomCCRPMh,local};
 std::vector<unsigned char> pb;
 for(unsigned k=0;k<2;++k)for(unsigned i=0;i<4;++i)pb.push_back((unsigned char)(pair[k]>>(8*i)));
 setData(c,"sweet,clock-names",nb.data(),(unsigned)nb.size());
 setData(c,"sweet,clocks",pb.data(),(unsigned)pb.size());
 return c;}
/* The command array is the only place a vote leaves this file, so counting its
 * own words is how a case tells an encode that happened from one that did not. */
static unsigned addressWords(uint32_t value){unsigned n=0;
 for(auto&o:trace)if(o.write&&o.addr>=TCS&&o.addr<TCS+2*0x2a0&&
  (o.addr-TCS)%0x2a0==0x34&&o.value==value)++n;return n;}
/* ---- C4-02: the machine inside the vote's wait -------------------------- */
/* IOSleep is where a boot lets the timer run, so the fixture runs it too: one
 * tick writes the payload and triggers, the next delivers the completion.
 * sleepTicksLeft bounds that when a case needs a wait that ends with nothing
 * answering; sleepCorrupt rewrites the address the channel will echo back, so
 * the independent comparison can be seen to bite; sleepBadAck latches the line
 * without a completion, which is what an unverifiable ACK looks like. */
static SweetRPMh *sleepOwner=nullptr;
static uint64_t sleepFlight=0;
static int sleepTicksLeft=-1,sleepLatched=0,sleepCorrupt=0,sleepBadAck=0;
static void sleepStep(){
 SweetRPMh*s=sleepOwner;if(!s)return;
 /* One flight, one latch: a listing walks more than one command through the
  * same page, and this machine has to answer each of them. The command's own
  * token is the identity that changes, so it is what re-arms the latch. */
 const uint64_t stage=(s->fArcRequest&&s->fARC)?uint64_t(s->fARC->fStage):0;
 const uint64_t flight=s->fFlightGeneration?((s->fFlightGeneration<<8)|stage):s->fClients[s->fClientIndex].clockStatus.token;
 if(flight!=sleepFlight){sleepFlight=flight;sleepLatched=0;}
 if(sleepTicksLeft==0)return;
 if(sleepTicksLeft>0)--sleepTicksLeft;
 if(!sleepLatched&&s->fExecuting){
  sleepLatched=1;
  if(sleepCorrupt)s->fClockAddress=0x30048;
  uint32_t b=s->fTCSIndex*0x2a0;regs[TCS+4]|=1u<<s->fTCSIndex;
  regs[TCS+b+0x18]=1;
  /* The array took the word and answered on its own line, but its command
   * status is issued-only: the trigger is visible and the completion is not,
   * which is the shape the channel has to refuse rather than round up. */
  for(unsigned c=0;c<s->fCommandCount;++c)
   regs[TCS+b+0x3c+c*0x14]=sleepBadAck?(1<<8):((1<<8)|(1<<16));
  tick(s,0);return;
 }
 tick(s,0);
}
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
 unsetData(n,"sweet,rpmhcc-alias-name");
 n->release();
}

int main(){
 const std::string badArgument=std::to_string(kIOReturnBadArgument);
 const std::string unsupported=std::to_string(kIOReturnUnsupported);
 const std::string notReady=std::to_string(kIOReturnNotReady);
 const std::string notFound=std::to_string(kIOReturnNotFound);
 const std::string busy=std::to_string(kIOReturnBusy);
 const std::string timeout=std::to_string(kIOReturnTimeout);
 const std::string ioError=std::to_string(kIOReturnIOError);
 const std::string notPermitted=std::to_string(kIOReturnNotPermitted);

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
 /* Twelve bytes is longer than any name this backend publishes over an ARC
  * resource, so the shape is refused before the table is consulted: a name it
  * cannot hold cannot be looked up. Nine characters is legal - the C4-04 alias
  * is exactly that long - so the bound is the buffer, not the DB key, which is
  * eight and is now carried separately as dbName. */
 {const char bytes[12]={'a','a','a','a','a','a','a','a','a','a','a',0};
  refused(rpmhccNub("",0x8150,3,true,4,1,true,true,true,12,bytes),
   badArgument,"missing-clock-name");}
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

 /* --- C4-04: the second name gets the same treatment --------------------- */
 /* A pair with one half missing is a refusal, not a single-resource boot that
  * looks aggregated: the tree would publish one name and claim a pair. */
 refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,true,true,0,nullptr,false),
  badArgument,"missing-alias-name");
 {const char bytes[12]={'a','a','a','a','a','a','a','a','a','a','a',0};
  refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,true,true,0,nullptr,true,"",12,bytes),
   badArgument,"missing-alias-name");}
 {const char bytes[10]={'x','o','.','l','v','l','.','a','o','x'};
  refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,true,true,0,nullptr,true,"",10,bytes),
   badArgument,"alias-name-unterminated length=10");}
 {const char bytes[6]={'x','o',0,'v','l',0};
  refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,true,true,0,nullptr,true,"",6,bytes),
   badArgument,"alias-name-embedded length=6");}
 /* Two names that spell the same clock are one name, and publishing both would
  * let one string be counted twice as its own peer. */
 refused(rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,true,true,0,nullptr,true,"xo.lvl"),
  badArgument,"alias-equals-primary clock=xo.lvl");
 /* A well-formed name this image's table does not know is refused before the
  * channel is asked for anything at all. */
 {messages.clear();auto*n=rpmhccNub("xo.lvl",0x8150,3,true,4,1,true,true,true,0,nullptr,
   true,"xo.lvl.xx");auto*b=rpmhcc();
  assert(!b->start(n));
  assert(logged("planID=C4 resource=cc3:0x2 clock=xo.lvl.xx phase=register result="+unsupported+
   " detail=alias-unknown"));
  assert(!logged("phase=access")&&!logged("phase=pair")&&writes()==0&&reads()==0);
  b->release();
  unsetData(n,"sweet,rpmhcc-abi");unsetData(n,"sweet,rpmhcc-variant");
  unsetData(n,"sweet,rpmhcc-clock-name");unsetData(n,"sweet,rpmhcc-clock-class");
  unsetData(n,"sweet,rpmhcc-alias-name");
  n->release();}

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
 /* Both names, one agreement: the DB was asked once, the primary's rows are
  * exactly what they were before this card, and every new row is additive. That
  * is what lets the auditor isolate the two personas by row set alone. */
 assert(logged("planID=C4 resource=rpmh phase=access result=0 channel=sweet-rpmh tcs=0 map=0 writes=0"));
 assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=access result=0 slave=3 "
  "address=0x30008 levels=4 offset=0 on=0x3 off=0 declared-hz=19200000 "
  "rate-source=declared readback=none"));
 assert(logged("planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=access result=0 role=alias "
  "alias-of=cc3:0x1 slave=3 address=0x30008 levels=4 offset=0 on=0x3 off=0 "
  "declared-hz=19200000 rate-source=declared readback=none"));
 /* The pair row is the only place the sleep difference is stated: both masks
  * name their bits, and the difference is the one word at the end. This backend
  * has no sleep state to command, so the difference is declared rather than
  * pretended - and the row fits the console budget without repeating the
  * subtraction the two masks already spell out. */
 assert(logged("planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=pair result=0 primary=cc3:0x1 "
  "address=0x30008 voted=active primary-states=active,wake-only,sleep "
  "alias-states=active,wake-only "
  "detail=sleep-difference-declared-not-voted"));
 assert(logged("planID=C4 resource=cc3:0x1 consumer=rpmh phase=clock kind=3 halt=0 caps=0x302 "
  "parents=0 domain=0 access=0 pinned=1"));
 assert(logged("planID=C4 resource=cc3:0x2 consumer=rpmh phase=clock kind=3 halt=0 caps=0x302 "
  "parents=0 domain=0 access=0 pinned=1 alias-of=cc3:0x1"));
 assert(logged("planID=C4 resource=rpmh phase=register result=0 controller=cc3:0x0 clocks=2 writes=0"));
 assert(!logged("result=failed"));
 /* This translation unit has no writable path: not during the DB walk, not
  * during registration. */
 assert(writes()==0);

 /* Descriptor: a vote with no halt bit, a declared rate, and the two commands
  * this backend can actually place on the wire - cast one, give it back. */
 IOQcomClockInfo info;
 assert(backend->copyClockInfo(1,&info)==kIOReturnSuccess);
 assert(info.controller==kIOQcomCCRPMh&&info.localID==1);
 assert(info.kind==kIOQcomClockVote&&info.halt==kIOQcomHaltNone);
 assert(info.capabilities==(kIOQcomCapQueryRate|kIOQcomCapEnable|kIOQcomCapDisable));
 assert(info.possibleCount==0&&info.accessDeps==0&&info.domain==0);
 for(unsigned i=0;i<kIOQcomCornerCount;++i)assert(info.cornerMaxHz[i]==0);
 assert(info.pinned&&!info.inheritedOn);
 /* The pairing is a fact of the resource, so each name names the other and
  * neither claims a partner it does not have. */
 assert(info.sharedWith==2);
 /* The alias is a clock in its own right with the same capabilities - the
  * difference between the two names is a state mask no capability bit describes
  * - and the same conversion, which is why both addresses agree. */
 IOQcomClockInfo aliasInfo;
 assert(backend->copyClockInfo(2,&aliasInfo)==kIOReturnSuccess);
 assert(aliasInfo.controller==kIOQcomCCRPMh&&aliasInfo.localID==2);
 assert(aliasInfo.kind==kIOQcomClockVote&&aliasInfo.halt==kIOQcomHaltNone);
 assert(aliasInfo.capabilities==info.capabilities);
 assert(aliasInfo.possibleCount==0&&aliasInfo.accessDeps==0&&aliasInfo.domain==0);
 assert(aliasInfo.pinned&&!aliasInfo.inheritedOn);
 assert(aliasInfo.sharedWith==1);
 /* Nothing else is a clock of this controller. */
 IOQcomClockInfo other;
 memset(&other,0x5a,sizeof other);IOQcomClockInfo scratch=other;
 assert(backend->copyClockInfo(3,&other)==kIOReturnNotFound);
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
 /* The alias answers the same question with the same rate: one resource, one
  * declared rate, two spellings of it. */
 IOQcomClockState aliasState;
 memset(&aliasState,0x5a,sizeof aliasState);
 assert(backend->copyClockState(2,&aliasState)==kIOReturnSuccess);
 assert(aliasState.rateKnown&&aliasState.configuredHz==19200000ull);
 assert(aliasState.raw[0]==0&&aliasState.raw[1]==0);
 assert(!aliasState.enableBit&&!aliasState.haltTrusted&&!aliasState.rootOff);
 assert(logged("planID=C4 resource=cc3:0x2 phase=decode result=0 detail=vote-declared "
  "clock=xo.lvl.ao slave=3 address=0x30008 levels=4 offset=0 on=0x3 off=0 hz=19200000 "
  "rate-source=declared readback=none"));
 IOQcomClockState ostate;
 memset(&ostate,0x5a,sizeof ostate);IOQcomClockState ostateCopy=ostate;
 assert(backend->copyClockState(3,&ostate)==kIOReturnNotFound);
 assert(!memcmp(&ostate,&ostateCopy,sizeof ostate));
 /* The name is the vendor's name for the resource, not the node's spelling of
  * it, and each id answers with its own. */
 {char name[32];memset(name,0,sizeof name);
  assert(backend->copyClockName(1,name,sizeof name)&&!strcmp(name,"xo.lvl"));
  memset(name,0,sizeof name);
  assert(backend->copyClockName(2,name,sizeof name)&&!strcmp(name,"xo.lvl.ao"));
  memset(name,0,sizeof name);
  assert(!backend->copyClockName(3,name,sizeof name)&&!*name);}

 /* --- C4-04: two names, one resource ----------------------------------- */
 /* The card is not "two clocks"; it is "two names for one conversion, and the
  * one that is withdrawn last owns the command". Both handles come from the
  * provider, so neither the counting nor the casting is exercised behind its
  * back - and the whole dance starts from a resource that is holding nothing,
  * which is why the first row below is a first-holder and not an inheritance. */
 {auto*ca=clockConsumer("rpmh-c4-pair-a","xo.lvl",1);
  auto*cb=clockConsumer("rpmh-c4-pair-b","xo.lvl.ao",2);
  IOQcomClockHandle*ha=nullptr;IOQcomClockHandle*hb=nullptr;
  assert(provider->acquireClock(ca,"xo.lvl",&ha)==kIOReturnSuccess&&ha);
  assert(provider->acquireClock(cb,"xo.lvl.ao",&hb)==kIOReturnSuccess&&hb);
  /* Each id is told who it shares with, and both answers agree: an alias that
   * pointed somewhere else would be a second resource wearing the first one's
   * address. */
  IOQcomClockInfo ia,ib;
  assert(ha->copyInfo(&ia)==kIOReturnSuccess&&hb->copyInfo(&ib)==kIOReturnSuccess);
  assert(ia.sharedWith==2&&ib.sharedWith==1);

  /* A asks first: one ACTIVE command, and the row names the vote rather than
   * claiming the resource was already up. */
  waitHook=sleepStep;sleepOwner=owner;sleepBadAck=0;
  messages.clear();sleepLatched=0;sleepTicksLeft=-1;sleepCorrupt=0;
  const unsigned beforeA=addressWords(0x30008), beforeWrites=writes();
  assert(ha->enable()==kIOReturnSuccess);
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=aggregate result=0 "
   "action=enable address=0x30008 holders=1 alias-held=1 cast=vote detail=first-holder"));
  assert(logged("phase=attach result=0 client="));	/* the vote attaches once */
  assert(logged("; one channel consumer for this backend"));
  assert(logged("phase=submit result=0 token=")&&logged("phase=ack result=0 token="));
  assert(!logged("withdrawn=1"));	/* an enable, not a retirement */

  /* B asks while A still stands: the demand is counted and **nothing** is put
   * on the wire. The absence of a submit is the claim; a shared enable that
   * re-voted would be two last-write-wins votes over one resource, which is the
   * exact failure this card exists to rule out. */
  messages.clear();sleepLatched=0;
  const unsigned afterA=writes();
  assert(hb->enable()==kIOReturnSuccess);
  assert(logged("planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=aggregate result=0 "
   "action=enable address=0x30008 holders=2 alias-held=1 cast=none "
   "detail=shares-held-vote"));
  assert(!logged("phase=submit")&&writes()==afterA);

  /* A gives its demand back first. That is a success with no command: B still
   * needs the resource, so retiring the vote here would turn off a clock
   * somebody is using - the error-disable the card forbids. */
  messages.clear();sleepLatched=0;
  const unsigned afterB=writes();
  assert(ha->disable()==kIOReturnSuccess);
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=aggregate result=0 "
   "action=disable address=0x30008 holders=1 alias-held=0 cast=none detail=still-held"));
  assert(!logged("phase=submit")&&writes()==afterB);
  /* A deferral is not a quiet failure: no error row, no retirement verdict. */
  assert(!logged("result=failed")&&!logged("verdict=complete"));

  /* Having given it back, A has nothing left to give back: the same name asking
   * again is refused by the hold check, and the refusal names this backend's
   * reason rather than borrowing the channel's. */
  messages.clear();
  assert(ha->disable()==kIOReturnNotPermitted);
  assert(logged("phase=encode result="+notPermitted+" detail=no-held-vote handle="));
  assert(!logged("phase=submit")&&!logged("phase=aggregate"));

  /* B is the last holder, so B owns the one off-rung command and the vote
   * retires behind it. */
  messages.clear();sleepLatched=0;
  const unsigned beforeRetire=addressWords(0x30008);
  assert(hb->disable()==kIOReturnSuccess);
  assert(logged("phase=encode result=0 kind=withdraw halt=0 slave=3 address=0x30008 "
   "offset=0 level=0 levels=4 hz=19200000 rate-source=declared readback=none handle="));
  assert(logged("planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=aggregate result=0 "
   "action=disable address=0x30008 holders=0 alias-held=0 cast=withdraw "
   "detail=last-holder"));
  assert(logged("phase=ack result=0 token=")&&
   logged("withdrawn=1 address=0x30008 level=0 verdict=complete"));
  assert(addressWords(0x30008)==beforeRetire+1);
  /* ...and B has nothing left either. */
  messages.clear();
  assert(hb->disable()==kIOReturnNotPermitted);
  assert(logged("detail=no-held-vote"));

  /* The resource is retired, so the next demand is a fresh vote again - a name
   * is not a latch, and the pair is back to zero rather than stuck holding. */
  messages.clear();sleepLatched=0;
  assert(ha->enable()==kIOReturnSuccess);
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=aggregate result=0 "
   "action=enable address=0x30008 holders=1 alias-held=1 cast=vote detail=first-holder"));
  messages.clear();
  assert(ha->disable()==kIOReturnSuccess);
  assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=aggregate result=0 "
   "action=disable address=0x30008 holders=0 alias-held=0 cast=withdraw "
   "detail=last-holder"));

  /* Nothing above wrote a register of this backend's own, and the whole dance
   * cost three commands: two ACTIVE and one WITHDRAW. */
  assert(backend->registerWrites()==0&&provider->registeredWrites()==0);
  assert(writes()>beforeWrites);
  ha->release();hb->release();ca->release();cb->release();}

 /* --- C4-02: the one thing this controller can do ---------------------- */
 /* A vote clock's only interface is a command array, so enabling one now means
  * committing it: encode the pair the DB already answered with, submit it to
  * the channel, and let the channel's own completion decide what may be
  * recorded. The wait is a production wait, so the fixture's sleeps run the
  * machine - nothing here completes a vote on the backend's behalf. */
 {const char*key="xo.lvl";
  auto*cns=clockConsumer("rpmh-c4-consumer",key,1);
  IOQcomClockHandle*h=nullptr;
  assert(provider->acquireClock(cns,key,&h)==kIOReturnSuccess&&h);
  IOQcomClockInfo held;
  assert(h->copyInfo(&held)==kIOReturnSuccess&&held.kind==kIOQcomClockVote);
  /* Enable and Disable are both claimed from C4-02/C4-03 on; what Disable means
   * for a vote is this backend's to say, and it says it by refusing a request
   * that has nothing to retire - before the channel is touched, so the refusal
   * is provable by the absence of a submission. */
  assert(held.capabilities==(kIOQcomCapQueryRate|kIOQcomCapEnable|kIOQcomCapDisable));
  {messages.clear();const unsigned idle=writes();
   assert(h->disable()==kIOReturnNotPermitted);
   assert(logged("phase=encode result="+notPermitted+" detail=no-held-vote handle="));
   assert(!logged("phase=submit")&&writes()==idle);}

  /* --- one ACTIVE vote, all the way to the ACK -------------------------- */
  const unsigned before=addressWords(0x30008);
  waitHook=sleepStep;sleepOwner=owner;sleepLatched=0;sleepTicksLeft=-1;
  sleepCorrupt=0;sleepBadAck=0;
  messages.clear();
  assert(h->enable()==kIOReturnSuccess);
  assert(logged("phase=encode result=0 kind=vote halt=0 slave=3 address=0x30008 "
   "offset=0 level=3 levels=4 hz=19200000 rate-source=declared readback=none handle="));
  /* The pair above cast the first vote, so this one finds the client already
   * standing: attaching twice would be two channel consumers for one backend. */
  assert(counted("phase=attach ")==0);
  assert(logged("phase=submit result=0 token="));
  assert(logged("kind=clock-vote address=0x30008 level=3; admitted, not yet triggered"));
  assert(logged("phase=ack result=0 token="));
  assert(logged("applied=1 address=0x30008 level=3 verdict=complete; own command "
   "complete, remote aggregate and physical rate unverified"));
  /* The payload really went out, in the array's own words, exactly once. */
  assert(addressWords(0x30008)==before+1);
  /* ...and this file still counted no store of its own: what was written is the
   * channel's, and registeredWrites() stays the read-only truth it always was. */
  assert(backend->registerWrites()==0&&provider->registeredWrites()==0);

  /* The same request again asks for a state the channel has already confirmed:
   * the descriptor is re-encoded - an answer still has to say which address and
   * which rung it stands for - but nothing is committed, one client is reused,
   * and the row names the command that supplied the confirmation. */
  messages.clear();sleepLatched=0;
  const unsigned afterFirst=addressWords(0x30008);
  assert(h->enable()==kIOReturnSuccess);
  assert(counted("phase=attach")==0);	/* not a second consumer */
  assert(logged("phase=encode result=0 kind=vote"));
  assert(!logged("phase=submit"));	/* nothing reached the command array */
  assert(logged("verdict=cache-hit; confirmed state reused, no command sent"));
  assert(logged("source-token=")&&logged("applied=1 address=0x30008 level=3"));
  assert(!logged("verdict=complete"));
  /* The trigger count is the proof: the second request cost no command at all. */
  assert(addressWords(0x30008)==afterFirst);
  /* And a cached answer is not a new holder, so the demand ledger stays quiet. */
  assert(!logged("phase=aggregate"));

  /* --- C4-03: giving the vote back ------------------------------------- */
  /* The cached answer above reused the vote this name cast; it did not replace
   * or release it - so the vote is still this backend's, and the withdrawal
   * below is one real held vote being retired. The row has to say exactly that:
   * the address, the declared off rung, and a generation from the command that
   * retired it. */
  sleepOwner=owner;sleepLatched=0;sleepTicksLeft=-1;
  messages.clear();
  const unsigned beforeWithdrawWords=addressWords(0x30008);
  assert(h->disable()==kIOReturnSuccess);
  assert(logged("phase=encode result=0 kind=withdraw halt=0 slave=3 address=0x30008 "
   "offset=0 level=0 levels=4 hz=19200000 rate-source=declared readback=none handle="));
  assert(logged("phase=submit result=0 token=")&&
   logged("kind=clock-withdraw address=0x30008 level=0; admitted, not yet triggered"));
  assert(logged("phase=ack result=0 token=")&&
   logged("withdrawn=1 address=0x30008 level=0 verdict=complete; own retire command "
    "complete, remote aggregate and physical rate unverified"));
  assert(logged("clock WITHDRAW ACK address=0x30008 level=0 generation="));
  /* The off rung really went out, once, as its own command - and this file still
   * counted no store of its own. */
  assert(addressWords(0x30008)==beforeWithdrawWords+1);
  assert(backend->registerWrites()==0&&provider->registeredWrites()==0);
  /* The completion that retired the vote also moved the state this page can
   * answer for, from the on rung to the off rung: that is a change, not a
   * reuse, and the row says which pair it is claiming. */
  assert(logged("clock cache-miss address=0x30008 level=0 confirmed-level=3"));

  /* The ledger is clear now, so a second withdrawal has nothing to retire: it is
   * refused by this backend's own hold check, with no submission behind it. */
  messages.clear();
  const unsigned afterWithdraw=writes();
  assert(h->disable()==kIOReturnNotPermitted);
  assert(logged("phase=encode result="+notPermitted+" detail=no-held-vote handle="));
  assert(!logged("phase=submit")&&writes()==afterWithdraw);

  /* The off rung is the state the channel now holds, so the next enable of the
   * on rung is a real command again - a cached answer is only ever the state
   * that was confirmed, never the request that was made. Its answer disagrees
   * with what was asked (an address this backend never encoded), which is a
   * disagreement, not a success with a footnote, and applied is left alone. */
  messages.clear();sleepLatched=0;sleepCorrupt=1;
  const unsigned beforeMismatch=writes();
  assert(h->enable()==kIOReturnIOError);
  assert(logged("phase=submit result=0 token="));
  assert(logged("phase=ack result="+ioError+" detail=encoding-mismatch "
   "asked=0x30008/3 wrote=0x30048/3"));
  assert(!logged("verdict=complete")&&!logged("verdict=cache-hit"));
  assert(writes()>beforeMismatch);	/* the vote did fly; only the answer was refused */
  /* The page's own completion is not this backend's answer: the channel took the
   * command as landed on the address it ended up submitting, so its record no
   * longer speaks for the on rung this name asked for. That is why the next
   * request below has to be a real command rather than a cached answer - and it
   * is, which is the only way to observe an address the record does not cover. */
  sleepCorrupt=0;

  /* Nothing answers: the wait expires with the vote still pending, so no local
   * applied bit is set - elapsed time is never a completion. One tick is left
   * so the array really carries the address afterwards, which is what makes the
   * next request a duplicate rather than a fresh submission. */
  messages.clear();sleepLatched=0;sleepTicksLeft=1;
  assert(h->enable()==kIOReturnTimeout);
  assert(logged("phase=ack result="+timeout+" detail=ack-timeout state="));
  assert(logged("; no local applied"));
  /* The array now holds this very address, so the channel refuses the pair
   * before the first store: refused-by-admission is not a failed vote. */
  const unsigned beforeDup=writes();
  messages.clear();sleepTicksLeft=1;
  assert(h->enable()==kIOReturnBusy);
  assert(logged("phase=submit result="+busy+" detail=not-accepted token="));
  assert(writes()==beforeDup);
   /* Retire the flight the timeout abandoned, so the listing below starts from a
   * quiet array. Its own completion is not read by anyone: nobody waited. */
   ack(owner);

  /* That late ACK is still a completion, and the state it proved is now the
   * state this name may be answered from even though no caller ever read the
   * row - which is the difference between a confirmation and a caller's
   * deadline. */
  messages.clear();sleepLatched=0;
  const unsigned afterLateVote=addressWords(0x30008);
  assert(h->enable()==kIOReturnSuccess);
  assert(!logged("phase=submit"));
  assert(logged("verdict=cache-hit; confirmed state reused, no command sent"));
  assert(addressWords(0x30008)==afterLateVote);

  /* A withdrawal that never completes is not a withdrawal: the deadline passes
   * with the vote still recorded as held, and neither the ACK row nor the local
   * clear may happen. That is the whole difference between a refusal and a
   * retirement, so the absence of the clear is asserted, not assumed. */
  messages.clear();sleepLatched=0;
  assert(h->enable()==kIOReturnSuccess);
  messages.clear();sleepLatched=0;sleepTicksLeft=1;
  assert(h->disable()==kIOReturnTimeout);
  assert(logged("phase=ack result="+timeout+" detail=ack-timeout state="));
  assert(!logged("withdrawn=1")&&!logged("verdict=complete"));
  /* The abandoned flight still occupies the array, so the next request is
   * refused by admission rather than by the ledger - which is why the refusal
   * here is the channel's, not this backend's no-held-vote. */
  messages.clear();sleepTicksLeft=1;
  assert(h->disable()==kIOReturnBusy);
  assert(logged("phase=submit result="+busy+" detail=not-accepted token="));
  assert(!logged("no-held-vote"));
  /* Now let the flight the timeout abandoned answer. A caller's deadline is not
   * the page's verdict: the command did go out and the array did complete it, so
   * the channel retires the vote on its own ACK row - after the caller stopped
   * waiting, and without the caller's participation. That is the one way a
   * withdrawal completes without a caller reading it, and it is asserted so the
   * second attempt below cannot be mistaken for a second retirement. */
  sleepTicksLeft=-1;sleepLatched=0;
  messages.clear();
  ack(owner);
  assert(logged("clock WITHDRAW ACK address=0x30008 level=0 generation="));
  /* The ledger the late ACK cleared is the ledger the next request is judged
   * against: nothing is held, so nothing is sent. */
  messages.clear();
  const unsigned afterLate=writes();
  assert(h->disable()==kIOReturnNotPermitted);
  assert(logged("phase=encode result=0 kind=withdraw"));
  assert(logged("phase=refuse kind=clock-withdraw")&&!logged("withdrawn=1"));
  assert(writes()==afterLate);

  sleepOwner=nullptr;sleepTicksLeft=-1;
  h->release();cns->release();}

 /* Re-entry is refused rather than repeated: one controller, one lifetime. */
 messages.clear();
 assert(!backend->start(node));
 assert(logged("planID=C4 resource=rpmh phase=register result="+std::to_string(kIOReturnBusy)+
  " detail=already-started"));
 assert(provider->registeredControllers()==1&&provider->registeredWrites()==0);

 /* --- the opt-in listing ----------------------------------------------- */
 /* From this card on a listing probe casts a real vote, so the fake machine
  * runs inside its wait too, and the summary has to say a vote happened: the
  * write ledger is still this backend's own and still zero. */
 messages.clear();sleepOwner=owner;sleepLatched=0;sleepTicksLeft=-1;sleepCorrupt=0;
 const unsigned beforeListing=writes();
 fireDelayed();
 assert(logged("planID=C1 resource=cc3:0x1 consumer=xo.lvl "));	/* the name is the DB key */
 assert(logged("phase=diag result=0 info=0 state=0 deps=0 depReason=ready enable=0 "
  "caps=0x302 parents=0 domain=0"));
 /* The probe gives its vote back and takes it again, so the listing ends holding
  * what it found instead of leaving the page without a vote it had cast: the
  * consumer names the disable, and the channel names the retirement. */
 assert(logged("phase=disable result=0"));
 assert(logged("clock WITHDRAW ACK address=0x30008 level=0 generation="));
 /* C4-04: the listing is where the pair is demonstrated, so the ring here is the
  * whole aggregate story in order - A votes, B shares, A gives up without a
  * command, B owns the off rung, A takes the vote again, and B's own probe,
  * arriving after the block, shares what A restored instead of re-voting it. */
 assert(logged("planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=aggregate result=0 "
  "action=enable address=0x30008 holders=2 alias-held=1 cast=none "
  "detail=shares-held-vote"));
 assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=aggregate result=0 "
  "action=disable address=0x30008 holders=1 alias-held=0 cast=none detail=still-held"));
 assert(logged("planID=C4 resource=cc3:0x2 clock=xo.lvl.ao phase=aggregate result=0 "
  "action=disable address=0x30008 holders=0 alias-held=0 cast=withdraw "
  "detail=last-holder"));
 assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=aggregate result=0 "
  "action=enable address=0x30008 holders=1 alias-held=1 cast=vote detail=first-holder"));
 /* Five rows, and the first name's own entry vote is not one of them: this
  * listing inherits a record from the release test above, which left a demand
  * the provider had forgotten. The vote re-cast through the same name replaces
  * that record - a stale name is repaired by its next vote rather than wedging
  * the resource - and with no move in the count it prints no row. A boot that
  * reaches the listing with nothing held gets the same row before this one,
  * which is what the device ring shows. */
 assert(counted("phase=aggregate")==5);
 assert(counted("cast=vote")==1&&counted("cast=withdraw")==1&&counted("cast=none")==3);
 /* Two names, two pair rows: the first proves the aggregate, the second only
  * says this probe's dance is already covered. */
 assert(logged("planID=C1 resource=cc3:0x1 consumer=xo.lvl phase=diag-pair result=0 "
  "partner=cc3:0x2 detail=aggregate-demonstrated"));
 assert(logged("planID=C1 resource=cc3:0x2 consumer=xo.lvl.ao phase=diag-pair result=0 "
  "partner=cc3 detail=dance-covered"));
 /* Four commands reached the wire - three ACTIVE and one WITHDRAW - and the two
  * shared enables are counted demands that never reached it. The five answers
  * are not five commands: the listing enables the first name twice, and the
  * second request is the same state the first one confirmed, so it is answered
  * from the record (C4-05) instead of being sent again. */
 assert(counted("phase=submit result=0")==4&&counted("verdict=cache-hit")==1);
 assert(counted("phase=ack result=0")==5);
 assert(!logged("result=failed"));
 /* C4-06: between the two asks of the first name the diag invalidates, once.
  * The row names the era it left, the state it retired, and - because an
  * invalidation is not a withdrawal - the demand still standing. */
 assert(logged("clock cache-invalidated epoch=1->2 had=level-3 held=1 detail=explicit; "
  "transport confirmation unknown, demand untouched"));
 assert(logged("planID=C4 resource=cc3:0x1 clock=xo.lvl phase=invalidate result=0 epoch=2 "
  "detail=explicit; confirmed state unknown, demand untouched"));
 /* What the same-value request meets on the other side of that row is a real
  * command, not a cached answer: it is admitted, it is triggered, it takes its
  * own token, and the channel says nothing about a changed state - the record it
  * could not use was erased rather than left sitting at a different level, so
  * there is no cache-miss row between the invalidation and this ACK. */
 {
  int invalidate=-1,submit=-1,stale=-1;
  for (size_t i=0;i<messages.size();i++) {
   if (messages[i].find("phase=invalidate result=0")!=std::string::npos) { invalidate=(int)i; continue; }
   if (invalidate<0) continue;
   if (submit<0&&messages[i].find("phase=submit result=0")!=std::string::npos) submit=(int)i;
   if (stale<0&&messages[i].find("clock cache-miss")!=std::string::npos) stale=(int)i;
   if (submit>=0) break;
  }
  assert(invalidate>=0&&submit>invalidate);
  assert(stale<0||stale>submit);
  assert(messages[(size_t)submit].find("kind=clock-vote address=0x30008 level=3; admitted")!=
   std::string::npos);
  /* The command that follows the invalidation completes as its own command -
   * a fresh generation and a real ACK - not as a re-read of the old one. */
  int complete=-1;
  for (size_t i=(size_t)submit+1;i<messages.size();i++)
   if (messages[i].find("phase=ack result=0")!=std::string::npos) { complete=(int)i; break; }
  assert(complete>submit);
  assert(messages[(size_t)complete].find("verdict=complete")!=std::string::npos);
  assert(messages[(size_t)complete].find("level=3")!=std::string::npos);
 }
 /* Two names, and only the first one's asks are counted: the second is answered
  * from the vote it shares (a counted demand and nothing more), and its own
  * repeat is the same answer again. The last four numbers say what the diag did
  * - invalidated once, asked once more - not how the channel answered. */
 assert(logged("phase=diag-done result=0 detail=votes-applied votes=2 writes=0 "
  "withdrawals=2 controllers=2 probes=6 repeats=2 invalidations=1 reattempts=1"));
 /* Idle invalidation never races a command, so the stale-epoch guard has
  * nothing to say on this path: it exists for the completion that lands after
  * an epoch has turned under it, and is proven separately in the engine
  * fixture. */
 assert(!logged("epoch-stale"));
 assert(!logged("result=failed"));
 assert(writes()>beforeListing);	/* the channel wrote; this backend counted nothing */
 sleepOwner=nullptr;

 /* --- the DB verdicts -------------------------------------------------- */
 /* Each case is a fresh owner over a different page image: the entry is what
  * decides, never a default address. The card's own provider entry is
  * withdrawn first, because the owner it retained holds the maps the next
  * lifetime needs freed, and because re-entry was already faced above. */
 messages.clear();
 backend->stop(node);
 /* The stop row counts what was let go: the page, the provider node and the
  * one retained owner reference, so nothing of this card outlives its stop. */
 /* The late ACK above had already retired the vote the channel knew about, and
  * this backend had agreed with it, so there is nothing left to report as
  * applied. A stop never votes on its own: the row is a ledger of what it let
  * go - the page, the controller registration and the consumer slot - and the
  * command count behind it stays untouched. */
 assert(logged("planID=C4 resource=rpmh phase=stop result=0 released=1 withdrawn=1 "
  "detached=1 applied=0"));
 assert(!logged("phase=submit")&&!logged("phase=aggregate"));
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

 /* --- C5-11: end-to-end scaleRateUp over real SweetRPMh + IOQcomRPMhARC --- */
 {struct ScaleMockRCG : IOQcomClockController {
   uint64_t hz=9600000ULL;
   unsigned setCalls=0;
   uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE { return 4; }
   IOReturn copyClockInfo(uint32_t id,IOQcomClockInfo*info) APPLE_KEXT_OVERRIDE {
    if(id!=1||!info)return kIOReturnNotFound;
    memset(info,0,sizeof *info);
    info->controller=4;info->localID=1;info->kind=kIOQcomClockRCG;info->halt=kIOQcomHaltDelay;
    info->capabilities=kIOQcomCapQueryConfig|kIOQcomCapQueryRate|kIOQcomCapSetRate;
    info->domain=kIOQcomDomainCX;info->possibleCount=1;info->possible[0]={kIOQcomSourceXO,0,0};
    info->cornerMaxHz[0]=9600000ULL;info->cornerMaxHz[1]=19200000ULL;info->cornerMaxHz[2]=60000000ULL;
    return kIOReturnSuccess;
   }
   IOReturn copyClockState(uint32_t id,IOQcomClockState*st) APPLE_KEXT_OVERRIDE {
    if(id!=1||!st)return kIOReturnNotFound;
    memset(st,0,sizeof *st);st->configuredHz=hz;st->rateKnown=true;st->selected.source=kIOQcomSourceXO;
    return kIOReturnSuccess;
   }
   IOReturn setClockRate(uint32_t id,uint64_t target,IOQcomClockRate*r) APPLE_KEXT_OVERRIDE {
    if(id!=1||!r)return kIOReturnNotFound;
    setCalls++;r->fromHz=hz;hz=target;r->toHz=hz;r->parentSource=kIOQcomSourceXO;
    r->stores=2;r->polls=1;r->changed=true;r->completed=true;r->detail="divider-set";
    return kIOReturnSuccess;
   }
  };
  /* First: synthetic arcFixtures() has cx={0,16,48,64,...}, so ARC lands on
   * cx=48 (MIN_SVS) instead of 64 (LOW_SVS). The bridge must refuse to round
   * 48 up to LOW_SVS and leave the clock untouched. */
  dropOwner();clockEntry(0x30008,8);
  ownerNub=nub();owner=ownerMake(ownerNub);publishOwner(owner);
  messages.clear();
  auto*rcg=new ScaleMockRCG();rcg->init();
  assert(provider->registerController(rcg)==kIOReturnSuccess);
  auto*n=rpmhccNub();auto*b=rpmhcc();assert(b->start(n));
  sleepOwner=owner;sleepLatched=0;sleepFlight=0;sleepTicksLeft=-1;sleepCorrupt=0;sleepBadAck=0;
  IOQcomRateScaleOp op{};
  assert(provider->scaleRateUp(4,1,"scale-up",19200000ULL,kIOQcomSourceXO,40,&op)!=kIOReturnSuccess);
  assert(op.state==kIOQcomScaleFailed&&!op.powerConfirmed&&!op.clockApplied);
  assert(std::string(op.detail)=="power-failed"&&logged("display ARC ACTIVE ACK corner=1 cx=48"));
  assert(rcg->hz==9600000ULL&&rcg->setCalls==0);
  /* SVS (60 MHz) is beyond what the display ARC CX floor provides -> refused with 0 writes */
  assert(provider->scaleRateUp(4,1,"scale-up",60000000ULL,kIOQcomSourceXO,40,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="corner-unsupported"&&rcg->setCalls==0);
  sleepOwner=nullptr;b->stop(n);b->release();n->release();

  /* Second: real SM8150 cx.lvl ladder ({0,16,64,128,192,256,320,384}, matching
   * silicon 0176 where selector 2 = 64 = LOW_SVS). Full end-to-end scaleRateUp! */
  dropOwner();clockEntry(0x30008,8);
  {const unsigned cxReal[8]={0,16,64,128,192,256,320,384};
   for(unsigned k=0;k<8;k+=2)regs[DB+312+2*k]=cxReal[k]|(cxReal[k+1]<<16);}
  ownerNub=nub();owner=ownerMake(ownerNub);publishOwner(owner);
  messages.clear();
  n=rpmhccNub();b=rpmhcc();assert(b->start(n));
  sleepOwner=owner;sleepLatched=0;sleepFlight=0;sleepTicksLeft=-1;sleepCorrupt=0;sleepBadAck=0;
  assert(provider->scaleRateUp(4,1,"scale-up",19200000ULL,kIOQcomSourceXO,40,&op)==kIOReturnSuccess);
  assert(op.state==kIOQcomScaleComplete&&op.powerConfirmed&&op.clockApplied&&op.powerHeld);
  assert(op.appliedLevel==64&&op.resolvedHz==19200000ULL&&rcg->hz==19200000ULL&&rcg->setCalls==1);
  assert(logged("SWEET RPMH ARC: supplies=3"));
  assert(logged("display ARC ACTIVE ACK corner=1 cx=64"));
  assert(logged("phase=scale-power-ack result=0 stage=power-wait domain=cx corner=low-svs"));
  assert(logged("phase=scale-apply result=0 stage=clock-apply detail=scale-applied"));
  /* Order check: ARC ACTIVE ACK < scale-power-ack < scale-apply */
  size_t iArcAck=0, iScaleAck=0, iApply=0;
  for(size_t i=0;i<messages.size();i++){
   if(messages[i].find("display ARC ACTIVE ACK corner=1")!=std::string::npos)iArcAck=i+1;
   if(messages[i].find("phase=scale-power-ack")!=std::string::npos)iScaleAck=i+1;
   if(messages[i].find("phase=scale-apply")!=std::string::npos)iApply=i+1;
  }
  assert(iArcAck>0&&iArcAck<iScaleAck&&iScaleAck<iApply);
  IOQcomRateArbitration rel{};
  assert(provider->releaseRateConstraint(op.rateToken,"scale-up",&rel)==kIOReturnSuccess);
  /* C5-12 end-to-end over real SweetRPMh + IOQcomRPMhARC:
   *  - Hold a real second SweetRPMh peer at LowSVS (client slot 1)
   *  - scaleRateDown lowers clock FIRST (19.2 -> 9.6 MHz), then lowers bridge
   *    client's own vote to SweetDisplayOff -> ARC corner=0->1 stages=0 ->
   *    own=min-svs agg=low-svs level=64 retained=1! */
  uint64_t peerId=0, peerTok=0;
  assert(owner->attachConsumer(&peerId)==kIOReturnSuccess);
  assert(owner->requestDisplayPower(peerId,SweetDisplayLowSVS,&peerTok)==kIOReturnSuccess&&peerTok);
  IOQcomRateScaleDownOp dop{};
  assert(provider->scaleRateDown(4,1,"scale-down",9600000ULL,kIOQcomSourceXO,40,&dop)==kIOReturnSuccess);
  assert(dop.state==kIOQcomScaleDownComplete&&dop.clockLowered&&dop.powerLowered&&dop.aggregateRetained);
  assert(dop.ownCorner==kIOQcomCornerMinSVS&&dop.aggregateCorner==kIOQcomCornerLowSVS&&dop.appliedLevel==64);
  assert(rcg->hz==9600000ULL&&rcg->setCalls==2);
  assert(logged("phase=scale-down-clock result=0 stage=clock-lower detail=clock-lowered"));
  assert(logged("corner=0->1 stages=0 guards=0"));
  assert(logged("phase=scale-down-power-ack result=0 stage=corner-lower domain=cx own=min-svs agg=low-svs level=64 retained=1"));
  /* Order check: scale-down-clock < ARC corner=0->1 < scale-down-power-ack */
  size_t iDnClk=0, iDnArc=0, iDnAck=0;
  for(size_t i=0;i<messages.size();i++){
   if(messages[i].find("phase=scale-down-clock")!=std::string::npos)iDnClk=i+1;
   if(messages[i].find("corner=0->1 stages=0")!=std::string::npos)iDnArc=i+1;
   if(messages[i].find("phase=scale-down-power-ack")!=std::string::npos)iDnAck=i+1;
  }
  assert(iDnClk>0&&iDnClk<iDnArc&&iDnArc<iDnAck);
  assert(provider->releaseRateConstraint(dop.rateToken,"scale-down",&rel)==kIOReturnSuccess);
  /* A second consumer (MDSS-like) raising to Turbo succeeds over the held peer LowSVS vote */
  uint64_t mdssId=0, mdssTok=0;
  assert(owner->attachConsumer(&mdssId)==kIOReturnSuccess);
  assert(owner->requestDisplayPower(mdssId,SweetDisplayTurbo,&mdssTok)==kIOReturnSuccess);
  SweetDisplayPowerStatus mst{};
  for(unsigned t=0;t<40;t++){
   assert(owner->copyDisplayPowerStatus(mdssId,mdssTok,&mst)==kIOReturnSuccess);
   if(mst.state!=SweetRPMhPending)break;
   IOSleep(1);
  }
  assert(mst.state==SweetRPMhComplete&&!mst.uncertain&&mst.appliedLevels[SweetDisplayCX]>=64);
  assert(logged("display ARC ACTIVE ACK corner=4"));
  sleepOwner=nullptr;
  b->stop(n);
  /* After stop, bridge is withdrawn -> scaleRateUp refuses with power-provider-absent */
  rcg->hz=9600000ULL;
  assert(provider->scaleRateUp(4,1,"scale-up",19200000ULL,kIOQcomSourceXO,5,&op)==kIOReturnUnsupported);
  assert(std::string(op.detail)=="power-provider-absent"&&rcg->hz==9600000ULL);
  assert(provider->withdrawController(rcg)==kIOReturnSuccess);rcg->release();
  b->release();n->release();}

 /* --- an ACK that is not a completion ---------------------------------- */
 /* The array answers on its own line but never fills the command status, so the
  * channel closes this vote as failed and quarantines itself. This backend must
  * not read that as applied, and the failure it reports is the channel's own
  * verdict rather than a deadline it invented. The quarantine is window-wide, so
  * this case is last: after it, nothing in this window may vote. */
 {dropOwner();clockEntry(0x30008,8);
  ownerNub=nub();owner=ownerMake(ownerNub);publishOwner(owner);
  messages.clear();
  auto*n=rpmhccNub();auto*b=rpmhcc();assert(b->start(n));
  auto*cns=clockConsumer("rpmh-c4-fault","xo.lvl",1);
  IOQcomClockHandle*h=nullptr;
  assert(provider->acquireClock(cns,"xo.lvl",&h)==kIOReturnSuccess&&h);
  sleepOwner=owner;sleepLatched=0;sleepTicksLeft=-1;sleepCorrupt=0;sleepBadAck=1;
  const unsigned duringFault=writes();
  assert(h->enable()==kIOReturnIOError);
  assert(logged("phase=ack result="+ioError+" detail=ack-failed state="));
  assert(logged("uncertain=1"));
  assert(!logged("verdict=complete")&&!logged("applied=1"));
  /* Both halves are in the log: the channel's own failure row and the damage it
   * declared, so the caller's refusal is traceable to a verdict it did not
   * write itself. */
  assert(logged("clock failed rc=")&&logged("vote not applied, no retry/reset"));
  assert(logged("quarantine token=")&&logged("new submissions refused, nothing retried"));
  assert(writes()>duringFault);
  /* The window is poisoned now, so the next request never reaches the array:
   * a refusal by admission is not a second failed vote. */
  messages.clear();sleepLatched=0;sleepBadAck=0;
  const unsigned afterFault=writes();
  assert(h->enable()==kIOReturnNotReady);
  assert(logged("phase=submit result="+notReady+" detail=not-accepted token=0"));
  assert(writes()==afterFault);
  sleepOwner=nullptr;
  h->release();cns->release();
  /* The backend outlives the quarantine: it reports what it was told and stops,
   * without retrying or resetting anything it does not own. */
  b->stop(n);
  assert(logged("phase=stop result=0 released=1 withdrawn=1"));
  b->release();n->release();}

 /* --- teardown --------------------------------------------------------- */
 assert(provider->registeredWrites()==0);
 provider->stop(pn);provider->release();
 dropOwner();
 node->release();pn->release();
 assert(!live&&!liveMaps);
 printf("PASS: actual C4-04 RPMhCC backend; identity/name/class/alias refusals before any "
        "lookup, a bounded owner wait, one declared rate with rate-source=declared and no "
        "readback, two names over one resource whose declarations, pair row and sharedWith "
        "agree, the three-way agreement's own rows for every DB disagreement, one ACTIVE vote "
        "per request completing only on the channel's own ACK, a mismatched echo, a deadline "
        "that is never read as success, a quarantine that is reported and not retried, one "
        "more command carrying the declared off rung that retires that vote (refused with "
        "nothing held, kept held when the channel does not confirm it), two names sharing one "
        "held vote - the second demand casting nothing, the first withdrawal retiring nothing "
        "and the last holder owning the off rung - and three commands for that whole dance, a "
        "listing that demonstrates the pair in order and covers the second name's dance, one "
        "extra controller and its two probes, and no store counted by this file\n");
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