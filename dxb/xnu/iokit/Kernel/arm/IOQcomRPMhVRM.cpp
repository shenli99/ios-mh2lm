/* C4-07: the VRM client's arithmetic and its rows. One file, one rail.
 *
 * Nothing here reads or writes a register, maps memory, allocates, takes a lock
 * or touches a channel field. The channel decides when these questions are
 * asked; this file only answers them, which is why its rows can name a decision
 * without ever standing in for the channel's own ACK row. */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomRPMhVRM.h"
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

/* One refusal, one row. The detail names which rule said no, so a reader can
 * tell an illegal request from a legal one that the committed ledger will not
 * let through - the two fail for different reasons and must not read alike. */
static void refuseRow(unsigned rail,const char *name,unsigned slot,const char *detail,
    const SweetRailVote &proposal,const SweetRailInfo *limits,IOReturn result)
{
 SWEET_LOG_ERROR("SWEET RPMH VRM: rail=%s slot=%u phase=refuse detail=%s enable=%u min=%u max=%u load=%u limit=%u..%u result=%#x; refused before any command, ledger unchanged\n",
     name ? name : "?",slot,detail,proposal.enabled?1u:0u,proposal.minMV,proposal.maxMV,
     proposal.loadUA,limits?limits->minMV:0u,limits?limits->maxMV:0u,(unsigned)result);
}

IOQcomRPMhVRM::IOQcomRPMhVRM()
 : fRail(0), fLimits(NULL), fAddress(0), fName(NULL), fOwned(false)
{
 for (unsigned i=0;i<kSlots;++i) { fVotes[i]=SweetRailVote{false,0,0,0}; fHeld[i]=false; }
 fAggregate=SweetRailVote{false,0,0,0};
}

void IOQcomRPMhVRM::init(unsigned rail,const SweetRailInfo *limits,uint32_t address,
    const char *name)
{
 fRail=rail; fLimits=limits; fAddress=address; fName=name;
 /* A rail adopted from the command DB starts with no vote of this file's own
  * and no claim about the state it inherited. */
 for (unsigned i=0;i<kSlots;++i) { fVotes[i]=SweetRailVote{false,0,0,0}; fHeld[i]=false; }
 fAggregate=SweetRailVote{false,limits?limits->minMV:0,limits?limits->maxMV:0,0};
 fOwned=false;
}

/* No row, no vote: an unbound client must refuse instead of inventing a range.
 * The channel binds it before it accepts any request. */
static const SweetRailInfo kNoLimits={0,0,1,false,false};

const SweetRailInfo *IOQcomRPMhVRM::limits(void) const
{
 return fLimits ? fLimits : &kNoLimits;
}

/* The channel's own aggregation, applied to this file's ledger: the caller's
 * proposal stands in for its own stored vote, every other slot contributes what
 * it last committed, the enabled votes fold by max-of-mins over min-of-maxes
 * with their loads summed, a vote that would leave the rail with nobody holding
 * it is refused when the rail needs a handoff, and the floor is rounded up to
 * the 8 mV grid the PMIC accepts. Pure, so admission and dispatch can both
 * ask. */
IOReturn IOQcomRPMhVRM::veto(unsigned slot,const SweetRailVote &proposal,
    SweetRailVote *target) const
{
 const SweetRailInfo *info=limits();
 if (!fName || slot>=kSlots || fAddress==0) {
  refuseRow(fRail,fName,slot,"unbound",proposal,fLimits,kIOReturnNotReady);
  return kIOReturnNotReady;
 }
 SweetRailVote next={false,info->minMV,info->maxMV,0};
 if (proposal.enabled && (proposal.minMV>proposal.maxMV ||
     proposal.minMV<info->minMV || proposal.maxMV>info->maxMV)) {
  refuseRow(fRail,fName,slot,"illegal-voltage",proposal,info,kIOReturnBadArgument);
  return kIOReturnBadArgument;
 }
 uint64_t load=0;
 /* The caller's own proposal stands in for its slot: the ledger only records
  * what a flight already retired, so a first vote by a slot is not in it yet.
  * A slot that never voted contributes nothing either way, which is why this
  * fold and the compatibility fold can give the same number. */
 for (unsigned i=0;i<kSlots;++i) if (i==slot || fHeld[i]) {
  const SweetRailVote &vote=i==slot ? proposal : fVotes[i];
  if (!vote.enabled) continue;
  next.enabled=true;
  if (next.minMV<vote.minMV) next.minMV=vote.minMV;
  if (next.maxMV>vote.maxMV) next.maxMV=vote.maxMV;
  load+=vote.loadUA;
 }
 if (next.minMV>next.maxMV || load>0xffffffffULL) {
  refuseRow(fRail,fName,slot,"aggregate-order",proposal,info,kIOReturnBadArgument);
  return kIOReturnBadArgument;
 }
 /* Stopping the display link does not stop UFS/USB. The migrated rail is one
  * of the two that need a handoff, so the refusal is exercised by the rule and
  * never by switching a shared rail off. */
 if (!next.enabled && fOwned && fAggregate.enabled && info->lastDisableRequiresHandoff) {
  refuseRow(fRail,fName,slot,"last-disable-handoff",proposal,info,kIOReturnNotPermitted);
  return kIOReturnNotPermitted;
 }
 next.loadUA=(unsigned)load;
 unsigned rounded=info->minMV+((next.minMV-info->minMV+7)/8)*8;
 if (rounded>next.maxMV) {
  refuseRow(fRail,fName,slot,"floor-unrepresentable",proposal,info,kIOReturnBadArgument);
  return kIOReturnBadArgument;
 }
 next.minMV=rounded;
 if (target) *target=next;
 return kIOReturnSuccess;
}

IOReturn IOQcomRPMhVRM::encode(unsigned slot,uint64_t token,const SweetRailVote &proposal,
    SweetRailVote *target,SweetRPMhStatus *status,uint32_t *address,uint32_t *value,
    unsigned *count)
{
 if (!target || !status || !address || !value || !count) return kIOReturnBadArgument;
 *count=0;
 const SweetRailInfo *info=limits();
 SweetRailVote next={};
 IOReturn result=veto(slot,proposal,&next);
 if (result!=kIOReturnSuccess) return result;
 /* The target leaves with the words: the channel stores what it programmed, and
  * the completion commits exactly that rather than asking again after the fact. */
 *target=next;
 const unsigned mode=next.loadUA>=info->modeThresholdUA ? 7u : 4u;
 *status=SweetRPMhStatus{token,SweetRPMhComplete,fRail,next.minMV,mode,
     kIOReturnSuccess,next.enabled,false};
 /* The aggregate that says nothing new is not written a second time: a rail
  * already told the same floor, the same mode and the same enable has no
  * command to send, and the vote is committed here because no flight will
  * retire. This is the channel's existing shortcut, kept - an inherited rail
  * that software has no vote for is never disabled merely because the ledger
  * is empty. */
 if ((!next.enabled && !fOwned) || (fOwned && next.enabled==fAggregate.enabled &&
     (!next.enabled || (next.minMV==fAggregate.minMV &&
     (next.loadUA>=info->modeThresholdUA)==(fAggregate.loadUA>=info->modeThresholdUA))))) {
  fVotes[slot]=proposal; fHeld[slot]=true; fAggregate=next;
  SWEET_LOG_INFO("SWEET RPMH VRM: rail=%s slot=%u aggregate unchanged enable=%u floor=%u mode=%u count=0; no command, no TCS, vote committed here\n",
      fName,slot,next.enabled?1u:0u,next.minMV,mode);
  return kIOReturnSuccess;
 }
 if (!next.enabled) {
  *count=1;
  address[0]=fAddress+4; value[0]=0;
  SWEET_LOG_INFO("SWEET RPMH VRM: rail=%s slot=%u vote enable=0 load=%u aggregate enable=0 count=1 address=%#x data=0; one command, no group\n",
      fName,slot,proposal.loadUA,address[0]);
  return kIOReturnSuccess;
 }
 /* The approved three-word shape: floor at base+0, mode at base+8, enable at
  * base+4. The order is the write order and is not the numeric order of the
  * offsets, so it is spelled out here rather than derived. */
 *count=3;
 address[0]=fAddress+0; value[0]=next.minMV;
 address[1]=fAddress+8; value[1]=mode;
 address[2]=fAddress+4; value[2]=1;
 SWEET_LOG_INFO("SWEET RPMH VRM: rail=%s slot=%u vote enable=%u min=%u max=%u load=%u aggregate enable=1 floor=%u mode=%u count=3 addresses=%#x,%#x,%#x; one TCS, one trigger, write order\n",
     fName,slot,proposal.enabled?1u:0u,proposal.minMV,proposal.maxMV,proposal.loadUA,
     next.minMV,mode,address[0],address[1],address[2]);
 return kIOReturnSuccess;
}

void IOQcomRPMhVRM::retire(unsigned slot,const SweetRailVote &proposal,
    const SweetRailVote &target,IOReturn result)
{
 if (slot>=kSlots) return;
 /* Only an acknowledged write moves the ledger. A failed or uncertain attempt
  * leaves every slot reading what it read before, because this file cannot say
  * what the array did with it - the channel's own row already says that. */
 if (result!=kIOReturnSuccess) return;
 fVotes[slot]=proposal; fHeld[slot]=true;
 fAggregate=target; fOwned=true;
}

void IOQcomRPMhVRM::forget(unsigned slot)
{
 if (slot>=kSlots) return;
 fVotes[slot]=SweetRailVote{false,limits()->minMV,limits()->maxMV,0};
 fHeld[slot]=false;
}

bool IOQcomRPMhVRM::holds(unsigned slot) const
{
 if (slot>=kSlots) return false;
 return fHeld[slot] && fVotes[slot].enabled;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
