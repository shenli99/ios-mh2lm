/* MH2LM ACTIVE-only regulator provider. No singleton or raw-address API. */
#ifndef SWEET_RPMH_H
#define SWEET_RPMH_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include "SweetAppsDoor.h"
#include "SweetAppsQueue.h"
#include "SweetRPMhExecutor.h"

enum SweetRail { SweetRailVDDI, SweetRailVPNL, SweetRailHost, SweetRailPHY, SweetRailCount };
struct SweetRailVote { bool enabled; unsigned minMV, maxMV, loadUA; };
struct SweetRailInfo {
 unsigned minMV, maxMV, modeThresholdUA;
 bool available;
 /* A last XNU vote is not an exclusive physical owner. Known UFS/USB
  * users still rely on inherited firmware state, outside this client ledger.
  * False means no known shared-user veto, not permission/proof of rail-off. */
 bool lastDisableRequiresHandoff;
};
enum SweetRPMhState { SweetRPMhIdle, SweetRPMhPending, SweetRPMhComplete, SweetRPMhFailed };
struct SweetRPMhStatus {
 uint64_t token;
 unsigned state, rail, millivolts, mode;
 IOReturn result;
 bool enabled, uncertain;
};

/* Semantic display corners, never millivolts or caller-supplied ARC indices.
 * The provider derives MX/CX dependencies from the LG SM8150 supply graph. */
enum SweetDisplayCorner : unsigned { SweetDisplayOff, SweetDisplayLowSVS, SweetDisplaySVS,
 SweetDisplayNominal, SweetDisplayTurbo, SweetDisplayCornerCount };
enum SweetDisplaySupply { SweetDisplayCX, SweetDisplayMX, SweetDisplayMMCX,
 SweetDisplaySupplyCount };
struct SweetDisplayPowerInfo {
 bool available, supported[SweetDisplayCornerCount];
};
struct SweetDisplayPowerStatus {
 uint64_t token;
 unsigned state;
 SweetDisplayCorner corner; /* Aggregate requested corner, not a clock rate. */
 IOReturn result;
 bool enabled, uncertain;
 unsigned levels[SweetDisplaySupplyCount]; /* Selected raw DB semantic levels. */
 unsigned acknowledged; /* Supplies ACKed in this request; not voltage proof. */
 unsigned appliedLevels[SweetDisplaySupplyCount], known; /* Last confirmed votes. */
};
/* C4-08: one display supply as the command DB describes it - the ARC address
 * the array is written at, and the raw level table a semantic corner is mapped
 * into. It is promoted out of the service because the corner client owns that
 * map and receives these rows, instead of reaching back into the service for
 * them; the rows stay the channel's facts, read from the DB once per boot. */
struct SweetArcSupply {
 uint32_t address;
 unsigned count, levels[16];
};

enum SweetDisplayBCM : unsigned { SweetBCMCN0, SweetBCMMM1, SweetBCMMM0,
 SweetBCMSH0, SweetBCMMC0, SweetBCMACV, SweetDisplayBCMCount };
struct SweetBcmMetadata {
 uint32_t address, unit;
 unsigned width, vcd, enableMask;
};
/* Hardware metadata is exchanged only between the actual MMIO owners.
 * General consumers cannot construct commands or obtain a raw-address API. */
class SweetBCMInfo {
 friend class SweetRPMh;
 friend class SweetMDSS;
 /* C4-09 / C6-14: the migrated BCM voter clients build words from this row, so
  * the row's scale/encode rules and geometry stay private to the owners. */
 friend class IOQcomRPMhBCM;
 friend class IOQcomDispBCM;
 uint32_t address, unit;
 unsigned width, vcd, enableMask;
 bool encode(uint64_t,uint64_t,unsigned,unsigned,uint32_t *) const;
 bool scale(uint64_t,unsigned,unsigned,unsigned *) const;
public:
 SweetBCMInfo() : address(0), unit(0), width(0), vcd(0), enableMask(0) {}
};
/* C4-01: what the command DB says about one clock resource, in the only shape
 * a vote can use. The address and, for an ARC-class resource, the level table
 * are what that entry holds; the rate is deliberately absent, because it is a
 * vendor-table property that this page cannot be asked about. The fields are
 * private and the only readers are the page's owner and the clock backend that
 * will own the vote, so no general consumer can build a command or obtain a
 * raw address: the page keeps one owner and the RPMh block keeps one writer. */
class IOQcomRPMhCC;
struct SweetRPMhClockDesc {
 friend class SweetRPMh;
 friend class IOQcomRPMhCC;
private:
 uint32_t address;          /* Command address; the slave class is bits 16..31. */
 unsigned slave, count, levels[16];
public:
 SweetRPMhClockDesc() : address(0), slave(0), count(0), levels{} {}
};
/* C4-02: what one ACTIVE clock vote is worth after the array answered it.
 * applied says this side's command was triggered and its own completion bit and
 * fresh IRQ were read back; it is not the remote aggregate, not another
 * master's vote, and not a measurement of the rate the clock now runs at. The
 * address and level are echoed so a reader can compare the vote against the
 * encoding the backend published instead of trusting the row's word. */
struct SweetClockVoteStatus {
 uint64_t token, generation;
 unsigned state;             /* SweetRPMhPending/Complete/Failed */
 IOReturn result;
 uint32_t address;           /* command address this vote was written to */
 unsigned level;             /* ladder index the command carried */
 bool applied, uncertain;
 /* C4-05: this request was answered from a state the page had already
  * confirmed, so no command of its own existed. generation stays 0 - there was
  * no flight - and sourceToken names the command whose confirmation answered
  * it. A cached answer is Complete and applied for the same reason a fresh one
  * is: the state the caller asked for is the state the array acknowledged. */
 bool cached;
 uint64_t sourceToken;
};

/* C4-05: the command context a confirmed state belongs to. Only ACTIVE is
 * written by this page - every clock command here is an ACTIVE-set write - and
 * the value is part of the cache key so a sleep/wake context cannot reuse it.
 * The sleep context is named here, and not implemented, on purpose: C4-05 says
 * which states are the same, C5 owns the other contexts. */
enum { SweetRPMhContextActive = 0, SweetRPMhContextSleep = 1 };

/* C4-05: the one comparison that decides whether two clock requests name the
 * same state. It lives here, as a free function, so the channel, the fixture
 * and a ring reader cannot each hold a different idea of "the same": all four
 * words must be equal - the channel's DRV identity, the command address, the
 * context and the level. A second channel, a second resource, another context
 * or another rung is a different key even when the words are otherwise
 * identical, and an ineligible kind is never compared at all. */
inline bool SweetRPMhClockStateSame(uint32_t drvA,uint32_t addressA,uint32_t contextA,
 unsigned levelA,uint32_t drvB,uint32_t addressB,uint32_t contextB,unsigned levelB)
{
 return drvA==drvB&&addressA==addressB&&contextA==contextB&&levelA==levelB;
}
struct SweetRegisterBandwidthStatus {
 uint64_t token, bytesPerSecond;
 unsigned state;
 IOReturn result;
 bool uncertain;
};
struct SweetBandwidth { uint64_t average, peak; }; /* Bytes/second. */
struct SweetDisplayBandwidth {
 SweetBandwidth port[2], llcc, ebi;
 uint64_t registerPeak;
};
enum SweetNoCState { SweetNoCEmpty, SweetNoCPending, SweetNoCHeld,
 SweetNoCReleasing, SweetNoCReleased, SweetNoCFailed };
struct SweetNoCStatus {
 uint64_t token;
 unsigned state, acknowledged;
 IOReturn result;
 bool uncertain, registerAcknowledged;
};

/* C3-07: one transaction, asked about by the identity its caller already holds
 * instead of by its kind. A token names a submission for the life of the boot
 * and is never reused; the generation names the attempt that actually reached
 * the array, because a request still waiting in the queue has not been
 * triggered and a retired attempt must never answer for the next one. The
 * verdict is the answer a caller can act on without knowing which row stores
 * it: Pending and Complete are the shapes that let `confirmed` advance, Failed
 * is a request that never reached the array, and Uncertain is the one state
 * that forbids any of that - something may have executed and nothing here can
 * name its physical result. Retained means this service answered from its own
 * record of that attempt rather than from a live row that may since belong to
 * another, and quarantined says the channel which carried it is damaged now. */
enum SweetTransactionVerdict : unsigned { SweetTransactionUnknown,
 SweetTransactionPending, SweetTransactionComplete, SweetTransactionFailed,
 SweetTransactionUncertain, SweetTransactionVerdictCount };
struct SweetTransactionStatus {
 uint64_t token, generation; /* Generation 0: this attempt never reached the array. */
 unsigned kind, verdict;     /* SweetAppsRequestKind, SweetTransactionVerdict */
 IOReturn result;
 bool executed, uncertain, retained, quarantined;
};

class SweetPanelPins;
class SweetTouchPanel;
/* C4-07: the one migrated rail's owner. Declared here, defined in its own
 * translation unit, created and destroyed with this service. */
class IOQcomRPMhVRM;
/* C4-08: the display corner chain's owner. Same rule: declared here, defined
 * in its own translation unit, created and destroyed with this service. */
class IOQcomRPMhARC;
/* C4-09: the CN0 config-bandwidth vote's owner. Same rule again: declared here,
 * defined in its own translation unit, created and destroyed with this
 * service. */
class IOQcomRPMhBCM;
/* Exact exclusive leaf-provider leases for ONE panel vote. The caller owns
 * these references for admission; RPMh retains them only while pending.
 * IDs/tokens are issued by the actual providers, never raw MMIO or callbacks.
 * Lock order: consumer -> RPMh -> Pins/Touch. Neither leaf calls RPMh/consumer.
 * Reset-low is the commanded GPIO ledger; raw electrical echoes are diagnostic.
 * Quiesced touch is a software/IRQ fence, not physical supply isolation. */
struct SweetPanelSupplyFence {
 SweetPanelPins *pins;
 SweetTouchPanel *touch;
 uint64_t pinsConsumer, pinsToken, touchConsumer, touchToken;
};

extern "C" bool sweet_rpmh_irq(unsigned int);

/* C3-05: which entry point a submission belongs to. A panel vote is
 * deliberately absent: its fence hands over exclusive leaf-provider references
 * that would have to outlive the wait, and cancelling or detaching a waiting
 * request is the contract C3-06 owns. Those requests are therefore still
 * refused while anything is in flight or waiting, instead of being queued
 * behind a vote that may never retire. */
enum SweetAppsRequestKind : unsigned { SweetAppsRequestNone,
 SweetAppsRequestRailVote, SweetAppsRequestDisplayCorner,
 SweetAppsRequestRegisterBandwidth, SweetAppsRequestClockVote,
 SweetAppsRequestClockWithdraw,
 /* C4-07: a rail vote whose aggregation and encoding belong to the VRM client
  * rather than to this service. It is a separate kind on purpose: the ring has
  * to show which of the two owners decided, and the other three rails keep the
  * compatibility kind unchanged. */
 SweetAppsRequestRailProgram,
 /* Single-writer CX-only ARC proxy floor (used by IOQcomPIL for DSP boot). */
 SweetAppsRequestCxFloor,
 /* Single-writer named ARC floor (e.g. mss.lvl) independent of xo.lvl clock-held state. */
 SweetAppsRequestArcNamedFloor,
 /* Single-writer named VRM rail vote (W1 LG G8X WCN3990 4-rail allowlist: ldoa1/a7/c2/c11). */
 SweetAppsRequestVrmNamedRail };

class SweetRPMh : public IOService {
 friend bool sweet_rpmh_irq(unsigned int);
 OSDeclareDefaultStructors(SweetRPMh);
 IOWorkLoop *fLoop;
 IOCommandGate *fGate;
 IOTimerEventSource *fTimer;
 IOLock *fWaitLock;
 uint32_t fWaitSeq;
 IOMemoryMap *fMaps[4];
 vm_offset_t fRSC, fTCS, fDB;
 unsigned fDBSize, fNCPT, fMode;
 uint32_t fAddresses[SweetRailCount];
 bool fGateAdded, fTimerAdded, fAccepting, fClaimed, fEverWritten, fPoisoned;
 struct Client {
  uint64_t id; SweetRailVote votes[SweetRailCount]; SweetRPMhStatus status;
  SweetDisplayPowerStatus displayStatus;
  SweetRegisterBandwidthStatus registerStatus;
  /* C4-02: what this client's last clock vote was worth. Kept per client so the
   * backend that cast the vote owns that answer, and so C4-04's aliases can hold
   * the same resource without one overwriting the other's record. */
  SweetClockVoteStatus clockStatus;
 };
 Client fClients[8];
 SweetRailVote fAggregate[SweetRailCount];
 bool fOwned[SweetRailCount];
 uint64_t fNextClient, fNextToken, fDeadline, fWriteDeadline;
 /* C3-07: which attempt the array is being told about. fFlightToken/fFlight-
  * Generation name the transaction that posted commands and are moved to
  * fRetired* when it retires, so a completion that arrives afterwards can be
  * named as the attempt it belonged to instead of being applied to whatever
  * runs next. A request that needs no TCS keeps generation 0. */
 uint64_t fGeneration, fFlightToken, fFlightGeneration;
 uint64_t fLaunchToken;
 uint64_t fRetiredToken, fRetiredGeneration;
 bool fRetiredUncertain;
 /* The last few attempts, kept so a caller that still holds a token can be
  * answered after its request retired - including one that was refused or
  * cancelled and therefore never reached the array. A retained row answers
  * only for its own generation and only to the client that owned it. */
 struct Transaction {
  uint64_t token, generation, client;
  unsigned kind, state;
  IOReturn result;
  bool executed, uncertain;
 };
 Transaction fRetained[8];
 unsigned fRetainedCount, fRetainedNext, fLateCompletions;
 /* The damage marker, set once and cleared by nothing: an attempt that may
  * still be executing leaves the array in a state this service cannot name, so
  * it stops asking, remembers the TCS it must never reuse even when that slot
  * reads empty, and refuses every new submission. There is no retry, reset,
  * recovery or acknowledgement path that could lift it before this boot ends. */
 bool fQuarantine;
 IOReturn fQuarantineCause;
 unsigned fQuarantineTcs;
 unsigned fClientIndex, fRail, fTCSIndex, fCommandCount, fOperation, fOperationCount;
 uint32_t fSavedIRQ, fCommandMask;
 bool fBusy, fIRQObserved, fWriteIssued, fExecuting;
 /* Physical IRQ dispatch owns no consumer access. Gate -> dispatch lock only;
  * the top half masks one SPI and queues this service's software event. */
 IOMemoryMap *fIRQMap;
 IOInterruptEventSource *fIRQEvent;
 bool fIRQEventAdded, fIRQClaimed, fIRQTouched, fIRQConfigured;
 uint64_t fIRQConfigureDeadline;
 unsigned fIRQOnline, fIRQArmed, fIRQPosted, fIRQEntries, fIRQSourceMask;
 /* C3-04: the owner is decided from the ADT before the first register access.
  * fDelegated means the channel owns the array and the line; this service then
  * maps no TCS window, registers no handler and reaches the hardware only
  * through the published table. fTable is this service's own table in the
  * other mode, so both modes have exactly one write path. */
 bool fDelegated, fTablePublished, fIdentityReady, fInstalled;
 /* C3-05: one transaction at a time, in arrival order. A second legal request
  * waits in fQueue instead of being refused, and fCurrent is the copy the
  * machine is working on - including the multi-flight display chain, so a
  * request holds its place until its whole chain retires. The record lives in
  * this service's own storage, so a dispatched request no longer depends on
  * the caller's stack or arguments. A request that becomes illegal while it
  * waits fails against its own token and row; it never overwrites the older
  * one, and a poisoned service drains the queue instead of crossing that
  * state. fQueueSelfTest is the explicit ADT request to demonstrate two
  * admissions; absent means nothing runs. */
 SweetAppsQueue fQueue;
 SweetAppsRequest fCurrent;
 bool fCurrentValid, fDispatching, fQueueSelfTest, fQueueTestRun;
 /* C3-06: the second explicit request. It implies the pair demonstration, and
  * once that pair has retired it withdraws the two votes the pair left behind,
  * detaches those clients, then runs one more pair whose waiting half is
  * cancelled and whose client exits before it could ever be dispatched.
  * fCancelStep says which half has already happened, so a boot that loses the
  * queue to an isolation state never reports a demonstration it did not run. */
 bool fQueueCancel;
 unsigned fCancelStep;
 /* The identities the two demonstrations created, and the tokens the second
  * pair was handed, kept so the second half acts on exactly those requests
  * instead of guessing from the ledger. */
 bool fCancelLedger;
 unsigned fSelfClients[2], fCancelClients[3];
 uint64_t fCancelTokens[3], fCancelLower;
 unsigned fQueueRefused, fQuarantined, fQueueTestTries;
 /* C3-07's own explicit request. It asks the generic query about a real
  * transaction of this boot, about the generation its own attempt did not use,
  * and about a token nobody was given. It submits through admit() like any
  * client and restores the value it changed, so it cannot leave the array told
  * something the boot did not ask for. */
 bool fQuerySelfTest;
 bool fQueryActive;
 unsigned fQueryPhase, fQuerySlot, fQueryTries;
 uint64_t fQueryClient, fQueryToken, fQueryGeneration, fQueryBase;
 uint64_t fQueryRestore, fQueryIdle;
 /* C3-08: one ordered command group per TCS. The rail vote is the shape this
  * boot already submits - floor, mode and enable for one rail, three commands
  * behind one trigger - so the group is the unit that has to be admitted or
  * refused whole: never split across two TCSes (the order would then span two
  * triggers and the completion would describe two batches), never truncated.
  * groupCapacity() is the room this boot actually has - the array's NCPT or the
  * reviewed word buffer, whichever binds - and checkGroup() is the only place
  * that answer becomes a verdict. fGroupSelfTest is the explicit ADT request
  * that demonstrates the boundary by asking for it: an over-long group is
  * refused before any state changes, so the demonstration writes nothing. */
 bool fGroupSelfTest, fGroupTestRun;
 enum { SweetRPMhGroupWords=3, SweetRPMhGroupOverhead=7 };
 unsigned groupCapacity(void) const;
 IOReturn checkGroup(unsigned,uint64_t,const char *) const;
 void groupSelfTest(void);
 IOReturn admit(SweetAppsRequest &);
 IOReturn validate(const SweetAppsRequest &);
 IOReturn vetoRail(unsigned,unsigned,const SweetRailVote &,SweetRailVote *) const;
 IOReturn launch(const SweetAppsRequest &);
 IOReturn launchRailProgram(const SweetAppsRequest &);
 void retireFlight(void);
 void dispatchNext(void);
 void drainQueue(IOReturn,const char *);
 void markPending(const SweetAppsRequest &);
 void markFailure(const SweetAppsRequest &,IOReturn);
 bool queueSelfTest(void);
 uint64_t cn0Step(void) const;
 bool cancelSelfTest(void);
 bool cancelSelfTestCancel(void);
 bool cancelSelfTestFinish(void);
 bool querySelfTest(void);
 bool querySelfTestRaise(uint64_t);
 bool querySelfTestRetired(void);
 bool querySelfTestSettle(void);
 bool querySelfTestLeave(void);
 void armFlight(uint64_t);
 void settle(uint64_t,unsigned,unsigned,IOReturn,bool);
 void retainTransaction(uint64_t,uint64_t,uint64_t,unsigned,unsigned,IOReturn,bool,bool);
 const Transaction *retainedTransaction(uint64_t,uint64_t) const;
 void lateCompletion(void);
 static const char *verdictName(unsigned);
 IOReturn cancelWaiting(unsigned,uint64_t,const char *);
 unsigned cancelClientQueue(unsigned,const char *);
 IOReturn detachClient(unsigned,unsigned *);
 IOReturn withdrawRegisterVote(unsigned,uint64_t *,uint64_t *);
 /* C4-09: the two facts this service still has to state about the CN0 ledger -
  * what the array is being told and whether it has ever been told anything -
  * now come from the client that owns it. A boot that never bound the client
  * has cast no such vote, which is the zero an unbound ledger reports. */
 uint64_t cn0Aggregate(void) const;
 bool cn0Owned(void) const;
 IOReturn launchRail(const SweetAppsRequest &);
 IOReturn launchDisplayPower(const SweetAppsRequest &);
 IOReturn launchCxFloor(const SweetAppsRequest &);
 IOReturn launchArcNamedFloor(const SweetAppsRequest &);
 IOReturn launchVrmNamedRail(const SweetAppsRequest &);
 IOReturn launchRegisterBandwidth(const SweetAppsRequest &);
 unsigned fSelfStores;
 uint32_t fIdentityId, fIdentitySolver, fIdentityConfig;
 SweetAppsDoor fTable;
 bool delegatedRequested(IOService *);
 bool ensureExecutor(void);
 bool adoptDelegatedIdentity(void);
 bool publishTable(void);
 const SweetAppsDoor *executorDoor(void);
 uint32_t tcsRead(uint32_t);
 void tcsWrite(uint32_t,uint32_t);
 static uint32_t tableRead(void *,uint32_t);
 static void tableWrite(void *,uint32_t,uint32_t);
 static bool tableIdentity(void *,uint32_t *,uint32_t *,uint32_t *);
 static IOReturn tableTriggerReady(void *);
 static void tableArm(void *);
 static void tableUnmask(void *);
 static void tableQuiet(void *,uint32_t);
 static void tableStop(void *);
 static bool tableIrq(void *);
 static bool tableInstall(void *,void *,bool (*)(void *));
 static unsigned tableStores(void *);
 static unsigned tableIrqs(void *);
 static bool completionThunk(void *);
 static IOReturn completionAction(OSObject *,void *,void *,void *,void *);
 void completionArrived(void);
 bool setupIRQ(IOService *);
 IOReturn prepareIRQ(void);
 IOReturn admitIRQ(vm_offset_t);
 bool handleIRQ(void);
 void quietIRQ(void);
 void stopIRQ(void);
 void waitCompletion(void);
 static void irqAction(OSObject *,IOInterruptEventSource *,int);
 SweetRailVote fProposal, fTarget;
 SweetPanelSupplyFence fPanelFence;
 bool panelFenceValid(const SweetPanelSupplyFence &);
 void clearPanelFence(void);
 /* Queued TCS words stay here: this service owns the storage and every
  * policy decision. SweetRPMhExecutor only moves the words and judges the
  * readback/completion they produce. */
 SweetRPMhWord fOperations[SweetRPMhExecutor::kCapacity];
 bool fExecutorReported;
 /* C4-08: the corner chain's aggregation, level map, stage plan and applied
  * ledger were migrated out of this service. The channel keeps what it cannot
  * delegate - the DB rows above, the TCS choice that reserves every rail the
  * plan names, the command shape, the fresh-ACK IRQ and the per-stage deadline -
  * and fARC is the client that decides *which* selector and in what order. So
  * fArcOwned[]/fArcApplied[]/fArcStages[]/fClients[].displayVote are the
  * client's now, and the detach screen asks the client instead. */
 SweetArcSupply fArc[SweetDisplaySupplyCount];
 bool fArcMetadataTried, fArcAvailable, fArcRequest, fCxFloorRequest;
 IOQcomRPMhARC *fARC;
 uint64_t fStageDeadline;
 SweetBCMInfo fBCM[SweetDisplayBCMCount];
 unsigned fBCMTried, fBCMAvailable;
 /* C4-09: the CN0 config-bandwidth vote's aggregation, encoding, aggregate,
  * idempotence decision and per-consumer ledger were migrated out of this
  * service. The channel keeps what it cannot delegate - the DB row, the TCS
  * choice and its conflict screen, the one command's write order, the fresh-ACK
  * IRQ, the token and the 100 ms deadline - and fBCMClient is the client that
  * decides *what that one command is* and whether there is one at all. So the
  * aggregate, the owned flag and the per-consumer ledger are the client's now,
  * and nothing of them is left in this object; fRegisterProposal/fRegisterTarget
  * stay here as the echo of the flight that is in the channel's hands - the
  * client is handed both back at retire(), which is the only place its ledger
  * moves. */
 bool fRegisterRequest, fBCMBindTried;
 uint64_t fRegisterProposal, fRegisterTarget;
 IOQcomRPMhBCM *fBCMClient;
 /* C4-02: the one clock vote this service carries. fClockRequest marks the
  * flight as a clock vote - the command shape is neither a rail group nor the
  * display chain - and the address/level pair is exactly what was queued, so
  * the completion and the failure rows can echo the encoding they landed on
  * instead of re-deriving it from the caller. */
 bool fClockRequest;
 uint32_t fClockAddress;
 unsigned fClockValue;
 /* C4-07: the one rail whose aggregation and encoding were migrated out of this
  * service. kRailClientRail names it in one place; fVRM is the client itself,
  * bound once this boot's command DB has given the rail an address, and
  * fRailClientRequest marks a flight whose words came from it. The ledger for
  * that rail lives in the client, so fAggregate[]/fOwned[]/fClients[].votes[]
  * are not written for it and the detach screen asks the client instead. */
 static const unsigned kRailClientRail=SweetRailHost;
 IOQcomRPMhVRM *fVRM;
 bool fRailClientRequest;
 /* C4-03: which clock vote this page is holding, and the identity of the
  * command that took it. Written only in the vote's own completion branch and
  * cleared only by a withdrawal that completed, so an exit, a refusal or an
  * uncertain failure cannot make the page forget a vote it may still hold.
  * Keyed by the consumer's id rather than by its slot: the slot is reused by
  * the next client. */
 uint64_t fClockHeldClient;
 uint32_t fClockHeldAddress;
 unsigned fClockHeldLevel;
 uint64_t fClockHeldToken, fClockHeldGeneration;
 /* C4-03: the same flight, told to retire that vote. The payload is the
  * descriptor's own off rung instead of its on rung, so the two markers must be
  * mutually exclusive and the completion rows can say which one landed. */
 bool fClockWithdraw;
 bool fNamedArcRequest;
 bool fNamedVrmRequest;
 unsigned fNamedVrmMode;
 bool fNamedVrmEnable;
 /* C4-05: the last state a clock command of this page carried and the array
  * acknowledged, as a transport fact rather than a demand. The key is four
  * words - this channel's own DRV identity, the command address, the context
  * the command belongs to, and the level written - so a second channel, a
  * second resource or another context cannot inherit this one's confirmation.
  * Written only from a completion that proved the command landed, never from
  * admission, never from a cache hit, and dropped when a command to the same
  * address does not complete: after that this page no longer knows what the
  * resource holds. The token and generation are the flight that put it there,
  * which is the completion source a cached answer hands back. */
 bool fClockConfirmedValid;
 uint32_t fClockConfirmedDrv, fClockConfirmedAddress, fClockConfirmedContext;
 unsigned fClockConfirmedLevel;
 uint64_t fClockConfirmedToken, fClockConfirmedGeneration;
 /* C4-06: which era the confirmation above belongs to. fClockEpoch is this
  * channel's current one and is bumped only by the explicit invalidation entry;
  * fClockFlightEpoch is the era the command now in flight was admitted in.
  * Their disagreement is the in-flight case: the completion that follows is
  * real and is kept as its own outcome, but it is not allowed to become the
  * answer for an epoch it was not started in. Both are 1 at start - 0 is not an
  * era, it is "this page has never had one". */
 unsigned fClockEpoch, fClockFlightEpoch;
 static uint32_t read(vm_offset_t,uint32_t);
 static void write(vm_offset_t,uint32_t,uint32_t);
 /* MMIO ports handed to the executor; they never outlive one call. */
 static uint32_t portRead(void *,uint32_t);
 static void portWrite(void *,uint32_t,uint32_t);
 static uint64_t nowNS(void);
 uint16_t db16(uint32_t);
 bool range(uint32_t,uint32_t);
 bool lookup(unsigned);
 bool lookupArc(unsigned);
 bool lookupBCM(unsigned);
 /* C4-09: bind the CN0 client to this boot's row, once, and only from a row
  * the command DB actually answered. An unbound client refuses; it never falls
  * back to an inline fold. */
 bool loadBCMClient(void);
 /* One ARC aux table, admitted once: the rail lookup and the C4-01 clock
  * descriptor decode the same bytes through here so the two cannot drift. */
 bool arcAux(uint32_t,unsigned,unsigned *,unsigned *,unsigned);
 IOReturn clockResource(const char *,unsigned,SweetRPMhClockDesc *);
 IOReturn beginClockVote(unsigned,uint32_t,uint32_t,unsigned);
 IOReturn beginClockWithdraw(unsigned client,uint32_t resource,
  const SweetRPMhClockDesc &desc,uint32_t address,unsigned level);
 IOReturn selectClockTCS(uint32_t,unsigned *);
 IOReturn launchClockVote(const SweetAppsRequest &);
 IOReturn launchClockWithdraw(const SweetAppsRequest &);
 /* C4-05: the confirmed-state cache and the one place a hit may be answered.
  * offerClockHit is asked by the gate before a clock request is queued; it
  * either serves the request from the confirmed record (returning Success and
  * minting a token that will never be armed) or declines, in which case the
  * request takes the ordinary path and the ordinary rows. confirmClockState and
  * dropClockConfirmation are the only writers of the record, and from C4-06 the
  * explicit invalidation is the one entry that erases it without a command
  * having failed. */
 IOReturn offerClockHit(unsigned client,unsigned kind,uint32_t address,unsigned level,
  uint64_t *token,bool *cached);
 void confirmClockState(const char *kind,uint32_t address,unsigned level,uint64_t token,
  uint64_t generation);
 void dropClockConfirmation(uint32_t address,const char *why);
 /* C4-06: the invalidation itself, run inside the gate. It bumps the epoch and
  * erases the record in one step; a completion that arrives afterwards is
  * judged against the epoch its command was admitted in, not against the one in
  * force when it lands. */
 IOReturn invalidateClockCacheLocked(const char *why,unsigned *epoch);
 IOReturn beginRegisterBandwidth(unsigned,uint64_t);
 bool loadDisplayPower(void);
 IOReturn beginDisplayPower(unsigned,SweetDisplayCorner);
 IOReturn beginCxFloor(unsigned,unsigned);
 IOReturn beginArcNamedFloor(unsigned,uint32_t,unsigned);
 IOReturn lookupNamedVrm(const char *,uint32_t *,unsigned *,unsigned *);
 IOReturn beginVrmNamedRail(unsigned,uint32_t,unsigned,unsigned,bool);
 IOReturn selectArcTCS(unsigned *);
 IOReturn queueArcStage(void);
 void completeTransaction(void);
 bool mapResources(IOService *);
 bool mapDatabase(IOService *);
 bool adoptIdentity(uint32_t,uint32_t,uint32_t);
 bool installDelegated(void);
 bool emptyTCS(unsigned);
 IOReturn begin(unsigned,unsigned,const SweetRailVote &);
 void addOperation(uint32_t,uint32_t,bool = false);
 void advance(void);
 void finish(IOReturn,bool);
 static IOReturn action(OSObject *,void *,void *,void *,void *);
 static void timerAction(OSObject *,IOTimerEventSource *);
 void shutdown(void);
public:
 bool start(IOService *) APPLE_KEXT_OVERRIDE;
 bool willTerminate(IOService *,IOOptionBits) APPLE_KEXT_OVERRIDE;
 void stop(IOService *) APPLE_KEXT_OVERRIDE;
 void free(void) APPLE_KEXT_OVERRIDE;
 IOWorkLoop *getWorkLoop(void) const APPLE_KEXT_OVERRIDE { return fLoop; }
 /* IDs never retain/dereference consumer objects. Client owns a provider ref.
  * Metadata/attach never writes hardware. No provider -> consumer callbacks. */
 IOReturn attachConsumer(uint64_t *);
 IOReturn detachConsumer(uint64_t);
 IOReturn resourceInfo(SweetRail,SweetRailInfo *);
 /* Caller must stop link/DMA before withdrawing its last vote. Known shared
  * rails reject a final aggregate disable until their users have a coordinated
  * ownership handoff; rejection leaves the old vote/status/token intact.
  * Completion is
  * ACTIVE ACK, not physical rail voltage/off. One in-flight transaction across
  * all clients; Busy is explicit, no overwrite, hidden retry or fallback. */
 IOReturn requestVote(uint64_t,SweetRail,const SweetRailVote &,uint64_t *);
 IOReturn copyStatus(uint64_t,uint64_t,SweetRPMhStatus *);
 /* VDDI/VPNL only: same aggregation/ACK engine, with live commanded-reset-low and
  * quiesced-touch checks at admission and before every queued write/trigger.
  * No-op votes also need a valid fence. This does not authorize link/DMA
  * shutdown or prove physical isolation; caller must establish those first.
  * Failure/cancel stops progression, retains partial TCS and last ACKed vote,
  * never undoes an already-triggered transaction. No implicit retry/cleanup. */
 IOReturn requestPanelVote(uint64_t,SweetRail,const SweetRailVote &,
     const SweetPanelSupplyFence &,uint64_t *);
 IOReturn cancelPanelVote(uint64_t,uint64_t);
 /* Same apps-DRV owner, gate and timer as LDO votes. Metadata is lazy/read-only;
  * missing ARC resources do not break the existing four-rail/default binding.
  * Mode 2 permits requests but never automatically acquires a display vote.
  * Caller must lower dependent clock rates before lowering the corner; last
  * withdrawal requires stopping DMA/link and collapsing dependent domains.
  * NoC votes and cold clock/GDSC readiness are separate. */
 IOReturn displayPowerInfo(SweetDisplayPowerInfo *);
 bool isExecutorReady(void) const;
 /* Event-driven waits replacing consumer IOSleep polling loops (leaf fWaitLock). */
 IOReturn waitForExecutorReady(uint32_t timeoutMs, const volatile bool *stopping = NULL);
 IOReturn waitForSlot(uint32_t timeoutMs, const volatile bool *stopping = NULL);
 IOReturn waitForDisplayPower(uint64_t id, uint64_t token, SweetDisplayPowerStatus *out,
     uint32_t timeoutMs, const volatile bool *stopping = NULL);
 IOReturn waitForClockVote(uint64_t id, uint64_t token, SweetClockVoteStatus *out,
     uint32_t timeoutMs, const volatile bool *stopping = NULL);
 IOReturn waitForRegisterBandwidth(uint64_t id, uint64_t token,
     SweetRegisterBandwidthStatus *out, uint32_t timeoutMs,
     const volatile bool *stopping = NULL);
 void notifyWaiters(void);
 IOReturn requestDisplayPower(uint64_t,SweetDisplayCorner,uint64_t *);
 IOReturn requestCxFloor(uint64_t,unsigned,uint64_t *);
 IOReturn copyDisplayPowerStatus(uint64_t,uint64_t,SweetDisplayPowerStatus *);
 IOReturn copyBCMInfo(SweetDisplayBCM,SweetBCMInfo *);
 /* Read-only cmd-db metadata queries (0 hardware writes) for GMU HFI tables. */
 IOReturn copyArcLevelTable(const char *name,SweetArcSupply *out);
 IOReturn copyBcmMetadata(SweetDisplayBCM bcm,SweetBcmMetadata *out);
 IOReturn copyBcmMetadataByName(const char *name,SweetBcmMetadata *out);
 /* C4-01: the command DB's answer for one clock resource, by the name the
  * vendor table knows it under. Gate-serialized like every other metadata call
  * and read-only: no mapping, token or store is involved, and an absent or
  * malformed entry is refused rather than defaulted. */
 IOReturn copyClockResource(const char *,unsigned,SweetRPMhClockDesc *);
 /* C4-02: submit ONE ACTIVE vote for one command address and ask what it was
  * worth. The level must be a declared on-state of that same descriptor (a
  * withdrawal is not a vote whose level is zero, it is C4-03), the address and
  * slave class must be the descriptor's own, and the descriptor can only be
  * built by this page or by the one backend that owns the vote - so no general
  * consumer can address a resource this service was not asked about. Applied
  * means this side's command was triggered and its own completion and fresh IRQ
  * were read back: not another master's vote, not the remote aggregate, and no
  * statement about the rate the clock physically runs at. */
 IOReturn requestClockVote(uint64_t,uint32_t,const SweetRPMhClockDesc &,unsigned,uint64_t *,
  bool *cached=0);
 /* C4-03: give back the ACTIVE vote this service is holding for this client.
  * The caller names the same descriptor the vote was taken with and the
  * descriptor's own off rung; the page refuses when it is not holding a vote
  * for this client, when the address is not the one it holds, or when the rung
  * is not that descriptor's first one. A withdrawal is a command like any
  * other: it is queued, it takes a token, and it is only complete once its own
  * completion and fresh IRQ have been read back. Success says this side's vote
  * is retired - not that the remote aggregate fell, and not that the clock
  * physically stopped. A failure leaves the held record exactly as it was. */
 IOReturn requestClockWithdrawal(uint64_t,uint32_t,const SweetRPMhClockDesc &,unsigned,uint64_t *,
  bool *cached=0);
 /* C4-06: make this channel's transport-confirmation cache unknown.
  *
  * This is the explicit, controlled entry the card asks for and nothing more.
  * It starts a new epoch for this channel, and with it retires the one state a
  * repeat could have been answered from. It deliberately does not touch
  * consumer demand: the held vote, the backend's own holder count and the queue
  * are exactly as they were, and nothing is re-issued or withdrawn on the
  * caller's behalf. What follows is only the ordinary consequence of having
  * nothing confirmed - the next legal request of the same value is admitted and
  * becomes a command with its own token and generation instead of being
  * answered from a state this page can no longer vouch for.
  *
  * It is a software epoch event and not power-collapse recovery. After a real
  * collapse the array, not this page, has forgotten the vote, and re-applying
  * the demand is C8's subject; nothing here may be read as having done that.
  * `why` is the caller's reason and travels into the row, so a ring can tell a
  * diagnostic invalidation from one that observed a loss.
  *
  * A command already in flight when the epoch turns does not become an answer
  * for the new epoch: its completion is still kept as its own outcome, but it
  * is stamped with the epoch it was admitted in and therefore never enters the
  * cache. That is what keeps an old generation from completing a new era. */
 IOReturn invalidateClockCache(const char *why,unsigned *epoch);
 IOReturn copyClockVoteStatus(uint64_t,uint64_t,SweetClockVoteStatus *);
 /* Single-writer named ARC rail proxy floor (e.g. "mss.lvl" for MPSS PAS 4):
  * resolves the ARC cmd-db entry internally, selects the lowest ladder index
  * meeting minRawLevel (or withdraws to 0), and submits through the existing
  * ACTIVE clock-vote TCS without touching the display CX/MX/MMCX chain. */
 IOReturn requestArcFloorByName(uint64_t id,const char *name,unsigned minRawLevel,
     uint64_t *token,bool *cached=NULL);
 /* Single-writer named VRM rail vote for LG G8X WCN3990 (strictly allowlisted to
  * ldoa1/ldoa7/ldoc2/ldoc11; ldoc10 and display rails are explicitly refused). */
 IOReturn requestVrmRailByName(uint64_t id,const char *name,unsigned voltageMv,
     unsigned mode,bool enable,uint64_t *token);
 /* Single-writer named BCM vote for SM8150 IPA v4.1 (strictly allowlisted to
  * IP0/SH5/SH2/SN15/SN3/SN11/SN1/SN0/SH0/MC0/ACV; CN0 uses requestRegisterBandwidth). */
 IOReturn requestBcmVoteByName(uint64_t id,const char *name,uint32_t voteX,
     uint32_t voteY,bool enable,uint64_t *token);
 /* CN0 config path uses apps RSC; pixel data must use display RSC instead.
  * Same client/gate/completion engine. Bytes/sec, no raw BCM bitfields. */
 IOReturn requestRegisterBandwidth(uint64_t,uint64_t,uint64_t *);
 IOReturn copyRegisterBandwidthStatus(uint64_t,uint64_t,SweetRegisterBandwidthStatus *);
 /* C3-07: one answer for every kind of transaction, keyed by the identity the
  * caller already holds rather than by which row stores it. A waiting request
  * answers Pending with generation 0; a dispatched one answers Pending with
  * the generation the array is being told about; a retired one answers from
  * this service's own record, so a caller whose request is already over still
  * gets its own outcome instead of whatever the client row holds now. A
  * generation that does not match that record, and a token nobody was given,
  * are refused with NotFound rather than answered - never with a different
  * attempt's result. The verdict says which of Pending/Complete/Failed/
  * Uncertain applies; Uncertain is the outcome that forbids treating the
  * transaction as confirmed. */
 IOReturn copyTransactionStatus(uint64_t,uint64_t,uint64_t,SweetTransactionStatus *);
 /* The channel's damage marker, for a caller that wants to know whether this
  * service is still willing to touch the array at all: the TCS that may still
  * be executing (when there is one), the result that damaged it, and how many
  * submissions have been refused because of it. Nothing here is a request to
  * recover; there is no recovery path. */
 void quarantineInfo(unsigned *,IOReturn *,unsigned *);
 /* C3-06: withdraw one request that is still waiting, by the token the caller
  * already holds. A request that has been triggered is not cancellable here and
  * is refused instead: its storage and its TCS slot belong to the provider,
  * which finalizes or isolates it. Cancelling never sends a compensating vote,
  * never touches another client's ledger, and never frees in-flight storage.
  * Attached clients are also detached only after their waiting requests have
  * been withdrawn this way, so no record can be dispatched against a slot that
  * the exit has already released. */
 IOReturn cancelRequest(uint64_t,uint64_t);
 /* Drop this client's own CN0 vote from the ledger. Refused when this client is
  * what holds the acknowledged aggregate up, because lowering the array from
  * there is a new transaction and therefore the caller's explicit vote - not a
  * side effect of a withdrawal. Answered with the previous and resulting
  * aggregate so a caller can report what the hardware is still being told. */
 IOReturn withdrawRegisterBandwidth(uint64_t,uint64_t *,uint64_t *);
};

/* Matching only retain/withdraw + queues owner event. stop outside owner gate.
 * Actual attach/metadata/votes run on the consumer workloop. */
class SweetRPMhClient : public OSObject {
 OSDeclareDefaultStructors(SweetRPMhClient);
 IOLock *fLock;
 IOWorkLoop *fLoop;
 IOInterruptEventSource *fEvent;
 IONotifier *fMatched, *fTerminated;
 SweetRPMh *fBackend;
 OSObject *fOwner;
 void (*fChanged)(OSObject *);
 bool fStopping, fEventAdded;
 static bool matched(void *,void *,IOService *,IONotifier *);
 static bool terminated(void *,void *,IOService *,IONotifier *);
 static void changed(OSObject *,IOInterruptEventSource *,int);
public:
 static SweetRPMhClient *withOwner(OSObject *,IOWorkLoop *,void (*)(OSObject *));
 bool watch(void);
 SweetRPMh *copyBackend(void);
 void stop(void);
 void free(void) APPLE_KEXT_OVERRIDE;
};
#endif
#endif
