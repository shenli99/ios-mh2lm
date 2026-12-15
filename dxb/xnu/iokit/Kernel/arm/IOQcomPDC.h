/*
 * Qualcomm SM8150 Power Domain Controller (PDC) interrupt wake controller.
 *
 * Single MMIO owner of 0x0b220000 (size 0x400):
 *   - IRQ_ENABLE_BANK[0..3] @ 0x10..0x1c (126 pins across 4 x 32-bit banks)
 *   - IRQ_i_CFG[0..125]     @ 0x110..0x304 (3-bit polarity/edge inverter)
 *
 * Pin-to-GIC-SPI table is transcribed verbatim from vendor SM8150
 * drivers/irqchip/qcom/pdc-sm8150.c. Secure/TZ/non-connected pins are
 * reserved and unconditionally refused to HLOS consumers.
 */
#ifndef IOQCOM_PDC_H
#define IOQCOM_PDC_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Board publication (late IOService nub attached to IOPlatformExpert). */
int sweet_pdc_start(void);

/* Read-only C query facades for BSD diagnostics (replaces private 0x0b220000 map). */
int sweet_pdc_query_spi(uint32_t spi, uint32_t *pin_out, uint32_t *bank_out,
    uint32_t *enabled_out, uint32_t *config_out);
int sweet_pdc_query_gpio(uint32_t gpio, uint32_t *pin_out, uint32_t *spi_out,
    uint32_t *enabled_out, uint32_t *config_out);

#ifdef __cplusplus
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>

enum : uint32_t {
	kIOQcomPdcPa            = 0x0b220000u,
	kIOQcomPdcSize          = 0x00000400u,
	kIOQcomPdcEnableBankOff = 0x00000010u,
	kIOQcomPdcCfgBaseOff    = 0x00000110u,
	kIOQcomPdcPinCount      = 126u,
	kIOQcomPdcBankCount     = 4u,
	kIOQcomPdcReadbackTries = 200u,
	kIOQcomPdcPinSpmiMux    = 1u,  /* SPI 513: ee0_apps_hlos_spmi_periph_irq */
	kIOQcomPdcPinUsb3Lfps0  = 6u,  /* SPI 518: qmp_usb3_lfps_rxterm_irq */
	kIOQcomPdcPinUsb3Lfps1  = 7u,  /* SPI 519: qmp_usb3_lfps_rxterm_irq */
};

/* Exact SM8150 PDC IRQ_i_CFG[2:0] inverter encoding (vendor pdc.c). */
enum IOQcomPdcTrigger : uint32_t {
	kIOQcomPdcLevelLow    = 0u, /* 3'b000 -> GIC level-high */
	kIOQcomPdcEdgeFalling = 2u, /* 3'b010 -> GIC rising-edge */
	kIOQcomPdcLevelHigh   = 4u, /* 3'b100 -> GIC level-high */
	kIOQcomPdcEdgeRising  = 6u, /* 3'b110 -> GIC rising-edge */
	kIOQcomPdcEdgeDual    = 7u, /* 3'b111 -> GIC rising-edge */
};

enum IOQcomPdcPmAttachState : uint32_t {
	kIOQcomPdcPmDetached = 0u,
	kIOQcomPdcPmDeferred = 1u,
	kIOQcomPdcPmAttached = 2u,
	kIOQcomPdcPmStopped  = 3u,
	kIOQcomPdcPmFailed   = 4u,
};

struct IOQcomPdcPinState {
	uint32_t pin;
	uint32_t spi;
	uint32_t bankValue;
	uint32_t config;
	bool     claimed;
	bool     reserved;
	bool     enabled;
};

struct IOQcomPdcSnapshot {
	uint32_t banks[kIOQcomPdcBankCount];
	uint32_t claimedCount;
	uint32_t enabledCount;
	uint32_t writeCount;
	bool     ready;
};

struct IOQcomPdcWakeSummary {
	uint32_t banks[kIOQcomPdcBankCount];
	uint32_t claimedCount;
	uint32_t enabledCount;
	uint32_t writeCount;
	uint32_t gpioWakeCount;
	bool     ready;
};

struct IOQcomPdcPowerPlaneState {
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

struct IOQcomPdcSlot {
	bool        claimed;
	bool        enabled;
	bool        triggerSet;
	uint32_t    trigger;
	uint64_t    token;
	const char *owner;
};

class IOQcomPDC : public IOService {
	OSDeclareDefaultStructors(IOQcomPDC);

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
	static IOQcomPDC *copyController(void);

	/* Pure SM8150 static map & validation helpers (no MMIO). */
	static bool lookupPinForSpi(uint32_t spi, uint32_t *pinOut);
	static bool lookupSpiForPin(uint32_t pin, uint32_t *spiOut);
	static bool lookupPinForGpio(uint32_t gpio, uint32_t *pinOut, uint32_t *spiOut = NULL);
	static bool lookupGpioForPin(uint32_t pin, uint32_t *gpioOut);
	static uint32_t wakeupGpioCount(void);
	static bool isPinReserved(uint32_t pin);
	static bool isValidTrigger(uint32_t trigger);

	/* Exclusive per-pin ownership & hardware control (single MMIO writer). */
	IOReturn claimPin(uint32_t pin, const char *owner, uint64_t *tokenOut);
	IOReturn claimSpi(uint32_t spi, const char *owner, uint32_t *pinOut, uint64_t *tokenOut);
	IOReturn claimGpioWake(uint32_t gpio, const char *owner, uint32_t *pinOut, uint64_t *tokenOut);
	IOReturn releasePin(uint32_t pin, uint64_t token);
	IOReturn enablePin(uint32_t pin, uint64_t token);
	IOReturn disablePin(uint32_t pin, uint64_t token);
	IOReturn setWakeEnabled(uint32_t pin, uint64_t token, bool enable);
	IOReturn setPinTrigger(uint32_t pin, uint64_t token, uint32_t trigger);

	/* Read-only diagnostics & IOKit Power Plane state. */
	IOReturn queryPin(uint32_t pin, IOQcomPdcPinState *out);
	IOReturn copySnapshot(IOQcomPdcSnapshot *out);
	IOReturn copyWakeSummary(IOQcomPdcWakeSummary *out);
	IOReturn copyPowerPlaneState(IOQcomPdcPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomPdcPowerPlaneState *out);

private:
	vm_offset_t  fBase;
	IOSimpleLock *fLock;
	IOLock       *fPmLock;
	IOService    *fPmProvider;
	uint64_t     fNextToken;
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
	IOQcomPdcSlot fSlots[kIOQcomPdcPinCount];

	uint32_t readRegister(uint32_t off) const;
	void     writeRegister(uint32_t off, uint32_t value);
	IOReturn setEnableLocked(uint32_t pin, bool enable);
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomPdcPowerPlaneState *out) const;

	static IOSimpleLock *globalLock(void);
	static IOQcomPDC    *sInstance;
	static IOSimpleLock *sGlobalLock;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_PDC_H */
