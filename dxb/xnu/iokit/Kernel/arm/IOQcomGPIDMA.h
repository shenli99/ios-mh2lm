/*
 * Qualcomm SM8150 QUPv3_2 GPI DMA (GSI) hardware engine (G2).
 *
 * Single MMIO owner of HLOS GPII 1 (0x00c24000, size 0x4000, QUPv3_2 gpi_dma2):
 *   - Strictly refuses secure/TZ GPII instances (gpii-mask 0xfa -> GPII 0/2 forbidden).
 *   - 0 MMIO writes at start(): registers singleton and attaches to gIOPowerPlane
 *     under IOPMrootDomain (refuses unsolicited OFF); never touches 0x00c24000 while
 *     QUPv3_2 clocks are off.
 *   - Coordinates all 4 platform layers cleanly:
 *       1) IOQcomQupClock (M_AHB + S_AHB + SE17 S0 clocks on/off)
 *       2) IOQcomSMMU + IOQcomIommuDomain (free CB + SMR 0x07b6 Stage-1 4K IOVA
 *          window 0x100000..0x103000 for EV/TX/RX coherent DMA rings)
 *       3) IOQcomGpiRing + IOQcomGpiChannelFsm (TRE/ERE rings & strict FSM)
 *       4) GPII 1 hardware command engine (EV ALLOCATE/DE_ALLOC, CH0/CH1
 *          ALLOCATE/START/STOP/RESET/DE_ALLOC, doorbell & polled event drain)
 */
#ifndef IOQCOM_GPI_DMA_H
#define IOQCOM_GPI_DMA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include "IOQcomGpiRing.h"
#include "IOQcomIommuDomain.h"
#include "IOQcomSMMU.h"
#include "IOQcomQupClock.h"

enum : uint32_t {
	/* QUPv3_0 gpi_dma0 @ 0x00800000 (sm8150.dtsi:3536) */
	kIOQcomGpi0TopPa          = 0x00800000u,
	kIOQcomGpi0Gpii1Pa        = 0x00824000u, /* 0x00800000 + 0x20000 + 0x4000*1 */
	kIOQcomGpi0Se4Seid        = 4u,

	/* QUPv3_2 gpi_dma2 @ 0x00c00000 (sm8150.dtsi:3572) */
	kIOQcomGpi2TopPa          = 0x00c00000u,
	kIOQcomGpi2GpiiStride     = 0x00004000u,
	kIOQcomGpi2GpiiBaseOff    = 0x00020000u,
	kIOQcomGpi2HlosMask       = 0x000000fau, /* bits 1,3,4,5,6,7; GPII 0 & 2 are TZ/secure */
	kIOQcomGpi2DefaultGpii    = 1u,          /* HLOS GPII 1 @ 0x00c24000 */
	kIOQcomGpi2Gpii1Pa        = 0x00c24000u,
	kIOQcomGpi2GpiiSize       = 0x00004000u,
	kIOQcomGpi2NumChannels    = 2u,          /* CH0 = TX OUT, CH1 = RX IN */

	/* SE17 I2C GPI parameters (sm8150-qupv3.dtsi:797) */
	kIOQcomGpi2Se17Seid       = 0u,
	kIOQcomGpi2ProtoI2c       = 3u,
	kIOQcomGpi2TxRingElems    = 64u,         /* 1024 B */
	kIOQcomGpi2RxRingElems    = 64u,         /* 1024 B */
	kIOQcomGpi2EvRingElems    = 128u,        /* 2048 B */
	kIOQcomGpi2EvRingIova     = 0x00100000u,
	kIOQcomGpi2TxRingIova     = 0x00101000u,
	kIOQcomGpi2RxRingIova     = 0x00102000u,
	kIOQcomGpi2DataIova       = 0x00103000u,
	kIOQcomGpi2MaxDataBytes   = 0x00001000u,

	/* GPII-relative MMIO offsets (verbatim msm_gpi_mmio.h) */
	kIOQcomGpiOffCh0Cntxt     = 0x0000u,
	kIOQcomGpiOffChStride     = 0x0080u,
	kIOQcomGpiOffEv0Cntxt     = 0x1000u,
	kIOQcomGpiOffCntxt0Cfg    = 0x0000u,
	kIOQcomGpiOffCntxt1Len    = 0x0004u,
	kIOQcomGpiOffCntxt2BaseLo = 0x0008u,
	kIOQcomGpiOffCntxt3BaseHi = 0x000cu,
	kIOQcomGpiOffCntxt4RpLo   = 0x0010u,
	kIOQcomGpiOffCntxt5RpHi   = 0x0014u,
	kIOQcomGpiOffCntxt8IntMod = 0x0020u,
	kIOQcomGpiOffCntxt10MsiLo = 0x0028u,
	kIOQcomGpiOffCntxt11MsiHi = 0x002cu,
	kIOQcomGpiOffCntxt12RpUpLo= 0x0030u,
	kIOQcomGpiOffCntxt13RpUpHi= 0x0034u,
	kIOQcomGpiOffChQos        = 0x005cu,
	kIOQcomGpiOffChScratch0   = 0x0060u,
	kIOQcomGpiOffChScratch1   = 0x0064u,
	kIOQcomGpiOffChScratch2   = 0x0068u,
	kIOQcomGpiOffChScratch3   = 0x006cu,

	kIOQcomGpiOffChDbBase     = 0x2000u,     /* + 8*k (LSB), +4 (MSB) */
	kIOQcomGpiOffEvDbBase     = 0x2100u,     /* +0 (LSB), +4 (MSB) */
	kIOQcomGpiOffChCmd        = 0x3008u,
	kIOQcomGpiOffEvCmd        = 0x3010u,
	kIOQcomGpiOffTypeIrq      = 0x3080u,
	kIOQcomGpiOffTypeIrqMsk   = 0x3088u,
	kIOQcomGpiOffSrcChIrq     = 0x3090u,
	kIOQcomGpiOffSrcEvIrq     = 0x3094u,
	kIOQcomGpiOffSrcChIrqMsk  = 0x3098u,
	kIOQcomGpiOffSrcEvIrqMsk  = 0x309cu,
	kIOQcomGpiOffSrcChIrqClr  = 0x30a0u,
	kIOQcomGpiOffSrcEvIrqClr  = 0x30a4u,
	kIOQcomGpiOffSrcIeobIrq   = 0x30b0u,
	kIOQcomGpiOffSrcIeobMsk   = 0x30b8u,
	kIOQcomGpiOffSrcIeobClr   = 0x30c0u,
	kIOQcomGpiOffGlobIrqStts  = 0x3100u,
	kIOQcomGpiOffGlobIrqEn    = 0x3108u,
	kIOQcomGpiOffGlobIrqClr   = 0x3110u,
	kIOQcomGpiOffGpiiIrqStts  = 0x3118u,
	kIOQcomGpiOffGpiiIrqEn    = 0x3120u,
	kIOQcomGpiOffGpiiIrqClr   = 0x3128u,
	kIOQcomGpiOffIntSet       = 0x3180u,
	kIOQcomGpiOffMsiBaseLo    = 0x3188u,
	kIOQcomGpiOffMsiBaseHi    = 0x318cu,
	kIOQcomGpiOffErrorLog     = 0x3200u,
	kIOQcomGpiOffErrorLogClr  = 0x3210u,
	kIOQcomGpiOffScratch0     = 0x3400u,
	kIOQcomGpiOffScratch1     = 0x3404u,

	/* Hardware command opcodes (msm_gpi_mmio.h) */
	kIOQcomGpiHwOpAllocate    = 0x00u,
	kIOQcomGpiHwOpStart       = 0x01u,
	kIOQcomGpiHwOpStop        = 0x02u,
	kIOQcomGpiHwOpReset       = 0x09u,
	kIOQcomGpiHwOpDealloc     = 0x0au,

	/* Type IRQ mask bits */
	kIOQcomGpiIrqChCtrl       = 0x01u,
	kIOQcomGpiIrqEvCtrl       = 0x02u,
	kIOQcomGpiIrqGlob         = 0x04u,
	kIOQcomGpiIrqIeob         = 0x08u,
	kIOQcomGpiIrqGeneral      = 0x40u,
	kIOQcomGpiIrqDefaultMsk   = 0x4fu,

	kIOQcomGpiCmdPollTries    = 5000u,       /* 5000 * 10 us = 50 ms */
};

enum IOQcomGpiDmaPmAttachState : uint32_t {
	kIOQcomGpiDmaPmDetached = 0u,
	kIOQcomGpiDmaPmDeferred = 1u,
	kIOQcomGpiDmaPmAttached = 2u,
	kIOQcomGpiDmaPmStopped  = 3u,
	kIOQcomGpiDmaPmFailed   = 4u,
};

struct IOQcomGpiDmaOpenInfo {
	uint32_t gpii;
	uint32_t cb;
	uint32_t smr;
	uint32_t smrSe;
	uint32_t evState;
	uint32_t ch0State;
	uint32_t ch1State;
	uint32_t errorLog;
	uint32_t globIrq;
	uint32_t smmuGfsr;
	uint32_t smmuCbFsr;
	bool     opened;
};

struct IOQcomGpiDmaG2Report {
	IOQcomGpiDmaOpenInfo openInfo;
	bool     deallocated;
	bool     clocksRestored;
	uint32_t gfsrAfter;
	uint32_t writes;
	bool     passed;
};

struct IOQcomGpiDmaPowerPlaneState {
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

class IONotifier;

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomGPIDMA : public IOService {
	OSDeclareDefaultStructors(IOQcomGPIDMA);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	static IOQcomGPIDMA *copyController(void);
	static IOQcomGPIDMA *copyControllerForWrapper(uint32_t wrapperId);
	static IONotifier   *watchController(bool (*cb)(void *ctx, IOQcomGPIDMA *ctrl), void *ctx);
	static IOQcomGPIDMA *waitForController(uint64_t timeoutNs = 5000000000ULL);
	static bool isHlosGpiiAllowed(uint32_t gpii);
	bool isSessionOpen(void);
	uint32_t wrapperId(void) const { return fWrapperId; }

	/* Open/close GPI DMA session on HLOS GPII (clocks + SMMU + EV/CH0/CH1 + 4K data buf). */
	IOReturn openChannel(uint32_t gpii, uint32_t seId, uint32_t proto, IOQcomGpiDmaOpenInfo *out = NULL);
	IOReturn closeChannel(bool *clocksRestoredOut = NULL);
	IOReturn openSe17I2c(IOQcomGpiDmaOpenInfo *out = NULL);
	IOReturn closeSe17I2c(bool *clocksRestoredOut = NULL);

	/* Coherent 4K DMA data buffer helpers (mapped at kIOQcomGpi2DataIova). */
	uint64_t dataBufferIova(void) const;
	IOReturn writeDataBuffer(const void *src, uint32_t len);
	IOReturn prepareRxDataBuffer(uint32_t len);
	IOReturn readDataBuffer(void *dst, uint32_t len);

	/* Ring submission, polled event (with TX/RX RP advance), and error reset helpers. */
	IOReturn submitTxTres(const IOQcomGpiTre *tres, uint32_t count);
	IOReturn submitRxTres(const IOQcomGpiTre *tres, uint32_t count);
	IOReturn pollEvent(IOQcomGpiDecodedEvent *out, uint32_t timeoutUs);
	IOReturn resetChannels(void);
	uint32_t resetCount(void) const { return fResetCount; }

	IOReturn copyPowerPlaneState(IOQcomGpiDmaPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomGpiDmaPowerPlaneState *out);

private:
	IOLock            *fLock;
	IOLock            *fPmLock;
	IOService         *fPmProvider;
	vm_offset_t        fGpiiBase;
	vm_offset_t        fGpiiPhysBase;
	uint32_t           fWrapperId;
	uint32_t           fGpiiIndex;
	uint32_t           fAllowedSeId;
	uint32_t           fSmmuSidGpi;
	uint32_t           fSmmuSidSe;
	uint32_t           fClkMask;
	IOQcomQupClock    *fClkCtrl;
	IOQcomSMMU        *fSmmuCtrl;
	IOQcomIommuDomain  fDomain;
	IOQcomSmmuDmaBuffer fEvBuf;
	IOQcomSmmuDmaBuffer fTxBuf;
	IOQcomSmmuDmaBuffer fRxBuf;
	IOQcomSmmuDmaBuffer fDataBuf;
	IOQcomGpiEventRing fEvRing;
	IOQcomGpiTreRing   fTxRing;
	IOQcomGpiTreRing   fRxRing;
	IOQcomGpiChannelFsm fChFsm[kIOQcomGpi2NumChannels];
	uint32_t           fCb;
	uint64_t           fCbToken;
	uint32_t           fSmr;
	uint64_t           fSmrToken;
	uint32_t           fSmrSe;
	uint64_t           fSmrSeToken;
	uint32_t           fSeId;
	uint32_t           fProto;
	uint32_t           fResetCount;
	uint32_t           fWriteCount;
	uint32_t           fPmAttachState;
	uint32_t           fPmCurrentState;
	uint32_t           fPmOnCallbacks;
	uint32_t           fPmRefusedTransitions;
	IOReturn           fPmLastRefusal;
	bool               fReady;
	bool               fStopping;
	bool               fSuperStarted;
	bool               fOpened;
	bool               fClocksHeld;
	bool               fDomainInit;
	bool               fCbAlloc;
	bool               fCbProg;
	bool               fSmrAlloc;
	bool               fSmrProg;
	bool               fSmrSeAlloc;
	bool               fSmrSeProg;
	bool               fIrqConfigured;
	bool               fEvAlloc;
	bool               fChAlloc[kIOQcomGpi2NumChannels];
	bool               fChStarted[kIOQcomGpi2NumChannels];
	bool               fPmInitialized;
	bool               fPmJoined;
	bool               fPmRegistered;
	bool               fPmStopping;

	uint32_t readGpii(uint32_t off) const;
	void     writeGpii(uint32_t off, uint32_t val);
	IOReturn sendEvCmdLocked(uint32_t opcode, uint32_t expectedState, bool checkState, uint32_t *stateOut);
	IOReturn sendChCmdLocked(uint32_t chid, uint32_t opcode, uint32_t expectedState, bool checkState, uint32_t *stateOut);
	void     programChannelContextLocked(uint32_t ch);
	void     drainStaleEventsLocked(void);
	void     configureInterruptsLocked(void);
	void     disableInterruptsLocked(void);
	IOReturn closeLocked(bool *clocksRestoredOut);
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomGpiDmaPowerPlaneState *out) const;

	static IOQcomSingletonSlot<IOQcomGPIDMA> sSlot;
	static IOQcomSingletonSlot<IOQcomGPIDMA> sWrapperSlots[kIOQcomQupMaxWrappers];
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_GPI_DMA_H */
