/*
 * ADT-driven Synaptics TouchComm (TCM) I2C Touch IOService driver (Q5).
 *
 * Matches IOQcomGeniI2CDevice ("syna,tcm-i2c"), parses every board parameter
 * from ADT, drives reset/power/ATTN strictly through TLMMGPIOController AGPIO
 * handles, and performs all TouchComm v1/v2 transfers over the parent
 * IOQcomGeniI2CDevice (400 kHz hardware GPI DMA) with zero raw MMIO.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetSynapticsTCM.h"
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/sweet_dev.h>
#include <pexpert/arm64/tlmm_gpio.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <string.h>
#if defined(KERNEL)
#include <sys/errno.h>
#else
#include <errno.h>
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" kern_return_t thread_terminate(thread_t);
extern "C" void sweet_hid_touch(int finger, int down, int x, int y);

enum : unsigned long {
	kSweetTcmPowerStateOff   = 0,
	kSweetTcmPowerStateOn    = 1,
	kSweetTcmPowerStateCount = 2
};

static IOPMPowerState kSweetTcmPowerStates[kSweetTcmPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

/* Report format: object count (0x18, 8 bits), then per object index (6),
 * classification (7), x (8, 16 bits), y (9, 16 bits); end (3). */
static const uint8_t kSweetTcmReportFormat[] = {
	0x18, 8, 1, 6, 8, 7, 8, 8, 16, 9, 16, 3, 0
};

static const uint64_t kSweetTcmPanelLimit = (~0ULL >> 4);

static bool gSynapticsTcmActive = false;
static SweetSynapticsTCM *gSynapticsTcmInstance = NULL;

OSDefineMetaClassAndStructors(SweetSynapticsTCM, IOService);

extern "C" bool
sweet_synaptics_tcm_is_active(void)
{
	return __atomic_load_n(&gSynapticsTcmActive, __ATOMIC_ACQUIRE);
}

extern "C" void
sweet_synaptics_tcm_kick_startup(void)
{
	SweetSynapticsTCM *inst = __atomic_load_n(&gSynapticsTcmInstance, __ATOMIC_ACQUIRE);
	if (inst) {
		(void)inst->launchWorker();
	}
}

static inline uint16_t
tcmLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
tcmLe32(const uint8_t *p)
{
	return (uint32_t)tcmLe16(p) | ((uint32_t)tcmLe16(p + 2) << 16);
}

static bool
tcmReadU32Prop(const IORegistryEntry *entry, const char *key, uint32_t *out)
{
	if (!entry || !key || !out) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
	if (!data || data->getLength() != sizeof(uint32_t)) return false;
	uint32_t v = 0u;
	memcpy(&v, data->getBytesNoCopy(), sizeof(v));
	*out = v;
	return true;
}

static bool
tcmReadU32PairProp(const IORegistryEntry *entry, const char *key, uint32_t *aOut, uint32_t *bOut)
{
	if (!entry || !key || !aOut || !bOut) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
	if (!data || data->getLength() != 2u * sizeof(uint32_t)) return false;
	uint32_t vals[2] = { 0u, 0u };
	memcpy(vals, data->getBytesNoCopy(), sizeof(vals));
	*aOut = vals[0];
	*bOut = vals[1];
	return true;
}

static int
tcmIoReturnToErrno(IOReturn rc)
{
	switch (rc) {
	case kIOReturnSuccess:       return 0;
	case kIOReturnNotResponding: return ENXIO;
	case kIOReturnTimeout:       return ETIMEDOUT;
	case kIOReturnBadArgument:   return EINVAL;
	case kIOReturnBusy:          return EBUSY;
	case kIOReturnNotReady:
	case kIOReturnNotOpen:       return ENODEV;
	default:                     return EIO;
	}
}

static const SweetTouchBackendOps kSweetTcmBackendOps = {
	SweetSynapticsTCM::opsRequest,
	SweetSynapticsTCM::opsSnapshot,
	SweetSynapticsTCM::opsClose,
	SweetSynapticsTCM::opsOnIrq
};

/* ---- Static Backend Trampolines ---- */

int
SweetSynapticsTCM::opsRequest(void *ctx, unsigned resume, uint64_t *token)
{
	SweetSynapticsTCM *self = (SweetSynapticsTCM *)ctx;
	return self ? self->panelRequest(resume, token) : ENODEV;
}

int
SweetSynapticsTCM::opsSnapshot(void *ctx, uint64_t token, struct sweet_touch_panel_status *out)
{
	SweetSynapticsTCM *self = (SweetSynapticsTCM *)ctx;
	return self ? self->panelSnapshot(token, out) : ENODEV;
}

void
SweetSynapticsTCM::opsClose(void *ctx)
{
	SweetSynapticsTCM *self = (SweetSynapticsTCM *)ctx;
	if (self) self->panelClose();
}

void
SweetSynapticsTCM::opsOnIrq(void *ctx)
{
	SweetSynapticsTCM *self = (SweetSynapticsTCM *)ctx;
	if (self) self->handleIrq();
}

void
SweetSynapticsTCM::ownedIrqTrampoline(unsigned int pin, void *refcon)
{
	(void)pin;
	SweetSynapticsTCM *self = (SweetSynapticsTCM *)refcon;
	if (self) self->handleIrq();
}

/* ---- IOService Lifecycle ---- */

bool
SweetSynapticsTCM::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fNub = NULL;
	fResetPin = NULL;
	fPwrAPin = NULL;
	fPwrBPin = NULL;
	fOwnedIrqPin = NULL;
	fSlaveAddr = 0u;
	fResetGpio = 0u;
	fPwrAGpio = 0u;
	fPwrBGpio = 0u;
	fIrqGpio = 0u;
	fStartDelayS = 0u;
	fMaxContacts = kSweetTcmMaxContactsCap;
	fFlip = 0u;
	fDeepSleepMode = 1u;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fBackendBound = false;
	fActiveClaimed = false;
	fWorkerLaunched = false;
	fUsePanelIrq = false;
	fBusOpen = false;
	fPanelServicing = false;
	fHardwareTornDown = false;
	fWaitChan = 0;
	fIrqChan = 0;
	fIrqState = 0u;
	fIrqHits = 0u;
	fIrqEmpty = 0u;
	fIrqLate = 0u;
	fIrqNoProgress = 0u;
	fErrors = 0u;
	fTicks = 0u;
	fAttnLow = 0u;
	fReports = 0u;
	fEvents = 0u;
	fMoves = 0u;
	fI2cErrors = 0u;
	fPanelFrame = 0ULL;
	fPanelLive = 0u;
	fPanelCancel = 0u;
	fPanelDeadline = 0ULL;
	fPanelPinCfg = 0u;
	fDeepSleepActive = 0u;
	fDeepSleepEnters = 0u;
	fDeepSleepExits = 0u;
	fBusParks = 0u;
	fBusUnparks = 0u;
	memset(&fTcm, 0, sizeof(fTcm));
	memset(fBodyBuf, 0, sizeof(fBodyBuf));
	memset(fPacketBuf, 0, sizeof(fPacketBuf));
	memset(fConfigBuf, 0, sizeof(fConfigBuf));
	memset(fNow, 0, sizeof(fNow));
	memset(fPrev, 0, sizeof(fPrev));
	memset(fPx, 0, sizeof(fPx));
	memset(fPy, 0, sizeof(fPy));
	fPmAttachState = kSweetTcmPmDetached;
	fPmCurrentState = (uint32_t)kSweetTcmPowerStateOn;
	fPmOnCallbacks = 0u;
	fPmRefusedTransitions = 0u;
	fPmLastRefusal = kIOReturnSuccess;
	fPmInitialized = false;
	fPmJoined = false;
	fPmRegistered = false;
	fPmStopping = false;
	return true;
}

bool
SweetSynapticsTCM::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	int enabled = 1;
	int legacy = 0;
	(void)PE_parse_boot_argn("sweettouch", &enabled, sizeof(enabled));
	(void)PE_parse_boot_argn("sweettouchlegacy", &legacy, sizeof(legacy));
	if (!enabled || legacy) {
		SWEET_LOG_INFO("SWEET TCM: planID=Q5 phase=start skipped=%s\n",
		    !enabled ? "sweettouch=0" : "sweettouchlegacy=1");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOQcomGeniI2CDevice *nub = OSDynamicCast(IOQcomGeniI2CDevice, provider);
	if (!nub || !nub->controller() || !nub->hasValidAddress()) {
		SWEET_LOG_ERROR("SWEET TCM: planID=Q5 phase=start result=%d detail=invalid-nub\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t abi = 0u;
	uint32_t resetGpio = 0u, pwrA = 0u, pwrB = 0u, irqGpio = 0u;
	uint32_t startDelayS = 0u, maxContacts = kSweetTcmMaxContactsCap;
	if (!tcmReadU32Prop(nub, "sweet,tcm-abi", &abi) || abi != kSweetTcmAbiVersion ||
	    !tcmReadU32Prop(nub, "reset-gpio", &resetGpio) ||
	    !tcmReadU32PairProp(nub, "pwr-gpios", &pwrA, &pwrB) ||
	    !tcmReadU32Prop(nub, "irq-gpio", &irqGpio)) {
		SWEET_LOG_ERROR("SWEET TCM: planID=Q5 phase=start result=%d detail=missing-adt-props\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	(void)tcmReadU32Prop(nub, "start-delay-s", &startDelayS);
	(void)tcmReadU32Prop(nub, "max-contacts", &maxContacts);
	if (maxContacts == 0u || maxContacts > kSweetTcmMaxContactsCap) {
		maxContacts = kSweetTcmMaxContactsCap;
	}
	if (resetGpio >= TLMM_PIN_MAX || pwrA >= TLMM_PIN_MAX ||
	    pwrB >= TLMM_PIN_MAX || irqGpio >= TLMM_PIN_MAX ||
	    resetGpio == pwrA || resetGpio == pwrB || resetGpio == irqGpio ||
	    pwrA == pwrB || pwrA == irqGpio || pwrB == irqGpio) {
		SWEET_LOG_ERROR("SWEET TCM: planID=Q5 phase=start result=%d detail=invalid-gpios\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	(void)PE_parse_boot_argn("sweettouchdelay", &startDelayS, sizeof(startDelayS));
	(void)PE_parse_boot_argn("sweettouchflip", &fFlip, sizeof(fFlip));
	(void)PE_parse_boot_argn("sweettouchsleep", &fDeepSleepMode, sizeof(fDeepSleepMode));

	fLock = IOLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	bool expectedActive = false;
	if (!__atomic_compare_exchange_n(&gSynapticsTcmActive, &expectedActive, true,
	    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		SWEET_LOG_WARN("SWEET TCM: planID=Q5 phase=start result=%d detail=already-active\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fActiveClaimed = true;

	fNub         = nub;
	fSlaveAddr   = nub->slaveAddress();
	fResetGpio   = resetGpio;
	fPwrAGpio    = pwrA;
	fPwrBGpio    = pwrB;
	fIrqGpio     = irqGpio;
	fStartDelayS = startDelayS;
	fMaxContacts = maxContacts;

	fBackendBound = SweetTouchPanel::bindNativeBackend(&kSweetTcmBackendOps, this);

	IOLockLock(fLock);
	fReady = true;
	IOLockUnlock(fLock);

	attachPowerPlane(provider);
	SweetTcmPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	setProperty("SweetTcmABI", (unsigned long long)kSweetTcmAbiVersion, 32);
	setProperty("I2CAddress", (unsigned long long)fSlaveAddr, 32);
	__atomic_store_n(&gSynapticsTcmInstance, this, __ATOMIC_RELEASE);
	registerService();

	/* Strictly 0 MMIO/GPIO/I2C writes at start(). Launch the touch worker
	 * directly via standard IOKit/ADT lifecycle; workerLoop() waits only for
	 * its real IOKit dependencies (TLMM, SweetTouchPanel, QUP clock/SMMU/GPI)
	 * rather than a 20 s blind timer or sweet_board_init(). */
	SWEET_LOG_INFO(
	    "SWEET TCM: planID=Q5 phase=start result=0 addr=%#x rst=%u pwr=%u,%u irq=%u delay=%u maxc=%u reg-conn=%u writes=0\n",
	    (unsigned)fSlaveAddr, fResetGpio, fPwrAGpio, fPwrBGpio, fIrqGpio,
	    fStartDelayS, fMaxContacts, pmState.registryConnected ? 1u : 0u);
	(void)launchWorker();
	return true;
}

IOReturn
SweetSynapticsTCM::launchWorker(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fWorkerLaunched) {
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	fWorkerLaunched = true;
	IOLockUnlock(fLock);

#if !defined(SWEET_TCM_HOST_TEST)
	this->retain();
	thread_t thread = THREAD_NULL;
	kern_return_t kr = kernel_thread_start(workerEntry, this, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
		return kIOReturnSuccess;
	}
	this->release();
	IOLockLock(fLock);
	fWorkerLaunched = false;
	IOLockUnlock(fLock);
	SWEET_LOG_ERROR("SWEET TCM: planID=Q5 phase=thread result=%d\n", kr);
	return kIOReturnNoResources;
#else
	return kIOReturnSuccess;
#endif
}

/* ---- Timing & Panel Coordination ---- */

uint64_t
SweetSynapticsTCM::nowNs(void) const
{
	uint64_t n = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &n);
	return n;
}

bool
SweetSynapticsTCM::panelInterrupted(void) const
{
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return true;
	return fPanelServicing &&
	       (__atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE) != 0u ||
	        nowNs() >= fPanelDeadline);
}

void
SweetSynapticsTCM::waitMs(uint32_t ms)
{
	if (ms == 0u) return;
#if defined(SWEET_TCM_HOST_TEST)
	(void)ms;
#else
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&fWaitChan, THREAD_UNINT, deadline);
	if (panelInterrupted() || __atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	thread_block(THREAD_CONTINUE_NULL);
#endif
}

void
SweetSynapticsTCM::irqWait(uint32_t observed)
{
#if defined(SWEET_TCM_HOST_TEST)
	(void)observed;
#else
	(void)assert_wait(&fIrqChan, THREAD_UNINT);
	if (__atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE) != observed ||
	    __atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE) == 3u ||
	    (__atomic_load_n(&fPanelFrame, __ATOMIC_ACQUIRE) & 15u) != SWEET_TOUCH_RUNNING ||
	    __atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	thread_block(THREAD_CONTINUE_NULL);
#endif
}

void
SweetSynapticsTCM::panelWait(void)
{
#if !defined(SWEET_TCM_HOST_TEST)
	(void)assert_wait(&fIrqChan, THREAD_UNINT);
	if ((__atomic_load_n(&fPanelFrame, __ATOMIC_ACQUIRE) & 15u) != SWEET_TOUCH_QUIESCED ||
	    __atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	thread_block(THREAD_CONTINUE_NULL);
#endif
}

void
SweetSynapticsTCM::panelPublish(uint64_t frame, unsigned state)
{
	__atomic_store_n(&fPanelFrame, (frame & ~15ULL) | (uint64_t)state, __ATOMIC_RELEASE);
}

int
SweetSynapticsTCM::panelRequest(unsigned resume, uint64_t *token)
{
	if (!token) return EINVAL;
	*token = 0ULL;
	if (resume > 1u) return EINVAL;
	if (!__atomic_load_n(&fPanelLive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return EAGAIN;
	}
	uint64_t frame = __atomic_load_n(&fPanelFrame, __ATOMIC_ACQUIRE);
	unsigned state = (unsigned)(frame & 15u);
	if (state != (resume ? SWEET_TOUCH_QUIESCED : SWEET_TOUCH_RUNNING)) return EBUSY;
	uint64_t ticket = (frame >> 4) + 1ULL;
	if (ticket > kSweetTcmPanelLimit) return EOVERFLOW;
	uint64_t next = (ticket << 4) |
	    (uint64_t)(resume ? SWEET_TOUCH_RESUME_REQUESTED : SWEET_TOUCH_PAUSE_REQUESTED);
	if (!__atomic_compare_exchange_n(&fPanelFrame, &frame, next, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	*token = ticket;
	thread_wakeup(&fIrqChan);
	return 0;
}

int
SweetSynapticsTCM::panelSnapshot(uint64_t token, struct sweet_touch_panel_status *out)
{
	if (!out) return EINVAL;
	memset(out, 0, sizeof(*out));
	uint64_t frame = __atomic_load_n(&fPanelFrame, __ATOMIC_ACQUIRE);
	if (token && token != (frame >> 4)) return ENOENT;
	out->token      = frame >> 4;
	out->state      = (unsigned)(frame & 15u);
	out->available  = __atomic_load_n(&fPanelLive, __ATOMIC_ACQUIRE);
	out->deep_sleep = __atomic_load_n(&fDeepSleepActive, __ATOMIC_ACQUIRE);
	return 0;
}

void
SweetSynapticsTCM::panelClose(void)
{
	uint64_t frame = __atomic_load_n(&fPanelFrame, __ATOMIC_ACQUIRE);
	if (frame >> 4) {
		__atomic_store_n(&fPanelCancel, 1u, __ATOMIC_RELEASE);
		thread_wakeup(&fIrqChan);
		thread_wakeup(&fWaitChan);
	}
}

/* ---- Pure-AGPIO ATTN Interrupt Helpers (0 Raw TLMM / 0 Raw GICD) ---- */

bool
SweetSynapticsTCM::irqConfigureInput(void)
{
	if (fUsePanelIrq) {
		return SweetTouchPanel::panelIrqConfigureInput();
	}
	return fOwnedIrqPin &&
	       fOwnedIrqPin->configure(TLMM_GPIO_MUX_GPIO, TLMM_GPIO_PULL_UP,
	           TLMM_GPIO_DRIVE_8MA, false, false) == kIOReturnSuccess;
}

bool
SweetSynapticsTCM::irqPrepare(void)
{
	if (fUsePanelIrq) {
		return SweetTouchPanel::panelIrqPrepare();
	}
	return fOwnedIrqPin && fOwnedIrqPin->prepareInterrupt() == kIOReturnSuccess;
}

void
SweetSynapticsTCM::irqMask(void)
{
	if (fUsePanelIrq) {
		SweetTouchPanel::panelIrqMask();
	} else if (fOwnedIrqPin) {
		(void)fOwnedIrqPin->maskInterrupt();
	}
}

void
SweetSynapticsTCM::irqUnmask(void)
{
	if (fUsePanelIrq) {
		SweetTouchPanel::panelIrqUnmask();
	} else if (fOwnedIrqPin) {
		(void)fOwnedIrqPin->resumeInterrupt();
	}
}

void
SweetSynapticsTCM::irqAck(void)
{
	if (fUsePanelIrq) {
		SweetTouchPanel::panelIrqAck();
	} else if (fOwnedIrqPin) {
		(void)fOwnedIrqPin->ackInterrupt();
	}
}

uint32_t
SweetSynapticsTCM::irqConfiguration(void) const
{
	if (fUsePanelIrq) {
		return SweetTouchPanel::panelIrqConfiguration();
	}
	struct tlmm_pin_config cfg;
	if (fOwnedIrqPin && fOwnedIrqPin->getConfig(&cfg) == kIOReturnSuccess) {
		return cfg.intr_cfg;
	}
	return ~0u;
}

bool
SweetSynapticsTCM::irqLevel(void) const
{
	if (fUsePanelIrq) {
		return SweetTouchPanel::panelIrqLevel();
	}
	return fOwnedIrqPin ? fOwnedIrqPin->getValue() : true;
}

bool
SweetSynapticsTCM::irqStatusPending(void) const
{
	if (fUsePanelIrq) {
		return SweetTouchPanel::panelIrqStatusPending();
	}
	return fOwnedIrqPin ? fOwnedIrqPin->isInterruptPending() : false;
}

void
SweetSynapticsTCM::handleIrq(void)
{
	uint32_t expected = 1u;
	if (__atomic_compare_exchange_n(&fIrqState, &expected, 2u, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		irqMask();
		__atomic_add_fetch(&fIrqHits, 1u, __ATOMIC_RELEASE);
		thread_wakeup(&fIrqChan);
		return;
	}
	/* Parked (5) or already pending/failed (2/3): never touch unowned registers. */
}

void
SweetSynapticsTCM::irqFail(const char *reason)
{
	__atomic_store_n(&fIrqState, 3u, __ATOMIC_RELEASE);
	irqMask();
	SWEET_LOG_ERROR("SWEET TOUCH IRQ: FAILED %s hits=%u empty=%u; touch stopped\n",
	    reason ? reason : "unknown",
	    __atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE), fIrqEmpty);
}

bool
SweetSynapticsTCM::irqArm(void)
{
	if (!irqPrepare()) {
		irqFail("handle preparation");
		return false;
	}
	if (panelInterrupted()) return false;

	__atomic_store_n(&fIrqState, 1u, __ATOMIC_RELEASE);
	irqUnmask();

	uint32_t padCfg = irqConfiguration();
	uint32_t padState = __atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE);
	if (padCfg == ~0u || (padState != 1u && padState != 2u) ||
	    (!(padCfg & 1u) && padState != 2u)) {
		SWEET_LOG_ERROR("SWEET TOUCH IRQ: handle arm rejected cfg=%#x state=%u\n",
		    padCfg, padState);
		irqFail("handle enable readback");
		return false;
	}
	if (padState == 2u) {
		SWEET_LOG_INFO("SWEET TOUCH IRQ: arm observed deferred packet cfg=%#x state=%u\n",
		    padCfg, padState);
	}
	SWEET_LOG_INFO("SWEET TOUCH IRQ: armed gpio=%u cfg=%#x pending=%u attn=%u\n",
	    fIrqGpio, padCfg, irqStatusPending() ? 1u : 0u, irqLevel() ? 1u : 0u);
	return true;
}

bool
SweetSynapticsTCM::panelMask(void)
{
	__atomic_store_n(&fIrqState, 5u, __ATOMIC_RELEASE);
	uint32_t cfg = irqConfiguration();
	if (cfg == ~0u) {
		irqMask();
		SWEET_LOG_ERROR("SWEET TOUCH PANEL: ATTN gpio%u IRQ config unreadable\n", fIrqGpio);
		return false;
	}
	fPanelPinCfg = cfg & ~1u;
	irqMask();
	uint32_t readback = irqConfiguration();
	if (readback != fPanelPinCfg) {
		SWEET_LOG_ERROR("SWEET TOUCH PANEL: ATTN disable mismatch want=%#x read=%#x\n",
		    fPanelPinCfg, readback);
		return false;
	}
	return true;
}

/* ---- Parent IOQcomGeniI2CDevice Transport ---- */

int
SweetSynapticsTCM::i2cWrite(const uint8_t *tx, size_t len)
{
	if (panelInterrupted()) return ECANCELED;
	if (!fNub || !fBusOpen) return ENODEV;
	IOReturn rc = fNub->writeBytes(tx, (uint32_t)len, false);
	int err = tcmIoReturnToErrno(rc);
	if (err) fI2cErrors++;
	return err;
}

int
SweetSynapticsTCM::i2cRead(uint8_t *rx, size_t len)
{
	if (panelInterrupted()) return ECANCELED;
	if (!fNub || !fBusOpen) return ENODEV;
	IOReturn rc = fNub->readBytes(rx, (uint32_t)len, false);
	int err = tcmIoReturnToErrno(rc);
	if (err) fI2cErrors++;
	return err;
}

/* ---- TouchComm v1/v2 Protocol ---- */

uint8_t
SweetSynapticsTCM::crc6(const uint8_t *p, unsigned bits)
{
	uint8_t crc = 0x3fu;
	for (unsigned i = 0; i < bits; ++i) {
		unsigned bit = (((unsigned)crc >> 5) ^ ((unsigned)p[i / 8u] >> (7u - i % 8u))) & 1u;
		crc = (uint8_t)((((unsigned)crc << 1) & 0x3fu) ^ (bit ? 3u : 0u));
	}
	return crc;
}

uint16_t
SweetSynapticsTCM::crc16(const uint8_t *p, unsigned size)
{
	uint16_t crc = 0xffffu;
	for (unsigned i = 0; i < size; ++i) {
		crc ^= (uint16_t)p[i] << 8;
		for (unsigned b = 0; b < 8u; ++b) {
			crc = (uint16_t)(((unsigned)crc << 1) ^ ((crc & 0x8000u) ? 0x1021u : 0u));
		}
	}
	return crc;
}

int
SweetSynapticsTCM::writeV2(uint8_t cmd, const uint8_t *data, unsigned length)
{
	unsigned size = 4u + length + (length ? 2u : 0u);
	fTcm.stage = "write";
	fTcm.detail = length;
	if (length > kSweetTcmPayloadMax || (length && !data) ||
	    (fTcm.maxWrite && size > fTcm.maxWrite)) {
		return -90;
	}
	fPacketBuf[0] = cmd;
	fPacketBuf[1] = (uint8_t)length;
	fPacketBuf[2] = (uint8_t)(length >> 8);
	fPacketBuf[3] = (uint8_t)((fTcm.sequence++ & 1u) << 6);
	fPacketBuf[3] |= crc6(fPacketBuf, 26u);
	if (length) {
		memcpy(fPacketBuf + 4, data, length);
		uint16_t crc = crc16(fPacketBuf, length + 4u);
		fPacketBuf[length + 4u] = (uint8_t)(crc >> 8);
		fPacketBuf[length + 5u] = (uint8_t)crc;
	}
	return i2cWrite(fPacketBuf, size);
}

int
SweetSynapticsTCM::responseV2(void)
{
	uint8_t head[4] = { 0, 0, 0, 0 };
	fTcm.stage = "header";
	fTcm.detail = 0u;
	int rc = i2cRead(head, sizeof(head));
	if (rc) return rc;
	fTcm.detail = tcmLe32(head);
	if (crc6(head, 32u)) return -74;
	fTcm.code = head[0];
	fTcm.length = tcmLe16(head + 1);
	bool discard = fTcm.length > kSweetTcmPayloadMax;
	if (discard && (fTcm.ready || fTcm.code != kSweetTcmReportOversized)) return -90;
	unsigned cap = fTcm.maxRead ? fTcm.maxRead : 256u;
	if (cap > sizeof(fBodyBuf)) cap = (unsigned)sizeof(fBodyBuf);
	if (cap <= 6u) {
		fTcm.stage = "read limit";
		fTcm.detail = cap;
		return -90;
	}
	for (unsigned offset = 0u; offset < fTcm.length;) {
		unsigned size = fTcm.length - offset;
		if (size > cap - 6u) size = cap - 6u;
		for (unsigned retry = 0u; retry < 5u; ++retry) {
			rc = writeV2(retry ? 8u : 7u, NULL, 0u);
			if (rc) return rc;
			fTcm.stage = "continued";
			fTcm.detail = 0u;
			rc = i2cRead(fBodyBuf, size + 6u);
			if (rc) return rc;
			fTcm.detail = tcmLe32(fBodyBuf);
			if (!crc6(fBodyBuf, 32u) && !crc16(fBodyBuf, size + 6u)) break;
			fTcm.stage = "body CRC";
			if (retry == 4u) return -74;
		}
		if (!discard) memcpy(fTcm.payload + offset, fBodyBuf + 4, size);
		offset += size;
	}
	return 0;
}

int
SweetSynapticsTCM::exchangeV2(uint8_t cmd, const uint8_t *data, unsigned length)
{
	uint8_t seq = fTcm.sequence;
	for (unsigned retry = 0u; retry < 5u; ++retry) {
		fTcm.sequence = seq;
		int rc = writeV2(cmd, data, length);
		if (rc) return rc;
		waitMs(1u);
		rc = responseV2();
		if (rc) return rc;
		if (fTcm.code != 8u && fTcm.code != 0xfeu) return 0;
	}
	fTcm.stage = "retry";
	fTcm.detail = fTcm.code;
	return -5;
}

int
SweetSynapticsTCM::requestV2(uint8_t cmd, const uint8_t *data, unsigned length)
{
	unsigned cap = fTcm.maxWrite ? fTcm.maxWrite : (kSweetTcmPayloadMax + 6u);
	if (cap > kSweetTcmPayloadMax + 6u) cap = kSweetTcmPayloadMax + 6u;
	fTcm.stage = "write limit";
	fTcm.detail = cap;
	if (length > kSweetTcmPayloadMax || (length && (!data || cap <= 6u)) || cap < 4u) {
		return -90;
	}
	unsigned offset = 0u;
	do {
		unsigned size = length - offset;
		if (size && size > cap - 6u) size = cap - 6u;
		int rc = exchangeV2(offset ? 1u : cmd, data ? data + offset : NULL, size);
		if (rc) return rc;
		if (fTcm.code == kSweetTcmReportIdentify && cmd != kSweetTcmCmdIdentify) {
			fTcm.stage = "restart";
			return -104;
		}
		if (fTcm.code < 0x10u && fTcm.code != 1u && fTcm.code != 4u && fTcm.code != 7u) {
			fTcm.stage = "reply";
			fTcm.detail = fTcm.code;
			return -5;
		}
		offset += size;
	} while (offset < length);
	return 0;
}

int
SweetSynapticsTCM::tcmMessage(void)
{
	uint8_t head[4] = { 0, 0, 0, 0 };
	if (fTcm.version == 2u) {
		return exchangeV2(0x0au, NULL, 0u);
	}
	fTcm.stage = "header";
	fTcm.detail = 0u;
	int rc = i2cRead(head, sizeof(head));
	if (rc) return rc;
	fTcm.detail = tcmLe32(head);
	if (head[0] != 0xa5u) {
		if (!fTcm.version && fTcm.detail && fTcm.detail != 0xffffffffu && !crc6(head, 32u)) {
			fTcm.version = 2u;
			return 0;
		}
		return -71;
	}
	fTcm.version = 1u;
	fTcm.code = head[1];
	fTcm.length = tcmLe16(head + 2);
	if (fTcm.length > kSweetTcmPayloadMax) {
		if (fTcm.ready || fTcm.code != kSweetTcmReportOversized) return -90;
		unsigned left = fTcm.length;
		while (left) {
			unsigned size = left > kSweetTcmPayloadMax ? kSweetTcmPayloadMax : left;
			fTcm.stage = "continued";
			fTcm.detail = 0u;
			rc = i2cRead(fBodyBuf, size + 2u + (size == left ? 5u : 0u));
			if (rc) return rc;
			fTcm.detail = tcmLe32(fBodyBuf);
			if (fBodyBuf[0] != 0xa5u || fBodyBuf[1] != 3u) return -71;
			if (size == left && fBodyBuf[size + 2u] != 0x5au) {
				fTcm.stage = "padding";
				fTcm.detail = fBodyBuf[size + 2u];
				return -71;
			}
			left -= size;
		}
		return 0;
	}
	if (!fTcm.length) return 0;

	fTcm.stage = "continued";
	fTcm.detail = 0u;
	rc = i2cRead(fBodyBuf, (size_t)fTcm.length + 7u);
	if (rc) return rc;
	fTcm.detail = tcmLe32(fBodyBuf);
	if (fBodyBuf[0] != 0xa5u || fBodyBuf[1] != 3u) return -71;
	if (fBodyBuf[fTcm.length + 2u] != 0x5au) {
		fTcm.stage = "padding";
		fTcm.detail = fBodyBuf[fTcm.length + 2u];
		return -71;
	}
	if (fTcm.code == kSweetTcmReportIdentify) {
		fTcm.crc = tcmLe16(fBodyBuf + fTcm.length + 3u) != 0x5a5au ? 1u : 0u;
	}
	memcpy(fTcm.payload, fBodyBuf + 2, fTcm.length);
	return 0;
}

int
SweetSynapticsTCM::tcmCommand(uint8_t cmd, const uint8_t *data, unsigned length)
{
	int rc;
	fTcm.command = cmd;
	fTcm.stage = "write";
	fTcm.detail = length;
	if (fTcm.version == 2u) {
		rc = requestV2(cmd, data, length);
	} else {
		if (length > kSweetTcmPayloadMax || (length && !data) ||
		    (fTcm.maxWrite && length + 3u + 2u * fTcm.crc > fTcm.maxWrite)) {
			return -90;
		}
		fPacketBuf[0] = cmd;
		fPacketBuf[1] = (uint8_t)length;
		fPacketBuf[2] = (uint8_t)(length >> 8);
		if (length) memcpy(fPacketBuf + 3, data, length);
		unsigned size = length + 3u;
		if (fTcm.crc) {
			uint16_t crc = crc16(fPacketBuf, size);
			fPacketBuf[size++] = (uint8_t)crc;
			fPacketBuf[size++] = (uint8_t)(crc >> 8);
		}
		rc = i2cWrite(fPacketBuf, size);
	}
	if (rc) return rc;

	for (unsigned n = 0u; n < 300u; ++n) {
		if (panelInterrupted()) return ECANCELED;
		if (fTcm.version != 2u || n) {
			waitMs(10u);
			rc = tcmMessage();
			if (rc) return rc;
		}
		if (fTcm.code == 1u ||
		    (cmd == kSweetTcmCmdIdentify && fTcm.code == kSweetTcmReportIdentify)) {
			return 0;
		}
		if (fTcm.code == kSweetTcmReportIdentify) {
			fTcm.stage = "restart";
			return -104;
		}
		if (fTcm.code >= 0xfeu ||
		    (fTcm.code && fTcm.code < 0x10u && fTcm.code != 4u && fTcm.code != 7u)) {
			fTcm.stage = "reply";
			fTcm.detail = fTcm.code;
			return -5;
		}
	}
	fTcm.stage = "timeout";
	return -110;
}

void
SweetSynapticsTCM::tcmFail(int rc)
{
	SWEET_LOG_WARN(
	    "SWEET TOUCH: TouchComm v%u cmd %#x failed at \"%s\" rc=%d detail=%#x code=%#x len=%u i2c-errors=%u\n",
	    fTcm.version, fTcm.command, fTcm.stage ? fTcm.stage : "?", rc,
	    fTcm.detail, fTcm.code, fTcm.length, fI2cErrors);
}

int
SweetSynapticsTCM::tcmStart(void)
{
	memset(&fTcm, 0, sizeof(fTcm));
	int rc = tcmMessage();
	if (rc) return rc;
	if (fTcm.code != kSweetTcmReportIdentify) {
		rc = tcmCommand(kSweetTcmCmdIdentify, NULL, 0u);
		if (rc) return rc;
	}
	fTcm.stage = "identify";
	fTcm.detail = fTcm.length;
	if (fTcm.length < 24u) return -71;

	char part[17];
	memcpy(part, fTcm.payload + 2, 16u);
	part[16] = '\0';
	for (unsigned i = 0u; i < 16u; ++i) {
		if (part[i] && ((uint8_t)part[i] < 0x20u || (uint8_t)part[i] > 0x7eu)) {
			part[i] = '?';
		}
	}
	fTcm.mode = fTcm.payload[1];
	fTcm.maxWrite = tcmLe16(fTcm.payload + 22);
	if (fTcm.version == 2u && fTcm.length >= 26u) {
		fTcm.maxRead = tcmLe16(fTcm.payload + 24);
	}
	SWEET_LOG_INFO(
	    "SWEET TOUCH: TouchComm v%u identify: proto %u mode %u part \"%s\" build %u max-write %u max-read %u crc %u\n",
	    fTcm.version, fTcm.payload[0], fTcm.mode, part,
	    fTcm.length >= 22u ? (unsigned)tcmLe32(fTcm.payload + 18) : 0u,
	    fTcm.maxWrite, fTcm.maxRead, fTcm.crc);
	fTcm.detail = fTcm.mode;
	if (fTcm.mode != 1u) {
		SWEET_LOG_ERROR("SWEET TOUCH: controller not in application mode (%u); touch withheld\n",
		    fTcm.mode);
		return -19;
	}

	rc = tcmCommand(kSweetTcmCmdGetAppInfo, NULL, 0u);
	if (rc) return rc;
	fTcm.stage = "app info";
	fTcm.detail = fTcm.length;
	if (fTcm.length < 38u) return -71;

	unsigned status = tcmLe16(fTcm.payload + 2);
	fTcm.configSize = tcmLe16(fTcm.payload + 12);
	fTcm.maxX = tcmLe16(fTcm.payload + 32);
	fTcm.maxY = tcmLe16(fTcm.payload + 34);
	unsigned objects = tcmLe16(fTcm.payload + 36);
	SWEET_LOG_INFO("SWEET TOUCH: app info status %u config %u max %ux%u objects %u\n",
	    status, fTcm.configSize, fTcm.maxX, fTcm.maxY, objects);
	fTcm.detail = status;
	if (status) return -71;

	fTcm.stage = "limits";
	fTcm.detail = ((uint32_t)fTcm.configSize << 16) | objects;
	if (!fTcm.maxX || !fTcm.maxY || !objects ||
	    fTcm.configSize < sizeof(kSweetTcmReportFormat) ||
	    fTcm.configSize > kSweetTcmPayloadMax) {
		return -71;
	}

	uint8_t report = (uint8_t)kSweetTcmReportTouch;
	rc = tcmCommand(kSweetTcmCmdDisableReport, &report, 1u);
	if (rc) return rc;

	memset(fConfigBuf, 0, sizeof(fConfigBuf));
	memcpy(fConfigBuf, kSweetTcmReportFormat, sizeof(kSweetTcmReportFormat));
	rc = tcmCommand(kSweetTcmCmdSetTouchCfg, fConfigBuf, fTcm.configSize);
	if (rc) return rc;

	rc = tcmCommand(kSweetTcmCmdGetTouchCfg, NULL, 0u);
	if (rc) return rc;
	fTcm.stage = "format";
	fTcm.detail = fTcm.length >= 4u ? tcmLe32(fTcm.payload) : fTcm.length;
	if (fTcm.length < sizeof(kSweetTcmReportFormat) ||
	    memcmp(fTcm.payload, kSweetTcmReportFormat, sizeof(kSweetTcmReportFormat)) != 0) {
		return -71;
	}

	report = (uint8_t)kSweetTcmReportTouch;
	rc = tcmCommand(kSweetTcmCmdEnableReport, &report, 1u);
	if (rc) return rc;

	fTcm.ready = 1u;
	return 0;
}

int
SweetSynapticsTCM::tcmEnterDeepSleep(uint64_t token)
{
	if (__atomic_load_n(&fDeepSleepActive, __ATOMIC_ACQUIRE)) return 0;
	uint8_t report = (uint8_t)kSweetTcmReportTouch;
	int rc = tcmCommand(kSweetTcmCmdDisableReport, &report, 1u);
	if (rc) {
		if (rc != ECANCELED) tcmFail(rc);
		return rc;
	}
	rc = tcmCommand(kSweetTcmCmdEnterSleep, NULL, 0u);
	if (rc) {
		if (rc != ECANCELED) tcmFail(rc);
		return rc;
	}
	__atomic_store_n(&fDeepSleepActive, 1u, __ATOMIC_RELEASE);
	fDeepSleepEnters++;
	SWEET_LOG_INFO("SWEET TOUCH SLEEP: planID=L2-1 op=enter-deep-sleep token=%llu result=0 enters=%u\n",
	    token, fDeepSleepEnters);
	return 0;
}

int
SweetSynapticsTCM::tcmExitDeepSleep(uint64_t token)
{
	if (!__atomic_load_n(&fDeepSleepActive, __ATOMIC_ACQUIRE)) return 0;
	int rc = tcmCommand(kSweetTcmCmdExitSleep, NULL, 0u);
	if (rc) {
		if (rc != ECANCELED) tcmFail(rc);
		SWEET_LOG_ERROR("SWEET TOUCH SLEEP: planID=L2-1 op=exit-deep-sleep token=%llu result=%d code=%#x\n",
		    token, rc, fTcm.code);
		return rc;
	}
	__atomic_store_n(&fDeepSleepActive, 0u, __ATOMIC_RELEASE);
	fDeepSleepExits++;
	SWEET_LOG_INFO("SWEET TOUCH SLEEP: planID=L2-1 op=exit-deep-sleep token=%llu result=0 exits=%u\n",
	    token, fDeepSleepExits);
	waitMs(10u);
	return 0;
}

int
SweetSynapticsTCM::tcmDecode(const uint8_t *p, size_t length, SweetTcmContact *out)
{
	if (!length || p[0] > fMaxContacts || length != 1u + 6u * (size_t)p[0]) {
		return -71;
	}
	uint16_t seen = 0u;
	memset(out, 0, sizeof(*out) * kSweetTcmMaxContactsCap);
	for (unsigned n = 0u; n < p[0]; ++n) {
		const uint8_t *c = p + 1u + n * 6u;
		unsigned id = c[0];
		if (id >= fMaxContacts || (seen & (1u << id))) return -71;
		seen |= (uint16_t)(1u << id);
		uint16_t x = tcmLe16(c + 2);
		uint16_t y = tcmLe16(c + 4);
		if (x > fTcm.maxX || y > fTcm.maxY) return -71;
		if (c[1] != 1u && c[1] != 2u) continue;
		out[id].active = 1u;
		out[id].x = x;
		out[id].y = y;
	}
	return 0;
}

void
SweetSynapticsTCM::mapContact(const SweetTcmContact *c, int *px, int *py) const
{
	unsigned x = c->x, y = c->y, mx = fTcm.maxX, my = fTcm.maxY;
	if (fFlip & 4u) {
		unsigned t = x; x = y; y = t;
		t = mx; mx = my; my = t;
	}
	if (fFlip & 1u) x = mx - x;
	if (fFlip & 2u) y = my - y;
	*px = (int)((uint64_t)x * (SWEET_DEV_FB_W - 1) / mx);
	*py = (int)((uint64_t)y * (SWEET_DEV_FB_H - 1) / my);
}

void
SweetSynapticsTCM::reportContacts(void)
{
	for (unsigned id = 0u; id < fMaxContacts; ++id) {
		if (fNow[id].active) {
			int x = 0, y = 0;
			mapContact(&fNow[id], &x, &y);
			fPx[id] = x;
			fPy[id] = y;
			fEvents++;
			if (!fPrev[id].active || (++fMoves % 25u) == 0u) {
				SWEET_LOG_DEBUG("SWEET TOUCH: f%u %s raw %u,%u -> %d,%d\n",
				    id, fPrev[id].active ? "move" : "down",
				    fNow[id].x, fNow[id].y, x, y);
			}
			sweet_hid_touch((int)id, 1, x, y);
		} else if (fPrev[id].active) {
			fEvents++;
			SWEET_LOG_DEBUG("SWEET TOUCH: f%u up %d,%d\n", id, fPx[id], fPy[id]);
			sweet_hid_touch((int)id, 0, fPx[id], fPy[id]);
		}
		fPrev[id] = fNow[id];
	}
}

void
SweetSynapticsTCM::releaseAllContacts(void)
{
	memset(fNow, 0, sizeof(fNow));
	reportContacts();
}

/* ---- GPIO Power-On, Bring-Up, Event Loop & Panel Coordination ---- */

IOReturn
SweetSynapticsTCM::acquireAndPowerOnGpios(void)
{
	TLMMGPIOController *tlmm = TLMMGPIOController::getController();
	if (!tlmm) return kIOReturnNotReady;

	fResetPin = tlmm->acquirePin(fResetGpio, "synaptics-tcm-rst");
	if (!fResetPin) return kIOReturnBusy;
	fPwrAPin = tlmm->acquirePin(fPwrAGpio, "synaptics-tcm-pwra");
	if (!fPwrAPin) return kIOReturnBusy;
	fPwrBPin = tlmm->acquirePin(fPwrBGpio, "synaptics-tcm-pwrb");
	if (!fPwrBPin) return kIOReturnBusy;

	if (SweetTouchPanel::panelIrqViaTlmm()) {
		fUsePanelIrq = true;
	} else {
		fUsePanelIrq = false;
		fOwnedIrqPin = tlmm->acquirePin(fIrqGpio, "synaptics-tcm-attn");
		if (!fOwnedIrqPin) {
			/* SweetTouchPanel may be mid-claim on gpio122 between acquirePin()
			 * and publishing fIRQViaTLMM. Retry briefly so we adopt the panel
			 * facade cleanly instead of aborting the touch worker with Busy. */
			for (unsigned retry = 1u; retry <= 20u; ++retry) {
				if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
				    __atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE)) {
					return kIOReturnNotReady;
				}
				waitMs(50u);
				if (SweetTouchPanel::panelIrqViaTlmm()) {
					fUsePanelIrq = true;
					SWEET_LOG_INFO(
					    "SWEET TCM: planID=Q5 phase=gpio-power detail=adopted-panel-irq retries=%u\n",
					    retry);
					break;
				}
				fOwnedIrqPin = tlmm->acquirePin(fIrqGpio, "synaptics-tcm-attn");
				if (fOwnedIrqPin) {
					break;
				}
			}
			if (!fUsePanelIrq && !fOwnedIrqPin) {
				return kIOReturnBusy;
			}
		}
		if (!fUsePanelIrq) {
			IOReturn irc = fOwnedIrqPin->setInterrupt(TLMM_IRQ_LEVEL_LOW,
			    ownedIrqTrampoline, this);
			if (irc != kIOReturnSuccess) return irc;
		}
	}

	/* LG PEP D0 sequence strictly through AGPIO handles (0 raw TLMM). */
	if (!irqConfigureInput()) return kIOReturnIOError;
	IOReturn rc = fResetPin->configure(TLMM_GPIO_MUX_GPIO, TLMM_GPIO_PULL_NONE,
	    TLMM_GPIO_DRIVE_8MA, true, false);
	if (rc != kIOReturnSuccess) return rc;
	rc = fPwrAPin->configure(TLMM_GPIO_MUX_GPIO, TLMM_GPIO_PULL_UP,
	    TLMM_GPIO_DRIVE_8MA, true, true);
	if (rc != kIOReturnSuccess) return rc;
	waitMs(1u);
	rc = fPwrBPin->configure(TLMM_GPIO_MUX_GPIO, TLMM_GPIO_PULL_UP,
	    TLMM_GPIO_DRIVE_8MA, true, true);
	if (rc != kIOReturnSuccess) return rc;
	waitMs(20u);
	rc = fResetPin->setValue(true);
	if (rc != kIOReturnSuccess) return rc;
	waitMs(200u);
	return kIOReturnSuccess;
}

void
SweetSynapticsTCM::releaseGpios(void)
{
	if (fOwnedIrqPin) {
		(void)fOwnedIrqPin->disableInterrupt();
		fOwnedIrqPin->put();
		fOwnedIrqPin = NULL;
	}
	if (fPwrBPin) { fPwrBPin->put(); fPwrBPin = NULL; }
	if (fPwrAPin) { fPwrAPin->put(); fPwrAPin = NULL; }
	if (fResetPin) { fResetPin->put(); fResetPin = NULL; }
}

IOReturn
SweetSynapticsTCM::bringUp(void)
{
	if (!fNub || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}

	IOReturn rc = acquireAndPowerOnGpios();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET TCM: planID=Q5 phase=gpio-power result=%d\n", rc);
		return rc;
	}

	IOQcomGeniI2cSessionInfo sinfo;
	memset(&sinfo, 0, sizeof(sinfo));
	for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
		rc = fNub->openBus(&sinfo);
		if (rc == kIOReturnSuccess) break;
		if ((rc != kIOReturnNotReady && rc != kIOReturnBusy) || panelInterrupted()) break;
		waitMs(10u);
	}
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET TOUCH I2C: planID=Q4G4 phase=transport mode=geni-gpi-dma wrap=%u se=%u result=%d\n",
		    fNub->wrapperId(), fNub->seId(), rc);
		return rc;
	}
	fBusOpen = true;
	SWEET_LOG_INFO("SWEET TOUCH I2C: planID=Q4G4 phase=transport mode=geni-gpi-dma wrap=%u se=%u freq=%u result=0\n",
	    fNub->wrapperId(), fNub->seId(), fNub->clockFrequency());

	int trc = -1;
	for (unsigned attempt = 0u; attempt < 2u && trc != 0; ++attempt) {
		trc = tcmStart();
		if (trc && attempt == 0u) {
			(void)fNub->recoverBus();
			continue;
		}
		break;
	}
	if (trc) {
		tcmFail(trc);
		return kIOReturnIOError;
	}

	SWEET_LOG_INFO("SWEET TOUCH: TouchComm ready (addr=%#x freq=%u), max %ux%u, IRQ-only\n",
	    (unsigned)fSlaveAddr, fNub->clockFrequency(), fTcm.maxX, fTcm.maxY);

	if (!irqArm()) {
		SWEET_LOG_ERROR("SWEET TOUCH IRQ: setup failed; touch disabled\n");
		return kIOReturnIOError;
	}

	panelPublish(0ULL, SWEET_TOUCH_RUNNING);
	__atomic_store_n(&fPanelLive, 1u, __ATOMIC_RELEASE);
	SWEET_LOG_INFO("SWEET TCM: planID=Q5 phase=ready result=0 addr=%#x max=%ux%u irq-via=%s\n",
	    (unsigned)fSlaveAddr, fTcm.maxX, fTcm.maxY,
	    fUsePanelIrq ? "panel-agpio" : "owned-agpio");
	return kIOReturnSuccess;
}

unsigned
SweetSynapticsTCM::stepPanelControl(void)
{
	uint64_t frame = __atomic_load_n(&fPanelFrame, __ATOMIC_ACQUIRE);
	unsigned state = (unsigned)(frame & 15u);
	if (__atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		(void)panelMask();
		releaseAllContacts();
		panelPublish(frame, SWEET_TOUCH_STOPPED);
		return 2u;
	}
	if (state == SWEET_TOUCH_QUIESCED) return 1u;
	bool resume = (state == SWEET_TOUCH_RESUME_REQUESTED);
	if (state != SWEET_TOUCH_PAUSE_REQUESTED && !resume) return 0u;

	uint64_t working = (frame & ~15ULL) |
	    (uint64_t)(resume ? SWEET_TOUCH_RESUMING : SWEET_TOUCH_PAUSING);
	if (!__atomic_compare_exchange_n(&fPanelFrame, &frame, working, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return 0u;
	}
	frame = working;
	fPanelServicing = true;
	fPanelDeadline = nowNs() + 4000000000ULL;
	bool ok = true;

	if (!resume) {
		ok = panelMask();
		releaseAllContacts();
		if (ok && fDeepSleepMode && !panelInterrupted()) {
			int drc = tcmEnterDeepSleep(frame >> 4);
			if (drc == ECANCELED) ok = false;
			else if (drc != 0) {
				SWEET_LOG_WARN(
				    "SWEET TOUCH SLEEP: planID=L2-1 op=enter-deep-sleep token=%llu result=%d code=%#x; keeping IRQ-masked quiesce\n",
				    frame >> 4, drc, fTcm.code);
			}
		}
		if (ok && fBusOpen && fNub) {
			bool clkRest = false, pinRest = false;
			(void)fNub->closeBus(&clkRest, &pinRest);
			fBusOpen = false;
			fBusParks++;
			SWEET_LOG_INFO("SWEET TOUCH I2C: planID=Q4G4 phase=park token=%llu result=0 clk=%u pin=%u parks=%u\n",
			    frame >> 4, clkRest ? 1u : 0u, pinRest ? 1u : 0u, fBusParks);
		}
	} else {
		unsigned oldX = fTcm.maxX;
		unsigned oldY = fTcm.maxY;
		ok = (__atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE) == 5u) &&
		     (irqConfiguration() == fPanelPinCfg);
		if (ok && !fBusOpen && fNub && !panelInterrupted()) {
			IOQcomGeniI2cSessionInfo sinfo;
			IOReturn orc = fNub->openBus(&sinfo);
			if (orc == kIOReturnSuccess) {
				fBusOpen = true;
				fBusUnparks++;
				SWEET_LOG_INFO("SWEET TOUCH I2C: planID=Q4G4 phase=unpark token=%llu result=0 unparks=%u\n",
				    frame >> 4, fBusUnparks);
			} else {
				SWEET_LOG_ERROR("SWEET TOUCH I2C: planID=Q4G4 phase=unpark token=%llu result=%d\n",
				    frame >> 4, tcmIoReturnToErrno(orc));
				ok = false;
			}
		}
		if (ok && __atomic_load_n(&fDeepSleepActive, __ATOMIC_ACQUIRE)) {
			if (tcmExitDeepSleep(frame >> 4) != 0) ok = false;
		}
		if (ok && !panelInterrupted()) {
			int rc = tcmStart();
			ok = (rc == 0) && fTcm.ready && fTcm.maxX == oldX && fTcm.maxY == oldY;
			if (rc) tcmFail(rc);
			else if (!ok) {
				SWEET_LOG_ERROR(
				    "SWEET TOUCH PANEL: resume geometry/ready mismatch old=%ux%u new=%ux%u ready=%u\n",
				    oldX, oldY, fTcm.maxX, fTcm.maxY, fTcm.ready);
			}
		}
		if (ok && !panelInterrupted()) {
			fIrqEmpty = 0u;
			fIrqNoProgress = 0u;
			ok = irqArm();
		}
	}

	bool cancelled = (__atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE) != 0u) ||
	                 __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
	ok = ok && !panelInterrupted();
	fPanelServicing = false;

	if (!ok) {
		bool masked = panelMask();
		releaseAllContacts();
		panelPublish(frame, cancelled ? SWEET_TOUCH_STOPPED : SWEET_TOUCH_FAILED);
		if (cancelled) {
			SWEET_LOG_INFO("SWEET TOUCH PANEL: cancelled; irq-masked=%u, touch stopped\n",
			    masked ? 1u : 0u);
		} else {
			SWEET_LOG_ERROR(
			    "SWEET TOUCH PANEL: %s failed irq-masked=%u; touch withheld, no reset/retry/rail change\n",
			    resume ? "resume" : "quiesce", masked ? 1u : 0u);
		}
		return 2u;
	}

	panelPublish(frame, resume ? SWEET_TOUCH_RUNNING : SWEET_TOUCH_QUIESCED);
	SWEET_LOG_INFO("SWEET TOUCH PANEL: token=%llu %s; deep-sleep=%u\n",
	    frame >> 4,
	    resume ? "app/format verified, IRQ resumed" : "worker/IRQ/HID quiesced",
	    __atomic_load_n(&fDeepSleepActive, __ATOMIC_ACQUIRE));
	return resume ? 0u : 1u;
}

bool
SweetSynapticsTCM::serviceIrqPass(void)
{
	uint32_t observed = __atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE);
	uint32_t irqState = __atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE);
	if (irqState == 3u) return false;

	bool attn = !irqLevel();
	bool pinStatus = irqStatusPending();
	if (attn) fAttnLow++;
	bool didMessage = false;
	bool didReport = false;
	bool pending = attn || pinStatus;
	if (!attn && pinStatus) fIrqLate++;

	if (pending) {
		if (fTcm.version == 2u) fTcm.command = 0x0au;
		int rc = tcmMessage();
		didMessage = (rc == 0);
		if (rc == 0 && fTcm.code == kSweetTcmReportIdentify) {
			irqFail("controller restart");
			return false;
		}
		if (rc == 0 && fTcm.code == kSweetTcmReportTouch) {
			rc = tcmDecode(fTcm.payload, fTcm.length, fNow);
			if (rc == 0) {
				fReports++;
				didReport = true;
				reportContacts();
			} else {
				fTcm.stage = "contacts";
				fTcm.detail = fTcm.length;
			}
		}
		if (rc) {
			if ((fErrors++ % 100u) == 0u) tcmFail(rc);
			if (fErrors == 10u) {
				if (fNub && fBusOpen) (void)fNub->recoverBus();
				irqFail("10 I2C errors");
				return false;
			}
		} else {
			fErrors = 0u;
		}
	}

	if (!irqLevel() && didMessage && !didReport && ++fIrqNoProgress >= 16u) {
		irqFail("ATTN low without touch-report progress");
		return false;
	} else if (didReport || irqLevel()) {
		fIrqNoProgress = 0u;
	}

	if ((++fTicks % 50u) == 0u) {
		SWEET_LOG_DEBUG("SWEET TOUCH: state reports=%u events=%u attn-low=%u i2c-errors=%u\n",
		    fReports, fEvents, fAttnLow, fI2cErrors);
		SWEET_LOG_INFO("SWEET TOUCH IRQ: counters hits=%u empty=%u pin-status=%u attn=%u late=%u\n",
		    __atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE),
		    fIrqEmpty, pinStatus ? 1u : 0u, attn ? 1u : 0u, fIrqLate);
	}

	if (irqState == 2u) {
		if (!didMessage && ++fIrqEmpty >= 16u) {
			irqFail("16 empty IRQ wakeups");
			return false;
		}
		if (didMessage) fIrqEmpty = 0u;
		bool latched = irqStatusPending();
		if (observed <= 16u || (observed & 255u) == 0u) {
			SWEET_LOG_INFO("SWEET TOUCH IRQ: hit irq=%u status=%#x attn=%u reports=%u\n",
			    observed, latched ? 1u : 0u, attn ? 1u : 0u, fReports);
		}
		__atomic_store_n(&fIrqState, 1u, __ATOMIC_RELEASE);
		irqUnmask();
	}

	irqAck();
	return !irqLevel() || irqStatusPending();
}

void
SweetSynapticsTCM::teardownHardware(void)
{
	if (fHardwareTornDown) return;
	fHardwareTornDown = true;

	releaseAllContacts();
	if (fBusOpen && fNub) {
		bool clkRest = false, pinRest = false;
		(void)fNub->closeBus(&clkRest, &pinRest);
		fBusOpen = false;
	}
	irqMask();
	releaseGpios();
	__atomic_store_n(&fPanelLive, 0u, __ATOMIC_RELEASE);
	uint64_t frame = __atomic_load_n(&fPanelFrame, __ATOMIC_ACQUIRE);
	if ((frame & 15u) != SWEET_TOUCH_STOPPED) {
		panelPublish(frame, SWEET_TOUCH_FAILED);
	}
}

void
SweetSynapticsTCM::workerEntry(void *arg, wait_result_t wr)
{
	(void)wr;
	SweetSynapticsTCM *self = (SweetSynapticsTCM *)arg;
	if (self) {
		self->workerLoop();
		self->release();
	}
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
tcmWaitForServiceClass(const char *className, uint64_t timeoutNs)
{
	if (!className) return false;
	OSDictionary *match = IOService::serviceMatching(className);
	if (!match) return false;
	IOService *svc = IOService::waitForMatchingService(match, timeoutNs);
	match->release();
	if (!svc) return false;
	svc->release();
	return true;
}

bool
SweetSynapticsTCM::waitForDependencies(void)
{
	/* Event-driven IOKit matching waits (strictly from worker thread, never
	 * start()) — zero polling loops. When sweettouchpanel != 0, SweetTouchPanel
	 * owns gpio122 and registers only after attachTlmmIrq() + installIrqHooks(),
	 * so wait the full matching timeout to eliminate the gpio122 boot race.
	 * When sweettouchpanel == 0, skip waiting and fall back directly to owned AGPIO. */
	constexpr uint64_t kReqTimeoutNs   = 5000000000ULL;
	constexpr uint64_t kPanelTimeoutNs = 10000000000ULL;
	bool tlmmOk  = tcmWaitForServiceClass("TLMMGPIOController", kReqTimeoutNs);
	bool smmuOk  = tcmWaitForServiceClass("IOQcomSMMU",         kReqTimeoutNs);
	bool clkOk   = tcmWaitForServiceClass("IOQcomQupClock",     kReqTimeoutNs);
	bool gpiOk   = tcmWaitForServiceClass("IOQcomGPIDMA",       kReqTimeoutNs);
	int panelMode = 0;
	(void)PE_parse_boot_argn("sweettouchpanel", &panelMode, sizeof(panelMode));
	if (panelMode != 0) {
		(void)tcmWaitForServiceClass("SweetTouchPanel", kPanelTimeoutNs);
	}
	return tlmmOk && smmuOk && clkOk && gpiOk;
}

void
SweetSynapticsTCM::workerLoop(void)
{
	bool depsOk = waitForDependencies();
	SWEET_LOG_INFO(
	    "SWEET TCM: planID=Q5 phase=deps-ready mode=wait-matching ok=%u panel-irq=%u delay=%u\n",
	    depsOk ? 1u : 0u, SweetTouchPanel::panelIrqViaTlmm() ? 1u : 0u, fStartDelayS);
	SWEET_LOG_INFO(
	    "SWEET TOUCH: worker thread %p; TouchComm driver starting in %u s (flip %#x sleep %u)\n",
	    current_thread(), fStartDelayS, fFlip, fDeepSleepMode ? 1u : 0u);
	if (fStartDelayS > 0u) {
		waitMs(fStartDelayS * 1000u);
	}
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fPanelCancel, __ATOMIC_ACQUIRE)) {
		teardownHardware();
		return;
	}
	SWEET_LOG_INFO("SWEET TOUCH: delay over after %u s; bringing the controller up\n", fStartDelayS);

	if (bringUp() != kIOReturnSuccess) {
		teardownHardware();
		return;
	}

	for (;;) {
		unsigned control = stepPanelControl();
		if (control == 2u) break;
		if (control == 1u) {
			panelWait();
			continue;
		}
		uint32_t observed = __atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE);
		bool more = serviceIrqPass();
		if (__atomic_load_n(&fIrqState, __ATOMIC_ACQUIRE) == 3u) break;
		if (more) continue;
		irqWait(observed);
	}

	teardownHardware();
}

void
SweetSynapticsTCM::copyStats(SweetSynapticsTcmStats *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->slaveAddr       = fSlaveAddr;
	out->resetGpio       = fResetGpio;
	out->pwrAGpio        = fPwrAGpio;
	out->pwrBGpio        = fPwrBGpio;
	out->irqGpio         = fIrqGpio;
	out->startDelayS     = fStartDelayS;
	out->maxContacts     = fMaxContacts;
	out->maxX            = fTcm.maxX;
	out->maxY            = fTcm.maxY;
	out->version         = fTcm.version;
	out->ready           = fTcm.ready != 0u;
	out->busOpen         = fBusOpen;
	out->deepSleepActive = __atomic_load_n(&fDeepSleepActive, __ATOMIC_ACQUIRE) != 0u;
	out->deepSleepEnters = fDeepSleepEnters;
	out->deepSleepExits  = fDeepSleepExits;
	out->busParks        = fBusParks;
	out->busUnparks      = fBusUnparks;
	out->irqHits         = __atomic_load_n(&fIrqHits, __ATOMIC_ACQUIRE);
	out->irqEmpty        = fIrqEmpty;
	out->irqLate         = fIrqLate;
	out->reports         = fReports;
	out->events          = fEvents;
	out->i2cErrors       = fI2cErrors;
}

/* ---- Power Plane ---- */

bool
SweetSynapticsTCM::probePowerParent(char *nameBuf, unsigned nameSize) const
{
	if (nameBuf && nameSize) nameBuf[0] = '\0';
	IORegistryEntry *parent = getParentEntry(gIOPowerPlane);
	if (!parent) return false;
	const char *pname = parent->getName();
	if (nameBuf && nameSize) {
		strlcpy(nameBuf, pname ? pname : "unknown", nameSize);
	}
	if (pname && strcmp(pname, "IOPMrootDomain") == 0) return true;
	IORegistryEntry *grand = parent->getParentEntry(gIOPowerPlane);
	if (grand) {
		const char *gname = grand->getName();
		if (gname && strcmp(gname, "IOPMrootDomain") == 0) return true;
	}
	return false;
}

void
SweetSynapticsTCM::fillPowerPlaneState(SweetTcmPowerPlaneState *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = (uint32_t)kSweetTcmPowerStateCount;
	out->currentState       = fPmCurrentState;
	out->onCallbacks        = fPmOnCallbacks;
	out->refusedTransitions = fPmRefusedTransitions;
	out->lastRefusal        = fPmLastRefusal;
	out->pmInitialized      = fPmInitialized;
	out->joinedTree         = fPmJoined;
	out->registeredDriver   = fPmRegistered;
	out->offSupported       = false;
	out->registryConnected  = fPmRegistered && probePowerParent(out->parentName, sizeof(out->parentName));
	if (!out->parentName[0]) strlcpy(out->parentName, "none", sizeof(out->parentName));
}

bool
SweetSynapticsTCM::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) return false;

	IOLockLock(fPmLock);
	fPmProvider = provider;
	if (fPmStopping) { IOLockUnlock(fPmLock); return false; }
	if (fPmAttachState == kSweetTcmPmAttached && fPmRegistered) { IOLockUnlock(fPmLock); return true; }
	fPmAttachState = kSweetTcmPmDeferred;
	IOLockUnlock(fPmLock);

	IOService *pmParent = NULL;
	if (provider && provider->inPlane(gIOPowerPlane)) {
		pmParent = provider;
	} else {
		pmParent = getPMRootDomain();
	}
	if (!pmParent) return false;

	PMinit();
	IOLockLock(fPmLock);
	fPmInitialized = true;
	IOLockUnlock(fPmLock);

	pmParent->joinPMtree(this);
	IOLockLock(fPmLock);
	fPmJoined = true;
	IOLockUnlock(fPmLock);

	IOReturn r = registerPowerDriver(this, kSweetTcmPowerStates, kSweetTcmPowerStateCount);
	if (r != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kSweetTcmPmFailed;
		fPmLastRefusal = r;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockLock(fPmLock);
	fPmRegistered = true;
	fPmAttachState = kSweetTcmPmAttached;
	fPmCurrentState = (uint32_t)kSweetTcmPowerStateOn;
	IOLockUnlock(fPmLock);
	return true;
}

bool
SweetSynapticsTCM::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = !fPmStopping && fPmAttachState == kSweetTcmPmDeferred && !fPmRegistered;
	IOService *prov = fPmProvider;
	IOLockUnlock(fPmLock);
	return need ? attachPowerPlane(prov) : false;
}

void
SweetSynapticsTCM::detachPowerPlane(void)
{
	bool needStop = false;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmStopping = true;
		needStop = fPmInitialized || fPmJoined || fPmRegistered;
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kSweetTcmPmStopped;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
}

IOReturn
SweetSynapticsTCM::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || !fPmRegistered) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnNotReady;
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kSweetTcmPowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kSweetTcmPowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kSweetTcmPowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
SweetSynapticsTCM::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kSweetTcmPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kSweetTcmPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
SweetSynapticsTCM::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kSweetTcmPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kSweetTcmPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
SweetSynapticsTCM::copyPowerPlaneState(SweetTcmPowerPlaneState *out)
{
	if (!out) return kIOReturnBadArgument;
	(void)retryPowerPlaneAttach();
	if (!fPmLock) {
		fillPowerPlaneState(out);
		return kIOReturnSuccess;
	}
	IOLockLock(fPmLock);
	fillPowerPlaneState(out);
	IOLockUnlock(fPmLock);
	return kIOReturnSuccess;
}

IOReturn
SweetSynapticsTCM::requestPowerPlaneTransition(unsigned long targetState, SweetTcmPowerPlaneState *out)
{
	(void)retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return rc;
}

void
SweetSynapticsTCM::shutdown(void)
{
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	__atomic_store_n(&fPanelCancel, 1u, __ATOMIC_RELEASE);
	thread_wakeup(&fIrqChan);
	thread_wakeup(&fWaitChan);

	if (fBackendBound) {
		SweetTouchPanel::unbindNativeBackend(this);
		fBackendBound = false;
	}
	if (fActiveClaimed) {
		SweetSynapticsTCM *expectedInst = this;
		(void)__atomic_compare_exchange_n(&gSynapticsTcmInstance, &expectedInst,
		    (SweetSynapticsTCM *)NULL, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		__atomic_store_n(&gSynapticsTcmActive, false, __ATOMIC_RELEASE);
		fActiveClaimed = false;
	}
	if (fLock) {
		IOLockLock(fLock);
		fReady = false;
		IOLockUnlock(fLock);
	}
#if defined(SWEET_TCM_HOST_TEST)
	teardownHardware();
#endif
	detachPowerPlane();
}

void
SweetSynapticsTCM::releaseResources(void)
{
	if (fLock) { IOLockFree(fLock); fLock = NULL; }
	if (fPmLock) { IOLockFree(fPmLock); fPmLock = NULL; }
}

bool
SweetSynapticsTCM::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
SweetSynapticsTCM::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
SweetSynapticsTCM::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#else /* !ARM64_BOARD_CONFIG_MH2LM */
#include "SweetSynapticsTCM.h"
extern "C" bool
sweet_synaptics_tcm_is_active(void)
{
	return false;
}
extern "C" void
sweet_synaptics_tcm_kick_startup(void)
{
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
