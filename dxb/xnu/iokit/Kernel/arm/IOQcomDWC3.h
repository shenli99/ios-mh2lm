/*
 * Qualcomm SM8150 USB3 DWC3 controller IOService (L2-3a).
 *
 * Matches ADT /arm-io/usb-dwc3 ("qcom,sm8150-dwc3"), parses DWC3, QSCRATCH,
 * QUSB2 PHY, and strictly disjoint GCC USB clock pages (0x0010f000 + 0x0018c000)
 * from ADT reg, performs a strictly clock-gated 0-write arrival snapshot,
 * attaches to gIOPowerPlane (2 states, refuses unsolicited OFF), and exposes
 * typed controller state for sweet_usb.c and future L2-3b disconnect/screen-off
 * link parking.
 */
#ifndef IOQCOM_DWC3_H
#define IOQCOM_DWC3_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum IOQcomDwc3UsbCurrentState {
	kIOQcomDwc3UsbCurrentNone         = 0u,
	kIOQcomDwc3UsbCurrentUnconfigured = 1u,
	kIOQcomDwc3UsbCurrentConfigured   = 2u,
	kIOQcomDwc3UsbCurrentSuspended    = 3u,
};

typedef void (*sweet_dwc3_current_cb_t)(void *context, uint32_t state, uint32_t max_ma);
typedef void (*sweet_dwc3_vbus_hook_t)(int present);

int  sweet_dwc3_is_active(void);
void sweet_dwc3_notify_gadget(int running, uint32_t dsts);
void sweet_dwc3_notify_link(uint32_t link_state, uint32_t dsts);
void sweet_dwc3_notify_config(int configured, uint32_t max_ma, uint32_t dsts);
void sweet_dwc3_notify_vbus(int present);
void sweet_dwc3_set_vbus_hook(sweet_dwc3_vbus_hook_t hook);
int  sweet_dwc3_get_usb_current(uint32_t *state_out, uint32_t *max_ma_out);
void sweet_dwc3_set_current_sink(sweet_dwc3_current_cb_t cb, void *context);
int  sweet_dwc3_get_windows(uint64_t *dwc3_pa, uint64_t *qscratch_pa, uint64_t *qusb2_pa);
void sweet_dwc3_epcmd_phy_begin(void);
void sweet_dwc3_epcmd_phy_end(void);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <mach/vm_param.h>

enum : uint32_t {
	kIOQcomDwc3AbiVersion       = 1u,

	/* Expected SM8150 minimum window sizes (ADT reg indices 0..4). */
	kIOQcomDwc3CoreMinSize      = 0xd000u,
	kIOQcomDwc3QscratchMinSize  = 0x0100u,
	kIOQcomDwc3Qusb2MinSize     = 0x0400u,
	kIOQcomDwc3GccPageSize      = 0x1000u,

	/* GCC USB primary page (0x0010f000) offsets. */
	kIOQcomDwc3GccOffGdscr      = 0x004u,
	kIOQcomDwc3GccOffMaster     = 0x010u,
	kIOQcomDwc3GccOffSleep      = 0x014u,
	kIOQcomDwc3GccOffUtmi       = 0x018u,
	kIOQcomDwc3GccOffAux        = 0x050u,
	kIOQcomDwc3GccOffCfgnoc     = 0x078u,
	kIOQcomDwc3GccOffAggre      = 0x07cu,

	/* GCC USB clkref page (0x0018c000) offset. */
	kIOQcomDwc3GccOffClkref     = 0x008u,

	kIOQcomDwc3GdscrPwrOn       = (1u << 31),
	kIOQcomDwc3CbcrClkOff       = (1u << 31),

	/* DWC3 core register offsets (read-only in L2-3a). */
	kIOQcomDwc3OffGctl          = 0xc110u,
	kIOQcomDwc3OffGsts          = 0xc118u,
	kIOQcomDwc3OffGsnpsid       = 0xc120u,
	kIOQcomDwc3OffGhwparams0    = 0xc140u,
	kIOQcomDwc3OffGusb2phycfg   = 0xc200u,
	kIOQcomDwc3OffGusb3pipectl  = 0xc2c0u,
	kIOQcomDwc3OffDcfg          = 0xc700u,
	kIOQcomDwc3OffDctl          = 0xc704u,
	kIOQcomDwc3OffDsts          = 0xc70cu,
	kIOQcomDwc3OffDalepena      = 0xc720u,

	/* L2-3b hardware PHY auto-suspend bits (Synopsys DWC3 / Linux core.h). */
	kIOQcomDwc3Gusb2PhySusphy   = (1u << 6),
	kIOQcomDwc3Gusb2PhyEnblslpm = (1u << 8),
	kIOQcomDwc3Gusb3PipeSusphy  = (1u << 17),

	/* QSCRATCH wrapper register offsets (read-only in L2-3a). */
	kIOQcomDwc3QscratchGeneral  = 0x0008u,
	kIOQcomDwc3QscratchHsPhy    = 0x0010u,
	kIOQcomDwc3QscratchSsPhy    = 0x0030u,
};

enum IOQcomDwc3LinkState : uint32_t {
	kIOQcomDwc3LinkDisconnected = 0u,
	kIOQcomDwc3LinkActive       = 1u,
	kIOQcomDwc3LinkSuspended    = 2u,
};

enum IOQcomDwc3PmAttachState : uint32_t {
	kIOQcomDwc3PmDetached = 0u,
	kIOQcomDwc3PmDeferred = 1u,
	kIOQcomDwc3PmAttached = 2u,
	kIOQcomDwc3PmStopped  = 3u,
	kIOQcomDwc3PmFailed   = 4u,
};

struct IOQcomDwc3Snapshot {
	uint64_t dwc3Pa;
	uint64_t qscratchPa;
	uint64_t qusb2Pa;
	uint64_t gccPrimPa;
	uint64_t gccRefPa;
	uint32_t gdscr;
	uint32_t cbcrMaster;
	uint32_t cbcrSleep;
	uint32_t cbcrUtmi;
	uint32_t cbcrAux;
	uint32_t cbcrCfgnoc;
	uint32_t cbcrAggre;
	uint32_t cbcrClkref;
	bool     gdscOn;
	bool     clocksOn;
	bool     coreReadable;
	uint32_t gsnpsid;
	uint32_t gctl;
	uint32_t gsts;
	uint32_t ghwparams0;
	uint32_t gusb2phycfg;
	uint32_t gusb3pipectl;
	uint32_t dcfg;
	uint32_t dctl;
	uint32_t dsts;
	uint32_t qscratchGeneral;
	uint32_t qscratchHsPhy;
	uint32_t qscratchSsPhy;
	bool     gadgetRunning;
	bool     phyAutoSuspend;
	uint32_t linkState;
	uint32_t disconnects;
	uint32_t suspendEnters;
	uint32_t suspendExits;
	uint32_t gadgetLastDsts;
	uint32_t writeCount;
	bool     usbConfigured;
	uint32_t usbCurrentState;
	uint32_t usbMaxMa;
	bool     vbusPresent;
	bool     ready;
};

struct IOQcomDwc3PowerPlaneState {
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

class IOQcomDWC3 : public IOService {
	OSDeclareDefaultStructors(IOQcomDWC3);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	static IOQcomDWC3 *copyController(void);
	static void        notifyLinkStatic(uint32_t linkState, uint32_t dsts);
	static void        notifyConfigStatic(bool configured, uint32_t maxMa, uint32_t dsts);
	static int         getUsbCurrentStatic(uint32_t *stateOut, uint32_t *maxMaOut);
	static void        setCurrentSinkStatic(sweet_dwc3_current_cb_t cb, void *context);
	static void        setVbusHookStatic(sweet_dwc3_vbus_hook_t hook);
	static void        notifyVbusStatic(bool present);

	IOReturn copySnapshot(IOQcomDwc3Snapshot *out);
	void     recordGadgetState(bool running, uint32_t dsts);
	void     recordLinkEvent(uint32_t linkState, uint32_t dsts);
	void     recordUsbConfig(bool configured, uint32_t maxMa, uint32_t dsts);
	void     handleVbusEvent(bool present);
	IOReturn configurePhyAutoSuspend(bool enable, const char *reason);
	void     epcmdPhyBegin(void);
	void     epcmdPhyEnd(void);
	void     getWindows(uint64_t *dwc3Pa, uint64_t *qscratchPa, uint64_t *qusb2Pa) const;

	IOReturn copyPowerPlaneState(IOQcomDwc3PowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomDwc3PowerPlaneState *out);

private:
	IOLock      *fLock;
	IOLock      *fPmLock;
	IOService   *fPmProvider;

	uint64_t     fDwc3Pa;
	uint64_t     fDwc3Size;
	uint64_t     fQscratchPa;
	uint64_t     fQscratchSize;
	uint64_t     fQusb2Pa;
	uint64_t     fQusb2Size;
	uint64_t     fGccPrimPa;
	uint64_t     fGccRefPa;

	vm_offset_t  fGccPrimBase;
	vm_offset_t  fGccRefBase;
	vm_offset_t  fDwc3Base;
	vm_offset_t  fQscratchBase;

	bool         fGadgetRunning;
	bool         fPhyAutoSuspend;
	bool         fSavedPhyArrival;
	uint32_t     fArrivalUsb2PhyCfg;
	uint32_t     fArrivalUsb3PipeCtl;
	uint32_t     fLinkState;
	uint32_t     fDisconnects;
	uint32_t     fSuspendEnters;
	uint32_t     fSuspendExits;
	uint32_t     fGadgetLastDsts;
	uint32_t     fWriteCount;
	bool         fUsbConfigured;
	uint32_t     fUsbCurrentState;
	uint32_t     fUsbMaxMa;
	uint32_t     fUsbConfiguredMa;
	uint32_t     fUsbUnconfMa;
	bool         fVbusPresent;
	uint32_t     fEpcmdPhyDepth;
	uint32_t     fEpcmdPhySaved;
	uint32_t     fPdcWakePin;
	uint64_t     fPdcWakeToken;
	bool         fPdcWakeClaimed;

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

	bool     clocksOnLocked(void) const;
	void     writePhyPmLocked(uint32_t off, uint32_t val);
	bool     ensureCoreMappedLocked(void);
	void     fillSnapshotLocked(IOQcomDwc3Snapshot *out);
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomDwc3PowerPlaneState *out) const;
	void     ensurePdcWakeClaimed(void);

	static IOLock       *sinkLock(void);
	static IOSimpleLock *globalLock(void);
	static void          publishUsbCurrent(uint32_t state, uint32_t maxMa);

	static IOQcomDWC3             *sController;
	static IOSimpleLock           *sGlobalLock;
	static IOLock                 *sSinkLock;
	static sweet_dwc3_current_cb_t sCurrentCb;
	static void                   *sCurrentCtx;
	static sweet_dwc3_vbus_hook_t  sVbusHook;
	static uint32_t                sUsbState;
	static uint32_t                sUsbMaxMa;
	static bool                    sUsbConfigured;
	static uint32_t                sUsbConfiguredMa;
	static uint32_t                sUsbUnconfMa;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_DWC3_H */
