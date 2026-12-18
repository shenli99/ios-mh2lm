/*
 * Qualcomm SM8150 generic GENI I2C Controller driver (Q3 + G3).
 *
 * ADT-driven child of IOQcomQUPv3:
 *   - Matches IOQcomGeniSEDevice nubs with compatible "qcom,i2c-geni" (zero
 *     hardcoded SE17 base, GPIO numbers, clock frequency, or GPII index).
 *   - 0 MMIO writes & 0 TLMM/clock/DMA calls at start(); attaches to
 *     gIOPowerPlane under IOPMrootDomain (refuses unsolicited OFF).
 *   - Coordinates IOQcomQUPv3 (clocks + GENI SE GSI mode), TLMMGPIOController
 *     (AGPIO pinmux save/restore), and IOQcomGPIDMA (I2C Config0 + I2C Go +
 *     DMA Buffer TREs & event completion).
 */
#ifndef IOQCOM_GENI_I2C_H
#define IOQCOM_GENI_I2C_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include "IOQcomQUPv3.h"
#include "IOQcomGPIDMA.h"
#include "IOQcomGeniI2cFifo.h"
#include "TLMMGPIOController.h"

enum : uint32_t {
	kIOQcomGeniI2cMaxControllers = 4u,
	kIOQcomGeniI2cMaxClients     = 8u,
	kIOQcomGeniI2cPackEn         = 0x3u,      /* I2C_PACK_EN = BIT(0)|BIT(1) */
	kIOQcomGeniI2cFlagStretch    = (1u << 2), /* STOP_STRETCH */

	/* M_IRQ_STATUS error bits reported in QUP_NOTIF (qcom-geni-se.h) */
	kIOQcomGeniI2cMGP1Nack       = (1u << 10),
	kIOQcomGeniI2cMGP3Proto      = (1u << 12),
	kIOQcomGeniI2cMGP4Arb        = (1u << 13),

	/* XFER_COMPLETE callback status error bits (i2c-qcom-geni.c:77) */
	kIOQcomGeniI2cCbNack         = (1u << 6),
	kIOQcomGeniI2cCbProto        = (1u << 8),
	kIOQcomGeniI2cCbArb          = (1u << 9),
	kIOQcomGeniI2cCbErrMask      = kIOQcomGeniI2cCbNack | kIOQcomGeniI2cCbProto | kIOQcomGeniI2cCbArb,

	kIOQcomGeniI2cXferTimeoutUs  = 100000u,   /* 100 ms per I2C transaction */
	kIOQcomGeniI2cDrainTimeoutUs = 5000u,     /* 5 ms companion EOB/EOT drain */
	kIOQcomGeniI2cMaxEvPerXfer   = 16u,
};

enum IOQcomGeniI2cPmAttachState : uint32_t {
	kIOQcomGeniI2cPmDetached = 0u,
	kIOQcomGeniI2cPmDeferred = 1u,
	kIOQcomGeniI2cPmAttached = 2u,
	kIOQcomGeniI2cPmStopped  = 3u,
	kIOQcomGeniI2cPmFailed   = 4u,
};

struct IOQcomGeniI2cClkTiming {
	uint32_t freqHz;
	uint8_t  clkDiv;
	uint8_t  tHigh;
	uint8_t  tLow;
	uint8_t  tCycle;
};

struct IOQcomGeniI2cSessionInfo {
	uint32_t wrapVer;
	uint32_t seProto;
	uint32_t seFwVer;
	uint32_t fifoDisable;
	uint32_t seWrites;
	uint32_t gpii;
	uint32_t smmuCb;
	uint32_t smmuSmr;
	uint32_t smmuSmrSe;
	bool     opened;
};

struct IOQcomGeniI2cProbeReport {
	IOQcomGeniI2cSessionInfo session;
	uint32_t txCount;
	uint32_t rxCount;
	uint32_t proto;
	uint32_t mode;
	uint32_t build;
	uint32_t maxWrite;
	char     part[17];
	bool     clocksRestored;
	bool     pinsRestored;
	bool     passed;
};

struct IOQcomGeniI2cStats {
	uint32_t txCount;
	uint32_t rxCount;
	uint32_t recoveryCount;
	uint32_t timeoutCount;
	uint32_t nackCount;
	bool     sessionOpen;
};

struct IOQcomGeniI2cPowerPlaneState {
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

class IOQcomGeniI2C;

/*
 * Generic ADT-driven I2C client nub published by IOQcomGeniI2C for each child
 * node under seN-i2c (e.g. synaptics-tcm with compatible "syna,tcm-i2c", reg=<0x20>).
 * Slave drivers match this nub via IONameMatch and never hardcode wrap/se/addr.
 */
class IOQcomGeniI2CDevice : public IOService {
	OSDeclareDefaultStructors(IOQcomGeniI2CDevice);
	friend class IOQcomGeniI2C;

public:
	bool initWithAdtNode(IOQcomGeniI2C *controller, IORegistryEntry *dtNode);
	bool compareName(OSString *name, OSString **matched = NULL) const APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOQcomGeniI2C *controller(void) const { return fController; }
	uint8_t        slaveAddress(void) const { return fSlaveAddr; }
	bool           hasValidAddress(void) const { return fValidAddr; }
	uint32_t       wrapperId(void) const;
	uint32_t       seId(void) const;
	uint32_t       clockFrequency(void) const;

	IOReturn openBus(IOQcomGeniI2cSessionInfo *out = NULL);
	IOReturn closeBus(bool *clocksRestoredOut = NULL, bool *pinsRestoredOut = NULL);
	IOReturn acquireBus(IOQcomGeniI2cSessionInfo *out = NULL);
	IOReturn releaseBus(bool *clocksRestoredOut = NULL, bool *pinsRestoredOut = NULL);
	IOReturn writeBytes(const uint8_t *tx, uint32_t txLen, bool stretch = false);
	IOReturn readBytes(uint8_t *rx, uint32_t rxLen, bool stretch = false);
	IOReturn transfer(const uint8_t *tx, uint32_t txLen, uint8_t *rx, uint32_t rxLen);
	IOReturn recoverBus(void);

	void clearController(void) { fController = NULL; }

private:
	IOQcomGeniI2C *fController;
	uint8_t        fSlaveAddr;
	bool           fValidAddr;
};

class IOQcomGeniI2C : public IOService {
	OSDeclareDefaultStructors(IOQcomGeniI2C);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	/* Retained controller lookup by (wrapperId, seId); caller must release(). */
	static IOQcomGeniI2C *copyController(uint32_t wrapperId, uint32_t seId);
	static bool lookupClockTiming(uint32_t freqHz, IOQcomGeniI2cClkTiming *out);

	/* Session lifecycle (exclusive open/close, plus refcounted shared-bus acquire/release). */
	IOReturn openSession(IOQcomGeniI2cSessionInfo *out = NULL);
	IOReturn closeSession(bool *clocksRestoredOut = NULL, bool *pinsRestoredOut = NULL);
	IOReturn acquireSession(IOQcomGeniI2cSessionInfo *out = NULL);
	IOReturn releaseSession(bool *clocksRestoredOut = NULL, bool *pinsRestoredOut = NULL);

	/* Generic hardware GPI DMA I2C transactions (session must be open). */
	IOReturn writeBytes(uint8_t addr7, const uint8_t *tx, uint32_t txLen, bool stretch = false);
	IOReturn readBytes(uint8_t addr7, uint8_t *rx, uint32_t rxLen, bool stretch = false);
	IOReturn transfer(uint8_t addr7, const uint8_t *tx, uint32_t txLen,
	    uint8_t *rx, uint32_t rxLen);
	IOReturn recoverBus(void);
	void     copyStats(IOQcomGeniI2cStats *out) const;

	/* Non-invasive S3618 TouchComm v1 hardware I2C Write+Read verification. */
	IOReturn probeS3618Touch(IOQcomGeniI2cProbeReport *out = NULL);

	IOReturn copyPowerPlaneState(IOQcomGeniI2cPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomGeniI2cPowerPlaneState *out);

	uint32_t wrapperId(void) const { return fWrapperId; }
	uint32_t seId(void) const { return fSeId; }
	uint32_t clockFrequency(void) const { return fClockHz; }
	uint32_t publishedClientCount(void) const { return fClientCount; }
	IOQcomGeniI2CDevice *clientAt(uint32_t idx) const {
		return (idx < fClientCount) ? fClients[idx] : NULL;
	}

private:
	IOLock                  *fLock;
	IOLock                  *fPmLock;
	IOService               *fPmProvider;
	IOQcomGeniSEDevice      *fNub;
	IOQcomQUPv3             *fWrapper;
	IOQcomGPIDMA            *fDma;
	IOQcomGeniI2CDevice     *fClients[kIOQcomGeniI2cMaxClients];
	uint32_t                 fClientCount;
	AGPIO                   *fSdaPin;
	AGPIO                   *fSclPin;
	struct tlmm_pin_config   fSavedSda;
	struct tlmm_pin_config   fSavedScl;
	vm_offset_t              fSeBase;
	uint64_t                 fSePhysBase;
	uint64_t                 fSePhysSize;
	uint32_t                 fWrapperId;
	uint32_t                 fSeId;
	uint32_t                 fClockHz;
	uint32_t                 fSdaGpio;
	uint32_t                 fSclGpio;
	uint32_t                 fPinFunc;
	uint32_t                 fGpii;
	uint32_t                 fIrqIndex;
	bool                     fFifoMode;
	IOQcomGeniI2cClkTiming   fTiming;
	IOWorkLoop              *fFifoWorkLoop;
	IOCommandGate           *fFifoGate;
	IOFilterInterruptEventSource *fFifoIrqSource;
	bool                     fFifoGateAdded;
	bool                     fFifoIrqAdded;
	uint32_t                 fFifoTxWm;
	const uint8_t           *fFifoTxBuf;
	uint8_t                 *fFifoRxBuf;
	uint32_t                 fFifoLen;
	uint32_t                 fFifoPos;
	uint32_t                 fFifoErrKind;
	bool                     fFifoIsRead;
	bool                     fFifoActive;
	bool                     fFifoDone;
	uint32_t                 fFifoIrqCount;
	uint32_t                 fTxCount;
	uint32_t                 fRxCount;
	uint32_t                 fRecoveryCount;
	uint32_t                 fTimeoutCount;
	uint32_t                 fNackCount;
	uint32_t                 fSessionRefCount;
	IOQcomGeniI2cSessionInfo fSessionInfo;
	uint32_t                 fPmAttachState;
	uint32_t                 fPmCurrentState;
	uint32_t                 fPmOnCallbacks;
	uint32_t                 fPmRefusedTransitions;
	IOReturn                 fPmLastRefusal;
	bool                     fReady;
	bool                     fStopping;
	bool                     fSuperStarted;
	bool                     fSessionOpen;
	bool                     fClocksHeld;
	bool                     fPinsActive;
	bool                     fDmaOpen;
	bool                     fCfgSent;
	bool                     fPmInitialized;
	bool                     fPmJoined;
	bool                     fPmRegistered;
	bool                     fPmStopping;

	IOReturn buildConfig0TreLocked(IOQcomGpiTre *out) const;
	IOReturn decodeEventError(const IOQcomGpiDecodedEvent &ev) const;
	IOReturn writeLocked(uint8_t addr7, const uint8_t *tx, uint32_t txLen, bool stretch);
	IOReturn readLocked(uint8_t addr7, uint8_t *rx, uint32_t rxLen, bool stretch);
	IOReturn fifoInitHwLocked(void);
	void     fifoTeardownIrqLocked(void);
	IOReturn fifoXferLocked(uint8_t addr7, bool isRead, uint8_t *buf, uint32_t len, bool stretch);
	static IOReturn fifoXferGateAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);
	static bool     fifoIrqFilter(OSObject *owner, IOFilterInterruptEventSource *src);
	static void     fifoIrqAction(OSObject *owner, IOInterruptEventSource *src, int count);
	IOReturn openLocked(IOQcomGeniI2cSessionInfo *out);
	IOReturn closeLocked(bool *clocksRestoredOut, bool *pinsRestoredOut);
	uint32_t publishI2cClients(IOQcomGeniSEDevice *nub);
	void     detachClients(void);
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomGeniI2cPowerPlaneState *out) const;

	static IOSimpleLock  *globalLock(void);
	static IOQcomGeniI2C *sControllers[kIOQcomGeniI2cMaxControllers];
	static IOSimpleLock  *sGlobalLock;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_GENI_I2C_H */
