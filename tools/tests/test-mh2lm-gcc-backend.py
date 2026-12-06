#!/usr/bin/env python3
"""Actual C2-01/C2-02/C2-08/C2-06 GCC backend against contract-only MMIO fixtures.
Only OS allocation/locking/thread-call primitives and the device memory backing
store are fixtures: the shipped IOQcomGCC backend is compiled as written, with
its two register accessors routed to the fixture register file. The structural
checks pin the source to one load and one barriered store, and the functional
cases prove that the default (gate absent) image still performs zero writes
while the C2-08 candidate stores, measures, restores and settles its ledger.
Usage: test-mh2lm-gcc-backend.py EXTRACTED_XNU
"""
from pathlib import Path
from math import gcd as _gcd
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
# Reuse the display-service primitives and every C1 provider fixture patch by
# executing the clock provider test up to the point where it reads the tree.
existing = Path(__file__).with_name('test-mh2lm-clock-provider.py')
ns = {'__file__': str(existing), '__name__': 'gcc_fixture', '__doc__': ''}
exec(compile(existing.read_text().split('arm = Path(sys.argv[1])')[0], str(existing), 'exec'), ns)

prelude = ns['prelude']
extra = ns['extra']

# The diagnostic entry is a 5 s delayed thread call on the device. The fixture
# queues it so a case can register a backend first and then run the listing,
# which is the ordering the delay exists for.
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
assert 'delayedCalls' in extra

# C2-08 needs a device model for the debug counter: the fixture reads of the
# measurement status register can be computed from the register file, exactly
# as the clock's own edges would be.
prelude = prelude.replace('static uint32_t readReg(uintptr_t b,uint32_t o){',
 'static std::function<uint32_t(uintptr_t,uint32_t)> gccMeasureHook;\n'
 '/* Device model for the two restore subtleties: a branch CBCR reports its\n'
 ' * halt status one read after the disable that cleared it (0127 read back\n'
 ' * 0x0 for a stored 0x80000000), and a register can hold a wrong config bit. */\n'
 'static bool gccHaltLag=false,gccNeighbourShift=false,gccDisableNeighbourShift=false;\n'
 '/* a store withdrew an enable: a never-halting branch can be modelled only\n'
 ' * after the driver itself disabled it, never on the first read of a run */\n'
 'static bool gccDisableStored=false;\n'
 'static std::map<uintptr_t,bool> gccHaltPending;\n'
 '/* C2-07: how many stores the NPU BCR word has taken, so a knob can make the\n'
 ' * pulse itself - and not the baseline read - the thing that changed. */\n'
 'static unsigned gccResetStores;\n'
 'static uintptr_t gccDriftPA=0;\n'
 'static uint32_t gccDriftBits=0;\n'
 'static uint32_t readReg(uintptr_t b,uint32_t o){')
# C5-04 needs the one device behaviour the divider write depends on: the block
# clears CMD_UPDATE a read or two after the store that raised it. Without this
# model the update bit would stay set forever and the pass would report a
# timeout, which is a true statement about a device that does not exist.
_anchor = 'static uint32_t readReg(uintptr_t b,uint32_t o){'
assert prelude.count(_anchor) == 1
prelude = prelude.replace(_anchor, '''/* C5-04 device model: reads left before the divider block drops CMD_UPDATE, a
 * block that never drops it, and a block that ignores the field it was given. */
static unsigned gccRateUpdatePolls=0;
static bool gccRateUpdateStuck=false,gccRateCfgIgnored=false,gccRateStrayBit=false;
''' + _anchor)
_write_anchor = '''static void writeReg(uintptr_t b,uint32_t o,uint32_t v){'''
prelude = prelude.replace(_write_anchor, _write_anchor + '''
 if(b==0x00133000u&&o==0x014u&&gccRateCfgIgnored)v=regs[b+o];	/* field not taken */
 /* C5-05: the word comes back carrying a bit the driver does not own. The store
  * is a read-modify-write over three fields, so a device that keeps a fourth one
  * is a device this driver must not claim to have written whole. */
 if(b==0x00133000u&&o==0x014u&&gccRateStrayBit)v|=0x10000u;
 if(b==0x00133000u&&o==0x010u&&(v&1u)&&!gccRateUpdateStuck)gccRateUpdatePolls=2;''')
prelude = prelude.replace('''static void writeReg(uintptr_t b,uint32_t o,uint32_t v){''',
 '''static void writeReg(uintptr_t b,uint32_t o,uint32_t v){
  /* Disabling a branch arms one lagging halt status: the 0127 ring read back
     0x0 from GCC_DEBUG_CBCR although 0x80000000 had been stored. */
  {uintptr_t pa=b+o;
   if(gccHaltLag&&(pa==0x00143008u||pa==0x00162008u)&&!(v&1u))gccHaltPending[pa]=true;
   /* A write that also moves a neighbour: the C2-03 proof must notice. */
   if(gccNeighbourShift&&pa==0x00133008u&&(v&1u))regs[0x00133014u]^=0x10u;
   /* The same trick for the disable store: a way for the C2-04 neighbour proof
      to see a change the cleared enable bit alone would not explain. */
   if(gccDisableNeighbourShift&&pa==0x00133008u&&!(v&1u))regs[0x00133014u]^=0x10u;
   /* remember that the BCR word took a store, for the C2-07 model */
   if(pa==0x0014d000u)++gccResetStores;
   /* remember that an enable was withdrawn, for the never-halts model */
   if(pa==0x00133008u&&!(v&1u))gccDisableStored=true;}''')
# The injection point moved once already: the shared prelude grew a generic
# read-back model between the register file and the counter decode, and anchoring
# on the old sentence turned this patch into a silent no-op - every case still
# ran, just against a device model that was never asked. Anchor on the read-back
# line itself and assert the wired call, not merely that the name exists.
_anchor = 'if(readbackModel)readbackModel(b+o,&v);'
assert prelude.count(_anchor) == 1
prelude = prelude.replace(_anchor, _anchor+'''
 if(gccDriftPA&&b+o==gccDriftPA)v^=gccDriftBits;	/* a configuration bit stuck */
 if(gccHaltPending[b+o]){gccHaltPending[b+o]=false;v&=~0x80000000u;}	/* halt status still clearing */
 if(gccRateUpdatePolls&&b+o==0x00133010u){	/* the divider block finishes late */
  if(--gccRateUpdatePolls==0){regs[b+o]&=~1u;v&=~1u;}}
 if(gccMeasureHook)v=gccMeasureHook(b+o,v);''')
assert 'if(gccMeasureHook)v=gccMeasureHook(b+o,v);' in prelude
assert 'gccHaltPending[b+o]' in prelude and 'gccRateUpdatePolls' in prelude

# The GCC backend maps four consecutive ADT windows; the fixture provides a
# host-backed page per window and knobs for the four start-time refusals.
prelude = prelude.replace('static std::vector<unsigned> mapCalls;',
'''static std::vector<unsigned> mapCalls;
using IOPhysicalAddress=uint64_t;using IOVirtualAddress=uintptr_t;using IOByteCount=uint64_t;
/* C2-06: the fifth page is the NPU block the probe may map. It stays outside
   the four the ADT always carries, so gccMemoryCount decides whether the nub
   can satisfy it. */
static constexpr uintptr_t gccBases[5]={0x0010b000,0x00133000,0x00143000,0x00162000,0x0014d000};
static constexpr size_t gccLengths[5]={0x1000,0x1000,0x1000,0x1000,0x1000};
static bool gccMode=true;
static unsigned gccMemoryCount=4,gccAbsentIndex=99,gccWrongPA=99,gccShortLen=99,gccNoBase=99;''')
prelude = prelude.replace('int getResources(){return 0;}IOMemoryMap*mapDeviceMemoryWithIndex(unsigned i){',
'''int getResources(){return 0;}IOMemoryMap*mapDeviceMemoryWithIndex(unsigned i){
 if(gccMode){mapCalls.push_back(i);
  if(i>=gccMemoryCount||i==gccAbsentIndex)return nullptr;
  auto*g=new IOMemoryMap(i);
  g->customPA=gccBases[i]+(i==gccWrongPA?4:0);
  g->customSize=gccLengths[i]-(i==gccShortLen?1:0);
  return g;}''')
prelude = prelude.replace('uintptr_t getVirtualAddress(){return customPA?customPA:bases[index];}',
'uintptr_t getVirtualAddress(){if(gccMode&&index==gccNoBase)return 0;return customPA?customPA:bases[index];}')
assert 'gccMemoryCount' in prelude

# The measurement candidate bounds its counter poll with IODelay; the fixture
# records the call so a timeout case can prove the loop is bounded.
prelude += '''
/* The device boots at log level 0, so DEBUG rows never reach the ring: model that. */
#define SWEET_LOG_DEBUG(...) ((void)0)
static unsigned gccDelayCalls;
static void IODelay(unsigned us){(void)us;++gccDelayCalls;}
'''

arm = Path(sys.argv[1]).resolve()/'iokit/Kernel/arm'
lease_door_header = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.h').read_text(), flags=re.M)
lease_door_source = re.sub(r'^#include.*\n', '', (arm/'SweetClockLeaseDoor.cpp').read_text(), flags=re.M)
header = lease_door_header + '\n' + re.sub(r'^#include.*\n', '', (arm/'IOQcomClock.h').read_text(), flags=re.M)
gcc_header = re.sub(r'^#include.*\n', '', (arm/'IOQcomGCC.h').read_text(), flags=re.M)
# The contract classes keep their members implicitly private; the harness seeds
# windows and inspects counters, so it widens access by type, not by macro.
header = header.replace('class IOQcomClockHandle : public OSObject {',
                        'struct IOQcomClockHandle : public OSObject {')
header = header.replace('class IOQcomClockProvider : public IOService {',
                        'struct IOQcomClockProvider : public IOService {')
gcc_header = gcc_header.replace('class IOQcomGCC : public IOQcomClockController {',
                                'struct IOQcomGCC : public IOQcomClockController {')
assert 'struct IOQcomGCC' in gcc_header

provider = lease_door_source + '\n' + re.sub(r'^#include.*\n', '', (arm/'IOQcomClock.cpp').read_text(), flags=re.M)
raw = (arm/'IOQcomGCC.cpp').read_text()
# Structural evidence: exactly one device memory load and exactly one store,
# both inside their accessor, and the store sits between its barriers in the
# order the driver contract requires.
assert raw.count('*(volatile uint32_t *)')==2, raw.count('*(volatile uint32_t *)')
assert raw.count('=*(volatile uint32_t *)(w.base+offset);')==1
assert raw.count('*(volatile uint32_t *)(w.base+offset)=value;')==1
assert '''		__asm__ volatile("dmb oshst" ::: "memory");
		*(volatile uint32_t *)(w.base+offset)=value;
		__asm__ volatile("dsb osh" ::: "memory");''' in raw
assert raw.count('__asm__ volatile("dmb oshld" ::: "memory");')==1
assert raw.count('__asm__ volatile("dmb oshst" ::: "memory");')==1
assert raw.count('__asm__ volatile("dsb osh" ::: "memory");')==1
assert raw.count('#if defined(ARM64_BOARD_CONFIG_MH2LM)')==1
assert raw.count('#endif /* ARM64_BOARD_CONFIG_MH2LM */')==1
# The measurement candidate is opt-in: the gate property is the only way in.
assert raw.count('sweet,clock-measure')==1
assert raw.count('sweet,clock-gate')==1
# C2-04 adds exactly one more opt-in, and it is never read on its own.
assert raw.count('sweet,clock-disable')==1
assert 'fMeasureEnabled' in raw and 'fGateEnabled' in raw and 'gate-enable' in raw
assert 'fDisableEnabled' in raw and 'disableClocks' in raw
# C2-05 adds the sharing opt-in, which is never read on its own either: it
# refuses at start unless the enable it shares and the disable that ends the
# shared demand are armed too.
assert raw.count('sweet,clock-share')==1
assert 'fShareEnabled' in raw and 'shareClocks' in raw
# The retraction withdraws the enable bit and nothing else, and it stays the
# only writer: the two cards enter it with their own token, consumer and stage
# name, and no other call site exists.
assert raw.count('saved&~kGccBranchEnable')==1
assert raw.count('IOQcomGCC::retractBranch(')==1
assert raw.count('retractBranch(fGateToken,"sweetclock-disable","disable")')==1
assert raw.count('retractBranch(lastToken,gccShareConsumers[kIOQcomGccShareConsumers-1],"share-disable")')==1
assert raw.count('retractBranch(')==3
gcc_source = re.sub(r'^#include.*\n', '', raw, flags=re.M)
# CPU barriers and actual MMIO are the only replaced engine statements.
gcc_source = gcc_source.replace('observed=*(volatile uint32_t *)(w.base+offset);',
                                'observed=readReg(w.base,offset);')
gcc_source = gcc_source.replace('*(volatile uint32_t *)(w.base+offset)=value;',
                                'writeReg(w.base,offset,value);')
gcc_source = gcc_source.replace('__asm__ volatile("dmb oshld" ::: "memory");','(void)0;')
gcc_source = gcc_source.replace('__asm__ volatile("dmb oshst" ::: "memory");','(void)0;')
gcc_source = gcc_source.replace('__asm__ volatile("dsb osh" ::: "memory");','(void)0;')
# Two translation units in the kernel, one in this harness: rename the shared
# file-scope enum tag and reset the `super` macro between them.
gcc_source = gcc_source.replace('kIOQcomLogBuf', 'kIOQcomGccLogBuf')
gcc_source = '#undef super\n' + gcc_source
assert 'readReg(w.base,offset)' in gcc_source and 'volatile uint32_t *)' not in gcc_source

tests = r'''
static unsigned writes(){unsigned n=0;for(auto&o:trace)if(o.write)++n;return n;}
static bool logged(const std::string&n){for(auto&m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
static unsigned counted(const std::string&n){unsigned c=0;for(auto&m:messages)if(m.find(n)!=std::string::npos)++c;return c;}
/* Row order is evidence here: the card's claim is that nothing is stored while a
 * non-last holder lets go, so the tests compare positions, not just presence. */
static long rowAt(const std::string&n){for(size_t i=0;i<messages.size();i++)
 if(messages[i].find(n)!=std::string::npos)return (long)i;return -1;}
static void setData(IOService*s,const char*k,const void*p,unsigned n){
 OSData*d=OSData::withBytes(p,n);assert(d);s->setProperty(k,d);d->release();
}
static IOService*clockNub(){
 auto*n=fixtureAlloc<IOService>();uint32_t abi=1;setData(n,"sweet,clock-abi",&abi,4);return n;
}
static IOService*gccNub(uint32_t variant=0x8150,bool abi=true,bool haveVariant=true,
 unsigned abiLength=4,unsigned measure=0,unsigned gate=0,unsigned disable=0,
 unsigned share=0,unsigned probe=0,unsigned vote=0,unsigned reset=0){
 auto*n=fixtureAlloc<IOService>();
 if(abi){uint32_t a=1;setData(n,"sweet,gcc-abi",&a,abiLength);}
 if(haveVariant)setData(n,"sweet,gcc-variant",&variant,4);
 /* measure: 0 absent, 1 enabled, 2 a value the ADT never writes, 3 a short gate */
 if(measure){uint32_t m=measure==2?2u:1u;setData(n,"sweet,clock-measure",&m,measure==3?3u:4);}
 /* gate: 0 absent, 1 enabled, 2 a value the ADT never writes, 3 a short property */
 if(gate){uint32_t g=gate==2?2u:1u;setData(n,"sweet,clock-gate",&g,gate==3?3u:4);}
 /* disable: 0 absent, 1 enabled, 2 a value the ADT never writes, 3 a short property */
 if(disable){uint32_t d=disable==2?2u:1u;setData(n,"sweet,clock-disable",&d,disable==3?3u:4);}
 /* share: 0 absent, 1 enabled, 2 a value the ADT never writes, 3 a short property */
 if(share){uint32_t h=share==2?2u:1u;setData(n,"sweet,clock-share",&h,share==3?3u:4);}
 /* probe: 0 absent, 1 enabled, 2 a value the ADT never writes, 3 a short property */
 if(probe){uint32_t v=probe==2?2u:1u;setData(n,"sweet,clock-vote-probe",&v,probe==3?3u:4);}
 /* vote: 0 absent, 1 enabled, 2 a value the ADT never writes, 3 a short property */
 if(vote){uint32_t v=vote==2?2u:1u;setData(n,"sweet,clock-vote",&v,vote==3?3u:4);}
 /* reset: 0 absent, 1 enabled, 2 a value the ADT never writes, 3 a short property */
 if(reset){uint32_t r=reset==2?2u:1u;setData(n,"sweet,clock-reset",&r,reset==3?3u:4);}
 return n;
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
static IOService*consumer(const char*name){auto*c=fixtureAlloc<IOService>();c->setName(name);return c;}
static IOReturn acquire(IOQcomClockProvider*p,IOService*c,const char*n,IOQcomClockHandle**h){
 *h=nullptr;return p->acquireClock(c,n,h);
}
static void setReg(uintptr_t pa,uint32_t off,uint32_t v){regs[pa+off]=v;}
/* The C0-03 snapshot values a real device produced, plus a PDM configure that
 * decodes to XO with no division encoded. */
static void resetGccRegs(){
 trace.clear();regs.clear();
 setReg(0x0010b000u,0x00c,0x80000001u);	/* CLK_OFF|ENABLE, inherited on */
 setReg(0x0010b000u,0x038,0x00000001u);
 setReg(0x0010b000u,0x048,0x00000001u);
 setReg(0x00133000u,0x008,0x00000001u);
 setReg(0x00133000u,0x00c,0x00000001u);
 setReg(0x00133000u,0x010,0x00000000u);	/* CMD: nothing pending */
 setReg(0x00133000u,0x014,0x00000000u);	/* CFG: sel 0 (XO), div 0 */
 setReg(0x00143000u,0x008,0x00000001u);
 setReg(0x00162000u,0x000,0x00000000u);
 setReg(0x00162000u,0x004,0x00000000u);
 setReg(0x00162000u,0x008,0x00000001u);
 /* C2-06: the NPU page as a boot leaves it - every voted branch has an empty
    vote register and the halt status says the aggregate is off. */
 setReg(0x0014d000u,0x004,0x80000000u);
 setReg(0x0014d000u,0x008,0x80000000u);
 setReg(0x0014d000u,0x00c,0x80000000u);
 setReg(0x0014d000u,0x010,0x80000000u);
}
/* C2-08/C2-03 device model knobs, declared before the reset that clears them. */
static bool gccRefStuckOff=false,gccCountStuck=false,gccGateStuckOff=false;
/* C2-04: a branch whose halt status never rises after the disable store. */
static bool gccDisableStuckRunning=false;
/* C2-06 write half: a voted branch that takes the vote and never reports the
 * aggregate up - the one failure the 500 us enable budget has to survive. */
static bool gccVoteStuckOff=false;
/* C2-06: an aggregate somebody else holds up while our own vote is clear - the
 * state the pass must refuse instead of writing a vote into it. */
static bool gccVoteHaltClear=false;
/* C2-07: the NPU BCR word. gccResetWontLatch models a block that accepts the
 * store and never reports the bit back; gccResetMovedNeighbour models a pulse
 * that reached past its own block, which the collateral re-read has to catch. */
static bool gccResetWontLatch=false,gccResetMovedNeighbour=false;
/* Off by default: the shipped fixture lets a test present any register value,
 * so a synthetic 0x0 is a legitimate input for the preconditions. A case that
 * wants the halt handshake the device performs (enable bit decides CLK_OFF)
 * asks for it, and the two behaviours then cover both refusal arms. */
static bool gccHaltFollowsEnable=false;
/* Device model knobs for the restore check. gccHaltLag makes the halt status
 * of a branch CBCR lag one read behind its disable (the 0127 ring read back
 * 0x0 with 0x80000000 stored), and gccDriftPA/gccDriftBits hold one
 * configuration bit of a register at the wrong level, which must still fail. */
static void clearKnobs(){gccMemoryCount=4;gccAbsentIndex=99;gccWrongPA=99;gccShortLen=99;gccNoBase=99;
 gccHaltLag=false;gccHaltPending.clear();gccDriftPA=0;gccDriftBits=0;
 gccRefStuckOff=false;gccCountStuck=false;gccGateStuckOff=false;gccNeighbourShift=false;
 gccDisableNeighbourShift=false;gccDisableStuckRunning=false;gccHaltFollowsEnable=false;
 gccDisableStored=false;gccVoteStuckOff=false;gccVoteHaltClear=false;
 gccResetWontLatch=false;gccResetMovedNeighbour=false;gccResetStores=0;}
/* C2-08 device model. The debug counter sees the selected source: the running
 * clock (19.2 MHz) yields four counts per loaded tick of the XO/4 reference,
 * a stopped source yields the same count on both runs, and a stuck counter
 * never raises the done bit. */
static uint32_t gccCounter(uintptr_t pa,uint32_t v){
 /* C2-07: word 0 of the NPU page is the BCR - a plain control register whose
  * stored word is what a read sees back, except in the two cases this model
  * exists for: a bit that never latches, and a pulse that moved a neighbour. */
 if(pa==0x0014d000u){if(gccResetWontLatch)return v&~1u;return v;}
 if(pa==0x0014d00cu&&gccResetMovedNeighbour&&gccResetStores)return v^0x1000u;
 if(pa==0x00143008u||pa==0x00162008u||pa==0x00133008u){
  if(pa==0x00143008u&&gccRefStuckOff)return v&~1u;	/* a branch that will not come up */
  if(pa==0x00133008u&&gccGateStuckOff)return v&~1u;	/* the C2-03 sample refusing to run */
  /* A branch CBCR's halt status follows its own enable bit on the device: a
   * running branch reports CLK_OFF=0, a disabled one reports CLK_OFF=1. The
   * disable store writes the value it read (which never carries the bit the
   * hardware owns), so this model is what makes the halt observable at all. */
  if(pa==0x00133008u){
   if(gccDisableStuckRunning&&gccDisableStored&&!(v&1u))return v&~0x80000000u;	/* never halts */
   if(gccHaltFollowsEnable){
    if(v&1u)return v&~0x80000000u;
    return v|0x80000000u;}}
  if(v&1u)return v&~0x80000000u;		/* a running branch reports CLK_OFF=0 */
  return v;
 }
 /* C2-06 write half: the voted NPU branch. A vote lifts the halt status and
  * withdrawing it raises the status again - that pair is the whole observable
  * this card has. gccVoteStuckOff is a vote that landed while the aggregate
  * stayed down. */
 if(pa==0x0014d008u){
  if(gccVoteHaltClear)return v&~0x80000000u;
  if(!(v&1u))return v|0x80000000u;
  if(gccVoteStuckOff)return v|0x80000000u;
  return v&~0x80000000u;
 }
 if(pa!=0x0016203cu)return v;
 uint32_t ctl=regs[0x00162038u];
 if(!(ctl&(1u<<20)))return 0;			/* idle until the counter is enabled */
 if(gccCountStuck)return 0;			/* done never arrives */
 uint32_t mux=regs[0x00162000u]&0x3ffu;
 uint32_t ticks=ctl&0xffffffu&~((1u<<20));
 /* the C2-03 branch is a plain XO gate, so it counts like the running sample:
  * four per loaded XO/4 tick. 0130 modelled it as the XO/4 clock itself and the
  * device refuted that (19200036 against a declared 4800000). */
 if(mux==(uint32_t)kIOQcomGccGateMux)return (1u<<25)|(uint32_t)((uint64_t)ticks*4u);
 if(mux!=(uint32_t)kIOQcomGccMeasureRunningMux)return (1u<<25)|0x40u;
 return (1u<<25)|(uint32_t)((uint64_t)ticks*4u);
}
static IOQcomGCC*startGcc(IOService*gn){
 auto*g=fixtureAlloc<IOQcomGCC>();assert(g->start(gn));return g;
}
struct Decoded {IOReturn result;IOQcomClockState state;};
static Decoded decodeSample(IOQcomGCC*g,uint32_t cmd,uint32_t cfg){
 setReg(0x00133000u,0x010,cmd);setReg(0x00133000u,0x014,cfg);
 Decoded d;memset(&d,0,sizeof d);
 d.result=g->copyClockState(kIOQcomGccSampleLocalID,&d.state);
 return d;
}

int main(){
 assert(!live&&!liveMaps);
 /* ---- start refusals: identity first, then window, then provider ---- */
 {	/* no provider object at all: nothing to match, nothing to map */
  messages.clear();mapCalls.clear();
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(nullptr));
  assert(!g->fMapped&&!g->fLock&&!g->fRegistered&&g->fReads==0);
  g->release();assert(!live&&!liveMaps&&mapCalls.empty());
 }
 {	/* absent property is the ADT default, not an opt-in */
  messages.clear();mapCalls.clear();
  auto*n=fixtureAlloc<IOService>();auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));
  assert(counted("detail=missing-gcc-abi")==1);
  assert(logged("resource=gcc phase=start result="+std::to_string(kIOReturnBadArgument)+
                " detail=missing-gcc-abi"));
  assert(!g->fMapped&&!g->fLock&&mapCalls.empty());
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* the variant is present but the opt-in flag is not */
  messages.clear();
  auto*n=fixtureAlloc<IOService>();uint32_t variant=0x8150;
  setData(n,"sweet,gcc-variant",&variant,4);
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));assert(counted("detail=missing-gcc-abi")==1);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* an abi of the wrong length is not an abi */
  messages.clear();
  auto*n=gccNub(0x8150,true,true,3);auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));assert(counted("detail=missing-gcc-abi")==1);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a zero abi is the ADT default, not an opt-in */
  messages.clear();
  auto*n=fixtureAlloc<IOService>();uint32_t abi=0,variant=0x8150;
  setData(n,"sweet,gcc-abi",&abi,4);setData(n,"sweet,gcc-variant",&variant,4);
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));assert(counted("detail=missing-gcc-abi")==1);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* abi two is somebody else's contract version */
  messages.clear();
  auto*n=fixtureAlloc<IOService>();uint32_t abi=2,variant=0x8150;
  setData(n,"sweet,gcc-abi",&abi,4);setData(n,"sweet,gcc-variant",&variant,4);
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));assert(counted("detail=missing-gcc-abi")==1);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* the opt-in is there but the SoC identity is not */
  messages.clear();
  auto*n=fixtureAlloc<IOService>();uint32_t abi=1;
  setData(n,"sweet,gcc-abi",&abi,4);
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));assert(counted("detail=missing-variant")==1);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a short variant blob cannot be trusted as an identity */
  messages.clear();
  auto*n=fixtureAlloc<IOService>();uint32_t abi=1;
  setData(n,"sweet,gcc-abi",&abi,4);setData(n,"sweet,gcc-variant","\x50\x81\0",3);
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));assert(counted("detail=missing-variant")==1);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* another SoC in the same driver must refuse, not decode */
  messages.clear();
  auto*n=gccNub(0x8250);auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(n));
  assert(logged("detail=variant-mismatch observed=0x8250 required=0x8150"));
  assert(counted("phase=start")==1);
  assert(!g->fMapped&&!g->fLock&&!g->fRegistered);
  assert(g->fReads==0&&g->fReadFailures==0&&mapCalls.empty());
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a second start on a live instance is refused, never double-mapped */
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub();clearKnobs();resetGccRegs();
  auto*g=startGcc(gn);
  unsigned calls=mapCalls.size();messages.clear();
  assert(!g->start(gn));
  assert(logged("phase=start result="+std::to_string(kIOReturnBusy)+" detail=already-started"));
  assert(mapCalls.size()==calls);	/* nothing mapped twice */
  assert(g->fMapped&&g->fRegistered);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 /* ---- window failures: each refuses start and leaves nothing mapped ---- */
 {	/* a missing device memory object is a window that does not exist */
  auto*n=gccNub();auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccAbsentIndex=3;mapCalls.clear();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x162000 phase=map result=1 detail=window-absent"));
  assert(mapCalls.size()==4);
  assert(!g->fMapped&&!g->fLock&&!g->fRegistered);
  assert(liveMaps==0);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a translated address that differs from the ADT range is not ours */
  auto*n=gccNub();auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccWrongPA=1;mapCalls.clear();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x133000 phase=map result=2 detail=address-mismatch observed=0x133004"));
  assert(mapCalls.size()==2&&liveMaps==0);
  assert(!g->fMapped&&!g->fLock);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a short window cannot cover the offsets this card reads */
  auto*n=gccNub();auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccShortLen=2;mapCalls.clear();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x143000 phase=map result=2 detail=length-short observed=0xfff required=0x1000"));
  assert(mapCalls.size()==3&&liveMaps==0);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a window with no kernel virtual base is not usable even if it maps */
  auto*n=gccNub();auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccNoBase=0;mapCalls.clear();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x10b000 phase=map result=1 detail=no-virtual-base"));
  assert(mapCalls.size()==1&&liveMaps==0);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 /* ---- C2-06 probe: one optional page, four refusals of its own ---- */
 {	/* the opt-in names a page the ADT does not carry */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,1);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();resetGccRegs();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x14d000 phase=map result=1 detail=window-absent"));
  assert(mapCalls.size()==5&&liveMaps==0);	/* four mapped, the fifth refused */
  /* the map failure comes before the snapshot: nothing was read at all */
  assert(!g->fMapped&&!g->fLock&&g->fReads==0);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* the fifth range resolves somewhere else */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,1);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccMemoryCount=5;gccWrongPA=4;resetGccRegs();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x14d000 phase=map result=2 detail=address-mismatch observed=0x14d004"));
  assert(!g->fMapped&&!g->fLock&&liveMaps==0);
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* the fifth page is too short to hold 0x4d010 */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,1);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccMemoryCount=5;gccShortLen=4;resetGccRegs();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x14d000 phase=map result=2 detail=length-short observed=0xfff required=0x1000"));
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a fifth page with no kernel base is not usable even if it maps */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,1);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccMemoryCount=5;gccNoBase=4;resetGccRegs();
  assert(!g->start(n));
  assert(logged("resource=gcc:0x14d000 phase=map result=1 detail=no-virtual-base"));
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* the property itself must be a word holding 0 or 1 */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,3);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();resetGccRegs();
  assert(!g->start(n));
  assert(counted("detail=bad-clock-vote-probe")==1);
  assert(logged("detail=bad-clock-vote-probe length=3"));
  assert(mapCalls.empty());
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a value the ADT never writes is refused as well */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,2);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();resetGccRegs();
  assert(!g->start(n));
  assert(logged("detail=bad-clock-vote-probe value=0x2"));
  assert(mapCalls.empty());
  g->release();n->release();assert(!live&&!liveMaps);
 }
 /* ---- entry absent: bounded wait, then one refusal line, no half state ---- */
 {
  auto*n=gccNub();auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();uint64_t before=fakeTicks;
  assert(!g->start(n));
  assert(logged("resource=gcc phase=start result=1 detail=provider-absent"));
  assert(fakeTicks>=before+200ull*5u*1000u);	/* 200 tries at 5 ms */
  assert(!g->fMapped&&!g->fLock&&!g->fRegistered&&liveMaps==0);
  assert(g->fReads==kIOQcomGccSnapshotCount);	/* the snapshot still happened */
  g->release();n->release();assert(!live&&!liveMaps);
 }
 /* ---- happy path: four windows, eleven snapshots, zero writes ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub();clearKnobs();resetGccRegs();
  auto*g=startGcc(gn);
  assert(g->fMapped&&g->fRegistered&&g->fLock);
  assert(g->clockControllerID()==kIOQcomCCGCC);
  assert(g->registerWrites()==0&&writes()==0);
  /* no gate, no measurement: neither opt-in leaves a row of any kind */
  assert(counted("sweetclock-gate")==0&&counted("sweetclock-measure")==0);
  assert(counted("phase=gate-check")==0&&counted("phase=measure")==0);
  assert(g->fReadFailures==0);
  /* 11 snapshot reads, then the decode walk: RCG CMD+CFG and one read per
   * branch (five branches). */
  assert(g->fReads==kIOQcomGccSnapshotCount+2+6);
  assert(g->registerReads()==g->fReads);
  assert(logged("resource=gcc:0x10b000 phase=map result=0 length=0x1000 offset=0xb000"));
  assert(logged("resource=gcc:0x133000 phase=map result=0 length=0x1000 offset=0x33000"));
  assert(logged("resource=gcc:0x143000 phase=map result=0 length=0x1000 offset=0x43000"));
  assert(logged("resource=gcc:0x162000 phase=map result=0 length=0x1000 offset=0x62000"));
  assert(logged("resource=gcc:0x10b00c phase=snapshot result=0 value=0x80000001"));
  assert(logged("resource=gcc:0x133010 phase=snapshot result=0 value=0"));
  /* the summary is emitted after the decode walk, so it counts those reads */
  assert(logged("planID=C2 resource=cc1 phase=start result=0 windows=4 snapshot=11 "
                "reads=19 writes=0 variant=0x8150"));
  assert(g->fSnapshot[kSnapshotDispAhb].valid&&g->fSnapshot[kSnapshotDispAhb].value==0x80000001u);
  assert(g->fSnapshot[kSnapshotDispXo].valid&&g->fSnapshot[kSnapshotDebugCbcr].value==1u);
  /* the ADT window order is the ABI: window 3 is the debug mux page */
  assert(g->fWindow[3].physical==0x00162000u&&g->fWindow[3].map!=nullptr);
  assert(p->fSlots[kIOQcomCCGCC].active);
  assert(p->registeredControllers()==1&&p->registeredWrites()==0);
  /* ---- descriptors are declared facts, not guesses ---- */
  {
   IOQcomClockInfo i;memset(&i,0,sizeof i);
   assert(g->copyClockInfo(1,&i)==kIOReturnSuccess);
   assert(i.controller==kIOQcomCCGCC&&i.localID==1);
   assert(i.kind==kIOQcomClockBranch&&i.halt==kIOQcomHaltDelay);
   assert(i.capabilities==(kIOQcomCapQueryConfig|kIOQcomCapQueryRate));
   assert(i.pinned&&i.possibleCount==0&&i.domain==0);
   assert(i.inheritedOn);		/* ENABLE was observed at start */
   assert(g->copyClockInfo(5,&i)==kIOReturnSuccess);
   assert(i.kind==kIOQcomClockRCG&&i.domain==kIOQcomDomainCX);
   assert(i.possibleCount==3&&!i.pinned);
   assert(i.possible[0].source==kIOQcomSourceXO&&i.possible[0].localID==0);
   assert(i.possible[1].source==kIOQcomSourceGPLL0Main&&i.possible[1].localID==1);
   assert(i.possible[2].source==kIOQcomSourceGPLL0Even&&i.possible[2].localID==6);
   assert(g->copyClockInfo(6,&i)==kIOReturnSuccess);
   assert(i.possibleCount==1&&i.possible[0].source==kIOQcomSourceLocal);
   assert(i.possible[0].controller==kIOQcomCCGCC&&i.possible[0].localID==kIOQcomGccSampleLocalID);
   /* the C2-08 counter reference is its own clock identity, not the C2-03
    * sample: it is the tree's only XO/4 parent, while the sample is a plain XO
    * gate in a different register, so the two identities differ twice over */
   assert(g->copyClockInfo(kIOQcomGccMeasureReferenceLocalID,&i)==kIOReturnSuccess);
   assert(i.localID==7&&i.kind==kIOQcomClockBranch&&!i.pinned);
   assert(i.possibleCount==1&&i.possible[0].source==kIOQcomSourceXODiv4);
   assert((unsigned)g->fGateEnabled==0u);
   assert(g->copyClockInfo(0,&i)==kIOReturnNotFound);
   assert(g->copyClockInfo(8,&i)==kIOReturnNotFound);
   assert(g->copyClockInfo(5,NULL)==kIOReturnBadArgument);
   /* the vendor tree's identifier, so a log and the tree agree */
   char name[kIOQcomNameMax];
   assert(g->copyClockName(5,name,sizeof name)&&!strcmp(name,"gcc_pdm2_clk_src"));
   assert(g->copyClockName(6,name,sizeof name)&&!strcmp(name,"gcc_pdm2_clk"));
   assert(g->copyClockName(1,name,sizeof name)&&!strcmp(name,"gcc_disp_ahb_clk"));
   assert(g->copyClockName(7,name,sizeof name)&&!strcmp(name,"gcc_xo_div4_clk"));
   assert(g->copyClockName(kIOQcomGccGateLocalID,name,sizeof name)&&!strcmp(name,"gcc_pdm_xo4_clk"));
   assert(!g->copyClockName(9,name,sizeof name));
   assert(!g->copyClockName(5,NULL,sizeof name));
   char tiny[4];assert(g->copyClockName(1,tiny,sizeof tiny)&&!strcmp(tiny,"gcc"));
  }
  /* ---- C2-02 decode vectors against clk_rcg2_calc_rate ---- */
  {
   Decoded d=decodeSample(g,0,0);
   assert(d.result==kIOReturnSuccess);
   assert(d.state.raw[0]==0&&d.state.raw[1]==0);
   assert(d.state.selected.source==kIOQcomSourceXO);
   assert(d.state.divX2==0);		/* 0 = no division encoded, not 2/(0+1) */
   assert(d.state.configuredHz==19200000ull&&d.state.rateKnown);
   assert(!d.state.updatePending&&!d.state.rootOff&&!d.state.haltTrusted);
   assert(logged("detail=configured sel=0 div=0 div2=0 hz=19200000 raw=0,0 known=1"));
  }
  {	/* div is a raw pre_div: divX2 = div+1, rate = 2*parent/divX2 */
   Decoded d=decodeSample(g,0,3);
   assert(d.result==kIOReturnSuccess&&d.state.divX2==4);
   assert(d.state.configuredHz==9600000ull&&d.state.rateKnown);
  }
  {
   Decoded d=decodeSample(g,0,31);	/* hid_width 5: the widest encoding */
   assert(d.result==kIOReturnSuccess&&d.state.divX2==32);
   assert(d.state.configuredHz==1200000ull&&d.state.rateKnown);
  }
  {	/* an untrusted parent keeps the raw fields and reports Unknown */
   Decoded d=decodeSample(g,0,(1u<<8));
   assert(d.result==kIOReturnSuccess);
   assert(d.state.selected.source==kIOQcomSourceGPLL0Main);
   assert(!d.state.rateKnown&&d.state.configuredHz==0);
   assert(d.state.divX2==0);
   assert(logged("detail=parent-rate-unknown sel=1 div=0 raw=0,0x100 known=0"));
   d=decodeSample(g,0,(6u<<8)|5);
   assert(d.result==kIOReturnSuccess&&d.state.selected.source==kIOQcomSourceGPLL0Even);
   assert(!d.state.rateKnown&&d.state.configuredHz==0&&d.state.divX2==6);
  }
  {	/* selector 7 is the test clock and 2..5 are unused in gcc_parent_map_0 */
   Decoded d=decodeSample(g,0,(7u<<8));
   assert(d.result==kIOReturnBadArgument);
   assert(d.state.selected.source==kIOQcomSourceUnknown&&d.state.selected.localID==7);
   assert(d.state.raw[0]==0&&d.state.raw[1]==(7u<<8));
   assert(logged("detail=src-invalid sel=7 raw=0,0x700"));
   d=decodeSample(g,0,(2u<<8));
   assert(d.result==kIOReturnBadArgument&&d.state.selected.source==kIOQcomSourceUnknown);
   assert(logged("detail=src-invalid sel=2 raw=0,0x200"));
  }
  {	/* mnd_width is 0 for this sample: any mode field is not our config */
   Decoded d=decodeSample(g,0,(1u<<12));
   assert(d.result==kIOReturnBadArgument);
   assert(logged("detail=mode-unsupported mode=1 raw=0,0x1000"));
   d=decodeSample(g,0,(3u<<12));
   assert(d.result==kIOReturnBadArgument);
   assert(logged("detail=mode-unsupported mode=3 raw=0,0x3000"));
  }
  {	/* a pending update means the configuration is not settled yet */
   Decoded d=decodeSample(g,kGccCmdUpdate,0);
   assert(d.result==kIOReturnSuccess&&d.state.updatePending);
   assert(!d.state.rateKnown&&d.state.configuredHz==0);
   assert(d.state.divX2==0&&d.state.selected.source==kIOQcomSourceXO);
   assert(logged("detail=update-pending sel=0 div=0 raw=0x1,0 known=0"));
  }
  {	/* ROOT_OFF is reported, and the decoded value stays a configuration */
   Decoded d=decodeSample(g,kGccCmdRootOff,0);
   assert(d.result==kIOReturnSuccess);
   assert(d.state.rootOff&&d.state.clockOffBit&&!d.state.enableBit);
   assert(d.state.rateKnown&&d.state.configuredHz==19200000ull);
   assert(!d.state.haltTrusted);	/* clk_rcg2 has no branch halt status */
  }
  {	/* boundary encodings: bits outside the declared masks are ignored */
   Decoded d=decodeSample(g,0,0x2fu);	/* div 15 */
   assert(d.state.divX2==16&&d.state.configuredHz==2400000ull);
   d=decodeSample(g,0,(1u<<13));	/* mode 2 */
   assert(d.result==kIOReturnBadArgument);
   d=decodeSample(g,0xfffffffeu,0);	/* harmless CMD bits, no update */
   assert(d.result==kIOReturnSuccess&&d.state.rateKnown);
  }
  /* ---- branches: halt trust follows the vendor halt class ---- */
  {
   setReg(0x00133000u,0x008,0x80000001u);
   IOQcomClockState s;assert(g->copyClockState(4,&s)==kIOReturnSuccess);
   assert(s.raw[0]==0x80000001u&&s.enableBit&&s.clockOffBit);
   assert(s.haltTrusted);	/* gcc_pdm_xo4_clk is BRANCH_HALT */
   /* a plain XO gate: the header constant and the descriptor agree, and the
    * C2-08 counter is the only /4 in the tree (see the gate measure fixture) */
   assert(s.rateKnown&&s.configuredHz==kIOQcomGccGateHz);
   assert(logged("detail=configured enable=1 off=1 raw=0x80000001 known=1"));
   assert(g->copyClockState(3,&s)==kIOReturnSuccess);
   assert(s.haltTrusted==false);	/* BRANCH_HALT_DELAY: CLK_OFF is not evidence */
   assert(s.rateKnown&&s.configuredHz==19200000ull);	/* XO */
   assert(g->copyClockState(6,&s)==kIOReturnSuccess);
   assert(!s.rateKnown&&s.configuredHz==0);	/* parent is a local RCG */
   assert(s.selected.source==kIOQcomSourceLocal&&s.selected.localID==kIOQcomGccSampleLocalID);
   assert(g->copyClockState(1,&s)==kIOReturnSuccess);	/* no declared parent */
   assert(!s.rateKnown&&s.selected.source==kIOQcomSourceNone);
   assert(g->copyClockState(99,&s)==kIOReturnNotFound);
   assert(g->copyClockState(5,NULL)==kIOReturnBadArgument);
  }
  /* ---- the register accessor is narrow, aligned and bounded ---- */
  {
   uint32_t v=0;
   unsigned failures=g->fReadFailures;
   assert(!g->readRegister(0,0xffe,&v));		/* 4 bytes at 0xffe cross the end */
   assert(g->fReadFailures==failures+1);
   assert(!g->readRegister(0,0x102,&v));		/* unaligned offset */
   assert(g->fReadFailures==failures+2);
   assert(!g->readRegister(kIOQcomGccMappedWindowCount,0,&v));	/* not a window */
   assert(g->fReadFailures==failures+2);
   /* the optional C2-06 slot exists but was never mapped on this device: it is
    * a failed read, not an out-of-range index */
   assert(!g->readRegister(kIOQcomGccVoteWindow,0,&v));
   assert(g->fReadFailures==failures+3);
   assert(!g->readRegister(0,0,NULL));		/* no output pointer */
   assert(g->readRegister(0,0xffc,&v));	/* last legal word is inside */
   assert(v==0);
   assert(g->fReadFailures==failures+3);
  }
  /* ---- provider contract: binding, admission, no capability to write ---- */
  {
   auto*c=consumer("gcc-consumer");
   bindings(c,{"gcc_pdm2_clk_src","gcc_pdm2_clk","gcc_disp_ahb_clk","gcc_pdm_xo4_clk"},
    {{kIOQcomCCGCC,5},{kIOQcomCCGCC,6},{kIOQcomCCGCC,1},{kIOQcomCCGCC,4}});
   IOQcomClockHandle*h=NULL;
   assert(acquire(p,c,"gcc_pdm2_clk_src",&h)==kIOReturnSuccess);
   IOQcomClockInfo i;IOQcomClockState s;
   assert(h->copyInfo(&i)==kIOReturnSuccess&&i.domain==kIOQcomDomainCX);
   assert(h->copyState(&s)==kIOReturnSuccess&&s.rateKnown);
   /* admission precedes the capability gate: this clock declares CX and no
    * domain provider exists yet, so the refusal names the dependency */
   assert(h->enable()==kIOReturnNotReady);
   assert(logged("phase=enable result="+std::to_string(kIOReturnNotReady)+" detail=domain-absent"));
   assert(h->disable()==kIOReturnUnsupported);	/* admission-free, no Disable bit */
   uint32_t reason=kIOQcomDepReady;
   assert(p->checkDependencies(h,&reason)==kIOReturnNotReady);
   assert(reason==kIOQcomDepDomain);		/* no domain provider yet */
   h->release();
   assert(acquire(p,c,"gcc_pdm2_clk",&h)==kIOReturnSuccess);
   assert(p->checkDependencies(h,&reason)==kIOReturnSuccess);	/* child of cc1:5 */
   h->release();
   assert(acquire(p,c,"gcc_disp_ahb_clk",&h)==kIOReturnSuccess);
   assert(h->copyInfo(&i)==kIOReturnSuccess&&i.pinned&&i.inheritedOn);
   assert(h->enable()==kIOReturnUnsupported);	/* admitted, but no Enable bit */
   assert(logged("phase=enable result="+std::to_string(kIOReturnUnsupported)+" detail=capability-absent"));
   assert(h->disable()==kIOReturnNotPermitted);	/* inherited: never a disable candidate */
   assert(logged("phase=disable result="+std::to_string(kIOReturnNotPermitted)+" detail=pinned-clock"));
   assert(p->checkDependencies(h,&reason)==kIOReturnSuccess);	/* no parents */
   h->release();
   assert(acquire(p,c,"gcc_pdm_xo4_clk",&h)==kIOReturnSuccess);
   assert(h->copyState(&s)==kIOReturnSuccess&&s.rateKnown&&s.configuredHz==kIOQcomGccGateHz);
   h->release();
   assert(writes()==0);
   c->release();
  }
  /* ---- stop withdraws the registration and leaves no mapping ---- */
  {
   g->stop(gn);
   assert(!g->fMapped&&!g->fLock&&g->fRegistered==false);
   assert(!g->fWindow[0].map&&!g->fWindow[3].map);
   assert(liveMaps==0);
   assert(logged("planID=C2 resource=cc1 phase=stop result=0 reads="));
   assert(!p->fSlots[kIOQcomCCGCC].active);
   IOQcomClockState s;
   assert(g->copyClockState(5,&s)==kIOReturnNotReady);
   IOQcomClockInfo i;
   assert(g->copyClockInfo(5,&i)==kIOReturnSuccess);	/* descriptors are static */
   g->stop(gn);	/* idempotent */
   assert(!g->fMapped&&!g->fLock);
   assert(writes()==0);
  }
  {
   /* the provider disappears before the backend: stop must still unmap and
    * keep a single truthful line instead of touching a withdrawn slot. */
   p->stop(pn);
   g->stop(gn);
   assert(!g->fMapped&&!g->fLock);
   assert(writes()==0);
   g->release();gn->release();
   p->release();pn->release();
   assert(!live&&!liveMaps);
  }
 }
 /* ---- C2-06 probe: the voted page read once, zero stores ---- */
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1);clearKnobs();gccMemoryCount=5;resetGccRegs();
  mapCalls.clear();
  setReg(0x0014d000u,0x010,0x00000001u);	/* one branch arrives with a vote */
  auto*g=startGcc(gn);
  assert(mapCalls.size()==5);
  assert(logged("resource=gcc:0x14d000 phase=map result=0 length=0x1000 offset=0x4d000 vote-probe=1"));
  /* every row names the page, the branch, whether the vendor tree votes it and
   * both bits of the CBCR: the vote in bit 0 and the halt status in bit 31 */
  assert(logged("resource=gcc:0x14d004 phase=probe result=0 name=gcc_npu_cfg_ahb_clk voted=0 enable=0 clk-off=1 value=0x80000000"));
  assert(logged("resource=gcc:0x14d008 phase=probe result=0 name=gcc_npu_axi_clk voted=1 enable=0 clk-off=1 value=0x80000000"));
  assert(logged("resource=gcc:0x14d00c phase=probe result=0 name=gcc_npu_trig_clk voted=1 enable=0 clk-off=1 value=0x80000000"));
  assert(logged("resource=gcc:0x14d010 phase=probe result=0 name=gcc_npu_at_clk voted=1 enable=1 clk-off=0 value=0x1"));
  assert(logged("resource=cc1 phase=probe-sample result=0 voted=3 enable-set=1 enable-clear=2 clk-off=2 failed=0 reads=15 writes=0"));
  /* the probe stores nothing and leaves the ledger untouched */
  assert(g->registerWrites()==0&&writes()==0);
  assert(g->fReads==kIOQcomGccSnapshotCount+4+2+6);
  assert(g->fProbeEnabled&&g->fProbeValue[1]==0x80000000u&&g->fProbeValue[3]==1u);
  assert(logged("planID=C2 resource=cc1 phase=start result=0 windows=5 snapshot=11 "
                "reads=23 writes=0 variant=0x8150 vote-probe=1"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {	/* the same tree without the opt-in maps four pages and says nothing new */
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub();clearKnobs();resetGccRegs();mapCalls.clear();
  auto*g=startGcc(gn);
  assert(mapCalls.size()==4&&!g->fProbeEnabled);
  assert(counted("phase=probe")==0&&counted("vote-probe")==0);
  assert(logged("planID=C2 resource=cc1 phase=start result=0 windows=4 snapshot=11 "
                "reads=19 writes=0 variant=0x8150"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 /* ---- C2-06 write half: the vote, placed and withdrawn in one pass ---- */
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  /* the arm row comes before any store, so a pass that dies early still shows
   * that this image asked for a vote */
  assert(logged("resource=gcc:0x14d000 phase=vote result=0 detail=armed "
                "name=gcc_npu_axi_clk offset=0x8 voted=1 vote-probe=1"));
  /* what the branch held: nobody's vote, the aggregate off */
  assert(logged("resource=gcc:0x14d008 name=gcc_npu_axi_clk consumer=sweetclock-vote "
                "phase=vote-request result=0 enable=0 off=1 value=0x80000000"));
  /* two stores, in order, and neither of them writes the halt status */
  assert(logged("consumer=sweetclock-vote phase=write-issued result=0 stage=vote-enable write=1 value=0x1"));
  assert(logged("consumer=sweetclock-vote phase=write-issued result=0 stage=vote-release write=2 value=0"));
  /* fact one: the store landed and only bit 0 moved (config bits compared under
   * the mask, so the FSM's own halt status is not counted as our change) */
  assert(logged("phase=vote-write result=0 enable=1 value=0x1 mask=0xfffffff changed-only-enable=1"));
  /* fact two: the aggregate came up on the first read, no sleep spent */
  assert(logged("phase=vote-running result=0 enable=1 off=0 value=0x1 polls=0"));
  /* fact three: bit 0 gone, one settle, and the read-after is an observation */
  assert(logged("phase=vote-release result=0 delay-us=10 enable=0 off=1 value=0x80000000 "
                "mask=0xfffffff detail=observed-not-proof"));
  assert(logged("phase=vote-done result=0 writes=2 vote-store=1 enable-done=1 settle=1 "
                "polls=0 hold=0 before=0x80000000 after=0x80000000"));
  /* exactly one 10 us settle and no poll sleep: the pass spent the vendor's
   * enable budget in one read, so the delay count proves the budget was not
   * padded */
  assert(gccDelayCalls==1);
  assert(g->registerWrites()==2&&writes()==2);
  assert(!g->fVoteLeftSet&&g->fVoteRunning);
  /* the branch is back at its boot value and the pass claimed no aggregate
   * verdict: bit 0 clear, halt status set, both stores accounted for */
  assert(regs[0x0014d008u]==0x0u);
  assert(logged("planID=C2 resource=cc1 phase=start result=0 windows=5 snapshot=11 "
                "reads="+std::to_string(g->fReads)+" writes=2 variant=0x8150 vote-probe=1 vote=1"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* somebody else already voted: the read-only baseline said 0x80000000 at
   * boot, so this is the second-holder case the probe cannot rule out later */
  setReg(0x0014d000u,0x008,0x00000001u);
  auto*g=startGcc(gn);
  assert(logged("phase=vote-request result=0 enable=1 off=0 value=0x1"));
  assert(logged("phase=vote-request result="+std::to_string(kIOReturnNotReady)+
                " detail=vote-held-by-other enable=1 off=0 value=0x1 writes=0"));
  /* nothing was stored and the other holder's bit is untouched */
  assert(g->registerWrites()==0&&writes()==0);
  assert(regs[0x0014d008u]==0x00000001u);
  assert(counted("stage=vote-enable")==0&&counted("phase=vote-done")==0);
  assert(logged("detail=vote-incomplete vote-result="+std::to_string(kIOReturnNotReady)));
  assert(!g->fVoteRunning&&!g->fVoteLeftSet);
  /* the probe rows still report the state that caused the refusal */
  assert(logged("resource=gcc:0x14d008 phase=probe result=0 name=gcc_npu_axi_clk "
                "voted=1 enable=1 clk-off=0 value=0x1"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* no vote of ours, yet the aggregate is already up: a state this card cannot
   * explain, and one a store would hide */
  gccVoteHaltClear=true;
  auto*g=startGcc(gn);
  assert(logged("phase=vote-request result="+std::to_string(kIOReturnNotReady)+
                " detail=halt-not-set enable=0 off=0 value=0 writes=0"));
  assert(g->registerWrites()==0&&writes()==0);
  assert(regs[0x0014d008u]==0x80000000u&&counted("phase=vote-done")==0);
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* the vote lands and the clock never comes up: the 500 us budget expires, the
   * vote is still withdrawn, and the pass says so instead of claiming a run */
  gccVoteStuckOff=true;
  auto*g=startGcc(gn);
  assert(logged("phase=vote-running result="+std::to_string(kIOReturnTimeout)+
                " enable=1 off=1 value=0x80000001 polls=500 detail=vote-halt-timeout"));
  assert(logged("phase=vote-done result="+std::to_string(kIOReturnTimeout)+
                " writes=2 vote-store=1 enable-done=0 settle=1 polls=500 hold=0 "
                "before=0x80000000 after=0x80000000"));
  /* the vote came back out anyway: a demand this driver does not hold is not
   * left standing because the enable failed */
  assert(g->registerWrites()==2&&writes()==2&&regs[0x0014d008u]==0x0u);
  assert(!g->fVoteRunning&&!g->fVoteLeftSet);
  /* 500 poll sleeps plus the one settle: the budget is the vendor's own */
  assert(gccDelayCalls==501);
  assert(logged("detail=vote-incomplete vote-result="+std::to_string(kIOReturnTimeout)));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 /* ---- the vote is an opt-in of its own: refusals and the probe-only ring ---- */
 {
  messages.clear();mapCalls.clear();
  auto*n=clockNub();auto*g=fixtureAlloc<IOQcomGCC>();
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,0,1);clearKnobs();resetGccRegs();
  assert(!g->start(gn));
  assert(logged("resource=gcc phase=start result="+std::to_string(kIOReturnBadArgument)+
                " detail=clock-vote-needs-probe clock-vote=1 clock-vote-probe=0"));
  /* the refusal comes before the first map, so nothing was touched */
  assert(mapCalls.empty()&&!g->fMapped&&!g->fLock);
  g->release();gn->release();
  n->release();assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1,2);clearKnobs();
  gccMemoryCount=5;resetGccRegs();
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(gn));
  assert(logged("detail=bad-clock-vote value=0x2"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1,3);clearKnobs();
  gccMemoryCount=5;resetGccRegs();
  auto*g=fixtureAlloc<IOQcomGCC>();
  assert(!g->start(gn));
  assert(logged("detail=bad-clock-vote length=3"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {
  /* probe without vote: the same ring 0137 shipped - five windows, zero stores,
   * not one vote row. This is the backward-compatibility proof at ring level. */
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,1,0);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(!g->fVoteEnabled&&g->fProbeEnabled);
  assert(counted("phase=vote")==0&&counted("phase=vote-request")==0&&counted("vote=")==0);
  assert(g->registerWrites()==0&&writes()==0&&gccDelayCalls==0);
  assert(logged("planID=C2 resource=cc1 phase=start result=0 windows=5 snapshot=11 "
                "reads="+std::to_string(g->fReads)+" writes=0 variant=0x8150 vote-probe=1"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 /* ---- C5-04: one fixed-parent divider, two legal encodings ---- */
 {
  /* The card is one sample wide: gcc_pdm2_clk_src, fixed parent (XO at mux 0),
   * CFG[4:0] with 0 = bypass and 3 = /2. Every call below goes to the real
   * backend. The provider-level refusals of the same path (capability, pinned,
   * shared, busy holder) are reachable only through a consumer handle, which
   * this card does not add, so they are exercised by the diagnostic pass's
   * single successful sample and are not claimed here as refusals. */
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub();clearKnobs();resetGccRegs();
  auto*g=startGcc(gn);
  IOQcomClockRate rate;
  /* forward: arrival is bypass, the target is half of the derived rate */
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnSuccess);
  assert(rate.changed&&rate.completed);
  assert(rate.stores==2&&rate.polls>=1);	/* CFG then CMD, then the wait */
  assert(rate.fromDiv==0&&rate.toDiv==3);
  assert(rate.fromHz==19200000&&rate.toHz==9600000);
  assert(std::string(rate.detail)=="divider-set");
  /* the field as the device holds it, not what the request said */
  assert(regs[0x00133014u]==0x3u);
  assert((regs[0x00133010u]&1u)==0u);	/* the block finished the update */
  assert(logged("resource=gcc:0x133014 consumer=sweetclock-rate phase=rate-store "
                "result=0 stage=rate-divider write=1 value=0x3"));
  assert(logged("stage=rate-update write=2 value=0x1"));
  /* restore asks for the arrival rate again and puts the byte-identical boot
   * encoding back, which is the whole reason this card is safe with no user */
  IOQcomClockRate back;
  memset(&back,0,sizeof back);
  assert(g->setClockRate(5,19200000,&back)==kIOReturnSuccess);
  assert(back.changed&&back.completed&&back.stores==2);
  assert(back.fromDiv==3&&back.toDiv==0&&back.toHz==19200000);
  assert(regs[0x00133014u]==0x0u);
  /* the encoding asked for is the one already in place: no store, no poll, and
   * the row says so instead of writing a change that did not happen */
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,19200000,&rate)==kIOReturnSuccess);
  assert(!rate.changed&&rate.completed&&rate.stores==0&&rate.polls==0);
  assert(std::string(rate.detail)=="already-encoded");
  /* ---- C5-05: the parent is an identity, resolved through the row's map ---- */
  /* Naming the parent the boot arrived on is the same request it already was:
   * the map turns the name into the selector the field holds, so the store puts
   * back what it found and the row reports 0->0 instead of pretending a mux
   * moved. That identity is the only shape a parent request can take on this
   * board: the sample's map lists GPLL0 (selectors 1 and 6) and this tree cannot
   * price it, which is the case just below. */
  resetGccRegs();
  memset(&rate,0,sizeof rate);rate.parentSource=kIOQcomSourceXO;
  assert(g->setClockRate(5,19200000,&rate)==kIOReturnSuccess);
  assert(!rate.changed&&rate.stores==0&&rate.polls==0);
  assert(rate.parentSource==kIOQcomSourceXO);	/* the one it used, not the one asked */
  assert(rate.fromSel==0&&rate.toSel==0);
  assert(std::string(rate.detail)=="already-encoded");
  /* a name the row's map does not carry: xo/4 is priced but gcc_parent_map_0 has
   * no selector for it, so the answer is "no such parent" and not "unknown rate".
   * The two words point a reader at different tables, so they are not merged. */
  memset(&rate,0,sizeof rate);rate.parentSource=kIOQcomSourceXODiv4;
  assert(g->setClockRate(5,4800000,&rate)==kIOReturnUnsupported);
  assert(std::string(rate.detail)=="no-such-parent"&&rate.stores==0);
  assert(rate.parentSource==kIOQcomSourceXODiv4);	/* the refused name, for the row */
  /* a name in the map whose rate this tree does not know: refused before any
   * arithmetic, because halving a guess is worse than saying no */
  memset(&rate,0,sizeof rate);rate.parentSource=kIOQcomSourceGPLL0Main;
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnUnsupported);
  assert(std::string(rate.detail)=="parent-rate-unknown"&&rate.stores==0);
  /* an identity nobody has a word for is the caller's bug, and it lands on the
   * same refusal as a name the map lacks: the map is what decides, not a list of
   * names this build happens to know */
  memset(&rate,0,sizeof rate);rate.parentSource=99u;
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnUnsupported);
  assert(std::string(rate.detail)=="no-such-parent"&&rate.stores==0);
  /* a block that keeps a bit outside the three fields this driver owns: the
   * store is a read-modify-write, so a fourth bit that moved means the word is
   * not the word that was written and the rate was never verified */
  resetGccRegs();gccRateStrayBit=true;
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnIOError);
  assert(std::string(rate.detail)=="stray-bits"&&rate.stores==2);
  gccRateStrayBit=false;
  /* the table is exact: a rate the encoding cannot produce is refused by name,
   * never rounded to the nearest entry. 9 MHz is a real request shape (half of
   * the /2 step) and the answer must be no. C5-06 makes the no carry the reason:
   * 9/19.2 MHz is 15/32, which the five-bit divider field cannot spell (2*32/15
   * is not a whole number) and which this type has no fractional counter for, so
   * the word is the counter's absence and not the table's. */
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9000000,&rate)==kIOReturnUnsupported);
  assert(rate.stores==0&&rate.loads>0);
  assert(std::string(rate.detail)=="mnd-width-zero");
  /* ---- C5-06: the fraction is refused by the instrument that lacks it ---- */
  resetGccRegs();
  /* The words are the ones the 0173 ring recorded for this sample, not the
   * fixture's zeroes: the command word with the bit the block keeps set and the
   * bypass configuration. The pass prints those two words on the refusal row, so
   * seeded here the row this fixture produces is the row a device produces -
   * `cfg=0x100000 cmd=0x80000000` and all - and the row in the ring the maker
   * writes can be checked against it instead of against a hand copy. Zeroed
   * registers would let both sides agree about a state no boot has been in. */
  regs[0x00133010u]=0x80000000u;
  regs[0x00133014u]=0x100000u;
/* C5_06_CASES */
  /* the ladder is a decision about encodings, not a changed table: after six
   * refusals the field still holds the word the boot left and the one integer
   * row still works, which is what keeps C5-06 from having widened C5-04 */
  assert(regs[0x00133014u]==0x100000u);
  assert(regs[0x00133010u]==0x80000000u);
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnSuccess);
  assert(rate.stores==2&&std::string(rate.detail)=="divider-set");
  memset(&back,0,sizeof back);
  assert(g->setClockRate(5,19200000,&back)==kIOReturnSuccess);
  assert(std::string(back.detail)=="divider-set"&&regs[0x00133014u]==0x100000u);
  /* a branch is not a divider */
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(1,9600000,&rate)==kIOReturnUnsupported);
  assert(std::string(rate.detail)=="not-rcg"&&rate.stores==0&&rate.loads==0);
  /* a local ID no table row owns */
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(0x3f,9600000,&rate)==kIOReturnNotFound);
  assert(std::string(rate.detail)=="no-such-clock"&&rate.loads==0);
  /* a NULL answer pointer is a caller bug, not a device condition */
  assert(g->setClockRate(5,9600000,NULL)==kIOReturnBadArgument);
  /* the two boundary bits: a pending update and an enabled root are both
   * "ask again later", and neither may be overwritten */
  resetGccRegs();setReg(0x00133010u,0x0,0x1u);
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnBusy);
  assert(std::string(rate.detail)=="update-pending"&&rate.stores==0&&rate.polls==0);
  resetGccRegs();setReg(0x00133010u,0x0,0x2u);
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnBusy);
  assert(std::string(rate.detail)=="root-enabled"&&rate.stores==0&&rate.polls==0);
  /* the mux is not this card's: a mode field that is not 0, and a source the
   * parent table does not carry, are both refused before any store */
  resetGccRegs();setReg(0x00133014u,0x0,0x1000u);
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnUnsupported);
  assert(std::string(rate.detail)=="mode-unsupported"&&rate.stores==0);
  resetGccRegs();setReg(0x00133014u,0x0,0x500u);
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnUnsupported);
  assert(std::string(rate.detail)=="src-invalid"&&rate.stores==0);
  /* GPLL0 main is a declared parent whose rate this tree does not know, so the
   * arrival rate cannot be derived and the card must not halve a guess */
  resetGccRegs();setReg(0x00133014u,0x0,0x100u);
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnUnsupported);
  assert(std::string(rate.detail)=="parent-rate-unknown"&&rate.stores==0);
  /* a block that takes the field and then does not report it back */
  resetGccRegs();gccRateCfgIgnored=true;
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnIOError);
  assert(std::string(rate.detail)=="readback-diverged"&&rate.stores==2);
  gccRateCfgIgnored=false;
  /* a block that never finishes the update: the store stands, the pass says so
   * by name and does not retry or undo */
  resetGccRegs();gccRateUpdateStuck=true;
  memset(&rate,0,sizeof rate);
  assert(g->setClockRate(5,9600000,&rate)==kIOReturnNotReady);
  assert(std::string(rate.detail)=="update-timeout");
  assert(rate.stores==2&&rate.polls==512);	/* the whole poll budget, spent */
  assert(regs[0x00133014u]==0x3u);	/* the field it did write is still there */
  gccRateUpdateStuck=false;
  /* the pass that ran all of this says how many stores it made, so no later row
   * can call the whole diagnostic write-free */
  assert(g->registerWrites()>0);
  resetGccRegs();clearKnobs();
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 /* ---- opt-in diagnostics list the real backend, names and all ---- */
 {
  clockMode=1;
  auto*pn=clockNub();auto*p=startProvider(pn);
  assert(delayedCalls.size()==1);	/* armed at start, not run in place */
  clearKnobs();resetGccRegs();
  /* The words the 0173 ring recorded for this sample, seeded into the register
   * file so the pass runs against the state a boot leaves instead of against
   * zeroes: its request rows print the two words, and a row printed from a state
   * no boot has been in is a row that agrees with a hand-written one about
   * something neither machine produced. */
  regs[0x00133010u]=0x80000000u;regs[0x00133014u]=0x100000u;
  auto*gn=gccNub();auto*g=startGcc(gn);
  assert(p->registeredControllers()==1);	/* only the real backend so far */
  messages.clear();
  fireDelayed();
  assert(p->registeredControllers()==2);	/* the listing registers cc7 itself */
  if(getenv("MH2LM_GCC_DUMP")){for(auto&m:messages)if(m.find("phase=diag")!=std::string::npos||m.find("phase=rate")!=std::string::npos||m.find("phase=arb")!=std::string::npos)fprintf(stderr,"%s",m.c_str());}
  assert(logged("detail=backend-registered"));
  assert(logged("consumer=gcc_disp_ahb_clk"));
  assert(logged("consumer=gcc_pdm2_clk_src"));
  assert(logged("resource=cc1:0x5"));
  /* C5-04 made the diagnostic a writing pass (4 stores: CFG+CMD forward and
   * back), and C5-10 adds its two-consumer arbitration pass after pll-done
   * (4 stores: CFG+CMD after withdrawal and CFG+CMD restore, zero stores on
   * every conflict). */
  assert(logged("diag-done result=0 detail=rate-applied votes=0 writes=8 "
   "withdrawals=0 controllers=2 probes=11"));
  assert(logged("phase=rate-done result=0 detail=rate-changed samples=1 attempts=2 "
   "refusals=0 changed=1 restored=1 skipped=0 stores=4 polls=4 writes=4 "
   "parents=4 parent-refusals=3 fractional=1 fractional-refusals=1"));
  assert(logged("phase=arb-done result=0 detail=arb-verified samples=1 requests=7 "
   "refusals=3 applied=2 restored=1 releases=3 stores=4 polls=4 active=0 writes=8"));
  /* every listed resource was bound and queried through the provider */
  assert(counted("phase=diag result=0 info=0 state=0")>=6);	/* every GCC clock */
  assert(writes()==8);	/* 4 from C5-04 + 4 from C5-10 */
  /* the same log line the device will carry: caps and domain come from the
   * descriptor, deps from the provider, enable is the refusal this card has */
  /* caps picks up C5-04's rate capability on this row and nowhere else */
  assert(logged("caps=0x403 parents=3 domain=0x1"));
  assert(logged("caps=0x3 parents=0 domain=0"));
  clockMode=0;
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
  /* the divider stores stand after the backend is gone: stopping it does
   * not undo a write the diagnostic made, and nothing here claims it does */
  assert(writes()==8);
 }
 /* ---- a fresh backend starts clean: no stale window or counter survives ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub();clearKnobs();resetGccRegs();
  auto*g=startGcc(gn);
  assert(g->fReads==kIOQcomGccSnapshotCount+2+6);
  g->stop(gn);
  auto*gn2=gccNub();resetGccRegs();
  auto*g2=startGcc(gn2);
  assert(g2->fReads==kIOQcomGccSnapshotCount+2+6&&g2->fReadFailures==0);
  assert(g2->fMapped&&g2->fRegistered);
  g2->stop(gn2);
  g->release();g2->release();gn->release();gn2->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
  /* ---- the default image is still a zero-store candidate ---- */
  {
   auto*pn=clockNub();auto*p=startProvider(pn);
   clearKnobs();resetGccRegs();gccMeasureHook=gccCounter;
   auto*gn=gccNub();auto*g=startGcc(gn);
   assert(!g->fMeasureEnabled);		/* absent gate = the ADT default */
   assert(writes()==0&&g->registerWrites()==0);
   assert(counted("phase=measure")==0);	/* not even a DEBUG row: no attempt */
   assert(!logged("sweetclock-measure"));
   for(unsigned i=0;i<kIOQcomLedgerEntries;i++)assert(!p->fLedger[i].active);
   g->stop(gn);assert(writes()==0);
   g->release();gn->release();
   p->stop(pn);p->release();pn->release();
   assert(!live&&!liveMaps);
  }
  /* ---- C2-08: a gated candidate stores, measures, restores, then settles -- */
  {
   auto*pn=clockNub();auto*p=startProvider(pn);
   auto*gn=gccNub(0x8150,true,true,4,1);	/* sweet,clock-measure = 1 */
   resetGccRegs();
   setReg(0x00143000u,0x008,0x80000000u);	/* the XO/4 branch is off */
   gccMeasureHook=gccCounter;
   auto*g=startGcc(gn);
   assert(g->fMeasureEnabled);
   assert(logged("phase=gate result=0 clock-measure=1"));
   /* 4 setup stores, 7 per sample, 5 restores: every one of them traced */
   assert(writes()==23);assert(g->registerWrites()==23);
   assert((unsigned)counted("phase=write-issued")==23);
   assert(g->fWriteFailures==0);
   /* the reference was really taken through the ledger, once */
   assert(logged("phase=transition result=0 token="));
   assert(logged("owner=1"));
   assert(logged("phase=acquire result=0 token="));
   assert(logged("transition=new"));
   assert(logged("phase=running result=0 enable=1 off=0 value=0x1"));
   /* the running sample: 4x XO/4, cross-checked against the C2-02 decoding */
   assert(logged("phase=measure result=0 mux=0x53"));
   assert(logged("hz=19199084"));
   assert(logged("running=1 post-div=1 multiplier=1"));
   assert(logged("phase=measure-compare result=0 decoded-hz=19200000 measured-hz=19199084"));
   assert(logged("tolerance-ppm=10000"));
   /* the known-off clock is not running, and no divide-by-zero invented a rate */
   assert(logged("phase=measure result=0 mux=0x9a"));
   assert(logged("running=0 post-div=1 multiplier=1"));
   /* every saved register came back, in reverse, verified by a read-back */
   assert(counted("phase=restore result=0 expected=")==5);
   assert(g->fRestoreMismatches==0);
   assert(regs[0x00162000u]==0&&regs[0x00162004u]==0&&regs[0x00162008u]==1);
   assert(regs[0x00162038u]==0&&regs[0x0016203cu]==0);
   assert(regs[0x00143008u]==0x80000000u);
   assert(logged("phase=measure-done result=0 writes=23 restores=5 mismatches=0"));
   /* the ledger closed both transitions and kept no holder */
   IOQcomClockLedgerState ls;assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccMeasureReferenceLocalID,0,&ls)==kIOReturnSuccess);
   assert(ls.holders==0&&ls.desired==0&&ls.pending==0&&ls.confirmed==0);
   assert(ls.transitions==2&&ls.confirmations==2);
   assert(logged("phase=confirm result=0 token="));
   assert(logged("phase=release result=0 token="));
   assert(logged("desired=0 pending=0 confirmed=0"));
   assert(p->registeredWrites()==writes());
   /* stop is not a writer either */
   g->stop(gn);assert(writes()==23);
   assert(logged("phase=stop result=0 reads="));
   g->release();gn->release();
   p->stop(pn);p->release();pn->release();
   assert(!live&&!liveMaps);
  }
  /* ---- the halt status lags, the configuration does not: the 0127 ring ---- */
  {
   auto*pn=clockNub();auto*p=startProvider(pn);
   auto*gn=gccNub(0x8150,true,true,4,1);	/* sweet,clock-measure = 1 */
   clearKnobs();resetGccRegs();messages.clear();
   /* the device read both gates as 0x80000000 (off, halt status set) */
   setReg(0x00143000u,0x008,0x80000000u);
   setReg(0x00162000u,0x008,0x80000000u);
   gccHaltLag=true;			/* a disable's halt status lags one read, like 0127 */
   gccMeasureHook=gccCounter;
   auto*g=startGcc(gn);
   assert(writes()==23);
   /* the enable clears CLK_OFF and the ledger confirms from that very read */
   assert(logged("phase=running result=0 enable=1 off=0 value=0x1"));
   /* both branch restores read back with the halt status still clear, and the
      configuration bits are what the check actually compares */
   assert(counted("phase=restore result=0 expected=0x80000000 value=0 mask=0xfffffff")==2);	/* %#x of 0 is 0 */
   /* the mux, post-divider and counter are compared whole */
   assert(counted("mask=0xffffffff")==3);
   assert(g->fRestoreMismatches==0);
   assert(!logged("detail=mismatch"));
   assert(logged("phase=measure-done result=0 writes=23 restores=5 mismatches=0"));
   assert(regs[0x00162008u]==0x80000000u);	/* the store was right, the status lags */
   assert(regs[0x00143008u]==0x80000000u);
   g->stop(gn);assert(writes()==23);
   g->release();gn->release();
   p->stop(pn);p->release();pn->release();
   assert(!live&&!liveMaps);
  }
  /* ---- a configuration bit that does not come back is still a failure ---- */
  {
   auto*pn=clockNub();auto*p=startProvider(pn);
   auto*gn=gccNub(0x8150,true,true,4,1);
   clearKnobs();resetGccRegs();messages.clear();
   gccDriftPA=0x00162038u;		/* the counter register holds a wrong bit */
   gccDriftBits=0x10u;
   gccMeasureHook=gccCounter;
   auto*g=startGcc(gn);
   assert(writes()==23);
   assert(counted("phase=restore result=")==5);
   assert(g->fRestoreMismatches==1);
   /* the failure is a WARN with the mask that was compared, not a filtered row */
   assert(counted("expected=0x10 value=0 mask=0xffffffff detail=mismatch")==1);
   assert(!logged("phase=measure-done result=0"));
   assert(logged("mismatches=1"));
   assert(logged("detail=measure-incomplete"));
   g->stop(gn);
   g->release();gn->release();
   p->stop(pn);p->release();pn->release();
   assert(!live&&!liveMaps);
  }
  /* ---- the gate itself is validated: a value or width the ADT never writes -- */
  {
   clockMode=0;unsigned before=writes();
   auto*gn=gccNub(0x8150,true,true,4,2);auto*g=fixtureAlloc<IOQcomGCC>();
   messages.clear();
   assert(!g->start(gn));
   assert(counted("detail=bad-clock-measure-gate value=0x2")==1);
   assert(!g->fMapped&&!g->fLock&&!g->fMeasureEnabled);
   g->release();gn->release();
   auto*gn2=gccNub(0x8150,true,true,4,3);auto*g2=fixtureAlloc<IOQcomGCC>();
   messages.clear();
   assert(!g2->start(gn2));
   assert(counted("detail=bad-clock-measure-gate length=3")==1);
   g2->release();gn2->release();
   assert(writes()==before);		/* a refused gate is not a licence to store */
   assert(!live&&!liveMaps);
  }
  /* ---- a reference that will not come up is reported, not measured ---- */
  {
   auto*pn=clockNub();auto*p=startProvider(pn);
   auto*gn=gccNub(0x8150,true,true,4,1);
   resetGccRegs();setReg(0x00143000u,0x008,0x80000000u);
   gccRefStuckOff=true;gccMeasureHook=gccCounter;
   auto*g=startGcc(gn);
   assert(counted("detail=reference-not-running")==1);
   assert(counted("mux=0x53")==0&&counted("mux=0x9a")==0);
   assert(writes()==2);			/* the enable, and the restore that undoes it */
   assert(logged("phase=measure-done result="+std::to_string(kIOReturnNotReady)));
   IOQcomClockLedgerState ls;
   assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccMeasureReferenceLocalID,0,&ls)==kIOReturnSuccess);
   assert(ls.holders==0&&ls.pending==0&&ls.confirmed==0);
   assert(ls.transitions==2&&ls.confirmations==1);	/* the enable never landed */
   g->stop(gn);g->release();gn->release();
   p->stop(pn);p->release();pn->release();
   gccRefStuckOff=false;
   assert(!live&&!liveMaps);
  }
  /* ---- a counter that never finishes is bounded, and the restore still runs ---- */
  {
   auto*pn=clockNub();auto*p=startProvider(pn);
   auto*gn=gccNub(0x8150,true,true,4,1);
   resetGccRegs();setReg(0x00143000u,0x008,0x80000000u);
   gccCountStuck=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
   auto*g=startGcc(gn);
   assert(counted("detail=done-timeout")==2);	/* both samples give up */
   assert(gccDelayCalls==2*kIOQcomGccMeasurePollTries);	/* and they give up on time */
   assert(logged("phase=measure-done result="+std::to_string(kIOReturnTimeout)));
   assert(logged("restores=5 mismatches=0"));
   assert(regs[0x00143008u]==0x80000000u&&regs[0x00162000u]==0);
   g->stop(gn);g->release();gn->release();
   p->stop(pn);p->release();pn->release();
   gccCountStuck=false;gccMeasureHook=nullptr;
   assert(!live&&!liveMaps);
  }
 /* ---- C2-03: the first write candidate, verified by halt status and neighbours ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1);
  messages.clear();resetGccRegs();clearKnobs();
  /* the C0-03 sample starts halted and disabled; the neighbours carry values
   * that a stray write would change */
  setReg(0x00133000u,0x008,0x80000000u);
  setReg(0x00133000u,0x00c,0x00000005u);
  setReg(0x00133000u,0x014,0x00000000u);
  setReg(0x0010b000u,0x048,0x00000001u);
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(counted("phase=gate result=0 clock-measure=0 clock-gate=1")==1);
  assert(logged("consumer=sweetclock-gate phase=request result=0 enable=0 off=1 value=0x80000000"));
  assert(logged("phase=request result=0 enable=0 off=1"));
  assert(writes()==1);
  assert(counted("phase=write-issued")==1);
  assert(logged("consumer=sweetclock-gate phase=write-issued result=0 stage=gate-enable write=1 value=0x80000001"));
  assert(gccDelayCalls==0);		/* the branch came up on the first read */
  assert(logged("consumer=sweetclock-gate phase=running result=0 enable=1 off=0 value=0x1 polls=0"));
  assert(logged("phase=gate-check result=0 neighbours=4 changed=0"));
  assert(logged("phase=completed result=0 token="));
  assert(logged("detail=sample-kept-until-reboot"));
  assert(logged("phase=gate-done result=0 writes=1 neighbours=4 changed=0 polls=0 hold=1"));
  /* the gate's read cost is counted, not estimated: the 19-read walk, one read
   * of the register before the store, the poll that came back clean on its
   * first read (one read for polls=0) and the four neighbours captured and
   * re-checked (0130 printed reads=29, which is this sum) */
  assert(g->fReads==kIOQcomGccSnapshotCount+2+6+1+1+8);
  assert(logged("phase=start result=0 windows=4 snapshot=11 reads="+
                std::to_string(kIOQcomGccSnapshotCount+2+6+1+1+8)));
  assert(g->fGateRunning&&g->fGateEnabled&&g->fGateNeighbourChanges==0);
  /* the sample is running and the card says so: the enable bit is kept */
  assert(regs[0x00133008u]==0x80000001u);
  /* neighbours byte-identical */
  assert(regs[0x0013300cu]==0x00000005u&&regs[0x00133014u]==0x00000000u);
  assert(regs[0x0010b048u]==0x00000001u);
  /* the token is held, not released: one holder, no release row */
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnSuccess);
  assert(ls.holders==1&&ls.desired==1&&ls.confirmed==1&&ls.pending==0);
  assert(ls.transitions==1&&ls.confirmations==1);
  assert(counted("phase=release")==0);
  assert(logged("detail=gate-incomplete")==false);
  /* the gate alone stores nothing beyond its own enable */
  assert(counted("phase=measure")==0&&counted("restores=")==0);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
  /* ---- C2-03 with C2-08: the enabled branch becomes the counter's third source ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,1,1);
  messages.clear();resetGccRegs();clearKnobs();
  /* the sample starts halted, and so does the C2-08 XO/4 reference it will be
   * compared against: measure saves that branch, so it must be off to begin */
  setReg(0x00133000u,0x008,0x80000000u);
  setReg(0x00143000u,0x008,0x80000000u);
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(logged("phase=gate result=0 clock-measure=1 clock-gate=1"));
  /* the C0-03 S2 branch is measured through the C2-08 machinery at its own mux */
  assert(counted("consumer=sweetclock-measure phase=measure result=0 mux=0x99")==1);
  assert(logged("name=gcc_pdm_xo4_clk consumer=sweetclock-measure phase=measure result=0 mux=0x99"));
  /* the counter and the descriptor now agree on the same clock: with the XO
   * parent the comparison is a real check, not 4.8 MHz against itself */
  assert(logged("resource=cc1:0x4 name=gcc_pdm_xo4_clk consumer=sweetclock-measure "
                "phase=measure-compare result=0 decoded-hz=19200000 measured-hz=19199084"));
  assert(counted("consumer=sweetclock-measure phase=measure result=0 mux=")==3);	/* running, stopped, the gate */
  /* 23 measure stores + 1 gate store + 7 for the third sample */
  assert(writes()==23+1+7);
    assert(logged("phase=measure-done result=0 writes=31"));
  assert(logged("restores=5 mismatches=0"));
  assert(counted("phase=gate-done result=0")==1);
  /* the gate freed nothing: the reference restore must not touch its register */
  assert(regs[0x00133008u]==0x80000001u);
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnSuccess);
  assert(ls.holders==1&&ls.desired==1&&ls.confirmed==1);
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccMeasureReferenceLocalID,0,&ls)==kIOReturnSuccess);
  assert(ls.holders==0&&ls.desired==0&&ls.confirmed==0);
  assert(logged("detail=gate-incomplete")==false);
  /* The ring's auditor can be pointed at this case: with the dump requested the
   * fixture prints the gate+measure rows in the device vocabulary, so the same
   * rows that just passed here are re-read by the offline auditor. */
  /* DUMP_ROWS_HOOK */
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-03 refuses a branch it does not own, and a state it cannot explain ---- */
 {	/* somebody else's enable bit: no store, no ledger demand, no undoing it */
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1);
  messages.clear();resetGccRegs();clearKnobs();
  /* resetGccRegs leaves the PDM row at ENABLE on a real device image */
  setReg(0x00133000u,0x008,0x00000001u);
  gccMeasureHook=gccCounter;
  auto*g=startGcc(gn);
  assert(counted("detail=already-enabled")==1);
  assert(writes()==0&&!g->fGateRunning);
  assert(regs[0x00133008u]==0x00000001u);
  assert(counted("phase=gate-done")==0&&counted("phase=transition")==0);
  /* the refusal comes before the ledger exists: no demand was ever recorded */
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnNotFound);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {	/* disabled but not halted: the halt check cannot verify anything */
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1);
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x00000000u);	/* no ENABLE, no CLK_OFF */
  gccMeasureHook=gccCounter;
  auto*g=startGcc(gn);
  assert(counted("detail=halt-not-set")==1);
  assert(writes()==0&&!g->fGateRunning);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  assert(!live&&!liveMaps);
 }
 {	/* the ADT value decides before any window is touched */
  messages.clear();resetGccRegs();
  auto*gn=gccNub(0x8150,true,true,4,0,2);
  auto*g=fixtureAlloc<IOQcomGCC>();assert(!g->start(gn));
  assert(logged("detail=bad-clock-gate value=0x2"));
  assert(g->fReads==0&&writes()==0);
  g->release();gn->release();assert(!live&&!liveMaps);
  messages.clear();
  auto*shortNub=gccNub(0x8150,true,true,4,0,3);
  auto*g2=fixtureAlloc<IOQcomGCC>();assert(!g2->start(shortNub));
  assert(logged("detail=bad-clock-gate length=3"));
  assert(g2->fReads==0&&writes()==0);
  g2->release();shortNub->release();assert(!live&&!liveMaps);
 }
 /* ---- C2-03: a halted branch is bounded, and keeps the state it was given ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1);
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  gccGateStuckOff=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(counted("detail=halt-timeout")==2);	/* the running row, then the card's verdict */
  assert(logged("polls=2500"));
  assert(gccDelayCalls==(int)kIOQcomGccGatePollTries);	/* bounded, not unbounded */
  assert(!g->fGateRunning);
  assert(writes()==1&&regs[0x00133008u]==0x80000001u);	/* the store is not undone */
  assert(logged("phase=gate-done result="+std::to_string(kIOReturnTimeout)+" writes=1"));
  assert(logged("hold=0 detail=halt-timeout"));
  /* the demand goes back: nothing is held for a clock that never ran */
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnSuccess);
  assert(ls.holders==0&&ls.desired==0&&ls.confirmed==0);
  /* the enable landed but was never proven: the demand closes as owed */
  assert(ls.pending==1&&ls.transitions==2&&ls.confirmations==0);
  /* and start() reports the incomplete card once */
  assert(counted("detail=gate-incomplete")==1);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccGateStuckOff=false;gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-03: a neighbour that moves fails the card, and says which one ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1);
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  setReg(0x00133000u,0x014,0x00000000u);
  gccNeighbourShift=true;gccMeasureHook=gccCounter;
  auto*g=startGcc(gn);
  assert(counted("detail=changed")==1);
  assert(logged("phase=neighbours result="+std::to_string(kIOReturnIOError)+" detail=changed"));
  assert(logged("phase=gate-check result="+std::to_string(kIOReturnIOError)+" neighbours=4 changed=1"));
  assert(g->fGateNeighbourChanges==1);
  assert(logged("phase=gate-done result="+std::to_string(kIOReturnIOError)+" writes=1"));
  assert(logged("hold=1"));
  assert(counted("detail=gate-incomplete")==1);
  /* the branch still ran and is still on: the card fails the proof, not the write */
  assert(g->fGateRunning&&regs[0x00133008u]==0x80000001u);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccNeighbourShift=false;gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
  assert(!live&&!liveMaps&&rawBlocks==0);
 /* ---- C2-04: the disable retracts the enable, proves the halt, hands the demand back ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,1);
  messages.clear();resetGccRegs();clearKnobs();
  /* the C0-03 sample starts halted; the neighbours carry values a stray write
   * would change, and the same set is checked around the disable store */
  setReg(0x00133000u,0x008,0x80000000u);
  setReg(0x00133000u,0x00c,0x00000005u);
  setReg(0x00133000u,0x014,0x00000000u);
  setReg(0x0010b000u,0x048,0x00000001u);
  gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(counted("phase=gate result=0 clock-measure=0 clock-gate=1 clock-disable=1")==1);
  /* enable, disable, enable: three stores, each announced once, and the second
   * enable is the C2-03 path verbatim, so its rows appear twice */
  assert(writes()==3);
  assert(counted("phase=write-issued")==3);
  assert(counted("consumer=sweetclock-gate phase=write-issued")==2);
  assert(logged("consumer=sweetclock-gate phase=write-issued result=0 stage=gate-enable write=1 value=0x80000001"));
  /* the store is a read-modify-write of what the branch reported: the halt bit
   * is hardware-owned and was low, so only the enable bit is withdrawn */
  assert(logged("consumer=sweetclock-disable phase=write-issued result=0 stage=disable write=2 value=0"));
  assert(counted("consumer=sweetclock-gate phase=write-issued result=0 stage=gate-enable write=3")==1);
  assert(logged("consumer=sweetclock-disable phase=disable-request result=0 enable=1 off=0 value=0x1"));
  assert(logged("consumer=sweetclock-disable phase=halt result=0 enable=0 off=1 value=0x80000000 polls=0"));
  assert(logged("consumer=sweetclock-disable phase=disable-check result=0 neighbours=4 changed=0"));
  assert(logged("phase=disable-done result=0 writes=2 neighbours=4 changed=0 polls=0 hold=0 last-holder=1 detail=sample-halted"));
  /* the release is the halted verdict, not a bare withdraw: stopped=true shows
   * up as confirmed=0/pending=0 and the confirmation count moves */
  assert(counted("phase=release result=0")==1);
  assert(logged("resource=cc1:0x4 phase=release result=0 token=1 holders=0 desired=0 pending=0 confirmed=0 transitions=2 confirmations=2"));
  /* and the recovery ran: a second gate pass, a new demand, the branch running */
  assert(counted("phase=gate-done result=0")==2);
  assert(logged("phase=gate-done result=0 writes=3 neighbours=4 changed=0 polls=0 hold=1"));
  assert(counted("phase=confirm result=0")==2);
  assert(logged("phase=start result=0 detail=disable-incomplete")==false);
  assert(counted("consumer=sweetclock-disable phase=reenable")==0);
  assert(g->fReads==29+20);	/* the gate's 29 reads plus the same pass twice more */
  assert(regs[0x00133008u]==0x80000001u);
  assert(regs[0x0013300cu]==0x00000005u&&regs[0x00133014u]==0x00000000u);
  assert(g->fGateRunning&&g->fGateTokenHeld&&g->fGateToken==2);
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnSuccess);
  assert(ls.holders==1&&ls.desired==1&&ls.pending==0&&ls.confirmed==1);
  assert(ls.transitions==3&&ls.confirmations==3);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-04 guards: a disable without the demand, or of a branch it did not leave running ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,0);	/* gate only: no disable opt-in */
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(logged("phase=gate result=0 clock-measure=0 clock-gate=1 clock-disable=0"));
  assert(writes()==1);
  /* absent opt-in: the card is not armed at all, and says so without a store */
  assert(g->disableClocks()==kIOReturnUnsupported);
  assert(counted("consumer=sweetclock-disable")==0);
  assert(writes()==1);
  /* armed, but the demand is not in hand: nothing may be released that the
   * ledger does not hold for this driver */
  messages.clear();
  g->fDisableEnabled=true;
  g->fGateTokenHeld=false;g->fGateToken=0;
  assert(g->disableClocks()==kIOReturnNotReady);
  assert(logged("detail=no-token hold=0"));
  assert(writes()==1);
  /* handed a branch that never carried the enable this driver wrote: with the
   * fixture's plain register file neither bit is set */
  g->fGateTokenHeld=true;g->fGateToken=1;
  setReg(0x00133000u,0x008,0x00000000u);
  assert(g->disableClocks()==kIOReturnNotReady);
  assert(logged("detail=not-enabled enable=0 off=0 value=0"));
  /* and the same handover on a device whose halt status follows the enable bit:
   * the branch was already halted by somebody else */
  gccHaltFollowsEnable=true;
  assert(g->disableClocks()==kIOReturnNotReady);
  assert(logged("detail=already-halted enable=0 off=1 value=0x80000000"));
  gccHaltFollowsEnable=false;
  assert(writes()==1);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-04: a halt that never arrives keeps the demand and the branch ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,1);
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  gccDisableStuckRunning=true;gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(logged("consumer=sweetclock-disable phase=halt result="+std::to_string(kIOReturnTimeout)+
                " enable=0 off=0 value=0 polls="+std::to_string(kIOQcomGccDisablePollTries)+
                " writes=2 hold=1 detail=halt-timeout"));
  assert(counted("phase=disable-check")==0);
  assert(counted("phase=release")==0);
  assert(logged("phase=disable-done")==false);
  assert(logged("detail=disable-incomplete disable-result="+std::to_string(kIOReturnTimeout)));
  assert(writes()==2);		/* enable and the disable store; nothing undone */
  assert(gccDelayCalls==kIOQcomGccDisablePollTries);
  assert(g->fGateRunning&&g->fGateTokenHeld&&g->fGateToken==1);
  assert(regs[0x00133008u]==0x00000000u);	/* as stored: the halt bit never rose */
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnSuccess);
  assert(ls.holders==1&&ls.desired==1&&ls.pending==0&&ls.confirmed==1&&ls.transitions==1);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-04: a neighbour that moved keeps the demand even though the halt happened ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,1);
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  setReg(0x00133000u,0x00c,0x00000005u);
  setReg(0x00133000u,0x014,0x00000000u);
  gccDisableNeighbourShift=true;gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(logged("phase=neighbours result="+std::to_string(kIOReturnIOError)+" detail=changed"));
  assert(logged("consumer=sweetclock-disable phase=disable-check result="+std::to_string(kIOReturnIOError)+
                " neighbours=4 changed=1"));
  assert(logged("phase=disable-done result="+std::to_string(kIOReturnIOError)+
                " writes=2 neighbours=4 changed=1 polls=0 hold=1 detail=neighbour-changed"));
  assert(counted("phase=release")==0);
  assert(logged("detail=disable-incomplete disable-result="+std::to_string(kIOReturnIOError)));
  assert(writes()==2);		/* and no re-enable: the card will not pretend */
  assert(g->fGateTokenHeld&&g->fGateToken==1);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-04: the opt-in is validated before any window is touched ---- */
 {
  messages.clear();resetGccRegs();
  auto*gn=gccNub(0x8150,true,true,4,0,1,2);
  auto*g=fixtureAlloc<IOQcomGCC>();assert(!g->start(gn));
  assert(logged("detail=bad-clock-disable value=0x2"));
  assert(g->fReads==0&&writes()==0);
  g->release();gn->release();assert(!live&&!liveMaps);
  messages.clear();
  auto*shortNub=gccNub(0x8150,true,true,4,0,1,3);
  auto*g2=fixtureAlloc<IOQcomGCC>();assert(!g2->start(shortNub));
  assert(logged("detail=bad-clock-disable length=3"));
  assert(g2->fReads==0&&writes()==0);
  g2->release();shortNub->release();assert(!live&&!liveMaps);
  messages.clear();
  /* a disable of a branch this driver never opened is refused at start: the
   * retraction would be aimed at a state no card here can explain */
  auto*loneNub=gccNub(0x8150,true,true,4,0,0,1);
  auto*g3=fixtureAlloc<IOQcomGCC>();assert(!g3->start(loneNub));
  assert(logged("detail=clock-disable-needs-gate clock-gate=0 clock-disable=1"));
  assert(g3->fReads==0&&writes()==0);
  g3->release();loneNub->release();assert(!live&&!liveMaps);
 }
 /* ---- C2-05: two consumers share the branch the gate opened, and only the
  * last of them may retract it ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,1,1);	/* gate + disable + share */
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  setReg(0x00133000u,0x00c,0x00000005u);
  setReg(0x00133000u,0x014,0x00000000u);
  gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  /* the opt-in row names the third switch, and the disable keeps its own name
   * even though it was the shared path that ran */
  assert(counted("phase=gate result=0 clock-measure=0 clock-gate=1 clock-disable=1 clock-share=1")==1);
  /* two shared acquisitions: the gate opened this clock in this boot, so neither
   * may report a transition of its own */
  assert(logged("consumer=sweetclock-share-a phase=share-acquire result=0 token=2 holders=2 opened=0"));
  assert(logged("consumer=sweetclock-share-b phase=share-acquire result=0 token=3 holders=3 opened=0"));
  assert(logged("consumer=sweetclock-share phase=share result=0 consumers=2 holders=3 clock-share=1 clock-gate=1 clock-disable=1"));
  /* the gate and the first consumer hand their demands back while the branch is
   * still enabled: each release reads the CBCR first, so every non-last release
   * is a row and not an assumption */
  assert(logged("consumer=sweetclock-gate phase=share-release result=0 token=1 holders=2 last-holder=0 running=1 value=0x1"));
  assert(logged("consumer=sweetclock-share-a phase=share-release result=0 token=2 holders=1 last-holder=0 running=1 value=0x1"));
  assert(logged("resource=cc1:0x4 phase=release result=0 token=1 holders=2 desired=1 pending=0 confirmed=1 transitions=1 confirmations=1"));
  assert(logged("resource=cc1:0x4 phase=release result=0 token=2 holders=1 desired=1 pending=0 confirmed=1 transitions=1 confirmations=1"));
  /* nothing was stored between the gate's own store and the last release */
  long lastRow=rowAt("consumer=sweetclock-share-b phase=share-last result=0 token=3 holders=1 action=retract");
  long firstStore=rowAt("consumer=sweetclock-share-b phase=write-issued result=0 stage=share-disable write=2 value=0");
  long aRelease=rowAt("consumer=sweetclock-share-a phase=share-release");
  long gateRelease=rowAt("consumer=sweetclock-gate phase=share-release");
  assert(gateRelease>0&&aRelease>gateRelease&&lastRow>aRelease&&firstStore>lastRow);
  assert(counted("consumer=sweetclock-share-a phase=write-issued")==0);
  assert(counted("consumer=sweetclock-share-b phase=share-release result=0")==0);	/* B is the last: it retracts instead */
  /* the last holder's release is the C2-04 contract verbatim, attributed to the
   * consumer and stage that caused it */
  assert(logged("consumer=sweetclock-share-b phase=disable-request result=0 enable=1 off=0 value=0x1"));
  assert(logged("consumer=sweetclock-share-b phase=halt result=0 enable=0 off=1 value=0x80000000 polls=0"));
  assert(logged("consumer=sweetclock-share-b phase=disable-check result=0 neighbours=4 changed=0"));
  assert(logged("consumer=sweetclock-share-b phase=disable-done result=0 writes=2 neighbours=4 changed=0 polls=0 hold=0 last-holder=1 detail=sample-halted"));
  assert(logged("resource=cc1:0x4 phase=release result=0 token=3 holders=0 desired=0 pending=0 confirmed=0 transitions=2 confirmations=2"));
  assert(logged("consumer=sweetclock-share phase=share-done result=0 writes=3 consumers=2 retracted=1 last-holder=1 holders=0 detail=last-release-retracted"));
  /* and the recovery is the C2-03 enable again: the branch is running under a
   * new demand, which is the state the single-consumer card also leaves */
  assert(counted("phase=write-issued")==3);
  assert(logged("consumer=sweetclock-gate phase=write-issued result=0 stage=gate-enable write=3 value=0x80000001"));
  assert(logged("phase=gate-done result=0 writes=3 neighbours=4 changed=0 polls=0 hold=1"));
  assert(regs[0x00133008u]==0x80000001u);
  assert(regs[0x0013300cu]==0x00000005u&&regs[0x00133014u]==0x00000000u);
  assert(g->fGateRunning&&g->fGateTokenHeld&&g->fGateToken==4);
  assert(g->fShareToken[0]==0&&g->fShareToken[1]==0);
  assert(g->fShareHolders==1);
  assert(g->fDisableEnabled&&g->fShareEnabled);
  /* the ledger ends exactly where the C2-04 ring ends: one demand, satisfied */
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnSuccess);
  assert(ls.holders==1&&ls.desired==1&&ls.pending==0&&ls.confirmed==1);
  assert(ls.transitions==3&&ls.confirmations==3);
  assert(counted("phase=confirm result=0")==2);
  assert(counted("phase=share-incomplete")==0&&counted("detail=disable-incomplete")==0);
  /* the C2-04 chain plus three: the CBCR read that heads the shared pass and one
   * read per non-last release, each proving the branch was still enabled when
   * the demand came back */
  assert(g->fReads==49+3);
  assert(writes()==3);
  /* a token that was already handed back is not a handle any more */
  bool last=true;
  assert(p->ledgerRelease(3,false,&last)==kIOReturnNotFound);
  assert(!last);
  assert(g->fShareToken[0]==0&&g->fShareToken[1]==0);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-05 guards: the opt-in stands on both cards below it ---- */
 {
  messages.clear();resetGccRegs();
  auto*gn=gccNub(0x8150,true,true,4,0,0,1,1);	/* share + disable, no gate */
  auto*g=fixtureAlloc<IOQcomGCC>();assert(!g->start(gn));
  assert(logged("detail=clock-share-needs-gate-disable clock-gate=0 clock-disable=1 clock-share=1"));
  assert(g->fReads==0&&writes()==0);
  g->release();gn->release();assert(!live&&!liveMaps);
  messages.clear();
  auto*n2=gccNub(0x8150,true,true,4,0,1,0,1);	/* share + gate, no disable */
  auto*g2=fixtureAlloc<IOQcomGCC>();assert(!g2->start(n2));
  assert(logged("detail=clock-share-needs-gate-disable clock-gate=1 clock-disable=0 clock-share=1"));
  assert(g2->fReads==0&&writes()==0);
  g2->release();n2->release();assert(!live&&!liveMaps);
  messages.clear();
  auto*n3=gccNub(0x8150,true,true,4,0,1,1,2);	/* a value the ADT never writes */
  auto*g3=fixtureAlloc<IOQcomGCC>();assert(!g3->start(n3));
  assert(logged("detail=bad-clock-share value=0x2"));
  assert(g3->fReads==0&&writes()==0);
  g3->release();n3->release();assert(!live&&!liveMaps);
  messages.clear();
  auto*n4=gccNub(0x8150,true,true,4,0,1,1,3);	/* a short property */
  auto*g4=fixtureAlloc<IOQcomGCC>();assert(!g4->start(n4));
  assert(logged("detail=bad-clock-share length=3"));
  assert(g4->fReads==0&&writes()==0);
  g4->release();n4->release();assert(!live&&!liveMaps);
 }
 /* ---- C2-05: an inherited clock with no references is not this driver's to end ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,1,1);
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000001u);	/* somebody else left it running */
  gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  /* the gate refuses to enable a branch it did not leave halted, so there is no
   * demand to share - and, crucially, no store from the sharing pass either */
  assert(logged("consumer=sweetclock-gate phase=request result="+std::to_string(kIOReturnNotReady)+" detail=already-enabled enable=1 off=0 value=0x1"));
  assert(logged("consumer=sweetclock-share phase=share result="+std::to_string(kIOReturnNotReady)+" detail=no-token hold=0"));
  assert(counted("stage=share-disable")==0);
  assert(writes()==0);
  assert(regs[0x00133008u]==0x80000001u);
  assert(logged("phase=start result=0 detail=share-incomplete share-result="+std::to_string(kIOReturnNotReady)));
  IOQcomClockLedgerState empty;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&empty)==kIOReturnNotFound);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-05: a ledger that lost the gate's demand refuses to share it ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,1);	/* gate + disable only */
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  unsigned before=writes();
  assert(g->fGateTokenHeld&&g->fGateToken==2);
  /* somebody releases the demand behind the driver's back while the clock keeps
   * running: the ledger now has no holder for this branch at all */
  bool last=false;
  assert(p->ledgerRelease(g->fGateToken,false,&last)==kIOReturnIOError);
  assert(last);
  assert(logged("phase=release result="+std::to_string(kIOReturnIOError)+" token=2 holders=0 desired=0 pending=1 confirmed=1 detail=hardware-still-on"));
  messages.clear();
  g->fShareEnabled=true;
  assert(g->shareClocks()==kIOReturnNotReady);
  /* the first acquisition would have claimed the transition that opened this
   * clock, so the pass names the lost owner and hands the reference back */
  assert(logged("consumer=sweetclock-share-a phase=share-acquire result=0 token="));
  assert(logged("holders=1 opened=1"));
  assert(logged("consumer=sweetclock-share-a phase=share-acquire result="+std::to_string(kIOReturnNotReady)));
  assert(logged("detail=ledger-lost-owner hold=1"));
  assert(logged("phase=share result="+std::to_string(kIOReturnNotReady)+" detail=acquire-failed released=1 hold=1"));
  /* the reference this pass took is handed back with stopped=false: the branch
   * is still running, so the ledger records the demand it cannot confirm rather
   * than a halt this pass never made */
  assert(counted("phase=release result="+std::to_string(kIOReturnIOError)+" token=")==1);
  assert(logged("detail=hardware-still-on"));
  assert(writes()==before);		/* not one store for a demand nobody held */
  assert(regs[0x00133008u]==0x80000001u);
  g->stop(gn);g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-05: the shared retraction is the C2-04 contract, faults included ---- */
 {
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,1,0);	/* the gate alone: no disable, no share */
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  assert(writes()==1&&g->fGateTokenHeld&&g->fGateToken==1);
  g->fDisableEnabled=true;
  g->fShareEnabled=true;
  /* a neighbour that moved during the last holder's store keeps the demand */
  messages.clear();
  gccDisableNeighbourShift=true;
  assert(g->shareClocks()==kIOReturnIOError);
  assert(logged("consumer=sweetclock-share-b phase=disable-check result="+std::to_string(kIOReturnIOError)+" neighbours=4 changed=1"));
  assert(logged("consumer=sweetclock-share-b phase=disable-done result="+std::to_string(kIOReturnIOError)+" writes=2 neighbours=4 changed=1 polls=0 hold=1 detail=neighbour-changed"));
  assert(counted("phase=release")==2);	/* the gate and A only: B keeps its demand */
  assert(writes()==2);
  assert(g->fShareToken[1]!=0);
  gccDisableNeighbourShift=false;
  /* one controller at a time: this driver's registration is the one the second
   * sample would collide with */
  g->stop(gn);g->release();gn->release();
  /* the halt never rises: the store is made, the poll is bounded, and the demand
   * stays with the last holder */
  auto*gn2=gccNub(0x8150,true,true,4,0,1,0);
  messages.clear();resetGccRegs();clearKnobs();
  setReg(0x00133000u,0x008,0x80000000u);
  gccDisableStuckRunning=true;gccHaltFollowsEnable=true;gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g2=startGcc(gn2);
  g2->fDisableEnabled=true;
  g2->fShareEnabled=true;
  messages.clear();
  gccDisableStuckRunning=true;
  assert(g2->shareClocks()==kIOReturnTimeout);
  assert(logged("consumer=sweetclock-share-b phase=halt result="+std::to_string(kIOReturnTimeout)+
                " enable=0 off=0 value=0 polls="+std::to_string(kIOQcomGccDisablePollTries)+
                " writes=2 hold=1 detail=halt-timeout"));
  assert(gccDelayCalls==kIOQcomGccDisablePollTries);
  assert(regs[0x00133008u]==0x00000000u);
  assert(logged("detail=halt-timeout"));
  IOQcomClockLedgerState ls;
  assert(p->ledgerInspect(kIOQcomCCGCC,kIOQcomGccGateLocalID,0,&ls)==kIOReturnSuccess);
  /* the last holder keeps its reference: the confirmed demand is still there,
   * held by the consumer that failed to end it rather than by the gate */
  assert(ls.holders==1&&ls.desired==1&&ls.pending==0&&ls.confirmed==1);
  assert(ls.transitions==1&&ls.confirmations==1);
  assert(g2->fShareToken[1]!=0&&g2->fShareToken[0]==0);
  assert(g2->fGateTokenHeld==false);	/* the gate handed its demand back */
  gccDisableStuckRunning=false;
  g2->stop(gn2);g2->release();gn2->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 /* ---- C2-07: the reset sample, one pulse on a stopped block ---- */
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,0,0,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  auto*g=startGcc(gn);
  /* the arm row names the block, the vendor reset id and the one field it owns,
   * and it comes before any store so a pass that dies early still shows intent */
  assert(logged("resource=gcc:0x14d000 phase=reset result=0 detail=armed "
                "name=gcc_npu reset-id=3 offset=0 bit=0 pulse-us=1"));
  /* the precondition is the probe's page read again: three voted branches halted
   * and unclaimed, one critical AHB, and a BCR that arrived released */
  assert(logged("resource=gcc:0x14d000 name=gcc_npu consumer=sweetclock-reset "
                "phase=reset-request result=0 detail=idle held=0 value=0 "
                "cfg=0x80000000 axi=0x80000000 trig=0x80000000 at=0x80000000"));
  /* the pulse itself: assert then release, both stores named and ordered, and
   * neither of them writes the status bit */
  assert(logged("consumer=sweetclock-reset phase=write-issued result=0 stage=reset-assert write=1 value=0x1"));
  assert(logged("phase=reset-assert result=0 asserted=1 bit=0 value=0x1 mask=0xfffffff"));
  assert(logged("consumer=sweetclock-reset phase=write-issued result=0 stage=reset-release write=2 value=0"));
  assert(logged("phase=reset-release result=0 released=1 bit=0 value=0 delay-us=1"));
  /* the block is back where it arrived and its page did not move */
  assert(logged("phase=reset-done result=0 writes=2 stores=2 pulsed=1 restored=1 "
                "collateral=1 held-arrival=0 before=0 after=0 delay-us=1"));
  /* exactly one vendor pulse width was spent: reset.c's udelay(map->udelay ?: 1) */
  assert(gccDelayCalls==1);
  assert(g->registerWrites()==2&&writes()==2);
  assert(regs[0x0014d000u]==0x0u);
  /* this image maps the fifth page without arming the probe: no probe rows, and
   * the start row says reset=1 instead of vote-probe=1 */
  assert(counted("phase=probe")==0&&counted("vote-probe")==0);
  assert(logged("planID=C2 resource=cc1 phase=start result=0 windows=5 snapshot=11 "
                "reads=30 writes=2 variant=0x8150 reset=1"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,0,0,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* somebody holds a vote on the branch this block would reset */
  setReg(0x0014d000u,0x008,0x00000001u);
  auto*g=startGcc(gn);
  assert(logged("phase=reset-request result="+std::to_string(kIOReturnNotReady)+
                " detail=reset-block-claimed claimed=1 running=0 held=0 value=0 writes=0"));
  /* the refusal is zero stores: the pulse never started */
  assert(g->registerWrites()==0&&writes()==0);
  assert(counted("stage=reset-assert")==0&&counted("phase=reset-done")==0);
  assert(logged("detail=reset-incomplete reset-result="+std::to_string(kIOReturnNotReady)));
  assert(!g->fResetDone&&regs[0x0014d000u]==0x0u);
  /* the other holder's bit is untouched */
  assert(regs[0x0014d008u]==0x00000001u);
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,0,0,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* no vote of ours, yet the aggregate is already up: running, not claimed */
  gccVoteHaltClear=true;
  auto*g=startGcc(gn);
  assert(logged("phase=reset-request result="+std::to_string(kIOReturnNotReady)+
                " detail=reset-block-running claimed=0 running=1 held=0 value=0 writes=0"));
  assert(g->registerWrites()==0&&writes()==0);
  assert(counted("stage=reset-assert")==0&&counted("phase=reset-done")==0);
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,0,0,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* the block arrived held in reset: the pulse releases it, and the third store
   * puts the arrival word back - the one durable side effect this card must not
   * have */
  setReg(0x0014d000u,0x000,0x00000001u);
  auto*g=startGcc(gn);
  assert(logged("phase=reset-request result=0 detail=idle held=1 value=0x1"));
  assert(logged("phase=reset-assert result=0 asserted=1 bit=0 value=0x1 mask=0xfffffff"));
  assert(logged("phase=reset-release result=0 released=1 bit=0 value=0 delay-us=1"));
  assert(logged("phase=reset-restore result=0 restored=1 value=0x1 mask=0xfffffff"));
  assert(logged("consumer=sweetclock-reset phase=write-issued result=0 stage=reset-restore write=3 value=0x1"));
  assert(logged("phase=reset-done result=0 writes=3 stores=3 pulsed=1 restored=1 "
                "collateral=1 held-arrival=1 before=0x1 after=0x1 delay-us=1"));
  assert(regs[0x0014d000u]==0x1u);
  assert(logged("planID=C2 resource=cc1 phase=start result=0 windows=5 snapshot=11 "
                "reads=31 writes=3 variant=0x8150 reset=1"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,0,0,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* a block that accepts the store and never reports the bit back: the assert
   * readback is the only place that can see it, and the pass has to say so
   * rather than continue into a release of a pulse that never started */
  gccResetWontLatch=true;
  auto*g=startGcc(gn);
  assert(logged("phase=reset-assert result=0 asserted=0 bit=0 value=0 mask=0xfffffff"));
  assert(logged("phase=reset-done result="+std::to_string(kIOReturnNotReady)+
                " writes=2 stores=2 pulsed=0 restored=0 collateral=0 before=0 observed=0 "
                "detail=assert-not-landed"));
  assert(counted("stage=reset-release")==0);
  assert(regs[0x0014d000u]==0x0u);
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 {
  messages.clear();
  auto*pn=clockNub();auto*p=startProvider(pn);
  auto*gn=gccNub(0x8150,true,true,4,0,0,0,0,0,0,1);clearKnobs();
  gccMemoryCount=5;resetGccRegs();mapCalls.clear();
  gccMeasureHook=gccCounter;gccDelayCalls=0;
  /* the pulse reached a neighbour in its own page: the four CBCRs read before
   * and after are the only witness, and a pass that ignored them would call
   * this a clean reset */
  gccResetMovedNeighbour=true;
  auto*g=startGcc(gn);
  assert(logged("phase=reset-done result="+std::to_string(kIOReturnNotReady)+
                " writes=2 stores=2 pulsed=1 restored=1 collateral=0 held-arrival=0 "
                "before=0 after=0 delay-us=1"));
  assert(logged("consumer=sweetclock-reset phase=reset-done result="+
                std::to_string(kIOReturnNotReady)+" detail=collateral-moved moved=1"));
  g->release();gn->release();
  p->stop(pn);p->release();pn->release();
  gccMeasureHook=nullptr;
  assert(!live&&!liveMaps);
 }
 {	/* the property itself must be a word holding 0 or 1 */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,0,0,3);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();resetGccRegs();
  assert(!g->start(n));
  assert(counted("detail=bad-clock-reset")==1);
  assert(logged("detail=bad-clock-reset length=3"));
  assert(mapCalls.empty());
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* a value the ADT never writes is refused with its own row */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,0,0,2);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();resetGccRegs();
  assert(!g->start(n));
  assert(logged("detail=bad-clock-reset value=0x2"));
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* one boot walks one write contract: a vote and a reset cannot share it */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,1,1,1);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccMemoryCount=5;resetGccRegs();
  assert(!g->start(n));
  assert(logged("detail=clock-reset-needs-no-vote clock-reset=1 clock-vote=1"));
  assert(mapCalls.empty());
  g->release();n->release();assert(!live&&!liveMaps);
 }
 {	/* the probe and the reset both own the fifth page, and one map row says
	 * which card mapped it: the pair is refused before either pass runs */
  messages.clear();mapCalls.clear();
  auto*n=gccNub(0x8150,true,true,4,0,0,0,0,1,0,1);auto*g=fixtureAlloc<IOQcomGCC>();
  clearKnobs();gccMemoryCount=5;resetGccRegs();
  assert(!g->start(n));
  assert(logged("detail=clock-reset-needs-no-probe clock-reset=1 clock-vote-probe=1"));
  assert(mapCalls.empty());
  assert(counted("phase=reset ")==0);	/* the arm row is downstream of the check */
  g->release();n->release();assert(!live&&!liveMaps);
 }
 printf("PASS: actual C2-01/C2-02/C2-08/C2-03 GCC backend; ADT-matched identity (abi/variant) and "
        "window refusals (absent/address/length/no-base) with clean unmapping, bounded "
        "provider wait, four mapped windows and eleven snapshots, narrow aligned "
        "barriered read-only accessor with out-of-bounds refusal, clk_rcg2 decode "
        "vectors (no-division, divX2, widest divider, invalid selector, unsupported "
        "mode, update pending, ROOT_OFF), branch halt classes, provider binding and "
        "domain admission, opt-in listing of the real backend, zero MMIO writes by "
        "default, and the gated C2-08 measurement candidate: 23 ordered stores behind "
        "one 607-byte-safe ADT gate, a ledger-acquired XO/4 reference, short/full counter "
        "runs with a bounded poll, NotRunning on equal counts, a C2-02 cross-check, and a "
        "reverse-ordered read-back-verified restore of all five saved registers "
        "with the branch halt status masked out of the comparison, and the C2-03 branch "
        "gate: one store behind its own ADT opt-in, halt verified with a bounded poll, "
        "neighbours proven unmoved, a halted branch that keeps its state and releases "
        "its demand, refusals for an already-enabled or unhalted sample, and the gated "
        "branch reused as the counter's third source, and the C2-05 sharing pass: two "
        "consumers on the gate's one demand, non-last releases that read the branch and "
        "store nothing, the last release retracting it and the branch taken again, "
        "opt-in refusals for a share without either card below it, and faults that keep "
        "the demand with the holder that failed, and the C2-06 vote: one ballot "
        "placed behind its own opt-in and withdrawn in the same pass, with refusals "
        "for a vote somebody already holds and for an aggregate the card cannot "
        "explain, and the C2-07 reset sample: one vendor-width pulse on a block "
        "proven stopped, the arrival word put back when the block arrived held, "
        "refusals for a claimed or running block, for a vote or a probe armed "
        "beside it, and a pass that calls a neighbour moving inside the page a "
        "failed reset, and the C5-04 divider: the one fixed-parent sample moved "
        "between its two legal encodings and put back byte-identically, with "
        "exact-table-only rates, an already-encoded request that stores nothing, "
        "and named refusals for a branch, an unknown ID, a pending update, an "
        "enabled root, a mux mode this card does not own, an unknown source, a "
        "parent without a known rate, a field the block did not take, and a block "
        "that never finishes the update, and the C5-05 parent: an identity "
        "resolved to the selector the sample's own map gives it, the same request "
        "reported as already encoded with 0->0 rather than as a mux that moved, "
        "name-bearing refusals for a source the map does not list (priced, so the "
        "word is the map's and not the table's), for a listed source this tree "
        "cannot price, and for an identity no word exists for, and a neighbour bit "
        "outside the three fields the store owns caught as stray-bits, and the "
        "C5-06 fraction: six requests the integer table cannot produce, each "
        "answered with the instrument that could not carry it - the counter's "
        "absent width for a ratio the five-bit divider field cannot spell, the "
        "table's own gap for the one ratio the field can spell but the vendor's "
        "frequency table does not list, and a separate word for a pair that does "
        "not reduce into two 32-bit words - with every answer checked against a "
        "reference computed from the vendor rules rather than from the ladder\n");
 return 0;
}
'''


# C5-06: the six fractional refusals are decided twice. The kernel decides them in
# C++; this reference decides the same questions in Python from the vendor's own
# rules - the source-divider field is 2/(d+1) over whole parent ticks, and the
# sample declares mnd_width = 0 (gcc-sm8150.c and the ADT) - so an agreement
# between the two is evidence and not a tautology. The reference never reads the
# ladder: it answers "which instrument could have carried this rate".
_C506_XO = 19200000
_C506_WIDTH = 0          # mnd_width of gcc_pdm2_clk_src, as the vendor declares it
def _c506_reference(hz):
    if not hz:
        return 'rate-unsupported', 0, 1, False, 'no word encodes silence'
    g = _gcd(_C506_XO, hz)
    num, den = hz // g, _C506_XO // g
    if num > 0xffffffff or den > 0xffffffff:
        return 'ratio-overflow', num, den, False, 'the counter holds two 32-bit words'
    if num == den:
        divider = True
    else:
        step = 2 * den
        divider = (step % num == 0 and step // num >= 2 and step // num - 1 <= 0x1f)
    if divider:
        return 'rate-unsupported', num, den, True, 'the field can spell it, the table does not carry it'
    if not _C506_WIDTH:
        return 'mnd-width-zero', num, den, False, 'the field cannot spell it and the type has no counter'
    return 'mnd-spellable', num, den, False, 'a width-bearing type would take it'
_C506_CASES = [
    ('three fifths of the crystal', _C506_XO * 3 // 5),
    ('five eighths of the crystal', _C506_XO * 5 // 8),
    ('twice the crystal, which the divider cannot do', _C506_XO * 2),
    ('two thirds, the one ratio the field itself can spell', _C506_XO * 2 // 3),
    ('zero hertz', 0),
    ('the crystal scaled past a 32-bit numerator', _C506_XO << 33),
]
_c506_rows = []
for _label, _hz in _C506_CASES:
    _word, _num, _den, _spellable, _why = _c506_reference(_hz)
    assert _word != 'mnd-spellable', (_label, 'the reference must not expect a store')
    _c506_rows.append(
        '  { /* %s: %d/%d of the crystal - %s */\n'
        '   const uint64_t wanted=%dull;\n'
        '   memset(&rate,0,sizeof rate);\n'
        '   assert(g->setClockRate(5,wanted,&rate)==kIOReturnUnsupported);\n'
        '   assert(rate.stores==0&&rate.polls==0);\n'
        '   assert(rate.loads==2);	/* the two reads the verdict is made after */\n'
        '   assert(rate.requestedHz==wanted&&rate.fromHz==19200000);\n'
        '   assert(std::string(rate.detail)=="%s");\n'
        '  }' % (_label, _num, _den, _why, _hz, _word))
assert '/* C5_06_CASES */' in tests
tests = tests.replace('/* C5_06_CASES */', '\n'.join(_c506_rows))
# The reference is only worth its name if it disagrees with something: a rate the
# divider field can spell must not be answered by the width word, and one it
# cannot must not be answered by the table.
assert _c506_reference(_C506_XO * 2 // 3)[0] == 'rate-unsupported'
assert _c506_reference(_C506_XO * 3 // 5)[0] == 'mnd-width-zero'

# The C2-03 row dump exists only when a caller asks for it: the shipped fixture
# is one program, and the auditor replay must read the rows this build printed.
if os.environ.get('MH2LM_GCC_DUMP_ROWS'):
    assert tests.count('/* DUMP_ROWS_HOOK */') == 1
    tests = tests.replace('/* DUMP_ROWS_HOOK */',
                          'for(auto&m:messages)printf("%s\\n",m.c_str());')

with tempfile.TemporaryDirectory(prefix='mh2lm-gcc-') as temp:
    cpp = Path(temp)/'test.cpp'
    cpp.write_text(prelude+extra+header+gcc_header+provider+gcc_source+tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-gcc-kept.cpp').write_text(cpp.read_text())
    binary = Path(temp)/'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '')+':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '')+':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)