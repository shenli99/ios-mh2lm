/*
 * Qualcomm SM8150 TCSR Hardware Spinlock Bank IOService (H1a).
 */
#include "IOQcomTcsrMutex.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <vm/memory_types.h>
#include <kern/clock.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);
extern "C" void delay(int usec);

namespace {

static bool
tcsrReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
tcsrReadReg0(IOService *provider, uint64_t *paOut, uint64_t *sizeOut)
{
	if (!provider || !paOut || !sizeOut) return false;
	IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0);
	if (!mem) return false;
	*paOut   = (uint64_t)mem->getPhysicalAddress();
	*sizeOut = (uint64_t)mem->getLength();
	return (*paOut != 0ULL && *sizeOut != 0ULL);
}

static IOSimpleLock *
tcsrGlobalLock(void)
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

static IOQcomTcsrMutex *gTcsrController = NULL;

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomTcsrMutex, IOService);

IOQcomTcsrMutex *
IOQcomTcsrMutex::copyController(void)
{
	IOSimpleLock *glock = tcsrGlobalLock();
	if (!glock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	IOQcomTcsrMutex *ctrl = gTcsrController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	return ctrl;
}

uint32_t
IOQcomTcsrMutex::read32(uint32_t off) const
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
IOQcomTcsrMutex::write32(uint32_t off, uint32_t val) const
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
	*(volatile uint32_t *)(fBase + off) = val;
#if defined(__aarch64__)
	__asm__ volatile("dsb osh" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

bool
IOQcomTcsrMutex::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fStateLock = NULL;
	memset(fSlotLocks, 0, sizeof(fSlotLocks));
	fProvider = NULL;
	fBasePa = 0ULL;
	fRegSize = 0ULL;
	fBase = 0;
	fArrivalOwner3 = 0u;
	fLockAcquires = 0ULL;
	fLockContentions = 0ULL;
	fLockTimeouts = 0ULL;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	return true;
}

bool
IOQcomTcsrMutex::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!tcsrReadU32Prop(provider, "sweet,tcsr-mutex-abi", &abi) ||
	    abi != kIOQcomTcsrMutexAbiVersion) {
		SWEET_LOG_ERROR("SWEET TCSR: planID=H1 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t pa = 0ULL, sz = 0ULL;
	if (!tcsrReadReg0(provider, &pa, &sz) || sz < kIOQcomTcsrMutexMinSize) {
		SWEET_LOG_ERROR("SWEET TCSR: planID=H1 phase=start result=%d detail=invalid-reg\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fStateLock = IOLockAlloc();
	if (!fStateLock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	for (uint32_t i = 0u; i < kIOQcomTcsrMutexNumLocks; ++i) {
		fSlotLocks[i] = IOLockAlloc();
		if (!fSlotLocks[i]) {
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
	}

	IOSimpleLock *glock = tcsrGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gTcsrController != NULL);
	if (!taken) gTcsrController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET TCSR: planID=H1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fBasePa  = pa;
	fRegSize = sz;
	fBase    = ml_io_map_unmappable((vm_offset_t)fBasePa, (vm_size_t)fRegSize, VM_WIMG_IO);
	if (!fBase) {
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gTcsrController == this) gTcsrController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		SWEET_LOG_ERROR("SWEET TCSR: planID=H1 phase=start result=%d detail=map-failed\n",
		    kIOReturnNoMemory);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	provider->retain();
	fProvider = provider;

	/* Strictly 0 MMIO writes at start(): read arrival owner of lock #3 only. */
	fArrivalOwner3 = read32(kIOQcomTcsrMutexSmemLockId * kIOQcomTcsrMutexStride);
	__atomic_store_n(&fReady, true, __ATOMIC_RELEASE);

	setProperty("SweetTcsrMutexABI", (unsigned long long)kIOQcomTcsrMutexAbiVersion, 32);
	registerService();

	SWEET_LOG_INFO(
	    "SWEET TCSR: planID=H1 phase=start result=0 base=%#llx size=%#llx locks=%u owner3=%u writes=0\n",
	    (unsigned long long)fBasePa, (unsigned long long)fRegSize,
	    kIOQcomTcsrMutexNumLocks, fArrivalOwner3);
	return true;
}

IOReturn
IOQcomTcsrMutex::lock(uint32_t lockId, uint32_t timeoutMs)
{
	if (lockId >= kIOQcomTcsrMutexNumLocks) return kIOReturnBadArgument;
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || !fBase || !fSlotLocks[lockId]) {
		return kIOReturnNotReady;
	}

	IOLockLock(fSlotLocks[lockId]);
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(fSlotLocks[lockId]);
		return kIOReturnNotReady;
	}

	uint32_t off = lockId * kIOQcomTcsrMutexStride;
	uint64_t deadline = 0ULL;
	nanoseconds_to_absolutetime((uint64_t)timeoutMs * 1000000ULL, &deadline);
	deadline += mach_absolute_time();

	bool contended = false;
	for (;;) {
		write32(off, kIOQcomTcsrMutexAppsOwnerId);
		uint32_t owner = read32(off);
		if (owner == kIOQcomTcsrMutexAppsOwnerId) {
			__atomic_add_fetch(&fLockAcquires, 1ULL, __ATOMIC_RELAXED);
			if (contended) {
				__atomic_add_fetch(&fLockContentions, 1ULL, __ATOMIC_RELAXED);
			}
			return kIOReturnSuccess;
		}
		contended = true;
		if (mach_absolute_time() > deadline) {
			__atomic_add_fetch(&fLockTimeouts, 1ULL, __ATOMIC_RELAXED);
			IOLockUnlock(fSlotLocks[lockId]);
			SWEET_LOG_WARN("SWEET TCSR: planID=H1 phase=lock result=%d id=%u owner=%u\n",
			    kIOReturnTimeout, lockId, owner);
			return kIOReturnTimeout;
		}
		delay(10);
	}
}

IOReturn
IOQcomTcsrMutex::unlock(uint32_t lockId)
{
	if (lockId >= kIOQcomTcsrMutexNumLocks) return kIOReturnBadArgument;
	if (!fBase || !fSlotLocks[lockId]) return kIOReturnNotReady;

	uint32_t off = lockId * kIOQcomTcsrMutexStride;
	uint32_t owner = read32(off);
	if (owner != kIOQcomTcsrMutexAppsOwnerId) {
		SWEET_LOG_WARN("SWEET TCSR: planID=H1 phase=unlock id=%u unexpected-owner=%u\n",
		    lockId, owner);
	}
	write32(off, 0u);
	IOLockUnlock(fSlotLocks[lockId]);
	return kIOReturnSuccess;
}

IOReturn
IOQcomTcsrMutex::readOwner(uint32_t lockId, uint32_t *ownerOut) const
{
	if (lockId >= kIOQcomTcsrMutexNumLocks || !ownerOut) return kIOReturnBadArgument;
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) || !fBase) return kIOReturnNotReady;
	*ownerOut = read32(lockId * kIOQcomTcsrMutexStride);
	return kIOReturnSuccess;
}

IOReturn
IOQcomTcsrMutex::copySnapshot(IOQcomTcsrMutexSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fStateLock) return kIOReturnNotReady;
	IOLockLock(fStateLock);
	out->ready           = __atomic_load_n(&fReady, __ATOMIC_ACQUIRE) &&
	                       !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
	out->basePa          = fBasePa;
	out->regSize         = fRegSize;
	out->numLocks        = kIOQcomTcsrMutexNumLocks;
	out->arrivalOwner3   = fArrivalOwner3;
	out->lockAcquires    = __atomic_load_n(&fLockAcquires, __ATOMIC_ACQUIRE);
	out->lockContentions = __atomic_load_n(&fLockContentions, __ATOMIC_ACQUIRE);
	out->lockTimeouts    = __atomic_load_n(&fLockTimeouts, __ATOMIC_ACQUIRE);
	IOLockUnlock(fStateLock);
	return kIOReturnSuccess;
}

void
IOQcomTcsrMutex::shutdown(void)
{
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	__atomic_store_n(&fReady, false, __ATOMIC_RELEASE);
	IOSimpleLock *glock = tcsrGlobalLock();
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gTcsrController == this) gTcsrController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
}

void
IOQcomTcsrMutex::releaseResources(void)
{
	if (fBase) {
		ml_io_unmap(fBase, (vm_size_t)fRegSize);
		fBase = 0;
	}
	if (fProvider) {
		fProvider->release();
		fProvider = NULL;
	}
	for (uint32_t i = 0u; i < kIOQcomTcsrMutexNumLocks; ++i) {
		if (fSlotLocks[i]) {
			IOLockFree(fSlotLocks[i]);
			fSlotLocks[i] = NULL;
		}
	}
	if (fStateLock) {
		IOLockFree(fStateLock);
		fStateLock = NULL;
	}
}

bool
IOQcomTcsrMutex::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomTcsrMutex::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomTcsrMutex::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
