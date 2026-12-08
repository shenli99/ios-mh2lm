/*
 * Qualcomm SM8150 apps_smmu (ARM SMMU-500 @ 0x15000000) single-writer IOKit driver.
 *
 * S1 milestone contract:
 *   - Exclusive hardware owner of apps_smmu (0x15000000); competing instances refused.
 *   - 0 MMIO writes in S1: start() maps GR0+GR1 (0x2000) read-only, snapshots
 *     hardware geometry (ID0..ID2, sCR0, sGFSR) and all arrival SMR/S2CR/CBAR/CBA2R
 *     entries, and permanently locks every firmware/ABL-occupied SMR and CB
 *     (on mh2lm real silicon: SMR[0..5] and CB0..CB3, including MDSS CB2 & USB CB3).
 *   - Provides free CB (CB4..CB55) and SMR (SMR[6..93]) allocators with exact
 *     ARM SMMU-500 masked Stream-ID overlap rejection and token ownership.
 *   - Provides live read-only global fault diagnostics (sCR0/sGFSR/sGFSYNR0/1).
 *   - Attaches to gIOPowerPlane under IOPMrootDomain (refuses unsolicited OFF).
 */
#ifndef IOQCOM_SMMU_H
#define IOQCOM_SMMU_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Board publication (late IOService nub attached to IOPlatformExpert). */
int sweet_smmu_start(void);

/* Read-only C fault diagnostic facade (0 writes). */
int sweet_smmu_query_fault(uint32_t *scr0_out, uint32_t *gfsr_out,
    uint32_t *gfsynr0_out, uint32_t *gfsynr1_out);

#ifdef __cplusplus
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>

enum : uint32_t {
	kIOQcomSmmuPa          = 0x15000000u,
	kIOQcomSmmuGrSize      = 0x00002000u, /* GR0 (4K) + GR1 (4K) */
	kIOQcomSmmuMaxSmr      = 128u,
	kIOQcomSmmuMaxCb       = 128u,
	kIOQcomSmmuSidMask     = 0x00007fffu,
	kIOQcomSmmuSmrValid    = 0x80000000u,

	/* GR0 offsets */
	kIOQcomSmmuGr0Scr0     = 0x0000u,
	kIOQcomSmmuGr0Id0      = 0x0020u,
	kIOQcomSmmuGr0Id1      = 0x0024u,
	kIOQcomSmmuGr0Id2      = 0x0028u,
	kIOQcomSmmuGr0Gfsr     = 0x0048u,
	kIOQcomSmmuGr0Gfsynr0  = 0x0050u,
	kIOQcomSmmuGr0Gfsynr1  = 0x0054u,
	kIOQcomSmmuGr0SmrBase  = 0x0800u,
	kIOQcomSmmuGr0S2crBase = 0x0c00u,

	/* GR1 offsets (4K pageSize) */
	kIOQcomSmmuGr1CbarBase  = 0x1000u,
	kIOQcomSmmuGr1Cba2rBase = 0x1800u,

	/* sCR0 fields */
	kIOQcomSmmuScr0ClientPd = 0x00000001u,
	kIOQcomSmmuScr0Usfcfg   = 0x00000400u,

	/* S2CR TYPE [17:16] */
	kIOQcomSmmuS2crTrans   = 0u,
	kIOQcomSmmuS2crBypass  = 1u,
	kIOQcomSmmuS2crFault   = 2u,
};

enum IOQcomSmmuSlotState : uint32_t {
	kIOQcomSmmuSlotFree      = 0u,
	kIOQcomSmmuSlotReserved  = 1u,
	kIOQcomSmmuSlotAllocated = 2u,
};

enum IOQcomSmmuPmAttachState : uint32_t {
	kIOQcomSmmuPmDetached = 0u,
	kIOQcomSmmuPmDeferred = 1u,
	kIOQcomSmmuPmAttached = 2u,
	kIOQcomSmmuPmStopped  = 3u,
	kIOQcomSmmuPmFailed   = 4u,
};

struct IOQcomSmmuSmrSlot {
	uint32_t    state;
	uint32_t    sid;
	uint32_t    mask;
	uint32_t    s2cr;
	uint32_t    type;
	uint32_t    cb;
	uint64_t    token;
	const char *owner;
	bool        firmwareOwned;
};

struct IOQcomSmmuCbSlot {
	uint32_t    state;
	uint32_t    arrivalCbar;
	uint32_t    arrivalCba2r;
	uint32_t    smrRefCount;
	uint64_t    token;
	const char *owner;
	bool        firmwareOwned;
};

struct IOQcomSmmuFaultStatus {
	uint32_t scr0;
	uint32_t gfsr;
	uint32_t gfsynr0;
	uint32_t gfsynr1;
	bool     clientPortDisabled;
	bool     unidentifiedFault;
	bool     faultActive;
};

struct IOQcomSmmuSmrInfo {
	uint32_t    index;
	uint32_t    state;
	uint32_t    sid;
	uint32_t    mask;
	uint32_t    s2cr;
	uint32_t    type;
	uint32_t    cb;
	const char *owner;
	bool        firmwareOwned;
};

struct IOQcomSmmuCbInfo {
	uint32_t    index;
	uint32_t    state;
	uint32_t    arrivalCbar;
	uint32_t    arrivalCba2r;
	uint32_t    smrRefCount;
	const char *owner;
	bool        firmwareOwned;
};

struct IOQcomSmmuStreamLookup {
	bool        found;
	bool        firmwareOwned;
	uint32_t    smrIndex;
	uint32_t    smrSid;
	uint32_t    smrMask;
	uint32_t    type;
	uint32_t    cb;
	const char *owner;
};

struct IOQcomSmmuSnapshot {
	uint32_t basePa;
	uint32_t numSmr;
	uint32_t numCb;
	uint32_t pageSize;
	uint32_t grHalfSize;
	uint32_t oasBits;
	uint32_t iasBits;
	uint32_t scr0;
	uint32_t id0;
	uint32_t id1;
	uint32_t id2;
	uint32_t gfsr;
	uint32_t reservedSmrCount;
	uint32_t allocatedSmrCount;
	uint32_t freeSmrCount;
	uint32_t reservedCbCount;
	uint32_t allocatedCbCount;
	uint32_t freeCbCount;
	uint32_t writeCount;
	bool     ready;
};

struct IOQcomSmmuPowerPlaneState {
	uint32_t attachState;
	uint32_t powerStates;
	uint32_t currentState;
	uint32_t onCallbacks;
	uint32_t refusedTransitions;
	IOReturn lastRefusal;
	bool     pmInitialized;
	bool     joinedTree;
	bool     registeredDriver;
	bool     registryConnected;
	bool     offSupported;
	char     parentName[32];
};

class IOQcomSMMU : public IOService {
	OSDeclareDefaultStructors(IOQcomSMMU);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	/* Retained singleton accessor; caller must release() when non-NULL. */
	static IOQcomSMMU *copyController(void);

	/* Pure ARM SMMU-500 stream-matching helpers (no MMIO). */
	static bool streamsOverlap(uint32_t idA, uint32_t maskA, uint32_t idB, uint32_t maskB);
	static bool streamMatches(uint32_t sid, uint32_t smrId, uint32_t smrMask);
	static uint32_t decodeAddrSizeBits(uint32_t enc);

	/* Free CB / SMR reservation-aware allocators (S1: software ledger, 0 MMIO writes). */
	IOReturn allocateContextBank(const char *owner, uint32_t *cbOut, uint64_t *tokenOut);
	IOReturn releaseContextBank(uint32_t cb, uint64_t token);
	IOReturn allocateSmr(uint32_t sid, uint32_t mask, uint32_t cb, uint64_t cbToken,
	    const char *owner, uint32_t *smrOut, uint64_t *smrTokenOut);
	IOReturn releaseSmr(uint32_t smr, uint64_t smrToken);

	/* Read-only diagnostics & IOKit Power Plane state. */
	IOReturn queryGlobalFault(IOQcomSmmuFaultStatus *out);
	IOReturn querySmr(uint32_t smr, IOQcomSmmuSmrInfo *out);
	IOReturn queryContextBank(uint32_t cb, IOQcomSmmuCbInfo *out);
	IOReturn lookupStream(uint32_t sid, IOQcomSmmuStreamLookup *out);
	IOReturn copySnapshot(IOQcomSmmuSnapshot *out);
	IOReturn copyPowerPlaneState(IOQcomSmmuPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomSmmuPowerPlaneState *out);

private:
	vm_offset_t  fBase;
	IOSimpleLock *fLock;
	IOLock       *fPmLock;
	IOService    *fPmProvider;
	uint64_t     fNextToken;
	uint32_t     fNumSmr;
	uint32_t     fNumCb;
	uint32_t     fPageSize;
	uint32_t     fGrHalfSize;
	uint32_t     fOasBits;
	uint32_t     fIasBits;
	uint32_t     fArrivalScr0;
	uint32_t     fArrivalId0;
	uint32_t     fArrivalId1;
	uint32_t     fArrivalId2;
	uint32_t     fArrivalGfsr;
	uint32_t     fReservedSmrCount;
	uint32_t     fReservedCbCount;
	uint32_t     fWriteCount;
	uint32_t     fPmAttachState;
	uint32_t     fPmCurrentState;
	uint32_t     fPmOnCallbacks;
	uint32_t     fPmRefusedTransitions;
	IOReturn     fPmLastRefusal;
	bool         fReady;
	bool         fStopping;
	bool         fSuperStarted;
	bool         fPmInitialized;
	bool         fPmJoined;
	bool         fPmRegistered;
	bool         fPmStopping;
	IOQcomSmmuSmrSlot fSmrSlots[kIOQcomSmmuMaxSmr];
	IOQcomSmmuCbSlot  fCbSlots[kIOQcomSmmuMaxCb];

	uint32_t readRegister(uint32_t off) const;
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomSmmuPowerPlaneState *out) const;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_SMMU_H */
