/* C4-09: the BCM client for the one existing CN0 configuration-bandwidth vote.
 *
 * What this is allowed to be, in one place:
 *  - It is the second owner of the CN0 config-bandwidth *semantics*, not a
 *    second channel and not the interconnect framework. The card migrates the
 *    vote the apps side already casts - the traffic-shaping request that names a
 *    bytes/second rate at the CN0 slave - out of the mixed service.
 *  - It owns the aggregation and the encoding the channel already applies,
 *    unchanged: the per-consumer vote ledger and its max fold, the scale from a
 *    bytes/second rate to the 14-bit field the array takes at this resource's
 *    own vote geometry (4 byte bus, one port, the DB row's own per-unit), the
 *    data word that vote is written as, and the decision that a request asking
 *    for what the array is already being told needs no command at all.
 *  - It owns nothing else. The DB row (address, unit, width, vcd, enable mask),
 *    the TCS choice and its conflict screen, the one command's write order, the
 *    fresh completion IRQ, the token and the 100 ms deadline stay the channel's;
 *    the row is handed in at init because a resource fact this file invented
 *    would be a second source of truth for a published number. It maps no
 *    register, sends no IRQ, consumes no token and writes no hardware itself.
 *  - The four moments are the ones the channel already has: veto() at admission
 *    and again at dispatch (the ledger may have moved while the request waited),
 *    encode() at dispatch (the one command, or the answer that there is none),
 *    retire() when the array answered (commit on ACK only, and the no-command
 *    case is committed by the same ACK the channel already produces), plus
 *    withdraw()/forget()/holds() for the withdrawal and the detach screen.
 *  - This is config bandwidth only. It is not the display's data bandwidth: that
 *    vote stays in the display RSC and MDSS NOC paths, and this file never
 *    casts one. It also never folds two resources together - one row, one
 *    address, one aggregate - so there is no rule here that would dedupe equal
 *    values across BCMs or take a maximum of two different resources.
 *  - A refusal changes no state, so it costs no token. Nothing here retries,
 *    resets or rolls back, and nothing here claims a rate the interconnect now
 *    runs at: an ACK proves this side's command was triggered and its own bit
 *    was read back, which is what the channel's ACK row says and no more.
 *  - Slot numbers are the channel's client indices, not identities of their
 *    own: forget() drops a slot when that consumer is detached, so a released
 *    slot cannot keep voting for a consumer that no longer exists.
 */
#ifndef SWEET_RPMH_BCM_H
#define SWEET_RPMH_BCM_H
#include "SweetRPMh.h"

/* What one withdrawal found and what it did about it. The channel prints this,
 * because the row belongs to its queue talking about one of its clients; the
 * decision - and therefore the numbers - belong to the ledger's owner. */
struct SweetBCMWithdrawal {
 uint64_t previous, aggregate, others;
 IOReturn result;
};

class IOQcomRPMhBCM {
public:
 enum { kSlots = 8 };
 IOQcomRPMhBCM();
 /* Bind to the one row this boot migrated: the CN0 entry the command DB
  * answered, and the name every row prints. Called once, by the channel, after
  * that entry is known to be complete; an unbound client refuses instead of
  * encoding against a row it does not have. */
 void init(const SweetBCMInfo *row, const char *name);
 bool bound(void) const { return fRow != NULL && fName != NULL; }
 const char *name(void) const { return fName; }
 /* Aggregate this slot's proposal with every other committed vote and say what
  * the folded value encodes to. Pure: no ledger write, no token, no row about a
  * decision that was not taken. Admission and dispatch both ask, because the
  * ledger can move while a request waits. */
 IOReturn veto(unsigned slot, uint64_t proposal, uint64_t *aggregate,
     unsigned *field) const;
 /* What the one command is: the folded target, the published status, the
  * address it must land on and the data word. count 0 means the array is
  * already being told this value and no command exists; the ledger is not
  * touched here either way, because a channel request always retires - the
  * channel's own ACK path commits both cases through retire(). */
 IOReturn encode(unsigned slot, uint64_t token, uint64_t proposal,
     uint64_t *target, SweetRegisterBandwidthStatus *status, uint32_t *address,
     uint32_t *value, unsigned *count);
 /* The flight retired. Commit the ledger only if the array acknowledged it. */
 void retire(unsigned slot, uint64_t token, uint64_t proposal, uint64_t target,
     IOReturn result);
 /* Drop this slot's vote, but only while that moves no hardware: a vote that is
  * what holds the array at the value it is being told cannot be removed by an
  * edit, it would have to be lowered with a vote. The answer carries the
  * ledger's numbers, so the channel's row can report them without keeping a
  * second copy of the fold. */
 IOReturn withdraw(unsigned slot, SweetBCMWithdrawal *out);
 /* That consumer is gone; its vote must not outlive it. */
 void forget(unsigned slot);
 /* Does this slot still hold a non-zero vote? The detach screen has to ask,
  * because the vote no longer lives in the channel's client row. */
 bool holds(unsigned slot) const;
 /* What the array is being told, and whether it has ever been told anything: a
  * ledger that was never committed is the zero row, which is exactly what the
  * channel's `owned` flag used to say next to its aggregate. */
 uint64_t aggregate(void) const { return fOwned ? fAggregate : 0; }
 bool owned(void) const { return fOwned; }
 uint64_t vote(unsigned slot) const { return slot<kSlots ? fVotes[slot] : 0; }
 /* Can this row carry that rate at all? The same question veto() asks, without
  * a request around it, so a caller that is only choosing a number to ask for
  * does not have to send one to find out. */
 bool representable(uint64_t bytes) const;
private:
 /* The channel's max fold, over this file's ledger, with the caller's proposal
  * standing in for its own slot: the ledger only records what a flight already
  * retired, so a first vote by a slot is not in it yet. */
 uint64_t fold(unsigned slot, uint64_t proposal) const;
 bool fieldFor(uint64_t bytes, unsigned *field) const;
 /* This resource's own vote geometry, the numbers this path has always written:
  * four bytes per lane and one port. They are not derived from the row, because
  * the row's width is a property of the field, not of the request. */
 static const unsigned kBusWidth=4, kPorts=1;
 const SweetBCMInfo *fRow;
 const char *fName;
 uint64_t fVotes[kSlots];
 bool fHeld[kSlots];
 uint64_t fAggregate;
 bool fOwned;
};
#endif /* SWEET_RPMH_BCM_H */