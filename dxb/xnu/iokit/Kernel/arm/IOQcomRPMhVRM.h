/* C4-07: the VRM client for ONE existing rail.
 *
 * What this is allowed to be, in one place:
 *  - It is the second owner of a single supply resource, not a second channel.
 *    The card migrates exactly one rail; the other three keep the channel's own
 *    compatibility semantics. The rail it owns is named once, at init, and it
 *    refuses to speak about any other.
 *  - It owns the aggregation and the encoding of that rail's vote: the per
 *    consumer ledger, the same arithmetic the channel already applies (limits,
 *    max-of-mins, min-of-maxes, load sum, last-disable handoff veto, 8 mV
 *    floor), the decision that an unchanged aggregate needs no command, and the
 *    words a vote is written as - floor, mode, enable in that order for one
 *    rail, or a single zero when the rail is released.
 *  - It owns nothing else. The limits, the name and the command address stay
 *    the channel's, and are handed in at init: a resource fact this file
 *    invented would be a second source of truth for a published number. It
 *    maps no register, takes no TCS slot, sends no IRQ and consumes no token.
 *    It answers three questions and writes no hardware itself.
 *  - The three questions are the three points the channel already has: veto()
 *    at admission and again at dispatch (the ledger may have moved while the
 *    request waited), encode() at dispatch (what to write, and whether writing
 *    anything is needed at all), and retire() when the array answered (commit
 *    the ledger on ACK, leave it untouched on failure - an attempt that did not
 *    complete changed nothing this file can name).
 *  - A refusal here changes no state, so it costs no token. Nothing in this
 *    file retries, resets, records an execution or claims a physical rail
 *    state: a completion proves this side's command was triggered and its own
 *    bit was read back, which is exactly what the channel's ACK row says and
 *    no more.
 *  - Slot numbers are the channel's client indices, not identities of their
 *    own: forget() drops a slot when that consumer is detached, so a released
 *    slot cannot keep voting for a consumer that no longer exists.
 */
#ifndef SWEET_RPMH_VRM_H
#define SWEET_RPMH_VRM_H
#include "SweetRPMh.h"

class IOQcomRPMhVRM {
public:
 /* Three words is the whole vocabulary: floor, mode and enable for one rail.
  * A client that wants a fourth command is asking for a different resource. */
 enum { kSlots = 8, kWords = 3 };
 IOQcomRPMhVRM();
 /* Bind to the one rail this boot migrated. The three facts come from the
  * channel because they are the channel's: the reviewed limit row, the command
  * address the command DB answered, and the name every row prints. */
 void init(unsigned rail, const SweetRailInfo *limits, uint32_t address,
     const char *name);
 bool bound(void) const { return fName != NULL; }
 unsigned rail(void) const { return fRail; }
 /* Every refusal that depends only on this request and this file's ledger.
  * Pure: no state, no row, no token. Called before one exists and again at
  * dispatch. */
 IOReturn veto(unsigned slot, const SweetRailVote &proposal,
     SweetRailVote *target) const;
 /* What the channel has to write, in write order, and the status the ACK row
  * will name. count 0 means the aggregate this vote produces is the aggregate
  * already applied and no command exists; the ledger is committed here because
  * nothing will retire. count 1 is a release, count 3 is a full vote. */
 IOReturn encode(unsigned slot, uint64_t token, const SweetRailVote &proposal,
     SweetRailVote *target, SweetRPMhStatus *status, uint32_t *address,
     uint32_t *value, unsigned *count);
 /* The flight retired. Commit the ledger only if the array acknowledged it. */
 void retire(unsigned slot, const SweetRailVote &proposal,
     const SweetRailVote &target, IOReturn result);
 /* That consumer is gone; its vote must not outlive it. */
 void forget(unsigned slot);
 /* Does this slot still hold an enabled vote? The channel's detach screen has
  * to ask, because the vote no longer lives in the channel's own client row. */
 bool holds(unsigned slot) const;
private:
 /* The channel's reviewed facts for the one rail, or a zero row if this file
  * was never bound: nothing can be voted for before the rail has an address. */
 const SweetRailInfo *limits(void) const;
 unsigned fRail;
 const SweetRailInfo *fLimits;
 uint32_t fAddress;
 const char *fName;
 SweetRailVote fVotes[kSlots];
 bool fHeld[kSlots];
 bool fOwned;
 SweetRailVote fAggregate;
};
#endif /* SWEET_RPMH_VRM_H */
