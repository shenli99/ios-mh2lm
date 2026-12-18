/*
 * Dongwoon Anatech DW7800 PCM-FIFO LRA Haptics driver (V0 read-only probe -> V1/V2).
 *
 * Standard C++ ADT IOService matching IOQcomGeniI2CDevice ("dongwoon,dw7800",
 * addr 0x59 on QUPv3_0 SE4 I2C). Uses IOWorkLoop + IOCommandGate +
 * IOTimerEventSource (zero IOSleep / zero hidden blocking polling) and 2-state
 * IOPMPowerState attached under IOPMrootDomain.
 */
#ifndef IOQCOM_DW7800_H
#define IOQCOM_DW7800_H

#include <stdint.h>
#include <stdbool.h>
#include "IOQcomDW7800Codec.h"

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include "IOQcomGeniI2C.h"

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomDW7800 : public IOService {
	OSDeclareDefaultStructors(IOQcomDW7800);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	static IOQcomDW7800 *copyController(void);
	void copyProbeSnapshot(IOQcomDw7800ProbeSnapshot *out) const;

private:
	IOQcomGeniI2CDevice      *fBus;
	IOWorkLoop               *fWorkLoop;
	IOCommandGate            *fGate;
	IOTimerEventSource       *fProbeTimer;
	IOLock                   *fSnapshotLock;
	IOQcomDw7800ProbeSnapshot fSnapshot;
	uint32_t                  fProbeRetryCount;
	uint32_t                  fPowerState;
	bool                      fReady;
	bool                      fStopping;
	bool                      fSuperStarted;
	bool                      fPmInitialized;
	bool                      fGateAdded;
	bool                      fTimerAdded;

	static void onProbeTimer(OSObject *owner, IOTimerEventSource *sender);
	void        runReadOnlyProbeOnWorkLoop(void);
	IOReturn    readDwReg(uint8_t reg, uint8_t *valOut);
	IOReturn    readCs35l41Devid(uint8_t addr7, uint32_t *devidOut);
	void        attachPowerPlane(IOService *provider);
	void        detachPowerPlane(void);
	void        shutdown(void);
	void        releaseResources(void);

	static IOQcomSingletonSlot<IOQcomDW7800> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_DW7800_H */
