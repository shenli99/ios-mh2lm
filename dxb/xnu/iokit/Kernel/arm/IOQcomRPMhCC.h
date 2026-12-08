/* SM8150 RPMhCC backend: C4-01's registration, C4-02's single ACTIVE vote,
 * C4-03's retirement of that same vote, C4-04's second name for one resource.
 *
 * Contract of this candidate, in one place:
 *  - It registers the votable clock resources the vendor tree declares and the
 *    facts that table carries for them: the command-DB name, the ARC slave
 *    class, the level encodings for on and off, and the fixed rate. No register
 *    is read, because an RPMh clock has no configuration register the AP can
 *    read back: the AP writes a command array and the aggregate state stays
 *    with the always-on controller.
 *  - The rate it publishes is a declared table property, labelled as such in
 *    every row (rate-source=declared, readback=none). It is not a measurement,
 *    and nothing here may present it as one. QueryConfig is not claimed,
 *    because it describes a register decode that does not exist for this kind;
 *    the capabilities are QueryRate plus, from C4-02 on, Enable.
 *  - Three sources must agree before anything is published: the node's own
 *    sweet,rpmhcc-clock-name/-class (and, from C4-04, -alias-name), this file's
 *    transcription of the vendor table, and the command-DB entry SweetRPMh
 *    answers with for that name. Each disagreement has its own refusal and no
 *    clock is published, so a tree naming a resource this image cannot vote for
 *    fails visibly instead of registering a plausible-looking descriptor.
 *  - This backend takes no TCS slot and no mapping of its own: the RPMh block
 *    keeps its single writer, its queue and its command-DB page. It asks the
 *    owner, through the owner's gate, what one named entry says, and it hands
 *    that owner one command to write when a vote is submitted. registerWrites()
 *    stays the base class's structural zero because the stores belong to the
 *    channel rather than to a register this backend owns: a vote's progress is
 *    counted by the channel as token and generation, not by this file.
 *  - The resource is declared pinned: it is the always-on reference, so it is
 *    inherited/critical and never a consumer-controlled on/off switch. From
 *    C4-04 both names carry that fact, because it belongs to the resource the
 *    two names denote and not to one name's state mask. inheritedOn stays false
 *    because no register was read; claiming otherwise would turn the absence of
 *    a readback into an observation.
 *  - enableClock is overridden and advertised: it encodes the resource's own
 *    on-state, submits exactly one command, and reports success only once the
 *    channel's completion echoes that same address and level back. Applied
 *    means this side's command completed; the remote aggregate, any other
 *    master's vote and the rate the clock physically runs at are unverified.
 *  - disableClock is overridden and advertised from C4-03 on, and what it does
 *    is narrower than its name: it retires the ACTIVE vote this backend is
 *    recorded as holding, by submitting one more command that carries the
 *    descriptor's declared off rung. It is not a request for the clock to stop
 *    and never claims one - the same address, the same word order, the same
 *    completion judgement as the vote, so the only new thing on the wire is
 *    which rung travels in the data word. A withdrawal with no applied vote is
 *    refused before it reaches the channel (no-held-vote), and a failed or
 *    uncertain one leaves the held record standing so the next attempt asks the
 *    same question instead of assuming the ledger is clear.
 *  - From C4-04 on, two names are published for one resource. The vendor tree
 *    defines such a pair in one stroke (clk-rpmh.c:96-131): both entries share
 *    res_name, en_offset, on/off values, rsc and rate, differ only in
 *    valid_state_mask, and each names the other as its peer. For this resource
 *    the plain name declares wake|active|sleep and the AO name wake|active, so
 *    the pair's entire difference is whether the sleep state is raised as well.
 *    This implementation votes the ACTIVE state only; the difference is carried
 *    in the declaration row and never turned into a vote, because there is no
 *    sleep command here to write.
 *  - Aggregation therefore belongs in this file rather than in the provider's
 *    C1-05 ledger: that ledger is keyed by (controller, localID), and the fact
 *    this card is about is that two localIDs denote one resource - a fact above
 *    that key. Each alias carries its own ACTIVE demand count; the resource
 *    casts a command when the total goes 0->1 and retires it when the total
 *    returns to 0. A second holder adds a count and touches nothing; a
 *    withdrawal that leaves another holder standing is a success that casts
 *    nothing. That is what the reference implementation does when the peer's
 *    state bit is already set: clk-rpmh.c:176-237 sends only the bits whose
 *    aggregate changed, so the second holder's prepare finds nothing to write.
 *  - setRate and reset are neither overridden nor advertised: each would need a
 *    lever this backend does not have, and handle admission refuses them with
 *    capability-absent rather than an Unsupported that could be mistaken for a
 *    hardware answer.
 *  - No parent, access dependency or supply domain is declared. The rate is
 *    the resource's own declared property rather than something derived from
 *    a parent, and reading the command DB needs no controller to be up. A
 *    parentless descriptor is admissible by construction, so an empty parent
 *    table here means "none declared", never "unknown". */
#ifndef IOQCOM_RPMHCC_H
#define IOQCOM_RPMHCC_H

#include "IOQcomClock.h"
#include "SweetRPMh.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

/* The ADT ABI of this node: the same pair of properties sweet,gcc and
 * sweet,dispcc carry, and the same refusal when either is missing. */
enum : uint32_t { kIOQcomRpmAbi=1, kIOQcomRpmVariantSm8150=0x8150 };
/* The resource this candidate registers, and, from C4-04, the second name the
 * vendor tree gives that same resource. localID 1 is the name C4-01..C4-03
 * established and stays first: a tree that declares only the plain name is a
 * different card, not a quiet downgrade. */
enum : uint32_t { kIOQcomRpmXoLocalID=1, kIOQcomRpmXoAliasLocalID=2 };
enum : unsigned { kIOQcomRpmClockCount=2, kIOQcomRpmNameMax=10,
 kIOQcomRpmSleepSlots=8, kIOQcomRpmWakeSlots=8,
 kIOQcomRpmBackendWaitTries=200, kIOQcomRpmBackendWaitMs=5 };
/* One vote's bounded wait for the channel. The channel answers within its own
 * 100 ms transaction deadline or names a failure, so 200 polls of 3 ms cover a
 * queued vote twice over without pretending to be a longer deadline than the
 * channel itself uses. Every poll re-reads the state; Pending is never turned
 * into Complete by the passage of time. */
enum : unsigned { kIOQcomRpmVoteWaitTries=200, kIOQcomRpmVoteWaitMs=3 };
/* Declared, not measured: bi_tcxo's rate in the vendor clock table. */
enum : uint64_t { kIOQcomRpmXoHz=19200000ULL };

/* The RPMh states a vendor entry declares it can vote for (clk-rpmh.c:33-41).
 * Only Active is implemented here; the others exist so the declaration row can
 * say which ones this pair does not raise, instead of leaving the difference
 * between the two names unstated. */
enum : uint32_t { kIOQcomRpmStateActive=1u<<0, kIOQcomRpmStateWakeOnly=1u<<1,
 kIOQcomRpmStateSleep=1u<<2 };

/* One row of the vendor table, transcribed from the lineage tree's clk-rpmh.c
 * and its sm8150 clock table. dbName is the command-DB key both aliases of one
 * resource carry - the same string for both, which is what makes them aliases
 * rather than two resources. onValue/offValue are the ARC level fields the
 * command carries for on and off; declaredHz is clk_hw.rate; states is that
 * entry's valid_state_mask. */
struct IOQcomRpmClock {
	const char *name;           /* the name this row is published under */
	const char *dbName;         /* command-DB key, at most eight bytes */
	unsigned slave;             /* ARC class: the command address' top byte */
	uint32_t onValue, offValue;
	uint64_t declaredHz;
	bool pinned;
	uint32_t states;
};

/* One published name over that resource. The DB answer is resolved once per
 * resource and shared, so two aliases cannot disagree about the address they
 * vote on; what is per-name is the demand count, which is the whole point. */
struct IOQcomRpmAlias {
	const IOQcomRpmClock *vendor;
	uint32_t localID;           /* the node's published id for this name */
	bool held;                  /* this name currently demands the resource */
	uint64_t token;             /* the handle whose demand it is, 0 = none */
	bool resolved;
};

/* C8-01: one software SLEEP demand holder on a SLEEP-capable RPMh alias. */
struct IOQcomRpmSleepHolder {
	bool active;
	uint32_t localID;
	uint64_t token;
	uint32_t level;
};

/* C8-02: one software WAKE demand holder on a WAKE-capable RPMh alias. */
struct IOQcomRpmWakeHolder {
	bool active;
	uint32_t localID;
	uint64_t token;
	uint32_t level;
};

class IOQcomRPMhCC : public IOQcomClockController {
	OSDeclareDefaultStructors(IOQcomRPMhCC);
	IOQcomRpmAlias fAlias[kIOQcomRpmClockCount];
	SweetRPMhClockDesc fDesc;   /* the DB's answer, friend-gated to this class */
	SweetRPMh *fBackend;        /* the page's owner, retained while registered */
	char fClockName[kIOQcomRpmNameMax];
	char fAliasName[kIOQcomRpmNameMax];
	unsigned fClockClass;
	/* C4-02: the channel identity this backend votes under, and this side's
	 * record of what its last vote was worth. fApplied is that record and only
	 * that: it says the AP's own command was triggered and acknowledged, never
	 * that the clock physically runs at the rate the table declares. From C4-04
	 * it is the resource's record, not one name's: one vote serves every alias
	 * holding the resource. */
	uint64_t fVoteClient, fVoteToken, fVoteGeneration;
	uint32_t fAppliedLevel;
	bool fApplied;
	bool fResolved, fRegistered;
	/* C8-01: software-only SLEEP demand state-set ledger, strictly decoupled
	 * from ACTIVE votes and transport confirmation. Never written to hardware
	 * or flushed to TCS in C8-01. */
	IOQcomRpmSleepHolder fSleepHolders[kIOQcomRpmSleepSlots];
	uint32_t fSleepDesiredLevel;
	bool fSleepConfirmedValid;
	uint32_t fSleepConfirmedLevel;
	bool fSleepDirty;
	uint32_t fSleepRevisions;
	void resetSleepState(void);
	uint32_t sleepHolderCount(void) const;
	int findSleepHolder(uint32_t localID,uint64_t token) const;
	void recomputeSleepAggregate(uint32_t offValue);
	void fillSleepState(int aliasIdx,uint64_t token,IOQcomClockSleepState *out) const;
	/* C8-02: software-only WAKE demand state-set ledger with explicit
	 * kIOQcomWakePolicyActiveFloor policy owned strictly by IOQcomRPMhCC.
	 * Never writes TCS hardware and never mutates ACTIVE or SLEEP ledgers. */
	IOQcomRpmWakeHolder fWakeHolders[kIOQcomRpmWakeSlots];
	uint32_t fWakeExplicitDesiredLevel;
	uint32_t fWakeDesiredLevel;
	bool fWakeConfirmedValid;
	uint32_t fWakeConfirmedLevel;
	bool fWakeDirty;
	uint32_t fWakeRevisions;
	void resetWakeState(void);
	uint32_t wakeHolderCount(void) const;
	int findWakeHolder(uint32_t localID,uint64_t token) const;
	int findWakeTokenConflict(uint32_t localID,uint64_t token) const;
	void recomputeWakeAggregate(uint32_t onValue,uint32_t offValue);
	void fillWakeState(int aliasIdx,uint64_t token,IOQcomClockWakeState *out) const;
	/* C8-04: IOKit Power Plane attachment state for IOQcomRPMhCC alone.
	 * Leaf lock fPmLock guards only the small PM metadata fields below and is
	 * NEVER held across PMinit/joinPMtree/registerPowerDriver/PMstop, Registry
	 * walks, or calls into SweetRPMh/IOQcomClockProvider. */
	IOLock *fPmLock;
	IOService *fPmProvider;
	uint32_t fPmAttachState;
	uint32_t fPmCurrentState;
	uint32_t fPmOnCallbacks;
	uint32_t fPmRefusedTransitions;
	IOReturn fPmLastRefusal;
	bool fPmInitialized;
	bool fPmJoined;
	bool fPmRegistered;
	bool fPmStopping;
	bool attachPowerPlane(IOService *provider);
	void detachPowerPlane(void);
	bool probePowerParent(char *nameBuf,unsigned nameSize) const;
	void fillPmState(IOQcomClockPmState *out) const;
	/* C5-11: asynchronous CX power-corner bridge over SweetRPMh's C4-08 ARC
	 * chain, registered with IOQcomClockProvider while this backend is active. */
	IOQcomPowerCornerProvider *fCornerBridge;
	bool validateProperties(IOService *);
	const IOQcomRpmClock *vendorEntry(const char *);
	SweetRPMh *copyBackend(void);
	IOReturn resolveResources(void);
	void releaseResources(void);
	void publishClocks(void);
	int aliasIndex(uint32_t localID) const;
	bool otherHeld(int index) const;
	uint32_t activeHolders(void) const;
	void aggregateRow(unsigned,const char *,const char *,const char *) const;
public:
	uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE;
	IOReturn copyClockInfo(uint32_t localID,IOQcomClockInfo *info) APPLE_KEXT_OVERRIDE;
	IOReturn enableClock(uint32_t localID,uint64_t token) APPLE_KEXT_OVERRIDE;
	IOReturn disableClock(uint32_t localID,uint64_t token) APPLE_KEXT_OVERRIDE;
	/* C4-06: this backend owns no cache of its own - the confirmed state lives in
	 * the channel - so this forwards one explicit invalidation to it and reports
	 * the epoch the channel is now in. The holder counts this backend keeps are
	 * demand and are deliberately left alone: the resource is still voted for by
	 * these names, and re-casting that vote would be a decision this call does
	 * not make. */
	IOReturn invalidateCache(unsigned *epoch) APPLE_KEXT_OVERRIDE;
	/* C8-01: software-only SLEEP state-set demand mutation and query.
	 * Supported on aliases carrying kIOQcomRpmStateSleep (xo.lvl); refused
	 * with Unsupported on active-only aliases (xo.lvl.ao). Zero hardware writes,
	 * zero ACTIVE triggers, zero TCS programming. */
	IOReturn setSleepDemand(uint32_t localID,uint64_t token,bool demand,
	 IOQcomClockSleepState *state) APPLE_KEXT_OVERRIDE;
	IOReturn copySleepState(uint32_t localID,uint64_t token,
	 IOQcomClockSleepState *state) APPLE_KEXT_OVERRIDE;
	/* C8-02: software-only WAKE state-set demand mutation and query.
	 * Supported on both xo.lvl and xo.lvl.ao (both carry kIOQcomRpmStateWakeOnly),
	 * enforces kIOQcomWakePolicyActiveFloor and cross-alias/level overwrite
	 * refusal, with zero TCS writes and zero ACTIVE/SLEEP side effects. */
	IOReturn setWakeDemand(uint32_t localID,uint64_t token,bool demand,
	 uint32_t requestedLevel,IOQcomClockWakeState *state) APPLE_KEXT_OVERRIDE;
	IOReturn copyWakeState(uint32_t localID,uint64_t token,
	 IOQcomClockWakeState *state) APPLE_KEXT_OVERRIDE;
	/* C8-04: IOKit Power Plane inspection, controlled transition check,
	 * late-parent retry, and real IOKit PM callbacks (zero cross-provider lock). */
	IOReturn copyPmState(IOQcomClockPmState *state) APPLE_KEXT_OVERRIDE;
	IOReturn requestPmTransition(uint32_t targetState,
	 IOQcomClockPmState *state) APPLE_KEXT_OVERRIDE;
	bool retryPowerPlaneAttach(void);
	IOReturn setPowerState(unsigned long powerStateOrdinal,
	 IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities,
	 unsigned long stateNumber,IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities,
	 unsigned long stateNumber,IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider,IOOptionBits options) APPLE_KEXT_OVERRIDE;
	IOReturn copyClockState(uint32_t localID,IOQcomClockState *state) APPLE_KEXT_OVERRIDE;
	bool copyClockName(uint32_t localID,char *buffer,unsigned size) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* IOQCOM_RPMHCC_H */