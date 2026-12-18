/*
 * Dongwoon Anatech DW7800 PCM-FIFO LRA Haptics driver (V0 probe + V1 runtime).
 *
 * Standard C++ ADT IOService matching IOQcomGeniI2CDevice ("dongwoon,dw7800",
 * addr 0x59 on QUPv3_0 SE4 I2C). Uses IOWorkLoop + IOCommandGate +
 * IOTimerEventSource (zero IOSleep / zero hidden blocking polling) and 2-state
 * IOPMPowerState attached under IOPMrootDomain.
 *
 * Publishes two standard iOS child services with symmetric teardown:
 *   - "vibrator" (SweetVibratorService): FigVibrator setProperties() ABI
 *   - "AppleSPUHapticsAudioDriver": backboardd BKButtonHapticsController ABI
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

class SweetVibratorService;
class AppleSPUHapticsAudioDriver;

enum IOQcomDw7800StreamState : uint32_t {
	kDwStateIdle       = 0u,
	kDwStateResetWait  = 1u,
	kDwStateEnableWait = 2u,
	kDwStateStreaming  = 3u,
	kDwStateIdleGrace  = 4u,
};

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

	/* V1 public haptics control (non-blocking, serialized via IOCommandGate). */
	IOReturn startPulse(uint32_t durationMs, uint8_t amplitude = kDw7800DefaultAmplitude);
	IOReturn startPattern(const IOQcomDw7800Pattern &pattern);
	IOReturn stopVibration(bool immediateBusRelease = false);

private:
	IOQcomGeniI2CDevice        *fBus;
	IOWorkLoop                 *fWorkLoop;
	IOCommandGate              *fGate;
	IOTimerEventSource         *fProbeTimer;
	IOTimerEventSource         *fFeedTimer;
	IOLock                     *fSnapshotLock;
	SweetVibratorService       *fVibratorChild;
	AppleSPUHapticsAudioDriver *fSpuHapticsChild;
	IOQcomDw7800ProbeSnapshot   fSnapshot;
	IOQcomDw7800Pattern         fPattern;
	uint32_t                    fStreamState;
	uint32_t                    fProbeRetryCount;
	uint32_t                    fPowerState;
	bool                        fBusHeld;
	bool                        fHwInitialized;
	bool                        fReady;
	bool                        fStopping;
	bool                        fSuperStarted;
	bool                        fPmInitialized;
	bool                        fGateAdded;
	bool                        fProbeTimerAdded;
	bool                        fFeedTimerAdded;

	static void     onProbeTimer(OSObject *owner, IOTimerEventSource *sender);
	static void     onFeedTimer(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn gateStartPattern(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);
	static IOReturn gateStopVibration(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3);

	void     runReadOnlyProbeOnWorkLoop(void);
	void     stepStreamOnWorkLoop(void);
	void     stopStreamOnWorkLoop(bool immediateBusRelease);
	void     releaseBusOnWorkLoop(void);
	void     publishSnapshotStats(void);
	bool     publishChildServices(void);
	void     detachChildServices(void);
	IOReturn readDwReg(uint8_t reg, uint8_t *valOut);
	IOReturn writeDwReg(uint8_t reg, uint8_t val);
	IOReturn readCs35l41Devid(uint8_t addr7, uint32_t *devidOut);
	void     attachPowerPlane(IOService *provider);
	void     detachPowerPlane(void);
	void     shutdown(void);
	void     releaseResources(void);

	static IOQcomSingletonSlot<IOQcomDW7800> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_DW7800_H */
