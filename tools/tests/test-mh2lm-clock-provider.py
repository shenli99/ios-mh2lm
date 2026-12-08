#!/usr/bin/env python3
"""Actual C1 clock entry/controller contract, contract-only MMIO fixtures.
Only OS allocation/locking/thread-call primitives are fixtures: the provider,
binding parser, admission walk and diagnostic backend are the shipped code.
Every case also asserts that the candidate performed zero register writes.
Usage: test-mh2lm-clock-provider.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
existing = Path(__file__).with_name('test-mh2lm-display-service.py')
ns = {'__file__': str(existing), '__name__': 'clock_fixture'}
exec(compile(existing.read_text().split('with tempfile.TemporaryDirectory(')[0], str(existing), 'exec'), ns)

prelude = ns['prelude']
# The kernel allocates OSObject subclasses from zero-filled memory; a plain
# `new` in the fixture would leave provider slots uninitialised and turn a
# zero-write check into undefined behaviour. Zero the storage instead.
# OSObject allocations are zero-filled in the kernel (zalloc Z_ZERO); the
# fixture has to match or a slot field would start with host garbage.
prelude = prelude.replace('#include <algorithm>',
    '#include <algorithm>\n#include <cstdlib>\n#include <new>', 1)
prelude = prelude.replace('virtual ~OSObject(){--live;}',
    'virtual ~OSObject(){--live;}\n'
    ' static void*operator new(size_t n){void*p=std::calloc(1,n);'
    'if(!p)throw std::bad_alloc();return p;}\n'
    ' static void operator delete(void*p){std::free(p);}\n'
    ' static void operator delete(void*p,size_t){std::free(p);}')
prelude = prelude.replace('#define OSTypeAlloc(x) new x()', '#define OSTypeAlloc(x) fixtureAlloc<x>()')
prelude = prelude.replace('using IOLock=std::mutex;', 'template<class T> static T*fixtureAlloc(){return new T();}\nusing IOLock=std::mutex;')
# The display-service base models a 1:1 nanosecond/tick ratio, which is the one
# timebase where a nanosecond constant can be added to mach_absolute_time() and
# still look right. This board declares 19200000 in
# /device-tree/cpus/cpu0 timebase-frequency and pe_identify_machine.c takes it,
# so install that ratio: a deadline that skips the conversion then lands 260 s
# out instead of 5 s, and the delay case below can see it.
prelude = prelude.replace('static void nanoseconds_to_absolutetime(uint64_t n,uint64_t*p){*p=n;}',
    '/* nanoseconds -> absolute-time ticks at the port timebase, as\n'
    ' * osfmk/arm/rtclock.c nanoseconds_to_absolutetime does. */\n'
    'static void nanoseconds_to_absolutetime(uint64_t n,uint64_t*p){\n'
    ' *p=(n/1000000000ULL)*19200000ULL+((n%1000000000ULL)*19200000ULL)/1000000000ULL;}')
prelude = prelude.replace('static uint64_t fakeTicks=42;', 'static uint64_t fakeTicks=0x1000;')
assert '19200000ULL' in prelude and 'static void nanoseconds_to_absolutetime(uint64_t n,uint64_t*p){*p=n;}' not in prelude
# IOLock is not recursive in XNU. A backend or handle that re-entered a gate
# while the provider still held it must fail here deterministically instead of
# deadlocking or silently nesting.
prelude = prelude.replace('using IOLock=std::mutex;\nstatic IOLock *IOLockAlloc(){return new IOLock;}', '''
struct IOLock {
 std::mutex m;
 std::atomic<std::thread::id> holder{};
 void lock(){assert(holder.load()!=std::this_thread::get_id());m.lock();holder.store(std::this_thread::get_id());}
 void unlock(){assert(holder.load()==std::this_thread::get_id());holder.store(std::thread::id());m.unlock();}
};
static IOLock *IOLockAlloc(){return new IOLock;}''')
# Properties and names are the consumer side of the binding: the fixture must
# store them for the life of the service, exactly as IOService does.
prelude = prelude.replace('std::map<std::string,OSObject*>properties;',
    'std::map<std::string,OSObject*>properties;std::string name;')
prelude = prelude.replace('void setProperty(const char*,OSObject*){}',
    'void setProperty(const char*k,OSObject*o){if(!o)return;o->retain();'
    'auto it=properties.find(k);if(it!=properties.end())it->second->release();properties[k]=o;}')
prelude = prelude.replace('OSObject*getProperty(const char*k){return properties.count(k)?properties[k]:nullptr;}',
    'OSObject*getProperty(const char*k){return properties.count(k)?properties[k]:nullptr;}\n'
    ' const char*getName()const{return name.empty()?"IOService":name.c_str();}\n'
    ' void setName(const char*n){name=n?n:"";}\n'
    ' IOService*pmParent=nullptr;\n'
    ' bool pmInited=false;\n'
    ' static inline int pmInitCalls=0,pmJoinCalls=0,pmRegisterCalls=0,pmStopCalls=0;\n'
    ' static inline IOReturn pmRegisterResult=kIOReturnSuccess;\n'
    ' static inline bool pmRootEnabled=true;\n'
    ' static inline IOService*pmRootCustom=nullptr;\n'
    ' static IOService*getPMRootDomain();\n'
    ' IOService*copyParentEntry(const void*plane)const{\n'
    '  if(!plane||!pmParent)return nullptr;\n'
    '  pmParent->retain();return pmParent;\n'
    ' }\n'
    ' void PMinit(){pmInited=true;++pmInitCalls;}\n'
    ' void joinPMtree(IOService*driver);\n'
    ' IOReturn registerPowerDriver(IOService*driver,void*states,unsigned long count){\n'
    '  ++pmRegisterCalls;\n'
    '  if(!pmInited||!driver||!states||count<2)return kIOReturnBadArgument;\n'
    '  if(pmRegisterResult!=kIOReturnSuccess)return pmRegisterResult;\n'
    '  (void)driver->setPowerState(1,driver);\n'
    '  return kIOReturnSuccess;\n'
    ' }\n'
    ' void PMstop(){\n'
    '  if(!pmInited)return;\n'
    '  pmInited=false;++pmStopCalls;\n'
    '  if(pmParent){pmParent->release();pmParent=nullptr;}\n'
    ' }\n'
    ' virtual IOReturn setPowerState(unsigned long,IOService*){return 0;}\n'
    ' virtual IOReturn powerStateWillChangeTo(unsigned long,unsigned long,IOService*){return 0;}\n'
    ' virtual IOReturn powerStateDidChangeTo(unsigned long,unsigned long,IOService*){return 0;}\n'
    ' void free()override{\n'
    '  if(pmParent){pmParent->release();pmParent=nullptr;}\n'
    '  for(auto&p:properties)p.second->release();properties.clear();OSObject::free();}')
prelude += '''
/* C8-04 IOKit Power Plane host fixture primitives (matches XNU IOServicePM). */
using IORegistryEntry=IOService;
using IOPMPowerFlags=unsigned long;
enum : unsigned long {
 kIOPMPowerStateVersion1=1,
 kIOPMPowerOn=0x00000002,
 kIOPMDeviceUsable=0x00008000,
 kIOPMAckImplied=0
};
struct IOPMPowerState {
 unsigned long version;
 IOPMPowerFlags capabilityFlags;
 IOPMPowerFlags outputPowerCharacter;
 IOPMPowerFlags inputPowerRequirement;
 unsigned long staticPower;
 unsigned long stateOrder;
 unsigned long powerToAttain;
 unsigned long timeToAttain;
 unsigned long settleUpTime;
 unsigned long timeToLower;
 unsigned long settleDownTime;
 unsigned long powerDomainBudget;
};
struct IORegistryPlane {};
static const IORegistryPlane gIOPowerPlaneObj{};
static const IORegistryPlane *gIOPowerPlane=&gIOPowerPlaneObj;
struct IOPMrootDomain : IOService {};
static IOService*defaultPmRootSingleton(){
 static IOPMrootDomain *r=nullptr;
 if(!r){r=new IOPMrootDomain();r->setName("IOPMrootDomain");--live;}
 return r;
}
inline IOService*IOService::getPMRootDomain(){
 if(!pmRootEnabled)return nullptr;
 return pmRootCustom?pmRootCustom:defaultPmRootSingleton();
}
inline void IOService::joinPMtree(IOService*driver){
 ++pmJoinCalls;
 if(!driver)return;
 IOService*root=IOService::getPMRootDomain();
 if(!root)return;
 if(driver->pmParent){driver->pmParent->release();driver->pmParent=nullptr;}
 IOService*conn=fixtureAlloc<IOService>();
 conn->setName("IOPowerConnection");
 root->retain();
 conn->pmParent=root;
 driver->pmParent=conn;
}
'''
prelude = prelude.replace('static bool PE_parse_boot_argn(const char*k,void*v,size_t){',
    'static int clockMode=0;\nstatic bool PE_parse_boot_argn(const char*k,void*v,size_t){\n'
    ' if(!strcmp(k,"sweetclock")){*(int*)v=clockMode;return true;}')

extra = r'''
struct OSData : OSObject {
 std::vector<uint8_t> bytes;
 static OSData*withBytes(const void*p,unsigned n){auto*d=new OSData;d->bytes.assign((const uint8_t*)p,(const uint8_t*)p+n);return d;}
 const void*getBytesNoCopy(){return bytes.data();}
 unsigned getLength(){return (unsigned)bytes.size();}
};
using thread_call_param_t=void*;
using thread_call_func_t=void(*)(thread_call_param_t,thread_call_param_t);
struct FixtureThreadCall;using thread_call_t=FixtureThreadCall*;
struct FixtureThreadCall {thread_call_func_t fn;thread_call_param_t p;};
/* The diagnostic entry is an opt-in thread call; here it runs in place. */
static thread_call_t thread_call_allocate(thread_call_func_t fn,thread_call_param_t p){
 auto*c=new FixtureThreadCall;c->fn=fn;c->p=p;return c;}
static bool thread_call_cancel_wait(thread_call_t){return true;}
static void thread_call_free(thread_call_t c){delete c;}
static bool thread_call_enter(thread_call_t c){c->fn(c->p,nullptr);return false;}
/* The diagnostic entry is armed with a delay so a backend that starts later
   can register first; this fixture runs it in place but keeps the deadline,
   which is the only observable the delay arithmetic has. */
static std::vector<uint64_t> delayedDeadlines;
static bool thread_call_enter_delayed(thread_call_t c,uint64_t when){
 delayedDeadlines.push_back(when);c->fn(c->p,nullptr);return false;}
'''

arm = Path(sys.argv[1]).resolve()/'iokit/Kernel/arm'
lease_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.h').read_text(), flags=re.M)
lease_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.cpp').read_text(), flags=re.M)
header = lease_door_header + '\n' + (arm/'IOQcomClock.h').read_text()
source = lease_door_source + '\n' + (arm/'IOQcomClock.cpp').read_text()
header = re.sub(r'^#include.*\n', '', header, flags=re.M)
# The contract classes keep their members implicitly private; the harness has to
# seed slots and observe counters, so it widens access by type, not by macro.
header = header.replace('class IOQcomClockHandle : public OSObject {',
                        'struct IOQcomClockHandle : public OSObject {')
header = header.replace('class IOQcomClockProvider : public IOService {',
                        'struct IOQcomClockProvider : public IOService {')
source = re.sub(r'^#include.*\n', '', source, flags=re.M)

# The diagnostic deadline is an absolute-time tick count and this port ticks at
# 24 MHz, so the nanosecond constant must be converted before it is added. The
# value check below is the real gate; these two keep the intent readable.
assert 'nanoseconds_to_absolutetime(kIOQcomDiagDelayNs' in source
assert 'mach_absolute_time()+kIOQcomDiagDelayNs' not in source

tests = r'''
static unsigned writes(){unsigned n=0;for(auto&o:trace)if(o.write)++n;return n;}
static bool logged(const char*n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static unsigned counted(const char*n){unsigned c=0;for(auto&m:messages)if(m.find(n)!=std::string::npos)++c;return c;}
static void setData(IOService*s,const char*k,const void*p,unsigned n){
 OSData*d=OSData::withBytes(p,n);assert(d);s->setProperty(k,d);d->release();
}
static IOService*nub(){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);return n;
}
static IOQcomClockProvider*startProvider(IOService*n){
 auto*p=fixtureAlloc<IOQcomClockProvider>();assert(p->start(n));return p;
}
/* sweet,clock-names is NUL-joined UTF-8; sweet,clocks is LE u32 pairs. */
static void bindings(IOService*c,std::initializer_list<const char*>names,
 std::initializer_list<std::pair<unsigned,unsigned> >pairs){
 std::vector<unsigned char> nb;std::vector<unsigned char> pb;
 for(auto n:names){for(;*n;n++)nb.push_back((unsigned char)*n);nb.push_back(0);}
 for(auto&q:pairs){
  for(unsigned i=0;i<4;i++)pb.push_back((unsigned char)(q.first>>(8*i)));
  for(unsigned i=0;i<4;i++)pb.push_back((unsigned char)(q.second>>(8*i)));
 }
 setData(c,"sweet,clock-names",nb.data(),(unsigned)nb.size());
 setData(c,"sweet,clocks",pb.data(),(unsigned)pb.size());
}
static IOService*consumer(const char*name,bool named=true){
 auto*c=fixtureAlloc<IOService>();if(named)c->setName(name);return c;
}
static IOReturn acquire(IOQcomClockProvider*p,IOService*c,const char*n,IOQcomClockHandle**h){
 *h=nullptr;return p->acquireClock(c,n,h);
}

/* A controller owns its resource table. Tests inject descriptors, a refusal
 * result and, where the invariant is re-entrancy, an in-call hook. */
struct TestController : IOQcomClockController {
 uint32_t id=0;
 std::map<uint32_t,IOQcomClockInfo> clocks;
 int enables=0,disables=0;
 IOReturn enableResult=kIOReturnUnsupported,disableResult=kIOReturnUnsupported;
 std::function<void(uint32_t)> beforeInfo;
 std::function<void()> insideEnable;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t localID,IOQcomClockInfo*info)APPLE_KEXT_OVERRIDE{
  if(beforeInfo)beforeInfo(localID);
  if(!info)return kIOReturnBadArgument;
  auto it=clocks.find(localID);if(it==clocks.end())return kIOReturnNotFound;
  *info=it->second;return kIOReturnSuccess;
 }
 IOReturn copyClockState(uint32_t localID,IOQcomClockState*state)APPLE_KEXT_OVERRIDE{
  if(!state)return kIOReturnBadArgument;
  auto it=clocks.find(localID);if(it==clocks.end())return kIOReturnNotFound;
  memset(state,0,sizeof *state);return kIOReturnSuccess;
 }
 IOReturn enableClock(uint32_t,uint64_t)APPLE_KEXT_OVERRIDE{
  ++enables;if(insideEnable)insideEnable();return enableResult;}
 IOReturn disableClock(uint32_t,uint64_t)APPLE_KEXT_OVERRIDE{
  ++disables;return disableResult;}
};
/* C4-06: a controller that does keep a confirmation cache and can be told to
 * forget it. It reports the era it moved to, which is the only thing the handle
 * passes back to the caller. */
struct EpochController : TestController {
 unsigned epoch=1;int invalidations=0;IOReturn invalidateResult=kIOReturnSuccess;
 IOReturn invalidateCache(unsigned *out)APPLE_KEXT_OVERRIDE{
  ++invalidations;
  if(invalidateResult!=kIOReturnSuccess)return invalidateResult;
  if(out)*out=++epoch;
  return kIOReturnSuccess;
 }
};
static EpochController*addEpochController(IOQcomClockProvider*p,uint32_t id){
 auto*c=fixtureAlloc<EpochController>();c->id=id;
 assert(p->registerController(c)==kIOReturnSuccess);
 c->release();
 return c;
}
static TestController*addController(IOQcomClockProvider*p,uint32_t id){
 auto*c=fixtureAlloc<TestController>();c->id=id;
 assert(p->registerController(c)==kIOReturnSuccess);
 c->release();	/* the provider owns the registration reference */
 return c;
}
static void addClock(TestController*c,uint32_t lid,
 uint32_t caps=kIOQcomCapQueryConfig|kIOQcomCapQueryRate|kIOQcomCapEnable|kIOQcomCapDisable){
 IOQcomClockInfo i;
 memset(&i,0,sizeof i);
 i.controller=c->id;i.localID=lid;i.kind=kIOQcomClockRCG;i.halt=kIOQcomHaltDelay;
 i.capabilities=caps;c->clocks[lid]=i;
}
static void addParent(TestController*c,uint32_t lid,uint32_t source,uint32_t cc=0,uint32_t plid=0){
 IOQcomClockInfo &i=c->clocks[lid];
 assert(i.possibleCount<kIOQcomMaxParents);
 i.possible[i.possibleCount].source=source;
 i.possible[i.possibleCount].controller=cc;
 i.possible[i.possibleCount].localID=plid;
 ++i.possibleCount;
}
static void dropController(IOQcomClockProvider*p,TestController*c){
 assert(p->withdrawController(c)==kIOReturnSuccess);
}

int main(){
 assert(!live);
 /* ---- start/stop contract and zero writes ---- */
 {
  auto*n=fixtureAlloc<IOService>();
  auto*p=fixtureAlloc<IOQcomClockProvider>();
  assert(!p->start(nullptr));
  assert(!p->start(n));		/* no sweet,clock-abi */
  assert(!p->fReady&&!p->fLock);
  p->release();n->release();assert(!live);
 }
 {
  auto*n=nub();auto*p=startProvider(n);
  assert(p->fReady&&!p->fStopping&&p->fLock&&p->fDiagCall);
  assert(!writes()&&trace.empty());
  assert(!p->start(n));		/* second start is refused, not re-entered */
  assert(!p->fSlots[kIOQcomCCDiagnostic].active);
  assert(!logged("phase=diag"));	/* diagnostics are opt-in only */
  p->stop(n);p->stop(n);	/* idempotent */
  assert(!p->fReady&&p->fStopping&&p->fLock);
  p->release();n->release();assert(!live);
  assert(!writes());
 }
 /* ---- the entry reports what the node declares, never a capacity constant ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  assert(logged("detail=entry-ready bindings=0"));
  p->stop(n);p->release();n->release();assert(!live);
  auto*n2=nub();setData(n2,"sweet,clock-names","a\0b\0",4);
  auto*p2=startProvider(n2);
  assert(logged("detail=entry-ready bindings=2"));
  p2->stop(n2);p2->release();n2->release();assert(!live);
  assert(!writes()&&trace.empty());
 }
 /* ---- the device tree opts diagnostics in: the argument list has no room ---- */
 {
  auto*n=nub();uint32_t one=1;setData(n,"sweet,clock-diag",&one,4);
  auto*p=startProvider(n);
  assert(p->fSlots[kIOQcomCCDiagnostic].active);
  assert(logged("phase=diag-done result=0 detail=zero-writes"));
  p->stop(n);p->release();n->release();assert(!live);
  assert(!writes()&&trace.empty());
 }
 /* ---- the delay is a duration in nanoseconds, the deadline is in ticks ----
  * This board's timebase is 19.2 MHz, so the 5 s delay is 96000000 ticks.
  * Adding the raw constant asks for 5e9 ticks, which is 260 s here - longer
  * than the ring survives, which is why the listing was missing on the device
  * while this fixture, running the call in place, still passed. */
 {
  auto*n=nub();uint32_t one=1;setData(n,"sweet,clock-diag",&one,4);
  delayedDeadlines.clear();fakeTicks=0x1000;
  auto*p=startProvider(n);
  assert(delayedDeadlines.size()==1);
  assert(delayedDeadlines[0]==0x1000ULL+5ULL*19200000ULL);
  assert(delayedDeadlines[0]!=0x1000ULL+5000000000ULL);
  /* the listing really ran, so the deadline is the only thing being measured */
  assert(logged("detail=backend-registered")&&logged("phase=diag-done"));
  p->stop(n);p->release();n->release();assert(!live);
  assert(!writes()&&trace.empty());
 }
 {
  /* A property that is present but unusable is a configuration error: the
   * entry warns and stays without a diagnostic backend. */
  auto*n=nub();uint16_t bad=1;setData(n,"sweet,clock-diag",&bad,2);
  auto*p=startProvider(n);
  assert(!p->fSlots[kIOQcomCCDiagnostic].active);
  assert(logged("detail=bad-diag-property"));
  p->stop(n);p->release();n->release();assert(!live);
  assert(!writes()&&trace.empty());
 }
/* ---- registration identity, collision and withdrawal ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  assert(p->registerController(nullptr)==kIOReturnBadArgument);
  auto*bad=fixtureAlloc<TestController>();bad->id=0;
  assert(p->registerController(bad)==kIOReturnBadArgument);bad->release();
  bad=fixtureAlloc<TestController>();bad->id=kIOQcomCCMax;
  assert(p->registerController(bad)==kIOReturnBadArgument);bad->release();
  auto*g=addController(p,kIOQcomCCGCC);
  auto*dup=fixtureAlloc<TestController>();dup->id=kIOQcomCCGCC;
  assert(p->registerController(dup)==kIOReturnBusy);dup->release();
  addClock(g,5);
  assert(p->withdrawController(dup)==kIOReturnNotFound);
  auto*unknown=fixtureAlloc<TestController>();unknown->id=kIOQcomCCRPMh;
  assert(p->withdrawController(unknown)==kIOReturnNotFound);unknown->release();
  assert(p->withdrawController(nullptr)==kIOReturnBadArgument);
  dropController(p,g);		/* controller is gone; never dereference g */
  auto*fresh=addController(p,kIOQcomCCGCC);
  assert(fresh!=g);
  addClock(fresh,5);
  assert(p->fSlots[kIOQcomCCGCC].generation>1);
  p->stop(n);p->release();n->release();assert(!live);
  assert(!writes());
 }
 /* ---- binding parser: declared names are the only source of truth ---- */
 {
  auto*n=nub();
  auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);addClock(g,5);
  auto*c=consumer("bind-consumer");
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnNotFound&&!h);	/* no properties */
  assert(logged("declared-bindings-unusable"));
  uint32_t pair[2]={kIOQcomCCGCC,5};
  setData(c,"sweet,clocks",pair,8);
  auto num=OSNumber::withNumber(5,32);
  c->setProperty("sweet,clock-names",num);num->release();
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument&&!h);	/* names not OSData */
  bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  num=OSNumber::withNumber(5,32);
  c->setProperty("sweet,clocks",num);num->release();
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument&&!h);	/* pairs not OSData */
  bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  assert(acquire(p,c,"",&h)==kIOReturnBadArgument);
  assert(acquire(p,c,nullptr,&h)==kIOReturnBadArgument);
  assert(acquire(p,c,"gcc6",&h)==kIOReturnNotFound&&!h);
  assert(acquire(p,nullptr,"gcc5",&h)==kIOReturnBadArgument);
  assert(p->acquireClock(c,"gcc5",nullptr)==kIOReturnBadArgument);
  /* duplicate names would alias two clocks; the whole table is refused. */
  bindings(c,{"gcc5","gcc5"},{{kIOQcomCCGCC,5},{kIOQcomCCGCC,5}});
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument&&!h);
  /* count mismatch, missing final NUL, out-of-vocabulary identity */
  bindings(c,{"gcc5","gcc5x"},{{kIOQcomCCGCC,5}});
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument);
  setData(c,"sweet,clock-names","gcc5",4);	/* no terminator */
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument);
  bindings(c,{"gcc5"},{{0,5}});
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument);
  bindings(c,{"gcc5"},{{kIOQcomCCGCC,0}});
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument);
  bindings(c,{"gcc5"},{{kIOQcomCCMax,5}});
  assert(acquire(p,c,"gcc5",&h)==kIOReturnBadArgument);
  /* 31 bytes is a name, 32 is not; the table bound is kIOQcomBindingMax. */
  std::string a31(31,'a'),a32(32,'a');
  bindings(c,{a31.c_str()},{{kIOQcomCCGCC,5}});
  assert(acquire(p,c,a31.c_str(),&h)==kIOReturnSuccess&&h);h->release();
  bindings(c,{a32.c_str()},{{kIOQcomCCGCC,5}});
  assert(acquire(p,c,a32.c_str(),&h)==kIOReturnBadArgument&&!h);
  {	/* a full table is usable; one entry past it is refused whole */
   std::vector<unsigned char> nb,pb;
   for(unsigned i=1;i<=kIOQcomBindingMax;i++){
    char s[8];snprintf(s,sizeof s,"n%u",i);
    for(const char*q=s;*q;q++)nb.push_back((unsigned char)*q);
    nb.push_back(0);
    uint32_t pair[2]={kIOQcomCCGCC,5u};
    pb.insert(pb.end(),(unsigned char *)pair,(unsigned char *)pair+sizeof pair);
   }
   setData(c,"sweet,clock-names",nb.data(),(unsigned)nb.size());
   setData(c,"sweet,clocks",pb.data(),(unsigned)pb.size());
   char top[8];snprintf(top,sizeof top,"n%u",kIOQcomBindingMax);
   assert(acquire(p,c,top,&h)==kIOReturnSuccess&&h);h->release();
   char over[8];snprintf(over,sizeof over,"n%u",kIOQcomBindingMax+1);
   for(const char*q=over;*q;q++)nb.push_back((unsigned char)*q);
   nb.push_back(0);
   uint32_t pair[2]={kIOQcomCCGCC,5u};
   pb.insert(pb.end(),(unsigned char *)pair,(unsigned char *)pair+sizeof pair);
   setData(c,"sweet,clock-names",nb.data(),(unsigned)nb.size());
   setData(c,"sweet,clocks",pb.data(),(unsigned)pb.size());
   assert(acquire(p,c,over,&h)==kIOReturnBadArgument&&!h);
  }
  p->stop(n);
  p->release();
  n->release();
  c->release();
  assert(!live);
  assert(!writes());
 }
 /* ---- resolution: identity, generation, token and shutdown ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);addClock(g,5);
  auto*d=addController(p,kIOQcomCCDispCC);addClock(d,5);	/* same local ID */
  auto*c=consumer("resolve");
  bindings(c,{"gcc5","dispcc5"},{{kIOQcomCCGCC,5},{kIOQcomCCDispCC,5}});
  IOQcomClockHandle*g5=NULL,*d5=NULL;
  assert(acquire(p,c,"gcc5",&g5)==kIOReturnSuccess&&g5);
  assert(acquire(p,c,"dispcc5",&d5)==kIOReturnSuccess&&d5);
  assert(g5->token()&&d5->token()&&g5->token()!=d5->token());
  assert(g5->controller()==kIOQcomCCGCC&&d5->controller()==kIOQcomCCDispCC);
  assert(g5->localID()==5&&d5->localID()==5);
  assert(g5->generation()==p->fSlots[kIOQcomCCGCC].generation);
  IOQcomClockInfo gi,di;
  assert(g5->copyInfo(&gi)==kIOReturnSuccess&&gi.controller==kIOQcomCCGCC);
  assert(d5->copyInfo(&di)==kIOReturnSuccess&&di.controller==kIOQcomCCDispCC);
  assert(g5->copyInfo(nullptr)==kIOReturnBadArgument);
  IOQcomClockState st;
  assert(g5->copyState(&st)==kIOReturnSuccess);
  assert(g5->copyState(nullptr)==kIOReturnBadArgument);
  /* token allocation is bounded and monotone across many resolutions. */
  uint64_t last=g5->token();
  for(unsigned i=0;i<64;i++){
   IOQcomClockHandle*h=NULL;assert(acquire(p,c,"gcc5",&h)==kIOReturnSuccess);
   assert(h->token()>last);last=h->token();h->release();
  }
  assert(p->fHandles==2);
  /* withdrawal invalidates the generation, not the object. */
  dropController(p,g);
  assert(g5->copyInfo(&gi)==kIOReturnNotReady);
  assert(g5->copyState(&st)==kIOReturnNotReady);
  assert(g5->enable()==kIOReturnNotReady);
  assert(g5->disable()==kIOReturnNotReady);
  uint32_t reason=kIOQcomDepReady;
  assert(p->checkDependencies(g5,&reason)==kIOReturnNotReady);
  assert(d5->copyInfo(&di)==kIOReturnSuccess);	/* other controller unaffected */
  auto*g2=addController(p,kIOQcomCCGCC);addClock(g2,5);
  IOQcomClockHandle*n5=NULL;
  assert(acquire(p,c,"gcc5",&n5)==kIOReturnSuccess);
  assert(n5->generation()>g5->generation());
  assert(g5->copyInfo(&gi)==kIOReturnNotReady);	/* old generation stays dead */
  assert(n5->copyInfo(&gi)==kIOReturnSuccess);
  g5->release();d5->release();n5->release();
  p->stop(n);p->release();n->release();c->release();assert(!live);
  assert(!writes());
 }
 /* ---- provider lifecycle: resolve before start, after stop, after free ---- */
 {
  auto*n=nub();auto*c=consumer("early");
  auto*p=fixtureAlloc<IOQcomClockProvider>();
  IOQcomClockHandle*h=NULL;
  bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  assert(acquire(p,c,"gcc5",&h)==kIOReturnNotReady&&!h);
  assert(p->registerController(nullptr)==kIOReturnBadArgument);
  auto*early=fixtureAlloc<TestController>();early->id=kIOQcomCCGCC;
  assert(p->registerController(early)==kIOReturnNotReady);
  assert(p->withdrawController(early)==kIOReturnNotReady);	/* no lock yet */
  early->release();
  p->release();n->release();c->release();assert(!live);
 }
 {
  auto*n=nub();auto*p=fixtureAlloc<IOQcomClockProvider>();
  auto*c=consumer("stale");bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  auto*g=fixtureAlloc<TestController>();g->id=kIOQcomCCGCC;addClock(g,5);
  assert(!p->start(nullptr));
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnNotReady);
  g->release();
  p->release();n->release();c->release();assert(!live);
 }
 /* ---- admission: reasons, shape and ordering, all without a write ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);
  auto*c=consumer("admit");
  /* malformed descriptor: unknown kind / wrong identity / no query capability */
  g->clocks[10]={};auto&bad=g->clocks[10];
  bad.controller=g->id;bad.localID=10;bad.kind=9;bad.halt=kIOQcomHaltDelay;
  bad.capabilities=kIOQcomCapQueryConfig;
  g->clocks[11]={};auto&wrong=g->clocks[11];
  wrong.controller=kIOQcomCCDispCC;wrong.localID=11;wrong.kind=kIOQcomClockRCG;
  wrong.halt=kIOQcomHaltDelay;wrong.capabilities=kIOQcomCapQueryConfig;
  g->clocks[12]={};auto&nq=g->clocks[12];
  nq.controller=g->id;nq.localID=12;nq.kind=kIOQcomClockRCG;
  nq.halt=kIOQcomHaltDelay;nq.capabilities=kIOQcomCapEnable;	/* no query */
  addClock(g,13,kIOQcomCapQueryConfig);	/* queryable, but never enableable */
  bindings(c,{"c10","c11","c12","c13"},
   {{kIOQcomCCGCC,10},{kIOQcomCCGCC,11},{kIOQcomCCGCC,12},{kIOQcomCCGCC,13}});
  IOQcomClockHandle*h=NULL;uint32_t reason=kIOQcomDepReady;
  assert(acquire(p,c,"c10",&h)==kIOReturnSuccess);
  assert(h->enable()==kIOReturnBadArgument&&reason==kIOQcomDepReady);
  assert(p->checkDependencies(h,&reason)==kIOReturnBadArgument);
  assert(reason==kIOQcomDepMalformed);
  assert(g->enables==0);
  h->release();
  assert(acquire(p,c,"c11",&h)==kIOReturnSuccess);
  assert(h->enable()==kIOReturnBadArgument);
  assert(p->checkDependencies(h,&reason)==kIOReturnBadArgument&&reason==kIOQcomDepMalformed);
  h->release();
  assert(acquire(p,c,"c12",&h)==kIOReturnSuccess);
  assert(h->enable()==kIOReturnBadArgument);	/* descriptor needs query */
  h->release();
  assert(acquire(p,c,"c13",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnSuccess&&reason==kIOQcomDepReady);
  assert(h->enable()==kIOReturnUnsupported&&g->enables==0);	/* capability gate */
  h->release();
  /* register-access dependency names a controller that is absent */
  addClock(g,20);g->clocks[20].accessDeps=1u<<kIOQcomCCDispCC;
  bindings(c,{"c20"},{{kIOQcomCCGCC,20}});
  assert(acquire(p,c,"c20",&h)==kIOReturnSuccess);
  assert(h->enable()==kIOReturnNotReady);
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepAccess);
  h->release();
  /* required supply domain and unknown parent source */
  addClock(g,21);g->clocks[21].domain=kIOQcomDomainCX;
  addClock(g,22);addParent(g,22,kIOQcomSourceUnknown);
  bindings(c,{"c21","c22"},{{kIOQcomCCGCC,21},{kIOQcomCCGCC,22}});
  assert(acquire(p,c,"c21",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepDomain);
  /* the probe reads the reason silently; the enable below owns the single
   * refusal line, so the admit count must not move across it */
  unsigned admits=counted("phase=admit"),lines=counted("phase=enable");
  assert(h->enable()==kIOReturnNotReady);
  assert(counted("phase=admit")==admits);
  assert(counted("phase=enable")==lines+1);
  std::string refusal=std::string("phase=enable result=")+std::to_string(kIOReturnNotReady)+" detail=domain-absent";
  assert(logged(refusal.c_str()));
  /* an explicit query is the caller that does own the admit line */
  unsigned queried=counted("phase=admit");
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepDomain);
  assert(counted("phase=admit")==queried+1);
  h->release();
  assert(acquire(p,c,"c22",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepUnknownParent);
  h->release();
  /* a local parent's controller is missing, then its clock is missing */
  addClock(g,23);addParent(g,23,kIOQcomSourceLocal,kIOQcomCCRPMh,7);
  addClock(g,24);addParent(g,24,kIOQcomSourceLocal,kIOQcomCCGCC,0x99);
  bindings(c,{"c23","c24"},{{kIOQcomCCGCC,23},{kIOQcomCCGCC,24}});
  assert(acquire(p,c,"c23",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepParentController);
  h->release();
  assert(acquire(p,c,"c24",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepParentClock);
  h->release();
  /* cycles are refused, including a self-parent */
  addClock(g,30);addParent(g,30,kIOQcomSourceLocal,kIOQcomCCGCC,30);
  addClock(g,31);addClock(g,32);
  addParent(g,31,kIOQcomSourceLocal,kIOQcomCCGCC,32);
  addParent(g,32,kIOQcomSourceLocal,kIOQcomCCGCC,31);
  bindings(c,{"c30","c31"},{{kIOQcomCCGCC,30},{kIOQcomCCGCC,31}});
  assert(acquire(p,c,"c30",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnBadArgument&&reason==kIOQcomDepCycle);
  h->release();
  assert(acquire(p,c,"c31",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnBadArgument&&reason==kIOQcomDepCycle);
  h->release();
  /* a chain longer than the walk bound is Depth, not a hang */
  for(unsigned i=40;i<52;i++){addClock(g,(uint32_t)i);
   if(i<51)addParent(g,(uint32_t)i,kIOQcomSourceLocal,kIOQcomCCGCC,(uint32_t)i+1);}
  bindings(c,{"c40"},{{kIOQcomCCGCC,40}});
  assert(acquire(p,c,"c40",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnBadArgument&&reason==kIOQcomDepDepth);
  h->release();
  /* admitted clock reaches the backend, whose refusal is reported verbatim */
  addClock(g,50);g->enableResult=kIOReturnIOError;
  bindings(c,{"c50"},{{kIOQcomCCGCC,50}});
  assert(acquire(p,c,"c50",&h)==kIOReturnSuccess);
  assert(h->enable()==kIOReturnIOError&&g->enables==1);
  assert(logged("phase=enable result="));
  /* pinned clocks never turn off; a pinned disable is a refusal, not a vote */
  g->clocks[50].pinned=true;g->disableResult=kIOReturnSuccess;
  assert(h->disable()==kIOReturnNotPermitted);
  assert(g->disables==0);
  /* disable is a requirement removal: `admit` called from `disable` uses
   * requirements=false, so a satisfied deps clock reaches the backend. */
  g->clocks[50].pinned=false;g->clocks[50].domain=kIOQcomDomainCX;
  assert(h->disable()==kIOReturnSuccess&&g->disables==1);
  assert(logged("phase=disable result=0"));
  h->release();
  /* admission precedes the capability gate: a declared dependency that is
   * missing reports NotReady even when the descriptor claims Enable. */
  addClock(g,51,kIOQcomCapQueryConfig|kIOQcomCapEnable);
  g->clocks[51].domain=kIOQcomDomainCX;
  bindings(c,{"c51"},{{kIOQcomCCGCC,51}});
  assert(acquire(p,c,"c51",&h)==kIOReturnSuccess);
  assert(h->enable()==kIOReturnNotReady&&g->enables==1);
  h->release();
  p->stop(n);p->release();n->release();c->release();assert(!live);
  assert(!writes());
 }
 /* ---- callbacks run without the provider gate held ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);addClock(g,5);
  auto*c=consumer("reenter");
  bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnSuccess);
  /* copyClockInfo is called by admit while resolving; re-resolving there must
   * not find the non-recursive gate already held. */
  TestController *gp=g;IOQcomClockProvider *pp=p;IOService *cc=c;
  int hookAcquires=0;
  g->beforeInfo=[&](uint32_t){
   if(hookAcquires)return;
   hookAcquires=1;
   IOQcomClockHandle*inner=NULL;
   assert(acquire(pp,cc,"gcc5",&inner)==kIOReturnSuccess);
   inner->release();
  };
  assert(h->enable()==kIOReturnUnsupported&&hookAcquires==1);
  g->beforeInfo=nullptr;
  /* Withdrawing the controller from inside its own backend must not free the
   * object under the running call: enable holds a retain across the call. */
  int selfWithdraw=0;
  g->insideEnable=[&]{++selfWithdraw;assert(pp->withdrawController(gp)==kIOReturnSuccess);};
  g->enableResult=kIOReturnSuccess;
  assert(h->enable()==kIOReturnSuccess&&selfWithdraw==1);
  assert(h->copyInfo(nullptr)==kIOReturnBadArgument);
  {IOQcomClockInfo i;assert(h->copyInfo(&i)==kIOReturnNotReady);}
  h->release();
  auto*g2=addController(p,kIOQcomCCGCC);addClock(g2,5);
  IOQcomClockHandle*next=NULL;
  assert(acquire(p,c,"gcc5",&next)==kIOReturnSuccess);
  next->release();
  p->stop(n);p->release();n->release();c->release();assert(!live);
  assert(!writes());
 }
 /* ---- capability vocabulary is bounded ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);
  addClock(g,5,kIOQcomCapQueryConfig|(1u<<20));
  auto*c=consumer("caps");bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnSuccess);
  assert(h->enable()==kIOReturnBadArgument);
  h->release();
  p->stop(n);p->release();n->release();c->release();assert(!live);
 }
 /* ---- C4-06: the handle's invalidation entry ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);addClock(g,5);
  auto*c=consumer("forgets");bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnSuccess);
  /* A controller with no confirmation cache refuses, and says so by result
   * rather than by an epoch: the caller must not read a number out of a cache
   * that does not exist. The out parameter is cleared before the call, so a
   * stale value cannot be mistaken for an answer. */
  unsigned epoch=0xdead;
  assert(h->invalidateCache(&epoch)==kIOReturnUnsupported&&epoch==0);
  h->release();
  p->stop(n);p->release();n->release();c->release();assert(!live);
 }
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*e=addEpochController(p,kIOQcomCCRPMh);
  addClock(e,2);
  auto*c=consumer("forgets2");bindings(c,{"rpmh2"},{{kIOQcomCCRPMh,2}});
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"rpmh2",&h)==kIOReturnSuccess);
  /* No admission, no capability bit, no dependency walk: an invalidation
   * changes no clock, so it is not held to the questions that guard a state
   * change. It is only held to reaching the controller this handle was bound
   * to, and to reporting that controller's own answer. */
  unsigned epoch=0;
  assert(h->invalidateCache(&epoch)==kIOReturnSuccess&&e->invalidations==1);
  assert(epoch==2&&e->epoch==2&&e->enables==0&&e->disables==0);
  /* The row belongs to the diagnostic walk, not to this entry: a handle that
   * invalidates says nothing about a plan, and a boot that never runs the walk
   * never prints one. */
  assert(!logged("phase=invalidate"));
  /* The era is the controller's, not a constant: a second call reports the
   * next one, and a controller that refuses reports its own refusal with no
   * epoch at all. */
  assert(h->invalidateCache(&epoch)==kIOReturnSuccess&&epoch==3);
  e->invalidateResult=kIOReturnNotReady;
  epoch=0xdead;
  assert(h->invalidateCache(&epoch)==kIOReturnNotReady&&epoch==0);
  assert(!logged("phase=invalidate result=0 epoch=4"));
  e->invalidateResult=kIOReturnSuccess;
  /* A handle whose provider has stopped reaches no controller, so it cannot
   * invalidate somebody else's cache: the retention is the same one enable and
   * disable take. */
  p->stop(n);
  epoch=0xdead;
  assert(h->invalidateCache(&epoch)==kIOReturnNotReady&&epoch==0);
  /* The controller is gone with the provider, which is why the count is not
   * read here: the call reached nothing to count. */
  h->release();
  p->release();n->release();c->release();assert(!live);
  assert(!writes());
 }
 /* ---- opt-in diagnostics: registered, queryable, still zero writes ---- */
 {
  auto*n=nub();auto*p=fixtureAlloc<IOQcomClockProvider>();
  clockMode=1;
  assert(p->start(n));
  assert(p->fSlots[kIOQcomCCDiagnostic].active);
  assert(logged("detail=backend-registered"));
  assert(logged("phase=diag-done result=0 detail=zero-writes"));
  auto*c=consumer("diag-reader");
  bindings(c,{"diag-core","diag-child","diag-orphan","diag-domain"},
   {{kIOQcomCCDiagnostic,1},{kIOQcomCCDiagnostic,2},
    {kIOQcomCCDiagnostic,3},{kIOQcomCCDiagnostic,4}});
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"diag-core",&h)==kIOReturnSuccess);
  IOQcomClockInfo i;IOQcomClockState s;
  assert(h->copyInfo(&i)==kIOReturnSuccess);
  assert(i.controller==kIOQcomCCDiagnostic&&i.localID==1);
  assert(i.capabilities==(kIOQcomCapQueryConfig|kIOQcomCapQueryRate));
  assert(h->copyState(&s)==kIOReturnSuccess&&s.selected.source==kIOQcomSourceXO);
  assert(h->enable()==kIOReturnUnsupported);	/* no Enable bit: no backend */
  h->release();
  assert(acquire(p,c,"diag-child",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,NULL)==kIOReturnSuccess);	/* parent is diag-core */
  assert(h->enable()==kIOReturnUnsupported);	/* admitted, backend has no write */
  h->release();
  assert(acquire(p,c,"diag-orphan",&h)==kIOReturnSuccess);
  uint32_t reason=kIOQcomDepReady;
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepParentController);
  h->release();
  assert(acquire(p,c,"diag-domain",&h)==kIOReturnSuccess);
  assert(p->checkDependencies(h,&reason)==kIOReturnNotReady&&reason==kIOQcomDepDomain);
  assert(h->enable()==kIOReturnNotReady);
  h->release();
  clockMode=0;
  p->stop(n);p->release();n->release();c->release();assert(!live);
  assert(!writes()&&trace.empty());
 }
 /* ---- teardown: live handles, provider free without stop, consumer cycle ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);addClock(g,5);
  auto*c=consumer("teardown");bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnSuccess);
  assert(p->fHandles==1);
  /* A surviving handle keeps the provider alive across a bare detach; the
   * consumer is released by the handle and by the provider's own reference. */
  p->release();		/* provider still retained by the handle */
  p->stop(n);
  assert(h->copyInfo(nullptr)==kIOReturnBadArgument);
  h->release();
  n->release();c->release();
  assert(!live);	/* provider, controller, consumer and data all released */
  assert(!writes());
 }
 /* ---- stop drops registrations; a fresh provider starts from generation 1 ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);addClock(g,5);
  auto*c=consumer("stop");bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  p->stop(n);		/* stop drops the registration, so g is gone */
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnNotReady&&!h);
  auto*fresh=fixtureAlloc<TestController>();fresh->id=kIOQcomCCGCC;
  assert(p->registerController(fresh)==kIOReturnNotReady);
  fresh->release();
  p->release();n->release();c->release();assert(!live);
  auto*n2=nub();auto*p2=startProvider(n2);
  assert(p2->fSlots[kIOQcomCCGCC].generation==0);
  auto*g2=addController(p2,kIOQcomCCGCC);
  assert(p2->fSlots[kIOQcomCCGCC].generation==1);
  assert(g2->clockControllerID()==kIOQcomCCGCC);
  p2->stop(n2);p2->release();n2->release();assert(!live);
  assert(!writes());
 }
 /* ---- token wrap keeps tokens non-zero and unique per handle ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*g=addController(p,kIOQcomCCGCC);addClock(g,5);
  auto*c=consumer("tokens");bindings(c,{"gcc5"},{{kIOQcomCCGCC,5}});
  p->fNextToken=~0ULL;
  IOQcomClockHandle*h=NULL;
  assert(acquire(p,c,"gcc5",&h)==kIOReturnSuccess);
  assert(h->token()==1&&p->fNextToken==1);
  h->release();
  p->stop(n);p->release();n->release();c->release();assert(!live);
 }
 /* ---- C1-05 demand ledger: one transition per shared demand ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*c=addController(p,kIOQcomCCGCC);
  uint32_t t1=0,t2=0;bool opened=false,last=false;
  IOQcomClockLedgerState st;
  assert(p->ledgerAcquire(kIOQcomCCGCC,3,"ledger-a",&t1,&opened)==kIOReturnSuccess);
  assert(opened&&t1);
  assert(logged("consumer=ledger-a phase=acquire result=0 token="));
  assert(logged("transition=new"));
  assert(p->ledgerInspect(kIOQcomCCGCC,3,0,&st)==kIOReturnSuccess);
  assert(st.controller==kIOQcomCCGCC&&st.localID==3&&st.token==0);
  assert(st.holders==1&&st.desired==1&&st.pending==1&&st.confirmed==0);
  assert(st.transitions==1&&st.confirmations==0);
  /* a second consumer of the same clock shares the one transition */
  assert(p->ledgerAcquire(kIOQcomCCGCC,3,"ledger-b",&t2,&opened)==kIOReturnSuccess);
  assert(!opened&&t2&&t2!=t1);
  assert(logged("consumer=ledger-b phase=acquire result=0 token="));
  assert(logged("transition=shared"));
  assert(p->ledgerInspect(kIOQcomCCGCC,3,t2,&st)==kIOReturnSuccess);
  assert(st.token==t2&&st.holders==2&&st.desired==1&&st.transitions==1);
  /* the hardware verdict is what turns a demand into a confirmation */
  assert(p->ledgerComplete(t1,true)==kIOReturnSuccess);
  assert(logged("phase=confirm result=0 token="));
  assert(p->ledgerInspect(kIOQcomCCGCC,3,0,&st)==kIOReturnSuccess);
  assert(st.pending==0&&st.confirmed==1&&st.confirmations==1&&st.desired==1);
  assert(p->ledgerRelease(t1,true,&last)==kIOReturnSuccess&&!last);
  assert(p->ledgerInspect(kIOQcomCCGCC,3,0,&st)==kIOReturnSuccess);
  assert(st.holders==1&&st.desired==1&&st.confirmed==1);	/* still owed by ledger-b */
  assert(p->ledgerRelease(t2,true,&last)==kIOReturnSuccess&&last);
  assert(p->ledgerInspect(kIOQcomCCGCC,3,0,&st)==kIOReturnSuccess);
  assert(st.holders==0&&st.desired==0&&st.pending==0&&st.confirmed==0);
  assert(st.transitions==2&&st.confirmations==2);
  assert(!writes());
  /* a refused verdict is recorded, never promoted to a confirmation */
  assert(p->ledgerAcquire(kIOQcomCCGCC,4,"ledger-verdict",&t1,&opened)==kIOReturnSuccess&&opened);
  assert(p->ledgerComplete(t1,false)==kIOReturnNotReady);
  assert(logged("phase=confirm result=1 token=")&&logged("detail=not-confirmed"));
  assert(p->ledgerInspect(kIOQcomCCGCC,4,0,&st)==kIOReturnSuccess);
  assert(st.pending==0&&st.confirmed==0&&st.confirmations==0);
  /* an executor that cannot stop the clock leaves the demand owed */
  assert(p->ledgerRelease(t1,false,&last)==kIOReturnIOError&&last);
  assert(logged("detail=hardware-still-on"));
  assert(p->ledgerInspect(kIOQcomCCGCC,4,0,&st)==kIOReturnSuccess);
  assert(st.desired==0&&st.pending==1&&st.confirmed==0);
  /* a re-registration voids the demand but keeps the audit history */
  uint64_t stale=++p->fSlots[kIOQcomCCGCC].generation;
  assert(p->ledgerAcquire(kIOQcomCCGCC,4,"ledger-generation",&t1,&opened)==kIOReturnSuccess&&opened);
  assert(logged("detail=stale-generation"));
  assert(p->ledgerInspect(kIOQcomCCGCC,4,0,&st)==kIOReturnSuccess);
  assert(st.generation==stale&&st.holders==1&&st.pending==1&&st.confirmed==0);
  assert(st.transitions==3&&st.confirmations==0);	/* 1 new, 1 release, 1 new again */
  assert(p->ledgerRelease(t1,true,&last)==kIOReturnSuccess&&last);
  /* withdrawal drops the entries of that controller */
  assert(p->ledgerAcquire(kIOQcomCCGCC,5,"ledger-withdraw",&t1,&opened)==kIOReturnSuccess&&opened);
  dropController(p,c);
  assert(p->ledgerInspect(kIOQcomCCGCC,5,0,&st)==kIOReturnNotFound);
  assert(p->ledgerInspect(kIOQcomCCGCC,5,t1,&st)==kIOReturnNotFound);
  assert(p->ledgerAcquire(kIOQcomCCGCC,5,"ledger-after",&t1,&opened)==kIOReturnNotReady);
  assert(!opened&&t1==0);
  assert(!writes());
  p->stop(n);p->release();n->release();assert(!live);
 }
 /* ---- C1-05 refusals and the holder cap ---- */
 {
  auto*n=nub();auto*p=startProvider(n);
  auto*c=addController(p,kIOQcomCCGCC);
  uint32_t t=0;bool opened=false,last=false;
  IOQcomClockLedgerState st;
  assert(p->ledgerAcquire(0,1,"cap-a",&t,&opened)==kIOReturnBadArgument);
  assert(p->ledgerAcquire(kIOQcomCCMax,1,"cap-b",&t,&opened)==kIOReturnBadArgument);
  assert(p->ledgerAcquire(kIOQcomCCGCC,1,NULL,&t,&opened)==kIOReturnBadArgument);
  assert(p->ledgerAcquire(kIOQcomCCGCC,1,"cap-c",NULL,&opened)==kIOReturnBadArgument);
  assert(p->ledgerAcquire(kIOQcomCCGCC,1,"cap-d",&t,NULL)==kIOReturnSuccess);
  assert(p->ledgerComplete(0,true)==kIOReturnBadArgument);
  assert(p->ledgerComplete(0xdeadbeefu,true)==kIOReturnNotFound);
  assert(logged("phase=confirm result=10 token="));
  assert(p->ledgerRelease(0,true,&last)==kIOReturnBadArgument);
  assert(p->ledgerRelease(0xdeadbeefu,true,&last)==kIOReturnNotFound);
  assert(logged("phase=release result=10 token="));
  assert(p->ledgerInspect(kIOQcomCCGCC,1,0,NULL)==kIOReturnBadArgument);
  assert(p->ledgerInspect(kIOQcomCCGCC,1,0xdeadbeefu,&st)==kIOReturnNotFound);
  assert(p->ledgerRelease(t,true,&last)==kIOReturnSuccess&&last);
  /* four holders is the whole table for one clock */
  for(unsigned i=0;i<kIOQcomLedgerHolders;i++)
   assert(p->ledgerAcquire(kIOQcomCCGCC,6,"cap-holder",&t,&opened)==kIOReturnSuccess);
  assert(!opened);
  assert(p->ledgerAcquire(kIOQcomCCGCC,6,"cap-overflow",&t,&opened)==kIOReturnNoResources);
  assert(p->ledgerInspect(kIOQcomCCGCC,6,0,&st)==kIOReturnSuccess);
  assert(st.holders==kIOQcomLedgerHolders);
  /* the table is finite: fresh clocks fill it, then a new one is refused */
  bool overflow=false;
  for(unsigned i=0;i<kIOQcomLedgerEntries+1;i++) {
   IOReturn r=p->ledgerAcquire(kIOQcomCCGCC,0x100+i,"cap-table",&t,&opened);
   if(r==kIOReturnNoResources) { overflow=true; break; }
   assert(r==kIOReturnSuccess);
  }
  assert(overflow);		/* holders and clocks both exhaust the fixed table */
  assert(p->ledgerAcquire(kIOQcomCCGCC,0x200,"cap-full",&t,&opened)==kIOReturnNoResources);
  assert(!writes());
  p->stop(n);p->release();n->release();assert(!live);	/* addController lent c to the provider */
 }
 assert(!live&&rawBlocks==0);
 printf("PASS: actual C1 clock entry; opt-in ADT-matched lifecycle, registration/collision/generation, "
        "read-only name-to-handle binding with 13 malformed-binding refusals, admission reasons "
        "(absent controller/clock, domain, access, unknown parent, cycle, self-parent, depth), "
        "admission-before-capability ordering, pinned-disable refusal, backend propagation, "
        "gate-free re-entrancy and self-withdraw, bounded token wrap, idempotent stop, "
        "generation restart, opt-in diagnostics from the argument list or the device tree, "
        "truthful declared-binding count, the multi-consumer demand ledger (one transition per "
        "shared demand, verdict-gated confirmation, owed demand when the clock cannot be stopped, "
        "generation voiding, withdrawal cleanup, holder and table caps), zero MMIO writes, "
        "and C4-06: an invalidation through a bound handle that reaches that handle's "
        "own controller and reports its era, refusing through a controller with no "
        "confirmation cache and through a stopped provider without inventing an epoch\n");
 return 0;
}
'''


with tempfile.TemporaryDirectory(prefix='mh2lm-clock-') as temp:
    cpp = Path(temp)/'test.cpp'
    cpp.write_text(prelude+extra+header+source+tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path(temp, 'kept.cpp').write_text(cpp.read_text())
        Path('/tmp/mh2lm-clock-kept.cpp').write_text(cpp.read_text())
    binary = Path(temp)/'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '')+':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '')+':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=45)