/*
 * Qualcomm SM8150 apps_smmu (ARM SMMU-500 @ 0x15000000) single-writer IOKit driver.
 *
 * S1 + S3 + S4 contract:
 *   - Exclusive hardware owner of apps_smmu (0x15000000); competing instances refused.
 *   - 0 MMIO writes at start(): maps GR0+GR1 (0x2000) read-only, snapshots
 *     hardware geometry and permanently locks every firmware/ABL-occupied SMR
 *     and CB (on mh2lm real silicon: SMR[0..5] and CB0..CB3, incl. MDSS CB2/USB CB3).
 *   - S3/S4 controlled hardware programming:
 *       * Physically maps ONLY HLOS-allocated CB_k (0x15080000 + k*0x1000);
 *         ABL CB0..CB3 are never mapped and all GR0/GR1 writes reject firmware slots.
 *       * Strict ARM SMMU-500 programming order (CBA2R -> CBAR -> TTBCR2 -> TTBCR
 *         -> TTBR0/1 -> MAIR0/1 -> clear FSR -> SCTLR -> TLBIASID/TLBSYNC) with
 *         hardware readback verification.
 *       * Strict SMR bind/unbind order (S2CR before SMR VALID on bind; SMR=0 before
 *         S2CR=0 + TLBI on unbind) with hardware readback verification.
 *       * Coherent 4K DMA/IOVA buffer allocator + IOQcomIommuDomain kernel page ops
 *         ready for QUPv3_2 / GPI DMA (G2/Q2).
 *   - Attached to gIOPowerPlane under IOPMrootDomain (refuses unsolicited OFF).
 */
#ifndef IOQCOM_SMMU_H
#define IOQCOM_SMMU_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Read-only C fault diagnostic facade (0 writes). */
int sweet_smmu_query_fault(uint32_t *scr0_out, uint32_t *gfsr_out,
    uint32_t *gfsynr0_out, uint32_t *gfsynr1_out);

#ifdef __cplusplus
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include "IOQcomIommuDomain.h"

class IOBufferMemoryDescriptor;

enum : uint32_t {
	kIOQcomSmmuPa            = 0x15000000u, /* apps_smmu */
	kIOQcomGpuSmmuPa         = 0x02ca0000u, /* kgsl_smmu (Adreno 640 / GMU) */
	kIOQcomGpuSmmuGccPa      = 0x00171000u, /* GCC GPU clock status page */
	kIOQcomGpuSmmuGccOffAhb  = 0x00000004u, /* GCC_GPU_CFG_AHB_CBCR */
	kIOQcomGpuSmmuGccOffMem  = 0x0000000cu, /* GCC_GPU_MEMNOC_GFX_CBCR */
	kIOQcomGpuSmmuGccOffSnoc = 0x00000018u, /* GCC_GPU_SNOC_DVM_GFX_CBCR */
	kIOQcomGpuSmmuGccOffDdr  = 0x00000154u, /* GCC_DDRSS_GPU_AXI_CBCR */
	kIOQcomGpuSmmuCbcrOff    = 0x80000000u, /* CLK_OFF bit 31 */
	kIOQcomSmmuMaxInstances  = 4u,
	kIOQcomSmmuGrSize        = 0x00002000u, /* GR0 (4K) + GR1 (4K) */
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

	/* GR1 encodings (arm-smmu-regs.h) */
	kIOQcomSmmuCba2rRw64    = 0x00000001u,
	kIOQcomSmmuCbarS1Bypass = (1u << 16) | (0xfu << 12) | (3u << 8), /* 0x0001f300 */

	/* Context Bank page offsets (relative to CB_k base) */
	kIOQcomSmmuCbSctlr      = 0x0000u,
	kIOQcomSmmuCbActlr      = 0x0004u,
	kIOQcomSmmuCbResume     = 0x0008u,
	kIOQcomSmmuCbTtbcr2     = 0x0010u,
	kIOQcomSmmuCbTtbr0      = 0x0020u,
	kIOQcomSmmuCbTtbr1      = 0x0028u,
	kIOQcomSmmuCbTtbcr      = 0x0030u,
	kIOQcomSmmuCbMair0      = 0x0038u,
	kIOQcomSmmuCbMair1      = 0x003cu,
	kIOQcomSmmuCbFsr        = 0x0058u,
	kIOQcomSmmuCbFar        = 0x0060u,
	kIOQcomSmmuCbFsynr0     = 0x0068u,
	kIOQcomSmmuCbTlbiasid   = 0x0610u,
	kIOQcomSmmuCbTlbsync    = 0x07f0u,
	kIOQcomSmmuCbTlbstatus  = 0x07f4u,
	kIOQcomSmmuTlbActive    = 0x00000001u,
	kIOQcomSmmuTlbSyncTries = 500u,

	/* CB_FSR / CB_RESUME encodings (arm-smmu-regs.h) */
	kIOQcomSmmuCbResumeTerminate = 0x00000001u,
	kIOQcomSmmuFsrSs             = 0x40000000u,
	kIOQcomSmmuFsrFaultMask      = 0xc00001feu,

	/* sCR0 fields */
	kIOQcomSmmuScr0ClientPd = 0x00000001u,
	kIOQcomSmmuScr0Gfre     = 0x00000002u,
	kIOQcomSmmuScr0Gcfgfre  = 0x00000020u,
	kIOQcomSmmuScr0Usfcfg   = 0x00000400u,
	kIOQcomSmmuScr0Smcfcfg  = 0x00200000u,

	/* S2CR TYPE [17:16] */
	kIOQcomSmmuS2crTrans   = 0u,
	kIOQcomSmmuS2crBypass  = 1u,
	kIOQcomSmmuS2crFault   = 2u,

	/* SM8150 QUPv3_2 Stream IDs & gpi_dma2 DT IOVA window */
	kIOQcomSmmuSidQup2Se   = 0x07a3u,
	kIOQcomSmmuSidQup2Gpi  = 0x07b6u,
	kIOQcomSmmuQup2IovaBase = 0x00100000u,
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
	uint32_t    arrivalSmr;
	uint32_t    arrivalS2cr;
	uint32_t    s2cr;
	uint32_t    type;
	uint32_t    cb;
	uint64_t    token;
	const char *owner;
	bool        firmwareOwned;
	bool        hwProgrammed;
};

struct IOQcomSmmuCbSlot {
	uint32_t    state;
	uint32_t    arrivalCbar;
	uint32_t    arrivalCba2r;
	uint32_t    smrRefCount;
	uint32_t    hwSmrRefCount;
	uint16_t    asid;
	uint64_t    token;
	vm_offset_t cbBase;
	const char *owner;
	bool        firmwareOwned;
	bool        hwProgrammed;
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

struct IOQcomSmmuCbFaultStatus {
	uint32_t fsr;
	uint64_t far;
	uint32_t fsynr0;
	uint32_t sctlr;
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
	bool        hwProgrammed;
};

struct IOQcomSmmuCbInfo {
	uint32_t    index;
	uint32_t    state;
	uint32_t    arrivalCbar;
	uint32_t    arrivalCba2r;
	uint32_t    smrRefCount;
	uint32_t    hwSmrRefCount;
	const char *owner;
	bool        firmwareOwned;
	bool        hwProgrammed;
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

struct IOQcomSmmuDmaBuffer {
	void     *va;
	uint64_t  pa;
	uint64_t  iova;
	size_t    size;
	void     *cookie;
	bool      mapped;
};

struct IOQcomSmmuS3S4Report {
	uint32_t cb;
	uint16_t asid;
	uint32_t smrGpi;
	uint32_t smrSe;
	uint64_t iova;
	uint64_t dmaPa;
	uint64_t ttbr0Readback;
	uint32_t sctlrReadback;
	uint32_t cbFsr;
	uint32_t gfsrBefore;
	uint32_t gfsrAfter;
	uint32_t writes;
	bool     ablIntact;
	bool     passed;
};

class IONotifier;
template <typename T>
struct IOQcomSingletonSlot;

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

	/* Board publication & controlled S3+S4 verification. */
	static int startPlatform(void);
	static int verifyS3S4(void);

	/* Retained instance accessors; caller must release() when non-NULL.
	 * copyController() returns apps_smmu (0x15000000) for backward compatibility;
	 * copyControllerByPa() / copyGpuController() address multi-instance SMMUs (S5).
	 * watchController() / waitForController() filter by "sweet,smmu-role" so
	 * gpu-smmu never spuriously wakes an apps-smmu consumer. */
	static IOQcomSMMU *copyController(void);
	static IOQcomSMMU *copyControllerByPa(vm_offset_t physBase);
	static IOQcomSMMU *copyGpuController(void);
	static IONotifier *watchController(bool (*cb)(void *ctx, IOQcomSMMU *ctrl), void *ctx);
	static IONotifier *watchGpuController(bool (*cb)(void *ctx, IOQcomSMMU *ctrl), void *ctx);
	static IOQcomSMMU *waitForController(uint64_t timeoutNs = 5000000000ULL);
	static IOQcomSMMU *waitForGpuController(uint64_t timeoutNs = 5000000000ULL);
	static uint32_t    instanceCount(void);

	/* S5/G1: deferred clock-gated SMMU activation & clean CX-collapse deactivation. */
	IOReturn activateDeferredHardware(void);
	IOReturn deactivateDeferredHardware(void);
	bool     isDeferredClockGate(void) const { return fDeferredClockGate; }
	vm_offset_t getPhysBase(void) const { return fPhysBase; }
	const char *getInstanceName(void) const { return fInstanceName; }

	/* Kernel 4K DMA-safe page-table allocator ops for IOQcomIommuDomain (S4). */
	static const IOQcomIommuPageOps *kernelPageOps(void);

	/* Pure ARM SMMU-500 stream-matching helpers (no MMIO). */
	static bool streamsOverlap(uint32_t idA, uint32_t maskA, uint32_t idB, uint32_t maskB);
	static bool streamMatches(uint32_t sid, uint32_t smrId, uint32_t smrMask);
	static uint32_t decodeAddrSizeBits(uint32_t enc);

	/* Free CB / SMR reservation-aware allocators (0 MMIO writes). */
	IOReturn allocateContextBank(const char *owner, uint32_t *cbOut, uint64_t *tokenOut);
	IOReturn allocateSpecificContextBank(uint32_t cb, const char *owner, uint64_t *tokenOut);
	IOReturn releaseContextBank(uint32_t cb, uint64_t token);
	IOReturn allocateSmr(uint32_t sid, uint32_t mask, uint32_t cb, uint64_t cbToken,
	    const char *owner, uint32_t *smrOut, uint64_t *smrTokenOut);
	IOReturn releaseSmr(uint32_t smr, uint64_t smrToken);

	/* S3/S4 controlled hardware programming (strictly rejects firmware/ABL slots). */
	IOReturn programContextBank(uint32_t cb, uint64_t cbToken,
	    const IOQcomIommuContextRegs &regs);
	IOReturn unprogramContextBank(uint32_t cb, uint64_t cbToken);
	IOReturn programSmr(uint32_t smr, uint64_t smrToken);
	IOReturn unprogramSmr(uint32_t smr, uint64_t smrToken);
	IOReturn tlbSyncContextBank(uint32_t cb, uint64_t cbToken);

	/* S4 coherent DMA buffer allocate/map/unmap/free helpers. */
	static IOReturn allocDmaBuffer(size_t size, IOQcomSmmuDmaBuffer *out);
	static void     freeDmaBuffer(IOQcomSmmuDmaBuffer *buf);
	IOReturn mapDmaBuffer(IOQcomIommuDomain *domain, uint32_t cb, uint64_t cbToken,
	    uint64_t iova, uint32_t flags, IOQcomSmmuDmaBuffer *buf);
	IOReturn unmapDmaBuffer(IOQcomIommuDomain *domain, uint32_t cb, uint64_t cbToken,
	    IOQcomSmmuDmaBuffer *buf);

	/* Controlled S3+S4 QUPv3_2 verification: bind CB4 + SMR[6..7] -> verify -> unbind. */
	IOReturn runS3S4Qup2Verification(IOQcomSmmuS3S4Report *out = NULL);

	/* Read-only diagnostics & IOKit Power Plane state. */
	IOReturn queryGlobalFault(IOQcomSmmuFaultStatus *out);
	IOReturn queryContextFault(uint32_t cb, IOQcomSmmuCbFaultStatus *out);
	IOReturn querySmr(uint32_t smr, IOQcomSmmuSmrInfo *out);
	IOReturn queryContextBank(uint32_t cb, IOQcomSmmuCbInfo *out);
	IOReturn lookupStream(uint32_t sid, IOQcomSmmuStreamLookup *out);
	IOReturn copySnapshot(IOQcomSmmuSnapshot *out);
	IOReturn copyPowerPlaneState(IOQcomSmmuPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomSmmuPowerPlaneState *out);

private:
	vm_offset_t  fBase;
	vm_offset_t  fPhysBase;
	vm_size_t    fMapSize;
	vm_offset_t  fClockGatePa;
	const char   *fInstanceName;
	uint32_t     fGpuGccCfgAhb;
	uint32_t     fGpuGccMemnoc;
	uint32_t     fGpuGccSnoc;
	uint32_t     fGpuGccDdrss;
	IOLock       *fLock;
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
	bool         fDeferredClockGate;
	bool         fStopping;
	bool         fSuperStarted;
	bool         fPmInitialized;
	bool         fPmJoined;
	bool         fPmRegistered;
	bool         fPmStopping;
	IOQcomSmmuSmrSlot fSmrSlots[kIOQcomSmmuMaxSmr];
	IOQcomSmmuCbSlot  fCbSlots[kIOQcomSmmuMaxCb];

	uint32_t readRegister(uint32_t off) const;
	void     writeGrSmrOrS2crLocked(uint32_t smr, uint32_t off, uint32_t val);
	void     writeGr1CbLocked(uint32_t cb, uint32_t off, uint32_t val);
	uint32_t readCb32Locked(uint32_t cb, uint32_t off) const;
	uint64_t readCb64Locked(uint32_t cb, uint32_t off) const;
	void     writeCb32Locked(uint32_t cb, uint32_t off, uint32_t val);
	void     writeCb64Locked(uint32_t cb, uint32_t off, uint64_t val);
	IOReturn tlbSyncLocked(uint32_t cb);
	IOReturn scanArrivalHardwareLocked(void);
	bool     probeGpuClocksOn(uint32_t *cfgAhbOut, uint32_t *memnocOut,
	    uint32_t *snocOut, uint32_t *ddrssOut) const;
	bool     verifyAblSlotsIntactLocked(void) const;
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomSmmuPowerPlaneState *out) const;

	static IOQcomSingletonSlot<IOQcomSMMU> &slotForPa(vm_offset_t pa);
	static IOQcomSingletonSlot<IOQcomSMMU> sAppsSlot;
	static IOQcomSingletonSlot<IOQcomSMMU> sGpuSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_SMMU_H */
