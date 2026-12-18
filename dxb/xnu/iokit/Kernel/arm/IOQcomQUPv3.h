/*
 * Qualcomm SM8150 QUPv3 GENI Serial Engine Wrapper driver (Q2).
 *
 * ADT-driven Wrapper + per-protocol generic SE architecture:
 *   - IOQcomQUPv3 matches /arm-io/qupv3-<id> (compatible "qcom,qupv3-geni-se").
 *   - 0 MMIO writes & 0 unclocked bus accesses at start(); attaches to
 *     gIOPowerPlane under IOPMrootDomain (refuses unsolicited OFF).
 *   - Iterates its gIODTPlane child nodes and publishes an IOQcomGeniSEDevice
 *     nub for each child (e.g. se17-i2c with compatible "qcom,i2c-geni"), so
 *     generic protocol drivers (IOQcomGeniI2C, future SPI/UART) match cleanly
 *     from ADT without hardcoding SE addresses, clocks, or GPIOs.
 *   - Delegates QUPv3_2 GCC clocks to IOQcomQupClock and exposes common GENI
 *     SE hardware helpers (wrapper version read, SE info read, GSI mode select).
 */
#ifndef IOQCOM_QUPV3_H
#define IOQCOM_QUPV3_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceTreeSupport.h>

class IOQcomQUPv3;

enum : uint32_t {
	/* Wrapper register offsets (vendor qcom-geni-se.h) */
	kIOQcomQupWrapHwVerOff        = 0x0004u,

	/* Common GENI Serial Engine register offsets (qcom-geni-se.h) */
	kIOQcomGeniSeStatusOff        = 0x0040u,
	kIOQcomGeniIfFifoDisableRoOff = 0x0064u,
	kIOQcomGeniFwRevRoOff         = 0x0068u,
	kIOQcomGeniDmaModeEnOff       = 0x0258u,
	kIOQcomGeniMIrqEnOff          = 0x0614u,
	kIOQcomGeniMIrqClearOff       = 0x0618u,
	kIOQcomGeniSIrqEnOff          = 0x0644u,
	kIOQcomGeniSIrqClearOff       = 0x0648u,
	kIOQcomGeniIosOff             = 0x0908u,
	kIOQcomGeniDmaTxIrqClrOff     = 0x0c44u,
	kIOQcomGeniDmaRxIrqClrOff     = 0x0d44u,
	kIOQcomGeniGsiEventEnOff      = 0x0e18u,
	kIOQcomGeniSeIrqEnOff         = 0x0e1cu,

	/* GENI SE bitfields */
	kIOQcomGeniFifoIfDisable      = (1u << 0),
	kIOQcomGeniDmaModeEnBit       = (1u << 0),
	kIOQcomGeniGsiEventAllMask    = 0x0000000fu, /* DMA_RX|DMA_TX|GENI_M|GENI_S */
	kIOQcomGeniMClearGsiMask      = (1u << 0) | (1u << 26) | (1u << 27) | (1u << 30),
	kIOQcomGeniSClearGsiMask      = (1u << 0),

	/* GENI FW protocol types (enum se_protocol_types) */
	kIOQcomGeniProtoNone          = 0u,
	kIOQcomGeniProtoSpi           = 1u,
	kIOQcomGeniProtoUart          = 2u,
	kIOQcomGeniProtoI2c           = 3u,
	kIOQcomGeniProtoI3c           = 4u,

	kIOQcomQupMaxChildren         = 8u,
};

enum IOQcomQupPmAttachState : uint32_t {
	kIOQcomQupPmDetached = 0u,
	kIOQcomQupPmDeferred = 1u,
	kIOQcomQupPmAttached = 2u,
	kIOQcomQupPmStopped  = 3u,
	kIOQcomQupPmFailed   = 4u,
};

struct IOQcomGeniSeInfo {
	uint32_t fwRevRaw;
	uint32_t proto;
	uint32_t fwVersion;
	uint32_t fifoDisable;
	uint32_t dmaModeEn;
	uint32_t gsiEventEn;
	uint32_t status;
	uint32_t ios;
};

struct IOQcomQupPowerPlaneState {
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

/*
 * Child nub published by IOQcomQUPv3 for each ADT child node under qupv3-N.
 * Generic protocol drivers match against this nub via IONameMatch on
 * "compatible" (e.g. "qcom,i2c-geni", "qcom,spi-geni", "qcom,uart-geni").
 */
class IOQcomGeniSEDevice : public IOService {
	OSDeclareDefaultStructors(IOQcomGeniSEDevice);
	friend class IOQcomQUPv3;

public:
	bool initWithAdtNode(IOQcomQUPv3 *wrapper, IORegistryEntry *dtNode);
	bool compareName(OSString *name, OSString **matched = NULL) const APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOQcomQUPv3     *wrapper(void) const { return fWrapper; }
	IORegistryEntry *dtNode(void) const { return fDtNode; }
	uint32_t         wrapperId(void) const { return fWrapperId; }
	uint64_t     sePhysBase(void) const { return fSePhysBase; }
	uint64_t     sePhysSize(void) const { return fSePhysSize; }
	uint32_t     seId(void) const { return fSeId; }
	uint32_t     clockFrequency(void) const { return fClockHz; }
	uint32_t     sdaGpio(void) const { return fSdaGpio; }
	uint32_t     sclGpio(void) const { return fSclGpio; }
	uint32_t     pinFunc(void) const { return fPinFunc; }
	uint32_t     gpii(void) const { return fGpii; }
	uint32_t     irqIndex(void) const { return fIrqIndex; }
	bool         isGpiMode(void) const { return fGpiMode; }
	bool         isFifoMode(void) const { return fFifoMode; }
	bool         hasValidReg(void) const { return fSePhysBase != 0ULL && fSePhysSize >= 0x1000ULL; }

	void clearWrapper(void) { fWrapper = NULL; }

private:
	IOQcomQUPv3     *fWrapper;
	IORegistryEntry *fDtNode;
	uint32_t         fWrapperId;
	uint64_t     fSePhysBase;
	uint64_t     fSePhysSize;
	uint32_t     fSeId;
	uint32_t     fClockHz;
	uint32_t     fSdaGpio;
	uint32_t     fSclGpio;
	uint32_t     fPinFunc;
	uint32_t     fGpii;
	uint32_t     fIrqIndex;
	bool         fGpiMode;
	bool         fFifoMode;
};

/*
 * QUPv3 GENI SE Wrapper driver (matches /arm-io/qupv3-N).
 */
class IOQcomQUPv3 : public IOService {
	OSDeclareDefaultStructors(IOQcomQUPv3);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	uint32_t wrapperId(void) const { return fWrapperId; }
	IOService *platformProvider(void) const { return fPlatformProvider; }
	uint64_t wrapperPhysBase(void) const { return fWrapPhysBase; }
	uint64_t wrapperPhysSize(void) const { return fWrapPhysSize; }
	uint32_t publishedChildCount(void) const { return fChildCount; }
	IOQcomGeniSEDevice *childAt(uint32_t idx) const {
		return (idx < fChildCount) ? fChildren[idx] : NULL;
	}

	/* Clock delegation through IOQcomQupClock (single GCC writer). */
	IOReturn acquireSeClocks(uint32_t seId, const char *owner);
	IOReturn releaseSeClocks(uint32_t seId, const char *owner, bool *restoredOut = NULL);

	/* Wrapper HW version read (requires caller to hold wrapper/SE clocks!). */
	IOReturn readWrapperVersion(uint32_t *verOut);

	/* Common GENI Serial Engine hardware helpers (caller holds SE clocks & maps seBase). */
	static IOReturn readSeInfo(vm_offset_t seBase, IOQcomGeniSeInfo *out);
	static IOReturn selectGsiMode(vm_offset_t seBase, uint32_t *writesOut = NULL);

	IOReturn copyPowerPlaneState(IOQcomQupPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomQupPowerPlaneState *out);

private:
	IOLock             *fLock;
	IOLock             *fPmLock;
	IOService          *fPmProvider;
	IOService          *fPlatformProvider;
	uint32_t            fWrapperId;
	uint64_t            fWrapPhysBase;
	uint64_t            fWrapPhysSize;
	IOQcomGeniSEDevice *fChildren[kIOQcomQupMaxChildren];
	uint32_t            fChildCount;
	uint32_t            fClockHoldCount;
	uint32_t            fPmAttachState;
	uint32_t            fPmCurrentState;
	uint32_t            fPmOnCallbacks;
	uint32_t            fPmRefusedTransitions;
	IOReturn            fPmLastRefusal;
	bool                fReady;
	bool                fStopping;
	bool                fSuperStarted;
	bool                fPmInitialized;
	bool                fPmJoined;
	bool                fPmRegistered;
	bool                fPmStopping;

	uint32_t publishAdtChildren(IOService *provider);
	void     detachChildren(void);
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomQupPowerPlaneState *out) const;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_QUPV3_H */
