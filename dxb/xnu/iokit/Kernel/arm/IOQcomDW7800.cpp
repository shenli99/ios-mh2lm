/*
 * Dongwoon Anatech DW7800 PCM-FIFO LRA Haptics driver (V0 probe + V1 runtime).
 *
 * Zero blocking sleeps or busy-wait delays:
 *   - Matches /arm-io/qupv3-0/se4-i2c/dw7800 (compatible "dongwoon,dw7800", 0x59).
 *   - V0 probe: non-blocking IOTimerEventSource verifies DW7800 (0xF8) & CS35L41
 *     (0x35A40) read-only and releases se4-i2c cleanly.
 *   - V1 runtime: timer-driven PCM-FIFO state machine (SW_RESET -> 2 ms ->
 *     TIMING_SET=0x20 / LDO=0x08 (2.8 V max) / HW_RESET_DIS=0x00 -> 2 ms ->
 *     3 ms FIFO refill chunks <= 31 B keeping fullness <= 80 < 86 -> 15 ms
 *     idle grace -> automatic se4-i2c release for 0 mW idle power).
 *   - Publishes standard iOS "vibrator" (FigVibrator) and
 *     "AppleSPUHapticsAudioDriver" (backboardd) child services with symmetric teardown.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomDW7800.h"
#include "IOQcomQupClock.h"
#include "TLMMGPIOController.h"
#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <string.h>
#if defined(KERNEL)
#include <sys/sysctl.h>
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

enum : unsigned long {
	kDw7800PowerStateOff   = 0,
	kDw7800PowerStateOn    = 1,
	kDw7800PowerStateCount = 2,
};

enum : uint32_t {
	kDw7800InitialProbeDelayMs = 1500u,
	kDw7800RetryProbeDelayMs   = 500u,
	kDw7800MaxProbeRetries     = 12u,
	kDw7800ResetSettleMs       = 2u,
	kDw7800FeedTickMs          = 3u,
	kDw7800IdleGraceMs         = 15u,
	kDw7800ButtonTapMs         = 18u,
	kDw7800ButtonTapAmp        = 86u,
};

static IOPMPowerState kDw7800PowerStates[kDw7800PowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

/* ---- Child Service 1: iOS "vibrator" (FigVibrator setProperties ABI) ---- */

class SweetVibratorService : public IOService {
	OSDeclareDefaultStructors(SweetVibratorService);

public:
	bool     initWithParent(IOQcomDW7800 *parent);
	void     clearParent(void) { fParent = NULL; }
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;

private:
	IOQcomDW7800 *fParent;
};

OSDefineMetaClassAndStructors(SweetVibratorService, IOService);

bool
SweetVibratorService::initWithParent(IOQcomDW7800 *parent)
{
	if (!parent || !IOService::init(NULL)) return false;
	fParent = parent;
	setName("vibrator");
	return true;
}

IOReturn
SweetVibratorService::setProperties(OSObject *properties)
{
	if (!fParent) return kIOReturnNotReady;
	if (!properties) return kIOReturnBadArgument;

	/* Stock FigVibrator stop signal: bare OSNumber(0). */
	if (OSNumber *num = OSDynamicCast(OSNumber, properties)) {
		if (num->unsigned32BitValue() == 0u) {
			return fParent->stopVibration(false);
		}
		uint32_t ms = num->unsigned32BitValue();
		return fParent->startPulse(ms, kDw7800DefaultAmplitude);
	}

	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	if (!dict) return kIOReturnBadArgument;

	OSArray *arr = OSDynamicCast(OSArray, dict->getObject("hertz_millisecs"));
	if (!arr || arr->getCount() < 2u) {
		return fParent->stopVibration(false);
	}

	IOQcomDw7800Pattern pat;
	ioQcomDw7800PatternReset(&pat);

	if (OSBoolean *rep = OSDynamicCast(OSBoolean, dict->getObject("repeat"))) {
		pat.repeat = rep->getValue();
	}
	if (OSNumber *ampNum = OSDynamicCast(OSNumber, dict->getObject("amplitude"))) {
		pat.amplitude = ioQcomDw7800ClampAmplitude(ampNum->unsigned32BitValue());
	}

	uint32_t count = arr->getCount();
	uint32_t pairs = count / 2u;
	if (pairs > kDw7800MaxPatternSegs) pairs = kDw7800MaxPatternSegs;

	uint32_t nonZeroTotal = 0u;
	for (uint32_t i = 0u; i < pairs; ++i) {
		OSNumber *stObj = OSDynamicCast(OSNumber, arr->getObject(i * 2u));
		OSNumber *msObj = OSDynamicCast(OSNumber, arr->getObject(i * 2u + 1u));
		if (!stObj || !msObj) continue;
		uint32_t stVal = stObj->unsigned32BitValue();
		uint32_t msVal = ioQcomDw7800ClampBurstMs(msObj->unsigned32BitValue());
		pat.segs[pat.segCount].active     = (stVal != 0u);
		pat.segs[pat.segCount].durationMs = msVal;
		pat.segCount++;
		nonZeroTotal += msVal;
	}

	if (pat.segCount == 0u || nonZeroTotal == 0u) {
		return fParent->stopVibration(false);
	}
	pat.curSeg          = 0u;
	pat.segSamplesDone  = 0u;
	pat.segSamplesTotal = ioQcomDw7800MsToSamples(pat.segs[0].durationMs);
	pat.active          = true;
	return fParent->startPattern(pat);
}

/* ---- Child Service 2: AppleSPUHapticsAudioDriver (backboardd Button Haptics) ---- */

class SweetSpuHapticsUserClient : public IOUserClient {
	OSDeclareDefaultStructors(SweetSpuHapticsUserClient);

public:
	bool     initWithTask(task_t owningTask, void *securityToken, UInt32 type,
	                      OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	                             IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	                        IOExternalMethodDispatch *dispatch, OSObject *target,
	                        void *reference) APPLE_KEXT_OVERRIDE;
	void     free(void) APPLE_KEXT_OVERRIDE;

private:
	AppleSPUHapticsAudioDriver *fOwner;
	IOBufferMemoryDescriptor   *fShm;
};

class AppleSPUHapticsAudioDriver : public IOService {
	OSDeclareDefaultStructors(AppleSPUHapticsAudioDriver);

public:
	bool     initWithParent(IOQcomDW7800 *parent);
	void     clearParent(void) { fParent = NULL; }
	IOReturn triggerButtonTap(void);
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	                       OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;

private:
	IOQcomDW7800 *fParent;
};

OSDefineMetaClassAndStructors(SweetSpuHapticsUserClient, IOUserClient);
OSDefineMetaClassAndStructors(AppleSPUHapticsAudioDriver, IOService);

bool
SweetSpuHapticsUserClient::initWithTask(task_t owningTask, void *securityToken,
    UInt32 type, OSDictionary *properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) return false;
	fOwner = NULL;
	fShm = NULL;
	return true;
}

bool
SweetSpuHapticsUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) return false;
	fOwner = OSDynamicCast(AppleSPUHapticsAudioDriver, provider);
	if (!fOwner) return false;
	fShm = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, 16384u, 16384u);
	if (fShm) {
		memset(fShm->getBytesNoCopy(), 0, 16384u);
	}
	return true;
}

IOReturn
SweetSpuHapticsUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn
SweetSpuHapticsUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if (type != 0u || !memory || !fShm) return kIOReturnUnsupported;
	if (options) *options = 0u;
	fShm->retain();
	*memory = fShm;
	return kIOReturnSuccess;
}

IOReturn
SweetSpuHapticsUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch; (void)target; (void)reference;
	if (!arguments) return kIOReturnBadArgument;
	if (selector == 1u) {
		/* GetNumberOfSupportedAssets */
		if (arguments->scalarOutput && arguments->scalarOutputCount >= 1u) {
			arguments->scalarOutput[0] = 4u;
			arguments->scalarOutputCount = 1u;
		}
		return kIOReturnSuccess;
	}
	if (selector == 2u) {
		/* playState:forSpeed:error: */
		if (fOwner) (void)fOwner->triggerButtonTap();
		return kIOReturnSuccess;
	}
	return kIOReturnSuccess;
}

void
SweetSpuHapticsUserClient::free(void)
{
	if (fShm) {
		fShm->release();
		fShm = NULL;
	}
	fOwner = NULL;
	IOUserClient::free();
}

bool
AppleSPUHapticsAudioDriver::initWithParent(IOQcomDW7800 *parent)
{
	if (!parent || !IOService::init(NULL)) return false;
	fParent = parent;
	setName("AppleSPUHapticsAudioDriver");
	setProperty("Button Haptics Asset Interface", 1ULL, 32u);
	return true;
}

IOReturn
AppleSPUHapticsAudioDriver::triggerButtonTap(void)
{
	if (!fParent) return kIOReturnNotReady;
	return fParent->startPulse(kDw7800ButtonTapMs, (uint8_t)kDw7800ButtonTapAmp);
}

IOReturn
AppleSPUHapticsAudioDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	if (!handler) return kIOReturnBadArgument;
	*handler = NULL;
	SweetSpuHapticsUserClient *uc = new SweetSpuHapticsUserClient;
	if (!uc) return kIOReturnNoMemory;
	if (!uc->initWithTask(owningTask, securityID, type, properties)) {
		uc->release();
		return kIOReturnBadArgument;
	}
	if (!uc->attach(this)) {
		uc->release();
		return kIOReturnError;
	}
	if (!uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

/* ---- Primary Driver: IOQcomDW7800 ---- */

OSDefineMetaClassAndStructors(IOQcomDW7800, IOService);
IOQcomSingletonSlot<IOQcomDW7800> IOQcomDW7800::sSlot = { NULL, NULL };

#if defined(KERNEL)
static int
sysctl_sweet_haptics_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[240];
	IOQcomDW7800 *drv = IOQcomDW7800::copyController();
	if (!drv) {
		int n = snprintf(buf, sizeof(buf), "present=0\n");
		if (n < 0) n = 0;
		return SYSCTL_OUT(req, buf, (size_t)n);
	}
	IOQcomDw7800ProbeSnapshot snap;
	drv->copyProbeSnapshot(&snap);
	drv->release();

	size_t len = ioQcomDw7800FormatProbeSummary(&snap, buf, sizeof(buf) - 1u);
	if (len + 1u < sizeof(buf)) {
		buf[len++] = '\n';
		buf[len] = '\0';
	}
	return SYSCTL_OUT(req, buf, len);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_haptics, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_haptics_handler, "A", "MH2LM DW7800 haptics & SE4 I2C telemetry");

static int
sysctl_sweet_haptics_pulse_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err != 0 || !req->newptr) return err;

	IOQcomDW7800 *drv = IOQcomDW7800::copyController();
	if (!drv) return ENODEV;

	IOReturn rc = kIOReturnSuccess;
	if (val <= 0) {
		rc = drv->stopVibration(false);
	} else {
		uint32_t ms = (uint32_t)val;
		if (ms > kDw7800MaxPulseTestMs) ms = kDw7800MaxPulseTestMs;
		rc = drv->startPulse(ms, (uint8_t)kDw7800DefaultAmplitude);
	}
	drv->release();
	return (rc == kIOReturnSuccess) ? 0 : EIO;
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_haptics_pulse, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_haptics_pulse_handler, "I", "MH2LM DW7800 safe short-pulse trigger (0=stop, 1..500 ms)");
#endif

IOQcomDW7800 *
IOQcomDW7800::copyController(void)
{
	return sSlot.copy();
}

bool
IOQcomDW7800::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fBus = NULL;
	fWorkLoop = NULL;
	fGate = NULL;
	fProbeTimer = NULL;
	fFeedTimer = NULL;
	fSnapshotLock = NULL;
	fVibratorChild = NULL;
	fSpuHapticsChild = NULL;
	memset(&fSnapshot, 0, sizeof(fSnapshot));
	ioQcomDw7800PatternReset(&fPattern);
	fStreamState = kDwStateIdle;
	fProbeRetryCount = 0u;
	fPowerState = (uint32_t)kDw7800PowerStateOn;
	fBusHeld = false;
	fHwInitialized = false;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fPmInitialized = false;
	fGateAdded = false;
	fProbeTimerAdded = false;
	fFeedTimerAdded = false;
	return true;
}

bool
IOQcomDW7800::publishChildServices(void)
{
	fVibratorChild = new SweetVibratorService;
	if (!fVibratorChild || !fVibratorChild->initWithParent(this)) {
		if (fVibratorChild) { fVibratorChild->release(); fVibratorChild = NULL; }
		return false;
	}
	if (!fVibratorChild->attach(this)) {
		fVibratorChild->clearParent();
		fVibratorChild->release();
		fVibratorChild = NULL;
		return false;
	}
	fVibratorChild->registerService();

	fSpuHapticsChild = new AppleSPUHapticsAudioDriver;
	if (!fSpuHapticsChild || !fSpuHapticsChild->initWithParent(this)) {
		if (fSpuHapticsChild) { fSpuHapticsChild->release(); fSpuHapticsChild = NULL; }
		detachChildServices();
		return false;
	}
	if (!fSpuHapticsChild->attach(this)) {
		fSpuHapticsChild->clearParent();
		fSpuHapticsChild->release();
		fSpuHapticsChild = NULL;
		detachChildServices();
		return false;
	}
	fSpuHapticsChild->registerService();
	return true;
}

void
IOQcomDW7800::detachChildServices(void)
{
	if (fSpuHapticsChild) {
		fSpuHapticsChild->clearParent();
		fSpuHapticsChild->terminate();
		fSpuHapticsChild->detach(this);
		fSpuHapticsChild->release();
		fSpuHapticsChild = NULL;
	}
	if (fVibratorChild) {
		fVibratorChild->clearParent();
		fVibratorChild->terminate();
		fVibratorChild->detach(this);
		fVibratorChild->release();
		fVibratorChild = NULL;
	}
}

bool
IOQcomDW7800::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	IOQcomGeniI2CDevice *bus = OSDynamicCast(IOQcomGeniI2CDevice, provider);
	if (!bus || !bus->hasValidAddress() || bus->slaveAddress() != kDw7800I2cAddrDefault) {
		SWEET_LOG_ERROR("SWEET DW7800: planID=V1 phase=start result=%d detail=invalid-nub\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (sSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET DW7800: planID=V1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fSnapshotLock = IOLockAlloc();
	fWorkLoop = IOWorkLoop::workLoop();
	if (!fSnapshotLock || !fWorkLoop) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fGate = IOCommandGate::commandGate(this);
	fProbeTimer = IOTimerEventSource::timerEventSource(this, &IOQcomDW7800::onProbeTimer);
	fFeedTimer = IOTimerEventSource::timerEventSource(this, &IOQcomDW7800::onFeedTimer);
	if (!fGate || !fProbeTimer || !fFeedTimer) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	if (fWorkLoop->addEventSource(fGate) != kIOReturnSuccess) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fGateAdded = true;
	if (fWorkLoop->addEventSource(fProbeTimer) != kIOReturnSuccess) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fProbeTimerAdded = true;
	if (fWorkLoop->addEventSource(fFeedTimer) != kIOReturnSuccess) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fFeedTimerAdded = true;

	fBus = bus;
	fBus->retain();
	fReady = true;

	attachPowerPlane(provider);

	if (!publishChildServices()) {
		shutdown();
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (!sSlot.publish(this)) {
		shutdown();
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	registerService();

	/* Schedule non-blocking V0 read-only probe outside any mutex (0 MMIO/I2C in start). */
	fProbeTimer->setTimeoutMS(kDw7800InitialProbeDelayMs);

	SWEET_LOG_INFO(
	    "SWEET DW7800: planID=V1 phase=start result=0 wrap=%u se=%u addr=%#x freq=%u children=2 writes=0\n",
	    fBus->wrapperId(), fBus->seId(), (unsigned)fBus->slaveAddress(), fBus->clockFrequency());
	return true;
}

void
IOQcomDW7800::copyProbeSnapshot(IOQcomDw7800ProbeSnapshot *out) const
{
	if (!out) return;
	if (fSnapshotLock) IOLockLock(fSnapshotLock);
	*out = fSnapshot;
	if (fSnapshotLock) IOLockUnlock(fSnapshotLock);
}

void
IOQcomDW7800::publishSnapshotStats(void)
{
	if (!fSnapshotLock) return;
	IOLockLock(fSnapshotLock);
	fSnapshot.hwInitialized = fHwInitialized;
	fSnapshot.busHeld = fBusHeld;
	fSnapshot.playing = (fStreamState == kDwStateResetWait ||
	                     fStreamState == kDwStateEnableWait ||
	                     fStreamState == kDwStateStreaming);
	IOLockUnlock(fSnapshotLock);
}

IOReturn
IOQcomDW7800::readDwReg(uint8_t reg, uint8_t *valOut)
{
	if (!fBus || !valOut) return kIOReturnBadArgument;
	*valOut = 0u;
	return fBus->transfer(&reg, 1u, valOut, 1u);
}

IOReturn
IOQcomDW7800::writeDwReg(uint8_t reg, uint8_t val)
{
	if (!fBus) return kIOReturnNotReady;
	uint8_t tx[2] = { reg, val };
	IOReturn rc = fBus->writeBytes(tx, 2u, false);
	if (fSnapshotLock) {
		IOLockLock(fSnapshotLock);
		if (rc == kIOReturnSuccess) fSnapshot.i2cWrites++;
		else fSnapshot.writeErrors++;
		IOLockUnlock(fSnapshotLock);
	}
	return rc;
}

IOReturn
IOQcomDW7800::readCs35l41Devid(uint8_t addr7, uint32_t *devidOut)
{
	if (!fBus || !fBus->controller() || !devidOut) return kIOReturnBadArgument;
	*devidOut = 0u;
	uint8_t tx[4];
	uint8_t rx[4] = { 0u, 0u, 0u, 0u };
	ioQcomCs35l41EncodeRegAddrBe32(kCs35l41RegDevid, tx);
	IOReturn rc = fBus->controller()->transfer(addr7, tx, 4u, rx, 4u);
	if (rc == kIOReturnSuccess) {
		*devidOut = ioQcomCs35l41DecodeValBe32(rx);
	}
	return rc;
}

void
IOQcomDW7800::onProbeTimer(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	IOQcomDW7800 *self = OSDynamicCast(IOQcomDW7800, owner);
	if (!self || self->fStopping || !self->fReady) return;
	self->runReadOnlyProbeOnWorkLoop();
}

void
IOQcomDW7800::onFeedTimer(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	IOQcomDW7800 *self = OSDynamicCast(IOQcomDW7800, owner);
	if (!self || self->fStopping || !self->fReady) return;
	self->stepStreamOnWorkLoop();
}

void
IOQcomDW7800::runReadOnlyProbeOnWorkLoop(void)
{
	if (fStopping || !fBus) return;
	fProbeRetryCount++;

	uint32_t wrapId = fBus->wrapperId();
	IOQcomQupClock *clk = IOQcomQupClock::copyControllerForWrapper(wrapId);
	TLMMGPIOController *tlmm = TLMMGPIOController::copyController();
	bool depsReady = (clk != NULL && tlmm != NULL);
	if (clk) clk->release();

	if (!depsReady) {
		if (tlmm) tlmm->release();
		if (fProbeRetryCount < kDw7800MaxProbeRetries && fProbeTimer && !fStopping) {
			fProbeTimer->setTimeoutMS(kDw7800RetryProbeDelayMs);
		} else {
			SWEET_LOG_WARN("SWEET DW7800: planID=V0 phase=probe result=%d detail=deps-timeout try=%u\n",
			    kIOReturnNotReady, fProbeRetryCount);
		}
		return;
	}

	IOQcomDw7800ProbeSnapshot snap;
	memset(&snap, 0, sizeof(snap));
	snap.probeAttempts = fProbeRetryCount;

	struct tlmm_pin_config g36;
	memset(&g36, 0, sizeof(g36));
	if (tlmm->getPinConfig(kCs35l41ResetGpio, &g36) == kIOReturnSuccess) {
		snap.gpio36Func = (uint8_t)g36.func;
		snap.gpio36Out  = g36.output ? 1u : 0u;
		snap.gpio36High = g36.high ? 1u : 0u;
	}
	tlmm->release();
	tlmm = NULL;

	IOQcomGeniI2cSessionInfo sess;
	memset(&sess, 0, sizeof(sess));
	IOReturn openRc = fBus->acquireBus(&sess);
	snap.openRc      = (int32_t)openRc;
	snap.wrapVer     = sess.wrapVer;
	snap.seProto     = sess.seProto;
	snap.seFwVer     = sess.seFwVer;
	snap.fifoDisable = sess.fifoDisable;
	snap.smmuCb      = sess.smmuCb;
	snap.smmuSmr     = sess.smmuSmr;
	snap.smmuSmrSe   = sess.smmuSmrSe;

	if (openRc == kIOReturnSuccess) {
		snap.busOpened = true;

		IOReturn dwRc = readDwReg(kDw7800RegIcInfo, &snap.icInfo);
		snap.dwRc = (int32_t)dwRc;
		if (dwRc == kIOReturnSuccess) {
			snap.dwAck = true;
			snap.dwIdValid = ioQcomDw7800IsValidIcInfo(snap.icInfo);
			(void)readDwReg(kDw7800RegIcVersion, &snap.icVersion);
			(void)readDwReg(kDw7800RegStatus, &snap.status);
			(void)readDwReg(kDw7800RegFifoFullness, &snap.fifoFullness);
			(void)readDwReg(kDw7800RegPacketSize, &snap.packetSize);
		}

		snap.csLeftRc  = (int32_t)readCs35l41Devid(kCs35l41I2cAddrLeft, &snap.csLeftDevid);
		snap.csRightRc = (int32_t)readCs35l41Devid(kCs35l41I2cAddrRight, &snap.csRightDevid);

		bool clkRest = false;
		bool pinRest = false;
		(void)fBus->releaseBus(&clkRest, &pinRest);
		snap.clkRestored = clkRest;
		snap.pinRestored = pinRest;
	}

	snap.probed = true;
	if (fSnapshotLock) {
		IOLockLock(fSnapshotLock);
		/* Preserve any V1 runtime counters if a pulse already occurred. */
		snap.pulsesStarted = fSnapshot.pulsesStarted;
		snap.samplesSent   = fSnapshot.samplesSent;
		snap.i2cWrites     = fSnapshot.i2cWrites;
		snap.writeErrors   = fSnapshot.writeErrors;
		snap.maxFifoSeen   = fSnapshot.maxFifoSeen;
		snap.safetyStops   = fSnapshot.safetyStops;
		snap.hwInitialized = fHwInitialized;
		snap.busHeld       = fBusHeld;
		snap.playing       = (fStreamState == kDwStateStreaming);
		fSnapshot = snap;
		IOLockUnlock(fSnapshotLock);
	}

	char summary[220];
	(void)ioQcomDw7800FormatProbeSummary(&snap, summary, sizeof(summary));
	SWEET_LOG_INFO("SWEET DW7800: planID=V0 phase=probe %s\n", summary);
}

/* ---- V1 Non-Blocking PCM-FIFO Streaming State Machine ---- */

void
IOQcomDW7800::releaseBusOnWorkLoop(void)
{
	if (fBusHeld && fBus) {
		bool clkRest = false;
		bool pinRest = false;
		(void)fBus->releaseBus(&clkRest, &pinRest);
		fBusHeld = false;
		if (fSnapshotLock) {
			IOLockLock(fSnapshotLock);
			fSnapshot.clkRestored = clkRest;
			fSnapshot.pinRestored = pinRest;
			IOLockUnlock(fSnapshotLock);
		}
	}
	fStreamState = kDwStateIdle;
	publishSnapshotStats();
}

void
IOQcomDW7800::stopStreamOnWorkLoop(bool immediateBusRelease)
{
	if (fFeedTimer) fFeedTimer->cancelTimeout();
	bool wasStreaming = (fStreamState == kDwStateStreaming);
	ioQcomDw7800PatternReset(&fPattern);

	if (wasStreaming && fBusHeld && fBus) {
		/* Brief zero brake tail so LRA settles cleanly into 10 ms auto-standby. */
		uint8_t brake[5] = { kDw7800RegHapticData, 0u, 0u, 0u, 0u };
		(void)fBus->writeBytes(brake, sizeof(brake), false);
	}

	if (immediateBusRelease || !fBusHeld) {
		releaseBusOnWorkLoop();
		return;
	}
	fStreamState = kDwStateIdleGrace;
	publishSnapshotStats();
	if (fFeedTimer && !fStopping) {
		fFeedTimer->setTimeoutMS(kDw7800IdleGraceMs);
	}
}

void
IOQcomDW7800::stepStreamOnWorkLoop(void)
{
	if (fStopping || !fBus) {
		releaseBusOnWorkLoop();
		return;
	}

	if (fStreamState == kDwStateIdleGrace) {
		releaseBusOnWorkLoop();
		return;
	}

	if (!fPattern.active) {
		stopStreamOnWorkLoop(false);
		return;
	}

	if (fStreamState == kDwStateResetWait) {
		/* Step 2: Configure 8 kHz + 10 ms standby, 2.8 V max LDO, enable output. */
		IOReturn rc = writeDwReg(kDw7800RegTimingSet, kDw7800Timing8kHz10ms);
		if (rc == kIOReturnSuccess) {
			rc = writeDwReg(kDw7800RegLdoLevel, ioQcomDw7800ClampLdoLevel(kDw7800Ldo2p8VMax));
		}
		if (rc == kIOReturnSuccess) {
			rc = writeDwReg(kDw7800RegHwResetDis, 0x00u);
		}
		if (rc != kIOReturnSuccess) {
			SWEET_LOG_WARN("SWEET DW7800: planID=V1 phase=init-err rc=%d\n", rc);
			stopStreamOnWorkLoop(true);
			return;
		}
		fHwInitialized = true;
		fStreamState = kDwStateEnableWait;
		publishSnapshotStats();
		if (fFeedTimer) fFeedTimer->setTimeoutMS(kDw7800ResetSettleMs);
		return;
	}

	if (fStreamState == kDwStateEnableWait) {
		fStreamState = kDwStateStreaming;
		publishSnapshotStats();
		/* Fall straight through to push the first FIFO chunk immediately! */
	}

	if (fStreamState == kDwStateStreaming) {
		uint8_t fifo = 0u;
		IOReturn rc = readDwReg(kDw7800RegFifoFullness, &fifo);
		if (rc != kIOReturnSuccess) {
			stopStreamOnWorkLoop(true);
			return;
		}
		if (fSnapshotLock) {
			IOLockLock(fSnapshotLock);
			fSnapshot.fifoFullness = fifo;
			if ((uint32_t)fifo > fSnapshot.maxFifoSeen) fSnapshot.maxFifoSeen = (uint32_t)fifo;
			IOLockUnlock(fSnapshotLock);
		}

		/* Up to 2 consecutive 31 B writes per tick if FIFO has ample room (keeps FIFO ~60 B). */
		bool safetyCapped = false;
		for (uint32_t burst = 0u; burst < 2u && fPattern.active; ++burst) {
			uint32_t chunk = ioQcomDw7800ComputeFifoChunk(fifo, kDw7800I2cMaxPayload);
			if (chunk == 0u) break;

			uint8_t tx[1u + kDw7800I2cMaxPayload];
			tx[0] = kDw7800RegHapticData;
			uint32_t got = ioQcomDw7800PatternFill(&fPattern, &tx[1], chunk, &safetyCapped);
			if (got == 0u) break;

			rc = fBus->writeBytes(tx, 1u + got, false);
			if (fSnapshotLock) {
				IOLockLock(fSnapshotLock);
				if (rc == kIOReturnSuccess) {
					fSnapshot.i2cWrites++;
					fSnapshot.samplesSent += got;
				} else {
					fSnapshot.writeErrors++;
				}
				if (safetyCapped) fSnapshot.safetyStops++;
				IOLockUnlock(fSnapshotLock);
			}
			if (rc != kIOReturnSuccess) {
				stopStreamOnWorkLoop(true);
				return;
			}
			fifo = (uint8_t)(fifo + got);
		}

		if (!fPattern.active) {
			fStreamState = kDwStateIdleGrace;
			publishSnapshotStats();
			if (fFeedTimer && !fStopping) fFeedTimer->setTimeoutMS(kDw7800IdleGraceMs);
			return;
		}
		if (fFeedTimer && !fStopping) fFeedTimer->setTimeoutMS(kDw7800FeedTickMs);
	}
}

IOReturn
IOQcomDW7800::gateStartPattern(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3)
{
	(void)arg1; (void)arg2; (void)arg3;
	IOQcomDW7800 *self = OSDynamicCast(IOQcomDW7800, owner);
	const IOQcomDw7800Pattern *pat = (const IOQcomDw7800Pattern *)arg0;
	if (!self || !pat || !self->fReady || self->fStopping || !self->fBus) return kIOReturnNotReady;
	if (self->fPowerState == (uint32_t)kDw7800PowerStateOff) return kIOReturnNotReady;
	if (!pat->active || pat->segCount == 0u) return kIOReturnBadArgument;

	if (self->fFeedTimer) self->fFeedTimer->cancelTimeout();

	if (!self->fBusHeld) {
		IOQcomGeniI2cSessionInfo sess;
		IOReturn rc = self->fBus->acquireBus(&sess);
		if (rc != kIOReturnSuccess) return rc;
		self->fBusHeld = true;
	}

	self->fPattern = *pat;
	if (self->fSnapshotLock) {
		IOLockLock(self->fSnapshotLock);
		self->fSnapshot.pulsesStarted++;
		IOLockUnlock(self->fSnapshotLock);
	}

	if (!self->fHwInitialized) {
		/* Non-blocking SW_RESET -> 2 ms timer -> TIMING/LDO/ENABLE -> 2 ms -> stream. */
		IOReturn rc = self->writeDwReg(kDw7800RegSwReset, 0x01u);
		if (rc != kIOReturnSuccess) {
			self->stopStreamOnWorkLoop(true);
			return rc;
		}
		self->fStreamState = kDwStateResetWait;
		self->publishSnapshotStats();
		if (self->fFeedTimer) self->fFeedTimer->setTimeoutMS(kDw7800ResetSettleMs);
	} else {
		/* Already initialized: ensure output enabled & stream immediately! */
		self->fStreamState = kDwStateStreaming;
		self->publishSnapshotStats();
		self->stepStreamOnWorkLoop();
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomDW7800::gateStopVibration(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3)
{
	(void)arg1; (void)arg2; (void)arg3;
	IOQcomDW7800 *self = OSDynamicCast(IOQcomDW7800, owner);
	bool immediate = (arg0 != NULL);
	if (!self) return kIOReturnNotReady;
	self->stopStreamOnWorkLoop(immediate);
	if (immediate) {
		self->fHwInitialized = false;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomDW7800::startPattern(const IOQcomDw7800Pattern &pattern)
{
	if (!fReady || fStopping || !fGate) return kIOReturnNotReady;
	IOQcomDw7800Pattern copy = pattern;
	return fGate->runAction(&IOQcomDW7800::gateStartPattern, &copy);
}

IOReturn
IOQcomDW7800::startPulse(uint32_t durationMs, uint8_t amplitude)
{
	IOQcomDw7800Pattern pat;
	if (!ioQcomDw7800PatternInitPulse(&pat, durationMs, amplitude)) {
		return kIOReturnBadArgument;
	}
	return startPattern(pat);
}

IOReturn
IOQcomDW7800::stopVibration(bool immediateBusRelease)
{
	if (!fGate) return kIOReturnNotReady;
	return fGate->runAction(&IOQcomDW7800::gateStopVibration,
	    immediateBusRelease ? (void *)(uintptr_t)1u : NULL);
}

/* ---- Standard 2-state IOKit Power Management ---- */

void
IOQcomDW7800::attachPowerPlane(IOService *provider)
{
	IOService *pmParent = NULL;
	if (provider && provider->inPlane(gIOPowerPlane)) {
		pmParent = provider;
	} else {
		pmParent = getPMRootDomain();
	}
	if (!pmParent) return;

	PMinit();
	fPmInitialized = true;
	pmParent->joinPMtree(this);
	if (registerPowerDriver(this, kDw7800PowerStates, kDw7800PowerStateCount) != kIOReturnSuccess) {
		PMstop();
		fPmInitialized = false;
	}
}

void
IOQcomDW7800::detachPowerPlane(void)
{
	if (fPmInitialized) {
		PMstop();
		fPmInitialized = false;
	}
}

IOReturn
IOQcomDW7800::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (powerStateOrdinal >= kDw7800PowerStateCount) return kIOReturnBadArgument;
	fPowerState = (uint32_t)powerStateOrdinal;
	if (powerStateOrdinal == kDw7800PowerStateOff && fGate) {
		/* Immediately halt any active buzz and release se4-i2c clocks for C4 sleep. */
		(void)stopVibration(true);
	}
	return kIOPMAckImplied;
}

/* ---- Symmetric Teardown ---- */

void
IOQcomDW7800::shutdown(void)
{
	sSlot.unpublish(this);
	fStopping = true;
	fReady = false;
	detachChildServices();
	if (fProbeTimer) fProbeTimer->cancelTimeout();
	if (fGate) {
		(void)fGate->runAction(&IOQcomDW7800::gateStopVibration, (void *)(uintptr_t)1u);
	}
	detachPowerPlane();
}

void
IOQcomDW7800::releaseResources(void)
{
	if (fWorkLoop) {
		if (fFeedTimer) {
			fFeedTimer->cancelTimeout();
			if (fFeedTimerAdded) {
				fWorkLoop->removeEventSource(fFeedTimer);
				fFeedTimerAdded = false;
			}
		}
		if (fProbeTimer) {
			fProbeTimer->cancelTimeout();
			if (fProbeTimerAdded) {
				fWorkLoop->removeEventSource(fProbeTimer);
				fProbeTimerAdded = false;
			}
		}
		if (fGate && fGateAdded) {
			fWorkLoop->removeEventSource(fGate);
			fGateAdded = false;
		}
	}
	if (fFeedTimer) {
		fFeedTimer->release();
		fFeedTimer = NULL;
	}
	if (fProbeTimer) {
		fProbeTimer->release();
		fProbeTimer = NULL;
	}
	if (fGate) {
		fGate->release();
		fGate = NULL;
	}
	if (fWorkLoop) {
		fWorkLoop->release();
		fWorkLoop = NULL;
	}
	if (fBus) {
		fBus->release();
		fBus = NULL;
	}
	if (fSnapshotLock) {
		IOLockFree(fSnapshotLock);
		fSnapshotLock = NULL;
	}
}

bool
IOQcomDW7800::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomDW7800::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomDW7800::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
