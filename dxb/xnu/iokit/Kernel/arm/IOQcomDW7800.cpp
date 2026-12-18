/*
 * Dongwoon Anatech DW7800 PCM-FIFO LRA Haptics driver (V0 read-only probe).
 *
 * Strictly zero I2C writes and zero GPIO writes in V0:
 *   - Matches /arm-io/qupv3-0/se4-i2c/dw7800 (compatible "dongwoon,dw7800", 0x59).
 *   - Schedules a non-blocking IOTimerEventSource on its own IOWorkLoop.
 *   - Once QUP0 clocks, GPI DMA0, apps_smmu, and TLMM are online, opens a
 *     refcounted shared session on se4-i2c, reads DW7800 RO ID/status regs
 *     (0x00/0x01/0x02/0x03/0x09), snapshots TLMM gpio36 read-only, reads
 *     CS35L41 DEVID (0x00000000) at 0x40 and 0x41 read-only, and releases
 *     se4-i2c cleanly so clocks and pinmux return to idle state.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomDW7800.h"
#include "IOQcomQupClock.h"
#include "IOQcomGPIDMA.h"
#include "IOQcomSMMU.h"
#include "TLMMGPIOController.h"
#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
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
};

static IOPMPowerState kDw7800PowerStates[kDw7800PowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

OSDefineMetaClassAndStructors(IOQcomDW7800, IOService);
IOQcomSingletonSlot<IOQcomDW7800> IOQcomDW7800::sSlot = { NULL, NULL };

#if defined(KERNEL)
static int
sysctl_sweet_haptics_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[220];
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
	fSnapshotLock = NULL;
	memset(&fSnapshot, 0, sizeof(fSnapshot));
	fProbeRetryCount = 0u;
	fPowerState = (uint32_t)kDw7800PowerStateOn;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fPmInitialized = false;
	fGateAdded = false;
	fTimerAdded = false;
	return true;
}

bool
IOQcomDW7800::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	IOQcomGeniI2CDevice *bus = OSDynamicCast(IOQcomGeniI2CDevice, provider);
	if (!bus || !bus->hasValidAddress() || bus->slaveAddress() != kDw7800I2cAddrDefault) {
		SWEET_LOG_ERROR("SWEET DW7800: planID=V0 phase=start result=%d detail=invalid-nub\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (sSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET DW7800: planID=V0 phase=start result=%d detail=already-owned\n",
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
	if (!fGate || !fProbeTimer) {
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
	fTimerAdded = true;

	fBus = bus;
	fBus->retain();
	fReady = true;

	attachPowerPlane(provider);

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
	    "SWEET DW7800: planID=V0 phase=start result=0 wrap=%u se=%u addr=%#x freq=%u writes=0\n",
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
IOQcomDW7800::onProbeTimer(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	IOQcomDW7800 *self = OSDynamicCast(IOQcomDW7800, owner);
	if (!self || self->fStopping || !self->fReady) return;
	self->runReadOnlyProbeOnWorkLoop();
}

IOReturn
IOQcomDW7800::readDwReg(uint8_t reg, uint8_t *valOut)
{
	if (!fBus || !valOut) return kIOReturnBadArgument;
	*valOut = 0u;
	return fBus->transfer(&reg, 1u, valOut, 1u);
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
IOQcomDW7800::runReadOnlyProbeOnWorkLoop(void)
{
	if (fStopping || !fBus) return;
	fProbeRetryCount++;

	/* Wait non-blockingly until QUPv3_0 clocks and TLMM are online. */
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

	/* Read-only snapshot of shared CS35L41 reset pin (TLMM gpio36). */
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

		/* Strictly read-only DW7800 registers (0x00, 0x01, 0x02, 0x03, 0x09). */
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

		/* Strictly read-only CS35L41 DEVID reads (0x40 left, 0x41 right). */
		snap.csLeftRc  = (int32_t)readCs35l41Devid(kCs35l41I2cAddrLeft, &snap.csLeftDevid);
		snap.csRightRc = (int32_t)readCs35l41Devid(kCs35l41I2cAddrRight, &snap.csRightDevid);

		bool clkRest = false;
		bool pinRest = false;
		(void)fBus->releaseBus(&clkRest, &pinRest);
		snap.clkRestored = clkRest;
		snap.pinRestored = pinRest;
	}

	snap.probed = true;
	if (fSnapshotLock) IOLockLock(fSnapshotLock);
	fSnapshot = snap;
	if (fSnapshotLock) IOLockUnlock(fSnapshotLock);

	char summary[220];
	(void)ioQcomDw7800FormatProbeSummary(&snap, summary, sizeof(summary));
	SWEET_LOG_INFO("SWEET DW7800: planID=V0 phase=probe %s\n", summary);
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
	return kIOPMAckImplied;
}

/* ---- Symmetric Teardown ---- */

void
IOQcomDW7800::shutdown(void)
{
	sSlot.unpublish(this);
	fStopping = true;
	fReady = false;
	if (fProbeTimer) {
		fProbeTimer->cancelTimeout();
	}
	detachPowerPlane();
}

void
IOQcomDW7800::releaseResources(void)
{
	if (fWorkLoop) {
		if (fProbeTimer) {
			fProbeTimer->cancelTimeout();
			if (fTimerAdded) {
				fWorkLoop->removeEventSource(fProbeTimer);
				fTimerAdded = false;
			}
		}
		if (fGate && fGateAdded) {
			fWorkLoop->removeEventSource(fGate);
			fGateAdded = false;
		}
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
