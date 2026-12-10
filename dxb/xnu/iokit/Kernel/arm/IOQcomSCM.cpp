/*
 * Qualcomm SM8150 TrustZone SCM (Secure Channel Manager) IOService (H0).
 */
#include "IOQcomSCM.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

namespace {

/* Layout inside the 4 KiB contiguous DMA page (all regions 64B cacheline aligned). */
constexpr uint32_t kScmDmaPageSize     = 4096u;
constexpr uint32_t kScmExtArgsOff      = 0x000u; /* 7 x uint64_t = 56 B */
constexpr uint32_t kScmAssignMemOff    = 0x100u; /* struct { u64 addr; u64 size; } */
constexpr uint32_t kScmAssignSrcOff    = 0x200u; /* up to 32 x uint32_t = 128 B */
constexpr uint32_t kScmAssignDstOff    = 0x300u; /* up to 16 x { u32 vmid; u32 perm; u64 ctx; u32 ctx_sz; } */
constexpr uint32_t kScmMaxAssignDst    = 8u;

struct ScmMemProtRegion {
	uint64_t addr;
	uint64_t size;
};

struct ScmMemProtDest {
	uint32_t vmid;
	uint32_t perm;
	uint64_t ctx;
	uint32_t ctxSize;
	uint32_t unused;
};
static_assert(sizeof(ScmMemProtRegion) == 16u, "ScmMemProtRegion size mismatch");
static_assert(sizeof(ScmMemProtDest) == 24u, "ScmMemProtDest size mismatch");

static inline uint32_t
scmFnId(uint32_t svc, uint32_t cmd)
{
	return ((svc & 0xffu) << 8) | (cmd & 0xffu);
}

static inline void
scmBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static bool
scmReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static IOSimpleLock *
scmGlobalLock(void)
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

static IOQcomSCM *gScmController = NULL;

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomSCM, IOService);

IOQcomSCM *
IOQcomSCM::copyController(void)
{
	IOSimpleLock *glock = scmGlobalLock();
	if (!glock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	IOQcomSCM *ctrl = gScmController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	return ctrl;
}

void
IOQcomSCM::rawSmc(uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3,
    uint64_t x4, uint64_t x5, uint64_t x6, IOQcomScmRes *resOut, uint64_t *a6Out)
{
#if defined(__aarch64__)
	register uint64_t r0 __asm__("x0") = x0;
	register uint64_t r1 __asm__("x1") = x1;
	register uint64_t r2 __asm__("x2") = x2;
	register uint64_t r3 __asm__("x3") = x3;
	register uint64_t r4 __asm__("x4") = x4;
	register uint64_t r5 __asm__("x5") = x5;
	register uint64_t r6 __asm__("x6") = x6;
	register uint64_t r7 __asm__("x7") = 0ULL;
	__asm__ volatile("smc #0"
	    : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
	    :
	    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	if (resOut) {
		resOut->a0 = r0;
		resOut->a1 = r1;
		resOut->a2 = r2;
		resOut->a3 = r3;
	}
	if (a6Out) {
		*a6Out = r6;
	}
#else
	(void)x0; (void)x1; (void)x2; (void)x3; (void)x4; (void)x5; (void)x6;
	if (resOut) {
		resOut->a0 = (uint64_t)kIOQcomScmErrOpNotSupp;
		resOut->a1 = 0ULL;
		resOut->a2 = 0ULL;
		resOut->a3 = 0ULL;
	}
	if (a6Out) *a6Out = 0ULL;
#endif
}

IOReturn
IOQcomSCM::remapScmError(int64_t scmErr)
{
	switch (scmErr) {
	case kIOQcomScmOk:          return kIOReturnSuccess;
	case kIOQcomScmErrGeneric:  return kIOReturnIOError;
	case kIOQcomScmErrInvalArg:
	case kIOQcomScmErrInvalAddr:return kIOReturnBadArgument;
	case kIOQcomScmErrOpNotSupp:return kIOReturnUnsupported;
	case kIOQcomScmErrNoMem:    return kIOReturnNoMemory;
	case kIOQcomScmErrV2Ebusy:  return kIOReturnBusy;
	default:                    return kIOReturnError;
	}
}

bool
IOQcomSCM::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fAssignLock = NULL;
	fProvider = NULL;
	fDmaMem = NULL;
	fDmaVa = 0;
	fDmaPa = 0ULL;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fSmc64 = false;
	fAvailMask = 0u;
	fPasMask = 0u;
	fCallCount = 0ULL;
	fInterruptedCount = 0ULL;
	fEbusyCount = 0ULL;
	fIndirectCount = 0ULL;
	fErrorCount = 0ULL;
	return true;
}

bool
IOQcomSCM::probeConventionLocked(void)
{
	uint32_t fn = scmFnId(kIOQcomScmSvcInfo, kIOQcomScmCmdIsCallAvail);
	uint64_t cmd = (uint64_t)(kIOQcomScmSmc64FastPrefix | fn);
	uint64_t queryFn = (uint64_t)(kIOQcomScmSmc64StdPrefix | fn);
	uint64_t arginfo = (uint64_t)IOQcomScmMakeArgInfo(1u);
	IOQcomScmRes res;
	memset(&res, 0, sizeof(res));
	uint64_t a6 = 0ULL;
	rawSmc(cmd, arginfo, queryFn, 0ULL, 0ULL, 0ULL, 0ULL, &res, &a6);
	fCallCount++;
	if (res.a0 == 0ULL && res.a1 != 0ULL) {
		fSmc64 = true;
		return true;
	}
	fSmc64 = false;
	return false;
}

bool
IOQcomSCM::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!scmReadU32Prop(provider, "sweet,scm-abi", &abi) || abi != kIOQcomScmAbiVersion) {
		SWEET_LOG_ERROR("SWEET SCM: planID=H0 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t enabled = 1u;
	(void)PE_parse_boot_argn("sweetscm", &enabled, sizeof(enabled));
	if (enabled == 0u) {
		SWEET_LOG_INFO("SWEET SCM: planID=H0 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOLockAlloc();
	fAssignLock = IOLockAlloc();
	if (!fLock || !fAssignLock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = scmGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gScmController != NULL);
	if (!taken) gScmController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET SCM: planID=H0 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* Allocate 4 KiB physically contiguous buffer (<4 GiB safe for TZ) for >4 args & assignMem. */
	IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
	    (mach_vm_size_t)kScmDmaPageSize, 0xffffffffULL);
	if (!bmd || !bmd->getBytesNoCopy() || bmd->getLength() < kScmDmaPageSize ||
	    bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		if (bmd) bmd->release();
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gScmController == this) gScmController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		SWEET_LOG_ERROR("SWEET SCM: planID=H0 phase=start result=%d detail=dma-alloc-failed\n",
		    kIOReturnNoMemory);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	IOByteCount segLen = 0u;
	IOPhysicalAddress segPa = bmd->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	if (!segPa || segLen < kScmDmaPageSize || (segPa & 0x3full) != 0ULL) {
		bmd->complete(kIODirectionInOut);
		bmd->release();
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gScmController == this) gScmController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fDmaMem = bmd;
	fDmaVa  = (vm_offset_t)bmd->getBytesNoCopy();
	fDmaPa  = (uint64_t)segPa;
	memset((void *)fDmaVa, 0, kScmDmaPageSize);

	provider->retain();
	fProvider = provider;

	IOLockLock(fLock);
	fReady = true;
	(void)probeConventionLocked();
	IOLockUnlock(fLock);

	/* Purely read-only TZ capability probe (zero state mutation). */
	runReadOnlyBootProbe();

	setProperty("SweetScmABI", (unsigned long long)kIOQcomScmAbiVersion, 32);
	setProperty("SweetScm64", fSmc64 ? kOSBooleanTrue : kOSBooleanFalse);
	registerService();
	return true;
}

void
IOQcomSCM::runReadOnlyBootProbe(void)
{
	static const struct { uint32_t svc; uint32_t cmd; } kCalls[6] = {
		{ kIOQcomScmSvcPil, kIOQcomScmCmdPasInitImage },
		{ kIOQcomScmSvcPil, kIOQcomScmCmdPasMemSetup },
		{ kIOQcomScmSvcPil, kIOQcomScmCmdPasAuthAndReset },
		{ kIOQcomScmSvcPil, kIOQcomScmCmdPasShutdown },
		{ kIOQcomScmSvcPil, kIOQcomScmCmdPasIsSupported },
		{ kIOQcomScmSvcMp,  kIOQcomScmCmdAssignMem },
	};
	uint32_t availMask = 0u;
	for (uint32_t i = 0u; i < 6u; ++i) {
		bool avail = false;
		if (isCallAvailable(kCalls[i].svc, kCalls[i].cmd, &avail) == kIOReturnSuccess && avail) {
			availMask |= (1u << i);
		}
	}

	static const uint32_t kPasIds[7] = {
		kIOQcomPasAdsp, kIOQcomPasMpss, kIOQcomPasVenus,
		kIOQcomPasSlpi, kIOQcomPasZap,  kIOQcomPasIpa, kIOQcomPasCdsp,
	};
	uint32_t pasMask = 0u;
	unsigned pasOk[7] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u };
	for (uint32_t i = 0u; i < 7u; ++i) {
		bool sup = false;
		if (pasIsSupported(kPasIds[i], &sup) == kIOReturnSuccess && sup) {
			pasMask |= (1u << i);
			pasOk[i] = 1u;
		}
	}

	/* Record raw STD vs FAST return tuple for PAS=1 (ADSP) to document SM8150 TZ 0x0207 quirk. */
	IOQcomScmDesc p1Desc;
	memset(&p1Desc, 0, sizeof(p1Desc));
	p1Desc.arginfo = IOQcomScmMakeArgInfo(1u, kIOQcomScmArgVal);
	p1Desc.args[0] = (uint64_t)kIOQcomPasAdsp;
	IOQcomScmRes p1Std, p1Fast;
	memset(&p1Std, 0, sizeof(p1Std));
	memset(&p1Fast, 0, sizeof(p1Fast));
	(void)call(kIOQcomScmSvcPil, kIOQcomScmCmdPasIsSupported, &p1Desc, &p1Std);
	{
		uint64_t fastCmd = (uint64_t)(kIOQcomScmSmc64FastPrefix |
		    scmFnId(kIOQcomScmSvcPil, kIOQcomScmCmdPasIsSupported));
		uint64_t a6 = 0ULL;
		IOLockLock(fLock);
		rawSmc(fastCmd, (uint64_t)p1Desc.arginfo, p1Desc.args[0], 0ULL, 0ULL, 0ULL, 0ULL, &p1Fast, &a6);
		fCallCount++;
		IOLockUnlock(fLock);
	}

	IOLockLock(fLock);
	fAvailMask = availMask;
	fPasMask   = pasMask;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET SCM: planID=H0 phase=probe result=0 smc64=%u avail=%#x pas=%#x(a=%u m=%u v=%u s=%u z=%u i=%u c=%u) p1=s(%lld,%#llx)/f(%lld,%#llx) dma=%#llx writes=0\n",
	    fSmc64 ? 1u : 0u, availMask, pasMask,
	    pasOk[0], pasOk[1], pasOk[2], pasOk[3], pasOk[4], pasOk[5], pasOk[6],
	    (long long)(int64_t)p1Std.a0, (unsigned long long)p1Std.a1,
	    (long long)(int64_t)p1Fast.a0, (unsigned long long)p1Fast.a1,
	    (unsigned long long)fDmaPa);
}

IOReturn
IOQcomSCM::call(uint32_t svcId, uint32_t cmdId, const IOQcomScmDesc *desc,
    IOQcomScmRes *resOut)
{
	if (!desc || !resOut) return kIOReturnBadArgument;
	memset(resOut, 0, sizeof(*resOut));

	uint32_t arglen = desc->arginfo & 0xfu;
	if (arglen > kIOQcomScmMaxArgs) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	uint32_t fn = scmFnId(svcId, cmdId);
	uint32_t ebusyRetries = 0u;
	IOQcomScmRes res;
	memset(&res, 0, sizeof(res));

	for (;;) {
		IOLockLock(fLock);
		if (!fReady || fStopping || !fDmaVa) {
			IOLockUnlock(fLock);
			return kIOReturnNotReady;
		}

		uint64_t x5 = desc->args[kIOQcomScmFirstExtArg];
		if (arglen > kIOQcomScmRegArgs) {
			if (fSmc64) {
				uint64_t *ext64 = (uint64_t *)(fDmaVa + kScmExtArgsOff);
				for (uint32_t i = 0u; i < kIOQcomScmExtArgs; ++i) {
					ext64[i] = desc->args[i + kIOQcomScmFirstExtArg];
				}
			} else {
				uint32_t *ext32 = (uint32_t *)(fDmaVa + kScmExtArgsOff);
				for (uint32_t i = 0u; i < kIOQcomScmExtArgs; ++i) {
					ext32[i] = (uint32_t)desc->args[i + kIOQcomScmFirstExtArg];
				}
			}
			FlushPoC_DcacheRegion(fDmaVa + kScmExtArgsOff, kIOQcomScmExtArgs * sizeof(uint64_t));
			scmBarrier();
			x5 = fDmaPa + kScmExtArgsOff;
			fIndirectCount++;
		}

		uint64_t cmd = (uint64_t)((fSmc64 ? kIOQcomScmSmc64StdPrefix : kIOQcomScmSmc32StdPrefix) | fn);
		uint64_t sessionA6 = 0ULL;
		uint32_t intRetries = 0u;
		do {
			rawSmc(cmd, (uint64_t)desc->arginfo, desc->args[0], desc->args[1],
			    desc->args[2], x5, sessionA6, &res, &sessionA6);
			fCallCount++;
			if ((int64_t)res.a0 == kIOQcomScmInterrupted) {
				fInterruptedCount++;
				cmd = (uint64_t)kIOQcomScmInterrupted;
				if (++intRetries > kIOQcomScmMaxInterruptRetry) {
					res.a0 = (uint64_t)kIOQcomScmErrV2Ebusy;
					break;
				}
			}
		} while ((int64_t)res.a0 == kIOQcomScmInterrupted);

		if ((int64_t)res.a0 == kIOQcomScmErrV2Ebusy) {
			fEbusyCount++;
		}
		bool retryBusy = ((int64_t)res.a0 == kIOQcomScmErrV2Ebusy &&
		                  ebusyRetries++ < kIOQcomScmEbusyMaxRetry);
		if (!retryBusy && (int64_t)res.a0 < 0) {
			fErrorCount++;
		}
		IOLockUnlock(fLock);

		if (!retryBusy) break;
		IOSleep(kIOQcomScmEbusyWaitMs);
	}

	*resOut = res;
	if ((int64_t)res.a0 < 0) {
		return remapScmError((int64_t)res.a0);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomSCM::isCallAvailable(uint32_t svcId, uint32_t cmdId, bool *availOut)
{
	if (!availOut) return kIOReturnBadArgument;
	*availOut = false;

	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(1u, kIOQcomScmArgVal);
	desc.args[0] = (uint64_t)(scmFnId(svcId, cmdId) |
	    (kIOQcomScmOwnerSip << kIOQcomScmOwnerSipShift));

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcInfo, kIOQcomScmCmdIsCallAvail, &desc, &res);
	if (rc != kIOReturnSuccess) return rc;
	*availOut = (res.a1 != 0ULL);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSCM::pasIsSupported(uint32_t pasId, bool *supportedOut)
{
	if (!supportedOut) return kIOReturnBadArgument;
	*supportedOut = false;

	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(1u, kIOQcomScmArgVal);
	desc.args[0] = (uint64_t)pasId;

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcPil, kIOQcomScmCmdPasIsSupported, &desc, &res);
	if (rc != kIOReturnSuccess) return rc;
	*supportedOut = (res.a1 != 0ULL);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSCM::pasInitImage(uint32_t pasId, uint64_t metadataPhys)
{
	if (metadataPhys == 0ULL) return kIOReturnBadArgument;
	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(2u, kIOQcomScmArgVal, kIOQcomScmArgRw);
	desc.args[0] = (uint64_t)pasId;
	desc.args[1] = metadataPhys;

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcPil, kIOQcomScmCmdPasInitImage, &desc, &res);
	if (rc != kIOReturnSuccess) return rc;
	return (res.a1 == 0ULL) ? kIOReturnSuccess : remapScmError((int64_t)res.a1);
}

IOReturn
IOQcomSCM::pasMemSetup(uint32_t pasId, uint64_t addr, uint64_t size)
{
	if (addr == 0ULL || size == 0ULL) return kIOReturnBadArgument;
	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(3u, kIOQcomScmArgVal, kIOQcomScmArgVal, kIOQcomScmArgVal);
	desc.args[0] = (uint64_t)pasId;
	desc.args[1] = addr;
	desc.args[2] = size;

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcPil, kIOQcomScmCmdPasMemSetup, &desc, &res);
	if (rc != kIOReturnSuccess) return rc;
	return (res.a1 == 0ULL) ? kIOReturnSuccess : remapScmError((int64_t)res.a1);
}

IOReturn
IOQcomSCM::pasAuthAndReset(uint32_t pasId)
{
	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(1u, kIOQcomScmArgVal);
	desc.args[0] = (uint64_t)pasId;

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcPil, kIOQcomScmCmdPasAuthAndReset, &desc, &res);
	if (rc != kIOReturnSuccess) return rc;
	return (res.a1 == 0ULL) ? kIOReturnSuccess : remapScmError((int64_t)res.a1);
}

IOReturn
IOQcomSCM::pasShutdown(uint32_t pasId)
{
	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(1u, kIOQcomScmArgVal);
	desc.args[0] = (uint64_t)pasId;

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcPil, kIOQcomScmCmdPasShutdown, &desc, &res);
	if (rc != kIOReturnSuccess) return rc;
	return (res.a1 == 0ULL) ? kIOReturnSuccess : remapScmError((int64_t)res.a1);
}

IOReturn
IOQcomSCM::pasMssReset(bool reset)
{
	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(2u, kIOQcomScmArgVal, kIOQcomScmArgVal);
	desc.args[0] = reset ? 1ULL : 0ULL;
	desc.args[1] = 0ULL;

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcPil, kIOQcomScmCmdPasMssReset, &desc, &res);
	if (rc != kIOReturnSuccess) return rc;
	return (res.a1 == 0ULL) ? kIOReturnSuccess : remapScmError((int64_t)res.a1);
}

IOReturn
IOQcomSCM::assignMem(uint64_t memPhys, uint64_t memSize, uint32_t srcVmMask,
    const IOQcomScmVmPerm *dstVms, uint32_t dstCount)
{
	if (memPhys == 0ULL || memSize == 0ULL || srcVmMask == 0u ||
	    !dstVms || dstCount == 0u || dstCount > kScmMaxAssignDst) {
		return kIOReturnBadArgument;
	}
	if (!fLock || !fAssignLock) return kIOReturnNotReady;

	/* Hold fAssignLock across preparation + call() so assignMem sub-buffers stay exclusive. */
	IOLockLock(fAssignLock);
	IOLockLock(fLock);
	if (!fReady || fStopping || !fDmaVa) {
		IOLockUnlock(fLock);
		IOLockUnlock(fAssignLock);
		return kIOReturnNotReady;
	}

	ScmMemProtRegion *reg = (ScmMemProtRegion *)(fDmaVa + kScmAssignMemOff);
	reg->addr = memPhys;
	reg->size = memSize;

	uint32_t *srcList = (uint32_t *)(fDmaVa + kScmAssignSrcOff);
	uint32_t srcCount = 0u;
	uint32_t mask = srcVmMask;
	while (mask != 0u) {
		uint32_t bit = (uint32_t)__builtin_ctz(mask);
		srcList[srcCount++] = bit;
		mask &= ~(1u << bit);
	}

	ScmMemProtDest *dstList = (ScmMemProtDest *)(fDmaVa + kScmAssignDstOff);
	for (uint32_t i = 0u; i < dstCount; ++i) {
		dstList[i].vmid    = dstVms[i].vmid;
		dstList[i].perm    = dstVms[i].perm;
		dstList[i].ctx     = 0ULL;
		dstList[i].ctxSize = 0u;
		dstList[i].unused  = 0u;
	}

	FlushPoC_DcacheRegion(fDmaVa + kScmAssignMemOff,
	    (kScmAssignDstOff - kScmAssignMemOff) + dstCount * sizeof(ScmMemProtDest));
	scmBarrier();

	IOQcomScmDesc desc;
	memset(&desc, 0, sizeof(desc));
	desc.arginfo = IOQcomScmMakeArgInfo(7u,
	    kIOQcomScmArgRo, kIOQcomScmArgVal,
	    kIOQcomScmArgRo, kIOQcomScmArgVal,
	    kIOQcomScmArgRo, kIOQcomScmArgVal,
	    kIOQcomScmArgVal);
	desc.args[0] = fDmaPa + kScmAssignMemOff;
	desc.args[1] = sizeof(ScmMemProtRegion);
	desc.args[2] = fDmaPa + kScmAssignSrcOff;
	desc.args[3] = (uint64_t)srcCount * sizeof(uint32_t);
	desc.args[4] = fDmaPa + kScmAssignDstOff;
	desc.args[5] = (uint64_t)dstCount * sizeof(ScmMemProtDest);
	desc.args[6] = 0ULL;
	IOLockUnlock(fLock);

	IOQcomScmRes res;
	IOReturn rc = call(kIOQcomScmSvcMp, kIOQcomScmCmdAssignMem, &desc, &res);
	IOLockUnlock(fAssignLock);
	if (rc != kIOReturnSuccess) return rc;
	return (res.a1 == 0ULL) ? kIOReturnSuccess : remapScmError((int64_t)res.a1);
}

IOReturn
IOQcomSCM::copySnapshot(IOQcomScmSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	out->ready            = fReady && !fStopping;
	out->smc64            = fSmc64;
	out->availMask        = fAvailMask;
	out->pasMask          = fPasMask;
	out->callCount        = fCallCount;
	out->interruptedCount = fInterruptedCount;
	out->ebusyCount       = fEbusyCount;
	out->indirectCount    = fIndirectCount;
	out->errorCount       = fErrorCount;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomSCM::shutdown(void)
{
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady = false;
		IOLockUnlock(fLock);
	}
	IOSimpleLock *glock = scmGlobalLock();
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gScmController == this) gScmController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
}

void
IOQcomSCM::releaseResources(void)
{
	if (fDmaMem) {
		fDmaMem->complete(kIODirectionInOut);
		fDmaMem->release();
		fDmaMem = NULL;
	}
	fDmaVa = 0;
	fDmaPa = 0ULL;
	if (fProvider) {
		fProvider->release();
		fProvider = NULL;
	}
	if (fAssignLock) {
		IOLockFree(fAssignLock);
		fAssignLock = NULL;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
}

bool
IOQcomSCM::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomSCM::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomSCM::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
