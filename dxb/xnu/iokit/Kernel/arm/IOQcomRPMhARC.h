/* C4-08: the ARC client for the one existing display corner chain.
 *
 * What this is allowed to be, in one place:
 *  - It is the second owner of the corner *semantics*, not a second channel.
 *    The card moves one already-used resource set - the display's CX/MX/MMCX
 *    chain, which the managed path votes every boot - out of the mixed service.
 *    There is only one such chain, so there is no parallel compatibility path
 *    to fall back to and none is invented here.
 *  - It owns the corner arithmetic the channel already applies, unchanged: the
 *    per-consumer vote ledger and its max aggregate, the level map from a
 *    semantic corner to one raw DB selector per supply (MMCX first with its
 *    min-dropout-1 rounding, MX >= that with a 16 floor, CX at its fixed 48
 *    floor), the dependency legend that CX and MX are inherited parents, the
 *    guard-unknown-parents rule, the parent->child raise order, the
 *    child->parent lower order, and the applied ledger with its partial-ACK
 *    mask.
 *  - It owns nothing else. The DB rows, the TCS choice that reserves every rail
 *    the plan names, the command shape (address, data, wait, enable, trigger),
 *    the fresh completion IRQ, the per-stage deadline and the token stay the
 *    channel's; the three rows are handed in at init because a resource fact
 *    this file invented would be a second source of truth for a published
 *    number. It maps no register, sends no IRQ, consumes no token and writes no
 *    hardware itself.
 *  - The four moments are the ones the channel already has: veto() at admission
 *    and again at dispatch (the ledger may have moved while the request
 *    waited), plan() at dispatch (the ordered stages, and the case where the
 *    aggregate is already applied so no command exists), entry() per stage
 *    (what that one command writes), retire() when the array answered that
 *    stage (commit only on ACK), plus forget()/holds() for the detach screen.
 *  - Corner numbers are never millivolts and a selector is never a corner: the
 *    only thing that leaves this file as a value is a raw index into the level
 *    table the DB supplied, which is exactly what the array takes.
 *  - A refusal changes no state, so it costs no token. Nothing here retries,
 *    resets, rolls back or claims a physical state: a stage ACK proves this
 *    side's command was triggered and its own bit was read back, which is what
 *    the channel's ACK row already says and no more.
 */
#ifndef SWEET_RPMH_ARC_H
#define SWEET_RPMH_ARC_H
#include "SweetRPMh.h"

class IOQcomRPMhARC {
public:
 /* Two guard stages plus three target stages is the whole vocabulary. A plan
  * that needs a sixth command is asking for a different chain. */
 enum { kSlots = 8, kSupplies = SweetDisplaySupplyCount, kStages = 5 };
 IOQcomRPMhARC();
 /* Bind to this boot's command DB rows: the three ARC addresses and their raw
  * level tables. Called once, by the channel, after the rows it read are known
  * to be complete. */
 void init(const SweetArcSupply *supplies);
 bool bound(void) const { return fSupplies != NULL; }
 /* Can this chain represent that corner at all? Pure, and asked by the
  * capability report rather than by a request: a corner the level tables
  * cannot reach is not one this service offers. */
 bool supports(SweetDisplayCorner corner) const;
 /* Aggregate this slot's proposal with every other committed vote, then map
  * the result onto one selector per supply. Pure: no ledger write, no token,
  * no row about a decision that was not taken. admission and dispatch both
  * ask, because the ledger can move while a request waits. */
 IOReturn veto(unsigned slot, SweetDisplayCorner proposal,
     SweetDisplayCorner *aggregate, unsigned *selectors) const;
 /* Single-writer CX-only floor vote (e.g. PIL proxy rail for ADSP/CDSP/SLPI):
  * computes max(display CX floor, max consumer CX floor) without ever touching
  * MX or MMCX. */
 IOReturn vetoCxFloor(unsigned slot, unsigned minRawLevel, unsigned *cxSelector) const;
 /* The plan for the request that is about to be written: aggregate, targets,
  * then the ordered stages against the ledger as it stands now. Commits the
  * request when the plan is empty - nothing will retire, so that is where the
  * ledger moves. Returns the number of stages. */
 unsigned plan(unsigned slot, uint64_t token, SweetDisplayCorner proposal,
     SweetDisplayCorner aggregate, const unsigned *selectors);
 /* Plan a CX-only stage without touching MX or MMCX. */
 unsigned planCxFloor(unsigned slot, uint64_t token, unsigned minRawLevel,
     unsigned cxSelector);
 /* What stage i writes. */
 void entry(unsigned stage, uint32_t *address, uint32_t *value) const;
 /* The array acknowledged stage i. Only success moves the ledger. */
 void retire(unsigned stage, IOReturn result);
 bool more(void) const { return fStage < fCount; }
 unsigned stage(void) const { return fStage; }
 unsigned stages(void) const { return fCount; }
 unsigned acknowledged(void) const { return fAcked; }
 /* The request's published view of this file's ledger: the selectors it mapped,
  * what has been confirmed and what this attempt has ACKed so far. */
 void describe(SweetDisplayPowerStatus &status) const;
 /* That consumer is gone; its vote must not outlive it. */
 void forget(unsigned slot);
 /* Does this slot still hold a non-OFF vote? The detach screen has to ask,
  * because the vote no longer lives in the channel's client row. */
 bool holds(unsigned slot) const;
private:
 bool map(SweetDisplayCorner corner, unsigned *selectors, unsigned cxFloor = 0) const;
 bool mapCxLevel(unsigned required, unsigned *selectorOut) const;
 unsigned maxCxFloorExcluding(unsigned skipSlot) const;
 /* The supply legend, named once: CX and MX are the inherited parents of MMCX
  * in the LG SM8150 display graph, and the order is the dependency order. */
 static const char *name(unsigned supply);
 const SweetArcSupply *fSupplies;
 struct Step { unsigned supply, selector; };
 Step fPlan[kStages];
 unsigned fCount, fStage, fAcked;
 unsigned fTargets[kSupplies];
 unsigned fSlot;
 SweetDisplayCorner fProposal;
 unsigned fCxProposal;
 bool fCxOnly;
 SweetDisplayCorner fVotes[kSlots];
 unsigned fCxFloors[kSlots];
 bool fOwned[kSupplies];
 unsigned fApplied[kSupplies];
};
#endif /* SWEET_RPMH_ARC_H */