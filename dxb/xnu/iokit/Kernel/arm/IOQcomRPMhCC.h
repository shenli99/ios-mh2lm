/* SM8150 RPMhCC backend: C4-01's registration, C4-02's single ACTIVE vote,
 * C4-03's retirement of that same vote.
 *
 * Contract of this candidate, in one place:
 *  - It registers one votable clock resource and the facts the vendor tree
 *    declares for it: the command-DB name, the ARC slave class, the level
 *    encodings for on and off, and the fixed rate clk-rpmh's table carries.
 *    No register is read, because an RPMh clock has no configuration register
 *    the AP can read back: the AP writes a command array and the aggregate
 *    state stays with the always-on controller.
 *  - The rate it publishes is a declared table property, labelled as such in
 *    every row (rate-source=declared, readback=none). It is not a measurement,
 *    and nothing here may present it as one. QueryConfig is not claimed,
 *    because it describes a register decode that does not exist for this kind;
 *    the capabilities are QueryRate plus, from C4-02 on, Enable.
 *  - Three sources must agree before anything is published: the node's own
 *    sweet,rpmhcc-clock-name/-class, this file's transcription of the vendor
 *    table, and the command-DB entry SweetRPMh answers with for that name.
 *    Each disagreement has its own refusal and no clock is published, so a
 *    tree naming a resource this image cannot vote for fails visibly instead
 *    of registering a plausible-looking descriptor.
 *  - This backend takes no TCS slot and no mapping of its own: the RPMh block
 *    keeps its single writer, its queue and its command-DB page. It asks the
 *    owner, through the owner's gate, what one named entry says, and it hands
 *    that owner one command to write when a vote is submitted. registerWrites()
 *    stays the base class's structural zero because the stores belong to the
 *    channel rather than to a register this backend owns: a vote's progress is
 *    counted by the channel as token and generation, not by this file.
 *  - The resource is declared pinned: an ARC vote is cast with the SLEEP mask
 *    on, so the clock is inherited/critical and never a consumer-controlled
 *    on/off switch. inheritedOn stays false because no register was read;
 *    claiming otherwise would turn the absence of a readback into an
 *    observation.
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
/* The one resource this card registers. A second resource is a different card:
 * resolving more rows here would publish votes nobody has asked for. */
enum : uint32_t { kIOQcomRpmXoLocalID=1 };
enum : unsigned { kIOQcomRpmClockCount=1,
 kIOQcomRpmBackendWaitTries=200, kIOQcomRpmBackendWaitMs=5 };
/* One vote's bounded wait for the channel. The channel answers within its own
 * 100 ms transaction deadline or names a failure, so 200 polls of 3 ms cover a
 * queued vote twice over without pretending to be a longer deadline than the
 * channel itself uses. Every poll re-reads the state; Pending is never turned
 * into Complete by the passage of time. */
enum : unsigned { kIOQcomRpmVoteWaitTries=200, kIOQcomRpmVoteWaitMs=3 };
/* Declared, not measured: bi_tcxo's rate in the vendor clock table. */
enum : uint64_t { kIOQcomRpmXoHz=19200000ULL };

/* One row of the vendor table, transcribed from the lineage tree's clk-rpmh.c
 * and its sm8150 clock table. onValue/offValue are the ARC level fields the
 * command carries for on and off; declaredHz is clk_hw.rate. */
struct IOQcomRpmClock {
	const char *name;           /* command-DB key, at most eight bytes */
	unsigned slave;             /* ARC class: the command address' top byte */
	uint32_t onValue, offValue;
	uint64_t declaredHz;
	bool pinned;
};

class IOQcomRPMhCC : public IOQcomClockController {
	OSDeclareDefaultStructors(IOQcomRPMhCC);
	const IOQcomRpmClock *fVendor;
	SweetRPMhClockDesc fDesc;   /* the DB's answer, friend-gated to this class */
	SweetRPMh *fBackend;        /* the page's owner, retained while registered */
	char fClockName[9];
	unsigned fClockClass;
	/* C4-02: the channel identity this backend votes under, and this side's
	 * record of what its last vote was worth. fApplied is that record and only
	 * that: it says the AP's own command was triggered and acknowledged, never
	 * that the clock physically runs at the rate the table declares. */
	uint64_t fVoteClient, fVoteToken, fVoteGeneration;
	uint32_t fAppliedLevel;
	bool fApplied;
	bool fResolved, fRegistered;
	bool validateProperties(IOService *);
	const IOQcomRpmClock *vendorEntry(const char *);
	SweetRPMh *copyBackend(void);
	IOReturn resolveResources(void);
	void releaseResources(void);
	void publishClocks(void);
public:
	uint32_t clockControllerID(void) const APPLE_KEXT_OVERRIDE;
	IOReturn copyClockInfo(uint32_t localID,IOQcomClockInfo *info) APPLE_KEXT_OVERRIDE;
	IOReturn enableClock(uint32_t localID,uint64_t token) APPLE_KEXT_OVERRIDE;
	IOReturn disableClock(uint32_t localID,uint64_t token) APPLE_KEXT_OVERRIDE;
	IOReturn copyClockState(uint32_t localID,IOQcomClockState *state) APPLE_KEXT_OVERRIDE;
	bool copyClockName(uint32_t localID,char *buffer,unsigned size) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* IOQCOM_RPMHCC_H */