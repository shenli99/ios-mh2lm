/*
 * Qualcomm SM8150 V2 Adreno 640 UserClient (IOQcomAdrenoUserClient),
 * HakiosGPU IOKit service wrapper, and IOAcceleratorES ("sgx") Metal discovery service (G3).
 */
#include "IOQcomAdrenoUserClient.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomAdreno640.h"
#include <IOKit/IOLib.h>
#include <string.h>

#if !defined(SWEET_GPU_HOST_TEST)
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <sys/systm.h>
#include "IOQcomIommuDomain.h"
#include "SweetSurface.h"
#else
#include <stdio.h>
/* Minimal constants when compiled standalone in host ASan/UBSan test. */
#ifndef kIOQcomIommuProtRead
enum : uint32_t {
	kIOQcomIommuProtRead     = (1u << 0),
	kIOQcomIommuProtWrite    = (1u << 1),
	kIOQcomIommuProtExec     = (1u << 5),
};
#endif
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static inline uint64_t
gpuAlign4k(uint64_t n)
{
	return (n + (kQcomGpuVaPageSize - 1ULL)) & ~(kQcomGpuVaPageSize - 1ULL);
}

static inline uint64_t
gpuTimespecToNs(const QcomGpuTimespec &ts)
{
	if (ts.tv_sec < 0 || ts.tv_nsec < 0) return 0ULL;
	uint64_t sec = (uint64_t)ts.tv_sec;
	if (sec > 18000000000ULL) sec = 18000000000ULL;
	return sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ============================================================================
 * HakiosGPU & IOAcceleratorES thin discovery services
 * ============================================================================ */

OSDefineMetaClassAndStructors(HakiosGPU, IOService);

bool
HakiosGPU::initWithGpu(IOQcomAdreno640 *gpu)
{
	if (!gpu || !IOService::init(NULL)) return false;
	fGpu = gpu;
	fGpu->retain();
	setName("HakiosGPU");
	setProperty("IOUserClientClass", "IOQcomAdrenoUserClient");
	return true;
}

void
HakiosGPU::stop(IOService *provider)
{
	IOService::stop(provider);
}

void
HakiosGPU::free(void)
{
	if (fGpu) {
		fGpu->release();
		fGpu = NULL;
	}
	IOService::free();
}

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

bool
IOAcceleratorES::initForAdreno(bool enableMetalPlugin)
{
	if (!IOService::init(NULL)) return false;
	setName("sgx");
	if (enableMetalPlugin) {
		setProperty("MetalPluginName", "HakiosMetal");
		setProperty("MetalPluginClassName", "HakiosMetalDevice");
	}
	return true;
}

void
IOAcceleratorES::free(void)
{
	IOService::free();
}

/* ============================================================================
 * IOQcomAdrenoUserClient
 * ============================================================================ */

OSDefineMetaClassAndStructors(IOQcomAdrenoUserClient, IOUserClient);

bool
IOQcomAdrenoUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	(void)securityID; (void)type;
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
	fTask            = owningTask;
	fGpu             = NULL;
	fLock            = NULL;
	fBuffers         = NULL;
	fLeft            = NULL;
	fNextHandleIdx   = 0u;
	fLeftCount       = 0u;
	fLeakedCount     = 0u;
	fEnomemLogs      = 0u;
	fNextQueueId     = 0u;
	fLastFence       = 0u;
	fUsedQuotaBytes  = 0ULL;
	fRuntimeAcquired = false;
	fClosed          = false;
	return true;
}

bool
IOQcomAdrenoUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) return false;

	HakiosGPU *svc = OSDynamicCast(HakiosGPU, provider);
	if (svc && svc->gpu()) {
		fGpu = svc->gpu();
	} else {
		fGpu = OSDynamicCast(IOQcomAdreno640, provider);
	}
	if (!fGpu) return false;
	fGpu->retain();

	fLock = IOLockAlloc();
	fBuffers = (QcomGpuBoSlot *)IOMallocData(kQcomGpuClientMaxBuffers * sizeof(QcomGpuBoSlot));
	fLeft    = (QcomGpuBoSlot *)IOMallocData(kQcomGpuClientMaxLeft * sizeof(QcomGpuBoSlot));
	if (!fLock || !fBuffers || !fLeft) {
		releaseAllBuffers();
		return false;
	}
	memset(fBuffers, 0, kQcomGpuClientMaxBuffers * sizeof(QcomGpuBoSlot));
	memset(fLeft,    0, kQcomGpuClientMaxLeft * sizeof(QcomGpuBoSlot));

	IOReturn rc = fGpu->acquireRuntime();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G3 phase=uc-acquire result=%d\n", rc);
		return false;
	}
	fRuntimeAcquired = true;
	return true;
}

IOReturn
IOQcomAdrenoUserClient::clientClose(void)
{
	releaseAllBuffers();
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOQcomAdrenoUserClient::stop(IOService *provider)
{
	releaseAllBuffers();
	IOUserClient::stop(provider);
}

void
IOQcomAdrenoUserClient::free(void)
{
	releaseAllBuffers();
	if (fBuffers) {
		IOFreeData(fBuffers, kQcomGpuClientMaxBuffers * sizeof(QcomGpuBoSlot));
		fBuffers = NULL;
	}
	if (fLeft) {
		IOFreeData(fLeft, kQcomGpuClientMaxLeft * sizeof(QcomGpuBoSlot));
		fLeft = NULL;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	if (fGpu) {
		fGpu->release();
		fGpu = NULL;
	}
	IOUserClient::free();
}

/* ---- Platform Virtual Hooks ---- */

IOReturn
IOQcomAdrenoUserClient::hwCopyIn(uint64_t userAddr, void *dst, size_t len)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!userAddr || !dst || len == 0u) return kIOReturnBadArgument;
	return (copyin((user_addr_t)userAddr, dst, len) == 0) ? kIOReturnSuccess : kIOReturnVMError;
#else
	if (!userAddr || !dst || len == 0u) return kIOReturnBadArgument;
	memcpy(dst, (const void *)(uintptr_t)userAddr, len);
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomAdrenoUserClient::hwCopyOut(const void *src, uint64_t userAddr, size_t len)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!src || !userAddr || len == 0u) return kIOReturnBadArgument;
	return (copyout(src, (user_addr_t)userAddr, len) == 0) ? kIOReturnSuccess : kIOReturnVMError;
#else
	if (!src || !userAddr || len == 0u) return kIOReturnBadArgument;
	memcpy((void *)(uintptr_t)userAddr, src, len);
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomAdrenoUserClient::hwAllocGemBuffer(uint64_t size, uint32_t flags,
    IOMemoryDescriptor **descOut, void **cpuVaOut)
{
	if (!descOut || !cpuVaOut) return kIOReturnBadArgument;
	*descOut  = NULL;
	*cpuVaOut = NULL;
#if !defined(SWEET_GPU_HOST_TEST)
	IOOptionBits cacheOpt = ((flags & kMsmBoCachedCoherent) != 0u)
	    ? kIOMapDefaultCache : kIOMapWriteCombineCache;
	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared | cacheOpt,
	    (vm_size_t)size, (vm_size_t)kQcomGpuVaPageSize);
	if (!buf) return kIOReturnNoMemory;
	void *va = buf->getBytesNoCopy();
	if (!va) {
		buf->release();
		return kIOReturnNoMemory;
	}
	memset(va, 0, (size_t)size);
	hwCleanCpuCache(va, (size_t)size);
	*descOut  = buf;
	*cpuVaOut = ((flags & kMsmBoCachedCoherent) != 0u) ? va : NULL;
	return kIOReturnSuccess;
#else
	(void)size; (void)flags;
	return kIOReturnUnsupported;
#endif
}

IOReturn
IOQcomAdrenoUserClient::hwImportHostBuffer(uint64_t userAddr, uint64_t rawSize,
    uint32_t *flagsInOut, IOMemoryDescriptor **descOut, IOMemoryMap **mapOut,
    void **cpuVaOut, uint64_t *descOffsetOut, uint64_t *alignedSizeOut)
{
	if (!flagsInOut || !descOut || !mapOut || !cpuVaOut || !descOffsetOut || !alignedSizeOut) {
		return kIOReturnBadArgument;
	}
	*descOut        = NULL;
	*mapOut         = NULL;
	*cpuVaOut       = NULL;
	*descOffsetOut  = 0ULL;
	*alignedSizeOut = 0ULL;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fTask || userAddr == 0ULL || rawSize == 0ULL || rawSize > kQcomGpuMaxBoBytes) {
		return kIOReturnBadArgument;
	}
	if ((userAddr & (kQcomGpuVaPageSize - 1ULL)) != 0ULL) {
		return kIOReturnBadArgument;
	}
	uint64_t alignedSize = gpuAlign4k(rawSize);
	if (alignedSize == 0ULL || alignedSize > kQcomGpuMaxBoBytes || userAddr + alignedSize < userAddr) {
		return kIOReturnBadArgument;
	}
	uint64_t startPage = trunc_page_64(userAddr);
	uint64_t endPage   = round_page_64(userAddr + alignedSize);
	uint64_t wireLen   = endPage - startPage;
	uint64_t fromOff   = userAddr - startPage;

	bool wantRo = ((*flagsInOut & kMsmBoGpuReadOnly) != 0u);
	IOMemoryDescriptor *desc = NULL;
	IOReturn rc = kIOReturnVMError;
	if (!wantRo) {
		desc = IOMemoryDescriptor::withAddressRange(
		    (mach_vm_address_t)startPage, (mach_vm_size_t)wireLen,
		    kIODirectionInOut, fTask);
		if (desc) {
			rc = desc->prepare(kIODirectionInOut);
			if (rc != kIOReturnSuccess) {
				desc->release();
				desc = NULL;
			}
		}
	}
	if (!desc) {
		desc = IOMemoryDescriptor::withAddressRange(
		    (mach_vm_address_t)startPage, (mach_vm_size_t)wireLen,
		    kIODirectionOut, fTask);
		if (!desc) return kIOReturnNoMemory;
		rc = desc->prepare(kIODirectionOut);
		if (rc != kIOReturnSuccess) {
			desc->release();
			return rc;
		}
		*flagsInOut |= kMsmBoGpuReadOnly;
		wantRo = true;
	}

	IOOptionBits mapOpts = kIOMapAnywhere | (wantRo ? kIOMapReadOnly : 0u);
	IOMemoryMap *kmap = desc->createMappingInTask(kernel_task, 0, mapOpts);
	if (!kmap || !kmap->getVirtualAddress()) {
		if (kmap) kmap->release();
		(void)desc->complete(wantRo ? kIODirectionOut : kIODirectionInOut);
		desc->release();
		return kIOReturnNoMemory;
	}
	uint8_t *va = (uint8_t *)kmap->getVirtualAddress() + fromOff;
	/* Single D-cache clean at import: immutable RO host BOs skip cache flush on every submit (nx789j). */
	hwCleanCpuCache(va, (size_t)rawSize);

	*descOut        = desc;
	*mapOut         = kmap;
	*cpuVaOut       = va;
	*descOffsetOut  = fromOff;
	*alignedSizeOut = alignedSize;
	return kIOReturnSuccess;
#else
	(void)userAddr; (void)rawSize;
	return kIOReturnUnsupported;
#endif
}

IOReturn
IOQcomAdrenoUserClient::hwLookupSurface(uint32_t surfaceId, QcomGpuSurfaceMeta *metaOut)
{
	if (!metaOut) return kIOReturnBadArgument;
	memset(metaOut, 0, sizeof(*metaOut));
#if !defined(SWEET_GPU_HOST_TEST)
	SweetSurface *s = sweet_surface_copy(surfaceId);
	if (!s) return kIOReturnNotFound;
	if (!s->memory || s->allocSize == 0u) {
		s->release();
		return kIOReturnBadArgument;
	}
	metaOut->surfaceOpaque = s;
	metaOut->memory        = s->memory;
	metaOut->kernelVa      = (void *)s->kernelAddress();
	metaOut->allocSize     = s->allocSize;
	metaOut->offset        = s->offset;
	metaOut->rowBytes      = s->bytesPerRow;
	metaOut->width         = s->width;
	metaOut->height        = s->height;
	metaOut->pixelFormat   = s->pixelFormat;
	metaOut->planes        = s->planeCount;
	metaOut->seed          = s->seedValue();
	return kIOReturnSuccess;
#else
	(void)surfaceId;
	return kIOReturnNotFound;
#endif
}

void
IOQcomAdrenoUserClient::hwAttachSurfaceDrawn(void *surfaceOpaque, uint32_t fence)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (surfaceOpaque && fence != 0u) {
		SweetSurface *s = (SweetSurface *)surfaceOpaque;
		__atomic_store_n(&s->drawn, fence, __ATOMIC_RELEASE);
		__atomic_store_n(&s->gpuDirty, 1u, __ATOMIC_RELEASE);
	}
#else
	(void)surfaceOpaque; (void)fence;
#endif
}

uint32_t
IOQcomAdrenoUserClient::hwSurfaceSeed(void *surfaceOpaque)
{
#if !defined(SWEET_GPU_HOST_TEST)
	return surfaceOpaque ? ((SweetSurface *)surfaceOpaque)->seedValue() : 0u;
#else
	(void)surfaceOpaque;
	return 0u;
#endif
}

bool
IOQcomAdrenoUserClient::hwSurfaceTakeCpuDirty(void *surfaceOpaque, uint32_t *seedOut)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!surfaceOpaque) {
		if (seedOut) *seedOut = 0u;
		return false;
	}
	SweetSurface *s = (SweetSurface *)surfaceOpaque;
	uint32_t dirty = __atomic_exchange_n(&s->cpuDirty, 0u, __ATOMIC_ACQ_REL);
	uint32_t curSeed = s->seedValue();
	if (seedOut) *seedOut = curSeed;
	uint32_t cleaned = __atomic_load_n(&s->cleanSeed, __ATOMIC_ACQUIRE);
	return (dirty != 0u) || (curSeed != cleaned);
#else
	if (seedOut) *seedOut = hwSurfaceSeed(surfaceOpaque);
	return false;
#endif
}

void
IOQcomAdrenoUserClient::hwSurfaceMarkCpuClean(void *surfaceOpaque, uint32_t seed)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (surfaceOpaque) {
		SweetSurface *s = (SweetSurface *)surfaceOpaque;
		__atomic_store_n(&s->cleanSeed, seed, __ATOMIC_RELEASE);
	}
#else
	(void)surfaceOpaque; (void)seed;
#endif
}

void
IOQcomAdrenoUserClient::hwReleaseSurface(void *surfaceOpaque)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (surfaceOpaque) {
		((SweetSurface *)surfaceOpaque)->release();
	}
#else
	(void)surfaceOpaque;
#endif
}

void
IOQcomAdrenoUserClient::hwCleanCpuCache(const void *va, size_t len)
{
	/* Use dc civac (clean + invalidate) so non-coherent Adreno 640 writes in DRAM
	 * are never masked by stale resident ARM64 CPU D-cache lines on later reads. */
	if (fGpu && va && len > 0u) {
		fGpu->hwInvalidateDmaRange(va, len);
	}
}

uint64_t
IOQcomAdrenoUserClient::hwNowContinuousNs(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
	return ns;
#else
	return 1000000000ULL;
#endif
}

/* ---- Internal Buffer & Deferred-Free Helpers ---- */

void
IOQcomAdrenoUserClient::logAllocFailLocked(const char *op, const char *reason,
    uint64_t reqBytes, IOReturn rc)
{
	if (fEnomemLogs >= 8u) return;
	fEnomemLogs++;
	uint32_t active = 0u;
	if (fBuffers) {
		for (uint32_t i = 0u; i < kQcomGpuClientMaxBuffers; ++i) {
			if (fBuffers[i].inUse) active++;
		}
	}
	SWEET_LOG_WARN("SWEET GPU: alloc-fail op=%s why=%s req=%lluKB active=%u/%u left=%u quota=%lluMB/%lluMB rc=0x%x\n",
	    op ? op : "?", reason ? reason : "?",
	    (unsigned long long)(reqBytes >> 10),
	    active, kQcomGpuClientMaxBuffers, fLeftCount,
	    (unsigned long long)(fUsedQuotaBytes >> 20),
	    (unsigned long long)(kQcomGpuClientQuotaBytes >> 20),
	    (unsigned)rc);
}

QcomGpuBoSlot *
IOQcomAdrenoUserClient::lookupBufferLocked(uint32_t handle)
{
	if (!fBuffers || handle == 0u || handle > kQcomGpuClientMaxBuffers) return NULL;
	QcomGpuBoSlot *slot = &fBuffers[handle - 1u];
	return slot->inUse ? slot : NULL;
}

uint32_t
IOQcomAdrenoUserClient::allocHandleSlotLocked(void)
{
	if (!fBuffers) return 0u;
	for (uint32_t n = 0u; n < kQcomGpuClientMaxBuffers; ++n) {
		uint32_t idx = (fNextHandleIdx + n) % kQcomGpuClientMaxBuffers;
		if (!fBuffers[idx].inUse) {
			fNextHandleIdx = (idx + 1u) % kQcomGpuClientMaxBuffers;
			return idx + 1u; /* 1-based handle */
		}
	}
	return 0u;
}

void
IOQcomAdrenoUserClient::destroySlotLocked(QcomGpuBoSlot *slot)
{
	if (!slot || !slot->inUse) return;
	if (slot->iova != 0ULL && slot->mapSize > 0ULL && fGpu) {
		fGpu->unmapUserMemory(slot->iova, slot->mapSize);
	}
	if (slot->countsQuota) {
		if (fUsedQuotaBytes >= slot->size) fUsedQuotaBytes -= slot->size;
		else fUsedQuotaBytes = 0ULL;
	}
#if !defined(SWEET_GPU_HOST_TEST)
	if (slot->kernelMap) {
		slot->kernelMap->release();
	}
	if (slot->memory) {
		if (slot->prepared) {
			IOOptionBits dir = ((slot->flags & kMsmBoGpuReadOnly) != 0u)
			    ? kIODirectionOut : kIODirectionInOut;
			(void)slot->memory->complete(dir);
		}
		slot->memory->release();
	}
#endif
	if (slot->surfaceOpaque) {
		hwReleaseSurface(slot->surfaceOpaque);
	}
	memset(slot, 0, sizeof(*slot));
}

void
IOQcomAdrenoUserClient::reapDeferredLocked(void)
{
	if (!fLeft || fLeftCount == 0u || !fGpu) return;
	uint32_t dst = 0u;
	for (uint32_t i = 0u; i < fLeftCount; ++i) {
		if (fLeft[i].fence == 0u || fGpu->isFenceDone(fLeft[i].fence)) {
			destroySlotLocked(&fLeft[i]);
		} else {
			if (dst != i) {
				fLeft[dst] = fLeft[i];
				memset(&fLeft[i], 0, sizeof(fLeft[i]));
			}
			dst++;
		}
	}
	fLeftCount = dst;
}

void
IOQcomAdrenoUserClient::closeSlotLocked(uint32_t handle)
{
	QcomGpuBoSlot *src = lookupBufferLocked(handle);
	if (!src) return;

	/* Take slot out of fBuffers[] BEFORE unlocking/waiting to prevent double-free races! */
	QcomGpuBoSlot taken = *src;
	memset(src, 0, sizeof(*src));

	reapDeferredLocked();
	if (taken.fence == 0u || !fGpu || fGpu->isFenceDone(taken.fence)) {
		destroySlotLocked(&taken);
		return;
	}

	/* If deferred queue is full, drop lock and wait for oldest deferred fence once. */
	if (fLeftCount >= kQcomGpuClientMaxLeft) {
		uint32_t waitTarget = fLeft[0].fence;
		IOLockUnlock(fLock);
		(void)fGpu->waitFence(waitTarget, kQcomGpuHangTimeoutMs);
		IOLockLock(fLock);
		reapDeferredLocked();
	}

	if (fGpu->isFenceDone(taken.fence)) {
		destroySlotLocked(&taken);
		return;
	}

	if (fLeftCount < kQcomGpuClientMaxLeft) {
		fLeft[fLeftCount++] = taken;
	} else {
		/* GPU is wedged and deferred queue still full: leak BO safely rather than unmap live DMA! */
		fLeakedCount++;
		SWEET_LOG_WARN("SWEET GPU: planID=G3 phase=bo-leak reason=left-full fence=%u iova=0x%llx\n",
		    taken.fence, (unsigned long long)taken.iova);
	}
}

void
IOQcomAdrenoUserClient::releaseAllBuffers(void)
{
	if (!fLock) return;
	IOLockLock(fLock);
	if (fClosed && !fRuntimeAcquired) {
		IOLockUnlock(fLock);
		return;
	}
	fClosed = true;
	uint32_t waitF = fLastFence;
	IOLockUnlock(fLock);

	if (fGpu && waitF != 0u && !fGpu->isFenceDone(waitF)) {
		(void)fGpu->waitFence(waitF, kQcomGpuHangTimeoutMs);
	}

	IOLockLock(fLock);
	if (fBuffers) {
		for (uint32_t h = 1u; h <= kQcomGpuClientMaxBuffers; ++h) {
			if (fBuffers[h - 1u].inUse) {
				closeSlotLocked(h);
			}
		}
	}
	reapDeferredLocked();
	if (fLeftCount > 0u) {
		/* Keep busy BOs mapped/leaked if GPU stayed wedged so rogue DMA never corrupts reused RAM. */
		fLeakedCount += fLeftCount;
		SWEET_LOG_WARN("SWEET GPU: planID=G3 phase=uc-close-leak busy=%u\n", fLeftCount);
		memset(fLeft, 0, kQcomGpuClientMaxLeft * sizeof(QcomGpuBoSlot));
		fLeftCount = 0u;
	}
	bool dropRt = fRuntimeAcquired;
	fRuntimeAcquired = false;
	IOLockUnlock(fLock);

	if (dropRt && fGpu) {
		fGpu->releaseRuntime();
	}
}

/* ---- Selector Handlers ---- */

IOReturn
IOQcomAdrenoUserClient::handleGetParam(QcomGpuParam *req)
{
	if (!fGpu || !req) return kIOReturnBadArgument;
	uint64_t val = 0ULL;
	IOReturn rc = fGpu->getParam(req->param, &val);
	if (rc == kIOReturnSuccess) {
		req->value = val;
	}
	return rc;
}

IOReturn
IOQcomAdrenoUserClient::handleGemNew(QcomGpuGemNew *req)
{
	if (!req || req->size == 0ULL || req->size > kQcomGpuMaxBoBytes) {
		return kIOReturnBadArgument;
	}
	uint64_t alignedSize = gpuAlign4k(req->size);
	if (alignedSize == 0ULL || alignedSize > kQcomGpuMaxBoBytes) {
		return kIOReturnBadArgument;
	}

	IOLockLock(fLock);
	reapDeferredLocked();
	if (fUsedQuotaBytes + alignedSize > kQcomGpuClientQuotaBytes) {
		logAllocFailLocked("gem-new", "quota", alignedSize, kIOReturnNoMemory);
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	uint32_t handle = allocHandleSlotLocked();
	if (handle == 0u) {
		logAllocFailLocked("gem-new", "handles", alignedSize, kIOReturnNoMemory);
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	/* Reserve slot & quota before dropping lock to allocate backing pages. */
	fBuffers[handle - 1u].inUse       = true;
	fBuffers[handle - 1u].size        = alignedSize;
	fBuffers[handle - 1u].countsQuota = true;
	fUsedQuotaBytes                  += alignedSize;
	IOLockUnlock(fLock);

	IOMemoryDescriptor *desc = NULL;
	void *cpuVa = NULL;
	const char *failWhy = "backing";
	IOReturn rc = hwAllocGemBuffer(alignedSize, req->flags, &desc, &cpuVa);
	uint64_t iova = 0ULL;
	if (rc == kIOReturnSuccess) {
		failWhy = "iova";
		uint32_t prot = kIOQcomIommuProtRead | kIOQcomIommuProtExec;
		if ((req->flags & kMsmBoGpuReadOnly) == 0u) prot |= kIOQcomIommuProtWrite;
		rc = fGpu->mapUserMemory(desc, 0ULL, alignedSize, alignedSize, prot, &iova);
	}

	IOLockLock(fLock);
	if (rc != kIOReturnSuccess) {
		if (fUsedQuotaBytes >= alignedSize) fUsedQuotaBytes -= alignedSize;
		else fUsedQuotaBytes = 0ULL;
		memset(&fBuffers[handle - 1u], 0, sizeof(QcomGpuBoSlot));
		logAllocFailLocked("gem-new", failWhy, alignedSize, rc);
		IOLockUnlock(fLock);
#if !defined(SWEET_GPU_HOST_TEST)
		if (desc) desc->release();
#endif
		return rc;
	}
	QcomGpuBoSlot *slot = &fBuffers[handle - 1u];
	slot->memory    = desc;
	slot->cpuVa     = cpuVa;
	slot->iova      = iova;
	slot->size      = alignedSize;
	slot->mapSize   = alignedSize;
	slot->flushSize = alignedSize;
	slot->flags     = req->flags;
	IOLockUnlock(fLock);

	req->handle = handle;
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdrenoUserClient::handleGemInfo(QcomGpuGemInfo *req)
{
	if (!req) return kIOReturnBadArgument;
	IOLockLock(fLock);
	QcomGpuBoSlot *slot = lookupBufferLocked(req->handle);
	if (!slot) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	IOReturn rc = kIOReturnSuccess;
	switch (req->info) {
	case kMsmInfoGetOffset:
		req->value = ((uint64_t)req->handle) << 32;
		break;
	case kMsmInfoGetIova:
		req->value = slot->iova;
		break;
	case kMsmInfoSetName:
		break;
	case kMsmInfoSetIova:
		rc = kIOReturnUnsupported;
		break;
	case kMsmInfoGetFlags:
		req->value = (uint64_t)(slot->flags & ~kQcomBoFlagHost);
		break;
	default:
		rc = kIOReturnBadArgument;
		break;
	}
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomAdrenoUserClient::handleGemClose(QcomGpuGemClose *req)
{
	if (!req) return kIOReturnBadArgument;
	IOLockLock(fLock);
	if (!lookupBufferLocked(req->handle)) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	closeSlotLocked(req->handle);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdrenoUserClient::handleGemCpuPrep(QcomGpuGemCpuPrep *req)
{
	if (!req) return kIOReturnBadArgument;
	IOLockLock(fLock);
	QcomGpuBoSlot *slot = lookupBufferLocked(req->handle);
	if (!slot) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	uint32_t fence = slot->fence;
	void *cpuVa = slot->surfaceOpaque ? slot->cpuVa : NULL;
	size_t flushSz = slot->surfaceOpaque ? (size_t)slot->flushSize : 0u;
	IOLockUnlock(fLock);

	IOReturn rc = kIOReturnSuccess;
	if (fence != 0u && (req->op & kMsmPrepNoSync) == 0u) {
		rc = fGpu->waitFenceDeadlineNs(fence, gpuTimespecToNs(req->timeout));
		if (rc == kIOReturnSuccess && cpuVa && flushSz > 0u) {
			hwCleanCpuCache(cpuVa, flushSz);
		}
	}
	return rc;
}

IOReturn
IOQcomAdrenoUserClient::handleGemCpuFini(QcomGpuGemCpuFini *req)
{
	if (!req) return kIOReturnBadArgument;
	IOLockLock(fLock);
	bool ok = (lookupBufferLocked(req->handle) != NULL);
	IOLockUnlock(fLock);
	return ok ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn
IOQcomAdrenoUserClient::handleGemSubmit(QcomGpuGemSubmit *req)
{
	if (!req || req->nr_cmds == 0u || req->nr_cmds > kQcomGpuMaxSubmitCmds ||
	    req->nr_bos == 0u || req->nr_bos > kQcomGpuMaxSubmitBos ||
	    req->bos == 0ULL || req->cmds == 0ULL) {
		return kIOReturnBadArgument;
	}

	size_t bosBytes  = (size_t)req->nr_bos  * sizeof(QcomGpuSubmitBo);
	size_t cmdsBytes = (size_t)req->nr_cmds * sizeof(QcomGpuSubmitCmd);
	size_t ibsBytes  = (size_t)req->nr_cmds * (sizeof(uint64_t) + sizeof(uint32_t));
	QcomGpuSubmitBo  *bos  = (QcomGpuSubmitBo *)IOMallocData(bosBytes);
	QcomGpuSubmitCmd *cmds = (QcomGpuSubmitCmd *)IOMallocData(cmdsBytes);
	uint8_t          *ibBuf = (uint8_t *)IOMallocData(ibsBytes);
	if (!bos || !cmds || !ibBuf) {
		if (bos)   IOFreeData(bos, bosBytes);
		if (cmds)  IOFreeData(cmds, cmdsBytes);
		if (ibBuf) IOFreeData(ibBuf, ibsBytes);
		return kIOReturnNoMemory;
	}
	uint64_t *ibAddrs  = (uint64_t *)ibBuf;
	uint32_t *ibDwords = (uint32_t *)(ibBuf + (size_t)req->nr_cmds * sizeof(uint64_t));

	IOReturn rc = hwCopyIn(req->bos, bos, bosBytes);
	if (rc == kIOReturnSuccess) {
		rc = hwCopyIn(req->cmds, cmds, cmdsBytes);
	}
	if (rc != kIOReturnSuccess) {
		IOFreeData(bos, bosBytes);
		IOFreeData(cmds, cmdsBytes);
		IOFreeData(ibBuf, ibsBytes);
		return rc;
	}

	uint64_t nowNs = hwNowContinuousNs();
	uint32_t ibCount = 0u;

	IOLockLock(fLock);
	/* 1. Validate BOs and perform targeted D-cache maintenance before GPU reads. */
	for (uint32_t i = 0u; i < req->nr_bos; ++i) {
		QcomGpuBoSlot *b = lookupBufferLocked(bos[i].handle);
		if (!b) {
			rc = kIOReturnBadArgument;
			break;
		}
		if ((bos[i].flags & kMsmSubmitBoTrack) != 0u) {
			continue; /* nx789j: track fence/surface only, skip cache clean */
		}
		if (b->surfaceOpaque != NULL) {
			uint32_t curSeed = 0u;
			bool surfDirty = hwSurfaceTakeCpuDirty(b->surfaceOpaque, &curSeed);
#if defined(SWEET_GPU_HOST_TEST)
			(void)surfDirty;
			bool needClean = (curSeed != b->seed) || b->seen;
#else
			bool needClean = surfDirty || b->seen;
#endif
			if (needClean && b->cpuVa && b->flushSize > 0ULL) {
				hwCleanCpuCache(b->cpuVa, (size_t)b->flushSize);
				hwSurfaceMarkCpuClean(b->surfaceOpaque, curSeed);
				b->seed     = curSeed;
				b->seen     = false;
				b->pushedNs = nowNs;
			} else if (curSeed != b->seed) {
				b->seed     = curSeed;
				b->pushedNs = nowNs;
			}
		} else if ((b->flags & kQcomBoFlagHost) != 0u) {
			/* nx789j optimization: read-only host BOs were cleaned once at import -> skip! */
			if ((b->flags & kMsmBoGpuReadOnly) == 0u && b->cpuVa && b->flushSize > 0ULL) {
				hwCleanCpuCache(b->cpuVa, (size_t)b->flushSize);
			}
		} else if ((b->flags & kMsmBoCachedCoherent) != 0u && b->seen && b->cpuVa) {
			hwCleanCpuCache(b->cpuVa, (size_t)b->size);
			b->seen = false;
		}
	}

	/* 2. Validate & build IB1 list from cmds[]. */
	if (rc == kIOReturnSuccess) {
		for (uint32_t i = 0u; i < req->nr_cmds; ++i) {
			if (cmds[i].type != kMsmSubmitCmdBuf) continue;
			if (cmds[i].submit_idx >= req->nr_bos || cmds[i].nr_relocs != 0u ||
			    cmds[i].size == 0u || (cmds[i].size & 3u) != 0u ||
			    (cmds[i].submit_offset & 3u) != 0u) {
				rc = kIOReturnBadArgument;
				break;
			}
			QcomGpuBoSlot *cb = lookupBufferLocked(bos[cmds[i].submit_idx].handle);
			if (!cb || (uint64_t)cmds[i].submit_offset + (uint64_t)cmds[i].size > cb->size) {
				rc = kIOReturnBadArgument;
				break;
			}
			ibAddrs[ibCount]  = cb->iova + (uint64_t)cmds[i].submit_offset;
			ibDwords[ibCount] = cmds[i].size >> 2;
			ibCount++;
		}
	}
	if (rc == kIOReturnSuccess && ibCount == 0u) {
		rc = kIOReturnBadArgument;
	}

	uint32_t fence = 0u;
	if (rc == kIOReturnSuccess) {
		fGpu->hwDmaBarrier();
		rc = fGpu->submitIb1(ibAddrs, ibDwords, ibCount, &fence);
	}
	if (rc == kIOReturnSuccess && fence != 0u) {
		fLastFence = fence;
		for (uint32_t i = 0u; i < req->nr_bos; ++i) {
			QcomGpuBoSlot *b = lookupBufferLocked(bos[i].handle);
			if (b) {
				b->fence = fence;
				if (b->surfaceOpaque != NULL && (bos[i].flags & kMsmSubmitBoWrite) != 0u) {
					hwAttachSurfaceDrawn(b->surfaceOpaque, fence);
				}
			}
		}
		reapDeferredLocked();
	}
	IOLockUnlock(fLock);

	IOFreeData(bos, bosBytes);
	IOFreeData(cmds, cmdsBytes);
	IOFreeData(ibBuf, ibsBytes);

	if (rc != kIOReturnSuccess) return rc;
	req->fence = fence;
	if ((req->flags & kMsmSubmitFenceFdOut) != 0u) {
		req->fence_fd = -1;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdrenoUserClient::handleWaitFence(QcomGpuWaitFence *req)
{
	if (!req || !fGpu) return kIOReturnBadArgument;
	return fGpu->waitFenceDeadlineNs(req->fence, gpuTimespecToNs(req->timeout));
}

IOReturn
IOQcomAdrenoUserClient::handleGemMadvise(QcomGpuGemMadvise *req)
{
	if (!req) return kIOReturnBadArgument;
	IOLockLock(fLock);
	bool ok = (lookupBufferLocked(req->handle) != NULL);
	IOLockUnlock(fLock);
	if (!ok) return kIOReturnBadArgument;
	req->retained = 1u;
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdrenoUserClient::handleSubmitQueueNew(QcomGpuSubmitQueueNew *req)
{
	if (!req) return kIOReturnBadArgument;
	IOLockLock(fLock);
	req->id = ++fNextQueueId;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdrenoUserClient::handleSubmitQueueQuery(QcomGpuSubmitQueueQuery *req)
{
	if (!req) return kIOReturnBadArgument;
	if (req->data != 0ULL && req->len >= sizeof(uint64_t)) {
		uint64_t zero = 0ULL;
		return hwCopyOut(&zero, req->data, sizeof(zero));
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdrenoUserClient::handleHostImport(QcomGpuHostImport *req)
{
	if (!req || req->address == 0ULL || req->size == 0ULL || req->size > kQcomGpuMaxBoBytes) {
		return kIOReturnBadArgument;
	}
	if ((req->address & (kQcomGpuVaPageSize - 1ULL)) != 0ULL) {
		return kIOReturnBadArgument;
	}
	uint64_t alignedSize = gpuAlign4k(req->size);
	if (alignedSize == 0ULL || alignedSize > kQcomGpuMaxBoBytes) {
		return kIOReturnBadArgument;
	}

	IOLockLock(fLock);
	reapDeferredLocked();
	if (fUsedQuotaBytes + alignedSize > kQcomGpuClientQuotaBytes) {
		logAllocFailLocked("host-imp", "quota", alignedSize, kIOReturnNoMemory);
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	uint32_t handle = allocHandleSlotLocked();
	if (handle == 0u) {
		logAllocFailLocked("host-imp", "handles", alignedSize, kIOReturnNoMemory);
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	fBuffers[handle - 1u].inUse       = true;
	fBuffers[handle - 1u].size        = alignedSize;
	fBuffers[handle - 1u].countsQuota = true;
	fUsedQuotaBytes                  += alignedSize;
	IOLockUnlock(fLock);

	uint32_t boFlags = req->flags;
	IOMemoryDescriptor *desc = NULL;
	IOMemoryMap *kmap = NULL;
	void *cpuVa = NULL;
	uint64_t descOffset = 0ULL, actualAligned = alignedSize;
	const char *failWhy = "backing";
	IOReturn rc = hwImportHostBuffer(req->address, req->size, &boFlags,
	    &desc, &kmap, &cpuVa, &descOffset, &actualAligned);
	uint64_t iova = 0ULL;
	if (rc == kIOReturnSuccess) {
		failWhy = "iova";
		uint32_t prot = kIOQcomIommuProtRead | kIOQcomIommuProtExec;
		if ((boFlags & kMsmBoGpuReadOnly) == 0u) prot |= kIOQcomIommuProtWrite;
		rc = fGpu->mapUserMemory(desc, descOffset, actualAligned, actualAligned, prot, &iova);
	}

	IOLockLock(fLock);
	if (rc != kIOReturnSuccess) {
		if (fUsedQuotaBytes >= alignedSize) fUsedQuotaBytes -= alignedSize;
		else fUsedQuotaBytes = 0ULL;
		memset(&fBuffers[handle - 1u], 0, sizeof(QcomGpuBoSlot));
		logAllocFailLocked("host-imp", failWhy, alignedSize, rc);
		IOLockUnlock(fLock);
#if !defined(SWEET_GPU_HOST_TEST)
		if (kmap) kmap->release();
		if (desc) {
			IOOptionBits dir = ((boFlags & kMsmBoGpuReadOnly) != 0u)
			    ? kIODirectionOut : kIODirectionInOut;
			(void)desc->complete(dir);
			desc->release();
		}
#endif
		return rc;
	}
	QcomGpuBoSlot *slot = &fBuffers[handle - 1u];
	slot->memory    = desc;
	slot->kernelMap = kmap;
	slot->cpuVa     = cpuVa;
	slot->iova      = iova;
	slot->size      = actualAligned;
	slot->mapSize   = actualAligned;
	slot->flushSize = req->size;
	slot->flags     = boFlags | kQcomBoFlagHost;
	slot->prepared  = true;
	IOLockUnlock(fLock);

	req->handle = handle;
	req->flags  = boFlags;
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdrenoUserClient::handleSurfaceImport(QcomGpuSurfaceImport *req)
{
	if (!req || req->surface == 0u) return kIOReturnBadArgument;

	QcomGpuSurfaceMeta meta;
	IOReturn rc = hwLookupSurface(req->surface, &meta);
	if (rc != kIOReturnSuccess) return rc;

	uint64_t logicalSize = gpuAlign4k(meta.allocSize);
	if (logicalSize == 0ULL || logicalSize > kQcomGpuMaxBoBytes) {
		hwReleaseSurface(meta.surfaceOpaque);
		return kIOReturnBadArgument;
	}

	/* Populate description fields for both describe-only and full import. */
	req->size        = logicalSize;
	req->offset      = meta.offset;
	req->rowBytes    = meta.rowBytes;
	req->width       = meta.width;
	req->height      = meta.height;
	req->pixelFormat = meta.pixelFormat;
	req->planes      = meta.planes;

	if (req->handle == kQcomSurfaceDescribe) {
		req->handle = 0u;
		hwReleaseSurface(meta.surfaceOpaque);
		return kIOReturnSuccess;
	}

	/* Per-client deduplication (hakios-metal relies on returning the exact same handle!). */
	IOLockLock(fLock);
	reapDeferredLocked();
	for (uint32_t i = 0u; i < kQcomGpuClientMaxBuffers; ++i) {
		if (fBuffers[i].inUse && fBuffers[i].surfaceOpaque == meta.surfaceOpaque) {
			req->handle = i + 1u;
			IOLockUnlock(fLock);
			hwReleaseSurface(meta.surfaceOpaque);
			return kIOReturnSuccess;
		}
	}
	uint32_t handle = allocHandleSlotLocked();
	if (handle == 0u) {
		logAllocFailLocked("surf-imp", "handles", logicalSize, kIOReturnNoMemory);
		IOLockUnlock(fLock);
		hwReleaseSurface(meta.surfaceOpaque);
		return kIOReturnNoMemory;
	}
	fBuffers[handle - 1u].inUse = true;
	IOLockUnlock(fLock);

	/* nx789j tail-padding fix: add 4 rows + 1 page so Adreno linear texture fetches
	 * never SMMU-fault past the end of tightly-sized IOSurfaces. */
	uint64_t tailPad = gpuAlign4k(logicalSize + (uint64_t)meta.rowBytes * 4ULL) + kQcomGpuVaPageSize;
	if (tailPad < logicalSize || tailPad > kQcomGpuMaxBoBytes + (1ULL << 20)) {
		tailPad = logicalSize;
	}

	/* Note: SweetSurface::memory holds pixels directly at offset 0 (state page is separate!). */
	uint64_t iova = 0ULL;
	uint32_t prot = kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtExec;
	rc = fGpu->mapUserMemory(meta.memory, 0ULL, logicalSize, tailPad, prot, &iova);
	if (rc != kIOReturnSuccess) {
		IOLockLock(fLock);
		memset(&fBuffers[handle - 1u], 0, sizeof(QcomGpuBoSlot));
		logAllocFailLocked("surf-imp", "iova", tailPad, rc);
		IOLockUnlock(fLock);
		hwReleaseSurface(meta.surfaceOpaque);
		return rc;
	}

	if (meta.kernelVa) {
		hwCleanCpuCache(meta.kernelVa, (size_t)logicalSize);
	}

	IOLockLock(fLock);
#if !defined(SWEET_GPU_HOST_TEST)
	if (meta.memory) meta.memory->retain();
#endif
	QcomGpuBoSlot *slot = &fBuffers[handle - 1u];
	slot->memory        = meta.memory;
	slot->surfaceOpaque = meta.surfaceOpaque;
	slot->cpuVa         = meta.kernelVa;
	slot->iova          = iova;
	slot->size          = logicalSize;
	slot->mapSize       = tailPad;
	slot->flushSize     = logicalSize;
	slot->seed          = meta.seed;
	slot->pushedNs      = hwNowContinuousNs();
	slot->flags         = 0u;
	IOLockUnlock(fLock);

	req->handle = handle;
	return kIOReturnSuccess;
}

/* ---- Struct-Method Dispatch & clientMemoryForType ---- */

IOReturn
IOQcomAdrenoUserClient::dispatchStructMethod(uint32_t selector, const void *inBuf, size_t inSize,
    void *outBuf, size_t *outSizeInOut)
{
	if (!fGpu || !fLock || fClosed) return kIOReturnNotReady;

	union {
		QcomGpuGemClose         closeReq;
		QcomGpuParam            paramReq;
		QcomGpuGemNew           gemNewReq;
		QcomGpuGemInfo          gemInfoReq;
		QcomGpuGemCpuPrep       cpuPrepReq;
		QcomGpuGemCpuFini       cpuFiniReq;
		QcomGpuGemSubmit        submitReq;
		QcomGpuWaitFence        waitReq;
		QcomGpuGemMadvise       madvReq;
		QcomGpuSubmitQueueNew   qNewReq;
		QcomGpuSubmitQueueClose qCloseReq;
		QcomGpuSubmitQueueQuery qQueryReq;
		QcomGpuHostImport       hostReq;
		QcomGpuSurfaceImport    surfReq;
		uint8_t                 raw[80];
	} u;
	static_assert(sizeof(u) < 256u, "UserClient struct union must stay < 256B");
	memset(&u, 0, sizeof(u));

	if (inBuf && inSize > 0u) {
		if (inSize > sizeof(u)) return kIOReturnBadArgument;
		memcpy(u.raw, inBuf, inSize);
	}

	IOReturn rc = kIOReturnUnsupported;
	switch (selector) {
	case kQcomGpuSelGemClose:
		rc = (inSize >= sizeof(u.closeReq)) ? handleGemClose(&u.closeReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelGetParam:
		rc = (inSize >= sizeof(u.paramReq)) ? handleGetParam(&u.paramReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelSetParam:
		rc = (inSize >= sizeof(u.paramReq)) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kQcomGpuSelGemNew:
		rc = (inSize >= sizeof(u.gemNewReq)) ? handleGemNew(&u.gemNewReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelGemInfo:
		rc = (inSize >= sizeof(u.gemInfoReq)) ? handleGemInfo(&u.gemInfoReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelGemCpuPrep:
		rc = (inSize >= sizeof(u.cpuPrepReq)) ? handleGemCpuPrep(&u.cpuPrepReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelGemCpuFini:
		rc = (inSize >= sizeof(u.cpuFiniReq)) ? handleGemCpuFini(&u.cpuFiniReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelGemSubmit:
		rc = (inSize >= sizeof(u.submitReq)) ? handleGemSubmit(&u.submitReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelWaitFence:
		rc = (inSize >= sizeof(u.waitReq)) ? handleWaitFence(&u.waitReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelGemMadvise:
		rc = (inSize >= sizeof(u.madvReq)) ? handleGemMadvise(&u.madvReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelSubmitQueueNew:
		rc = (inSize >= sizeof(u.qNewReq)) ? handleSubmitQueueNew(&u.qNewReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelSubmitQueueClose:
		rc = (inSize >= sizeof(u.qCloseReq)) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kQcomGpuSelSubmitQueueQuery:
		rc = (inSize >= sizeof(u.qQueryReq)) ? handleSubmitQueueQuery(&u.qQueryReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelHostImportAlt:
	case kQcomGpuSelHostImport:
		rc = (inSize >= sizeof(u.hostReq)) ? handleHostImport(&u.hostReq) : kIOReturnBadArgument;
		break;
	case kQcomGpuSelSurfaceImport:
		rc = (inSize >= sizeof(u.surfReq)) ? handleSurfaceImport(&u.surfReq) : kIOReturnBadArgument;
		break;
	default:
		rc = kIOReturnUnsupported;
		break;
	}

	if (rc == kIOReturnSuccess && outBuf && outSizeInOut && *outSizeInOut > 0u) {
		size_t copyLen = (*outSizeInOut < inSize) ? *outSizeInOut : inSize;
		memcpy(outBuf, u.raw, copyLen);
		*outSizeInOut = copyLen;
	}
	return rc;
}

IOReturn
IOQcomAdrenoUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch; (void)target; (void)reference;
	if (!arguments) return kIOReturnBadArgument;
	size_t outSz = (size_t)arguments->structureOutputSize;
	IOReturn rc = dispatchStructMethod(selector,
	    arguments->structureInput, (size_t)arguments->structureInputSize,
	    arguments->structureOutput, &outSz);
	if (rc == kIOReturnSuccess && arguments->structureOutput) {
		arguments->structureOutputSize = (uint32_t)outSz;
	}
	return rc;
}

IOReturn
IOQcomAdrenoUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if (!options || !memory || !fLock) return kIOReturnBadArgument;
	*options = 0u;
	*memory  = NULL;

	IOLockLock(fLock);
	QcomGpuBoSlot *slot = lookupBufferLocked(type);
	if (!slot || !slot->memory) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
#if !defined(SWEET_GPU_HOST_TEST)
	slot->memory->retain();
#endif
	slot->seen = true;
	*memory    = slot->memory;
	*options   = 0u; /* Inherit cache mode from backing descriptor (WCOMB for GEM, cached for Surface) */
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
