/* C4-08: the display corner client's arithmetic and its rows.
 *
 * Nothing here reads or writes a register, maps memory, allocates, takes a lock
 * or touches a channel field. The channel decides when these questions are
 * asked; this file only answers them, which is why its rows can name a decision
 * without ever standing in for the channel's own ACK row.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomRPMhARC.h"
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

/* The corner -> minimum raw level table the display graph published. It is the
 * one place a semantic corner turns into a number, and the numbers are DB
 * levels, not millivolts: Off never asks the array for anything. */
static const unsigned displayMinimums[]={0,64,128,256,384};

/* One refusal, one row. The detail names which rule said no, so a reader can
 * tell an illegal corner from a legal one this boot's level tables cannot
 * represent - the two fail for different reasons and must not read alike. */
static void refuseRow(unsigned slot,const char *detail,SweetDisplayCorner proposal,
    IOReturn result)
{
 SWEET_LOG_ERROR("SWEET RPMH ARC: slot=%u phase=refuse detail=%s corner=%u result=%#x; refused before any command, ledger unchanged\n",
     slot,detail,(unsigned)proposal,(unsigned)result);
}

IOQcomRPMhARC::IOQcomRPMhARC()
 : fSupplies(NULL), fCount(0), fStage(0), fAcked(0), fSlot(0),
   fProposal(SweetDisplayOff), fCxProposal(0), fCxOnly(false)
{
 for (unsigned r=0;r<kSupplies;++r) { fTargets[r]=0; fOwned[r]=false; fApplied[r]=0; }
 for (unsigned i=0;i<kSlots;++i) { fVotes[i]=SweetDisplayOff; fCxFloors[i]=0; }
 for (unsigned s=0;s<kStages;++s) fPlan[s]={0,0};
}

void IOQcomRPMhARC::init(const SweetArcSupply *supplies)
{
 fSupplies=supplies;
 /* A chain adopted from the command DB starts with no vote of this file's own
  * and no claim about the levels it inherited. */
 for (unsigned r=0;r<kSupplies;++r) { fOwned[r]=false; fApplied[r]=0; }
 for (unsigned i=0;i<kSlots;++i) { fVotes[i]=SweetDisplayOff; fCxFloors[i]=0; }
 fCount=fStage=fAcked=0;
 fCxProposal=0; fCxOnly=false;
 /* The rows name the three addresses and how deep each level table is, because
  * every later selector is an index into one of them. */
 SWEET_LOG_INFO("SWEET RPMH ARC: supplies=%u cx=%#x/%u mx=%#x/%u mmcx=%#x/%u owner=arc-corner; one chain, no new corner\n",
     (unsigned)kSupplies,
     supplies?supplies[SweetDisplayCX].address:0u,supplies?supplies[SweetDisplayCX].count:0u,
     supplies?supplies[SweetDisplayMX].address:0u,supplies?supplies[SweetDisplayMX].count:0u,
     supplies?supplies[SweetDisplayMMCX].address:0u,supplies?supplies[SweetDisplayMMCX].count:0u);
}

const char *IOQcomRPMhARC::name(unsigned supply)
{
 return supply==SweetDisplayCX ? "cx" : (supply==SweetDisplayMX ? "mx" : "mmcx");
}

bool IOQcomRPMhARC::mapCxLevel(unsigned required, unsigned *selectorOut) const
{
 if (!fSupplies || !selectorOut) return false;
 if (required==0) { *selectorOut=0; return true; }
 unsigned index=1;
 while (index<fSupplies[SweetDisplayCX].count && fSupplies[SweetDisplayCX].levels[index]<required) ++index;
 if (index==fSupplies[SweetDisplayCX].count) return false;
 *selectorOut=index;
 return true;
}

unsigned IOQcomRPMhARC::maxCxFloorExcluding(unsigned skipSlot) const
{
 unsigned best=0;
 for (unsigned i=0;i<kSlots;++i)
  if (i!=skipSlot && fCxFloors[i]>best) best=fCxFloors[i];
 return best;
}

/* The channel's own level map, moved verbatim: LG MMCX has min-dropout=-1 in
 * its level ABI (raw DB level+1), so MMCX is selected first, MX is then the
 * first level >= selected raw MMCX-1 with a 16 floor, and CX keeps its fixed
 * MIN_SVS 48 floor (or higher if a single-writer CX proxy floor is active). */
bool IOQcomRPMhARC::map(SweetDisplayCorner corner,unsigned *selectors,unsigned cxFloor) const
{
 if ((unsigned)corner>=SweetDisplayCornerCount || !fSupplies) return false;
 for (unsigned r=0;r<kSupplies;++r) selectors[r]=0;
 if (corner==SweetDisplayOff) {
  if (cxFloor==0) return true;
  return mapCxLevel(cxFloor,&selectors[SweetDisplayCX]);
 }
 unsigned required=displayMinimums[corner];
 for (unsigned step=0;step<kSupplies;++step) {
  unsigned r=SweetDisplayMMCX-step;
  if (r==SweetDisplayMX) {
   required=fSupplies[SweetDisplayMMCX].levels[selectors[SweetDisplayMMCX]]-1;
   if (required<16) required=16;
  } else if (r==SweetDisplayCX) {
   required=cxFloor>48 ? cxFloor : 48;
  }
  unsigned index=1;
  while (index<fSupplies[r].count && fSupplies[r].levels[index]<required) ++index;
  if (index==fSupplies[r].count) return false;
  selectors[r]=index;
 }
 return true;
}

bool IOQcomRPMhARC::supports(SweetDisplayCorner corner) const
{
 unsigned selectors[kSupplies]={};
 return map(corner,selectors,0);
}

IOReturn IOQcomRPMhARC::veto(unsigned slot,SweetDisplayCorner proposal,
    SweetDisplayCorner *aggregate,unsigned *selectors) const
{
 if (!fSupplies) { refuseRow(slot,"unbound",proposal,kIOReturnNotReady); return kIOReturnNotReady; }
 if (slot>=kSlots) { refuseRow(slot,"bad-slot",proposal,kIOReturnBadArgument); return kIOReturnBadArgument; }
 if ((unsigned)proposal>=SweetDisplayCornerCount) {
  refuseRow(slot,"bad-corner",proposal,kIOReturnBadArgument); return kIOReturnBadArgument;
 }
 /* The caller's proposal stands in for its own stored vote; every other slot
  * contributes what it last had acknowledged. A slot that never voted holds
  * Off, which cannot raise the aggregate above the proposal. */
 SweetDisplayCorner next=proposal;
 for (unsigned i=0;i<kSlots;++i)
  if (i!=slot && fVotes[i]>next) next=fVotes[i];
 unsigned target[kSupplies]={};
 const unsigned activeCxFloor=maxCxFloorExcluding(kSlots);
 if (!map(next,target,activeCxFloor)) {
  refuseRow(slot,"corner-unmappable",proposal,kIOReturnBadArgument); return kIOReturnBadArgument;
 }
 if (aggregate) *aggregate=next;
 if (selectors) for (unsigned r=0;r<kSupplies;++r) selectors[r]=target[r];
 return kIOReturnSuccess;
}

IOReturn IOQcomRPMhARC::vetoCxFloor(unsigned slot,unsigned minRawLevel,unsigned *cxSelector) const
{
 if (!fSupplies) { refuseRow(slot,"unbound",SweetDisplayOff,kIOReturnNotReady); return kIOReturnNotReady; }
 if (slot>=kSlots) { refuseRow(slot,"bad-slot",SweetDisplayOff,kIOReturnBadArgument); return kIOReturnBadArgument; }
 unsigned nextFloor=maxCxFloorExcluding(slot);
 if (minRawLevel>nextFloor) nextFloor=minRawLevel;
 SweetDisplayCorner dispAgg=SweetDisplayOff;
 for (unsigned i=0;i<kSlots;++i)
  if (fVotes[i]>dispAgg) dispAgg=fVotes[i];
 unsigned required=nextFloor;
 if (dispAgg!=SweetDisplayOff && required<48u) required=48u;
 unsigned sel=0;
 if (!mapCxLevel(required,&sel)) {
  refuseRow(slot,"cx-floor-unmappable",SweetDisplayOff,kIOReturnBadArgument);
  return kIOReturnBadArgument;
 }
 if (cxSelector) *cxSelector=sel;
 return kIOReturnSuccess;
}

/* The stage plan, from the ledger as it stands at dispatch. An inherited child
 * may still be at a high corner, so unknown parents are guarded at their
 * highest DB-supported selector before the child moves; once the child ACKs,
 * the guards are lowered to what it actually requires. Raises ACK
 * parent->child and lowers ACK child->parent, and an empty ledger's OFF never
 * disables inherited resources because nothing is planned for it. */
unsigned IOQcomRPMhARC::plan(unsigned slot,uint64_t token,SweetDisplayCorner proposal,
    SweetDisplayCorner aggregate,const unsigned *selectors)
{
 fSlot=slot; fProposal=proposal; fCxOnly=false;
 for (unsigned r=0;r<kSupplies;++r) fTargets[r]=selectors?selectors[r]:0;
 fCount=fStage=fAcked=0;
 /* An unbound client cannot plan against level tables it does not have. The
  * channel's own veto refuses first, so this is a second door to the same
  * answer, and it changes nothing either. */
 if (!fSupplies) {
  SWEET_LOG_ERROR("SWEET RPMH ARC: token=%llu phase=refuse detail=unbound corner=%u; no plan, ledger unchanged\n",
      token,(unsigned)proposal);
  return 0;
 }
 unsigned planned[kSupplies]={}, guards=0;
 for (unsigned r=0;r<kSupplies;++r) planned[r]=fApplied[r];
 if (aggregate!=SweetDisplayOff)
  for (unsigned r=SweetDisplayCX;r<SweetDisplayMMCX;++r)
   if (!fOwned[r]) {
    planned[r]=fSupplies[r].count-1;
    fPlan[fCount++]={r,planned[r]}; ++guards;
   }
 for (unsigned r=0;r<kSupplies;++r)
  if (fTargets[r]>planned[r]) {
   fPlan[fCount++]={r,fTargets[r]}; planned[r]=fTargets[r];
  }
 for (unsigned step=0;step<kSupplies;++step) {
  unsigned r=SweetDisplayMMCX-step;
  if (fTargets[r]<planned[r]) fPlan[fCount++]={r,fTargets[r]};
 }
 SWEET_LOG_INFO("SWEET RPMH ARC: token=%llu corner=%u->%u stages=%u guards=%u targets=%u/%u/%u applied=%u/%u/%u; order=guard,raise,lower\n",
     token,(unsigned)proposal,(unsigned)aggregate,fCount,guards,
     fTargets[0],fTargets[1],fTargets[2],fApplied[0],fApplied[1],fApplied[2]);
 for (unsigned s=0;s<fCount;++s)
  SWEET_LOG_INFO("SWEET RPMH ARC: token=%llu stage=%u/%u supply=%s selector=%u address=%#x; one command, no aggregate\n",
      token,s+1,fCount,name(fPlan[s].supply),fPlan[s].selector,
      fSupplies[fPlan[s].supply].address);
 /* Nothing will retire for an empty plan, so this is where that request's
  * ledger move belongs: the aggregate the caller asked for is already applied. */
 if (!fCount) fVotes[fSlot]=fProposal;
 return fCount;
}

unsigned IOQcomRPMhARC::planCxFloor(unsigned slot,uint64_t token,unsigned minRawLevel,
    unsigned cxSelector)
{
 fSlot=slot; fCxProposal=minRawLevel; fCxOnly=true;
 fCount=fStage=fAcked=0;
 if (!fSupplies) {
  SWEET_LOG_ERROR("SWEET RPMH ARC: token=%llu phase=refuse detail=unbound cx-floor=%u; no plan, ledger unchanged\n",
      token,minRawLevel);
  return 0;
 }
 fTargets[SweetDisplayCX]=cxSelector;
 fTargets[SweetDisplayMX]=fApplied[SweetDisplayMX];
 fTargets[SweetDisplayMMCX]=fApplied[SweetDisplayMMCX];
 if (!fOwned[SweetDisplayCX] || fApplied[SweetDisplayCX]!=cxSelector) {
  fPlan[fCount++]={SweetDisplayCX,cxSelector};
 }
 SWEET_LOG_INFO("SWEET RPMH ARC: token=%llu cx-floor=%u stages=%u target-cx=%u applied-cx=%u; cx-only, mx/mmcx untouched\n",
     token,minRawLevel,fCount,cxSelector,fApplied[SweetDisplayCX]);
 for (unsigned s=0;s<fCount;++s)
  SWEET_LOG_INFO("SWEET RPMH ARC: token=%llu stage=%u/%u supply=%s selector=%u address=%#x; one command, no aggregate\n",
      token,s+1,fCount,name(fPlan[s].supply),fPlan[s].selector,
      fSupplies[fPlan[s].supply].address);
 if (!fCount) fCxFloors[fSlot]=fCxProposal;
 return fCount;
}

void IOQcomRPMhARC::entry(unsigned stage,uint32_t *address,uint32_t *value) const
{
 if (!fSupplies || stage>=fCount) { if (address) *address=0; if (value) *value=0; return; }
 const Step &step=fPlan[stage];
 if (address) *address=fSupplies[step.supply].address;
 if (value) *value=step.selector;
}

void IOQcomRPMhARC::retire(unsigned stage,IOReturn result)
{
 if (stage>=fCount) return;
 if (result!=kIOReturnSuccess) { fStage=fCount; return; }
 const Step &step=fPlan[stage];
 fApplied[step.supply]=step.selector; fOwned[step.supply]=true;
 fAcked|=1u<<step.supply;
 fStage=stage+1;
 SWEET_LOG_INFO("SWEET RPMH ARC: stage=%u/%u supply=%s selector=%u acked=%#x; this stage only, parents unproven\n",
     fStage,fCount,name(step.supply),step.selector,fAcked);
 /* The vote is held only when the whole chain acknowledged: a chain that
  * stopped half way has no corner this file can name. */
 if (fStage>=fCount) {
  if (fCxOnly) fCxFloors[fSlot]=fCxProposal;
  else fVotes[fSlot]=fProposal;
 }
}

void IOQcomRPMhARC::describe(SweetDisplayPowerStatus &status) const
{
 status.acknowledged=fAcked; status.known=0;
 for (unsigned r=0;r<kSupplies;++r) {
  status.levels[r]=fSupplies?fSupplies[r].levels[fTargets[r]]:0;
  status.appliedLevels[r]=0;
  if (fOwned[r]) {
   status.known|=1u<<r;
   status.appliedLevels[r]=fSupplies[r].levels[fApplied[r]];
  }
 }
}

void IOQcomRPMhARC::forget(unsigned slot)
{
 if (slot>=kSlots) return;
 fVotes[slot]=SweetDisplayOff;
 fCxFloors[slot]=0;
}

bool IOQcomRPMhARC::holds(unsigned slot) const
{
 return slot<kSlots && (fVotes[slot]!=SweetDisplayOff || fCxFloors[slot]!=0u);
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */