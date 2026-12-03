/* SM8150 RPMhCC backend: the C4-01 registration candidate.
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
 *    and nothing here may present it as one. That is also why QueryRate is the
 *    only capability claimed: QueryConfig describes a register decode that
 *    does not exist for this kind.
 *  - Three sources must agree before anything is published: the node's own
 *    sweet,rpmhcc-clock-name/-class, this file's transcription of the vendor
 *    table, and the command-DB entry SweetRPMh answers with for that name.
 *    Each disagreement has its own refusal and no clock is published, so a
 *    tree naming a resource this image cannot vote for fails visibly instead
 *    of registering a plausible-looking descriptor.
 *  - This backend takes no channel, no TCS slot and no mapping: the RPMh block
 *    keeps its single writer, its queue and its command-DB page. The only
 *    thing it does with that page is ask its owner, through the owner's gate,
 *    what one named entry says. registerWrites() stays the base class's
 *    structural zero because this translation unit contains no store at all.
 *  - The resource is declared pinned: an ARC vote is cast with the SLEEP mask
 *    on, so the clock is inherited/critical and never a disable candidate.
 *    inheritedOn stays false because no register was read; claiming otherwise
 *    would turn the absence of a readback into an observation.
 *  - enableClock/disableClock/setRate/reset are neither overridden nor
 *    advertised: submitting a vote is C4-02's card, and handle admission
 *    refuses each of them with capability-absent rather than an Unsupported
 *    that could be mistaken for a hardware answer.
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
	IOReturn copyClockState(uint32_t localID,IOQcomClockState *state) APPLE_KEXT_OVERRIDE;
	bool copyClockName(uint32_t localID,char *buffer,unsigned size) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* IOQCOM_RPMHCC_H */