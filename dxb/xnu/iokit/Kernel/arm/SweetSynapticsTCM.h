/*
 * ADT-driven Synaptics TouchComm (TCM) I2C Touch IOService driver (Q5).
 *
 * Zero raw MMIO / zero bit-bang / zero hardcoded board pins or I2C address:
 *   - Matches IOQcomGeniI2CDevice nubs with compatible "syna,tcm-i2c" published
 *     under /arm-io/qupv3-2/se17-i2c/synaptics-tcm.
 *   - Reads I2C slave address (reg), reset-gpio, pwr-gpios, irq-gpio,
 *     start-delay-s, and max-contacts strictly from its ADT nub.
 *   - Drives reset & power GPIOs strictly through TLMMGPIOController AGPIO
 *     handles; ATTN IRQ strictly through SweetTouchPanel's delegated AGPIO
 *     handle (or an owned AGPIO if SweetTouchPanel is absent).
 *   - Runs all TouchComm transfers through its parent IOQcomGeniI2CDevice
 *     (400 kHz hardware GENI I2C + GPI DMA), parking/unparking the bus on
 *     screen-off/on alongside L2-1 TCM deep sleep (0x2c / 0x2d).
 *   - 0 MMIO/GPIO/I2C writes at start(); attaches to gIOPowerPlane under
 *     IOPMrootDomain (refuses unsolicited OFF).
 */
#ifndef SWEET_SYNAPTICS_TCM_H
#define SWEET_SYNAPTICS_TCM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns true once SweetSynapticsTCM has claimed touch on this boot so the
 * legacy BSD worker (sweet_touch_tcm.c) stands down cleanly. */
bool sweet_synaptics_tcm_is_active(void);

/* Called from sweet_touch_init() during sweet_board_init() AFTER IOQcomSMMU,
 * IOQcomQupClock, and IOQcomGPIDMA are started, launching the deferred worker. */
void sweet_synaptics_tcm_kick_startup(void);

#ifdef __cplusplus
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/sched_prim.h>
#include "IOQcomGeniI2C.h"
#include "TLMMGPIOController.h"
#include "SweetTouchPanel.h"

enum : uint32_t {
	kSweetTcmAbiVersion       = 1u,
	kSweetTcmMaxContactsCap   = 10u,
	kSweetTcmPayloadMax       = 512u,
	kSweetTcmCmdIdentify      = 0x02u,
	kSweetTcmCmdEnableReport  = 0x05u,
	kSweetTcmCmdDisableReport = 0x06u,
	kSweetTcmCmdGetAppInfo    = 0x20u,
	kSweetTcmCmdGetTouchCfg   = 0x25u,
	kSweetTcmCmdSetTouchCfg   = 0x26u,
	kSweetTcmCmdEnterSleep    = 0x2cu,
	kSweetTcmCmdExitSleep     = 0x2du,
	kSweetTcmReportIdentify   = 0x10u,
	kSweetTcmReportTouch      = 0x11u,
	kSweetTcmReportOversized  = 0x23u,
};

enum SweetTcmPmAttachState : uint32_t {
	kSweetTcmPmDetached = 0u,
	kSweetTcmPmDeferred = 1u,
	kSweetTcmPmAttached = 2u,
	kSweetTcmPmStopped  = 3u,
	kSweetTcmPmFailed   = 4u,
};

struct SweetTcmPowerPlaneState {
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

struct SweetTcmContact {
	uint16_t x;
	uint16_t y;
	uint8_t  active;
};

struct SweetSynapticsTcmStats {
	uint8_t  slaveAddr;
	uint32_t resetGpio;
	uint32_t pwrAGpio;
	uint32_t pwrBGpio;
	uint32_t irqGpio;
	uint32_t startDelayS;
	uint32_t maxContacts;
	uint16_t maxX;
	uint16_t maxY;
	uint8_t  version;
	bool     ready;
	bool     busOpen;
	bool     deepSleepActive;
	uint32_t deepSleepEnters;
	uint32_t deepSleepExits;
	uint32_t busParks;
	uint32_t busUnparks;
	uint32_t irqHits;
	uint32_t irqEmpty;
	uint32_t irqLate;
	uint32_t reports;
	uint32_t events;
	uint32_t i2cErrors;
};

class SweetSynapticsTCM : public IOService {
	OSDeclareDefaultStructors(SweetSynapticsTCM);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	/* Hardware lifecycle stages (called by worker thread in kernel, or directly in host tests). */
	IOReturn launchWorker(void);
	bool     waitForDependencies(void);
	IOReturn bringUp(void);
	unsigned stepPanelControl(void);
	bool     serviceIrqPass(void);
	void     teardownHardware(void);

	/* Panel coordination & IRQ backend hooks (called via SweetTouchPanel::SweetTouchBackendOps). */
	static int  opsRequest(void *ctx, unsigned resume, uint64_t *token);
	static int  opsSnapshot(void *ctx, uint64_t token, struct sweet_touch_panel_status *out);
	static void opsClose(void *ctx);
	static void opsOnIrq(void *ctx);
	int  panelRequest(unsigned resume, uint64_t *token);
	int  panelSnapshot(uint64_t token, struct sweet_touch_panel_status *out);
	void panelClose(void);
	void handleIrq(void);

	void     copyStats(SweetSynapticsTcmStats *out) const;
	IOReturn copyPowerPlaneState(SweetTcmPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, SweetTcmPowerPlaneState *out);

private:
	struct TcmProtoState {
		uint16_t    maxX;
		uint16_t    maxY;
		uint16_t    configSize;
		uint16_t    maxWrite;
		uint16_t    maxRead;
		uint16_t    length;
		uint8_t     mode;
		uint8_t     code;
		uint8_t     ready;
		uint8_t     crc;
		uint8_t     version;
		uint8_t     sequence;
		uint8_t     command;
		const char *stage;
		uint32_t    detail;
		uint8_t     payload[kSweetTcmPayloadMax];
	};

	IOLock              *fLock;
	IOLock              *fPmLock;
	IOService           *fPmProvider;
	IOQcomGeniI2CDevice *fNub;

	/* Exclusive AGPIO handles (0 raw TLMM / 0 raw GICD). */
	AGPIO *fResetPin;
	AGPIO *fPwrAPin;
	AGPIO *fPwrBPin;
	AGPIO *fOwnedIrqPin;

	/* ADT-parsed configuration. */
	uint8_t  fSlaveAddr;
	uint32_t fResetGpio;
	uint32_t fPwrAGpio;
	uint32_t fPwrBGpio;
	uint32_t fIrqGpio;
	uint32_t fStartDelayS;
	uint32_t fMaxContacts;
	uint32_t fFlip;
	uint32_t fDeepSleepMode;

	/* Runtime & transport state. */
	bool     fReady;
	bool     fStopping;
	bool     fSuperStarted;
	bool     fBackendBound;
	bool     fActiveClaimed;
	bool     fWorkerLaunched;
	bool     fUsePanelIrq;
	bool     fBusOpen;
	bool     fPanelServicing;
	bool     fHardwareTornDown;

	/* Atomic IRQ & panel coordination state. */
	int      fWaitChan;
	int      fIrqChan;
	volatile uint32_t fIrqState; /* 0=inactive, 1=armed, 2=pending, 3=failed, 5=parked */
	volatile uint32_t fIrqHits;
	uint32_t fIrqEmpty;
	uint32_t fIrqLate;
	uint32_t fIrqNoProgress;
	uint32_t fErrors;
	uint32_t fTicks;
	uint32_t fAttnLow;
	uint32_t fReports;
	uint32_t fEvents;
	uint32_t fMoves;
	uint32_t fI2cErrors;

	uint64_t fPanelFrame;
	uint32_t fPanelLive;
	uint32_t fPanelCancel;
	uint64_t fPanelDeadline;
	uint32_t fPanelPinCfg;
	uint32_t fDeepSleepActive;
	uint32_t fDeepSleepEnters;
	uint32_t fDeepSleepExits;
	uint32_t fBusParks;
	uint32_t fBusUnparks;

	/* TouchComm protocol & contact state (heap-resident on object, not on stack). */
	TcmProtoState   fTcm;
	uint8_t         fBodyBuf[kSweetTcmPayloadMax + 7u];
	uint8_t         fPacketBuf[kSweetTcmPayloadMax + 6u];
	uint8_t         fConfigBuf[kSweetTcmPayloadMax];
	SweetTcmContact fNow[kSweetTcmMaxContactsCap];
	SweetTcmContact fPrev[kSweetTcmMaxContactsCap];
	int             fPx[kSweetTcmMaxContactsCap];
	int             fPy[kSweetTcmMaxContactsCap];

	/* Power plane state. */
	uint32_t fPmAttachState;
	uint32_t fPmCurrentState;
	uint32_t fPmOnCallbacks;
	uint32_t fPmRefusedTransitions;
	IOReturn fPmLastRefusal;
	bool     fPmInitialized;
	bool     fPmJoined;
	bool     fPmRegistered;
	bool     fPmStopping;

	static void workerEntry(void *arg, wait_result_t wr);
	static void ownedIrqTrampoline(unsigned int pin, void *refcon);

	void     workerLoop(void);
	uint64_t nowNs(void) const;
	bool     panelInterrupted(void) const;
	void     waitMs(uint32_t ms);
	void     irqWait(uint32_t observed);
	void     panelWait(void);
	void     panelPublish(uint64_t frame, unsigned state);

	/* AGPIO-backed IRQ helpers (delegated to SweetTouchPanel or owned AGPIO). */
	bool     irqConfigureInput(void);
	bool     irqPrepare(void);
	void     irqMask(void);
	void     irqUnmask(void);
	void     irqAck(void);
	uint32_t irqConfiguration(void) const;
	bool     irqLevel(void) const;
	bool     irqStatusPending(void) const;
	bool     irqArm(void);
	void     irqFail(const char *reason);
	bool     panelMask(void);

	/* Parent IOQcomGeniI2CDevice transport helpers. */
	int i2cWrite(const uint8_t *tx, size_t len);
	int i2cRead(uint8_t *rx, size_t len);

	/* TouchComm v1/v2 protocol helpers. */
	static uint8_t  crc6(const uint8_t *p, unsigned bits);
	static uint16_t crc16(const uint8_t *p, unsigned size);
	int  writeV2(uint8_t cmd, const uint8_t *data, unsigned length);
	int  responseV2(void);
	int  exchangeV2(uint8_t cmd, const uint8_t *data, unsigned length);
	int  requestV2(uint8_t cmd, const uint8_t *data, unsigned length);
	int  tcmMessage(void);
	int  tcmCommand(uint8_t cmd, const uint8_t *data, unsigned length);
	void tcmFail(int rc);
	int  tcmStart(void);
	int  tcmEnterDeepSleep(uint64_t token);
	int  tcmExitDeepSleep(uint64_t token);
	int  tcmDecode(const uint8_t *p, size_t length, SweetTcmContact *out);
	void mapContact(const SweetTcmContact *c, int *px, int *py) const;
	void reportContacts(void);
	void releaseAllContacts(void);

	/* Hardware power-on / teardown & power-plane helpers. */
	IOReturn acquireAndPowerOnGpios(void);
	void     releaseGpios(void);
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(SweetTcmPowerPlaneState *out) const;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* SWEET_SYNAPTICS_TCM_H */
