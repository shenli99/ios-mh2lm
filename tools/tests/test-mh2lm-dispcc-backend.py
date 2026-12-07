#!/usr/bin/env python3
"""Actual C6-01 DISPCC backend against contract-only MMIO fixtures.
Only OS allocation/locking/primitive and the device memory backing store are
fixtures: the shipped IOQcomDispCC backend is compiled as written, on top of the
shipped C1 provider. The structural checks pin the card's "初始化写计数为零" to
the absence of an access path rather than to a counter, and the functional cases
prove the identity/window refusals, the bounded entry wait, the two published
descriptors, and - through the provider's own admission - that the access
prerequisite is enforced and that the domain requirement is refused instead of
reported ready.
Usage: test-mh2lm-dispcc-backend.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
# Reuse the C1 provider fixture and its display-service primitives.
existing = Path(__file__).with_name('test-mh2lm-clock-provider.py')
ns = {'__file__': str(existing), '__name__': 'dispcc_fixture', '__doc__': ''}
exec(compile(existing.read_text().split('arm = Path(sys.argv[1])')[0], str(existing), 'exec'), ns)

prelude = ns['prelude']
extra = ns['extra']
# IOQcomDispCC.h declares its window with IOByteCount, exactly as IOQcomGCC.h
# does; the kernel scalar typedefs and IODelay (for Trion lock polls) are the
# only primitives the fixture supplies.
prelude += ('\nusing IOPhysicalAddress=uint64_t;using IOVirtualAddress=uintptr_t;'
            'using IOByteCount=uint64_t;\n'
            'static unsigned delayCalls=0;static uint64_t delayUsTotal=0;'
            'static void (*delayHook)(void)=nullptr;\n'
            'static void IODelay(unsigned us){++delayCalls;delayUsTotal+=us;'
            'if(delayHook)delayHook();}\n')

# The diagnostic entry is a 5 s delayed thread call on the device. Queue it so a
# case can register the real backend first and then run the listing, which is
# the ordering the delay exists for.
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
 '''/* queued delayed calls: freed entries must not stay reachable */
static std::vector<FixtureThreadCall*> delayedCalls;
static void thread_call_free(thread_call_t c){
 delayedCalls.erase(std::remove(delayedCalls.begin(),delayedCalls.end(),c),delayedCalls.end());
 delete c;}''')
assert 'delayedCalls' in extra and 'delayedCalls.push_back' in extra and 'fireDelayed()' in extra

# The DISPCC node's reg 0 resolves to the controller's own base, not to the GCC
# page the positional fixture table happens to put at index 0: the backends are
# matched by node name, so the address has to come from the node.
prelude = prelude.replace('static unsigned badMap=99',
 'static bool dispccNub=false;\n'
 '/* the ADT resource tree maps the whole declared window; the minimum tree maps\n'
 ' * one page, and the card requires the declared length, so the default here is\n'
 ' * the audited resource-mode length. */\n'
 'static size_t dispccLength=0x20000;\n'
 'static unsigned badMap=99', 1)
prelude = prelude.replace('if(rpmhNub){assert(i<4);',
 'if(dispccNub){assert(i==0);m->customPA=0x0af00000;m->customSize=dispccLength;}\n'
 'if(rpmhNub){assert(i<4);', 1)
assert 'dispccNub' in prelude

arm = Path(sys.argv[1]).resolve()/'iokit/Kernel/arm'
lease_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.h').read_text(), flags=re.M)
lease_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.cpp').read_text(), flags=re.M)
header = lease_door_header + '\n' + re.sub(r'^#include.*\n', '', (arm/'IOQcomClock.h').read_text(), flags=re.M)
header = header.replace('class IOQcomClockHandle : public OSObject {',
                        'struct IOQcomClockHandle : public OSObject {')
header = header.replace('class IOQcomClockProvider : public IOService {',
                        'struct IOQcomClockProvider : public IOService {')
provider = lease_door_source + '\n' + re.sub(r'^#include.*\n', '', (arm/'IOQcomClock.cpp').read_text(), flags=re.M)

disp_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispBranchDoor.h').read_text(), flags=re.M)
disp_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispBranchDoor.cpp').read_text(), flags=re.M)
disp_pll_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispPllDoor.h').read_text(), flags=re.M)
disp_pll_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispPllDoor.cpp').read_text(), flags=re.M)
disp_rcg_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispRcgDoor.h').read_text(), flags=re.M)
disp_rcg_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispRcgDoor.cpp').read_text(), flags=re.M)
disp_domain_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetDispDomainDoor.h').read_text(), flags=re.M)
disp_domain_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetDispDomainDoor.cpp').read_text(), flags=re.M)
disp_header = re.sub(r'^#include.*\n', '', (arm/'IOQcomDispCC.h').read_text(), flags=re.M)
disp_header = disp_header.replace('class IOQcomDispCC : public IOQcomClockController {',
                                  'struct IOQcomDispCC : public IOQcomClockController {')
# The harness reads the mapping bookkeeping to prove the window is released, so
# the section labels go; no member changes meaning.
disp_header = re.sub(r'^\s*(private|protected):\s*$', 'public:', disp_header, flags=re.M)
assert 'struct IOQcomDispCC' in disp_header

raw = (arm/'IOQcomDispCC.cpp').read_text()

# The harness compiles this file on top of a *struct* provider, which turns the
# entry's default-private members public and hides access-control mistakes that
# the kernel build catches (0155 did not link: registeredWrites was not
# reachable through an entry pointer).  The shipped header is therefore read
# with its own access labels, and every call this backend makes through the
# entry is required to land in the entry's public section.
def access_sections(text, cls):
    body = text.split('class '+cls+' ', 1)[1].split('\n};', 1)[0]
    body = body.split('{', 1)[1]
    section, out = 'private', {}
    for line in body.splitlines():
        label = re.match(r'\s*(public|protected|private)\s*:\s*$', line)
        if label:
            section = label.group(1)
            continue
        for name in re.findall(r'(\w+)\s*\(', line):
            out.setdefault(name, set()).add(section)
    return out

# The raw file: `header` above is already the struct the harness compiles.
provider_access = access_sections((arm/'IOQcomClock.h').read_text(), 'IOQcomClockProvider')
entry_calls = sorted(set(re.findall(r'\bentry\s*->\s*(\w+)\s*\(', raw)))
assert entry_calls == ['registerController', 'registeredWrites', 'withdrawController'], entry_calls
for name in entry_calls:
    assert 'public' in provider_access.get(name, set()), (
        "IOQcomDispCC calls the entry's %s(), which the shipped header does not "
        "make public: the harness struct would hide that and the kernel build "
        "would refuse it" % name)
# And the cross-controller access prerequisite is the one thing this backend
# declares but cannot verify alone: it must stay a declaration, not a probe.
assert 'registerWrites' not in [n for n in entry_calls]
# C6-02 narrowed the card's structural claim instead of dropping it, and C5-02
# narrowed it once more in the other direction. The view is derived exactly
# once, inside mapWindow; the file holds exactly one device load and exactly one
# device store, each the single statement of one bounded, counted helper. A
# second dereference of either direction breaks a count below, and so does a
# second caller of the store: the one transition is the only writer.
assert raw.count('getVirtualAddress')==1, raw.count('getVirtualAddress')
assert 'fWindow.base=(const volatile uint32_t *)fWindow.map->getVirtualAddress();' in raw
assert raw.count('*(const volatile uint32_t *)')==1, raw.count('*(const volatile uint32_t *)')
assert raw.count('=*(const volatile uint32_t *)(base+offset/sizeof(uint32_t));')==1
assert raw.count('*(volatile uint32_t *)')==1, raw.count('*(volatile uint32_t *)')
assert raw.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;')==1
assert raw.count('fWriteFailures++')==1 and raw.count('fWrites++')==1
# Definition plus nine call sites: the two GDSC transitions (C5-02/C5-03),
# the three Trion PLL start writes (OPMODE, USER_CTL, MODE in C5-07), the
# C6-03 migrated branch write (0x4004), the C6-08 PLL1 handoff store, the
# C6-09 AHB RCG handoff store, and the C6-07 MDSS core GDSC hold store.
assert raw.count('writeRegister(')==10, raw.count('writeRegister(')
assert raw.count('readReg(')==0 and raw.count('writeReg(')==0   # the engine helper is the harness's
assert 'fWindow.base=NULL;' in raw                   # the view dies with the mapping
# The tallies are per start, so a zero in a ring can only mean the path did not
# run - not that it ran against an object nobody zeroed.
assert raw.count('fReads=0;')==1 and raw.count('fReadFailures=0;')==1
assert raw.count('fWrites=0;')==1 and raw.count('fWriteFailures=0;')==1
assert raw.count('mapDeviceMemoryWithIndex(0)')==1
assert raw.count('IOLockAlloc')==0          # nothing mutable after start
# One declared window, one address, one length: the C0-02 numbers, not defaults.
# The address is the header's constant and nowhere re-typed in the driver.
assert raw.count('kIOQcomDispWindowPhysical')==4   # stored, compared, and both rows
assert '0xaf00000' not in raw and '0x20000' not in raw
assert 'kIOQcomDispWindowPhysical=0x0af00000ULL' in (arm/'IOQcomDispCC.h').read_text()
assert 'kIOQcomDispWindowLength=0x20000ULL' in (arm/'IOQcomDispCC.h').read_text()
assert 'fWindow.map=provider?provider->mapDeviceMemoryWithIndex(0):NULL;' in raw
# Capability honesty is unchanged by C6-02, and for a narrower reason: the
# decode states a rate whenever every operand of the vendor formula is known,
# but this board selects P_DISP_CC_PLL0_OUT_MAIN, a clock this backend does not
# publish, so QueryRate stays unadvertised until a later card publishes it.
assert raw.count('kIOQcomCapQueryRate')==0
assert raw.count('kIOQcomCapQueryConfig')==2   # one per descriptor, both identical
# The state query is no longer a blanket refusal. The Unsupported answers that
# remain are the variant mismatch, the two GDSC boundary bits (C5-02/C5-03),
# C5-07's two PLL refusals (fsm-controlled and config-mismatch), and C5-08's
# five PLL stop refusals (3x fsm-controlled in stepHandoffPll + fsm-controlled
# and config-mismatch in stopPll).
assert raw.count('kIOReturnUnsupported')==12, raw.count('kIOReturnUnsupported')
assert raw.count('return kIOReturnUnsupported;')==11  # GDSC x4 + C5-07 x2 + C5-08 x5
assert raw.count('kIOQcomGdscHwControl) {')==2 and raw.count('kIOQcomGdscSwOverride) {')==2
assert 'detail=parent-rate-unknown' in raw and 'detail=src-invalid' in raw
assert 'detail=mode-unsupported' in raw and 'detail=update-pending' in raw
# The no-parent row is the one decode outcome this product cannot print: the
# clock table is a const literal and its only branch declares one parent, so the
# compiler deletes the test and the literal (the shipped kernel has no such
# string).  It is asserted here as source text instead - the row is what a later
# entry without parents would report, and a source edit that drops it would
# otherwise be invisible.
assert raw.count('detail=no-parent')==1
# The two opt-outs the ADT owns are read from the node, never assumed.
assert raw.count('sweet,dispcc-abi')==1
assert raw.count('sweet,dispcc-variant')==1
assert raw.count('#if defined(ARM64_BOARD_CONFIG_MH2LM)')==1
assert raw.count('#endif /* ARM64_BOARD_CONFIG_MH2LM */')==1
disp_source = re.sub(r'^#include.*\n', '', raw, flags=re.M)
# One translation unit each in the kernel, two in this harness: rename the
# file-scope enum tag and reset the `super` macro between them.
disp_source = disp_source.replace('kIOQcomLogBuf','kIOQcomDispLogBuf')
# A device load and a CPU barrier are the only engine statements replaced; the
# text of the load is asserted so the substitution cannot silently stop
# matching and leave the harness dereferencing a host address.
disp_source = disp_source.replace(
 'uint32_t observed=*(const volatile uint32_t *)(base+offset/sizeof(uint32_t));',
 'uint32_t observed=readReg((uintptr_t)base,offset);')
disp_source = disp_source.replace(
 '*(volatile uint32_t *)((uintptr_t)base+offset)=value;',
 'writeReg((uintptr_t)base,offset,value);')
disp_source = disp_source.replace('__asm__ volatile("dmb oshld" ::: "memory");','(void)0;')
disp_source = disp_source.replace('__asm__ volatile("dmb oshst" ::: "memory");','(void)0;')
assert 'uint32_t observed=readReg((uintptr_t)base,offset);' in disp_source
assert 'writeReg((uintptr_t)base,offset,value);' in disp_source
assert 'const volatile uint32_t *)(base' not in disp_source
assert 'volatile uint32_t *)((uintptr_t)base' not in disp_source
disp_source = '#undef super\n' + disp_source

tests = r'''
static unsigned writes(){unsigned n=0;for(auto&o:trace)if(o.write)++n;return n;}
static unsigned reads(){unsigned n=0;for(auto&o:trace)if(!o.write)++n;return n;}
static bool logged(const std::string&n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static unsigned counted(const std::string&n){unsigned c=0;for(auto&m:messages)if(m.find(n)!=std::string::npos)++c;return c;}
/* Physical address + offset, exactly the key readReg uses, so a case seeds the
 * same word the backend will load. */
static void setReg(uintptr_t pa,uint32_t off,uint32_t v){regs[pa+off]=v;}
static void setData(IOService*s,const char*k,const void*p,unsigned n){
 OSData*d=OSData::withBytes(p,n);assert(d);s->setProperty(k,d);d->release();
}
static IOService*bareNub(){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);return n;
}
/* The node the entry is matched against, optionally with the listing opt-in
 * the C6 image arms. */
static IOService*clockNub(bool diag=false){
 auto*n=bareNub();if(diag){uint32_t one=1;setData(n,"sweet,clock-diag",&one,4);}return n;
}
static IOQcomClockProvider*startProvider(IOService*n){
 auto*p=fixtureAlloc<IOQcomClockProvider>();assert(p->start(n));return p;
}
/* The ADT node this backend is matched against: sweet,dispcc with the ABI and
 * the variant the generator emits. Everything is a knob so a refusal can be
 * aimed at exactly one property. */
/* The minimum a controller has to be for the access walk: an identity in
 * range and the contract's three virtuals. */
struct GccStandIn : IOQcomClockController {
 uint32_t id=0;
 uint32_t clockControllerID(void)const APPLE_KEXT_OVERRIDE{return id;}
 IOReturn copyClockInfo(uint32_t,IOQcomClockInfo*)APPLE_KEXT_OVERRIDE{return kIOReturnNotFound;}
 IOReturn copyClockState(uint32_t,IOQcomClockState*)APPLE_KEXT_OVERRIDE{return kIOReturnUnsupported;}
};
static IOService*dispNub(uint32_t variant=0x8150,bool abi=true,bool haveVariant=true,
 unsigned abiLength=4,uint32_t abiValue=1){
 dispccNub=true;
 auto*n=fixtureAlloc<IOService>();
 if(abi){setData(n,"sweet,dispcc-abi",&abiValue,abiLength);}
 if(haveVariant)setData(n,"sweet,dispcc-variant",&variant,4);
 return n;
}
/* A registered controller for the block DISPCC's registers depend on. The
 * admission walk only needs it to exist; nothing here describes a clock or
 * touches hardware, and no case enables anything through it. */
static IOQcomClockController*gccStandIn(IOQcomClockProvider*p){
 auto*c=fixtureAlloc<GccStandIn>();c->id=kIOQcomCCGCC;
 assert(p->registerController(c)==kIOReturnSuccess);return c;
}
static IOQcomDispCC*startDisp(IOService*n){auto*d=fixtureAlloc<IOQcomDispCC>();assert(d->start(n));return d;}

int main(){
 assert(writes()==0&&reads()==0&&regs.empty());

 /* -- identity refusals come before the window is even asked for ------ */
 struct {const char*detail;uint32_t variant;bool abi;bool haveVariant;unsigned abiLength;uint32_t abiValue;} bad[]={
  {"detail=missing-dispcc-abi",0x8150,false,true,4,1},
  {"detail=missing-dispcc-abi",0x8150,true,true,3,1},
  {"detail=missing-dispcc-abi",0x8150,true,true,4,2},
  {"detail=missing-variant",   0x8150,true,false,4,1},
  {"detail=variant-mismatch observed=0x8151 required=0x8150",0x8151,true,true,4,1},
 };
 for(auto&c:bad){
  messages.clear();mapCalls.clear();
  auto*n=dispNub(c.variant,c.abi,c.haveVariant,c.abiLength,c.abiValue);
  auto*d=fixtureAlloc<IOQcomDispCC>();
  assert(!d->start(n));
  assert(logged(c.detail));
  assert(counted("phase=register result=")==1);
  assert(logged("planID=C6 resource=dispcc phase=register result="));
  /* an identity this driver does not know is not a reason to map first */
  assert(mapCalls.empty());
  assert(!logged("phase=map"));
  assert(!logged("phase=access")&&!logged("phase=clock"));
  assert(!d->fMapped&&d->fWindow.map==nullptr);
  d->release();n->release();assert(!live&&!liveMaps);
 }

 /* -- window refusals: absent, translated elsewhere, or short ---------- */
 {
  messages.clear();mapCalls.clear();
  missingMap=0;
  auto*n=dispNub();auto*d=fixtureAlloc<IOQcomDispCC>();
  assert(!d->start(n));
  assert(logged("phase=map result="+std::to_string(kIOReturnNotReady)+" detail=window-absent"));
  assert(mapCalls.size()==1&&mapCalls[0]==0);
  assert(!logged("phase=access")&&!logged("phase=register result=0"));
  missingMap=99;
  assert(!d->fMapped&&d->fWindow.map==nullptr);
  d->release();n->release();assert(!live&&!liveMaps);
 }
 {
  messages.clear();mapCalls.clear();
  badMap=0;
  auto*n=dispNub();auto*d=fixtureAlloc<IOQcomDispCC>();
  assert(!d->start(n));
  assert(logged("detail=address-mismatch observed=0xaf00004 required=0xaf00000"));
  assert(!logged("phase=register result=0"));
  badMap=99;
  assert(!d->fMapped&&d->fWindow.map==nullptr);
  d->release();n->release();assert(!live&&!liveMaps);
 }
 {
  messages.clear();mapCalls.clear();
  /* the minimum tree maps one page of the RSCC window; the card's resource is
   * the whole declared 0x20000, so a short mapping is refused, not rounded. */
  dispccLength=0x3000;
  auto*n=dispNub();auto*d=fixtureAlloc<IOQcomDispCC>();
  assert(!d->start(n));
  assert(logged("detail=length-short observed=0x3000 required=0x20000"));
  assert(!logged("phase=register result=0"));
  dispccLength=0x20000;
  assert(!d->fMapped&&d->fWindow.map==nullptr);
  d->release();n->release();assert(!live&&!liveMaps);
 }

 /* -- the entry is a separate IOService: wait bounded, then say so ---- */
 {
  messages.clear();mapCalls.clear();
  uint64_t before=fakeTicks;
  auto*n=dispNub();auto*d=fixtureAlloc<IOQcomDispCC>();
  assert(!d->start(n));
  assert(logged("phase=register result="+std::to_string(kIOReturnNotReady)+" detail=provider-absent"));
  /* 200 tries of 5 ms, and not one millisecond more: the wait is a budget, not
   * a policy of retrying until something appears */
  assert(fakeTicks-before==200u*5u*1000u);
  assert(!logged("phase=register result=0")&&!logged("phase=clock"));
  assert(!d->fMapped&&d->fWindow.map==nullptr);
  d->release();n->release();assert(!live&&!liveMaps);
 }

 /* -- accepted: two descriptors, no write, no read, and a released map - */
 {
  messages.clear();mapCalls.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*n=dispNub();auto*d=startDisp(n);
  assert(mapCalls.size()==1&&mapCalls[0]==0);
  assert(logged("planID=C6 resource=dispcc phase=map result=0 physical=0xaf00000 length=0x20000 view=1"));
  assert(logged("planID=C6 resource=dispcc phase=access result=0 declared=cc1:0x0 bit=0x2 gate=admission"));
  /* domain=0, not domain=0x0: the driver prints %#x, and C prints a plain 0 for
   * zero, so the ring cannot contain a zero with a 0x prefix. */
  assert(logged("planID=C6 resource=cc2:0x1 consumer=dispcc phase=clock kind=1 halt=1 caps=0x1 "
                "parents=1 domain=0 access=0x2 offset=0x200c pinned=1"));
  assert(logged("planID=C6 resource=cc2:0x2 consumer=dispcc phase=clock kind=2 halt=2 caps=0x1 "
                "parents=4 domain=0x1 access=0x2 offset=0x20c8 pinned=0"));
  assert(logged("planID=C6 resource=dispcc phase=register result=0 controller=cc2:0x0 clocks=2 writes=0"));
  /* the completion row is the last C6 row of the pass */
  long last=-1;for(size_t i=0;i<messages.size();i++)if(messages[i].find("planID=C6")!=std::string::npos)last=(long)i;
  assert(messages[last].find("phase=register result=0")!=std::string::npos);
  /* and the whole pass touched no register at all, on either side */
  assert(writes()==0&&reads()==0&&regs.empty());
  assert(!logged("result=failed"));
  assert(d->fMapped&&d->fWindow.map!=nullptr&&d->fRegistered);
  IOMemoryMap*m=d->fWindow.map;
  d->stop(n);
  assert(logged("planID=C6 resource=dispcc phase=stop result=0 released=1 withdrawn=1"));
  assert(d->fWindow.map==nullptr&&!d->fMapped&&!d->fRegistered);
  /* the mapping object itself is gone, not merely forgotten */
  assert(liveMaps==0);
  (void)m;
  /* a second stop is a no-op, and free() leaves nothing behind */
  d->stop(n);
  assert(logged("phase=stop result=0 released=0 withdrawn=0"));
  d->release();n->release();
  p->stop(pn);p->release();pn->release();
  dispccNub=false;
  assert(!live&&!liveMaps&&!logged("result=failed"));
 }

 /* -- the descriptors are what admission sees, and it is not lenient -- */
 {
  messages.clear();
  auto*pn=clockNub(true);auto*p=startProvider(pn);
  auto*n=dispNub();auto*d=startDisp(n);
  IOQcomClockInfo info;uint32_t reason=kIOQcomDepReady;
  /* without the block controller the resource is refused for its access
   * prerequisite, and the row is the provider's, not this backend's */
  IOReturn r=p->admit(d,kIOQcomDispMdp,"c6-test",&info,&reason,false);
  assert(r==kIOReturnNotReady&&reason==kIOQcomDepAccess);
  assert(logged("phase=admit result="+std::to_string(kIOReturnNotReady)+" detail=access-absent"));
  /* with it registered the access half passes, and the walk stops exactly
   * where this candidate cannot go yet: no domain owner exists for C6-01 */
  auto*g=gccStandIn(p);
  messages.clear();reason=kIOQcomDepReady;
  assert(p->admit(d,kIOQcomDispMdp,"c6-test",&info,&reason,false)==kIOReturnSuccess);
  assert(reason==kIOQcomDepReady);
  assert(info.kind==kIOQcomClockBranch&&info.capabilities==kIOQcomCapQueryConfig);
  assert(info.pinned&&info.possibleCount==1&&info.possible[0].source==kIOQcomSourceLocal);
  assert(info.possible[0].controller==kIOQcomCCDispCC&&info.possible[0].localID==kIOQcomDispMdpSrc);
  /* requirements=true admits the branch: it is structurally complete and its
   * GCC dependency is present. The walk is structural - it proves each Local
   * parent exists, is well formed and is not a cycle - and it does not re-judge
   * the parent's domain, so the branch's admission is not the place the domain
   * gate shows up. Asking for the RCG itself is, and that is the verdict C6-02
   * and C6-03 have to respect instead of assuming the pair is ready. */
  reason=kIOQcomDepReady;
  assert(p->admit(d,kIOQcomDispMdp,"c6-test",&info,&reason,true)==kIOReturnSuccess);
  assert(reason==kIOQcomDepReady);
  reason=kIOQcomDepReady;
  assert(p->admit(d,kIOQcomDispMdpSrc,"c6-test",&info,&reason,true)==kIOReturnNotReady);
  assert(reason==kIOQcomDepDomain);
  assert(logged("detail=domain-absent domain=0x1"));
  /* the RCG declares the ceiling corners the vendor table names, and the rate
   * it cannot decode is not offered */
  IOQcomClockInfo src;reason=kIOQcomDepReady;
  assert(p->admit(d,kIOQcomDispMdpSrc,"c6-test",&src,&reason,false)==kIOReturnSuccess);
  assert(src.kind==kIOQcomClockRCG&&src.domain==kIOQcomDomainCX);
  assert(src.cornerMaxHz[0]==19200000ull&&src.cornerMaxHz[1]==171428571ull&&
         src.cornerMaxHz[2]==300000000ull);
  assert((src.capabilities&kIOQcomCapQueryRate)==0);
  assert(src.possibleCount==4);
  assert(src.possible[0].source==kIOQcomSourceXO&&src.possible[0].localID==0);
  /* the three PLL selectors carry no controller: they are RCG parent-map
   * entries, and claiming one as a clock identity would invent an edge */
  for(unsigned i=1;i<4;i++){
   assert(src.possible[i].source==kIOQcomSourceUnknown);
   assert(src.possible[i].controller==0);
  }
  /* The two registers the C6-02 decode reads, seeded with the values this
   * board's own display node read in the 0156-1 ring while it admitted the MDP
   * branch: CBCR 0x200c = 0x221 (enable set, CLK_OFF clear) and the source's
   * CMD/CFG = 0x0/0x100107 (selector 1 = PLL0 main, hidden divider 7, mode 0).
   * The fixture does not invent a configuration: it replays the device. */
  setReg(0x0af00000,0x200c,0x221);
  setReg(0x0af00000,0x20c8,0x0);
  setReg(0x0af00000,0x20cc,0x100107);
  /* unknown local IDs are refused, never defaulted */
  IOQcomClockState state;
  assert(d->copyClockInfo(3,&src)==kIOReturnNotFound);
  assert(d->copyClockState(3,&state)==kIOReturnNotFound);
  char name[48];assert(d->copyClockName(kIOQcomDispMdpSrc,name,sizeof name));
  assert(std::string(name)=="disp_cc_mdss_mdp_clk_src");
  assert(!d->copyClockName(9,name,sizeof name));

  /* -- C6-02: the decode, read-only, and no rate it cannot justify ------- */
  {
   messages.clear();
   unsigned r0=d->registerReads();
   IOQcomClockState branch;
   assert(d->copyClockState(kIOQcomDispMdp,&branch)==kIOReturnSuccess);
   /* The branch decode read its own CBCR and its declared source's CMD/CFG -
    * the two registers, three loads, and nothing else. */
   assert(d->registerReads()-r0==3u);
   assert(branch.raw[0]==0x221u);
   assert(branch.enableBit&&!branch.clockOffBit);
   /* halt_check is BRANCH_HALT for this clock, so bit 31 is the hardware's own
    * answer and the decoder may trust it; a voted branch would not be. */
   assert(branch.haltTrusted);
   assert(branch.selected.source==kIOQcomSourceLocal);
   assert(branch.selected.controller==kIOQcomCCDispCC&&branch.selected.localID==kIOQcomDispMdpSrc);
   /* Selector 1 is P_DISP_CC_PLL0_OUT_MAIN: a clock this backend does not
    * publish, so the rate is Unknown, zero, and said out loud with the raw
    * fields a later card would need. Inventing a PLL rate here would be the
    * one thing the shared constraints forbid outright. */
   assert(!branch.rateKnown&&branch.configuredHz==0);
   assert(logged("planID=C6 resource=cc2:0x1 phase=decode result=0 detail=parent-rate-unknown "
                 "enable=1 off=0 raw=0x221 src-sel=1 src-div=7 hz=0 known=0"));

   IOQcomClockState rcg;
   r0=d->registerReads();
   assert(d->copyClockState(kIOQcomDispMdpSrc,&rcg)==kIOReturnSuccess);
   assert(d->registerReads()-r0==2u);
   assert(rcg.raw[0]==0x0u&&rcg.raw[1]==0x100107u);
   /* CMD is 0 in the device's own read: no update pending, no ROOT_OFF, and
    * ROOT_EN clear. The RCG's enable is ROOT_EN (CMD bit 1), the branch's is
    * CBCR bit 0 - different registers, and the decode keeps them apart. */
   assert(!rcg.updatePending&&!rcg.rootOff&&!rcg.enableBit);
   /* clk_rcg2 has no branch halt status: ROOT_OFF is not a halt poll */
   assert(!rcg.haltTrusted);
   /* hid_width 5 and a configured 7: clk_rcg2_calc_rate divides by hid+1, so
    * the field is 8 when doubled - and the vendor formula is parent*2/8. */
   assert(rcg.divX2==8u);
   assert(rcg.selected.source==kIOQcomSourceUnknown&&rcg.selected.localID==1);
   assert(!rcg.rateKnown&&rcg.configuredHz==0);
   assert(logged("planID=C6 resource=cc2:0x2 phase=decode result=0 detail=parent-rate-unknown "
                 "sel=1 div=7 raw=0,0x100107 known=0"));

   /* The one rate this backend can state: a source selected from bi_tcxo.
    * Divider 7 is 19200000*2/8 = 4.8 MHz, and divider 0 means no division at
    * all (clk_rcg2_calc_rate only divides when the field is non-zero), which is
    * why divX2 is 0 rather than 2 there. */
   setReg(0x0af00000,0x20cc,0x00000007);
   assert(d->copyClockState(kIOQcomDispMdpSrc,&rcg)==kIOReturnSuccess);
   assert(rcg.selected.source==kIOQcomSourceXO&&rcg.rateKnown);
   assert(rcg.divX2==8u&&rcg.configuredHz==4800000ull);
   assert(logged("detail=configured sel=0 div=7 div2=8 hz=4800000 raw=0,0x7 known=1"));
   setReg(0x0af00000,0x20cc,0x00000000);
   assert(d->copyClockState(kIOQcomDispMdpSrc,&rcg)==kIOReturnSuccess);
   assert(rcg.rateKnown&&rcg.divX2==0u&&rcg.configuredHz==19200000ull);

   /* And the branch follows its source instead of assuming it: same registers,
    * a source now on XO, so the branch's rate is the source's - not a constant
    * this file could have hardcoded. */
   setReg(0x0af00000,0x20cc,0x00000007);
   assert(d->copyClockState(kIOQcomDispMdp,&branch)==kIOReturnSuccess);
   assert(branch.rateKnown&&branch.configuredHz==4800000ull);
   assert(logged("resource=cc2:0x1 phase=decode result=0 detail=configured enable=1 off=0 "
                 "raw=0x221 src-sel=0 src-div=7 hz=4800000 known=1"));

   /* CMD_UPDATE still propagating: the divider in CFG is not the rate the
    * source is running at yet, so no rate is reported for it. */
   setReg(0x0af00000,0x20c8,0x00000001);
   assert(d->copyClockState(kIOQcomDispMdpSrc,&rcg)==kIOReturnSuccess);
   assert(rcg.updatePending&&!rcg.rateKnown&&rcg.configuredHz==0);
   assert(logged("detail=update-pending sel=0 div=7 raw=0x1,0x7 known=0"));
   setReg(0x0af00000,0x20c8,0x00000000);

   /* A non-zero mode field on an mnd_width 0 RCG is a configuration this
    * descriptor does not describe: refused, not reinterpreted. */
   setReg(0x0af00000,0x20cc,(1u<<12)|0x7u);
   assert(d->copyClockState(kIOQcomDispMdpSrc,&rcg)==kIOReturnBadArgument);
   assert(logged("detail=mode-unsupported mode=1 raw=0,0x1007"));
   assert(!rcg.rateKnown&&rcg.configuredHz==0);

   /* Selector 2 is not in disp_cc_parent_map_5 at all. The refusal names the
    * selector it saw instead of defaulting to a parent. */
   setReg(0x0af00000,0x20cc,0x00000207u);
   assert(d->copyClockState(kIOQcomDispMdpSrc,&rcg)==kIOReturnBadArgument);
   assert(logged("detail=src-invalid sel=2 raw=0,0x207"));
   assert(rcg.selected.localID==2&&!rcg.rateKnown);

   /* No validated window means no decode: NotReady, and not one load. */
   setReg(0x0af00000,0x20cc,0x100107u);
   IOMemoryMap*savedMap=d->fWindow.map;
   const volatile uint32_t*savedBase=d->fWindow.base;
   unsigned r1=d->registerReads();
   d->fWindow.base=nullptr;
   assert(d->copyClockState(kIOQcomDispMdp,&branch)==kIOReturnNotReady);
   assert(d->registerReads()==r1);
   assert(logged("planID=C6 resource=cc2:0x1 phase=query result="+
                 std::to_string(kIOReturnNotReady)+" detail=window-absent"));
   d->fWindow.base=savedBase;
   assert(d->fWindow.map==savedMap);

   /* The bound is the only new attack surface the card adds, so it is
    * exercised directly: an unaligned offset and the word past the last one are
    * refused, and a refusal never overwrites the caller's value with a zero. */
   setReg(0x0af00000,0x1ffc,0x5a5a5a5au);
   uint32_t v=0xdeadbeefu,ok=0;
   unsigned fails=d->registerReadFailures();
   assert(d->readRegister(0x1ffc,&ok)&&ok==0x5a5a5a5au);
   /* 0x200e is well inside the window and merely unaligned: the bound alone
    * would accept it, so this is the case that proves the alignment gate is
    * the thing refusing. */
   assert(!d->readRegister(0x200e,&v)&&v==0xdeadbeefu);
   assert(!d->readRegister(0x20000,&v)&&v==0xdeadbeefu);
   assert(d->registerReadFailures()==fails+2u);
   /* and the whole decode above stored nothing, on either side */
   assert(writes()==0);
   setReg(0x0af00000,0x20c8,0x0);
   setReg(0x0af00000,0x20cc,0x100107);
  }


  /* the opt-in listing prints this backend once the entry is up, and the row
   * is the device's C6 evidence that the RCG cannot be reached without a
   * domain owner */
  messages.clear();
  fireDelayed();
  /* The listing names each clock the way copyClockName spells it, and its
   * deps column is the runtime verdict on the pair: the branch is structurally
   * ready, the RCG is not. Those two rows are what the C6-01 boot has to match
   * on the device. */
  assert(logged("planID=C1 resource=cc2:0x1 consumer=disp_cc_mdss_mdp_clk"));
  assert(logged("planID=C1 resource=cc2:0x2 consumer=disp_cc_mdss_mdp_clk_src"));
  /* The C6-01 listing reported state=-536870201 (Unsupported) for both. With
   * the decode in place the state column is a real answer, while the deps
   * column still refuses the RCG for the domain this candidate does not own:
   * the two columns are independent verdicts and the device has to show both. */
  assert(counted("state="+std::to_string(kIOReturnUnsupported))==0);
  assert(logged("phase=diag result=0 info=0 state=0 deps="+std::to_string(kIOReturnNotReady)+
                " depReason=domain-absent"));
  assert(!logged("detail=src-invalid")&&!logged("detail=register-read-failed"));
  assert(logged("phase=diag-done result=0 detail=zero-writes votes=0 writes=0"));
  assert(!logged("result=failed"));

  d->stop(n);
  p->withdrawController(g);
  g->release();			/* the fixture's own reference to the stand-in */
  d->release();n->release();
  p->stop(pn);p->release();pn->release();
  dispccNub=false;
  assert(!live&&!liveMaps);
 }
 printf("PASS: actual C6-02 DISPCC backend; ADT-matched identity (abi/variant) refused "
        "before the window is asked for, absent/address/short window refusals with clean "
        "unmapping, the bounded entry wait, two published descriptors, one declaration row "
        "for the GCC access prerequisite enforced by the provider's own admission walk, "
        "the domain requirement refused rather than reported ready, the C6-02 decode against "
        "the device's own register values, an unstated rate left unstated, the refusal of a "
        "bad selector or mode, and the read bound - with the single store helper that C5-02 "
        "adds pinned to one statement of one counted function, and no other write path\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-dispcc-') as temp:
    cpp = Path(temp)/'test.cpp'
    cpp.write_text(prelude+extra+header+disp_door_header+disp_pll_door_header+disp_rcg_door_header+disp_domain_door_header+disp_header+provider+disp_door_source+disp_pll_door_source+disp_rcg_door_source+disp_domain_door_source+disp_source+tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-dispcc-kept.cpp').write_text(cpp.read_text())
    binary = Path(temp)/'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '')+':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '')+':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)