/*
 * Qualcomm SM8150 APCS HMSS Global IPC Doorbell IOService (H2a).
 */
#include "IOQcomAPCS.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static bool
apcsReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
apcsReadReg0(IOService *provider, uint64_t *paOut, uint64_t *sizeOut)
{
	if (!provider || !paOut || !sizeOut) return false;
	IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0);
	if (!mem) return false;
	*paOut   = (uint64_t)mem->getPhysicalAddress();
	*sizeOut = (uint64_t)mem->getLength();
	return (*paOut != 0ULL && *sizeOut != 0ULL);
}

static IOSimpleLock *
apcsGlobalLock(void)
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

static IOQcomAPCS *gApcsController = NULL;

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomAPCS, IOService);

IOQcomAPCS *
IOQcomAPCS::copyController(void)
{
	IOSimpleLock *glock = apcsGlobalLock();
	if (!glock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	IOQcomAPCS *ctrl = gApcsController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	return ctrl;
}

void
IOQcomAPCS::writeIpc32(uint32_t val) const
{
#if defined(__aarch64__)
	/* Ensure prior SMEM / MSGRAM payload stores are visible before ringing. */
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(fBase + fIpcOffset) = val;
	__asm__ volatile("dsb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
	*(volatile uint32_t *)(fBase + fIpcOffset) = val;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

bool
IOQcomAPCS::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fProvider = NULL;
	fMap = NULL;
	fBasePa = 0ULL;
	fRegSize = 0ULL;
	fBase = 0;
	fIpcOffset = kIOQcomApcsDefaultIpcOffset;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fTotalRings = 0ULL;
	fLastMask = 0u;
	memset(fBitRings, 0, sizeof(fBitRings));
	return true;
}

bool
IOQcomAPCS::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!apcsReadU32Prop(provider, "sweet,apcs-abi", &abi) || abi != kIOQcomApcsAbiVersion) {
		SWEET_LOG_ERROR("SWEET APCS: planID=H2 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t enabled = 1u;
	(void)PE_parse_boot_argn("sweetapcs", &enabled, sizeof(enabled));
	if (enabled == 0u) {
		SWEET_LOG_INFO("SWEET APCS: planID=H2 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t basePa = 0ULL, regSize = 0ULL;
	if (!apcsReadReg0(provider, &basePa, &regSize) || regSize < 0x10u) {
		SWEET_LOG_ERROR("SWEET APCS: planID=H2 phase=start result=%d detail=invalid-reg\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t ipcOff = kIOQcomApcsDefaultIpcOffset;
	(void)apcsReadU32Prop(provider, "sweet,apcs-ipc-offset", &ipcOff);
	if ((ipcOff & 3u) != 0u || (uint64_t)ipcOff + sizeof(uint32_t) > regSize) {
		SWEET_LOG_ERROR("SWEET APCS: planID=H2 phase=start result=%d detail=invalid-ipc-off off=%#x\n",
		    kIOReturnBadArgument, ipcOff);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOSimpleLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = apcsGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gApcsController != NULL);
	if (!taken) gApcsController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET APCS: planID=H2 phase=start result=%d detail=already-owned\n",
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
		if (gApcsController == this) gApcsController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		SWEET_LOG_ERROR("SWEET APCS: planID=H2 phase=start result=%d detail=map-failed pa=%#llx\n",
		    kIOReturnNoMemory, (unsigned long long)basePa);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	provider->retain();
	fProvider  = provider;
	fMap       = map;
	fBasePa    = basePa;
	fRegSize   = regSize;
	fBase      = (vm_offset_t)map->getVirtualAddress();
	fIpcOffset = ipcOff;

	saved = IOSimpleLockLockDisableInterrupt(fLock);
	fReady = true;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);

	/* Strictly 0 MMIO writes at start(): IPC register is write-1-to-ring. */
	SWEET_LOG_INFO(
	    "SWEET APCS: planID=H2 phase=start result=0 base=%#llx size=%#llx ipc-off=%#x bits=%u writes=0\n",
	    (unsigned long long)fBasePa, (unsigned long long)fRegSize, fIpcOffset, kIOQcomApcsMaxBits);

	setProperty("SweetApcsABI", (unsigned long long)kIOQcomApcsAbiVersion, 32);
	setProperty("SweetApcsIpcOffset", (unsigned long long)fIpcOffset, 32);
	registerService();
	return true;
}

IOReturn
IOQcomAPCS::ringBit(uint32_t bit)
{
	if (bit >= kIOQcomApcsMaxBits) return kIOReturnBadArgument;
	return ringMask(1u << bit);
}

IOReturn
IOQcomAPCS::ringMask(uint32_t mask)
{
	if (mask == 0u) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	writeIpc32(mask);
	fTotalRings++;
	fLastMask = mask;
	uint32_t m = mask;
	while (m != 0u) {
		uint32_t b = (uint32_t)__builtin_ctz(m);
		m &= ~(1u << b);
		fBitRings[b]++;
	}
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomAPCS::copySnapshot(IOQcomApcsSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	out->ready      = fReady && !fStopping;
	out->basePa     = fBasePa;
	out->regSize    = fRegSize;
	out->ipcOffset  = fIpcOffset;
	out->totalRings = fTotalRings;
	out->lastMask   = fLastMask;
	memcpy(out->bitRings, fBitRings, sizeof(out->bitRings));
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

void
IOQcomAPCS::shutdown(void)
{
	if (fLock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
		fStopping = true;
		fReady = false;
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	}
	IOSimpleLock *glock = apcsGlobalLock();
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gApcsController == this) gApcsController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
}

void
IOQcomAPCS::releaseResources(void)
{
	if (fMap) {
		fMap->release();
		fMap = NULL;
	}
	fBase = 0;
	if (fProvider) {
		fProvider->release();
		fProvider = NULL;
	}
	if (fLock) {
		IOSimpleLockFree(fLock);
		fLock = NULL;
	}
}

bool
IOQcomAPCS::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomAPCS::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomAPCS::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
