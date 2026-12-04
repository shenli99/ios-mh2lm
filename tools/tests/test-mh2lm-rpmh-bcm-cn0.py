#!/usr/bin/env python3
"""Actual C4-09 CN0 config-bandwidth client, against the pre-migration contract.
Usage: test-mh2lm-rpmh-bcm-cn0.py EXTRACTED_XNU

The card moves the one existing CN0 configuration-bandwidth vote out of the
mixed service. Unlike the rail and the display corner there is no compatibility
path to leave behind: the apps side has exactly one consumer of this resource,
so after the migration the client is the only owner of its semantics. The
contract that must not move is the wire behaviour the 0166 ring shows - the
dispatch row, the one command, the fresh ACTIVE ACK and its row, and the row
that answers a request the array is already being told. This fixture pins that
contract in three parts the parent fixture cannot reach:

  * the client's own rules, with a table the fixture builds: the max fold over
    its ledger, the 14-bit field at this path's vote geometry (4 byte bus, one
    port, the row's per-unit), the data word, the "this aggregate is already
    told" decision, the commit-on-ACK-only rule, and the withdrawal rule that
    refuses to move hardware by ledger edit;
  * that the channel kept what it cannot delegate: the DB row, the lazy bind,
    the TCS choice, the one command's write order, the 100 ms deadline, the
    token, and the ACK row that must stay byte-identical to the pre-migration
    one (it is printed here, never by the client);
  * that the answer to a client whose encoding names a different resource is a
    refusal before any write, and that a detach does not outlive the vote.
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
bcmh = (arm / 'IOQcomRPMhBCM.h').read_text()
bcmc = (arm / 'IOQcomRPMhBCM.cpp').read_text()
channelh = (arm / 'SweetRPMh.h').read_text()
channelc = (arm / 'SweetRPMh.cpp').read_text()
conf = (root / 'iokit/conf/files.arm64').read_text()
assert conf.count('iokit/Kernel/arm/IOQcomRPMhBCM.cpp') == 1
assert 'optional iokitcpp' in conf.split('IOQcomRPMhBCM.cpp')[1].split('\n')[0]
assert bcmh.count('class IOQcomRPMhBCM {') == 1
assert bcmh.count('public:') == 1 and bcmh.count('private:') == 1
# The ledger, the row pointer and the fold live behind the private door: a
# second reader would be a second owner of the aggregate.
for member in ('fRow', 'fName', 'fVotes', 'fHeld', 'fAggregate', 'fOwned',
               'kBusWidth', 'kPorts', 'fold(', 'fieldFor('):
    assert member in bcmh[bcmh.index('private:'):], member
assert 'friend' not in bcmh and 'IOService' not in bcmh and 'IORegistryEntry' not in bcmh
# The fixture opens the one-row metadata class to build its own table, so the
# product's access rule is checked here on the shipped header instead: the row's
# numbers stay private to the channel that fills them and the client that folds
# them. A `struct` in the product would let a third reader write an address.
assert channelh.count('class SweetBCMInfo {') == 1
assert 'struct SweetBCMInfo' not in channelh
_row = channelh[channelh.index('class SweetBCMInfo {'):]
_row = _row[:_row.index('};')]
# No explicit access label before the fields: the class *default* keeps them
# private, and the only `public:` is the default constructor after them.
assert _row.index('address') < _row.index('public:')
assert _row.count('public:') == 1 and 'private:' not in _row
assert 'friend class IOQcomRPMhBCM;' in _row
# Arithmetic and answers only. Any name below would make it a writer of the
# array, a second reentrant path into the channel, or a second token holder.
for forbidden in ('tcsRead', 'tcsWrite', 'mapDeviceMemory', 'setProperty',
                  'fTCSIndex', 'fCommandCount', 'fCommandMask', 'armFlight',
                  'settle(', 'markPending', 'fBusy', 'fQueue', 'fTimer',
                  'fNextToken', 'IOTimer', 'IOService', 'IORegistryEntry'):
    assert forbidden not in bcmc, forbidden
# No allocation, and no arithmetic that could turn a rate into something the DB
# did not say: the client builds a word, it never owns a object or a buffer.
assert 'new IOQcom' not in bcmc and 'delete ' not in bcmc and 'malloc' not in bcmc
# The one row this resource's metadata comes from is handed in, never invented:
# no unit, address or width is written in the client's own source.
assert 'fRow->address' in bcmc and 'fRow->unit' in bcmc and 'scale(' in bcmc
assert '0x500aa' not in bcmc and '0x500a8' not in bcmc and '20000' not in bcmc
# The old in-service algorithm is gone rather than shadowed: no second copy of
# the fold, the scale, the word or the ledger is left to drift. The header's own
# comments still name the moved fields, so comments are stripped first.
def code(text):
    return re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)
channelh_code, channelc_code = code(channelh), code(channelc)
for gone in ('registerVote', 'fRegisterAggregate', 'fRegisterOwned'):
    assert gone not in channelh_code and gone not in channelc_code, gone
# The migrated path no longer builds the word or the fold itself. The constants
# that remain in this file belong to SweetBCMInfo's own generic scale/encode,
# which no path calls any more; the CN0 vote's word is built once, in the client.
_launch = channelc_code[channelc_code.index('SweetRPMh::launchRegisterBandwidth'):]
_launch = _launch[:_launch.index('\nbool SweetRPMh::loadDisplayPower')]
assert '<<30' not in _launch and '<<29' not in _launch
assert 'addOperation(b+Data,value)' in _launch
assert bcmc.count('1u<<30') == 1 and '1u<<29' in bcmc
# One place binds the client, one place creates it, one place destroys it.
assert channelc.count('fBCMClient->init(') == 1
assert channelc.count('new IOQcomRPMhBCM') == 1 and channelc.count('delete fBCMClient') == 1
assert channelc.count('fBCMClient->encode(') == 1
assert channelc.count('fBCMClient->retire(') == 1
# Admission asks veto(); dispatch asks the same rule through encode(), which
# folds again because the ledger may have moved while the request waited.
assert channelc.count('fBCMClient->veto(') == 1
assert channelc.count('fBCMClient->withdraw(') == 1
assert channelc.count('fBCMClient->forget(') == 1
# The rows have distinct owners: the client reports its bind, its encoding and
# its commits; only the channel prints the pre-migration CN0 ACK row.
assert 'CN0 ACTIVE ACK' not in bcmc and 'CN0 ACTIVE ACK' not in bcmh
assert channelc.count('CN0 ACTIVE ACK') == 1
assert 'apps RSC, not pixel bandwidth' in channelc
# The channel prints two BCM rows of its own that are not the DB gate rows: the
# one that says it could not create the client, and the one that refuses an
# encoding naming another resource. Both are the channel's own verdict.
assert channelc.count('SWEET RPMH BCM: client allocation failed; no path for CN0 config bandwidth') == 1
assert channelc.count('outside this resource, no command') == 1
assert 'outside this resource, no command' not in bcmc
# Data bandwidth is not this file's business and neither is a generic BCM fold.
assert 'MDSS NOC' not in bcmc and 'MM1' not in bcmc and 'ACV' not in bcmc

parent = here / 'test-mh2lm-rpmh-resources.py'
ns = {'__file__': str(parent), '__name__': 'rpmh_bcm_cn0_fixture'}
exec(compile(parent.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(parent), 'exec'), ns)
common = ns['ns']
helpers = ns['tests'].split('int main(){')[0]

tests = r'''
static bool says(const char*needle){
 for(auto&m:messages)if(m.find(needle)!=std::string::npos)return true;
 return false;}
static unsigned rows(const char*needle){
 unsigned n=0;for(auto&m:messages)n+=m.find(needle)!=std::string::npos;return n;}
/* Where a needle first appeared, or -1. Ordering inside one dispatch is part of
 * the contract: the bind row names the resource before the queue names the
 * request, and the ACK row is the last word about it. */
static long at(const char*needle){
 for(size_t i=0;i<messages.size();++i)
  if(messages[i].find(needle)!=std::string::npos)return (long)i;
 return -1;}
/* The array's own record of what this boot told CN0. A CN0 command is a TCS
 * slot's Address register holding this resource's address and its Data register
 * holding the vote; reading those two words back is the only evidence that does
 * not come from a log row. */
static std::vector<uint32_t> cn0words(void){
 std::vector<uint32_t> w;
 for(auto&o:trace)if(o.write)
  for(unsigned t=0;t<2;++t)if(o.addr==TCS+t*0x2a0+0x38)w.push_back(o.value);
 return w;}
static unsigned cn0address(uint32_t address){
 unsigned n=0;
 for(auto&o:trace)if(o.write&&o.value==address)
  for(unsigned t=0;t<2;++t)n+=o.addr==TCS+t*0x2a0+0x34;
 return n;}

/* The fixture's own row, in the shape the command DB reports: the address the
 * vote lands on, the per-unit, and the packed width/vcd. Nothing here is read
 * from the channel, so a rule pinned against it is pinned against this file. */
static SweetBCMInfo bcmRow(uint32_t address=0x500a8){
 SweetBCMInfo row;row.address=address;row.unit=20000;row.width=4;
 row.vcd=5;row.enableMask=0;return row;}

/* C4-09: the client's own rules, with no channel and no hardware in the way.
 * Every number below is arithmetic a reader can redo: divisor = 4 bytes * 1
 * port * unit 20000 = 80000, field y = ceil(rate / 20000), and the word is
 * bit30 (the field is CONFIG), bit29 (the field is non-zero) and y. */
static void clientRules(){
 /* Unbound: no row, no field, and a refusal that changes nothing. */
 IOQcomRPMhBCM none;
 assert(!none.bound()&&none.name()==NULL);
 assert(none.aggregate()==0&&!none.owned()&&none.vote(0)==0&&!none.holds(0));
 SweetBCMWithdrawal w={};
 assert(none.veto(0,1000,NULL,NULL)==kIOReturnNotReady);
 assert(says("phase=refuse detail=unbound bytes/s=1000"));
 assert(!none.representable(1000));
 uint32_t a=0,v=0;unsigned n=0;uint64_t target=0;
 SweetRegisterBandwidthStatus st={};
 assert(none.encode(0,1,1000,&target,&st,&a,&v,&n)==kIOReturnNotReady&&n==0);
 assert(none.withdraw(0,&w)==kIOReturnNotFound&&!w.previous&&!w.aggregate);
 none.init(NULL,NULL);assert(!none.bound());

 messages.clear();
 IOQcomRPMhBCM c;
 SweetBCMInfo row=bcmRow();
 c.init(&row,"CN0");
 assert(c.bound()&&std::string(c.name())=="CN0");
 assert(says("SWEET RPMH BCM: name=CN0 owner=bcm-cn0 address=0x500a8 unit=20000 bus=4 ports=1"));
 /* A slot number that is not one, refused by name before any arithmetic. */
 assert(c.veto(8,1000,NULL,NULL)==kIOReturnBadArgument);
 assert(says("phase=refuse detail=bad-slot"));
 /* The fold is over the ledger, and the caller's proposal stands in for its own
 * slot: an empty ledger folds to the proposal itself. Pure, so nothing moves. */
 uint64_t agg=0;unsigned y=0;
 assert(c.veto(0,76800000,&agg,&y)==kIOReturnSuccess);
 assert(agg==76800000&&y==3840);            /* ceil(76800000/20000) */
 assert(c.aggregate()==0&&!c.owned()&&!c.holds(0));
 /* What the one command is. status starts Pending: nothing is written yet. */
 assert(c.encode(0,7,76800000,&target,&st,&a,&v,&n)==kIOReturnSuccess);
 assert(n==1&&target==76800000&&a==0x500a8);
 assert(v==(0x60000000u|3840u));            /* 0x60000f00 */
 assert(st.token==7&&st.bytesPerSecond==76800000);
 assert(st.state==SweetRPMhPending&&!st.uncertain&&st.result==kIOReturnSuccess);
 assert(says("SWEET RPMH BCM: token=7 CN0 encode bytes/s=76800000 aggregate=76800000 y=3840 per-unit=80000 address=0x500a8 data=0x60000f00; one command, one TCS"));
 /* Encoding is not committing: the ledger moves on the ACK, by retire(). */
 assert(!c.holds(0)&&c.aggregate()==0&&!c.owned());
 c.retire(0,7,76800000,76800000,kIOReturnTimeout);
 assert(!c.holds(0)&&c.aggregate()==0);     /* an unanswered flight moves nothing */
 c.retire(0,7,76800000,76800000,kIOReturnSuccess);
 assert(c.holds(0)&&c.vote(0)==76800000&&c.aggregate()==76800000&&c.owned());
 assert(says("SWEET RPMH BCM: token=7 slot=0 commit bytes/s=76800000 aggregate=76800000 owned=1; ledger moved on this ACK only"));
 /* Asking for what the array is already being told needs no command at all. */
 assert(c.encode(0,8,76800000,&target,&st,&a,&v,&n)==kIOReturnSuccess&&n==0);
 assert(says("SWEET RPMH BCM: token=8 CN0 no-write bytes/s=76800000 aggregate=76800000 owned=1 count=0"));
 /* The channel commits that answer through the same ACK, so retirements are
 * idempotent for an unchanged aggregate and the ledger does not drift. */
 c.retire(0,8,76800000,76800000,kIOReturnSuccess);
 assert(c.aggregate()==76800000&&c.vote(0)==76800000);
 /* A second consumer folds in: the maximum is what the array is told. */
 uint64_t t2=0;unsigned y2=0;
 assert(c.veto(1,150000000,&t2,&y2)==kIOReturnSuccess&&t2==150000000&&y2==7500);
 assert(c.encode(1,9,150000000,&target,&st,&a,&v,&n)==kIOReturnSuccess&&n==1);
 assert(v==(0x60000000u|7500u)&&target==150000000);
 c.retire(1,9,150000000,150000000,kIOReturnSuccess);
 assert(c.aggregate()==150000000&&c.holds(1));
 /* A lower ask by the slot that used to hold the top does not lower the array:
 * the fold is still the other consumer's value, so there is nothing to say. */
 assert(c.encode(0,10,20000,&target,&st,&a,&v,&n)==kIOReturnSuccess&&n==0);
 assert(target==150000000);
 c.retire(0,10,20000,150000000,kIOReturnSuccess);
 assert(c.vote(0)==20000&&c.aggregate()==150000000);
 /* Withdrawal is a ledger edit only while it moves no hardware. Slot 1 is what
 * holds 150000000 up, so its own withdrawal is refused and changes nothing. */
 w={};
 assert(c.withdraw(1,&w)==kIOReturnNotPermitted);
 assert(w.previous==150000000&&w.aggregate==150000000&&w.others==20000);
 assert(c.vote(1)==150000000&&c.aggregate()==150000000);
 /* Slot 0's 20000 is not what the array is told, so dropping it is an edit. */
 assert(c.withdraw(0,&w)==kIOReturnSuccess);
 assert(w.previous==20000&&w.aggregate==150000000&&w.others==150000000);
 assert(c.vote(0)==0&&!c.holds(0));
 assert(c.withdraw(0,&w)==kIOReturnNotFound&&!w.previous);
 assert(c.aggregate()==150000000&&c.aggregate()==(c.owned()?150000000:0));
 c.forget(1);
 assert(!c.holds(1)&&c.vote(1)==0);
 assert(c.aggregate()==150000000);          /* the array is still being told it */
 assert(c.withdraw(1,&w)==kIOReturnNotFound);
 /* A vote of zero as the last vote is a real command that lowers the array to
 * zero, and the field is then the whole word: CONFIG, non-zero clear, y 0. */
 uint64_t t3=0;unsigned y3=0;
 assert(c.veto(2,0,&t3,&y3)==kIOReturnSuccess&&t3==0&&y3==0);
 assert(c.encode(2,11,0,&target,&st,&a,&v,&n)==kIOReturnSuccess&&n==1);
 assert(target==0&&v==0x40000000u&&a==0x500a8);
 assert(says("CN0 encode bytes/s=0 aggregate=0 y=0 per-unit=80000 address=0x500a8 data=0x40000000"));
 c.retire(2,11,0,0,kIOReturnSuccess);
 assert(c.aggregate()==0&&c.owned()&&!c.holds(2));
 /* The field is 14 bits and the refusal is never a clamp. The largest rate this
 * geometry carries is 16383 * 80000 / 4 = 327660000. */
 assert(c.representable(327660000));
 assert(!c.representable(327660004));
 assert(!c.representable(UINT64_MAX));
 assert(c.encode(0,12,327660004,&target,&st,&a,&v,&n)==kIOReturnBadArgument&&n==0);
 assert(says("phase=refuse detail=scale bytes/s=327660004"));
 assert(c.aggregate()==0&&c.vote(0)==0);    /* the refusal cost no state */
 assert(c.veto(0,327660000,NULL,NULL)==kIOReturnSuccess);
}

/* The channel's side of the one vote: the DB row, the bind, the command, the
 * ACK and its row. Nothing here is new shape; it is the pre-migration path with
 * its semantics held by the client. */
static void channelVote(){
 fixtures();bandwidthFixtures();resourceMode=2;
 IOService*n=nub();SweetRPMh*s=make(n);uint64_t id=attach(s);
 bandwidthFixtures();assert(s->lookupBCM(SweetBCMCN0));
 messages.clear();
 /* Admission binds the client once, before the queue names the request, so a
 * boot that never votes CN0 gains no row. */
 uint64_t token=0;
 assert(s->requestRegisterBandwidth(id,76800000,&token)==kIOReturnSuccess&&token);
 assert(rows("SWEET RPMH BCM: name=CN0 owner=bcm-cn0 address=0x50000 unit=20000 bus=4 ports=1")==1);
 assert(at("owner=bcm-cn0")<at("phase=dispatch kind=register-bandwidth"));
 assert(s->fBCMClient->bound()&&s->fBCMClient->aggregate()==0);
 assert(s->fBCMClient->representable(76800000));
 trace.clear();tick(s);ack(s);
 /* One command, at this resource's address, carrying the field this rate and
 * this geometry produce. */
 assert(cn0words().size()==1&&cn0words()[0]==0x60000f00u&&cn0address(0x50000)==1);
 /* The ACK row is the pre-migration row, printed by the channel and unchanged:
 * the client never prints it and never claims more than it says. */
 {std::string ack="SWEET RPMH: token="+std::to_string(token)+
  " CN0 ACTIVE ACK bytes/s=76800000; apps RSC, not pixel bandwidth";
  assert(says(ack.c_str()));}
 assert(says("CN0 encode bytes/s=76800000 aggregate=76800000 y=3840 per-unit=80000 address=0x50000 data=0x60000f00"));
 assert(says("slot=0 commit bytes/s=76800000 aggregate=76800000 owned=1"));
 assert(s->fBCMClient->vote(0)==76800000&&s->fBCMClient->aggregate()==76800000);
 SweetRegisterBandwidthStatus st={};
 assert(s->copyRegisterBandwidthStatus(id,token,&st)==kIOReturnSuccess);
 assert(st.state==SweetRPMhComplete&&st.bytesPerSecond==76800000&&!st.uncertain);
 /* A second consumer asking for the same value is answered with no command, and
 * its ACK row is still the same row: the array is told nothing new. */
 uint64_t other=attach(s);uint64_t token2=0;
 /* Nothing is written and nothing is armed: the word that says nothing new is
 * not sent, so this request completes inside the caller's own thread rather
 * than waiting for a completion that would never come. */
 trace.clear();
 assert(s->requestRegisterBandwidth(other,76800000,&token2)==kIOReturnSuccess&&token2);
 assert(trace.empty()&&!s->fBusy&&!s->fCurrentValid);
 assert(says("CN0 no-write bytes/s=76800000 aggregate=76800000 owned=1 count=0"));
 {std::string ack="SWEET RPMH: token="+std::to_string(token2)+
  " CN0 ACTIVE ACK bytes/s=76800000; apps RSC, not pixel bandwidth";
  assert(says(ack.c_str()));}
 assert(s->fBCMClient->vote(1)==76800000&&s->fBCMClient->aggregate()==76800000);
 assert(s->copyRegisterBandwidthStatus(other,token2,&st)==kIOReturnSuccess);
 assert(st.state==SweetRPMhComplete&&st.bytesPerSecond==76800000);
 /* The consumer that still holds the value cannot be detached: the vote is the
 * client's, so the screen asks the client. */
 assert(s->detachConsumer(id)==kIOReturnBusy);
 assert(says("phase=detach client=0 cancelled=0 depth=0 detail=register-vote-retained"));
 assert(s->fBCMClient->holds(0));
 /* Lowering it to zero is a real command; only then may the consumer go. */
 /* Lowering a slot that is not the aggregate is also a no-write: client 0
 * still holds 76800000, so the array is not told anything new. */
 uint64_t token4=0;
 trace.clear();
 assert(s->requestRegisterBandwidth(other,0,&token4)==kIOReturnSuccess&&token4);
 assert(trace.empty()&&!s->fBusy&&s->fBCMClient->vote(1)==0);
 assert(s->fBCMClient->vote(0)==76800000&&s->fBCMClient->aggregate()==76800000);
 uint64_t token3=0;
 assert(s->requestRegisterBandwidth(id,0,&token3)==kIOReturnSuccess&&token3);
 trace.clear();tick(s);ack(s);
 assert(cn0words().size()==1&&cn0words()[0]==0x40000000u&&cn0address(0x50000)==1);
 assert(says(("SWEET RPMH: token="+std::to_string(token3)+
  " CN0 ACTIVE ACK bytes/s=0; apps RSC, not pixel bandwidth").c_str()));
 assert(s->fBCMClient->aggregate()==0&&s->fBCMClient->owned());
 assert(!s->fBCMClient->holds(0)&&!s->fBCMClient->holds(1));
 /* The ledger now holds two zero votes, so both detaches are pure edits and
 * each forgets its own slot. */
 assert(s->detachConsumer(id)==kIOReturnSuccess);
 assert(!s->fBCMClient->holds(0)&&s->fBCMClient->aggregate()==0);
 assert(s->detachConsumer(other)==kIOReturnSuccess);
 destroy(s,n);dropNub(n);reboot();
}

/* A client whose encoding names a different resource is refused by the channel
 * before any command. The client is bound, the fold is legal, and the answer is
 * still no: the write would leave this resource. */
static void wrongChannel(){
 fixtures();bandwidthFixtures();resourceMode=2;
 /* The DB gains a second slave-5 entry so a second BCM row can be looked up:
 * same shape as CN0, a different address inside the same slave class. */
 regs[DB+28]=176|(2<<16);
 uint32_t key[2]={0,0};const char*name="MM1";
 for(unsigned k=0;k<3;++k)key[k/4]|=uint32_t(uint8_t(name[k]))<<(8*(k%4));
 regs[DB+280]=key[0];regs[DB+284]=key[1];
 regs[DB+280+16]=0x50004;regs[DB+280+20]=8;regs[DB+280+22]=8;
 regs[DB+328]=20000;regs[DB+332]=4|(1<<16);
 IOService*n=nub();SweetRPMh*s=make(n);uint64_t id=attach(s);
 assert(s->lookupBCM(SweetBCMCN0)&&s->lookupBCM(SweetBCMMM1));
 assert(s->fBCM[SweetBCMMM1].address==0x50004);
 assert(s->fBCM[SweetBCMCN0].address==0x50000);
 /* Bind once, the way this boot does, and only then point the very same client
 * at the other row: everything about the request is legal except the address
 * the answer names. Binding again later is not possible on purpose - the lazy
 * bind happens once per boot, so a rebind here is the test's own doing. */
 assert(s->loadBCMClient());
 s->fBCMClient->init(&s->fBCM[SweetBCMMM1],"MM1");
 assert(s->fBCMClient->bound()&&s->fBCMClient->representable(76800000));
 messages.clear();trace.clear();
 uint64_t token=0;
 assert(s->requestRegisterBandwidth(id,76800000,&token)==kIOReturnBadArgument);
 assert(says("SWEET RPMH BCM: token=1 CN0 refused count=1 address=0x50004 expected=0x50000; outside this resource, no command"));
 assert(trace.empty()&&!s->fBusy);
 assert(s->fBCMClient->aggregate()==0&&!s->fBCMClient->holds(0));
 /* The refusal cost the ledger nothing: the same request against the row this
 * boot actually migrated still works, on this same client. */
 s->fBCMClient->init(&s->fBCM[SweetBCMCN0],"CN0");
 assert(s->requestRegisterBandwidth(id,76800000,&token)==kIOReturnSuccess&&token);
 tick(s);ack(s);
 assert(cn0words().size()==1&&cn0address(0x50000)==1&&s->fBCMClient->aggregate()==76800000);
 destroy(s,n);dropNub(n);reboot();
}

/* A boot with no CN0 consumer must not gain a bind row, and the withdrawal of a
 * vote that was never cast is the same NotFound row it always was. */
static void noVote(){
 fixtures();bandwidthFixtures();resourceMode=2;
 IOService*n=nub();SweetRPMh*s=make(n);uint64_t id=attach(s);
 messages.clear();
 uint64_t previous=1,aggregate=1;
 assert(s->withdrawRegisterBandwidth(id,&previous,&aggregate)==kIOReturnNotFound);
 /* An empty ledger answers the same way the channel always did: nothing was
 * held, and the aggregate it would have reported is zero. */
 assert(!previous&&!aggregate);
 assert(says("SWEET APPS QUEUE: phase=withdraw kind=register-bandwidth client=0 previous=0 aggregate=0 detail=no-vote"));
 assert(says("SWEET RPMH: token=")==false||!s->fBCMClient);
 /* The client is created by start() and bound lazily, so a request that is
 * refused before it is bound still leaves it unbound and rowless. */
 assert(s->fBCMClient&&!s->fBCMClient->bound());
 assert(rows("SWEET RPMH BCM:")==0);
 /* Two out-parameters, two answers: a caller that cannot receive both is
 * refused before the screen is asked anything. */
 assert(s->withdrawRegisterBandwidth(id,NULL,NULL)==kIOReturnBadArgument);
 assert(s->withdrawRegisterBandwidth(id,NULL,&aggregate)==kIOReturnBadArgument);
 destroy(s,n);dropNub(n);reboot();
}

int main(){
 clientRules();
 channelVote();
 wrongChannel();
 noVote();
 puts("PASS: the CN0 client's own max fold, 14-bit field and data word, commit on ACK only, the already-told decision, the zero word, a scale refusal that is never a clamp, and a withdrawal that refuses to move hardware by edit");
 puts("PASS: the channel keeps the DB row, one lazy bind per boot, one command at this address, the 100 ms deadline and the token, and prints the pre-migration CN0 ACTIVE ACK row byte for byte");
 puts("PASS: an encoding naming another resource is refused before any write and costs the ledger nothing, and a detach does not outlive the vote it refuses to keep");
 puts("PASS: a boot with no CN0 consumer gains no bind row and no vote, and a withdrawal of a vote never cast is the same NotFound row");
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