#!/usr/bin/env python3
"""C4-02 engine side: one ACTIVE clock vote through the shared apps channel.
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
    applied bit, quarantines the array and starts nothing new.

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
static void ask(SweetRPMh*s,uint64_t id,uint32_t address,unsigned count,unsigned level,
                IOReturn expect,uint64_t *token=nullptr){
 static uint64_t sink;uint64_t *out=token?token:&sink;*out=0x5a5a5a5a;
 SweetRPMhClockDesc d;d.address=address;d.count=count;d.slave=3;
 IOReturn rc=s->requestClockVote(id,1,d,level,out);
 if(rc!=expect){fprintf(stderr,"ASK address=%#x count=%u level=%u got=%#x want=%#x token=%#llx busy=%d quar=%d\n",
  address,count,level,(unsigned)rc,(unsigned)expect,(unsigned long long)*out,s->fBusy?1:0,s->fQuarantine?1:0);abort();}}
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
 fakeTicks+=200ull*1000ull*1000ull;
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
 puts("PASS: C4-02 engine; one ACTIVE clock vote in the rail group's word order, "
      "applied only after a fresh completion, 0 refused as withdrawal, duplicate "
      "address refused before the first store, no ACK fails uncertain with no "
      "applied bit; no rail ledger moves");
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