#!/usr/bin/env python3
"""C4-02/C4-03 engine side: one ACTIVE clock vote, and giving it back.
Usage: test-mh2lm-rpmh-clock-vote.py EXTRACTED_XNU

The card asks for one resource, one encoding, through the interface the channel
already has, with the caller's own applied bit moving only after the ACK. This
fixture drives the actual SweetRPMh transaction engine - the same TU the product
builds - and holds it to the four statements the ring will be read against:

  * the encoding that reaches the array is this resource's command address and
    its ladder index, in the rail group's word order, with this slot masked
    before the arm and left masked after it;
  * a submission that is not acknowledged is Pending, not Complete: a queued
    request has no status of its own yet, and a level of 0 is refused here
    because 0 is the withdrawn encoding C4-03 owns;
  * an address another enabled slot already carries is refused before a byte is
    written, and a different address still goes;
  * a vote whose completion never arrives fails with uncertain=1 and no
    applied bit, quarantines the array and starts nothing new;
  * C4-03: the withdrawal is the same flight with the descriptor's first rung in
    the data word, it is refused when this client is not the holder or the
    address is not the one held, and the held record clears on that completion
    alone - a withdrawal that times out leaves the vote standing.

What a completion cannot prove is asserted as text: the ACK row says the vote is
held and the physical rate is unverified, and no rail ledger moves.
"""
from pathlib import Path
import os, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
here = Path(__file__).resolve().parent
parent = here/'test-mh2lm-rpmh-completion-irq.py'
ns = {'__file__': str(parent), '__name__': 'rpmh_clock_vote_fixture'}
exec(compile(parent.read_text().rsplit("\ntests=r'''", 1)[0], str(parent), 'exec'), ns)
common, helpers, prelude = ns['common'], ns['helpers'], ns['prelude']

# The descriptor's fields are the channel's own encoding, private to the two
# classes that build one. This fixture is a third party, so it opens exactly
# that block and nothing else; the friend declaration is asserted so the edit
# cannot silently land on a different class.
source = common['source']
start = source.index('struct SweetRPMhClockDesc {')
private = source.index('private:', start)
assert source.count('friend class IOQcomRPMhCC;') == 1, \
    'the clock descriptor no longer names the one friend this fixture assumes'
assert source.index('friend class IOQcomRPMhCC;') > start
source = source[:private]+'public:'+source[private+len('private:'):]

# Opening the descriptor's block above is not enough to reach the channel: the
# fixture compiles SweetRPMh itself with `class` rewritten to `struct`, which
# erases the access control the kernel really enforces. The cache's three
# helpers are meant to stay private - the only caller is the gate, a member - so
# that is checked against the raw header text, not against the copy that was
# opened for this fixture. A rewrite that quietly exposed them to an outside
# caller would fail here.
raw = (common['arm']/'SweetRPMh.h').read_text() if 'arm' in common else None
assert raw is not None, 'the fixture runner no longer publishes the arm directory'
lines = raw.splitlines()
classline = next(i for i,l in enumerate(lines) if l.startswith('class SweetRPMh :'))
def section_of(needle):
    label = 'private'          # a class body starts private, before any label
    for line in lines[classline+1:]:
        stripped = line.strip()
        if stripped in ('public:', 'protected:', 'private:'):
            label = stripped[:-1]
        if needle in line:
            return label
    raise AssertionError('no declaration of %s' % needle)
for helper in ('IOReturn offerClockHit(', 'void confirmClockState(', 'void dropClockConfirmation('):
    assert section_of(helper) == 'private', '%s is not private in SweetRPMh' % helper
# The public surface the backend uses is unchanged: two request methods, and the
# descriptor they hand over is the one block this fixture opens.
for request in ('IOReturn requestClockVote(', 'IOReturn requestClockWithdrawal('):
    assert section_of(request) == 'public', '%s is not public in SweetRPMh' % request

tests = r'''
static constexpr uint32_t CLOCK=0x30008;      /* xo.lvl: slave 3, four levels */
static bool logged(const std::string &n){
 for(auto &m:messages)if(m.find(n)!=std::string::npos)return true;return false;}
/* Every store this transaction made inside the command array, in order. */
static std::string storesSince(size_t from){
 std::string out;
 for(size_t i=from;i<trace.size();++i){auto &o=trace[i];
  if(!o.write||o.addr<TCS||o.addr>=TCS+0x3000)continue;
  char b[40];snprintf(b,sizeof(b),"%03x=%08x ",(unsigned)(o.addr-TCS),o.value);out+=b;}
 return out;}
/* The words the flight stores in the command array, in order. Two passes: the
 * payload is armed while this slot's line is masked, then posted again with the
 * source restored to what it was, and the trigger goes last - a status word read
 * before the trigger cannot be mistaken for this command's answer. */
static std::string flightText(uint32_t base,uint32_t irq,unsigned bit,uint32_t address,unsigned level){
 char w[40];std::string s;
 auto add=[&](uint32_t off,uint32_t value){snprintf(w,sizeof(w),"%03x=%08x ",off,value);s+=w;};
 add(0u,irq&~(1u<<bit));      /* IRQEnable: this slot's line masked      */
 add(8u,1u<<bit);             /* IRQClear:  the latched bit is W1C       */
 add(base+0x30u,0x10108u);    /* Message:   WriteACK                     */
 add(base+0x34u,address);     /* Address:   the resource's own address   */
 add(base+0x38u,level);       /* Data:      the ladder index, not an mV  */
 add(base+0x10u,1u);          /* Wait                                    */
 add(base+0x1cu,1u);          /* Enable                                  */
 add(base+0x14u,0u);          /* Control:   cleared                      */
 add(base+0x14u,0x10000u);    /* Control:   AMC                          */
 add(0u,irq);                 /* IRQEnable: this slot's source restored  */
 add(base+0x14u,0x1010000u);  /* Control:   AMC|Trigger, the one trigger */
 return s;}
static unsigned occurrences(const std::string &haystack,const std::string &needle){
 unsigned n=0;for(size_t at=haystack.find(needle);at!=std::string::npos;at=haystack.find(needle,at+1))++n;return n;}
static SweetClockVoteStatus voteStatus(SweetRPMh*s,uint64_t id,uint64_t token){
 SweetClockVoteStatus q{};assert(s->copyClockVoteStatus(id,token,&q)==0);return q;}
/* C4-05: `cached` is the channel's own statement that it answered from a state
 * it had already confirmed. The helper defaults it to "no", so every call above
 * this card keeps meaning what it meant. */
static void ask(SweetRPMh*s,uint64_t id,uint32_t address,unsigned count,unsigned level,
                IOReturn expect,uint64_t *token=nullptr,bool *cached=nullptr){
 static uint64_t sink;uint64_t *out=token?token:&sink;*out=0x5a5a5a5a;
 bool ignored=false;if(!cached)cached=&ignored;*cached=false;
 SweetRPMhClockDesc d;d.address=address;d.count=count;d.slave=3;
 IOReturn rc=s->requestClockVote(id,1,d,level,out,cached);
 if(rc!=expect){fprintf(stderr,"ASK address=%#x count=%u level=%u got=%#x want=%#x token=%#llx busy=%d quar=%d\n",
  address,count,level,(unsigned)rc,(unsigned)expect,(unsigned long long)*out,s->fBusy?1:0,s->fQuarantine?1:0);abort();}}
static void wd(SweetRPMh*s,uint64_t id,uint32_t address,unsigned count,unsigned level,
               IOReturn expect,uint64_t *token=nullptr,bool *cached=nullptr){
 static uint64_t sink;uint64_t *out=token?token:&sink;*out=0x5a5a5a5a;
 bool ignored=false;if(!cached)cached=&ignored;*cached=false;
 SweetRPMhClockDesc d;d.address=address;d.count=count;d.slave=3;
 IOReturn rc=s->requestClockWithdrawal(id,1,d,level,out,cached);
 if(rc!=expect){fprintf(stderr,"WD address=%#x count=%u level=%u got=%#x want=%#x token=%#llx held=%llu\n",
  address,count,level,(unsigned)rc,(unsigned)expect,(unsigned long long)*out,
  (unsigned long long)s->fClockHeldToken);abort();}}
/* The one completion a flight waits for: this slot's fresh IRQ, this slot's
 * status word with both ACK bits, then the two ticks that retire it. */
static void complete(SweetRPMh*s){
 assert(s->fExecuting);
 const unsigned bit=s->fTCSIndex;
 const uint32_t base=s->fTCSIndex*0x2a0;
 regs[TCS+4]|=1u<<bit;regs[TCS+base+0x18]=1;regs[TCS+base+0x3c]=(1u<<8)|(1u<<16);
 tick(s);tick(s);assert(!s->fBusy);}
static void settleDown(SweetRPMh*s,IOService*n){
 destroy(s,n);dropNub(n);assert(!live&&!liveMaps&&subscriptions.empty());
 queued.clear();reboot();}
int main(){
 /* ============ A: encode, submit, trigger, ACK, applied ============ */
 fixtures();resourceMode=2;
 auto *n=nub();auto *s=make(n);
 assert(s->fMode==2&&s->fRSC&&s->fTCS&&!s->fDelegated);
 uint64_t id=attach(s);
 size_t mark=trace.size();
 uint64_t token=0;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&token);
 assert(token);
 /* Admitted: this resource, this level, one command, and nothing written yet.
  * The token exists before the array has seen a byte, so the encoding below is
  * the only thing that separates a submitted vote from a completed one. */
 assert(s->fBusy&&s->fClockRequest&&!s->fArcRequest&&!s->fRegisterRequest);
 assert(s->fClockAddress==CLOCK&&s->fClockValue==3);
 assert(s->fCommandCount==1u&&s->fCommandMask==1u);
 assert(storesSince(mark).empty());
 auto submitted=voteStatus(s,id,token);
 assert(submitted.state==SweetRPMhPending&&submitted.token==token);
 assert(!submitted.applied&&!submitted.uncertain&&submitted.result==0);
 /* The ACK has not arrived, so the applied bit is still false for a caller who
  * asks again in the same window. */
 assert(!voteStatus(s,id,token).applied);
 tick(s);
 assert(s->fExecuting&&s->fIRQArmed);
 const unsigned bit=s->fTCSIndex;
 const uint32_t base=s->fTCSIndex*0x2a0;
 /* The stored words, in order, are the rail group's sequence with this
  * resource's address and ladder index in the two payload words. */
 assert(storesSince(mark)==flightText(base,s->fSavedIRQ,bit,CLOCK,3));
 assert(regs[TCS+base+0x34]==CLOCK&&regs[TCS+base+0x38]==3);
 /* Control still carries the trigger this transaction raised; the cleanup that
  * drops it runs after the completion, not before it. */
 assert(regs[TCS+base+0x14]==0x1010000u);
 assert(regs[TCS+base+0x10]==1&&regs[TCS+base+0x1c]==1);
 /* The enable word is back to exactly what it was: this flight masked its own
  * slot, never enabled another's, and left nothing else raised. */
 assert(regs[TCS]==s->fSavedIRQ);
 assert(!s->fOwned[SweetRailVDDI]&&!s->fOwned[SweetRailVPNL]);
 /* Fresh completion: our own trigger, our own completion bit. */
 regs[TCS+4]|=1u<<bit;regs[TCS+base+0x18]=1;regs[TCS+base+0x3c]=(1u<<8)|(1u<<16);
 tick(s);tick(s);
 assert(!s->fBusy);
 auto done=voteStatus(s,id,token);
 assert(done.state==SweetRPMhComplete&&done.token==token);
 assert(done.applied&&!done.uncertain&&done.result==kIOReturnSuccess);
 assert(done.address==CLOCK&&done.level==3&&done.generation);
 assert(logged("clock ACTIVE ACK address=0x30008 level=3"));
 assert(logged("vote held, physical rate unverified"));
 /* A clock vote is not a rail vote: no rail aggregate, no ownership, and the
  * array was written exactly once. */
 assert(!s->fOwned[SweetRailVDDI]&&!s->fOwned[SweetRailVPNL]&&!s->fOwned[SweetRailHost]);
 /* The completion's cleanup may add words; the flight it answers is unchanged,
  * and the payload address appears exactly once - one command, no retry. */
 const std::string flight=flightText(base,s->fSavedIRQ,bit,CLOCK,3);
 const std::string words=storesSince(mark);
 assert(words.compare(0,flight.size(),flight)==0);
 assert(occurrences(words,"034=00030008")==1);
 /* The status is the identity's, not the slot's. */
 uint64_t other=attach(s);
 SweetClockVoteStatus foreign{};assert(s->copyClockVoteStatus(other,token,&foreign)==kIOReturnNotFound);
 assert(s->copyClockVoteStatus(id,token+1,&foreign)==kIOReturnNotFound);

 /* ============ B: refusals that must not reach the array ============ */
 mark=trace.size();
 /* 0 is the withdrawn encoding, not an on request: C4-03 owns it. */
 ask(s,id,CLOCK,4,0,kIOReturnBadArgument);
 /* Off the end of the ladder, or a count the caller cannot honour. */
 ask(s,id,CLOCK,4,4,kIOReturnBadArgument);
 ask(s,id,CLOCK,4,16,kIOReturnBadArgument);
 ask(s,id,CLOCK,0,3,kIOReturnBadArgument);
 /* No address, or an address with no slave class in it. */
 ask(s,id,0,4,3,kIOReturnBadArgument);
 ask(s,id,0x8,4,3,kIOReturnBadArgument);
 assert(storesSince(mark).empty()&&!s->fBusy);
 settleDown(s,n);

 /* ============ C: duplicate address, then a vote that waits ============ */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 /* The second slot reads enabled and carries this resource: the duplicate check
  * works off the Enable word and the command address, which is what a live
  * command leaves in the array. Slot 0 stays idle, so what follows can run. */
 regs[TCS+0x2a0+0x1c]=1u;regs[TCS+0x2a0+0x34]=CLOCK;
 mark=trace.size();
 uint64_t busy=0;ask(s,id,CLOCK,4,3,kIOReturnBusy,&busy);
 assert(busy==0&&!s->fBusy&&storesSince(mark).empty());
 /* A resource no slot holds still starts, on the slot that is idle, so the
  * refusal above was the duplicate and not the caller. */
 /* The choice is the idle slot, and the slot that already carries another
  * resource is not the one this vote is given. */
 unsigned chosen=9;assert(s->selectClockTCS(0x30048,&chosen)==kIOReturnSuccess&&chosen==0);
 uint64_t fresh=0;ask(s,id,0x30048,4,3,kIOReturnSuccess,&fresh);
 assert(fresh&&s->fBusy&&s->fTCSIndex==0);
 /* A second vote for the same consumer and resource while the first is
  * outstanding is a duplicate too: refused, no token, no store. */
 mark=trace.size();
 uint64_t dup=0;ask(s,id,0x30048,4,3,kIOReturnBusy,&dup);
 assert(dup==0&&storesSince(mark).empty());
 /* Another consumer's vote for another resource is accepted and waits. It is
  * readable at once, against its own token, and it is Pending: queued is not
  * complete, and the ACK below belongs to the first consumer, not to this one. */
 uint64_t second=attach(s);
 uint64_t waiting=0;ask(s,second,0x30088,4,3,kIOReturnSuccess,&waiting);
 assert(waiting&&waiting!=fresh);
 auto queued=voteStatus(s,second,waiting);
 assert(queued.state==SweetRPMhPending&&!queued.applied&&!queued.uncertain);
 assert(queued.token==waiting&&queued.address==0x30088&&queued.level==3);
 /* Not the other consumer's answer: the status is keyed by the identity. */
 SweetClockVoteStatus borrowed{};assert(s->copyClockVoteStatus(id,waiting,&borrowed)==kIOReturnNotFound);
 /* The first transaction's own completion: it has to have been triggered for a
  * completion to mean anything. */
 tick(s);
 assert(s->fExecuting);
 regs[TCS+4]|=1u<<s->fTCSIndex;
 regs[TCS+s->fTCSIndex*0x2a0+0x18]=1;
 regs[TCS+s->fTCSIndex*0x2a0+0x3c]=(1u<<8)|(1u<<16);
 tick(s);tick(s);
 assert(voteStatus(s,id,fresh).applied&&voteStatus(s,id,fresh).address==0x30048);
 /* The waiting vote takes the slot the ACK cleaned up, still unapplied. */
 assert(s->fBusy&&s->fClockRequest&&s->fClockAddress==0x30088&&s->fClockValue==3);
 assert(!voteStatus(s,second,waiting).applied);
 assert(voteStatus(s,second,waiting).state==SweetRPMhPending);
 tick(s);
 assert(s->fExecuting);
 assert(storesSince(mark).find("034=00030088")!=std::string::npos);
 regs[TCS+4]|=1u<<s->fTCSIndex;
 regs[TCS+s->fTCSIndex*0x2a0+0x18]=1;
 regs[TCS+s->fTCSIndex*0x2a0+0x3c]=(1u<<8)|(1u<<16);
 tick(s);tick(s);
 auto doneSecond=voteStatus(s,second,waiting);
 assert(doneSecond.state==SweetRPMhComplete&&doneSecond.applied);
 assert(doneSecond.address==0x30088&&doneSecond.level==3&&doneSecond.generation);
 settleDown(s,n);

 /* ============ D: no ACK is a failure, never a completion ============ */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 token=0;ask(s,id,CLOCK,4,3,kIOReturnSuccess,&token);
 tick(s);
 assert(s->fExecuting&&voteStatus(s,id,token).state==SweetRPMhPending);
 /* Past the transaction deadline with no completion: nothing about the time
  * that passed turns Pending into Complete. */
 fakeTicks+=1200ull*1000ull*1000ull;
 tick(s,0);
 assert(!s->fBusy);
 auto failed=voteStatus(s,id,token);
 assert(failed.state==SweetRPMhFailed&&failed.result==kIOReturnTimeout);
 assert(failed.uncertain&&!failed.applied);
 assert(logged("clock failed rc=")&&logged("vote not applied, no retry/reset"));
 assert(logged("SNAPSHOT: reason=deadline")&&logged("request=CLOCK"));
 assert(logged("kind=clock-vote"));
 assert(s->fQuarantine);
 /* The array is unknown now, so nothing new is started and nothing is written:
  * no retry, no reset, no second attempt at the same resource. */
 mark=trace.size();
 uint64_t after=0;ask(s,id,CLOCK,4,3,kIOReturnNotReady,&after);
 assert(after==0&&storesSince(mark).empty());
 settleDown(s,n);
 /* ============ E: the vote given back, and the ledger that survives ============ */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 /* Hold one vote first: a withdrawal with nothing held is a refusal the next
  * block asks about, and this one needs something real to retire. */
 uint64_t held=0;ask(s,id,CLOCK,4,3,kIOReturnSuccess,&held);
 tick(s);assert(s->fExecuting);
 assert(s->fClockHeldToken==0);   /* admitted is not held */
 complete(s);
 auto heldStatus=voteStatus(s,id,held);
 assert(heldStatus.applied&&heldStatus.level==3);
 assert(s->fClockHeldClient==s->fClients[0].id&&s->fClockHeldAddress==CLOCK);
 assert(s->fClockHeldLevel==3&&s->fClockHeldToken==held&&s->fClockHeldGeneration);
 /* The withdrawal is the same flight with the descriptor's off rung in the data
  * word: the ledger is still the vote's while the command is in the array, and
  * the array has not been written yet. */
 mark=trace.size();
 uint64_t back=0;wd(s,id,CLOCK,4,0,kIOReturnSuccess,&back);
 assert(back&&back!=held);
 assert(s->fBusy&&s->fClockRequest&&s->fClockWithdraw);
 assert(s->fClockAddress==CLOCK&&s->fClockValue==0);
 assert(s->fClockHeldToken==held);
 assert(storesSince(mark).empty());
 auto queuedBack=voteStatus(s,id,back);
 assert(queuedBack.state==SweetRPMhPending&&!queuedBack.applied);
 tick(s);
 assert(s->fExecuting);
 const unsigned wbit=s->fTCSIndex;
 const uint32_t wbase=s->fTCSIndex*0x2a0;
 /* Identical word order, identical address, and 0 in the ladder word: a
  * withdrawal is not a second kind of command, only another value of this one. */
 assert(storesSince(mark)==flightText(wbase,s->fSavedIRQ,wbit,CLOCK,0));
 assert(regs[TCS+wbase+0x38]==0u);
 regs[TCS+4]|=1u<<wbit;regs[TCS+wbase+0x18]=1;regs[TCS+wbase+0x3c]=(1u<<8)|(1u<<16);
 tick(s);tick(s);
 auto retired=voteStatus(s,id,back);
 assert(retired.state==SweetRPMhComplete&&retired.applied&&!retired.uncertain);
 assert(retired.address==CLOCK&&retired.level==0&&retired.generation>heldStatus.generation);
 assert(logged("clock WITHDRAW ACK address=0x30008 level=0"));
 assert(logged("own vote retired, remote aggregate and physical rate unverified"));
 /* The ledger clears on this exit and only this exit. */
 assert(!s->fClockHeldClient&&!s->fClockHeldAddress&&!s->fClockHeldLevel);
 assert(!s->fClockHeldToken&&!s->fClockHeldGeneration&&!s->fClockWithdraw);
 /* One client keeps one answer: the vote's own token is no longer the identity's
  * current flight, and asking about it is a miss rather than a stale success. */
 SweetClockVoteStatus stale{};
 assert(s->copyClockVoteStatus(id,held,&stale)==kIOReturnNotFound);
 assert(voteStatus(s,id,back).state==SweetRPMhComplete);

 /* Nothing held now, so the same request is refused before it costs a token. */
 mark=trace.size();
 uint64_t none=0;wd(s,id,CLOCK,4,0,kIOReturnNotPermitted,&none);
 assert(none==0&&storesSince(mark).empty()&&!s->fBusy);
 /* The off rung is the descriptor's, read back rather than assumed: the vote's
  * on value in that slot is not a withdrawal of anything. */
 wd(s,id,CLOCK,4,3,kIOReturnBadArgument);
 wd(s,id,CLOCK,4,16,kIOReturnBadArgument);
 wd(s,id,CLOCK,0,0,kIOReturnBadArgument);
 wd(s,id,0,4,0,kIOReturnBadArgument);
 assert(storesSince(mark).empty());

 /* Hold again, then ask as someone else and as the holder with the wrong
  * address: neither answer may move the ledger. */
 uint64_t again=0;ask(s,id,CLOCK,4,3,kIOReturnSuccess,&again);
 tick(s);complete(s);
 assert(s->fClockHeldToken==again);
 uint64_t other2=attach(s);
 mark=trace.size();
 wd(s,other2,CLOCK,4,0,kIOReturnNotPermitted);
 assert(s->fClockHeldToken==again&&storesSince(mark).empty());
 wd(s,id,0x30048,4,0,kIOReturnBadArgument);
 assert(s->fClockHeldToken==again&&storesSince(mark).empty());
 /* And the holder's own request still goes, with the ledger it claimed. */
 uint64_t final=0;wd(s,id,CLOCK,4,0,kIOReturnSuccess,&final);
 assert(s->fClockHeldToken==again&&final!=again);
 tick(s);complete(s);
 assert(voteStatus(s,id,final).applied&&!s->fClockHeldToken);
 settleDown(s,n);

 /* ============ F: a withdrawal that fails keeps the vote it could not retire ============ */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 uint64_t stuck=0;ask(s,id,CLOCK,4,3,kIOReturnSuccess,&stuck);
 tick(s);complete(s);
 mark=trace.size();
 uint64_t lost=0;wd(s,id,CLOCK,4,0,kIOReturnSuccess,&lost);
 tick(s);assert(s->fExecuting);
 /* Past the deadline with no completion: the page cannot prove the vote is
  * gone, so it must not act as if it were. */
 fakeTicks+=1200ull*1000ull*1000ull;
 tick(s,0);
 auto dead=voteStatus(s,id,lost);
 assert(dead.state==SweetRPMhFailed&&dead.result==kIOReturnTimeout&&dead.uncertain);
 assert(!dead.applied);
 assert(logged("clock withdraw failed rc="));
 assert(logged("vote still recorded as held, no retry/reset"));
 assert(s->fClockHeldToken==stuck&&s->fClockHeldAddress==CLOCK&&s->fClockHeldLevel==3);
 assert(s->fQuarantine);
 /* Uncertain poisons the page: nothing else is started this boot. */
 mark=trace.size();
 uint64_t refused=0;wd(s,id,CLOCK,4,0,kIOReturnNotReady,&refused);
 assert(refused==0&&storesSince(mark).empty());
 uint64_t vote=0;ask(s,id,CLOCK,4,3,kIOReturnNotReady,&vote);
 assert(vote==0&&storesSince(mark).empty());
 settleDown(s,n);

 /* ============ G: the same state twice, answered once (C4-05) ============ */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 /* The key is the channel's own identity, the resource, the context and the
  * level - four words, no fewer. Each of them alone must break a match, or a
  * state confirmed for one of them would answer for another. */
 assert(SweetRPMhClockStateSame(0x11,CLOCK,SweetRPMhContextActive,3,
                                0x11,CLOCK,SweetRPMhContextActive,3));
 assert(!SweetRPMhClockStateSame(0x11,CLOCK,SweetRPMhContextActive,3,
                                 0x12,CLOCK,SweetRPMhContextActive,3));
 assert(!SweetRPMhClockStateSame(0x11,CLOCK,SweetRPMhContextActive,3,
                                 0x11,0x30048,SweetRPMhContextActive,3));
 assert(!SweetRPMhClockStateSame(0x11,CLOCK,SweetRPMhContextActive,3,
                                 0x11,CLOCK,SweetRPMhContextSleep,3));
 assert(!SweetRPMhClockStateSame(0x11,CLOCK,SweetRPMhContextActive,3,
                                 0x11,CLOCK,SweetRPMhContextActive,1));
 /* Only the clock command class is a candidate. A rail vote, a display corner
  * and a register-bandwidth proposal are each refused here without being
  * admitted, so an ordered batch or a BCM commit can never be answered from a
  * clock confirmation. */
 uint64_t notClock=7;bool wasCached=true;
 assert(s->offerClockHit(id,SweetAppsRequestRailVote,CLOCK,3,&notClock,&wasCached)==kIOReturnNotFound);
 assert(s->offerClockHit(id,SweetAppsRequestDisplayCorner,CLOCK,3,&notClock,&wasCached)==kIOReturnNotFound);
 assert(s->offerClockHit(id,SweetAppsRequestRegisterBandwidth,CLOCK,3,&notClock,&wasCached)==kIOReturnNotFound);
 assert(notClock==7&&!wasCached);
 /* A page that has completed nothing has confirmed nothing: the first vote of
  * this boot is a command even at the level a later ask will be answered with,
  * and admission alone does not write the record. */
 assert(!s->fClockConfirmedValid);
 size_t hitMark=trace.size();
 uint64_t first=0;bool cached=true;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&first,&cached);
 assert(!cached&&first&&s->fBusy&&storesSince(hitMark).empty());
 assert(!s->fClockConfirmedValid&&!s->fClockConfirmedToken);
 tick(s);
 /* Triggered and still unanswered: the record is still empty, and a repeat is
  * the duplicate the channel already refuses - pending is never an ACK. */
 uint64_t inFlight=0;
 ask(s,id,CLOCK,4,3,kIOReturnBusy,&inFlight,&cached);
 assert(!cached&&inFlight==0&&!s->fClockConfirmedValid);
 assert(s->fClockConfirmedDrv==0&&s->fClockConfirmedGeneration==0);
 complete(s);
 auto confirmed=voteStatus(s,id,first);
 assert(confirmed.applied&&confirmed.generation&&!confirmed.cached&&!confirmed.sourceToken);
 /* Exactly the completion writes the record: the level the array acknowledged,
  * the identity of this channel, the context it was written in, and the command
  * that proved it. */
 assert(s->fClockConfirmedValid);
 assert(s->fClockConfirmedDrv==s->fIdentityId);
 assert(s->fClockConfirmedDrv!=0);
 assert(s->fClockConfirmedAddress==CLOCK);
 assert(s->fClockConfirmedContext==SweetRPMhContextActive);
 assert(s->fClockConfirmedLevel==3);
 assert(s->fClockConfirmedToken==first);
 assert(s->fClockConfirmedGeneration==confirmed.generation);

 /* ---- the same state, asked againHit: answered, not sent ---- */
 hitMark=trace.size();
 uint64_t hit=0;cached=false;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&hit,&cached);
 assert(cached&&hit&&hit!=first);
 auto answered=voteStatus(s,id,hit);
 assert(answered.state==SweetRPMhComplete&&answered.applied&&!answered.uncertain);
 assert(answered.token==hit&&answered.address==CLOCK&&answered.level==3);
 /* The answer says where it came from: the completing command, named, and a
  * generation of 0 because this request had no flight of its own. */
 assert(answered.cached&&answered.sourceToken==first&&answered.generation==0);
 /* Nothing was sent: no store, no slot, no trigger, no outstanding request. */
 /* Nothing was sent: no store, no slot, no trigger, no outstanding flight.
  * (fExecuting is the last flight's record and is only reset when the next
  * request is admitted, so the flight identity is what says "nothing in
  * flight" here - fBusy and the retired token.) */
 assert(storesSince(hitMark).empty()&&!s->fBusy&&!s->fFlightToken&&!s->fCurrentValid);
 assert(s->fCommandCount==1u);   /* the count this page retired with, unchanged */
 /* The hit does not refresh the record it was answered from, so a second one
  * names the same completing command and still costs no command. */
 uint64_t againHit=0;cached=false;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&againHit,&cached);
 assert(cached&&againHit!=hit);
 assert(voteStatus(s,id,againHit).sourceToken==first);
 assert(storesSince(hitMark).empty()&&!s->fBusy);
 assert(s->fClockConfirmedToken==first&&s->fClockConfirmedGeneration==confirmed.generation);
 /* Neither does it move the vote this page holds: the state a withdrawal will
  * be checked against is still the one the original command established. */
 assert(s->fClockHeldClient==s->fClients[0].id&&s->fClockHeldAddress==CLOCK&&
        s->fClockHeldLevel==3);
 assert(s->fClockHeldToken==first&&s->fClockHeldGeneration==confirmed.generation);
 assert(logged("clock cache-hit kind=vote address=0x30008 level=3 source-token="));
 assert(logged("same confirmed state, no command sent"));

 /* ---- a changed value is a real transaction, twice ---- */
 hitMark=trace.size();
 uint64_t lower=0;cached=true;
 ask(s,id,CLOCK,4,1,kIOReturnSuccess,&lower,&cached);
 assert(!cached&&lower&&s->fBusy&&s->fClockValue==1);
 /* While that command is in flight the confirmed state is still level 3, and a
  * caller asks for it againHit. Answering from the record here would claim a state
  * the outstanding command is about to change, so the channel stands down and
  * says so rather than answering as applied. */
 uint64_t refusedBusy=0;
 ask(s,id,CLOCK,4,3,kIOReturnBusy,&refusedBusy,&cached);
 assert(!cached&&refusedBusy==0);
 assert(logged("clock cache-refused kind=vote address=0x30008 level=3 detail=channel-busy"));
 assert(storesSince(hitMark).empty());
 tick(s);
 const unsigned lb=s->fTCSIndex;const uint32_t lbase=lb*0x2a0;
 /* One command, the whole rail-group word order, this resource and level 1. */
 assert(storesSince(hitMark)==flightText(lbase,s->fSavedIRQ,lb,CLOCK,1));
 complete(s);
 auto changed=voteStatus(s,id,lower);
 assert(changed.applied&&changed.generation&&!changed.cached);
 assert(s->fClockConfirmedLevel==1&&s->fClockConfirmedToken==lower);
 /* The record names the level it replaced, which is what makes the row an
  * account of a real change rather than a second confirmation. */
 assert(logged("clock cache-miss address=0x30008 level=1 confirmed-level=3"));
 /* And level 3 is no longer confirmed, so asking for it againHit sends. */
 hitMark=trace.size();
 uint64_t backThree=0;cached=true;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&backThree,&cached);
 assert(!cached&&backThree&&s->fBusy&&s->fClockValue==3);
 tick(s);
 const unsigned bb=s->fTCSIndex;
 assert(storesSince(hitMark)==flightText(bb*0x2a0,s->fSavedIRQ,bb,CLOCK,3));
 complete(s);
 assert(voteStatus(s,id,backThree).generation&&s->fClockConfirmedLevel==3);

 /* ---- another resource's confirmation is not this one's ---- */
 hitMark=trace.size();
 uint64_t elsewhere=0;cached=false;
 ask(s,id,0x30048,4,2,kIOReturnSuccess,&elsewhere,&cached);
 assert(!cached&&elsewhere&&s->fBusy);
 tick(s);complete(s);
 assert(s->fClockConfirmedAddress==0x30048&&s->fClockConfirmedLevel==2);
 assert(s->fClockConfirmedToken==elsewhere);
 /* CLOCK was acknowledged at level 3 a moment ago, but this page's record now
  * stands for another address, so the same request is a command againHit. */
 hitMark=trace.size();
 uint64_t notCached=0;cached=true;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&notCached,&cached);
 assert(!cached&&notCached&&s->fBusy);
 tick(s);complete(s);
 assert(!storesSince(hitMark).empty()&&s->fClockConfirmedAddress==CLOCK);
 assert(s->fClockConfirmedLevel==3);
 /* A record for another address is replaced rather than compared: there is no
  * previous state of this resource to name, so this confirmation has no miss row
  * of its own - the miss rows belong to changes of one address's own level. */
 assert(voteStatus(s,id,notCached).generation!=0);

 /* ---- the holder's own name is part of what is answered ---- */
 /* Another consumer asking for the state this page holds for the first one is
  * not a redundant request: the confirmation belongs to the name that holds it,
  * so this one is a second demand and costs its own command. */
 uint64_t otherName=attach(s);
 hitMark=trace.size();
 uint64_t foreignHit=0;cached=true;
 ask(s,otherName,CLOCK,4,3,kIOReturnSuccess,&foreignHit,&cached);
 assert(!cached&&foreignHit&&s->fBusy&&s->fClockAddress==CLOCK&&s->fClockValue==3);
 tick(s);complete(s);
 assert(!storesSince(hitMark).empty());
 assert(voteStatus(s,otherName,foreignHit).generation!=0);
 assert(s->fClockConfirmedLevel==3&&s->fClockConfirmedToken==foreignHit);
 /* The second name is the holder now, so the withdrawal below is its own. */
 assert(s->fClockHeldToken==foreignHit);

 /* ---- a withdrawal is its own confirmation, and answers nothing ---- */
 /* Retire the vote: the off rung is confirmed by the same completion that
  * clears the held record, which is precisely why a repeat withdrawal cannot be
  * answered from it - there is no held vote left for it to stand for. */
 uint64_t retire=0;cached=true;
 wd(s,otherName,CLOCK,4,0,kIOReturnSuccess,&retire,&cached);
 assert(!cached&&retire);
 tick(s);complete(s);
 auto retiredOff=voteStatus(s,otherName,retire);
 assert(retiredOff.applied&&retiredOff.generation>confirmed.generation&&!retiredOff.cached);
 assert(s->fClockConfirmedValid&&s->fClockConfirmedLevel==0);
 assert(!s->fClockHeldClient&&!s->fClockHeldToken);
 hitMark=trace.size();
 uint64_t repeatRetire=0;cached=true;
 wd(s,id,CLOCK,4,0,kIOReturnNotPermitted,&repeatRetire,&cached);
 assert(!cached&&repeatRetire==0&&storesSince(hitMark).empty()&&!s->fBusy);
 /* The confirmed off rung is not a licence to send it againHit: nothing in the
  * ring may claim a withdrawal was answered from a state no name holds. */
 assert(!logged("clock cache-hit kind=withdraw"));
 settleDown(s,n);

 /* ============ H: a command that never completes stops being an answer ===== */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 uint64_t good=0;cached=false;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&good,&cached);
 tick(s);complete(s);
 assert(s->fClockConfirmedValid&&s->fClockConfirmedLevel==3);
 auto goodStatus=voteStatus(s,id,good);
 assert(goodStatus.applied&&goodStatus.generation);
 /* The same value asked again is answered from the record, to show the record
  * is live before the command that destroys it. */
 uint64_t proven=0;cached=false;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&proven,&cached);
 assert(cached&&proven);
 /* Now a different level is commanded and never completed. The array may have
  * taken the write, so this page can no longer say what it holds: the record is
  * dropped, and the row names why. */
 uint64_t doomed=0;cached=true;
 ask(s,id,CLOCK,4,2,kIOReturnSuccess,&doomed,&cached);
 assert(!cached&&s->fBusy);
 tick(s);
 fakeTicks+=1200ull*1000ull*1000ull;
 tick(s,0);
 assert(!s->fBusy&&voteStatus(s,id,doomed).state==SweetRPMhFailed);
 assert(!s->fClockConfirmedValid&&!s->fClockConfirmedToken);
 assert(!s->fClockConfirmedGeneration&&!s->fClockConfirmedLevel);
 assert(logged("clock confirmed-dropped address=0x30008 level=3 detail=vote-not-completed"));
 /* The same value is not a hit after that: this page is quarantined, so it is
  * refused outright rather than answered from a state it can no longer vouch
  * for - and the request costs no token and no store. */
 unsigned hitsBefore=0;
 for(auto &m:messages)hitsBefore+=occurrences(m,"clock cache-hit");
 hitMark=trace.size();
 uint64_t afterLoss=0;cached=true;
 ask(s,id,CLOCK,4,3,kIOReturnNotReady,&afterLoss,&cached);
 assert(!cached&&afterLoss==0&&storesSince(hitMark).empty());
 /* Nothing answered the request, so nothing new may claim to have. */
 unsigned hitsAfter=0;
 for(auto &m:messages)hitsAfter+=occurrences(m,"clock cache-hit");
 assert(hitsAfter==hitsBefore);
 settleDown(s,n);

/* ============ I: an era that turns under the record (C4-06) ============ */
 /* A confirmed state, a hit that proves the record is live, and then one
  * explicit invalidation: the state the record vouched for is no longer known,
  * while the demand that produced it is still standing. */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 uint64_t kept=0;cached=true;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&kept,&cached);
 assert(!cached&&kept&&s->fClockEpoch==1&&s->fClockFlightEpoch==1);
 tick(s);complete(s);
 assert(s->fClockConfirmedValid&&s->fClockConfirmedToken==kept);
 uint64_t proof=0;cached=false;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&proof,&cached);
 assert(cached&&proof&&s->fClockConfirmedToken==kept);
 const uint64_t heldToken=s->fClockHeldToken;
 const unsigned heldLevel=s->fClockHeldLevel;
 const unsigned commandsBefore=s->fCommandCount;
 /* The invalidation is not a command and not a withdrawal: it stores nothing,
  * admits nothing, costs no token, and reports the era it left behind. */
 size_t invMark=trace.size();
 unsigned epoch=0;
 assert(s->invalidateClockCache("explicit",&epoch)==kIOReturnSuccess);
 assert(epoch==2&&s->fClockEpoch==2&&s->fClockFlightEpoch==1);
 assert(storesSince(invMark).empty()&&!s->fBusy&&s->fCommandCount==commandsBefore);
 /* What it erases is the record, not the demand: the name still holds the vote
  * it cast, which is why the off rung below is still its to withdraw. */
 assert(!s->fClockConfirmedValid&&!s->fClockConfirmedToken);
 assert(!s->fClockConfirmedGeneration&&!s->fClockConfirmedLevel&&!s->fClockConfirmedDrv);
 assert(s->fClockHeldToken==heldToken&&s->fClockHeldLevel==heldLevel&&heldLevel==3);
 assert(logged("clock cache-invalidated epoch=1->2 had=level-3 held=1 detail=explicit; "
  "transport confirmation unknown, demand untouched"));
 /* The same value after the turn is a real command againAsk - admitted, triggered,
  * its own token, its own generation - and it is not reported as a change of
  * level, because the state it would have changed from was erased rather than
  * left standing at another value. */
 unsigned missesBefore=0;
 for(auto &m:messages)missesBefore+=occurrences(m,"clock cache-miss");
 size_t reMark=trace.size();
 uint64_t resent=0;cached=true;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&resent,&cached);
 assert(!cached&&resent&&resent!=kept&&resent!=proof&&s->fBusy&&s->fClockValue==3);
 assert(storesSince(reMark).empty()&&!s->fClockConfirmedValid);
 tick(s);
 assert(storesSince(reMark)==flightText(s->fTCSIndex*0x2a0,s->fSavedIRQ,s->fTCSIndex,CLOCK,3));
 complete(s);
 auto resentStatus=voteStatus(s,id,resent);
 assert(resentStatus.applied&&resentStatus.generation&&!resentStatus.cached);
 unsigned missesAfter=0;
 for(auto &m:messages)missesAfter+=occurrences(m,"clock cache-miss");
 assert(missesAfter==missesBefore);
 assert(s->fClockConfirmedValid&&s->fClockConfirmedLevel==3&&
        s->fClockConfirmedToken==resent);
 /* The demand was the same one all along, so the retried command rewrote the
  * held record instead of opening a second demand for it. */
 assert(s->fClockHeldToken==resent&&s->fClockHeldGeneration==resentStatus.generation);
 /* And it is retired exactly as it would have been without the invalidation:
  * the era turned under a cache entry, not under the vote. */
 uint64_t retiredC6=0;cached=true;
 wd(s,id,CLOCK,4,0,kIOReturnSuccess,&retiredC6,&cached);
 assert(!cached&&retiredC6);
 tick(s);complete(s);
 assert(s->fClockConfirmedLevel==0&&!s->fClockHeldToken&&!s->fClockHeldClient);
 settleDown(s,n);

 /* ---- an invalidation with nothing to erase still turns the era ---- */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 assert(!s->fClockConfirmedValid&&s->fClockEpoch==1);
 unsigned emptyEpoch=0;
 assert(s->invalidateClockCache("explicit",&emptyEpoch)==kIOReturnSuccess&&emptyEpoch==2);
 assert(!s->fClockConfirmedValid&&!s->fBusy&&s->fClockEpoch==2);
 assert(logged("clock cache-invalidated epoch=1->2 had=none held=0 detail=explicit; "
  "transport confirmation unknown, demand untouched"));
 /* A page that has confirmed nothing has nothing to forget, so its first vote
  * is the command it always was - and it has no state to name as replaced. */
 size_t firstMark=trace.size();
 uint64_t firstAsk=0;cached=true;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&firstAsk,&cached);
 assert(!cached&&firstAsk&&s->fBusy);
 tick(s);complete(s);
 assert(!storesSince(firstMark).empty()&&s->fClockConfirmedValid);
 assert(!logged("clock cache-miss address=0x30008 level=3"));
 settleDown(s,n);

 /* ---- a record made by another channel answers nothing here ---- */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 uint64_t mine=0;cached=false;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&mine,&cached);
 tick(s);complete(s);
 assert(s->fClockConfirmedValid&&s->fClockConfirmedDrv==s->fIdentityId);
 /* The channel's own identity is part of the state key, so a record stamped by
  * somebody else is not a candidate: it is refused before a token exists and
  * before the row that would claim a hit. On this array a second channel cannot
  * own the command memory at all - the resource fixture holds the one-owner
  * rejection - so this is the shape isolation has here: one channel, one slot,
  * one identity, and an entry that says whose it is. */
 const uint64_t owner=s->fClockConfirmedDrv;
 s->fClockConfirmedDrv=owner+1;
 uint64_t notMine=7;bool wasCachedC6=true;
 assert(s->offerClockHit(id,SweetAppsRequestClockVote,CLOCK,3,&notMine,&wasCachedC6)==kIOReturnNotFound);
 assert(notMine==7&&!wasCachedC6&&!logged("clock cache-hit"));
 s->fClockConfirmedDrv=owner;
 /* An invalidation speaks for this page's transport memory alone: it moves this
  * page's era, erases this page's record, and prints the demand this page is
  * holding - which is the vote the name cast, not the confirmation. */
 unsigned ownEpoch=0;
 assert(s->invalidateClockCache("explicit",&ownEpoch)==kIOReturnSuccess&&ownEpoch==2);
 assert(!s->fClockConfirmedValid&&s->fClockEpoch==2&&s->fClockHeldToken==mine);
 assert(logged("clock cache-invalidated epoch=1->2 had=level-3 held=1 detail=explicit"));
 settleDown(s,n);

 /* ---- a completion that lands after the turn is kept, not cached ---- */
 fixtures();resourceMode=2;
 messages.clear();
 n=nub();s=make(n);id=attach(s);
 uint64_t base3=0;cached=false;
 ask(s,id,CLOCK,4,3,kIOReturnSuccess,&base3,&cached);
 tick(s);complete(s);
 /* A change is put in flight: the caller has its token and the array may
  * already carry the write. */
 uint64_t change=0;cached=true;
 ask(s,id,CLOCK,4,1,kIOReturnSuccess,&change,&cached);
 assert(!cached&&change&&s->fBusy&&s->fClockFlightEpoch==s->fClockEpoch);
 tick(s);
 assert(s->fExecuting&&s->fClockFlightEpoch==1);
 /* The era turns under that outstanding command - which is exactly the case
  * the erasure alone cannot cover, because this command is about to write a
  * state the page has just declared it does not know. */
 unsigned flightEpoch=0;
 assert(s->invalidateClockCache("explicit",&flightEpoch)==kIOReturnSuccess&&flightEpoch==2);
 assert(s->fClockEpoch==2&&s->fClockFlightEpoch==1&&s->fBusy);
 /* The command still completes: its write happened and the caller keeps its
  * own answer. What it does not get is the right to answer a repeat. */
 complete(s);
 auto staleStatus=voteStatus(s,id,change);
 assert(staleStatus.state==SweetRPMhComplete&&staleStatus.applied&&staleStatus.generation&&!staleStatus.cached);
 assert(!s->fClockConfirmedValid&&!s->fClockConfirmedToken);
 assert(logged("clock epoch-stale kind=vote address=0x30008 level=1 flight-epoch=1 epoch=2; "
  "own completion kept, not cached"));
 assert(s->fClockHeldLevel==1&&s->fClockHeldToken==change);
 /* Nothing was recorded, so the level it just wrote is a command againAsk rather
  * than a hit - the page cannot answer for a state it refused to record. */
 size_t afterStale=trace.size();
 uint64_t againAsk=0;cached=true;
 ask(s,id,CLOCK,4,1,kIOReturnSuccess,&againAsk,&cached);
 assert(!cached&&againAsk&&againAsk!=change&&s->fBusy);
 tick(s);complete(s);
 assert(!storesSince(afterStale).empty());
 assert(s->fClockConfirmedValid&&s->fClockConfirmedLevel==1&&
        s->fClockConfirmedToken==againAsk);
 settleDown(s,n);

 puts("PASS: C4-02/C4-03 engine; one ACTIVE clock vote in the rail group's word "
      "order, applied only after a fresh completion, the same flight with the off "
      "rung retiring it and clearing the ledger on that one exit, a failed "
      "withdrawal keeping the vote it could not retire, 0 refused as a vote, "
      "duplicate address refused before the first store, no ACK fails uncertain "
      "with no applied bit; no rail ledger moves. C4-05: the same confirmed state "
      "answered again with no store and a named completing command, a pending "
      "command stood down rather than answered, a changed value and a changed "
      "resource still real transactions, a name that does not hold it refused, a "
      "non-clock kind refused before admission, and a command that never "
      "completes dropping the record it can no longer vouch for. C4-06: one "
      "explicit invalidation that stores nothing, admits nothing and erases the "
      "record while leaving the demand standing, the same value re-sent as a real "
      "command whose token and generation are its own rather than named as a "
      "change of level, a record that was never written still costing an era, a "
      "record stamped by another channel answering nothing here, and a completion "
      "that lands after the era turned keeping its own answer without becoming "
      "the state a repeat is served from");
}
'''
with tempfile.TemporaryDirectory(prefix='mh2lm-clock-vote-') as temp:
    cpp = Path(temp)/'test.cpp'; binary = Path(temp)/'test'
    cpp.write_text(prelude+common['DSI_MEMORY_FIXTURE']+common['pool_fixture']+
                   common['header']+source+helpers+tests)
    if os.environ.get('MH2LM_KEEP_CPP'):
        Path('/tmp/mh2lm-clock-vote-kept.cpp').write_text(cpp.read_text())
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    subprocess.run([str(binary)], check=True, env=env, timeout=60)