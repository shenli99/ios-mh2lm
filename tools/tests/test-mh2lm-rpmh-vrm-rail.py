#!/usr/bin/env python3
"""Actual C4-07 VRM client for one migrated rail, against the compatibility path.
Usage: test-mh2lm-rpmh-vrm-rail.py EXTRACTED_XNU

The card moves ONE already-used rail - ldoc3, the rail the display's managed
chain votes every boot - from the channel's compatibility semantics to a VRM
client, and promises that nothing observable on the array changes. So the
fixture's centre is an equality, not a new behaviour:

  * the same sequence of votes is flown twice on the same rail, once through
    launchRail() (the compatibility path, still reachable and still the owner of
    the other three rails) and once through the typed entry point that now
    reaches the client. Every write the array receives - IRQ words, the three
    command records, wait/enable masks, control and AMC, the trigger - must be
    identical in address, value and order, and so must every published status,
    every aggregate and every refusal code;
  * around that equality the card's own boundaries are checked: the client is
    arithmetic only (no register, no token, no TCS slot, no channel field), the
    channel keeps the rules it cannot delegate (words inside this rail's block,
    one of the two reviewed lengths, the group capacity, the TCS choice), the
    last withdrawal on a handoff rail is refused as a rule and never by
    switching a shared rail off, a failed or uncertain flight moves neither
    ledger, a consumer that still holds a vote cannot detach, and a rail this
    service did not migrate is refused instead of quietly falling back.
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
here = Path(__file__).resolve().parent
root = Path(sys.argv[1]).resolve()
arm = root / 'iokit/Kernel/arm'

# --- the shape of the change, checked on the sources the build compiles -------
vrmh = (arm / 'IOQcomRPMhVRM.h').read_text()
vrmc = (arm / 'IOQcomRPMhVRM.cpp').read_text()
channelh = (arm / 'SweetRPMh.h').read_text()
channelc = (arm / 'SweetRPMh.cpp').read_text()
conf = (root / 'iokit/conf/files.arm64').read_text()
assert conf.count('iokit/Kernel/arm/IOQcomRPMhVRM.cpp') == 1
assert 'IOQcomRPMhVRM.cpp' in conf and 'optional iokitcpp' in conf.split('IOQcomRPMhVRM.cpp')[1].split('\n')[0]
assert vrmh.count('class IOQcomRPMhVRM {') == 1
assert vrmh.count('public:') == 1 and vrmh.count('private:') == 1
# The ledger is the client's own: a second reader of it would be a second owner.
assert vrmh.index('private:') < vrmh.index('fAggregate')
assert 'friend' not in vrmh and 'IOService' not in vrmh
for member in ('fRail', 'fLimits', 'fAddress', 'fName', 'fVotes', 'fHeld',
               'fOwned', 'fAggregate'):
    assert member in vrmh[vrmh.index('private:'):], member
# It answers questions. Any of the names below would make it a second writer of
# the array or a second reentrant path into the channel.
for forbidden in ('tcsRead', 'tcsWrite', 'mapDeviceMemory', 'setProperty',
                  'fTCSIndex', 'fCommandCount', 'fCommandMask', 'armFlight',
                  'settle(', 'markPending', 'fBusy', 'fQueue'):
    assert forbidden not in vrmc, forbidden
# One place names the migrated rail, and the compatibility path still exists.
assert channelh.count('kRailClientRail=SweetRailHost;') == 1
assert channelc.count('fVRM->init(') == 1
assert channelc.count('new IOQcomRPMhVRM') == 1 and channelc.count('delete fVRM') == 1
# The choice is made once, in the header: no translation unit repeats the rail.
assert 'SweetRailHost' not in channelc and 'SweetRailHost' not in vrmc
assert 'case SweetAppsRequestRailVote: result=launchRail(request); break;' in channelc
assert 'case SweetAppsRequestRailProgram: result=launchRailProgram(request); break;' in channelc

parent = here / 'test-mh2lm-rpmh-resources.py'
ns = {'__file__': str(parent), '__name__': 'rpmh_vrm_rail_fixture'}
exec(compile(parent.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(parent), 'exec'), ns)
common = ns['ns']
helpers = ns['tests'].split('int main(){')[0]

tests = r'''
/* The migrated rail is the one the card names, and the fixture reads it from
 * the channel rather than repeating the choice. */
static const unsigned KR=(unsigned)SweetRPMh::kRailClientRail;
static SweetRailVote V(bool en,unsigned lo,unsigned hi,unsigned load){
 return SweetRailVote{en,lo,hi,load};}
static bool sameVote(const SweetRailVote&a,const SweetRailVote&b){
 return a.enabled==b.enabled&&a.minMV==b.minMV&&a.maxMV==b.maxMV&&a.loadUA==b.loadUA;}
static std::string text(const SweetRailVote&v){
 char b[128];snprintf(b,sizeof b,"enable=%u min=%u max=%u load=%u",v.enabled?1u:0u,
     v.minMV,v.maxMV,v.loadUA);return b;}
static bool says(const char*needle){
 for(auto&m:messages)if(m.find(needle)!=std::string::npos)return true;
 return false;}
static unsigned rows(const char*needle){
 unsigned n=0;for(auto&m:messages)n+=m.find(needle)!=std::string::npos;return n;}
/* A vote that says nothing new is a success with no flight (the ring prints
 * count=0), so the two cases have to be told apart before waiting for an ACK. */
static uint64_t fly(SweetRPMh*s,uint64_t id,SweetRail rail,SweetRailVote v){
 uint64_t t=vote(s,id,rail,v);if(s->fBusy){tick(s);ack(s);}return t;}
/* One flight's command-block writes in write order, with the TCS block offset
 * removed so two flights can be compared even if they took different blocks.
 * The values are compared verbatim: this is the trajectory, not a summary. */
typedef std::vector<std::pair<uintptr_t,uint32_t> > Words;
static Words flightWords(size_t from,unsigned block){
 Words out;
 for(size_t i=from;i<trace.size();++i){const Op&o=trace[i];if(!o.write)continue;
  if(o.addr<TCS||o.addr>=TCS+2*0x2a0)continue;
  out.push_back(std::make_pair((uintptr_t)(o.addr-TCS-(uintptr_t)block*0x2a0),o.value));}
 return out;}
static std::string words(const Words&w){
 std::string s;char b[48];
 for(auto&p:w){snprintf(b,sizeof b,"[%#zx]=%#x ",(size_t)p.first,p.second);s+=b;}
 return s;}
/* What one vote left behind, in the terms the card is written in. */
struct Rec {
 const char *step; unsigned slot; IOReturn rc; bool flew;
 Words words; SweetRPMhStatus status; SweetRailVote aggregate; bool held;
};
/* The ledger is read from the object that decided this flight: in the
 * compatibility run that is still fAggregate[]/fClients[] (the fields the other
 * three rails keep using), in the client run it is the client's own. Comparing
 * those two objects is the migration claim; reading one of them in both runs
 * would compare the client with itself. */
static Rec snapshot(const char*step,SweetRPMh*s,unsigned slot,IOReturn rc,bool flew,
    size_t from,unsigned block,bool clientOwned){
 Rec r;r.step=step;r.slot=slot;r.rc=rc;r.flew=flew;
 if(flew)r.words=flightWords(from,block);
 r.status=s->fClients[slot].status;
 r.aggregate=clientOwned ? s->fVRM->fAggregate : s->fAggregate[KR];
 r.held=clientOwned ? s->fVRM->holds(slot) : s->fClients[slot].votes[KR].enabled;
 return r;}
/* One boot: the mode the card runs in is an explicit tree request, and the
 * register file exists before the service is started. */
static SweetRPMh*fresh(IOService**np){
 IOService*n=nub();fixtures();resourceMode=2;*np=n;return make(n);}
static void expectSame(const Rec&a,const Rec&b){
 if(a.rc!=b.rc)fprintf(stderr,"step %s: compat rc=%#x client rc=%#x\n",a.step,(unsigned)a.rc,(unsigned)b.rc);
 assert(a.rc==b.rc);
 assert(a.flew==b.flew);
 if(a.held!=b.held)fprintf(stderr,"step %s slot=%u: held compat=%d client=%d rc=%#x/%#x flew=%d/%d\n",a.step,a.slot,a.held?1:0,b.held?1:0,(unsigned)a.rc,(unsigned)b.rc,a.flew?1:0,b.flew?1:0);
 assert(a.held==b.held);
 if(a.words!=b.words)fprintf(stderr,"step %s:\n compat %s\n client %s\n",a.step,words(a.words).c_str(),words(b.words).c_str());
 assert(a.words==b.words);
 assert(a.status.state==b.status.state&&a.status.enabled==b.status.enabled&&
     a.status.millivolts==b.status.millivolts&&a.status.mode==b.status.mode&&
     a.status.result==b.status.result&&a.status.uncertain==b.status.uncertain);
 if(!sameVote(a.aggregate,b.aggregate))
  fprintf(stderr,"step %s: aggregate compat %s / client %s\n",a.step,text(a.aggregate).c_str(),text(b.aggregate).c_str());
 assert(sameVote(a.aggregate,b.aggregate));
}
/* One sequence, two implementations. The steps are written once because the
 * whole point is that the answer does not depend on who decides. */
struct Step { const char *name; unsigned slot; SweetRailVote vote; };
static const Step kSteps[]={
 {"release-inherited",0,V(false,1200,1200,0)},
 {"enable-floor",0,V(true,1200,1200,0)},
 {"repeat-same",0,V(true,1200,1200,0)},
 {"second-holder-crosses",1,V(true,1200,1200,1000)},
 {"withdraw-non-last",1,V(false,1200,1200,0)},
 {"withdraw-last",0,V(false,1200,1200,0)},
 {"illegal-max",1,V(true,1200,1300,0)},
 {"illegal-min",1,V(true,1100,1200,0)},
 {"illegal-order",1,V(true,1210,1200,0)},
};
static std::vector<Rec> runCompat(){
 IOService*n=NULL;SweetRPMh*s=fresh(&n);attach(s);attach(s);
 std::vector<Rec> out;
 for(auto&st:kSteps){
  SweetAppsRequest r={};r.kind=SweetAppsRequestRailVote;r.client=st.slot;r.rail=KR;
  r.token=++s->fNextToken;sweetPackRail(r,st.vote);
  size_t from=trace.size();
  IOReturn rc=s->launchRail(r);bool flew=s->fBusy;unsigned block=s->fTCSIndex;
  if(flew){tick(s);ack(s);}
  out.push_back(snapshot(st.name,s,st.slot,rc,flew,from,block,false));
 }
 destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 return out;}
static std::vector<Rec> runClient(){
 IOService*n=NULL;SweetRPMh*s=fresh(&n);
 uint64_t ids[2]={attach(s),attach(s)};
 std::vector<Rec> out;
 for(auto&st:kSteps){
  size_t from=trace.size();uint64_t token=0;
  IOReturn rc=s->requestVote(ids[st.slot],(SweetRail)KR,st.vote,&token);
  bool flew=s->fBusy;unsigned block=s->fTCSIndex;
  if(flew){tick(s);ack(s);}
  out.push_back(snapshot(st.name,s,st.slot,rc,flew,from,block,true));
 }
 destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 return out;}
int main(){
 /* ---- 1. the migrated rail's flight IS the compatibility flight ---------- */
 std::vector<Rec> compat=runCompat(),client=runClient();
 assert(compat.size()==client.size()&&compat.size()==sizeof kSteps/sizeof kSteps[0]);
 for(size_t i=0;i<compat.size();++i)expectSame(compat[i],client[i]);
 /* The sequence has to have exercised the shapes it claims to: one release of
  * an inherited rail (no command), one three-word vote, one nothing-new vote,
  * one word that only a second holder can produce, one non-last withdrawal, one
  * refused last withdrawal and three illegal requests. */
 unsigned three=0,oneWord=0,none=0,refused=0;
 for(auto&r:client){
  if(r.rc!=kIOReturnSuccess){++refused;assert(!r.flew&&r.words.empty());continue;}
  if(!r.flew){++none;assert(r.words.empty());continue;}
  /* Three command records - a message word, an address word and a data word
   * each - plus the IRQ words and the group's control words. A single-command
   * release is the other reviewed length; on this rail it is unreachable by
   * construction, because the only way to leave the rail off is a withdrawal
   * that is not the last, and that one still has to say the new mode. The
   * release word itself is checked against a client bound to a non-handoff row
   * in the next section, where it is reachable. */
  if(r.words.size()>3)three+=r.status.enabled;else ++oneWord;
 }
 assert(none==2&&three==3&&refused==4&&oneWord==0);
 /* The mode word is the aggregate's, not the caller's: the second holder's
  * 1 mA crossing the threshold is what turns 4 into 7 while the floor holds. */
 {
  const Rec&first=client[1];const Rec&second=client[3];
  assert(first.status.enabled&&first.status.mode==4&&first.status.millivolts==1200);
  assert(second.status.enabled&&second.status.mode==7&&second.status.millivolts==1200);
  assert(second.aggregate.loadUA==1000);
 }
 puts("PASS: one rail's votes fly the compatibility trajectory in the client's hands; identical words, masks, statuses, aggregates and refusal codes across release/enable/repeat/second holder/withdrawals/illegal range/order");

 /* ---- 2. the client's own arithmetic, unit by unit ----------------------- */
 {
  /* Unbound: nothing can be decided before the rail has an address. */
  IOQcomRPMhVRM solo;SweetRailVote want={};
  assert(!solo.bound());
  assert(solo.veto(0,V(true,1200,1200,0),&want)==kIOReturnNotReady);
  assert(says("SWEET RPMH VRM: rail=? slot=0 phase=refuse detail=unbound"));
  assert(solo.holds(0)==false&&solo.holds(99)==false);
  SweetRPMhStatus st={};uint32_t a[IOQcomRPMhVRM::kWords]={0},v[IOQcomRPMhVRM::kWords]={0};
  unsigned count=1;
  assert(solo.encode(0,7,V(true,1200,1200,0),&want,&st,a,v,&count)==kIOReturnNotReady);
  assert(count==0);
  /* A range wider than one 8 mV step is what makes the floor rule visible: on
   * ldoc3 (1200..1200, aligned) it can never fire, so the rule is asked of a
   * client bound to a synthetic row instead of pretending it is unreachable. */
  SweetRailInfo wide={1200,1210,1,true,false};
  solo.init(0,&wide,0x40200,"solo");
  assert(solo.bound()&&solo.rail()==0);
  assert(solo.veto(0,V(true,1209,1210,0),&want)==kIOReturnBadArgument);
  assert(says("detail=floor-unrepresentable"));
  assert(solo.veto(0,V(true,1200,1211,0),&want)==kIOReturnBadArgument);
  assert(says("detail=illegal-voltage"));
  assert(solo.veto(0,V(true,1211,1200,0),&want)==kIOReturnBadArgument);
  /* A voted slot that still holds its vote is part of the fold; the caller's
   * own proposal stands in for its own slot even when it has not voted yet. */
  SweetRailVote agg=V(true,1200,1210,10);
  solo.retire(1,V(true,1200,1210,0xfffffff0u),agg,kIOReturnSuccess);
  assert(solo.holds(1));
  assert(solo.veto(2,V(true,1200,1210,0x80000000u),&want)==kIOReturnBadArgument);
  assert(says("detail=aggregate-order"));
  /* The handoff refusal is a rule and never an experiment: the rail is not
   * switched off to prove it, so it is asked of a client bound to the rail's
   * own reviewed row (the one that says a last withdrawal needs a handoff). */
  IOQcomRPMhVRM shared;
  shared.init(KR,&railLimits[KR],0x40200,"ldoc3");
  SweetRailVote on=V(true,1200,1200,1000);
  assert(shared.veto(0,on,&want)==kIOReturnSuccess);
  shared.retire(0,on,want,kIOReturnSuccess);
  assert(shared.holds(0));
  assert(shared.veto(0,V(false,1200,1200,0),&want)==kIOReturnNotPermitted);
  assert(says("detail=last-disable-handoff"));
  /* Only an acknowledged flight moves the ledger: a timeout leaves every slot
   * reading what it read, because this file cannot say what the array did. */
  SweetRailVote before=solo.veto(1,V(true,1200,1210,0),&want)==kIOReturnSuccess?want:want;
  solo.retire(1,V(true,1200,1200,70000),agg,kIOReturnTimeout);
  SweetRailVote after={};
  assert(solo.veto(1,V(true,1200,1210,0),&after)==kIOReturnSuccess);
  assert(sameVote(before,after));
  /* The other reviewed length: one zero word at base+4, with no group. It is
   * the release of an aggregate this client owns on a rail that needs no
   * handoff - the shape ldoc3 can never reach, and the one the channel must
   * still accept from a client that can. */
  solo.forget(1);
  assert(solo.encode(0,9,V(true,1200,1210,0),&want,&st,a,v,&count)==kIOReturnSuccess);
  assert(count==3&&a[0]==0x40200&&v[0]==1200&&a[1]==0x40208&&v[1]==4&&a[2]==0x40204&&v[2]==1);
  /* Retire it the way the channel would, then release it. The floor the
   * aggregate needs is the same one, but a disabled aggregate never carries a
   * mode word - which is why a release is one command and not a shortened
   * three-command vote. */
  solo.retire(0,V(true,1200,1210,0),want,kIOReturnSuccess);
  assert(solo.holds(0));
  assert(solo.encode(0,10,V(false,1200,1210,0),&want,&st,a,v,&count)==kIOReturnSuccess);
  assert(count==1&&a[0]==0x40204&&v[0]==0&&st.enabled==false);
  assert(says("vote enable=0 load=0 aggregate enable=0 count=1 address=0x40204 data=0"));
  solo.forget(0);
  /* forget() is what keeps a released slot from voting for a consumer that no
   * longer exists: the load it carried leaves the fold with it. */
  solo.forget(1);
  assert(!solo.holds(1));
  assert(solo.veto(1,V(true,1200,1210,0),&want)==kIOReturnSuccess);
  assert(want.loadUA==0);
  /* Slot numbers are the channel's, and a number that is not a slot is not a
   * request: nothing is stored, nothing is refused on the wire. */
  SweetRailVote keep=solo.veto(0,V(true,1200,1210,0),&want)==kIOReturnSuccess?want:want;
  solo.forget(99);solo.retire(99,V(true,1200,1210,5),agg,kIOReturnSuccess);
  assert(!solo.holds(99));
  assert(solo.veto(99,V(true,1200,1210,0),&want)==kIOReturnNotReady);
  assert(solo.veto(98,V(false,1200,1210,0),&want)==kIOReturnNotReady);
 }
 puts("PASS: the client's own rule; unbound refusal with no words, the 8 mV floor and both illegal ranges refused by name, a retired vote in the fold, load overflow, the handoff veto, a failed retirement leaving the ledger alone, forget() dropping a released slot and a slot number that is not one");

 /* ---- 3. what only the channel can still decide -------------------------- */
 {
  IOService*n=NULL;SweetRPMh*s=fresh(&n);uint64_t id=attach(s);
  assert(s->fVRM&&s->fVRM->bound()&&s->fVRM->rail()==KR);
  /* A client that answered with an address outside this rail's own 16-byte
   * block would be a second writer of somebody else's resource. The channel
   * refuses it before any write, and the client is not trusted to be right. */
  IOQcomRPMhVRM shifted;
  shifted.init(KR,&railLimits[KR],s->fAddresses[KR]+0x10,"shifted");
  IOQcomRPMhVRM *saved=s->fVRM;
  s->fVRM=saved;
  SweetAppsRequest direct={};direct.kind=SweetAppsRequestRailProgram;direct.client=0;
  direct.rail=KR;direct.token=1;sweetPackRail(direct,V(true,1200,1200,1000));
  s->fVRM=&shifted;
  unsigned before=writes();
  assert(s->launchRailProgram(direct)==kIOReturnBadArgument);
  assert(writes()==before);
  assert(says("outside this rail's block"));
  /* A rail this service did not migrate is refused under the client's kind
   * rather than decided by the compatibility path: the ring's owner column has
   * to be true, so a silent fallback is not an option. */
  SweetAppsRequest other=direct;other.rail=(unsigned)SweetRailVDDI;
  assert(s->launchRailProgram(other)==kIOReturnNotReady);
  assert(writes()==before);
  s->fVRM=saved;
  /* And through the door: the request is refused at admission, consumes no
   * token and starts nothing. */
  uint64_t tokens=s->fNextToken;
  uint64_t token=0;
  assert(s->requestVote(id,(SweetRail)KR,V(true,1200,1300,0),&token)==kIOReturnBadArgument);
  assert(s->fNextToken==tokens&&!s->fBusy&&s->fQueue.empty()&&writes()==before);
  assert(!s->fQueue.find(SweetAppsRequestRailProgram,0,KR));
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 puts("PASS: the channel keeps the rules it cannot delegate; a client's word outside the rail's block refused before any write, a rail that was not migrated refused while the compatibility path stays the owner of the other three, and an illegal request costing no token");

 /* ---- 4. the ledger moved out of the channel, and the retain rule with it - */
 {
  IOService*n=NULL;SweetRPMh*s=fresh(&n);
  uint64_t a=attach(s),b=attach(s);
  /* The first holder carries no load, so the second one's 1 mA is what moves
   * the mode word: both votes have something to say about the array. */
  uint64_t t1=fly(s,a,(SweetRail)KR,V(true,1200,1200,0));
  uint64_t t2=fly(s,b,(SweetRail)KR,V(true,1200,1200,1000));
  assert(railHeld(s,(SweetRail)KR,0)&&railHeld(s,(SweetRail)KR,1));
  /* C4-07 moved this rail's vote out of fClients[].votes, so the channel's own
   * retain screen has to ask the client: otherwise a detached consumer's vote
   * would keep a shared rail up with nobody behind it. */
  assert(s->fClients[0].votes[KR].enabled==false);
  assert(s->detachConsumer(a)==kIOReturnBusy);
  assert(says("phase=detach client=0 cancelled=0 depth=0 detail=rail-program-retained"));
  assert(railAggregate(s,(SweetRail)KR).loadUA==1000);
  /* A non-last withdrawal is still legal, and only then does the detach go
   * through and drop that slot's vote with the consumer. The remaining holder
   * already holds the floor and the mode, so this vote writes nothing - the
   * ledger moves and the array is left alone. */
  uint64_t t3=vote(s,a,(SweetRail)KR,V(false,1200,1200,0));
  assert(!s->fBusy&&s->fQueue.empty());
  tick(s);
  assert(says("rail=ldoc3 slot=0 aggregate unchanged enable=1 floor=1200 mode=7 count=0;"));
  assert(!railHeld(s,(SweetRail)KR,0)&&railHeld(s,(SweetRail)KR,1));
  assert(railAggregate(s,(SweetRail)KR).enabled);
  assert(railAggregate(s,(SweetRail)KR).loadUA==1000);
  assert(s->detachConsumer(a)==kIOReturnSuccess);
  assert(!s->fVRM->fHeld[0]);
  assert(railAggregate(s,(SweetRail)KR).loadUA==1000);
  /* The retained slot was reused by the next consumer and votes on its own
   * behalf: the forgotten load is not added back, and two holders' loads add
   * up in the aggregate the client publishes. */
  uint64_t c=attach(s);
  assert(c!=a);
  uint64_t t4=vote(s,c,(SweetRail)KR,V(true,1200,1200,3000));
  tick(s);
  assert(railAggregate(s,(SweetRail)KR).loadUA==4000);
  assert(s->detachConsumer(b)==kIOReturnBusy);
  uint64_t t5=vote(s,b,(SweetRail)KR,V(false,1200,1200,0));
  tick(s);
  assert(railAggregate(s,(SweetRail)KR).loadUA==3000);
  assert(railAggregate(s,(SweetRail)KR).enabled);
  assert(s->detachConsumer(b)==kIOReturnSuccess);
  assert(s->detachConsumer(c)==kIOReturnBusy);
  assert(s->fNextToken>=t5&&t1<t2&&t2<t3&&t3<t4&&t4<t5);
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 puts("PASS: a held vote keeps its consumer attached through the client's own answer, a non-last withdrawal releases both the vote and the slot, the reused slot starts with nothing, and the detach rows name the retain rule that moved");

 /* ---- 5. rows: the owner is on the ring, the other rails are untouched ---- */
 {
  IOService*n=NULL;SweetRPMh*s=fresh(&n);uint64_t id=attach(s);
  /* The bind row is the one line that says which rail this boot migrated and
   * on whose authority the aggregation now rests. */
  assert(says("SWEET RPMH VRM: rail=ldoc3 address=0x40200 limits=1200..1200 threshold=1 handoff=1; aggregation and encoding owned by the client, other rails unchanged"));
  messages.clear();
  uint64_t t=vote(s,id,(SweetRail)KR,V(true,1200,1200,1000));tick(s);ack(s);
  assert(says("SWEET RPMH VRM: rail=ldoc3 slot=0 vote enable=1 min=1200 max=1200 load=1000 aggregate enable=1 floor=1200 mode=7 count=3 addresses=0x40200,0x40208,0x40204; one TCS, one trigger, write order"));
  /* Three member rows and the batch verdict, and both name the client as the
   * owner: the verdict is not allowed to call a client's group a rail vote. */
  assert(rows("SWEET RPMH GROUP: token=")==3);
  assert(says("kind=vrm-rail count=3 acked=3/3 wait=0x7 enable=0x7; batch complete, members separate"));
  assert(says("kind=vrm-rail member=1/3 slot=0 address=0x40200 data=0x4b0"));
  assert(says("kind=vrm-rail member=2/3 slot=1 address=0x40208 data=0x7"));
  assert(says("kind=vrm-rail member=3/3 slot=2 address=0x40204 data=0x1"));
  assert(says("ldoc3 ACTIVE ACK enable=1 mv=1200 mode=7 client=vrm; aggregate committed by the VRM client, physical state unverified"));
  assert(rows("client=vrm")==1);
  /* A rail that was not migrated keeps every word of its own rows, including
   * the fact that the compatibility layer, not a client, decided it. */
  messages.clear();
  uint64_t u=vote(s,id,SweetRailVDDI,V(true,1800,1880,62000));tick(s);ack(s);
  assert(says("kind=rail-vote member=1/3"));
  assert(says("ldoa14 ACTIVE ACK enable=1 mv=1800 mode=7; physical state unverified"));
  assert(rows("client=vrm")==0&&rows("kind=vrm-rail")==0);
  /* A vote the aggregate already holds prints no address and no TCS. */
  messages.clear();
  uint64_t v=vote(s,id,(SweetRail)KR,V(true,1200,1200,1000));tick(s);
  assert(says("rail=ldoc3 slot=0 aggregate unchanged enable=1 floor=1200 mode=7 count=0; no command, no TCS, vote committed here"));
  /* The dispatch row is the only row this vote produces: no group, no member,
   * no ACK, because nothing was written. */
  assert(!s->fBusy&&s->fQueue.empty());
  assert(rows("SWEET RPMH GROUP")==0&&rows("ACTIVE ACK")==0);
  assert(rows("kind=vrm-rail")==1);
  assert(t<u||u<v);
  /* Every row this card adds fits the console budget it is written for. */
  for(auto&m:messages)if(m.find("SWEET RPMH VRM:")!=std::string::npos)assert(m.size()<=254);
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 puts("PASS: the bind row names the one migrated rail, its member rows and ACK name the client, the compatibility rails keep kind=rail-vote and their own ACK, and an unchanged aggregate prints no address, no command and no TCS");

 /* ---- 6. an uncertain flight moves nothing, and is not retried ----------- */
 {
  IOService*n=NULL;SweetRPMh*s=fresh(&n);uint64_t id=attach(s);
  SweetRailVote was=railAggregate(s,(SweetRail)KR);
  uint64_t t=vote(s,id,(SweetRail)KR,V(true,1200,1200,1000));
  assert(s->fBusy);
  tick(s);
  unsigned w=writes();assert(w>0);
  /* No acknowledgement ever arrives: the deadline expires with the array's
   * status words unable to say whether the three commands landed. */
  tick(s,1000001);
  assert(!s->fBusy);
  SweetRPMhStatus st=status(s,id,t);
  assert(st.uncertain&&st.result!=kIOReturnSuccess&&st.state!=SweetRPMhComplete);
  assert(!railHeld(s,(SweetRail)KR,0));
  assert(sameVote(railAggregate(s,(SweetRail)KR),was));
  assert(says("ldoc3 failed rc=")&&says("client=vrm; ledger unchanged, no reset/retry"));
  /* Nothing is retried afterwards: the array is not re-armed by a later
   * advance, and the only writes after the words is the cleanup mask. */
  unsigned settled=writes();
  tick(s);tick(s,1000);
  assert(writes()==settled);
  /* Nothing was retried: the next request is refused at admission, with the
   * token it would have used never issued. */
  uint64_t before=s->fNextToken,token=0;
  assert(s->requestVote(id,(SweetRail)KR,V(true,1200,1200,0),&token)==kIOReturnNotReady);
  assert(s->fNextToken==before&&says("detail=quarantined"));
  destroy(s,n);dropNub(n);assert(!live&&!liveMaps);reboot();
 }
 puts("PASS: a flight with no acknowledgement is uncertain, moves neither ledger, writes nothing more and is not retried - the next request is refused with no token issued");
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-vrm-rail-') as temp:
    cpp = Path(temp) / 'test.cpp'
    cpp.write_text(common['prelude'] + common['DSI_MEMORY_FIXTURE'] +
                   common['pool_fixture'] + common['header'] + common['source'] + helpers + tests)
    binary = Path(temp) / 'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp),
                    '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=90)