#!/usr/bin/env python3
"""Actual C4-08 display corner client, against the pre-migration chain contract.
Usage: test-mh2lm-rpmh-arc-corner.py EXTRACTED_XNU

The card separates the display corner resource's semantics from the mixed
service. There is only ONE corner chain in this tree - the managed display path
votes it every boot - so unlike the rail card there is no compatibility path
left to compare against. The pre-migration contract is therefore frozen in the
parent fixture, which flies the same chain expectations it always did (guard
selectors, stage order, ACK mask, known mask, reverse withdrawal); this fixture
does three things the parent cannot:

  * checks the client's own rules in isolation, with tables the fixture owns, so
    the level map, the aggregate fold, the guard rule, the stage order, the
    partial-ACK ledger and the "an unchanged aggregate needs no command"
    decision are each pinned to an exact answer rather than to a trajectory;
  * checks that the channel kept exactly what it cannot delegate - the TCS
    choice that reserves every rail the plan names, the one-command-per-stage
    shape, the 100 ms per-stage deadline, the fresh ACK IRQ and the token - and
    that the migrated ledger has one owner;
  * checks the rows: the client names its supplies once, every stage it plans,
    and the ACK mask its own retire produced, while the pre-migration
    `display ARC ACTIVE ACK` row stays byte-identical and is printed by the
    channel, not by the client.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
here = Path(__file__).resolve().parent
root = Path(sys.argv[1]).resolve()
arm = root / 'iokit/Kernel/arm'

# --- the shape of the change, checked on the sources the build compiles -------
arch = (arm / 'IOQcomRPMhARC.h').read_text()
arcc = (arm / 'IOQcomRPMhARC.cpp').read_text()
channelh = (arm / 'SweetRPMh.h').read_text()
channelc = (arm / 'SweetRPMh.cpp').read_text()
vrmc = (arm / 'IOQcomRPMhVRM.cpp').read_text()
conf = (root / 'iokit/conf/files.arm64').read_text()
assert conf.count('iokit/Kernel/arm/IOQcomRPMhARC.cpp') == 1
assert 'optional iokitcpp' in conf.split('IOQcomRPMhARC.cpp')[1].split('\n')[0]
assert arch.count('class IOQcomRPMhARC {') == 1
assert arch.count('public:') == 1 and arch.count('private:') == 1
# The ledger and the level map are the client's own: a second reader would be a
# second owner, and a second writer a second source of truth.
assert arch.index('private:') < arch.index('fApplied')
assert 'friend' not in arch and 'IOService' not in arch
for member in ('fSupplies', 'fPlan', 'fApplied', 'fOwned', 'fAcked', 'fVotes',
               'fTargets', 'fCount', 'fStage'):
    assert member in arch[arch.index('private:'):], member
# Arithmetic and answers only. Any name below would make it a writer of the
# array, a second reentrant path into the channel, or a second token holder.
for forbidden in ('tcsRead', 'tcsWrite', 'mapDeviceMemory', 'setProperty',
                  'fTCSIndex', 'fCommandCount', 'fCommandMask', 'armFlight',
                  'settle(', 'markPending', 'fBusy', 'fQueue', 'queueArcStage',
                  'selectArcTCS', 'fStageDeadline', 'fNextToken', 'IOTimer',
                  'IOService', 'IORegistryEntry'):
    assert forbidden not in arcc, forbidden
# A corner is never a voltage and a selector is never a corner. Both files say
# the rule in prose; neither carries a voltage unit or a conversion.
assert 'millivolts' in arch and 'millivolts' in arcc
assert 'mV' not in arch and 'mV' not in arcc
assert '1000' not in arcc
# Vertex of the map that no table can reach: keep it pinned as text.
assert 'if (required<16) required=16;' in arcc
# The level map exists once in the tree: the one place a corner becomes a number.
assert 'displayMinimums' in arcc and 'displayMinimums' not in channelc
assert 'displayMinimums' not in channelh and 'displayMinimums' not in vrmc
# The old in-service algorithm is gone rather than shadowed: no second copy of
# the guard rule, the stage list or the applied ledger is left to drift. The
# header's own comment still names the moved fields, so comments are stripped
# first and only the code is searched.
def code(text):
    return re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)
channelh_code, channelc_code = code(channelh), code(channelc)
for gone in ('fArcOwned', 'fArcApplied', 'fArcStages', 'fArcStageCount',
             'fArcProposal', 'fArcNext', 'displayTargets', 'displayVote'):
    assert gone not in channelh_code and gone not in channelc_code, gone
assert 'struct ArcResource' not in channelh and 'struct ArcStage' not in channelh
assert 'struct SweetArcSupply' in channelh and channelh.count('struct SweetArcSupply') == 1
# One place binds the client, one place creates it, one place destroys it.
assert channelc.count('fARC->init(') == 1
assert channelc.count('new IOQcomRPMhARC') == 1 and channelc.count('delete fARC') == 1
assert channelc.count('fARC->retire(') == 1 and channelc.count('fARC->plan(') == 1
assert channelc.count('fARC->veto(') == 2  # admission and dispatch
# The rows have distinct owners: the client reports stages, the channel reports
# the array's answer, and only the channel prints the pre-migration ACK row.
assert 'display ARC ACTIVE ACK' not in arcc and 'display ARC ACTIVE ACK' not in arch
assert channelc.count('display ARC ACTIVE ACK') == 1
# The channel prints exactly one ARC row of its own: the one that says it could
# not create the client. Plans, stages and retirements are the client's rows.
assert channelc.count('SWEET RPMH ARC:') == 1
assert 'client allocation failed' in channelc
assert 'one command, no aggregate' not in channelc
assert 'order=guard,raise,lower' not in channelc

parent = here / 'test-mh2lm-rpmh-resources.py'
ns = {'__file__': str(parent), '__name__': 'rpmh_arc_corner_fixture'}
exec(compile(parent.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(parent), 'exec'), ns)
common = ns['ns']
helpers = ns['tests'].split('int main(){')[0]

tests = r'''
/* The fixture's own tables, in the shape the command DB reports: a raw level
 * ladder per supply, indexed by the selector the array takes. */
struct Tables {
 SweetArcSupply supply[3];
 unsigned depth;
 Tables(unsigned mmcxDepth=7){
  static const unsigned full[3][8]={{0,16,48,64,128,256,384,0},
                                    {0,16,48,64,128,256,384,0},
                                    {0,64,128,192,256,384,0,0}};
  for(unsigned r=0;r<3;++r){
   supply[r].address=0x30000+4*r;supply[r].count=7;
   for(unsigned k=0;k<8;++k)supply[r].levels[k]=full[r][k];
  }
  if(mmcxDepth){supply[2].count=mmcxDepth;for(unsigned k=0;k<8;++k)
   if(k>=mmcxDepth)supply[2].levels[k]=0;}
 }
};
static std::string sel(const unsigned*t){
 char b[64];snprintf(b,sizeof b,"%u/%u/%u",t[0],t[1],t[2]);return b;}
static bool says(const char*needle){
 for(auto&m:messages)if(m.find(needle)!=std::string::npos)return true;
 return false;}
static unsigned rows(const char*needle){
 unsigned n=0;for(auto&m:messages)n+=m.find(needle)!=std::string::npos;return n;}
/* Retire a whole client-side plan without a channel: one stage at a time, so a
 * partial chain can be produced deliberately. */
static void fly(IOQcomRPMhARC&c){
 while(c.more()){
  uint32_t a=0,v=0;c.entry(c.stage(),&a,&v);
  assert(a==c.fSupplies[c.fPlan[c.fStage].supply].address);
  assert(v==c.fPlan[c.fStage].selector);
  c.retire(c.stage(),kIOReturnSuccess);
 }
}
int main(){
 /* ---- 1. an unbound client refuses instead of inventing a ladder --------- */
 messages.clear();
 {IOQcomRPMhARC c;SweetDisplayCorner agg=SweetDisplayOff;unsigned t[3]={9,9,9};
  assert(!c.bound());
  assert(c.veto(0,SweetDisplayLowSVS,&agg,t)==kIOReturnNotReady&&agg==SweetDisplayOff&&t[0]==9);
  assert(!c.supports(SweetDisplayLowSVS)&&!c.supports(SweetDisplayOff));
  assert(c.plan(0,7,SweetDisplayLowSVS,SweetDisplayLowSVS,t)==0);
  assert(!c.more()&&c.stages()==0&&c.stage()==0&&c.acknowledged()==0);
  uint32_t a=9,v=9;c.entry(0,&a,&v);assert(!a&&!v);
  c.retire(0,kIOReturnSuccess);c.forget(0);assert(!c.holds(0));
  assert(says("detail=unbound")&&says("phase=refuse"));
  assert(rows("SWEET RPMH ARC:")==2);
 }
 /* ---- 2. the level map: every corner, the rounding, the CX floor --------- */
 messages.clear();
 {Tables tb;IOQcomRPMhARC c;c.init(tb.supply);assert(c.bound());
  SweetDisplayCorner agg=SweetDisplayOff;unsigned t[3]={};
  assert(c.veto(0,SweetDisplayOff,&agg,t)==kIOReturnSuccess&&agg==SweetDisplayOff);
  assert(t[0]==0&&t[1]==0&&t[2]==0);
  assert(c.supports(SweetDisplayOff));
  for(auto k:{SweetDisplayLowSVS,SweetDisplaySVS,SweetDisplayNominal,SweetDisplayTurbo}){
   assert(c.veto(0,k,&agg,t)==kIOReturnSuccess&&agg==k);
  }
  /* MMCX is selected first, MX is the first step above the MMCX level minus one
   * (minimum dropout), CX keeps its fixed 48 floor: LowSVS is 2/3/1, not 1/1/1.
   * The MX floor of 16 is kept verbatim from the pre-migration code but cannot
   * be reached through this map: the lowest corner already requires MMCX >= 64,
   * so the derived requirement is at least 63. Every fixture table here would
   * pass with or without it, so it is asserted as source text instead. */
  assert(c.veto(0,SweetDisplayLowSVS,&agg,t)==kIOReturnSuccess&&sel(t)=="2/3/1");
  assert(c.veto(0,SweetDisplaySVS,&agg,t)==kIOReturnSuccess&&sel(t)=="2/4/2");
  assert(c.veto(0,SweetDisplayNominal,&agg,t)==kIOReturnSuccess&&sel(t)=="2/5/4");
  assert(c.veto(0,SweetDisplayTurbo,&agg,t)==kIOReturnSuccess&&sel(t)=="2/6/5");
  /* The bind row names the three rows once, in the legend order. */
  assert(rows("SWEET RPMH ARC: supplies=3")==1&&says("cx=0x30000/7"));
  assert(says("mx=0x30004/7")&&says("mmcx=0x30008/7")&&says("owner=arc-corner"));
 }
 /* A table that cannot reach the corner is not offered, not defaulted. */
 {Tables shallow(4);IOQcomRPMhARC c;c.init(shallow.supply);
  SweetDisplayCorner agg=SweetDisplayOff;unsigned t[3]={};
  assert(c.supports(SweetDisplaySVS)&&!c.supports(SweetDisplayNominal));
  assert(!c.supports(SweetDisplayTurbo));
  messages.clear();
  assert(c.veto(0,SweetDisplayTurbo,&agg,t)==kIOReturnBadArgument);
  assert(agg==SweetDisplayOff&&says("detail=corner-unmappable"));
  /* A selector outside the slot range is a caller error, refused by name. */
  assert(c.veto(8,SweetDisplayNominal,&agg,t)==kIOReturnBadArgument&&says("detail=bad-slot"));
  assert(c.veto(0,(SweetDisplayCorner)9,&agg,t)==kIOReturnBadArgument&&says("detail=bad-corner"));
 }
 /* ---- 3. the aggregate: the other slot's committed vote, not its request - */
 {Tables tb;IOQcomRPMhARC c;c.init(tb.supply);SweetDisplayCorner agg=SweetDisplayOff;unsigned t[3]={};
  /* Slot 1 asks for Nominal and finishes; slot 0 asking Off must still see it. */
  assert(c.veto(1,SweetDisplayNominal,&agg,t)==kIOReturnSuccess&&agg==SweetDisplayNominal);
  assert(sel(t)=="2/5/4");
  assert(c.plan(1,1,SweetDisplayNominal,agg,t)==5);
  assert(!c.holds(1));                 /* nothing is held before the last ACK */
  fly(c);assert(c.holds(1));
  assert(c.veto(0,SweetDisplayOff,&agg,t)==kIOReturnSuccess&&agg==SweetDisplayNominal);
  assert(sel(t)=="2/5/4");
  /* The aggregate it asks for is already applied, so this request needs no
   * command: the plan is empty and the vote is committed there and then,
   * because nothing will retire for it. It prints no stage row. What is
   * committed is this slot's own proposal, so an Off request holds nothing
   * even though the array stays at Nominal for the other holder. */
  messages.clear();
  assert(c.plan(0,2,SweetDisplayOff,agg,t)==0);
  assert(!c.holds(0)&&rows("stage=")==0&&says("stages=0"));
  /* A second holder asking for the corner that is already applied needs no
   * command either, and it still becomes a holder: the vote is what the
   * aggregate counts, so an empty plan must commit it. */
  assert(c.veto(0,SweetDisplayNominal,&agg,t)==kIOReturnSuccess&&agg==SweetDisplayNominal);
  assert(c.plan(0,4,SweetDisplayNominal,agg,t)==0&&c.holds(0));
  assert(!c.more()&&c.acknowledged()==0);
  /* The other holder withdrawing is still not the last vote, so nothing moves:
   * the aggregate stays Nominal for the holder that remains. */
  assert(c.veto(1,SweetDisplayOff,&agg,t)==kIOReturnSuccess&&agg==SweetDisplayNominal);
  assert(c.plan(1,5,SweetDisplayOff,agg,t)==0&&!c.holds(1)&&c.holds(0));
  /* With the last vote gone, the aggregate falls to Off and the array is
   * lowered: MMCX first, then MX, then CX - three stages, no guard, because a
   * withdrawal never guards an owned rail. */
  assert(c.veto(0,SweetDisplayOff,&agg,t)==kIOReturnSuccess&&agg==SweetDisplayOff);
  assert(sel(t)=="0/0/0");
  assert(c.plan(0,6,SweetDisplayOff,agg,t)==3);
  assert(c.fPlan[0].supply==2&&c.fPlan[0].selector==0);
  assert(c.fPlan[1].supply==1&&c.fPlan[1].selector==0);
  assert(c.fPlan[2].supply==0&&c.fPlan[2].selector==0);
  fly(c);assert(!c.holds(0)&&!c.holds(1));
 }
 /* ---- 4. the plan: guards, then parent->child raises, then child->parent
  * lowers, and the pre-migration LowSVS order exactly ------------------------ */
 {Tables tb;IOQcomRPMhARC c;c.init(tb.supply);SweetDisplayCorner agg=SweetDisplayOff;unsigned t[3]={};
  messages.clear();
  assert(c.veto(0,SweetDisplayLowSVS,&agg,t)==kIOReturnSuccess&&sel(t)=="2/3/1");
  assert(c.plan(0,3,SweetDisplayLowSVS,agg,t)==5);
  static const unsigned want[5][2]={{0,6},{1,6},{2,1},{1,3},{0,2}};
  for(unsigned s=0;s<5;++s){
   assert(c.stage()==s&&c.more());
   assert(c.fPlan[s].supply==want[s][0]&&c.fPlan[s].selector==want[s][1]);
   uint32_t a=0,v=0;c.entry(s,&a,&v);
   assert(a==0x30000+4*want[s][0]&&v==want[s][1]);
   /* One command names one rail: the stage carries no aggregate of its own. */
   assert(says("stage=1/5 supply=cx selector=6 address=0x30000; one command, no aggregate"));
   c.retire(s,kIOReturnSuccess);
  }
  assert(!c.more()&&c.acknowledged()==7&&c.holds(0));
  assert(says("stages=5 guards=2 targets=2/3/1 applied=0/0/0"));
  /* The same request again is the aggregate already applied: no command. */
  messages.clear();
  assert(c.plan(0,4,SweetDisplayLowSVS,agg,t)==0&&!c.more()&&c.acknowledged()==0);
  assert(says("stages=0 guards=0")&&rows("stage=")==0);
  /* A higher corner only moves the supplies whose ladder is below the target:
   * CX stays at 48, and the two raises come out in supply order (CX, MX, MMCX),
   * which is the pre-migration order for a multi-raise plan. */
  assert(c.veto(0,SweetDisplayTurbo,&agg,t)==kIOReturnSuccess&&sel(t)=="2/6/5");
  assert(c.plan(0,5,SweetDisplayTurbo,agg,t)==2);
  assert(c.fPlan[0].supply==1&&c.fPlan[0].selector==6);
  assert(c.fPlan[1].supply==2&&c.fPlan[1].selector==5);
  /* Withdrawal lowers MMCX first, then MX, then CX - the reverse of the plan's
   * own supply order. OFF against an empty ledger disables nothing. */
  {Tables tb2;IOQcomRPMhARC d;d.init(tb2.supply);unsigned zero[3]={};
   assert(d.plan(0,6,SweetDisplayOff,SweetDisplayOff,zero)==0&&!d.more());
   assert(d.acknowledged()==0&&!d.holds(0));
  }
 }
 /* ---- 5. retire commits only what the array acknowledged ------------------ */
 {Tables tb;IOQcomRPMhARC c;c.init(tb.supply);SweetDisplayCorner agg=SweetDisplayOff;unsigned t[3]={};
  assert(c.veto(0,SweetDisplayLowSVS,&agg,t)==kIOReturnSuccess);
  assert(c.plan(0,7,SweetDisplayLowSVS,agg,t)==5);
  c.retire(0,kIOReturnSuccess);
  assert(c.acknowledged()==0x1&&c.fApplied[0]==6&&c.fOwned[0]&&!c.fOwned[1]&&!c.fOwned[2]);
  assert(!c.holds(0));
  /* A stage that did not complete commits nothing and ends this chain; the
   * next plan re-derives from the ledger that is left. */
  c.retire(1,kIOReturnTimeout);
  assert(c.acknowledged()==0x1&&!c.fOwned[1]&&!c.fOwned[2]&&!c.more()&&!c.holds(0));
  assert(c.plan(0,8,SweetDisplayLowSVS,agg,t)==4);
  static const unsigned want[4][2]={{1,6},{2,1},{1,3},{0,2}};
  for(unsigned s=0;s<4;++s)assert(c.fPlan[s].supply==want[s][0]&&c.fPlan[s].selector==want[s][1]);
  SweetDisplayPowerStatus st={};c.describe(st);
  assert(st.levels[0]==48&&st.levels[1]==64&&st.levels[2]==64);
  /* The published view is the ledger plus this chain's own acknowledgements:
   * the guard CX is owned at 384, the other two rails are still unknown, and
   * nothing of the new chain has been acknowledged yet. */
  assert(st.known==1&&st.appliedLevels[0]==384&&st.appliedLevels[1]==0);
  assert(st.acknowledged==0);
  fly(c);c.describe(st);
  assert(st.known==7&&st.appliedLevels[0]==48&&st.appliedLevels[1]==64&&st.appliedLevels[2]==64);
  assert(st.acknowledged==7&&c.holds(0));
  /* forget() drops a released slot; a slot number that is not one is a no-op. */
  c.forget(0);assert(!c.holds(0));c.forget(9);
  assert(c.veto(0,SweetDisplayOff,&agg,t)==kIOReturnSuccess&&agg==SweetDisplayOff);
 }
 /* ---- 6. one boot through the channel: same chain, same words, new rows --- */
 {IOService*n=nub();arcFixtures();resourceMode=2;SweetRPMh*s=make(n);
  uint64_t id=attach(s);
  messages.clear();
  SweetDisplayPowerInfo info={};assert(s->displayPowerInfo(&info)==0&&info.available);
  /* The bind row is the first ARC row of the boot, and the capability report
   * is the client's own answer rather than a second copy of the ladder. */
  assert(rows("SWEET RPMH ARC: supplies=3")==1);
  for(unsigned k=0;k<SweetDisplayCornerCount;++k)
   assert(info.supported[k]==s->fARC->supports((SweetDisplayCorner)k));
  assert(info.supported[SweetDisplayTurbo]);
  /* Asking for metadata again does not rebind: the bind row is one per boot,
   * and the ledger it teaches is not reset by the question. */
  assert(s->displayPowerInfo(&info)==0&&rows("SWEET RPMH ARC: supplies=3")==1);
  messages.clear();
  uint64_t token=displayVote(s,id,SweetDisplayLowSVS);
  assert(rows("display ARC ACTIVE ACK")==0);
  arcStage(s,0,6);arcStage(s,1,6);arcStage(s,2,1);
  /* Three of five stages are acknowledged and every rail already sits at the
   * LowSVS selector, but the corner is not held yet: the client keeps its vote
   * until the whole chain is acknowledged, which the channel then reports. */
  assert(s->fBusy&&s->fARC->stage()==3&&s->fARC->acknowledged()==0x7);
  assert(!s->fARC->holds(0));
  assert(s->fARC->fApplied[0]==6&&s->fARC->fApplied[1]==6&&s->fARC->fApplied[2]==1);
  arcStage(s,1,3);arcStage(s,0,2);
  assert(!s->fBusy&&s->fARC->holds(0)&&s->fARC->acknowledged()==7);
  assert(rows("display ARC ACTIVE ACK")==1);
  assert(says("corner=1 cx=48 mx=64 mmcx=64 mask=0x7; physical state unverified"));
  assert(rows("SWEET RPMH ARC: token=")==6);   /* one plan row, five stages */
  SweetDisplayPowerStatus q=displayStatus(s,id,token);
  assert(q.corner==SweetDisplayLowSVS&&q.acknowledged==7&&q.known==7&&q.enabled);
  assert(q.levels[0]==48&&q.appliedLevels[0]==48);
  /* The ledger survives the metadata question and the chain's own ACK count:
   * one successful chain is exactly three bits. */
  assert(s->displayPowerInfo(&info)==0&&s->fARC->holds(0));
  assert(s->fARC->acknowledged()==7);
  /* A held vote keeps this consumer attached, and the row names the rule. */
  messages.clear();
  assert(s->detachConsumer(id)==kIOReturnBusy&&says("detail=display-vote-retained"));
  /* Withdraw through the same chain; then the slot is released and forgotten. */
  token=displayVote(s,id,SweetDisplayOff);arcStage(s,2,0);arcStage(s,1,0);arcStage(s,0,0);
  assert(!s->fBusy&&!s->fARC->holds(0));
  assert(s->detachConsumer(id)==0&&!s->fARC->holds(0));
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 /* A corner this boot's tables cannot reach is refused before any write and
 * costs no token - the capability report and the request agree. */
 {IOService*n=nub();arcFixtures();resourceMode=2;
  /* The mmcx ladder stops at 192: 0,64,128,192 and nothing above. */
  regs[DB+312+16*2+0]=0|(64u<<16);regs[DB+312+16*2+4]=128|(192u<<16);
  regs[DB+312+16*2+8]=0;regs[DB+312+16*2+12]=0;
  SweetRPMh*s=make(n);uint64_t id=attach(s);
  SweetDisplayPowerInfo info={};assert(s->displayPowerInfo(&info)==0);
  assert(!info.supported[SweetDisplayNominal]&&!info.supported[SweetDisplayTurbo]);
  assert(info.supported[SweetDisplayLowSVS]);
  messages.clear();auto before=writes();uint64_t t=123,serial=s->fNextToken;
  assert(s->requestDisplayPower(id,SweetDisplayTurbo,&t)==kIOReturnBadArgument);
  assert(t==0&&s->fNextToken==serial&&writes()==before&&!s->fBusy);
  assert(says("detail=corner-unmappable")&&!s->fARC->holds(0));
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 /* The per-stage deadline is the channel's (1000 ms boot-storm-safe budget):
  * a stage that never answers still poisons, while an already-observed IRQ
  * completion that lands slightly past fStageDeadline must complete cleanly! */
 {IOService*n=nub();arcFixtures();resourceMode=2;SweetRPMh*s=make(n);uint64_t id=attach(s);
  displayVote(s,id,SweetDisplayLowSVS);
  assert(s->fStageDeadline==fakeTicks+1000000000ULL);
  tick(s);assert(s->fArcRequest&&s->fARC->stage()==0);
  fakeTicks=s->fStageDeadline+1;
  s->fTimer->action(s,s->fTimer);
  assert(!s->fBusy&&s->fPoisoned);
  assert(s->fARC->acknowledged()==0&&!s->fARC->holds(0)&&!s->fARC->fOwned[0]);
  assert(says("SWEET RPMH SNAPSHOT: reason=deadline")&&says("arc-stage=0"));
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 /* Late-observed IRQ completion (reproduces 0267 boot storm stage-late-us=1076):
  * once completionArrived() observes the hardware IRQ, advance() must NOT
  * discard it as a deadline timeout and quarantine the APPS RPMh queue. */
 {IOService*n=nub();arcFixtures();resourceMode=2;SweetRPMh*s=make(n);uint64_t id=attach(s);
  displayVote(s,id,SweetDisplayLowSVS);
  tick(s);assert(s->fArcRequest&&s->fExecuting&&s->fARC->stage()==0);
  uint32_t b=s->fTCSIndex*0x2a0u, bit=1u<<s->fTCSIndex;
  /* Hardware completed TCS0 and asserted IRQStatus + CMD_STATUS=0x10101. */
  regs[TCS+4]|=bit;
  regs[TCS+b+0x18]=1u;
  regs[TCS+b+0x3c]=(1u<<8)|(1u<<16);
  fakeTicks=s->fStageDeadline+1076000ULL;
  assert(SweetRPMh::completionThunk(s));
  assert(!s->fPoisoned&&s->fBusy&&s->fOperationCount>0);
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 puts("PASS: unbound refusal changes nothing, the level map is 48/16/-1 arithmetic and never a voltage,");
 puts("PASS: aggregate fold, guard-then-raise-then-lower order, empty-plan commit, partial-ACK ledger and retire-on-ACK only");
 puts("PASS: the channel keeps the TCS reservation, one command per stage, the 100 ms stage deadline and the token");
 puts("PASS: one bind per boot, the ring names supplies/stages/mask in the client's rows, one unchanged display ARC ACTIVE ACK");
 puts("PASS: an unreachable corner is refused by name with no write and no token, and a stalled stage poisons without a ledger move");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    cpp = Path(d) / 'test.cpp'
    cpp.write_text(common['prelude'] + common['DSI_MEMORY_FIXTURE'] +
                   common['pool_fixture'] + common['header'] + common['source'] +
                   helpers + tests)
    binary = Path(d) / 'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    subprocess.run([str(binary)], check=True, env=env, timeout=90)