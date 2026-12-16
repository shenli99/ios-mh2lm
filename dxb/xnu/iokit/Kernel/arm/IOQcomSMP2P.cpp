/*
 * Qualcomm SM8150 SMP2P (Shared Memory Point-to-Point) IOService (H3).
 */
#include "IOQcomSMP2P.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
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

static const IOQcomSmp2pEdgeConfig kEdgeConfigs[kIOQcomSmp2pEdgeCount] = {
	/* name,   remotePid,               inItem, outItem, apcsBit,                   intid */
	{ "mpss",  kIOQcomSmemHostMpss,     435u,   428u,    kIOQcomApcsBitMpssSmp2p,   483u },
	{ "adsp",  kIOQcomSmemHostAdsp,     443u,   429u,    kIOQcomApcsBitAdspSmp2p,   190u },
	{ "slpi",  kIOQcomSmemHostSlpi,     481u,   430u,    kIOQcomApcsBitSlpiSmp2p,   204u },
	{ "cdsp",  kIOQcomSmemHostCdsp,      94u,   432u,    kIOQcomApcsBitCdspSmp2p,   608u },
};

static inline void
smp2pWriteBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void
smp2pReadBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

static bool
smp2pReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}


static bool
entryNameEquals(const char wireName[kIOQcomSmp2pMaxEntryName], const char *target)
{
	if (!target) return false;
	char buf[kIOQcomSmp2pMaxEntryName + 1];
	memcpy(buf, wireName, kIOQcomSmp2pMaxEntryName);
	buf[kIOQcomSmp2pMaxEntryName] = '\0';
	return (strcmp(buf, target) == 0);
}

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomSMP2P, IOService);
IOQcomSingletonSlot<IOQcomSMP2P> IOQcomSMP2P::sSlot = { NULL, NULL };

IOQcomSMP2P *
IOQcomSMP2P::copyController(void)
{
	return sSlot.copy();
}

IONotifier *
IOQcomSMP2P::watchController(IOQcomSmp2pReadyCallback cb, void *ctx)
{
	return ioQcomWatchService<IOQcomSMP2P>("IOQcomSMP2P", cb, ctx);
}

IOQcomSMP2P *
IOQcomSMP2P::waitForController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomSMP2P>("IOQcomSMP2P", sSlot, timeoutNs);
}

const IOQcomSmp2pEdgeConfig *
IOQcomSMP2P::edgeConfig(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return NULL;
	return &kEdgeConfigs[edgeIdx];
}

bool
IOQcomSMP2P::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fStateLock = NULL;
	fProvider = NULL;
	fSmem = NULL;
	fApcs = NULL;
	fSmemNotifier = NULL;
	fApcsNotifier = NULL;
	fInitCall = NULL;
	fMode = 2u;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fInitScheduled = false;
	fInitLogged = false;
	memset(fEdges, 0, sizeof(fEdges));
	return true;
}

void
IOQcomSMP2P::interruptHandler(OSObject *target, void *refCon, IOService *nub, int source)
{
	(void)refCon; (void)nub;
	IOQcomSMP2P *self = (IOQcomSMP2P *)target;
	if (self && source >= 0 && (uint32_t)source < kIOQcomSmp2pEdgeCount) {
		self->handleEdgeInterrupt((uint32_t)source);
	}
}

void
IOQcomSMP2P::rxWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	IOQcomSMP2P *self = (IOQcomSMP2P *)p0;
	uint32_t edgeIdx = (uint32_t)(uintptr_t)p1;
	if (self) {
		self->processEdgeInbound(edgeIdx);
	}
}

void
IOQcomSMP2P::initWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomSMP2P *self = (IOQcomSMP2P *)p0;
	if (self) {
		self->runInitWork();
	}
}

void
IOQcomSMP2P::handleEdgeInterrupt(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return;
	EdgeState &e = fEdges[edgeIdx];
	__atomic_add_fetch(&e.rxIrqs, 1ULL, __ATOMIC_RELAXED);
	if (e.irqLock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
		e.irqEpoch++;
		thread_wakeup((event_t)&e.irqWaitChan);
		IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
	}
	if (e.rxCall && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		thread_call_enter1(e.rxCall, (thread_call_param_t)(uintptr_t)edgeIdx);
	}
}

IOReturn
IOQcomSMP2P::ringEdgeDoorbell(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return kIOReturnBadArgument;
	IOQcomAPCS *apcs = NULL;
	if (fStateLock) {
		IOLockLock(fStateLock);
		if (fApcs) {
			apcs = fApcs;
			apcs->retain();
		}
		IOLockUnlock(fStateLock);
	}
	if (!apcs) {
		apcs = IOQcomAPCS::copyController();
	}
	if (!apcs) return kIOReturnNotReady;
	IOReturn rc = apcs->ringBit(kEdgeConfigs[edgeIdx].apcsBit);
	apcs->release();
	if (rc == kIOReturnSuccess) {
		__atomic_add_fetch(&fEdges[edgeIdx].txRings, 1ULL, __ATOMIC_RELAXED);
	}
	return rc;
}

void
IOQcomSMP2P::setupInterrupts(bool wantIrq)
{
	if (!wantIrq || !fProvider || !fProvider->propertyExists("IOInterruptSpecifiers")) {
		return;
	}
	for (uint32_t i = 0u; i < kIOQcomSmp2pEdgeCount; ++i) {
		IOReturn rc = fProvider->registerInterrupt((int)i, this,
		    (IOInterruptAction)&IOQcomSMP2P::interruptHandler, NULL);
		if (rc != kIOReturnSuccess) {
			SWEET_LOG_WARN("SWEET SMP2P: planID=H3 phase=irq edge=%s intid=%u result=%d detail=register-failed\n",
			    kEdgeConfigs[i].name, kEdgeConfigs[i].intid, rc);
			continue;
		}
		fEdges[i].irqRegistered = true;
		rc = fProvider->enableInterrupt((int)i);
		if (rc != kIOReturnSuccess) {
			(void)fProvider->unregisterInterrupt((int)i);
			fEdges[i].irqRegistered = false;
			SWEET_LOG_WARN("SWEET SMP2P: planID=H3 phase=irq edge=%s intid=%u result=%d detail=enable-failed\n",
			    kEdgeConfigs[i].name, kEdgeConfigs[i].intid, rc);
			continue;
		}
		__atomic_store_n(&fEdges[i].irqEnabled, true, __ATOMIC_RELEASE);
	}
}

void
IOQcomSMP2P::teardownInterrupts(void)
{
	for (uint32_t i = 0u; i < kIOQcomSmp2pEdgeCount; ++i) {
		__atomic_store_n(&fEdges[i].irqEnabled, false, __ATOMIC_RELEASE);
		if (fEdges[i].irqRegistered && fProvider) {
			(void)fProvider->disableInterrupt((int)i);
			(void)fProvider->unregisterInterrupt((int)i);
			fEdges[i].irqRegistered = false;
		}
	}
}

bool
IOQcomSMP2P::smemMatchedHandler(void *ctx, IOQcomSMEM *smem)
{
	IOQcomSMP2P *self = (IOQcomSMP2P *)ctx;
	if (!self || !smem || !self->fStateLock) return true;

	IOLockLock(self->fStateLock);
	if (self->fStopping) {
		IOLockUnlock(self->fStateLock);
		return false;
	}
	if (!self->fSmem) {
		smem->retain();
		self->fSmem = smem;
	}
	IOLockUnlock(self->fStateLock);

	self->tryScheduleInitWork();
	return false; /* one-shot match */
}

bool
IOQcomSMP2P::apcsMatchedHandler(void *ctx, IOQcomAPCS *apcs)
{
	IOQcomSMP2P *self = (IOQcomSMP2P *)ctx;
	if (!self || !apcs || !self->fStateLock) return true;

	IOLockLock(self->fStateLock);
	if (self->fStopping) {
		IOLockUnlock(self->fStateLock);
		return false;
	}
	if (!self->fApcs) {
		apcs->retain();
		self->fApcs = apcs;
	}
	IOLockUnlock(self->fStateLock);

	self->tryScheduleInitWork();
	return false; /* one-shot match */
}

void
IOQcomSMP2P::tryScheduleInitWork(void)
{
	if (!fStateLock || !fInitCall) return;
	bool shouldSchedule = false;
	IOLockLock(fStateLock);
	if (!fStopping && !fInitScheduled && fSmem != NULL && fApcs != NULL) {
		fInitScheduled = true;
		shouldSchedule = true;
	}
	IOLockUnlock(fStateLock);
	if (shouldSchedule) {
		thread_call_enter(fInitCall);
	}
}

int
IOQcomSMP2P::findEntryLocked(const IOQcomSmp2pWireItem *item, const char *name) const
{
	if (!item || !name || item->magic != kIOQcomSmp2pMagic) return -1;
	uint16_t valid = item->validEntries;
	if (valid > kIOQcomSmp2pMaxEntries) valid = kIOQcomSmp2pMaxEntries;
	for (uint16_t i = 0u; i < valid; ++i) {
		if (entryNameEquals(item->entries[i].name, name)) {
			return (int)i;
		}
	}
	return -1;
}

bool
IOQcomSMP2P::acquireInboundLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	if (e.inItem) return true;
	if (!fSmem) return false;
	size_t sz = 0u;
	void *ptr = NULL;
	IOReturn rc = fSmem->getItem(kEdgeConfigs[edgeIdx].remotePid,
	    kEdgeConfigs[edgeIdx].inItem, &ptr, &sz);
	if (rc != kIOReturnSuccess || !ptr || sz < sizeof(IOQcomSmp2pWireItem)) {
		return false;
	}
	IOQcomSmp2pWireItem *in = (IOQcomSmp2pWireItem *)ptr;
	smp2pReadBarrier();
	if (in->magic != kIOQcomSmp2pMagic) return false;
	e.inItem = in;
	e.inItemSize = (uint32_t)sz;
	return true;
}

void
IOQcomSMP2P::negotiateLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	if (e.open || !e.inItem || !e.outItem) return;

	smp2pReadBarrier();
	uint32_t inVerFeat  = *(const volatile uint32_t *)&e.inItem->verFeat;
	uint32_t outVerFeat = *(const volatile uint32_t *)&e.outItem->verFeat;
	uint8_t inVer  = (uint8_t)(inVerFeat & 0xffu);
	uint8_t outVer = (uint8_t)(outVerFeat & 0xffu);
	if (inVer != outVer || inVer != kIOQcomSmp2pVersion1) return;

	uint32_t commonFeat = ((inVerFeat >> 8) & (outVerFeat >> 8)) & 0xffffffu;
	uint32_t newVerFeat = ((commonFeat << 8) | (uint32_t)outVer);
	if (newVerFeat != outVerFeat) {
		*(volatile uint32_t *)&e.outItem->verFeat = newVerFeat;
		smp2pWriteBarrier();
	}
	e.ssrAckEnabled = ((commonFeat & kIOQcomSmp2pFeatSsrAck) != 0u);
	e.open = true;
}

bool
IOQcomSMP2P::checkAndHandleSsrLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	if (!e.open || !e.ssrAckEnabled || !e.inItem || !e.outItem) return false;

	smp2pReadBarrier();
	uint32_t inFlags = *(const volatile uint32_t *)&e.inItem->flags;
	bool restartDone = ((inFlags & kIOQcomSmp2pFlagRestartDone) != 0u);
	if (restartDone == e.ssrAckState) return false;

	e.ssrAckState = restartDone;
	uint32_t outFlags = *(const volatile uint32_t *)&e.outItem->flags;
	if (e.ssrAckState) {
		outFlags |= kIOQcomSmp2pFlagRestartAck;
	} else {
		outFlags &= ~kIOQcomSmp2pFlagRestartAck;
	}
	*(volatile uint32_t *)&e.outItem->flags = outFlags;
	smp2pWriteBarrier();
	e.ssrAcksSent++;
	return true;
}

IOReturn
IOQcomSMP2P::initEdgeOutboundLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	const IOQcomSmp2pEdgeConfig &cfg = kEdgeConfigs[edgeIdx];
	if (e.outReady && e.outItem) return kIOReturnSuccess;
	if (!fSmem) return kIOReturnNotReady;

	/* First probe if our outbound item already exists in SMEM (0 writes). */
	void *ptr = NULL;
	size_t sz = 0u;
	IOReturn rc = fSmem->getItem(cfg.remotePid, cfg.outItem, &ptr, &sz);
	if (rc == kIOReturnSuccess && ptr && sz >= sizeof(IOQcomSmp2pWireItem)) {
		IOQcomSmp2pWireItem *item = (IOQcomSmp2pWireItem *)ptr;
		smp2pReadBarrier();
		e.outItem = item;
		e.outExisted = true;
		if (fMode >= 2u && item->magic != kIOQcomSmp2pMagic) {
			/* Item existed uninitialized; populate header cleanly. */
			memset(item, 0, sizeof(IOQcomSmp2pWireItem));
			item->magic        = kIOQcomSmp2pMagic;
			item->localPid     = kIOQcomSmemHostApps;
			item->remotePid    = cfg.remotePid;
			item->totalEntries = kIOQcomSmp2pMaxEntries;
			strlcpy(item->entries[0].name, "master-kernel", kIOQcomSmp2pMaxEntryName);
			item->entries[0].value = 0u;
			item->validEntries = 1u;
			smp2pWriteBarrier();
			*(volatile uint32_t *)&item->verFeat =
			    ((kIOQcomSmp2pFeatSsrAck << 8) | kIOQcomSmp2pVersion1);
			smp2pWriteBarrier();
		}
		e.outReady = (item->magic == kIOQcomSmp2pMagic);
		(void)acquireInboundLocked(edgeIdx);
		return e.outReady ? kIOReturnSuccess : kIOReturnIOError;
	}

	/* Read-only mode (sweetsmp2p=1): do not allocate or write SMEM. */
	if (fMode < 2u) {
		(void)acquireInboundLocked(edgeIdx);
		return kIOReturnSuccess;
	}

	/* Allocate outbound item in private partition via IOQcomSMEM::allocItem (TCSR #3). */
	rc = fSmem->allocItem(cfg.remotePid, cfg.outItem, sizeof(IOQcomSmp2pWireItem), &ptr);
	if (rc != kIOReturnSuccess || !ptr) {
		return (rc == kIOReturnSuccess) ? kIOReturnNoMemory : rc;
	}

	IOQcomSmp2pWireItem *item = (IOQcomSmp2pWireItem *)ptr;
	memset(item, 0, sizeof(IOQcomSmp2pWireItem));
	item->magic        = kIOQcomSmp2pMagic;
	item->localPid     = kIOQcomSmemHostApps;
	item->remotePid    = cfg.remotePid;
	item->totalEntries = kIOQcomSmp2pMaxEntries;
	strlcpy(item->entries[0].name, "master-kernel", kIOQcomSmp2pMaxEntryName);
	item->entries[0].value = 0u;
	item->validEntries = 1u;
	/* Header & entries must be visible before publishing version=1 (smp2p.c:519). */
	smp2pWriteBarrier();
	*(volatile uint32_t *)&item->verFeat =
	    ((kIOQcomSmp2pFeatSsrAck << 8) | kIOQcomSmp2pVersion1);
	smp2pWriteBarrier();

	e.outItem = item;
	e.outExisted = false;
	e.outReady = true;
	(void)acquireInboundLocked(edgeIdx);
	return kIOReturnSuccess;
}

void
IOQcomSMP2P::runInitWork(void)
{
	if (!fStateLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	uint32_t outMask = 0u, existMask = 0u, inMask = 0u, irqMask = 0u;
	for (uint32_t i = 0u; i < kIOQcomSmp2pEdgeCount; ++i) {
		EdgeState &e = fEdges[i];
		if (!e.lock) continue;
		IOLockLock(e.lock);
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			(void)initEdgeOutboundLocked(i);
			if (e.outReady) outMask |= (1u << i);
			if (e.outExisted) existMask |= (1u << i);
			if (e.inItem) inMask |= (1u << i);
			if (__atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE)) irqMask |= (1u << i);
		}
		IOLockUnlock(e.lock);
	}

	IOLockLock(fStateLock);
	bool logNow = !fInitLogged && !fStopping;
	if (logNow) fInitLogged = true;
	IOLockUnlock(fStateLock);

	if (logNow) {
		SWEET_LOG_INFO(
		    "SWEET SMP2P: planID=H3 phase=ready result=0 mode=%u edges=%u irq=%#x out=%#x existed=%#x in=%#x rings=0\n",
		    fMode, kIOQcomSmp2pEdgeCount, irqMask, outMask, existMask, inMask);
	}
}

bool
IOQcomSMP2P::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!smp2pReadU32Prop(provider, "sweet,smp2p-abi", &abi) || abi != kIOQcomSmp2pAbiVersion) {
		SWEET_LOG_ERROR("SWEET SMP2P: planID=H3 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* sweetsmp2p=0 disable, 1 read-only SMEM probe, 2 init local outbound items + 4 SPIs. */
	uint32_t mode = 2u;
	(void)PE_parse_boot_argn("sweetsmp2p", &mode, sizeof(mode));
	fMode = mode;
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET SMP2P: planID=H3 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fStateLock = IOLockAlloc();
	fInitCall = thread_call_allocate(&IOQcomSMP2P::initWorkTrampoline, (thread_call_param_t)this);
	if (!fStateLock || !fInitCall) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	for (uint32_t i = 0u; i < kIOQcomSmp2pEdgeCount; ++i) {
		fEdges[i].lock = IOLockAlloc();
		fEdges[i].irqLock = IOSimpleLockAlloc();
		fEdges[i].rxCall = thread_call_allocate(&IOQcomSMP2P::rxWorkTrampoline,
		    (thread_call_param_t)this);
		if (!fEdges[i].lock || !fEdges[i].irqLock || !fEdges[i].rxCall) {
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
	}

	if (sSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET SMP2P: planID=H3 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	provider->retain();
	fProvider = provider;

	uint32_t irqArg = 1u;
	(void)PE_parse_boot_argn("sweetsmp2pirq", &irqArg, sizeof(irqArg));
	setupInterrupts(irqArg != 0u);

	IOLockLock(fStateLock);
	fReady = true;
	fSmem = IOQcomSMEM::copyController();
	fApcs = IOQcomAPCS::copyController();
	bool needSmem = (fSmem == NULL);
	bool needApcs = (fApcs == NULL);
	IOLockUnlock(fStateLock);

	if (!sSlot.publish(this)) {
		shutdown();
		SWEET_LOG_WARN("SWEET SMP2P: planID=H3 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (needSmem) {
		fSmemNotifier = IOQcomSMEM::watchController(
		    &IOQcomSMP2P::smemMatchedHandler, this);
	}
	if (needApcs) {
		fApcsNotifier = IOQcomAPCS::watchController(
		    &IOQcomSMP2P::apcsMatchedHandler, this);
	}

	tryScheduleInitWork();

	setProperty("SweetSmp2pABI", (unsigned long long)kIOQcomSmp2pAbiVersion, 32);
	setProperty("SweetSmp2pEdges", (unsigned long long)kIOQcomSmp2pEdgeCount, 32);
	registerService();
	return true;
}

IOReturn
IOQcomSMP2P::ensureOutboundReady(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return kIOReturnBadArgument;
	if (!fStateLock || !fEdges[edgeIdx].lock) return kIOReturnNotReady;

	IOLockLock(fStateLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fStateLock);
		return kIOReturnNotReady;
	}
	if (!fSmem) fSmem = IOQcomSMEM::copyController();
	if (!fApcs) fApcs = IOQcomAPCS::copyController();
	bool hasSmem = (fSmem != NULL);
	IOLockUnlock(fStateLock);
	if (!hasSmem) return kIOReturnNotReady;

	IOLockLock(fEdges[edgeIdx].lock);
	IOReturn rc = initEdgeOutboundLocked(edgeIdx);
	IOLockUnlock(fEdges[edgeIdx].lock);
	return rc;
}

IOReturn
IOQcomSMP2P::ensureOutboundEntry(uint32_t edgeIdx, const char *name, uint32_t *idxOut)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !name || name[0] == '\0' ||
	    strlen(name) >= kIOQcomSmp2pMaxEntryName) {
		return kIOReturnBadArgument;
	}
	IOReturn rc = ensureOutboundReady(edgeIdx);
	if (rc != kIOReturnSuccess) return rc;

	EdgeState &e = fEdges[edgeIdx];
	IOLockLock(e.lock);
	if (!e.outItem || !e.outReady) {
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}
	int found = findEntryLocked(e.outItem, name);
	if (found >= 0) {
		if (idxOut) *idxOut = (uint32_t)found;
		IOLockUnlock(e.lock);
		return kIOReturnSuccess;
	}
	uint16_t valid = e.outItem->validEntries;
	if (valid >= kIOQcomSmp2pMaxEntries) {
		IOLockUnlock(e.lock);
		return kIOReturnNoSpace;
	}
	memset(e.outItem->entries[valid].name, 0, kIOQcomSmp2pMaxEntryName);
	strlcpy(e.outItem->entries[valid].name, name, kIOQcomSmp2pMaxEntryName);
	*(volatile uint32_t *)&e.outItem->entries[valid].value = 0u;
	smp2pWriteBarrier();
	e.outItem->validEntries = (uint16_t)(valid + 1u);
	smp2pWriteBarrier();
	if (idxOut) *idxOut = (uint32_t)valid;
	IOLockUnlock(e.lock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMP2P::updateOutboundBits(uint32_t edgeIdx, const char *entryName,
    uint32_t mask, uint32_t value, bool ring)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !entryName || mask == 0u) {
		return kIOReturnBadArgument;
	}
	uint32_t idx = 0u;
	IOReturn rc = ensureOutboundEntry(edgeIdx, entryName, &idx);
	if (rc != kIOReturnSuccess) return rc;

	EdgeState &e = fEdges[edgeIdx];
	IOLockLock(e.lock);
	if (!e.outItem || !e.outReady || idx >= kIOQcomSmp2pMaxEntries) {
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}
	uint32_t orig = *(const volatile uint32_t *)&e.outItem->entries[idx].value;
	uint32_t next = (orig & ~mask) | (value & mask);
	*(volatile uint32_t *)&e.outItem->entries[idx].value = next;
	smp2pWriteBarrier();
	IOLockUnlock(e.lock);

	if (ring) {
		return ringEdgeDoorbell(edgeIdx);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMP2P::readInboundBits(uint32_t edgeIdx, const char *entryName, uint32_t *valOut)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !entryName || !valOut) {
		return kIOReturnBadArgument;
	}
	*valOut = 0u;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	IOLockLock(e.lock);
	if (!acquireInboundLocked(edgeIdx) || !e.inItem) {
		IOLockUnlock(e.lock);
		return kIOReturnNotFound;
	}
	smp2pReadBarrier();
	int idx = findEntryLocked(e.inItem, entryName);
	if (idx < 0) {
		IOLockUnlock(e.lock);
		return kIOReturnNotFound;
	}
	*valOut = *(const volatile uint32_t *)&e.inItem->entries[idx].value;
	IOLockUnlock(e.lock);
	return kIOReturnSuccess;
}

void
IOQcomSMP2P::processEdgeInbound(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	struct PendingCb {
		IOQcomSmp2pCallback cb;
		void               *ctx;
		char                name[kIOQcomSmp2pMaxEntryName];
		uint32_t            oldVal;
		uint32_t            newVal;
	} pending[kIOQcomSmp2pMaxCallbacks];
	uint32_t pendingCount = 0u;
	bool needSsrRing = false;

	IOLockLock(e.lock);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && acquireInboundLocked(edgeIdx)) {
		negotiateLocked(edgeIdx);
		needSsrRing = checkAndHandleSsrLocked(edgeIdx);
		smp2pReadBarrier();
		for (uint32_t c = 0u; c < kIOQcomSmp2pMaxCallbacks; ++c) {
			if (!e.callbacks[c].active || !e.callbacks[c].cb) continue;
			int idx = findEntryLocked(e.inItem, e.callbacks[c].entryName);
			if (idx < 0) continue;
			uint32_t val = *(const volatile uint32_t *)&e.inItem->entries[idx].value;
			if (val != e.callbacks[c].lastVal) {
				PendingCb &p = pending[pendingCount++];
				p.cb = e.callbacks[c].cb;
				p.ctx = e.callbacks[c].ctx;
				memcpy(p.name, e.callbacks[c].entryName, kIOQcomSmp2pMaxEntryName);
				p.oldVal = e.callbacks[c].lastVal;
				p.newVal = val;
				e.callbacks[c].lastVal = val;
			}
		}
	}
	IOLockUnlock(e.lock);

	if (needSsrRing) {
		(void)ringEdgeDoorbell(edgeIdx);
	}
	for (uint32_t i = 0u; i < pendingCount; ++i) {
		pending[i].cb(pending[i].ctx, edgeIdx, pending[i].name,
		    pending[i].oldVal, pending[i].newVal);
	}
}

IOReturn
IOQcomSMP2P::waitForInboundBits(uint32_t edgeIdx, const char *entryName,
    uint32_t mask, uint32_t expected, uint32_t timeoutMs, uint32_t *finalValOut)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !entryName || mask == 0u) {
		return kIOReturnBadArgument;
	}
	if (timeoutMs == 0u) timeoutMs = kIOQcomSmp2pDefaultTimeoutMs;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || !e.irqLock) return kIOReturnNotReady;

	uint64_t timeoutAbs = 0ULL, stepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
	uint64_t seenEpoch = e.irqEpoch;
	IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);

	uint32_t curVal = 0u;
	for (;;) {
		processEdgeInbound(edgeIdx);
		if (readInboundBits(edgeIdx, entryName, &curVal) == kIOReturnSuccess) {
			if ((curVal & mask) == (expected & mask)) {
				if (finalValOut) *finalValOut = curVal;
				return kIOReturnSuccess;
			}
		}
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			if (finalValOut) *finalValOut = curVal;
			return kIOReturnNotReady;
		}
		uint64_t now = mach_absolute_time();
		if (now >= deadline) {
			if (finalValOut) *finalValOut = curVal;
			return kIOReturnTimeout;
		}
		if (__atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE)) {
			saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
			if (e.irqEpoch != seenEpoch) {
				seenEpoch = e.irqEpoch;
				IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
				continue;
			}
			uint64_t rem = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&e.irqWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSleep(1);
		}
	}
}

IOReturn
IOQcomSMP2P::waitForInboundAnyBits(uint32_t edgeIdx, const char *entryName,
    uint32_t anyMask, uint32_t timeoutMs, uint32_t *finalValOut)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !entryName || anyMask == 0u) {
		return kIOReturnBadArgument;
	}
	if (timeoutMs == 0u) timeoutMs = kIOQcomSmp2pDefaultTimeoutMs;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || !e.irqLock) return kIOReturnNotReady;

	uint64_t timeoutAbs = 0ULL, stepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
	uint64_t seenEpoch = e.irqEpoch;
	IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);

	uint32_t curVal = 0u;
	for (;;) {
		processEdgeInbound(edgeIdx);
		if (readInboundBits(edgeIdx, entryName, &curVal) == kIOReturnSuccess) {
			if ((curVal & anyMask) != 0u) {
				if (finalValOut) *finalValOut = curVal;
				return kIOReturnSuccess;
			}
		}
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			if (finalValOut) *finalValOut = curVal;
			return kIOReturnNotReady;
		}
		uint64_t now = mach_absolute_time();
		if (now >= deadline) {
			if (finalValOut) *finalValOut = curVal;
			return kIOReturnTimeout;
		}
		if (__atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE)) {
			saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
			if (e.irqEpoch != seenEpoch) {
				seenEpoch = e.irqEpoch;
				IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
				continue;
			}
			uint64_t rem = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&e.irqWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSleep(1);
		}
	}
}

IOReturn
IOQcomSMP2P::requestStop(uint32_t edgeIdx, uint32_t timeoutMs, bool *ackedOut)
{
	if (ackedOut) *ackedOut = false;
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return kIOReturnBadArgument;
	if (timeoutMs == 0u) timeoutMs = kIOQcomSmp2pDefaultTimeoutMs;

	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || !e.irqLock) return kIOReturnNotReady;

	uint32_t state = 0u;
	IOReturn rc = readInboundBits(edgeIdx, "slave-kernel", &state);
	if (rc != kIOReturnSuccess) {
		IOLockLock(e.lock);
		e.stoppedCleanly = false;
		e.dirtyShutdown = true;
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}

	if ((state & kIOQcomSmp2pInStopAck) != 0u) {
		IOLockLock(e.lock);
		e.stoppedCleanly = true;
		e.dirtyShutdown = false;
		IOLockUnlock(e.lock);
		if (ackedOut) *ackedOut = true;
		return kIOReturnSuccess;
	}

	if ((state & kIOQcomSmp2pInReady) == 0u || (state & kIOQcomSmp2pInFatal) != 0u) {
		IOLockLock(e.lock);
		e.stoppedCleanly = false;
		e.dirtyShutdown = true;
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}

	/* Assert DSP_STOP bit 0 in master-kernel and ring remote SMP2P doorbell. */
	rc = updateOutboundBits(edgeIdx, "master-kernel", kIOQcomSmp2pOutStop, kIOQcomSmp2pOutStop, true);
	if (rc != kIOReturnSuccess) {
		IOLockLock(e.lock);
		e.stoppedCleanly = false;
		e.dirtyShutdown = true;
		IOLockUnlock(e.lock);
		return rc;
	}

	uint64_t timeoutAbs = 0ULL, stepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
	uint64_t seenEpoch = e.irqEpoch;
	IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);

	uint32_t finalState = state;
	for (;;) {
		if (readInboundBits(edgeIdx, "slave-kernel", &finalState) == kIOReturnSuccess) {
			if ((finalState & (kIOQcomSmp2pInStopAck | kIOQcomSmp2pInFatal)) != 0u) {
				break;
			}
		}
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) break;
		uint64_t now = mach_absolute_time();
		if (now >= deadline) break;
		if (__atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE)) {
			saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
			if (e.irqEpoch != seenEpoch) {
				seenEpoch = e.irqEpoch;
				IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
				continue;
			}
			uint64_t rem = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&e.irqWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSleep(1);
		}
	}

	/* Always clear DSP_STOP back to 0 and ring again (matches qcom_q6v5_request_stop). */
	(void)updateOutboundBits(edgeIdx, "master-kernel", kIOQcomSmp2pOutStop, 0u, true);

	bool gotAck = ((finalState & kIOQcomSmp2pInStopAck) != 0u);
	IOLockLock(e.lock);
	e.stoppedCleanly = gotAck;
	e.dirtyShutdown  = !gotAck;
	IOLockUnlock(e.lock);

	if (ackedOut) *ackedOut = gotAck;
	if (!gotAck) {
		SWEET_LOG_ERROR(
		    "SWEET SMP2P: planID=H3 phase=stop-fence edge=%s result=%d state=%#x detail=no-stop-ack\n",
		    kEdgeConfigs[edgeIdx].name, kIOReturnTimeout, finalState);
		return kIOReturnTimeout;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMP2P::checkReloadSafe(uint32_t edgeIdx, bool forceOverride)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	IOLockLock(e.lock);
	bool dirty = e.dirtyShutdown;
	IOLockUnlock(e.lock);

	if (dirty && !forceOverride) {
		SWEET_LOG_ERROR(
		    "SWEET SMP2P: planID=H3 phase=reload-fence edge=%s result=%d detail=dirty-shutdown-blocked\n",
		    kEdgeConfigs[edgeIdx].name, kIOReturnNotPermitted);
		return kIOReturnNotPermitted;
	}

	uint32_t state = 0u;
	if (readInboundBits(edgeIdx, "slave-kernel", &state) == kIOReturnSuccess) {
		bool runningWithoutAck = ((state & kIOQcomSmp2pInReady) != 0u) &&
		                         ((state & kIOQcomSmp2pInStopAck) == 0u);
		if (runningWithoutAck && !forceOverride) {
			SWEET_LOG_ERROR(
			    "SWEET SMP2P: planID=H3 phase=reload-fence edge=%s result=%d state=%#x detail=stale-running-blocked\n",
			    kEdgeConfigs[edgeIdx].name, kIOReturnBusy, state);
			return kIOReturnBusy;
		}
	}
	return kIOReturnSuccess;
}

void
IOQcomSMP2P::resetFenceState(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !fEdges[edgeIdx].lock) return;
	IOLockLock(fEdges[edgeIdx].lock);
	fEdges[edgeIdx].dirtyShutdown = false;
	fEdges[edgeIdx].stoppedCleanly = false;
	IOLockUnlock(fEdges[edgeIdx].lock);
}

uint32_t
IOQcomSMP2P::prepareForSsr(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !fEdges[edgeIdx].lock) return 0u;
	(void)updateOutboundBits(edgeIdx, "master-kernel", kIOQcomSmp2pOutStop, 0u, false);
	EdgeState &e = fEdges[edgeIdx];
	IOLockLock(e.lock);
	e.dirtyShutdown  = false;
	e.stoppedCleanly = false;
	uint32_t acks = e.ssrAcksSent;
	IOLockUnlock(e.lock);
	return acks;
}

IOReturn
IOQcomSMP2P::waitForSsrClear(uint32_t edgeIdx, uint32_t prevSsrAcks, uint32_t timeoutMs,
    uint32_t *inFlagsOut, uint32_t *outFlagsOut, uint32_t *acksOut)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount) return kIOReturnBadArgument;
	if (timeoutMs == 0u) timeoutMs = 3000u;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || !e.irqLock) return kIOReturnNotReady;

	uint64_t timeoutAbs = 0ULL, stepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
	uint64_t seenEpoch = e.irqEpoch;
	IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);

	for (;;) {
		processEdgeInbound(edgeIdx);
		IOLockLock(e.lock);
		uint32_t acks = e.ssrAcksSent;
		uint32_t inf  = e.inItem ? *(const volatile uint32_t *)&e.inItem->flags : 0u;
		uint32_t outf = e.outItem ? *(const volatile uint32_t *)&e.outItem->flags : 0u;
		IOLockUnlock(e.lock);
		if (inFlagsOut)  *inFlagsOut  = inf;
		if (outFlagsOut) *outFlagsOut = outf;
		if (acksOut)     *acksOut     = acks;
		uint32_t curVal = 0u;
		bool gotVal = (readInboundBits(edgeIdx, "slave-kernel", &curVal) == kIOReturnSuccess);
		if (acks > prevSsrAcks || (gotVal && (curVal & kIOQcomSmp2pInFatal) == 0u)) {
			return kIOReturnSuccess;
		}
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
		uint64_t now = mach_absolute_time();
		if (now >= deadline) return kIOReturnTimeout;
		if (__atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE)) {
			saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
			if (e.irqEpoch != seenEpoch) {
				seenEpoch = e.irqEpoch;
				IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
				continue;
			}
			uint64_t rem = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&e.irqWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSleep(1);
		}
	}
}

IOReturn
IOQcomSMP2P::registerInboundCallback(uint32_t edgeIdx, const char *entryName,
    IOQcomSmp2pCallback cb, void *ctx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !entryName || entryName[0] == '\0' ||
	    strlen(entryName) >= kIOQcomSmp2pMaxEntryName || !cb) {
		return kIOReturnBadArgument;
	}
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	IOLockLock(e.lock);
	for (uint32_t i = 0u; i < kIOQcomSmp2pMaxCallbacks; ++i) {
		if (!e.callbacks[i].active) {
			e.callbacks[i].active = true;
			memset(e.callbacks[i].entryName, 0, kIOQcomSmp2pMaxEntryName);
			strlcpy(e.callbacks[i].entryName, entryName, kIOQcomSmp2pMaxEntryName);
			e.callbacks[i].lastVal = 0u;
			e.callbacks[i].cb = cb;
			e.callbacks[i].ctx = ctx;
			IOLockUnlock(e.lock);
			return kIOReturnSuccess;
		}
	}
	IOLockUnlock(e.lock);
	return kIOReturnNoSpace;
}

IOReturn
IOQcomSMP2P::unregisterInboundCallback(uint32_t edgeIdx,
    IOQcomSmp2pCallback cb, void *ctx)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !cb) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	uint32_t removed = 0u;
	IOLockLock(e.lock);
	for (uint32_t i = 0u; i < kIOQcomSmp2pMaxCallbacks; ++i) {
		if (e.callbacks[i].active && e.callbacks[i].cb == cb && e.callbacks[i].ctx == ctx) {
			e.callbacks[i].active = false;
			e.callbacks[i].cb = NULL;
			e.callbacks[i].ctx = NULL;
			e.callbacks[i].lastVal = 0u;
			e.callbacks[i].entryName[0] = '\0';
			removed++;
		}
	}
	IOLockUnlock(e.lock);
	return (removed > 0u) ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOQcomSMP2P::copyEdgeSnapshot(uint32_t edgeIdx, IOQcomSmp2pEdgeSnapshot *out)
{
	if (edgeIdx >= kIOQcomSmp2pEdgeCount || !out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	const IOQcomSmp2pEdgeConfig &cfg = kEdgeConfigs[edgeIdx];
	IOLockLock(e.lock);
	out->irqEnabled     = __atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE);
	out->outReady       = e.outReady;
	out->outExisted     = e.outExisted;
	out->inFound        = (e.inItem != NULL);
	out->open           = e.open;
	out->ssrAckEnabled  = e.ssrAckEnabled;
	out->ssrAckState    = e.ssrAckState;
	out->stoppedCleanly = e.stoppedCleanly;
	out->dirtyShutdown  = e.dirtyShutdown;
	out->remotePid      = cfg.remotePid;
	out->inItem         = cfg.inItem;
	out->outItem        = cfg.outItem;
	out->apcsBit        = cfg.apcsBit;
	out->intid          = cfg.intid;
	out->rxIrqs         = __atomic_load_n(&e.rxIrqs, __ATOMIC_RELAXED);
	out->txRings        = __atomic_load_n(&e.txRings, __ATOMIC_RELAXED);
	out->ssrAcksSent    = e.ssrAcksSent;
	if (e.outItem) {
		int idx = findEntryLocked(e.outItem, "master-kernel");
		if (idx >= 0) out->outMasterVal = *(const volatile uint32_t *)&e.outItem->entries[idx].value;
	}
	if (e.inItem) {
		int idx = findEntryLocked(e.inItem, "slave-kernel");
		if (idx >= 0) out->inSlaveVal = *(const volatile uint32_t *)&e.inItem->entries[idx].value;
	}
	IOLockUnlock(e.lock);
	return kIOReturnSuccess;
}

void
IOQcomSMP2P::shutdown(void)
{
	sSlot.unpublish(this);
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	if (fStateLock) {
		IOLockLock(fStateLock);
		fReady = false;
		IOLockUnlock(fStateLock);
	}
	teardownInterrupts();
	if (fSmemNotifier) {
		fSmemNotifier->remove();
		fSmemNotifier = NULL;
	}
	if (fApcsNotifier) {
		fApcsNotifier->remove();
		fApcsNotifier = NULL;
	}
	for (uint32_t i = 0u; i < kIOQcomSmp2pEdgeCount; ++i) {
		if (fEdges[i].irqLock) {
			IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fEdges[i].irqLock);
			fEdges[i].irqEpoch++;
			thread_wakeup((event_t)&fEdges[i].irqWaitChan);
			IOSimpleLockUnlockEnableInterrupt(fEdges[i].irqLock, saved);
		}
		if (fEdges[i].rxCall) {
			thread_call_cancel_wait(fEdges[i].rxCall);
		}
	}
	if (fInitCall) {
		thread_call_cancel_wait(fInitCall);
	}
}

void
IOQcomSMP2P::releaseResources(void)
{
	teardownInterrupts();
	if (fSmemNotifier) { fSmemNotifier->remove(); fSmemNotifier = NULL; }
	if (fApcsNotifier) { fApcsNotifier->remove(); fApcsNotifier = NULL; }
	if (fInitCall) {
		thread_call_cancel_wait(fInitCall);
		thread_call_free(fInitCall);
		fInitCall = NULL;
	}
	for (uint32_t i = 0u; i < kIOQcomSmp2pEdgeCount; ++i) {
		if (fEdges[i].rxCall) {
			thread_call_cancel_wait(fEdges[i].rxCall);
			thread_call_free(fEdges[i].rxCall);
			fEdges[i].rxCall = NULL;
		}
		if (fEdges[i].irqLock) {
			IOSimpleLockFree(fEdges[i].irqLock);
			fEdges[i].irqLock = NULL;
		}
		if (fEdges[i].lock) {
			IOLockFree(fEdges[i].lock);
			fEdges[i].lock = NULL;
		}
	}
	if (fSmem) { fSmem->release(); fSmem = NULL; }
	if (fApcs) { fApcs->release(); fApcs = NULL; }
	if (fProvider) { fProvider->release(); fProvider = NULL; }
	if (fStateLock) { IOLockFree(fStateLock); fStateLock = NULL; }
}

bool
IOQcomSMP2P::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomSMP2P::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomSMP2P::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
