/*
 * Qualcomm SM8150 AOP QMP (Qualcomm Messaging Protocol) Mailbox IOService (H2b).
 */
#include "IOQcomQMP.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static bool
qmpReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
qmpReadReg0(IOService *provider, uint64_t *paOut, uint64_t *sizeOut)
{
	if (!provider || !paOut || !sizeOut) return false;
	IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0);
	if (!mem) return false;
	*paOut   = (uint64_t)mem->getPhysicalAddress();
	*sizeOut = (uint64_t)mem->getLength();
	return (*paOut != 0ULL && *sizeOut != 0ULL);
}

static IOSimpleLock *
qmpGlobalLock(void)
{
	static IOSimpleLock *gLock = NULL;
	IOSimpleLock *cur = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
	if (cur) return cur;
	IOSimpleLock *fresh = IOSimpleLockAlloc();
	if (!fresh) return NULL;
	IOSimpleLock *expected = NULL;
	if (__atomic_compare_exchange_n(&gLock, &expected, fresh, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return fresh;
	}
	IOSimpleLockFree(fresh);
	return expected;
}

static IOQcomQMP *gQmpController = NULL;

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomQMP, IOService);

IOQcomQMP *
IOQcomQMP::copyController(void)
{
	IOSimpleLock *glock = qmpGlobalLock();
	if (!glock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	IOQcomQMP *ctrl = gQmpController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	return ctrl;
}

uint32_t
IOQcomQMP::read32(uint32_t off) const
{
	uint32_t v = *(const volatile uint32_t *)(fBase + off);
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	return v;
}

void
IOQcomQMP::write32(uint32_t off, uint32_t val) const
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
	*(volatile uint32_t *)(fBase + off) = val;
#if defined(__aarch64__)
	__asm__ volatile("dsb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

IOReturn
IOQcomQMP::ringRemote(void)
{
	IOQcomAPCS *apcs = NULL;
	if (fApcs) {
		apcs = fApcs;
		apcs->retain();
	} else {
		apcs = IOQcomAPCS::copyController();
	}
	if (!apcs) return kIOReturnNotReady;
	IOReturn rc = apcs->ringBit(fDoorbellBit);
	apcs->release();
	if (rc == kIOReturnSuccess) {
		__atomic_add_fetch(&fTxRings, 1ULL, __ATOMIC_RELAXED);
	}
	return rc;
}

void
IOQcomQMP::interruptHandler(OSObject *target, void *refCon, IOService *nub, int source)
{
	(void)refCon; (void)nub; (void)source;
	IOQcomQMP *self = (IOQcomQMP *)target;
	if (self) self->handlePrimaryInterrupt();
}

void
IOQcomQMP::handlePrimaryInterrupt(void)
{
	__atomic_add_fetch(&fRxIrqs, 1ULL, __ATOMIC_RELAXED);
	if (!fIrqLock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fIrqLock);
	fIrqEpoch++;
	thread_wakeup((event_t)&fIrqWaitChan);
	IOSimpleLockUnlockEnableInterrupt(fIrqLock, saved);
}

bool
IOQcomQMP::waitForWordEq(uint32_t off, uint32_t expected, uint32_t timeoutMs)
{
	if (!fBase || !fIrqLock) return false;

	uint64_t timeoutAbs = 0ULL;
	uint64_t pollStepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &pollStepAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fIrqLock);
	uint64_t seenEpoch = fIrqEpoch;
	IOSimpleLockUnlockEnableInterrupt(fIrqLock, saved);

	for (;;) {
		if (read32(off) == expected) {
			return true;
		}
		if (fStopping) return false;
		uint64_t now = mach_absolute_time();
		if (now >= deadline) {
			return (read32(off) == expected);
		}
		if (__atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE)) {
			saved = IOSimpleLockLockDisableInterrupt(fIrqLock);
			if (fIrqEpoch != seenEpoch) {
				seenEpoch = fIrqEpoch;
				IOSimpleLockUnlockEnableInterrupt(fIrqLock, saved);
				__atomic_add_fetch(&fIrqWakeups, 1ULL, __ATOMIC_RELAXED);
				continue;
			}
			uint64_t rem = deadline - now;
			uint64_t wake = now + ((pollStepAbs < rem) ? pollStepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&fIrqWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(fIrqLock, saved);
			if (wr == THREAD_WAITING) {
				wait_result_t br = thread_block(THREAD_CONTINUE_NULL);
				if (br == THREAD_AWAKENED) {
					__atomic_add_fetch(&fIrqWakeups, 1ULL, __ATOMIC_RELAXED);
				} else {
					__atomic_add_fetch(&fPollRechecks, 1ULL, __ATOMIC_RELAXED);
				}
			}
		} else {
			__atomic_add_fetch(&fPollRechecks, 1ULL, __ATOMIC_RELAXED);
			IOSleep(1);
		}
	}
}

bool
IOQcomQMP::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fIrqLock = NULL;
	fProvider = NULL;
	fMap = NULL;
	fApcs = NULL;
	fApcsNotifier = NULL;
	fHandshakeCall = NULL;
	fBasePa = 0ULL;
	fRegSize = 0ULL;
	fBase = 0;
	fDoorbellBit = kIOQcomQmpDefaultDoorbellBit;
	fMode = 2u;
	fMagic = 0u;
	fVersion = 0u;
	fFeatures = 0u;
	fUcoreOff = 0u;
	fUcoreSize = 0u;
	fMcoreOff = 0u;
	fMcoreSize = 0u;
	fState = kIOQcomQmpLinkDisconnected;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fIrqRegistered = false;
	fIrqEnabled = false;
	fAlreadyOpen = false;
	fIrqWaitChan = 0u;
	fIrqEpoch = 0ULL;
	fTxRings = 0ULL;
	fRxIrqs = 0ULL;
	fIrqWakeups = 0ULL;
	fPollRechecks = 0ULL;
	fTxMsgs = 0ULL;
	fTxTimeouts = 0ULL;
	fTxBusyErrors = 0ULL;
	return true;
}

bool
IOQcomQMP::validateHeaderLocked(void)
{
	fMagic     = read32(kIOQcomQmpRegMagic);
	fVersion   = read32(kIOQcomQmpRegVersion);
	fFeatures  = read32(kIOQcomQmpRegFeatures);
	fUcoreSize = read32(kIOQcomQmpRegUcoreMboxSize);
	fUcoreOff  = read32(kIOQcomQmpRegUcoreMboxOff);
	fMcoreSize = read32(kIOQcomQmpRegMcoreMboxSize);
	fMcoreOff  = read32(kIOQcomQmpRegMcoreMboxOff);

	if (fMagic != kIOQcomQmpMagic || fVersion != kIOQcomQmpVersion1) {
		return false;
	}
	if (fMcoreSize < kIOQcomQmpMinMboxSize ||
	    fMcoreOff < kIOQcomQmpHeaderSize ||
	    (fMcoreOff & 3u) != 0u ||
	    (fMcoreSize & 3u) != 0u ||
	    (uint64_t)fMcoreOff > fRegSize ||
	    (uint64_t)fMcoreSize > fRegSize - (uint64_t)fMcoreOff) {
		return false;
	}
	if (fUcoreSize != 0u) {
		if (fUcoreOff < kIOQcomQmpHeaderSize ||
		    (fUcoreOff & 3u) != 0u ||
		    (uint64_t)fUcoreOff > fRegSize ||
		    (uint64_t)fUcoreSize > fRegSize - (uint64_t)fUcoreOff) {
			return false;
		}
	}
	return true;
}

void
IOQcomQMP::setupInterrupts(bool wantIrq)
{
	if (!wantIrq || !fProvider || !fProvider->propertyExists("IOInterruptSpecifiers")) {
		return;
	}
	IOReturn rc = fProvider->registerInterrupt(0, this,
	    (IOInterruptAction)&IOQcomQMP::interruptHandler, NULL);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET QMP: planID=H2 phase=irq result=%d intid=%u detail=register-failed\n",
		    rc, kIOQcomQmpIntId);
		return;
	}
	fIrqRegistered = true;

	rc = fProvider->enableInterrupt(0);
	if (rc != kIOReturnSuccess) {
		(void)fProvider->unregisterInterrupt(0);
		fIrqRegistered = false;
		SWEET_LOG_WARN("SWEET QMP: planID=H2 phase=irq result=%d intid=%u detail=enable-failed\n",
		    rc, kIOQcomQmpIntId);
		return;
	}
	__atomic_store_n(&fIrqEnabled, true, __ATOMIC_RELEASE);
}

void
IOQcomQMP::teardownInterrupts(void)
{
	__atomic_store_n(&fIrqEnabled, false, __ATOMIC_RELEASE);
	if (fIrqRegistered && fProvider) {
		(void)fProvider->disableInterrupt(0);
		(void)fProvider->unregisterInterrupt(0);
		fIrqRegistered = false;
	}
}

void
IOQcomQMP::handshakeTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomQMP *self = (IOQcomQMP *)p0;
	if (self && !__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) {
		(void)self->openChannel(kIOQcomQmpDefaultTimeoutMs);
	}
}

bool
IOQcomQMP::apcsMatchedHandler(void *target, void *refCon,
    IOService *newService, IONotifier *notifier)
{
	(void)refCon; (void)notifier;
	IOQcomQMP *self = (IOQcomQMP *)target;
	IOQcomAPCS *apcs = OSDynamicCast(IOQcomAPCS, newService);
	if (!self || !apcs) return true;
	self->attachApcsAndScheduleHandshake(apcs);
	return false; /* one-shot match */
}

void
IOQcomQMP::attachApcsAndScheduleHandshake(IOQcomAPCS *apcs)
{
	if (!apcs || !fLock) return;
	bool shouldSchedule = false;
	IOLockLock(fLock);
	if (!fStopping && !fApcs) {
		apcs->retain();
		fApcs = apcs;
		shouldSchedule = (fMode >= 2u && fState != kIOQcomQmpChannelConnected && fHandshakeCall != NULL);
	}
	IOLockUnlock(fLock);

	if (shouldSchedule) {
		/* Defer blocking LIAM v1 handshake off shared IOKit matching thread. */
		thread_call_enter(fHandshakeCall);
	}
}

bool
IOQcomQMP::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!qmpReadU32Prop(provider, "sweet,qmp-abi", &abi) || abi != kIOQcomQmpAbiVersion) {
		SWEET_LOG_ERROR("SWEET QMP: planID=H2 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* sweetqmp=0 disable, 1 read-only probe (0 writes), 2 full LIAM v1 handshake (default). */
	uint32_t mode = 2u;
	(void)PE_parse_boot_argn("sweetqmp", &mode, sizeof(mode));
	fMode = mode;
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET QMP: planID=H2 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t basePa = 0ULL, regSize = 0ULL;
	if (!qmpReadReg0(provider, &basePa, &regSize) || regSize < 0x100u) {
		SWEET_LOG_ERROR("SWEET QMP: planID=H2 phase=start result=%d detail=invalid-reg\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t dbBit = kIOQcomQmpDefaultDoorbellBit;
	(void)qmpReadU32Prop(provider, "sweet,qmp-doorbell-bit", &dbBit);
	if (dbBit >= kIOQcomApcsMaxBits) {
		SWEET_LOG_ERROR("SWEET QMP: planID=H2 phase=start result=%d detail=invalid-db-bit bit=%u\n",
		    kIOReturnBadArgument, dbBit);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOLockAlloc();
	fIrqLock = IOSimpleLockAlloc();
	fHandshakeCall = thread_call_allocate(&IOQcomQMP::handshakeTrampoline,
	    (thread_call_param_t)this);
	if (!fLock || !fIrqLock || !fHandshakeCall) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = qmpGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gQmpController != NULL);
	if (!taken) gQmpController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET QMP: planID=H2 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOMemoryMap *map = provider->mapDeviceMemoryWithIndex(0);
	if (!map || !map->getVirtualAddress()) {
		if (map) map->release();
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gQmpController == this) gQmpController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		SWEET_LOG_ERROR("SWEET QMP: planID=H2 phase=start result=%d detail=map-failed pa=%#llx\n",
		    kIOReturnNoMemory, (unsigned long long)basePa);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	provider->retain();
	fProvider    = provider;
	fMap         = map;
	fBasePa      = basePa;
	fRegSize     = regSize;
	fBase        = (vm_offset_t)map->getVirtualAddress();
	fDoorbellBit = dbBit;

	IOLockLock(fLock);
	bool hdrOk = validateHeaderLocked();
	uint32_t uLink    = hdrOk ? read32(kIOQcomQmpRegUcoreLink) : 0u;
	uint32_t uLinkAck = hdrOk ? read32(kIOQcomQmpRegUcoreLinkAck) : 0u;
	uint32_t uCh      = hdrOk ? read32(kIOQcomQmpRegUcoreCh) : 0u;
	uint32_t mLink    = hdrOk ? read32(kIOQcomQmpRegMcoreLink) : 0u;
	uint32_t mLinkAck = hdrOk ? read32(kIOQcomQmpRegMcoreLinkAck) : 0u;
	uint32_t mCh      = hdrOk ? read32(kIOQcomQmpRegMcoreCh) : 0u;
	uint32_t mChAck   = hdrOk ? read32(kIOQcomQmpRegMcoreChAck) : 0u;
	if (!hdrOk) {
		IOLockUnlock(fLock);
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gQmpController == this) gQmpController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		SWEET_LOG_ERROR(
		    "SWEET QMP: planID=H2 phase=start result=%d base=%#llx magic=%#x ver=%u mbox=%#x/%u detail=bad-header\n",
		    kIOReturnUnsupported, (unsigned long long)fBasePa,
		    fMagic, fVersion, fMcoreOff, fMcoreSize);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fReady = true;
	IOLockUnlock(fLock);

	uint32_t irqArg = 1u;
	(void)PE_parse_boot_argn("sweetqmpirq", &irqArg, sizeof(irqArg));
	setupInterrupts(irqArg != 0u);

	SWEET_LOG_INFO(
	    "SWEET QMP: planID=H2 phase=probe result=0 base=%#llx magic=%#x ver=%u feat=%#x ubox=%#x/%u mbox=%#x/%u u=(%#x,%#x,%#x) m=(%#x,%#x,%#x,%#x) irq=%u\n",
	    (unsigned long long)fBasePa, fMagic, fVersion, fFeatures,
	    fUcoreOff, fUcoreSize, fMcoreOff, fMcoreSize,
	    uLink, uLinkAck, uCh, mLink, mLinkAck, mCh, mChAck,
	    __atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE) ? 1u : 0u);

	if (fMode >= 2u) {
		IOQcomAPCS *apcs = IOQcomAPCS::copyController();
		if (apcs) {
			attachApcsAndScheduleHandshake(apcs);
			apcs->release();
		} else {
			OSDictionary *matching = IOService::serviceMatching("IOQcomAPCS");
			if (matching) {
				fApcsNotifier = IOService::addMatchingNotification(
				    gIOFirstPublishNotification, matching,
				    &IOQcomQMP::apcsMatchedHandler, this, NULL);
				matching->release();
			}
		}
	}

	setProperty("SweetQmpABI", (unsigned long long)kIOQcomQmpAbiVersion, 32);
	setProperty("SweetQmpVersion", (unsigned long long)fVersion, 32);
	registerService();
	return true;
}

IOReturn
IOQcomQMP::openChannel(uint32_t timeoutMs)
{
	if (!fLock) return kIOReturnNotReady;
	if (timeoutMs == 0u) timeoutMs = kIOQcomQmpDefaultTimeoutMs;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fState == kIOQcomQmpChannelConnected) {
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	/* Detect channel already opened by bootloader or previous handshake (0 writes). */
	if (read32(kIOQcomQmpRegMcoreLink) == kIOQcomQmpStateUp &&
	    read32(kIOQcomQmpRegMcoreLinkAck) == kIOQcomQmpStateUp &&
	    read32(kIOQcomQmpRegMcoreCh) == kIOQcomQmpStateUp &&
	    read32(kIOQcomQmpRegMcoreChAck) == kIOQcomQmpStateUp &&
	    read32(kIOQcomQmpRegUcoreCh) == kIOQcomQmpStateUp &&
	    read32(kIOQcomQmpRegUcoreChAck) == kIOQcomQmpStateUp) {
		fState = kIOQcomQmpChannelConnected;
		fAlreadyOpen = true;
		IOLockUnlock(fLock);
		SWEET_LOG_INFO(
		    "SWEET QMP: planID=H2 phase=handshake result=0 state=open already=1 intid=%u irq-en=%u tx-rings=0 rx-irqs=%llu\n",
		    kIOQcomQmpIntId, __atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE) ? 1u : 0u,
		    (unsigned long long)__atomic_load_n(&fRxIrqs, __ATOMIC_RELAXED));
		return kIOReturnSuccess;
	}

	/* Verify AOP (ucore) has brought its link side up. */
	uint32_t uLink = read32(kIOQcomQmpRegUcoreLink);
	if (uLink != kIOQcomQmpStateUp) {
		IOLockUnlock(fLock);
		SWEET_LOG_WARN(
		    "SWEET QMP: planID=H2 phase=handshake result=%d detail=ucore-link-down ulink=%#x\n",
		    kIOReturnNotReady, uLink);
		return kIOReturnNotReady;
	}

	/* Step 1: Link negotiation (ack ucore link, raise mcore link, ring AOP). */
	if (read32(kIOQcomQmpRegMcoreLink) != kIOQcomQmpStateUp ||
	    read32(kIOQcomQmpRegMcoreLinkAck) != kIOQcomQmpStateUp) {
		write32(kIOQcomQmpRegUcoreLinkAck, uLink);
		write32(kIOQcomQmpRegMcoreLinkAck, kIOQcomQmpStateDown);
		write32(kIOQcomQmpRegMcoreCh, kIOQcomQmpStateDown);
		write32(kIOQcomQmpRegMcoreChAck, kIOQcomQmpStateDown);
		write32(kIOQcomQmpRegMcoreLink, kIOQcomQmpStateUp);
		(void)read32(kIOQcomQmpRegMcoreLink);
		fState = kIOQcomQmpLinkNegotiation;

		IOReturn ringRc = ringRemote();
		if (ringRc != kIOReturnSuccess) {
			write32(kIOQcomQmpRegMcoreLink, kIOQcomQmpStateDown);
			fState = kIOQcomQmpLinkDisconnected;
			IOLockUnlock(fLock);
			SWEET_LOG_ERROR("SWEET QMP: planID=H2 phase=handshake result=%d detail=apcs-ring-failed\n",
			    ringRc);
			return ringRc;
		}
		if (!waitForWordEq(kIOQcomQmpRegMcoreLinkAck, kIOQcomQmpStateUp, timeoutMs)) {
			write32(kIOQcomQmpRegMcoreLink, kIOQcomQmpStateDown);
			(void)ringRemote();
			fState = kIOQcomQmpLinkDisconnected;
			IOLockUnlock(fLock);
			SWEET_LOG_ERROR(
			    "SWEET QMP: planID=H2 phase=handshake result=%d detail=link-ack-timeout tx-rings=%llu rx-irqs=%llu\n",
			    kIOReturnTimeout,
			    (unsigned long long)__atomic_load_n(&fTxRings, __ATOMIC_RELAXED),
			    (unsigned long long)__atomic_load_n(&fRxIrqs, __ATOMIC_RELAXED));
			return kIOReturnTimeout;
		}
	}
	fState = kIOQcomQmpLinkConnected;

	/* Step 2: Channel open (raise mcore ch, wait ucore ch UP, ack ucore ch, wait mcore ch ack). */
	write32(kIOQcomQmpRegMcoreCh, kIOQcomQmpStateUp);
	(void)read32(kIOQcomQmpRegMcoreCh);
	fState = kIOQcomQmpLocalConnecting;

	IOReturn ringRc = ringRemote();
	if (ringRc != kIOReturnSuccess) {
		write32(kIOQcomQmpRegMcoreCh, kIOQcomQmpStateDown);
		write32(kIOQcomQmpRegMcoreLink, kIOQcomQmpStateDown);
		fState = kIOQcomQmpLinkDisconnected;
		IOLockUnlock(fLock);
		return ringRc;
	}

	if (!waitForWordEq(kIOQcomQmpRegUcoreCh, kIOQcomQmpStateUp, timeoutMs)) {
		write32(kIOQcomQmpRegMcoreCh, kIOQcomQmpStateDown);
		write32(kIOQcomQmpRegMcoreLink, kIOQcomQmpStateDown);
		(void)ringRemote();
		fState = kIOQcomQmpLinkDisconnected;
		IOLockUnlock(fLock);
		SWEET_LOG_ERROR(
		    "SWEET QMP: planID=H2 phase=handshake result=%d detail=ucore-ch-timeout tx-rings=%llu rx-irqs=%llu\n",
		    kIOReturnTimeout,
		    (unsigned long long)__atomic_load_n(&fTxRings, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&fRxIrqs, __ATOMIC_RELAXED));
		return kIOReturnTimeout;
	}

	write32(kIOQcomQmpRegUcoreChAck, kIOQcomQmpStateUp);
	(void)read32(kIOQcomQmpRegUcoreChAck);
	(void)ringRemote();

	if (!waitForWordEq(kIOQcomQmpRegMcoreChAck, kIOQcomQmpStateUp, timeoutMs)) {
		write32(kIOQcomQmpRegMcoreCh, kIOQcomQmpStateDown);
		write32(kIOQcomQmpRegMcoreLink, kIOQcomQmpStateDown);
		(void)ringRemote();
		fState = kIOQcomQmpLinkDisconnected;
		IOLockUnlock(fLock);
		SWEET_LOG_ERROR(
		    "SWEET QMP: planID=H2 phase=handshake result=%d detail=mcore-ch-ack-timeout tx-rings=%llu rx-irqs=%llu\n",
		    kIOReturnTimeout,
		    (unsigned long long)__atomic_load_n(&fTxRings, __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&fRxIrqs, __ATOMIC_RELAXED));
		return kIOReturnTimeout;
	}

	fState = kIOQcomQmpChannelConnected;
	uint64_t rings  = __atomic_load_n(&fTxRings, __ATOMIC_RELAXED);
	uint64_t irqs   = __atomic_load_n(&fRxIrqs, __ATOMIC_RELAXED);
	uint64_t wakes  = __atomic_load_n(&fIrqWakeups, __ATOMIC_RELAXED);
	uint64_t polls  = __atomic_load_n(&fPollRechecks, __ATOMIC_RELAXED);
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET QMP: planID=H2 phase=handshake result=0 state=open already=0 intid=%u irq-en=%u tx-rings=%llu rx-irqs=%llu wakes=%llu polls=%llu\n",
	    kIOQcomQmpIntId, __atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE) ? 1u : 0u,
	    (unsigned long long)rings, (unsigned long long)irqs,
	    (unsigned long long)wakes, (unsigned long long)polls);
	return kIOReturnSuccess;
}

IOReturn
IOQcomQMP::sendPacket(const void *data, uint32_t len, uint32_t timeoutMs)
{
	if (!data || len == 0u || (len & 3u) != 0u) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	if (timeoutMs == 0u) timeoutMs = kIOQcomQmpDefaultTimeoutMs;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase || fState != kIOQcomQmpChannelConnected) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (len > kIOQcomQmpMaxPayloadBytes ||
	    (uint64_t)len + sizeof(uint32_t) > (uint64_t)fMcoreSize) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	/* AOP clears the leading length word back to 0 when it finishes consuming. */
	if (read32(fMcoreOff) != 0u) {
		fTxBusyErrors++;
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}

	const uint8_t *src = (const uint8_t *)data;
	uint32_t words = len / sizeof(uint32_t);
	for (uint32_t i = 0u; i < words; ++i) {
		uint32_t w = 0u;
		memcpy(&w, src + i * sizeof(uint32_t), sizeof(uint32_t));
		write32(fMcoreOff + 4u + i * 4u, w);
	}
	write32(fMcoreOff, len);
	/* Read back length word to ensure posted write is visible in MSGRAM. */
	(void)read32(fMcoreOff);

	IOReturn ringRc = ringRemote();
	if (ringRc != kIOReturnSuccess) {
		write32(fMcoreOff, 0u);
		IOLockUnlock(fLock);
		return ringRc;
	}

	if (!waitForWordEq(fMcoreOff, 0u, timeoutMs)) {
		write32(fMcoreOff, 0u);
		fTxTimeouts++;
		IOLockUnlock(fLock);
		return kIOReturnTimeout;
	}

	fTxMsgs++;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomQMP::sendText(const char *text, uint32_t timeoutMs)
{
	if (!text) return kIOReturnBadArgument;
	size_t rawLen = strlen(text);
	if (rawLen == 0u || rawLen >= kIOQcomQmpMaxPayloadBytes) {
		return kIOReturnBadArgument;
	}
	/* Zero-padded 4-byte-aligned payload including terminating NUL. */
	uint32_t alignedLen = (uint32_t)((rawLen + 4u) & ~3u);
	if (alignedLen > kIOQcomQmpMaxPayloadBytes) {
		return kIOReturnBadArgument;
	}
	uint8_t buf[kIOQcomQmpMaxPayloadBytes];
	memset(buf, 0, sizeof(buf));
	memcpy(buf, text, rawLen);
	return sendPacket(buf, alignedLen, timeoutMs);
}

IOReturn
IOQcomQMP::copySnapshot(IOQcomQmpSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	out->ready        = fReady && !fStopping;
	out->irqEnabled   = __atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE);
	out->alreadyOpen  = fAlreadyOpen;
	out->state        = fState;
	out->basePa       = fBasePa;
	out->regSize      = fRegSize;
	out->magic        = fMagic;
	out->version      = fVersion;
	out->features     = fFeatures;
	out->ucoreOff     = fUcoreOff;
	out->ucoreSize    = fUcoreSize;
	out->mcoreOff     = fMcoreOff;
	out->mcoreSize    = fMcoreSize;
	out->doorbellBit  = fDoorbellBit;
	out->txRings      = __atomic_load_n(&fTxRings, __ATOMIC_RELAXED);
	out->rxIrqs       = __atomic_load_n(&fRxIrqs, __ATOMIC_RELAXED);
	out->irqWakeups   = __atomic_load_n(&fIrqWakeups, __ATOMIC_RELAXED);
	out->pollRechecks = __atomic_load_n(&fPollRechecks, __ATOMIC_RELAXED);
	out->txMsgs       = fTxMsgs;
	out->txTimeouts   = fTxTimeouts;
	out->txBusyErrors = fTxBusyErrors;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomQMP::shutdown(void)
{
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady = false;
		IOLockUnlock(fLock);
	}
	if (fIrqLock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fIrqLock);
		fIrqEpoch++;
		thread_wakeup((event_t)&fIrqWaitChan);
		IOSimpleLockUnlockEnableInterrupt(fIrqLock, saved);
	}
	teardownInterrupts();
	if (fApcsNotifier) {
		fApcsNotifier->remove();
		fApcsNotifier = NULL;
	}
	if (fHandshakeCall) {
		thread_call_cancel_wait(fHandshakeCall);
	}
	IOSimpleLock *glock = qmpGlobalLock();
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gQmpController == this) gQmpController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
}

void
IOQcomQMP::releaseResources(void)
{
	teardownInterrupts();
	if (fApcsNotifier) {
		fApcsNotifier->remove();
		fApcsNotifier = NULL;
	}
	if (fHandshakeCall) {
		thread_call_cancel_wait(fHandshakeCall);
		thread_call_free(fHandshakeCall);
		fHandshakeCall = NULL;
	}
	if (fApcs) {
		fApcs->release();
		fApcs = NULL;
	}
	if (fMap) {
		fMap->release();
		fMap = NULL;
	}
	fBase = 0;
	if (fProvider) {
		fProvider->release();
		fProvider = NULL;
	}
	if (fIrqLock) {
		IOSimpleLockFree(fIrqLock);
		fIrqLock = NULL;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
}

bool
IOQcomQMP::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomQMP::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomQMP::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
