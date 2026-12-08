/* SM8150 unified clock entry (clock plan C1) and its controller contract.
 * Read-only first candidate: registration, bindings, descriptors and
 * configuration queries. Every hardware operation returns Unsupported; no
 * controller in this candidate has a register write path at all. */
#ifndef IOQCOM_CLOCK_H
#define IOQCOM_CLOCK_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "SweetClockLeaseDoor.h"

enum IOQcomClockControllerID : uint32_t { kIOQcomCCNone=0, kIOQcomCCGCC=1, kIOQcomCCDispCC=2,
 kIOQcomCCRPMh=3, kIOQcomCCDiagnostic=7, kIOQcomCCMax=8 };
enum IOQcomClockKind : uint32_t { kIOQcomClockBranch=1, kIOQcomClockRCG=2,
 kIOQcomClockVote=3 };
/* Halt semantics differ by branch type; HALT_DELAY CLK_OFF is not evidence.
 * kIOQcomHaltNone is the vote kind's answer: an RPMh clock has no halt bit at
 * all, so "not checkable" and "not delayed" would both be wrong readings. */
enum IOQcomClockHalt : uint32_t { kIOQcomHaltNone=0, kIOQcomHaltCheck=1,
 kIOQcomHaltDelay=2 };
enum IOQcomClockCap : uint32_t { kIOQcomCapQueryConfig=1u<<0, kIOQcomCapQueryRate=1u<<1,
 kIOQcomCapEnable=1u<<8, kIOQcomCapDisable=1u<<9, kIOQcomCapSetRate=1u<<10, kIOQcomCapReset=1u<<11 };
/* Parent identity: a local clock, a fixed source or unknown. Never a request. */
enum IOQcomClockSource : uint32_t { kIOQcomSourceNone=0, kIOQcomSourceLocal=1, kIOQcomSourceXO=2,
 kIOQcomSourceXODiv4=3, kIOQcomSourceGPLL0Main=4, kIOQcomSourceGPLL0Even=5, kIOQcomSourceUnknown=6 };
enum IOQcomClockDomain : uint32_t { kIOQcomDomainCX=1 };
/* C1-04 admission verdict. Reasons are diagnostic facts, not error strings. */
enum IOQcomClockDep : uint32_t { kIOQcomDepReady=0, kIOQcomDepControllerAbsent=1,
 kIOQcomDepParentController=2, kIOQcomDepParentClock=3, kIOQcomDepCycle=4,
 kIOQcomDepDomain=5, kIOQcomDepAccess=6, kIOQcomDepUnknownParent=7,
 kIOQcomDepMalformed=8, kIOQcomDepDepth=9 };
/* kIOQcomBindingMax is how many (controller, local ID) pairs one consumer may
 * declare, and it must cover a full walk: the diagnostic listing builds one
 * table for every registered clock and would otherwise hand the parser a
 * table it rejects. */
enum : unsigned { kIOQcomMaxParents=4, kIOQcomCornerCount=3, kIOQcomBindingMax=16,
 kIOQcomMaxDependencyDepth=8, kIOQcomWalkMax=16, kIOQcomDomainMax=4, kIOQcomPllMax=4 };

struct IOQcomClockParent { uint32_t source, controller, localID; };
/* C1-04 descriptor: declared facts only. Nothing here powers or votes. */
struct IOQcomClockInfo {
 uint32_t controller, localID, kind, halt, capabilities;
 IOQcomClockParent possible[kIOQcomMaxParents]; unsigned possibleCount;
 uint32_t accessDeps;        /* register-access prerequisites; 0 = controller always accessible */
 uint32_t domain;            /* required supply domain for the output */
 uint64_t cornerMaxHz[kIOQcomCornerCount]; /* MIN/LOWER/LOW rate ceilings, 0 = none declared */
 bool pinned;                /* inherited/critical: never a disable candidate */
 bool inheritedOn;           /* enable bit observed at controller start */
 /* C4-04: the other local ID this clock shares its conversion with, or 0. Two
  * published names over one hardware resource are two demands and one command;
  * a consumer that wants to prove the sharing needs to be told the partner,
  * because nothing in the descriptor of either name says so. The provider does
  * not pair them itself - it is told. */
 uint32_t sharedWith;
};
/* C1-05 demand ledger. It records what consumers asked for, what the provider
 * still owes them and what the hardware confirmed; it is demand accounting, not
 * a rate formula and not a second copy of any controller's state. One hardware
 * transition serves every holder of a resource: the second acquire only raises
 * the holder count and never re-issues the transition. A token belongs to the
 * registration generation it was granted under, so a token from a withdrawn
 * controller is refused rather than applied to a replacement. */
enum : unsigned { kIOQcomLedgerEntries=8, kIOQcomLedgerHolders=4 };
enum : uint32_t { kIOQcomLedgerDesired=1u<<0, kIOQcomLedgerPending=1u<<1,
 kIOQcomLedgerConfirmed=1u<<2 };
struct IOQcomClockLedgerState {
	uint32_t controller, localID;   /* resource identity: never a rate, never a name */
	uint32_t token;                 /* the token this view was asked about, 0 = aggregate */
	uint32_t holders;               /* distinct consumers currently holding it */
	uint32_t desired, pending, confirmed; /* logical demand, in-flight work, hardware verdict */
	uint64_t generation;            /* registration generation of the resource */
	uint64_t transitions;           /* accepted logical transitions, not writes */
	uint64_t confirmations;         /* transitions the hardware verdict closed */
};
/* C2-02 query: configured (decoded) state, never a measured rate. */
struct IOQcomClockState {
 uint32_t raw[2];            /* branch: CBCR; RCG: CMD, CFG */
 bool enableBit, clockOffBit, haltTrusted, rootOff, updatePending;
 IOQcomClockParent selected;
 uint64_t configuredHz;      /* 0 with rateKnown=false when the parent rate is untrusted */
 bool rateKnown;
 unsigned divX2;             /* RCG half-integer divider times two */
};

/* C5-04: one rate change and the register words it moved. The two frequencies
 * here are recomputed from the words that were read back, never copied out of
 * the request, so a caller that asks for a rate and gets the same number twice
 * still has to look at `fromHz`/`toHz` to know what the divider actually does.
 * `changed` is that comparison; `completed` says the owner reached its own
 * completion test and the read-back belonged to the value it wrote. A refusal
 * leaves `stores` at zero and `detail` names the gate that said no. `detail` is
 * a static string owned by the code that set it. */
struct IOQcomClockRate {
	uint64_t requestedHz;       /* what the caller asked for */
	uint64_t fromHz, toHz;      /* derived from the fields, 0 when the parent rate is untrusted */
	uint32_t beforeCmd, beforeCfg, afterCmd, afterCfg;
	uint32_t fromDiv, toDiv;    /* raw divider field values, not the derivation */
	/* C5-05: the parent is part of the request, not of the background. A caller
	 * that leaves this at None inherits the selector the boot arrived on (the
	 * C5-04 request); naming a source asks the owner to resolve that identity
	 * through its own parent map, so a source the row does not carry, or one
	 * whose rate this tree cannot price, is refused before the field is written.
	 * The row then prints both ends of the selector, because a card that moved
	 * the mux has to be able to be read as having moved it. */
	uint32_t parentSource;      /* in: wanted source, None = the arrived one; out: the one used */
	uint32_t fromSel, toSel;    /* raw SRC_SEL field values, never the parent identity */
	uint32_t stores, polls, loads;
	bool changed, completed;
	const char *detail;
};

/* C5-10: shared rate constraint arbitration (min/max/exact) and deterministic
 * zero-write conflict rejection. Multiple consumers may hold active bounds on
 * one clock; the provider intersects all active constraints and verifies shared-
 * parent authorization before touching hardware. Any conflict leaves prior
 * constraints and hardware encoding untouched (`stores=0`, `polls=0`). */
enum IOQcomRateConstraintMode : uint32_t {
 kIOQcomRateConstraintRange=1,
 kIOQcomRateConstraintExact=2
};
enum : unsigned { kIOQcomRateEntries=8, kIOQcomRateHolders=4 };
struct IOQcomRateConstraint {
 uint32_t mode;              /* kIOQcomRateConstraintRange or Exact */
 uint64_t minHz;             /* inclusive lower bound (>0) */
 uint64_t maxHz;             /* inclusive upper bound (>=minHz; ==minHz for Exact) */
 uint32_t parentSource;      /* kIOQcomSourceNone = keep arrived/active parent */
 bool allowParentChange;     /* explicit opt-in for shared parent/mux change */
};
struct IOQcomRateArbitration {
 uint32_t token;             /* assigned/updated token; 0 when new request refused */
 uint32_t activeHolders;     /* active constraint holders on this clock after call */
 uint64_t effectiveMinHz;    /* intersected lower bound across active holders */
 uint64_t effectiveMaxHz;    /* intersected upper bound across active holders */
 uint64_t arrivedHz;         /* hardware rate before arbitration (0 on pre-read refusal) */
 uint64_t resolvedHz;        /* hardware rate after arbitration (unchanged on refusal) */
 uint32_t parentSource;      /* active/resolved parent source */
 uint32_t stores, polls;     /* hardware writes & polls performed (always 0 on refusal) */
 bool changed;               /* true iff hardware encoding moved */
 bool applied;               /* true iff constraint committed and hardware satisfied */
 const char *stage;          /* "constraints", "arbitration", or "no-write-rejection" */
 const char *detail;         /* static reason word */
};

/* C5-11: semantic corner levels matching IOQcomClockInfo::cornerMaxHz[]
 * (index 0 = MIN_SVS, 1 = LOW_SVS, 2 = SVS) plus Off = 0. Never millivolts and
 * never raw ARC DB indices. */
enum IOQcomCornerLevel : uint32_t {
 kIOQcomCornerOff=0,
 kIOQcomCornerMinSVS=1,
 kIOQcomCornerLowSVS=2,
 kIOQcomCornerSVS=3,
 kIOQcomCornerNominal=4,
 kIOQcomCornerTurbo=5
};
enum IOQcomPowerCornerState : uint32_t {
 kIOQcomPowerIdle=0,
 kIOQcomPowerPending=1,
 kIOQcomPowerComplete=2,
 kIOQcomPowerFailed=3,
 kIOQcomPowerUncertain=4
};
struct IOQcomPowerCornerStatus {
 uint64_t token;
 uint32_t domain;            /* kIOQcomDomainCX */
 uint32_t corner;            /* IOQcomCornerLevel */
 uint32_t ownCorner;         /* C5-12: corner this consumer itself asked for */
 uint32_t aggregateCorner;   /* C5-12: shared aggregate corner across all consumers */
 uint32_t state;             /* IOQcomPowerCornerState */
 IOReturn result;
 uint32_t appliedLevel;      /* raw DB level confirmed for domain */
 bool confirmed, uncertain;
 bool aggregateRetained;     /* C5-12: true if another consumer kept aggregate > ownCorner */
};
/* Abstract asynchronous power-corner provider registered with IOQcomClockProvider.
 * Never invoked under IOQcomClockProvider::fLock (no cross-provider lock wait). */
class IOQcomPowerCornerProvider : public OSObject {
 OSDeclareAbstractStructors(IOQcomPowerCornerProvider);
public:
 virtual uint32_t powerDomainID(void) const=0;
 virtual bool supportsCorner(uint32_t corner) const=0;
 virtual IOReturn requestCorner(uint32_t corner,uint64_t *token)=0;
 virtual IOReturn copyCornerStatus(uint64_t token,IOQcomPowerCornerStatus *status)=0;
 /* C5-12: downward corner-lowering and optional shared peer vote retention. */
 virtual bool supportsLowerCorner(uint32_t corner) const;
 virtual IOReturn lowerCorner(uint32_t corner,uint64_t *token);
 virtual IOReturn retainSharedPeerCorner(uint32_t corner,uint64_t *token);
};
enum IOQcomRateScaleState : uint32_t {
 kIOQcomScaleIdle=0,
 kIOQcomScaleWaitingPower=1,
 kIOQcomScaleComplete=2,
 kIOQcomScaleFailed=3
};
struct IOQcomRateScaleOp {
 uint32_t controller, localID, domain, parentSource;
 uint64_t fromHz, toHz, resolvedHz;
 uint32_t fromCorner, toCorner;
 uint32_t state;             /* IOQcomRateScaleState */
 uint64_t powerToken;
 uint32_t appliedLevel;
 uint32_t rateToken;
 uint32_t stores, polls, powerPolls;
 bool powerRequested, powerConfirmed, powerUncertain, powerHeld, clockApplied;
 const char *stage;          /* "power-request", "power-wait", or "clock-apply" */
 const char *detail;         /* static reason word */
};
/* C5-12: downward clock-lower -> shared-requirement -> corner-lower contract.
 * Clock completion must be proven before any corner vote is lowered; uncertain
 * clock state forbids lowering power, and failed corner lowering keeps the
 * confirmed lower clock rate while marking power state uncertain. */
enum IOQcomRateScaleDownState : uint32_t {
 kIOQcomScaleDownIdle=0,
 kIOQcomScaleDownWaitingPower=1,
 kIOQcomScaleDownComplete=2,
 kIOQcomScaleDownFailed=3
};
struct IOQcomRateScaleDownOp {
 uint32_t controller, localID, domain, parentSource;
 uint64_t fromHz, toHz, resolvedHz;
 uint32_t fromCorner, toCorner;
 uint32_t ownCorner, aggregateCorner;
 uint32_t appliedLevel;
 uint32_t state;             /* IOQcomRateScaleDownState */
 uint64_t powerToken;
 uint32_t rateToken;
 uint32_t stores, polls, powerPolls;
 bool clockLowered, clockUncertain;
 bool sharedBlocked, powerRequested, powerLowered, aggregateRetained, powerUncertain;
 const char *stage;          /* "clock-lower", "shared-requirement", or "corner-lower" */
 const char *detail;         /* static reason word */
};

/* C5-01 power domain: a resource a later power layer can name, described and
 * queried through the clock provider because the CC that owns the register is
 * already the only writer of that page. What this card publishes is the
 * identity, the ownership, the access prerequisite and the state the owner can
 * legally decode. C5-02 added the on direction, C5-03 the off direction; each
 * is a separate capability bit, so a backend that can close a switch but not
 * open it (or the reverse) says so instead of the caller finding out by trying. */
enum IOQcomDomainCap : uint32_t { kIOQcomDomainCapQueryState=1u<<0,
 kIOQcomDomainCapPowerOn=1u<<8, kIOQcomDomainCapPowerOff=1u<<9 };
/* The provider's verdict, not the owner's. `unknown` is the honest answer
 * whenever the read is not enough to say on: a set PWR_ON bit proves the local
 * switch is closed, not that the rail behind it is at voltage, so an undeclared
 * supply, or a domain the hardware is holding itself, never becomes `on`.
 * `unreadable` means no controlled read happened at all - the caller was
 * refused before the register was touched, not told the domain is off. */
enum IOQcomDomainVerdict : uint32_t { kIOQcomDomainUnknown=0, kIOQcomDomainOn=1,
 kIOQcomDomainOff=2, kIOQcomDomainUnreadable=3 };
/* Declared facts about one domain. Nothing here is observed at query time. */
struct IOQcomDomainInfo {
 uint32_t controller, localID;   /* owning CC and its own table slot */
 uint32_t registerOffset;        /* the domain's control word inside that CC's window */
 uint32_t capabilities;          /* what this candidate publishes, not what the field can do */
 /* The clock whose enable bit must be set before the word above may be read.
  * Declared, because the backend that owns the domain cannot resolve a clock
  * that belongs to another controller; the provider owns the check. 0 = none. */
 uint32_t accessController, accessLocalID;
 uint32_t domain;                /* supply the output needs; 0 = none declared */
 /* True when this side holds no vote over the domain and therefore does not own
  * its power state: the state it reports was put there by something else. */
 bool owned;
 /* C5-03: the service class the domain's owner knows to use this domain without
  * going through this API, or NULL for none declared. Declared by the owner
  * because the owner is the only side that can know: the display controller
  * learns that the display driver reads its own GDSCR before every MDSS clock,
  * and a clock provider cannot discover that from a register table. The provider
  * asks the registry before it lets anything be collapsed, and names the class it
  * found, so "refused while a user is live" is printed as a fact about a named
  * service instead of a general caution. */
 const char *userClass;
};
/* One read, decoded by the owner, verdict by the provider. `inherited` is
 * latched by the owner at its first successful read of this domain: it says the
 * domain was already on then and this side had never voted, which is a fact
 * about this side's history and not a claim about who powered the domain. */
struct IOQcomDomainState {
 IOQcomDomainInfo identity;      /* which domain this view answers for */
 uint32_t raw;                   /* the word the owner read; 0 when nothing was read */
 uint32_t verdict;
 bool readable;                  /* a controlled read happened under a satisfied gate */
 bool powerOn, hwControl, swOverride, swCollapse;
 /* The block's own on-test, as the owner of the register defines it. `powerOn`
  * is one bit of the word; this is the answer to "does the device call this
  * on", which for a GDSC also requires the collapse/override bits to be clear
  * and therefore differs from `powerOn` exactly when a transition is pending.
  * The provider decides what it may call on; the owner supplies the test. */
 bool deviceOn;
 bool inherited;                 /* on at this side's first read, and never voted */
 unsigned accessEnable;          /* the access clock's enable bit when it was checked */
 uint32_t accessRaw;             /* that clock's own word, so the gate is not a claim */
 uint64_t reads;                 /* the owner's cumulative decode count after this read */
};

/* C5-02: what one attempt to take a domain from off to on actually did, filled
 * by the owner of the register and never by the gate. Every field is a fact
 * about this one call, so a ring reader can tell a boot that switched the domain
 * (transitioned=1, one store) from a boot that only found it already on
 * (transitioned=0, no store) - the difference the card turns on, because an
 * inherited on-state says nothing about the sequence that would have started it.
 */
struct IOQcomDomainPower {
 uint32_t before;        /* the word as the sequence found it */
 uint32_t after;         /* the word after the store, or the word that refused */
 uint32_t control;       /* the value the one store put there; meaningful when stores */
 unsigned stores;        /* words this call wrote: 0 or 1, never more */
 unsigned polls;         /* reads spent waiting for the owner's on-test */
 bool transitioned;      /* the domain was not on when the call began */
 bool completed;         /* the owner's on-test holds at `after` */
 bool timedOut;          /* the wait ran out with the on-test still false */
 unsigned reads;         /* the owner's cumulative load tally after the call */
 /* Why the attempt stopped where it did, as a static string the backend owns -
  * never formatted here, so the row cannot become a small printf of its own.
  * "cold-transition", "already-on", "hardware-control", "software-override",
  * "no-completion" or "write-refused"; the gate's own refusals name themselves
  * before the owner is ever called. The off direction adds "cold-collapse",
  * "already-off" and "no-collapse"; every other name is shared, because the two
  * directions differ in which capability they need and in which test they wait
  * for, not in what a refusal is called. */
 const char *detail;
};

/* C5-03: what a caller has already stopped, declared before a collapse. This is
 * an input and not an inference, on purpose: the provider cannot see display DMA,
 * a peripheral's masked interrupts or a consumer's clock votes, and a driver that
 * guessed "probably nobody is using it" would be collapsing a domain on the
 * strength of a hope. Every bit here is a contract the caller claims to have
 * closed, and the provider prints the claim it was given on the refusal row, so a
 * ring reader can tell "the caller stopped the four things and was still refused"
 * from "the caller stopped nothing and was refused for that".
 *
 * `users` is the part a caller cannot fake usefully: 0 is the only value that
 * authorizes a store, and unknown is refused under its own name rather than being
 * read as 0, because "I cannot count them" and "there are none" are different
 * facts and only one of them is a reason to cut power. */
enum IOQcomDomainQuiesceBit : uint32_t { kIOQcomDomainQuiesceDma=1u<<0,
 kIOQcomDomainQuiesceInterrupt=1u<<1, kIOQcomDomainQuiesceClock=1u<<2,
 kIOQcomDomainQuiesceReset=1u<<3 };
#define kIOQcomDomainQuiesceAll (kIOQcomDomainQuiesceDma|kIOQcomDomainQuiesceInterrupt|\
 kIOQcomDomainQuiesceClock|kIOQcomDomainQuiesceReset)
#define kIOQcomDomainUsersUnknown 0xffffffffu
struct IOQcomDomainQuiesce {
 uint32_t stopped;       /* the contracts this caller has closed */
 uint32_t users;         /* live users the caller knows of: 0, a count, or Unknown */
};

/* C5-07 PLL: start one already-configured, stopped PLL without writing its
 * frequency parameters (L/CAL_L/alpha) and without taking over a live or FSM
 * PLL. The resource lives in its own identity space beside clocks and domains,
 * and every failure is attributed to one of the card's four stages: admission,
 * start, lock or output. A partial start is latched and never reported as
 * stopped or releasable. */
enum IOQcomPllKind : uint32_t { kIOQcomPllTrion=1 };
enum IOQcomPllCap : uint32_t { kIOQcomPllCapQueryState=1u<<0,
 kIOQcomPllCapStart=1u<<8, kIOQcomPllCapStop=1u<<9 };
enum IOQcomPllVerdict : uint32_t { kIOQcomPllUnknown=0, kIOQcomPllStopped=1,
 kIOQcomPllRunning=2, kIOQcomPllFsm=3, kIOQcomPllPartial=4,
 kIOQcomPllUnreadable=5 };
struct IOQcomPllInfo {
 uint32_t controller, localID;   /* owning CC and its PLL slot */
 uint32_t kind;                  /* PLL variant: kIOQcomPllTrion */
 uint32_t registerOffset;        /* PLL_MODE offset inside the owner's window */
 uint32_t capabilities;          /* what this candidate can honour */
 uint32_t accessController, accessLocalID; /* clock that must be on before access */
 uint32_t domain;                /* supply rail required for this PLL */
 uint64_t parentHz;              /* fixed reference rate, 0 = unknown */
 uint32_t expectedL, expectedCal, expectedAlpha; /* verified config, never written by C5-07 */
 bool owned;                     /* true when this backend owns the start sequence */
 const char *userClass;          /* competing live service class, or NULL */
};
struct IOQcomPllState {
 IOQcomPllInfo identity;
 uint32_t mode, lVal, calVal, alphaVal, opmode, userCtl;
 uint32_t verdict;
 uint64_t configuredHz;          /* derived from L/alpha; lock never proves measured rate */
 bool readable;
 bool lockDet, activeFlag, fsmEnabled, resetN, outCtrl, outEnabled;
 bool configured, stopped, running, partial;
 unsigned accessEnable;
 uint32_t accessRaw;
 uint64_t reads;
};
struct IOQcomPllStart {
 uint32_t beforeMode, afterMode;
 uint32_t beforeOpmode, afterOpmode;
 uint32_t beforeUser, afterUser;
 uint32_t lVal, calVal, alphaVal;
 uint64_t configuredHz;
 unsigned stores, polls, reads;
 bool started;                   /* true once OPMODE=RUN landed; never rolled back */
 bool locked;                    /* true once LOCK_DET was observed */
 bool outputEnabled;             /* true once USER_CTL and MODE.OUTCTRL verified */
 bool partial;                   /* true when started and a later stage failed */
 bool timedOut;                  /* true when lock wait exhausted */
 const char *stage;              /* admission / start / lock / output */
 const char *detail;             /* static reason word */
};
/* C5-08: one controlled stop of an owned PLL after all downstream consumers
 * have left it. Any active or selecting downstream root refuses at stage=children
 * with zero writes; any failure or timeout after the first store latches partial
 * / uncertain state and never rolls back or claims the PLL is cleanly stopped. */
struct IOQcomPllStop {
 uint32_t beforeMode, afterMode;
 uint32_t beforeOpmode, afterOpmode;
 uint32_t beforeUser, afterUser;
 uint32_t blockingRoot, blockingSel, blockingCmd;
 unsigned stores, polls, reads;
 bool stopped;                   /* true once outputs off, OPMODE=STANDBY & !LOCK_DET */
 bool outputDisabled;            /* true once OUTCTRL and USER_CTL[2:0] cleared */
 bool alreadyStopped;            /* true when PLL arrived already cleanly stopped (stores=0) */
 bool timedOut;                  /* true when unlock wait exhausted */
 bool uncertain;                 /* true when a store landed and a later step failed */
 const char *stage;              /* admission / children / disable-output / stop-wait */
 const char *detail;             /* static reason word */
};

class IOQcomClockProvider;

/* A controller owns its own identity, resource table and capabilities. The
 * provider stores the registration (identity + lifetime) only and never maps,
 * reads or validates controller windows; that stays with each CC backend. */
/* C8-01: software-only SLEEP state-set demand snapshot for one RPMh resource.
 * Expresses desired vs hardware-confirmed SLEEP state independently of ACTIVE.
 * Never writes a TCS, never triggers an ACTIVE doorbell, and never claims a
 * SLEEP vote has been flushed to hardware or executed by low-power firmware. */
struct IOQcomClockSleepState {
	uint32_t controller;
	uint32_t localID;
	uint32_t address;
	uint32_t stateMask;
	bool supported;
	bool aliasHeld;
	uint32_t sleepHolders;
	uint32_t desiredLevel;
	bool confirmedValid;
	uint32_t confirmedLevel;
	bool dirty;
	uint32_t activeHolders;
	uint32_t activeLevel;
	bool activeApplied;
	uint64_t activeToken;
	uint64_t activeGeneration;
	uint32_t revisions;
};

/* C8-02: explicit ACTIVE<->WAKE linkage policy owned by the RPMh controller.
 * Never copied implicitly from another kernel; callers and diagnostics inspect
 * the active policy directly. */
enum IOQcomWakePolicy : uint32_t {
	kIOQcomWakePolicyNone=0,
	/* Effective WAKE desired = max(explicit WAKE holders, activeHolders > 0 ? onValue : offValue).
	 * Explicit WAKE mutations never trigger ACTIVE or touch SLEEP; ACTIVE updates
	 * only the linked floor and never erases explicit WAKE holders. */
	kIOQcomWakePolicyActiveFloor=1
};

/* C8-02: software-only WAKE state-set demand snapshot for one RPMh resource.
 * Separates explicit WAKE demand, ACTIVE-linked wake floor, effective desired
 * state, and hardware-confirmed state (confirmedValid=false in C8-02). Never
 * writes a TCS, never triggers an ACTIVE doorbell, and never claims SLEEP/WAKE
 * hardware execution. */
struct IOQcomClockWakeState {
	uint32_t controller;
	uint32_t localID;
	uint32_t address;
	uint32_t stateMask;
	uint32_t policy;
	bool supported;
	bool aliasHeld;
	uint32_t explicitHolders;
	uint32_t explicitDesiredLevel;
	bool activeLinked;
	uint32_t desiredLevel;
	bool confirmedValid;
	uint32_t confirmedLevel;
	bool dirty;
	uint32_t sleepHolders;
	uint32_t sleepDesiredLevel;
	bool sleepDirty;
	uint32_t activeHolders;
	uint32_t activeLevel;
	bool activeApplied;
	uint64_t activeToken;
	uint64_t activeGeneration;
	uint32_t revisions;
};

/* C8-04: IOKit Power Plane attachment state for a single clock controller.
 * Topology-only registration on gIOPowerPlane; per-resource dependencies stay
 * in the controller/provider ledgers, and unsupported off transitions are
 * explicitly refused rather than faked. */
enum IOQcomPmAttachState : uint32_t {
	kIOQcomPmDetached=0,
	kIOQcomPmDeferred=1,
	kIOQcomPmAttached=2,
	kIOQcomPmFailed=3,
	kIOQcomPmStopped=4
};

struct IOQcomClockPmState {
	uint32_t controller;
	uint32_t attachState;
	uint32_t powerStates;
	uint32_t currentState;
	bool pmInitialized;
	bool joinedTree;
	bool registeredDriver;
	bool registryConnected;
	bool offSupported;
	uint32_t onCallbacks;
	uint32_t refusedTransitions;
	IOReturn lastRefusal;
	char parentName[32];
};

class IOQcomClockController : public IOService {
 OSDeclareAbstractStructors(IOQcomClockController);
public:
 virtual uint32_t clockControllerID(void) const=0;
 virtual IOReturn copyClockInfo(uint32_t localID,IOQcomClockInfo *info)=0;
 virtual IOReturn copyClockState(uint32_t localID,IOQcomClockState *state)=0;
 /* Default for every operation not explicitly implemented and verified. */
 virtual IOReturn enableClock(uint32_t,uint64_t);
 virtual IOReturn disableClock(uint32_t,uint64_t);
 /* C5-04: the one configuration write a controller may perform on a clock it is
  * not allowed to switch. The owner decides what a rate means for its own
  * encoding - which field, which update handshake, which values are legal - and
  * reports the words it read back. The provider decides whether the request may
  * be made at all, and the default here refuses, so a backend that has not
  * implemented this answers Unsupported instead of silently accepting a rate it
  * cannot encode. */
 virtual IOReturn setClockRate(uint32_t localID,uint64_t hz,IOQcomClockRate *rate);
 /* C4-06: make this controller's transport-confirmation cache unknown. Not a
  * state change and not a power event: the demand this controller's consumers
  * placed stays exactly as it is, nothing is re-issued or withdrawn, and only
  * what the channel confirmed - the fact a repeat could be answered from - is
  * retired. Controllers without such a cache refuse. `epoch` reports the era
  * now in force so the caller can name which one the next request belongs to. */
 virtual IOReturn invalidateCache(unsigned *epoch);
 /* C8-01: software-only SLEEP demand state-set management. Default refuses
  * with Unsupported so non-RPMh controllers never accept SLEEP votes. */
 virtual IOReturn setSleepDemand(uint32_t localID,uint64_t token,bool demand,
  IOQcomClockSleepState *state);
 virtual IOReturn copySleepState(uint32_t localID,uint64_t token,
  IOQcomClockSleepState *state);
 /* C8-02: software-only WAKE demand state-set management with explicit
  * ACTIVE-linked floor policy and unintended-overwrite refusal. Default refuses
  * with Unsupported so non-RPMh controllers never accept WAKE votes. */
 virtual IOReturn setWakeDemand(uint32_t localID,uint64_t token,bool demand,
  uint32_t requestedLevel,IOQcomClockWakeState *state);
 virtual IOReturn copyWakeState(uint32_t localID,uint64_t token,
  IOQcomClockWakeState *state);
 /* C8-04: inspect one controller's IOKit Power Plane attachment and test
  * controlled power-transition refusal. Default refuses with Unsupported so
  * controllers not joined to gIOPowerPlane never fake a power parent. */
 virtual IOReturn copyPmState(IOQcomClockPmState *state);
 virtual IOReturn requestPmTransition(uint32_t targetState,IOQcomClockPmState *state);
 virtual uint64_t registerWrites(void) const { return 0; }
 /* Optional human-readable name for a local ID. The diagnostics use it so a
  * device log identifies a resource without a second name table; false means
  * the backend has no name and the caller prints the numeric identity. */
 virtual bool copyClockName(uint32_t localID,char *buffer,unsigned size);
 /* C6-04: true iff this controller owns localID as a migrated handoff clock
  * that consumers may bind through IOQcomClockProvider::acquireClockHandle(). */
 virtual bool ownsHandoffClock(uint32_t localID) const;
 /* C5-01: the domains this controller owns, as local IDs. A controller that
  * publishes none returns 0, which is also what every backend that has not
  * implemented this answers: an ID the owner does not list is refused rather
  * than decoded from a second table. */
 virtual unsigned copyDomainIDs(uint32_t *ids,unsigned max);
 virtual IOReturn copyDomainInfo(uint32_t localID,IOQcomDomainInfo *info);
 /* The owner performs the one read and reports the bits it read. It never
  * decides the verdict and never states a supply: the provider does both,
  * because the gate and the supply rule are the same for every backend. */
 virtual IOReturn copyDomainState(uint32_t localID,IOQcomDomainState *state);
 /* C5-02: one controlled transition from off to on, performed by the only
  * writer of the window. The owner decides the sequence - which bit to clear,
  * what the block's own completion test is, how long to wait - and the provider
  * decides whether the attempt may happen at all. A domain already on gets no
  * store: writing the word it already holds would turn a boot that inherited a
  * state into a boot that claims to have made one. Backends that publish no
  * power capability leave this unimplemented, which is what the default says.
  * C5-03 adds the opposite sequence as its own entry: closing the switch needs a
  * different bit, a different completion test and a caller that has already
  * stopped the users of the domain, so it is a second card and not a flag. */
 virtual IOReturn powerDomainOn(uint32_t localID,IOQcomDomainPower *power);
 virtual IOReturn powerDomainOff(uint32_t localID,IOQcomDomainPower *power);
 /* C5-07: PLL identity, read-only state decode and start of an already-
  * configured stopped PLL. Backends without a PLL leave these defaults in
  * place, so unpublished IDs are refused instead of guessed. */
 virtual unsigned copyPllIDs(uint32_t *ids,unsigned max);
 virtual IOReturn copyPllInfo(uint32_t localID,IOQcomPllInfo *info);
 virtual IOReturn copyPllState(uint32_t localID,IOQcomPllState *state);
 virtual IOReturn startPll(uint32_t localID,IOQcomPllStart *attempt);
 virtual IOReturn stopPll(uint32_t localID,IOQcomPllStop *attempt);
 virtual bool copyPllName(uint32_t localID,char *buffer,unsigned size);
};

class IOQcomClockHandle : public OSObject {
 OSDeclareDefaultStructors(IOQcomClockHandle);
 friend class IOQcomClockProvider;
 IOQcomClockProvider *fProvider;
 IOService *fConsumer;
 uint32_t fController, fLocalID;
 uint64_t fGeneration, fToken;
public:
 void free(void) APPLE_KEXT_OVERRIDE;
 uint32_t controller(void) const { return fController; }
 uint32_t localID(void) const { return fLocalID; }
 uint64_t token(void) const { return fToken; }
 uint64_t generation(void) const { return fGeneration; }
 /* Every query keeps the controller object alive across the backend call.
 * After withdrawal or provider stop they return NotReady, never stale data. */
 IOReturn copyInfo(IOQcomClockInfo *info);
 IOReturn copyState(IOQcomClockState *state);
 IOReturn enable(void);
 IOReturn disable(void);
 /* C4-06: the controlled invalidation entry, reachable through a handle the
  * consumer already legitimately holds, so it cannot be used against a
  * controller this consumer never bound. */
 IOReturn invalidateCache(unsigned *epoch);
 /* C8-01: set/withdraw or query this handle's software SLEEP demand.
  * Software-only: zero hardware writes, zero ACTIVE triggers, zero sleep entry. */
 IOReturn setSleepDemand(bool demand,IOQcomClockSleepState *state=NULL);
 IOReturn copySleepState(IOQcomClockSleepState *state);
 /* C8-02: set/withdraw or query this handle's software WAKE demand.
  * Software-only: zero hardware writes, zero ACTIVE triggers, zero TCS flush. */
 IOReturn setWakeDemand(bool demand,uint32_t requestedLevel=0,
  IOQcomClockWakeState *state=NULL);
 IOReturn copyWakeState(IOQcomClockWakeState *state);
};

/* C5-01: a reference a power layer can hold to one published domain. It is
 * bound to the owning controller, the local ID and the registration generation,
 * so a withdrawn owner answers NotReady instead of a stale view. It has no
 * enable/disable pair and no power pair: those are separate cards, and a handle
 * that cannot power a domain must not look like one that can. */
class IOQcomClockDomainHandle : public OSObject {
 OSDeclareDefaultStructors(IOQcomClockDomainHandle);
 friend class IOQcomClockProvider;
 IOQcomClockProvider *fProvider;
 IOService *fConsumer;
 uint32_t fController, fLocalID;
 uint64_t fGeneration;
 /* The entry's live-handle tally, asserted only when this handle actually
  * joined it: a bind refused after the handle was allocated must not
  * decrement somebody else's count on its way out. */
 bool fCounted;
public:
 void free(void) APPLE_KEXT_OVERRIDE;
 uint32_t controller(void) const { return fController; }
 uint32_t localID(void) const { return fLocalID; }
 uint64_t generation(void) const { return fGeneration; }
 /* Declared facts, no hardware access. */
 IOReturn copyInfo(IOQcomDomainInfo *info);
 /* One controlled read through the owner, refused before the register is
  * touched when the access gate or the supply declaration is missing. */
 IOReturn copyState(IOQcomDomainState *state);
 /* C5-02: the transition, through the same gates as copyState and with the
  * same refusal-before-the-register rule. `power` reports what the owner did,
  * including the zero-store case where the domain was already on. */
 IOReturn powerOn(IOQcomDomainPower *power);
 IOReturn powerOff(const IOQcomDomainQuiesce *quiesce,IOQcomDomainPower *power);
};

/* C5-07: a consumer reference to one published PLL. Like the domain handle, it
 * binds an identity and registration generation and routes every register-
 * touching call through the provider's admission gates. No stop or retune entry
 * exists here: those belong to C5-08 and C5-09. */
class IOQcomClockPllHandle : public OSObject {
 OSDeclareDefaultStructors(IOQcomClockPllHandle);
 friend class IOQcomClockProvider;
 IOQcomClockProvider *fProvider;
 IOService *fConsumer;
 uint32_t fController, fLocalID;
 uint64_t fGeneration;
 bool fCounted;
public:
 void free(void) APPLE_KEXT_OVERRIDE;
 uint32_t controller(void) const { return fController; }
 uint32_t localID(void) const { return fLocalID; }
 uint64_t generation(void) const { return fGeneration; }
 IOReturn copyInfo(IOQcomPllInfo *info);
 IOReturn copyState(IOQcomPllState *state);
 IOReturn startPll(IOQcomPllStart *attempt);
 IOReturn stopPll(IOQcomPllStop *attempt);
};

class IOQcomClockProvider : public IOService {
 OSDeclareDefaultStructors(IOQcomClockProvider);
 friend class IOQcomClockHandle;
 friend class IOQcomClockDomainHandle;
 friend class IOQcomClockPllHandle;
 struct Slot { IOQcomClockController *controller; uint64_t generation; bool active; };
 struct Walk { uint32_t controller[kIOQcomWalkMax]; uint32_t localID[kIOQcomWalkMax]; unsigned count; };
 IOLock *fLock;
 Slot fSlots[kIOQcomCCMax];
 uint64_t fNextGeneration, fNextToken, fHandles;
 bool fReady, fStopping;
 thread_call_t fDiagCall;
 /* generation 0 = any active registration (dependency walk); otherwise the
 * exact registration observed at bind time. Returns a retained controller. */
 IOReturn retainController(uint32_t id,uint64_t generation,IOQcomClockController **out,
  uint64_t *generationOut);
 IOReturn admitWalk(uint32_t controller,uint32_t localID,unsigned depth,Walk *walk,
  const char *consumer,uint32_t *reason,bool log);
 /* Same admission walk, with the refusal line suppressed when the caller will
 * report the failure under its own phase (a handle enable, a diagnostics probe). */
 IOReturn admitInternal(IOQcomClockController *owner,uint32_t localID,const char *consumer,
  IOQcomClockInfo *info,uint32_t *reason,bool requirements,bool log);
 IOReturn checkDependenciesInternal(IOQcomClockHandle *handle,uint32_t *reason,bool log);
 /* C5-01. The gate is evaluated here and nowhere else: only the provider can
  * resolve a clock that belongs to another controller. Every refusal returns
  * before the owner's read, so `state->raw` and `state->reads` stay untouched
  * and the trace of a refused query is empty. */
 IOReturn copyDomainStateInternal(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,IOQcomDomainState *state,bool log);
 /* C5-03: the admission both directions share. `phase` names the direction on
  * every row so the on path keeps printing exactly what C5-02 printed; `quiesce`
  * and `userGate` are the off direction's own questions and are inert on the on
  * path. Success hands back a retained controller, every refusal releases first. */
 IOReturn admitDomainWrite(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,const char *phase,uint32_t capability,
  const IOQcomDomainQuiesce *quiesce,bool userGate,IOQcomClockController **out,
  IOQcomDomainInfo *info,bool log);
 /* C5-02. Same four gates as the query, in the same order and for the same
  * reasons, and then the transition. `owned` becomes load-bearing here: a
  * domain a backend declares it holds no switch for is refused before the
  * owner is called, so "we may switch it" is a declaration the provider
  * enforces rather than a comment. */
 IOReturn setDomainPowerInternal(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,IOQcomDomainPower *power,bool log);
 /* C5-03. The off direction keeps every gate of the on direction and adds the two
  * the direction itself creates: the owner's declared user class must not be live
  * in the registry, and the caller's quiesce declaration must cover the four
  * contracts with no users left. Both are evaluated before the capability word,
  * so a boot with a live display service is refused for that reason and not for
  * "this backend has no off". */
 IOReturn setDomainPowerOffInternal(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,const IOQcomDomainQuiesce *quiesce,IOQcomDomainPower *power,bool log);
 void diagnoseDomains(IOService *consumer);
 /* C5-04. The gates a rate request has to pass are ownership questions and
  * nothing else: the descriptor must exist, the backend must publish the
  * capability, the clock must not be pinned, it must have no declared partner,
  * and no live demand may be outstanding on it - a demand is a claim that the
  * clock is on for somebody, and this card only writes a divider while the
  * clock is stopped, so a live demand and a legal request cannot both be true.
  * Encoding legality stays with the owner: the provider does not know what a
  * backend's divider table contains. `phase` names the direction the caller is
  * making, so the ring can tell a set from a restore without the caller
  * printing a second row. */
 IOReturn setClockRateInternal(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,const char *phase,uint64_t hz,IOQcomClockRate *rate,bool log);
 /* How many samples the rate pass changed, plus the stores it made. The
  * terminal row of the whole diagnostic says whether anything was written, and
  * this is the only pass that can write after the listing has already claimed
  * nothing was - so the row needs both numbers: a pass that stored and changed
  * nothing is not the same statement as one that never wrote. */
 unsigned diagnoseRate(IOService *consumer,uint64_t *totalStores);
 /* C5-07: PLL state query, start admission and diagnostic pass. Every refusal
  * happens before the owner stores anything; a competing live user class, a
  * missing capability, an undeclared supply, an unowned row or an off access
  * clock all stop here under stage=admission. */
 IOReturn copyPllStateInternal(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,IOQcomPllState *state,bool log);
 IOReturn admitPllStart(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,IOQcomClockController **out,IOQcomPllInfo *info,bool log);
 IOReturn admitPllStop(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,IOQcomClockController **out,IOQcomPllInfo *info,bool log);
 IOReturn startPllInternal(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,IOQcomPllStart *attempt,bool log);
 IOReturn stopPllInternal(uint32_t controller,uint32_t localID,uint64_t generation,
  const char *consumer,IOQcomPllStop *attempt,bool log);
 unsigned diagnosePlls(IOService *consumer,uint64_t *totalStores);
	/* C1-05 ledger. Fixed table, touched only under fLock; acquire is refused
	 * when the resource's controller is not live, and a token belongs to the
	 * registration generation it was granted under. */
	struct LedgerEntry {
		uint32_t controller, localID;
		uint32_t tokens[kIOQcomLedgerHolders]; /* 0 = free slot */
		uint32_t holders, desired, pending, confirmed;
		uint64_t generation, transitions, confirmations;
		bool active;
	};
	LedgerEntry fLedger[kIOQcomLedgerEntries];
	uint32_t fNextLedgerToken;
	LedgerEntry *ledgerEntry(uint32_t controller, uint32_t localID, uint64_t generation, bool create);
	LedgerEntry *ledgerToken(uint32_t token, unsigned *index);
	void ledgerForget(uint32_t controller);
	/* C5-10 rate constraint table. Fixed size, touched only under fLock; cleared
	 * on controller withdrawal and provider stop so stale tokens never outlive
	 * their registration generation. */
	struct RateConstraintHolder {
		uint32_t token;                 /* 0 = free slot */
		uint32_t mode;
		uint64_t minHz, maxHz;
		uint32_t parentSource;          /* explicit wanted parent, or None */
		bool allowParentChange;
	};
	struct RateConstraintEntry {
		uint32_t controller, localID;
		uint64_t generation;
		uint32_t holders;
		uint32_t activeParent;          /* hardware parent observed/applied while active */
		uint64_t currentHz;             /* last hardware rate observed/applied while active */
		uint32_t parentController[kIOQcomMaxParents];
		uint32_t parentLocalID[kIOQcomMaxParents];
		unsigned parentCount;
		RateConstraintHolder slots[kIOQcomRateHolders];
		bool active;
	};
	RateConstraintEntry fRateEntries[kIOQcomRateEntries];
	uint32_t fNextRateToken;
	RateConstraintEntry *rateEntry(uint32_t controller, uint32_t localID,
	 uint64_t generation, bool create);
	RateConstraintEntry *rateToken(uint32_t token, unsigned *index);
	static void rateEntryBounds(const RateConstraintEntry *entry,
	 uint64_t *effMin, uint64_t *effMax);
	void rateConstraintForget(uint32_t controller);
	IOReturn requestRateConstraintInternal(uint32_t controller, uint32_t localID,
	 const char *consumer, uint32_t *token, const IOQcomRateConstraint *constraint,
	 IOQcomRateArbitration *arb, bool log);
	IOReturn releaseRateConstraintInternal(uint32_t token, const char *consumer,
	 IOQcomRateArbitration *arb, bool log);
	unsigned diagnoseRateArbitration(IOService *consumer, uint64_t *totalStores);
	/* C5-11: optional registered asynchronous power-corner provider. fLock is
	 * held only to retain/release this pointer, never across power/clock calls. */
	IOQcomPowerCornerProvider *fPowerProvider;
	IOReturn retainPowerProvider(IOQcomPowerCornerProvider **out);
	static uint32_t requiredCornerForRate(const IOQcomClockInfo *info, uint64_t hz);
	uint32_t sharedDomainRequiredCorner(uint32_t domain, uint32_t excludeController,
	 uint32_t excludeLocalID, uint32_t excludeRateToken);
	unsigned diagnoseRateScaleUp(IOService *consumer, uint64_t *totalStores);
	unsigned diagnoseRateScaleDown(IOService *consumer, uint64_t *totalStores);
	/* C8-01: software-only SLEEP state-set diagnostic over RPMhCC (zero TCS writes,
	 * zero ACTIVE triggers, zero low-power entry). */
	void diagnoseSleepDemand(IOService *consumer);
	/* C8-02: software-only WAKE state-set & ACTIVE-floor policy diagnostic over
	 * RPMhCC (zero TCS writes, zero ACTIVE triggers, zero SLEEP mutation). */
	void diagnoseWakeDemand(IOService *consumer);
	/* C8-04: IOKit Power Plane topology & unsupported-transition refusal
	 * diagnostic over RPMhCC (zero hardware transitions, no system sleep). */
	void diagnosePowerPlane(IOService *consumer);
	/* C6-04: consumer clock-group handle binding and provider-issued lease
	 * ledger exposed through SweetClockLeaseDoor. fLock protects the tables;
	 * retained IOQcomClockHandle pointers are always released outside fLock. */
	enum : unsigned { kIOQcomConsumerGroupMax=6, kIOQcomConsumerLeaseMax=12 };
	struct ConsumerGroup {
		uint32_t bindingID, controller, mask, handleCount, holders;
		uint64_t generation, firstHandleToken;
		uint32_t localIDs[kSweetClockLeaseMaxHandles];
		IOQcomClockHandle *handles[kSweetClockLeaseMaxHandles];
		char consumerName[32];
		bool active;
	};
	struct ConsumerLease {
		uint64_t token, generation;
		uint32_t bindingID, controller, mask;
		bool active;
	};
	ConsumerGroup fConsumerGroups[kIOQcomConsumerGroupMax];
	ConsumerLease fConsumerLeases[kIOQcomConsumerLeaseMax];
	uint32_t fNextBindingID;
	uint64_t fNextConsumerToken;
	SweetClockLeaseDoor fClockLeaseDoor;
	bool fClockLeaseDoorPublished;
	void publishClockLeaseDoor(void);
	void withdrawClockLeaseDoor(void);
	void consumerLeaseForget(uint32_t controller);
	static IOReturn clockLeaseBindThunk(void *context, IOService *consumer,
	 const char *groupName, uint32_t controller, const uint32_t *localIDs,
	 unsigned count, uint32_t mask, SweetClockLeaseBindOp *op);
	static void clockLeaseUnbindThunk(void *context, uint32_t bindingID);
	static IOReturn clockLeaseAcquireThunk(void *context, uint32_t bindingID,
	 const char *role, uint32_t mask, bool silent, SweetClockLeaseOp *op);
	static IOReturn clockLeaseReleaseThunk(void *context, uint32_t bindingID,
	 uint64_t token, const char *role, bool silent, SweetClockLeaseOp *op);
	static IOReturn clockLeaseValidateThunk(void *context, uint32_t bindingID,
	 uint64_t token, uint64_t *generationOut);
 static void diagnose(thread_call_param_t,thread_call_param_t);
 void runDiagnostics(void);
public:
 bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
 void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
 void free(void) APPLE_KEXT_OVERRIDE;
 /* Registration is accepted only with a live provider and a unique, in-range
 * identity. The controller is retained until withdraw or stop. */
 /* The entry publishes itself once it is ready so an independent backend can
  * register without relying on IOKit start ordering. NULL until then. */
 static IOQcomClockProvider *publishedProvider(void);
 IOReturn registerController(IOQcomClockController *controller);
 IOReturn withdrawController(IOQcomClockController *controller);
 /* Zero-write evidence, read by any backend that has to report the entry's
  * own sum rather than its own opinion: the total every registered backend
  * reports and how many registrations produced it. Both hold fLock only to
  * collect retained controllers, so neither can run a backend under it. */
 uint64_t registeredWrites(void);
 unsigned registeredControllers(void);
 /* Resolve a consumer resource name through its sweet,clock-names /
 * sweet,clocks properties. NotFound: no such name/ID; NotReady: the named
 * controller is not registered (yet). No hardware access. */
 IOReturn acquireClock(IOService *consumer,const char *name,IOQcomClockHandle **out);
 /* C6-04: bind one migrated handoff clock by (controller, local ID) without
  * requiring ADT binding properties. Verifies controller->ownsHandoffClock()
  * and touches no hardware register. */
 IOReturn acquireClockHandle(IOService *consumer,uint32_t controller,uint32_t localID,
  IOQcomClockHandle **out);
 /* C6-04: bind a group of migrated clocks into real IOQcomClockHandles and
  * acquire/release/validate provider-issued consumer lease tokens. */
 IOReturn bindConsumerClockGroup(IOService *consumer,const char *groupName,
  uint32_t controller,const uint32_t *localIDs,unsigned count,uint32_t mask,
  SweetClockLeaseBindOp *op);
 void unbindConsumerClockGroup(uint32_t bindingID);
 IOReturn acquireConsumerLease(uint32_t bindingID,const char *role,uint32_t mask,
  bool silent,SweetClockLeaseOp *op);
 IOReturn releaseConsumerLease(uint32_t bindingID,uint64_t token,const char *role,
  bool silent,SweetClockLeaseOp *op);
 IOReturn validateConsumerLease(uint32_t bindingID,uint64_t token,
  uint64_t *generationOut);
 /* C5-01: a reference to a domain the owning controller publishes, named by
  * (controller, local ID) the way the published listing prints it. The
  * descriptor is read from the owner's table, so this call touches no register.
  * NotFound: the owner does not publish that ID; NotReady: no such controller.
  * Neither outcome is a state: a caller that needs one must ask the handle. */
 IOReturn acquireDomain(IOService *consumer,uint32_t controller,uint32_t localID,
  IOQcomClockDomainHandle **out);
 /* C5-07: bind one published PLL by (controller, local ID). Touches no
  * register; NotFound when the controller does not publish that PLL ID. */
 IOReturn acquirePll(IOService *consumer,uint32_t controller,uint32_t localID,
  IOQcomClockPllHandle **out);
 /* Read-only admission of a bound handle: walks declared clock parents,
 * register-access prerequisites and required supply domains. Success means
 * the execution interfaces may be attempted by this candidate; it does not
 * claim that the clock can be enabled without later cards. */
 IOReturn checkDependencies(IOQcomClockHandle *handle,uint32_t *reason);
 IOReturn admit(IOQcomClockController *owner,uint32_t localID,const char *consumer,
  IOQcomClockInfo *info,uint32_t *reason,bool requirements);
 /* C1-05 public side, for a controller that needs a clock on while it does
  * work (the C2-08 measurement's XO/4 counter reference). The ledger tracks
  * demand only: it issues no store, and a second holder of the same resource
  * raises the count without opening a second transition. */
 IOReturn ledgerAcquire(uint32_t controller,uint32_t localID,const char *consumer,
  uint32_t *token,bool *openedTransition);
 IOReturn ledgerComplete(uint32_t token,bool confirmed);
 /* stopped is the executor's hardware verdict after it restored the resource;
  * lastHolder reports whether this was the final holder. */
 IOReturn ledgerRelease(uint32_t token,bool stopped,bool *lastHolder);
 IOReturn ledgerInspect(uint32_t controller,uint32_t localID,uint32_t token,
  IOQcomClockLedgerState *state);
 /* C5-10 public rate constraint arbitration contract. Multiple consumers submit
  * min/max/exact bounds on a clock; incompatible bounds or unauthorized shared-
  * parent rate/mux changes are deterministically refused before any hardware
  * write, preserving prior constraints and hardware configuration. */
 IOReturn requestRateConstraint(uint32_t controller,uint32_t localID,
  const char *consumer,uint32_t *token,const IOQcomRateConstraint *constraint,
  IOQcomRateArbitration *arb);
 IOReturn releaseRateConstraint(uint32_t token,const char *consumer,
  IOQcomRateArbitration *arb);
 IOReturn inspectRateConstraints(uint32_t controller,uint32_t localID,
  IOQcomRateArbitration *arb);
 /* C5-11: register/withdraw asynchronous power-corner provider and coordinate
  * one upward corner-raise -> clock-rate-raise sequence without holding fLock
  * across providers. Never lowers power if clock-apply fails. */
 IOReturn registerPowerProvider(IOQcomPowerCornerProvider *power);
 IOReturn withdrawPowerProvider(IOQcomPowerCornerProvider *power);
 IOReturn beginScaledRateUp(uint32_t controller,uint32_t localID,const char *consumer,
  uint64_t targetHz,uint32_t parentSource,IOQcomRateScaleOp *op);
 IOReturn advanceScaledRateUp(const char *consumer,IOQcomRateScaleOp *op);
 IOReturn scaleRateUp(uint32_t controller,uint32_t localID,const char *consumer,
  uint64_t targetHz,uint32_t parentSource,unsigned maxWaitMs,IOQcomRateScaleOp *op);
 /* C5-12: coordinate one downward clock-lower -> shared-requirement -> corner-lower
  * sequence without holding fLock across providers. Clock failure or uncertainty
  * forbids lowering power; shared domain consumers retain the higher corner;
  * corner-lower failure keeps the confirmed lower frequency and marks power
  * uncertain. */
 IOReturn beginScaledRateDown(uint32_t controller,uint32_t localID,const char *consumer,
  uint64_t targetHz,uint32_t parentSource,IOQcomRateScaleDownOp *op);
 IOReturn advanceScaledRateDown(const char *consumer,IOQcomRateScaleDownOp *op);
 IOReturn scaleRateDown(uint32_t controller,uint32_t localID,const char *consumer,
  uint64_t targetHz,uint32_t parentSource,unsigned maxWaitMs,IOQcomRateScaleDownOp *op);
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* IOQCOM_CLOCK_H */
