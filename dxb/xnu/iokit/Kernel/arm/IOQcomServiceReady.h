/*
 * Unified singleton publish + event-driven async watch / worker wait helper
 * for SM8150 IOQcom* platform controllers (zero polling, ready-before-publish).
 *
 * Contract:
 *   1. Complete ALL MMIO mapping, hardware probing, lock/resource init, and
 *      set fReady = true (release) BEFORE calling IOQcomSingletonSlot::publish().
 *   2. publish() atomically claims the singleton slot (rejecting competing
 *      instances cleanly without ever exposing a half-initialized object).
 *   3. registerService() is called ONLY AFTER publish() succeeds, so any
 *      watchController() / waitForController() consumer observes a 100% ready
 *      controller immediately upon callback or wakeup.
 *   4. stop()/shutdown() calls unpublish() BEFORE tearing down resources.
 */
#ifndef _IOKIT_ARM_IOQCOM_SERVICE_READY_H
#define _IOKIT_ARM_IOQCOM_SERVICE_READY_H

#ifdef __cplusplus

#include <stdint.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>

template <typename T>
struct IOQcomSingletonSlot {
	IOSimpleLock *lock;
	T            *instance;

	IOSimpleLock *ensureLock(void)
	{
		IOSimpleLock *cur = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
		if (cur) return cur;
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&lock, &expected, fresh, false,
		    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			return fresh;
		}
		IOSimpleLockFree(fresh);
		return expected;
	}

	bool isOwned(void)
	{
		IOSimpleLock *gl = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
		if (!gl) return false;
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(gl);
		bool owned = (instance != NULL);
		IOSimpleLockUnlockEnableInterrupt(gl, saved);
		return owned;
	}

	/* Atomically publish a fully-initialized controller (strictly after fReady = true). */
	bool publish(T *self)
	{
		if (!self) return false;
		IOSimpleLock *gl = ensureLock();
		if (!gl) return false;
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(gl);
		bool ok = (instance == NULL);
		if (ok) instance = self;
		IOSimpleLockUnlockEnableInterrupt(gl, saved);
		return ok;
	}

	void unpublish(T *self)
	{
		IOSimpleLock *gl = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
		if (!gl) return;
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(gl);
		if (instance == self) instance = NULL;
		IOSimpleLockUnlockEnableInterrupt(gl, saved);
	}

	/* Thread-safe retained singleton accessor (caller must call release()). */
	T *copy(void)
	{
		IOSimpleLock *gl = __atomic_load_n(&lock, __ATOMIC_ACQUIRE);
		if (!gl) return NULL;
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(gl);
		T *ctrl = instance;
		if (ctrl) ctrl->retain();
		IOSimpleLockUnlockEnableInterrupt(gl, saved);
		return ctrl;
	}
};

template <typename T>
using IOQcomReadyCallback = bool (*)(void *ctx, T *ctrl);

template <typename T>
static bool
ioQcomServiceWatchTrampoline(void *target, void *refCon,
    IOService *newService, IONotifier *notifier)
{
	(void)notifier;
	IOQcomReadyCallback<T> cb = reinterpret_cast<IOQcomReadyCallback<T>>(
	    reinterpret_cast<uintptr_t>(target));
	if (!cb || !newService) return true;
	T *ctrl = OSDynamicCast(T, newService);
	if (!ctrl) return true;
	return cb(refCon, ctrl);
}

/* Unified event-driven async subscription (safe from IOService::start(),
 * zero polling). Fires synchronously if already published, or asynchronously
 * when registerService() runs. Return false from cb to stop watching; caller
 * owns the returned IONotifier and must call notifier->remove() on teardown. */
template <typename T>
static inline IONotifier *
ioQcomWatchService(const char *className, IOQcomReadyCallback<T> cb, void *ctx)
{
	if (!className || !cb) return NULL;
	OSDictionary *matching = IOService::serviceMatching(className);
	if (!matching) return NULL;
	IONotifier *notifier = IOService::addMatchingNotification(
	    gIOFirstPublishNotification, matching,
	    &ioQcomServiceWatchTrampoline<T>,
	    reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(cb)), ctx);
	matching->release();
	return notifier;
}

/* Unified thread-context blocking wait (worker threads only, NEVER start()).
 * Fast-paths via slot.copy(); otherwise blocks on IOKit waitForMatchingService
 * with zero IOSleep() polling. Caller must call release() on non-NULL return. */
template <typename T>
static inline T *
ioQcomWaitForService(const char *className, IOQcomSingletonSlot<T> &slot,
    uint64_t timeoutNs = 5000000000ULL)
{
	T *ctrl = slot.copy();
	if (ctrl) return ctrl;
	OSDictionary *matching = IOService::serviceMatching(className);
	if (!matching) return NULL;
	IOService *svc = IOService::waitForMatchingService(matching, timeoutNs);
	matching->release();
	if (!svc) return NULL;
	ctrl = OSDynamicCast(T, svc);
	if (!ctrl) {
		svc->release();
		return NULL;
	}
	return ctrl;
}

#endif /* __cplusplus */
#endif /* _IOKIT_ARM_IOQCOM_SERVICE_READY_H */
