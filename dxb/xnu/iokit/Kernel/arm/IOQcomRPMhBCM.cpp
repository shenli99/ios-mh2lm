/* C4-09: the BCM client's arithmetic and its rows. One file, one resource.
 *
 * Nothing here reads or writes a register, maps memory, allocates, takes a lock
 * or touches a channel field. The channel decides when these questions are
 * asked; this file only answers them, which is why its rows can name a decision
 * without ever standing in for the channel's own CN0 ACK row.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomRPMhBCM.h"
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

/* One refusal, one row. The detail names which rule said no, so a reader can
 * tell a rate this resource's field cannot carry from a request naming a slot
 * that does not exist - the two fail for different reasons. */
static void refuseRow(const char *name,unsigned slot,const char *detail,uint64_t bytes,
    IOReturn result)
{
 SWEET_LOG_ERROR("SWEET RPMH BCM: name=%s slot=%u phase=refuse detail=%s bytes/s=%llu result=%#x; refused before any command, ledger unchanged\n",
     name ? name : "?",slot,detail,bytes,(unsigned)result);
}

IOQcomRPMhBCM::IOQcomRPMhBCM()
 : fRow(NULL), fName(NULL), fAggregate(0), fOwned(false)
{
 for (unsigned i=0;i<kSlots;++i) { fVotes[i]=0; fHeld[i]=false; }
}

void IOQcomRPMhBCM::init(const SweetBCMInfo *row,const char *name)
{
 fRow=row; fName=name;
 /* A resource adopted from the command DB starts with no vote of this file's
  * own and no claim about the bandwidth it inherited. */
 for (unsigned i=0;i<kSlots;++i) { fVotes[i]=0; fHeld[i]=false; }
 fAggregate=0; fOwned=false;
 if (!row || !name) return;
 SWEET_LOG_INFO("SWEET RPMH BCM: name=%s owner=bcm-cn0 address=%#x unit=%u bus=%u ports=%u; one resource, aggregate and encoding folded here\n",
     name,row->address,row->unit,kBusWidth,kPorts);
}

/* The channel's own fold, applied to this file's ledger: the caller's proposal
 * stands in for its own stored vote, every other slot contributes what it last
 * committed, and the largest of those is what the array has to be told. A slot
 * that never voted contributes nothing, which is why an empty ledger folds to
 * the proposal itself. Pure, so admission and dispatch can both ask. */
uint64_t IOQcomRPMhBCM::fold(unsigned slot,uint64_t proposal) const
{
 uint64_t target=proposal;
 for (unsigned i=0;i<kSlots;++i)
  if (i!=slot && fHeld[i] && fVotes[i]>target) target=fVotes[i];
 return target;
}

/* No row, no field: an unbound client must refuse instead of inventing a unit.
 * The channel binds it before it accepts any request. */
bool IOQcomRPMhBCM::fieldFor(uint64_t bytes,unsigned *field) const
{
 if (!bound() || !field) return false;
 unsigned y=0;
 /* The row's own scale rule, at this path's vote geometry. A rate the field
  * cannot carry is refused, never clamped, truncated or rounded into range -
  * the array takes 14 bits and pretending otherwise would cast a vote nobody
  * asked for. */
 if (!fRow->scale(bytes,kBusWidth,kPorts,&y)) return false;
 *field=y; return true;
}

bool IOQcomRPMhBCM::representable(uint64_t bytes) const
{
 unsigned y=0;
 return fieldFor(bytes,&y);
}

IOReturn IOQcomRPMhBCM::veto(unsigned slot,uint64_t proposal,uint64_t *aggregate,
    unsigned *field) const
{
 if (!bound()) {
  refuseRow(fName,slot,"unbound",proposal,kIOReturnNotReady);
  return kIOReturnNotReady;
 }
 if (slot>=kSlots) {
  refuseRow(fName,slot,"bad-slot",proposal,kIOReturnBadArgument);
  return kIOReturnBadArgument;
 }
 const uint64_t folded=fold(slot,proposal);
 unsigned y=0;
 if (!fieldFor(folded,&y)) {
  refuseRow(fName,slot,"scale",proposal,kIOReturnBadArgument);
  return kIOReturnBadArgument;
 }
 if (aggregate) *aggregate=folded;
 if (field) *field=y;
 return kIOReturnSuccess;
}

IOReturn IOQcomRPMhBCM::encode(unsigned slot,uint64_t token,uint64_t proposal,
    uint64_t *target,SweetRegisterBandwidthStatus *status,uint32_t *address,
    uint32_t *value,unsigned *count)
{
 if (!target || !status || !address || !value || !count) return kIOReturnBadArgument;
 *count=0;
 uint64_t folded=0;
 unsigned y=0;
 /* Asked again here and not reused from admission: the ledger can have moved
  * while this request waited, and the words have to describe the ledger as it
  * stands at the moment of the write. */
 const IOReturn screened=veto(slot,proposal,&folded,&y);
 if (screened!=kIOReturnSuccess) return screened;
 *target=folded;
 /* The published status starts Pending: nothing has been written yet, and the
  * channel raises it to Complete from its own ACK. */
 *status=SweetRegisterBandwidthStatus{token,folded,SweetRPMhPending,kIOReturnSuccess,false};
 /* The aggregate that says nothing new is not written a second time. The
  * channel's existing shortcut, kept verbatim: a ledger nobody has committed
  * and a zero vote have nothing to say, and a ledger already committing this
  * exact fold has already said it. No TCS, no trigger, no completion - and the
  * vote is still committed, by the channel's ACK, which is the same path a
  * written request takes. */
 if ((!folded && !fOwned) || (fOwned && folded==fAggregate)) {
  SWEET_LOG_INFO("SWEET RPMH BCM: token=%llu CN0 no-write bytes/s=%llu aggregate=%llu owned=%u count=0; nothing to tell the array, no TCS\n",
      token,proposal,folded,fOwned?1u:0u);
  return kIOReturnSuccess;
 }
 *count=1;
 /* Config bandwidth, ACTIVE set: the enable bit, the field's own "non-zero"
  * bit and the field, in the one word this path has always written. */
 *address=fRow->address;
 *value=(1u<<30)|(y ? 1u<<29 : 0u)|y;
 SWEET_LOG_INFO("SWEET RPMH BCM: token=%llu CN0 encode bytes/s=%llu aggregate=%llu y=%u per-unit=%llu address=%#x data=%#x; one command, one TCS\n",
     token,proposal,folded,y,(uint64_t)kBusWidth*kPorts*fRow->unit,*address,*value);
 return kIOReturnSuccess;
}

void IOQcomRPMhBCM::retire(unsigned slot,uint64_t token,uint64_t proposal,
    uint64_t target,IOReturn result)
{
 if (slot>=kSlots) return;
 /* Only an acknowledged write moves the ledger. A failed or uncertain attempt
  * leaves every slot reading what it read before, because this file cannot say
  * what the array did with it - the channel's own row already says that. */
 if (result!=kIOReturnSuccess) return;
 fVotes[slot]=proposal; fHeld[slot]=true;
 fAggregate=target;
 /* An acknowledged zero is not the same fact as never having voted: the row
  * below reports which one this request produced. */
 if (target) fOwned=true;
 SWEET_LOG_INFO("SWEET RPMH BCM: token=%llu slot=%u commit bytes/s=%llu aggregate=%llu owned=%u; ledger moved on this ACK only\n",
     token,slot,proposal,fAggregate,fOwned?1u:0u);
}

/* Removing a vote is a pure ledger edit only while somebody else still holds
 * that value up; if this slot is what holds it, then the hardware would have to
 * be told something lower, and that is a transaction - a new vote - not a side
 * effect of a withdrawal. So the lowering case is refused and changes nothing,
 * and no reverse vote is ever produced here. */
IOReturn IOQcomRPMhBCM::withdraw(unsigned slot,SweetBCMWithdrawal *out)
{
 if (slot>=kSlots) {
  if (out) *out=SweetBCMWithdrawal{0,aggregate(),0,kIOReturnNotFound};
  return kIOReturnNotFound;
 }
 /* A slot that committed zero holds nothing to hand back, which is the same
  * answer as a slot that never voted - and the same one this channel gave
  * before the migration. Neither needs a bound client: an unbound one simply
  * has an empty ledger. */
 const uint64_t previous=fHeld[slot] ? fVotes[slot] : 0;
 const uint64_t told=aggregate();
 uint64_t others=0;
 for (unsigned i=0;i<kSlots;++i)
  if (i!=slot && fHeld[i] && fVotes[i]>others) others=fVotes[i];
 if (!previous) {
  fVotes[slot]=0; fHeld[slot]=false;
  if (out) *out=SweetBCMWithdrawal{0,told,others,kIOReturnNotFound};
  return kIOReturnNotFound;
 }
 if (others<told) {
  if (out) *out=SweetBCMWithdrawal{previous,told,others,kIOReturnNotPermitted};
  return kIOReturnNotPermitted;
 }
 /* others >= told, so the array keeps being told exactly what it was told
  * before this call: only the ledger moves. */
 fVotes[slot]=0; fHeld[slot]=false;
 if (out) *out=SweetBCMWithdrawal{previous,told,others,kIOReturnSuccess};
 return kIOReturnSuccess;
}

void IOQcomRPMhBCM::forget(unsigned slot)
{
 if (slot>=kSlots) return;
 fVotes[slot]=0; fHeld[slot]=false;
}

bool IOQcomRPMhBCM::holds(unsigned slot) const
{
 if (slot>=kSlots) return false;
 return fHeld[slot] && fVotes[slot]!=0;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */