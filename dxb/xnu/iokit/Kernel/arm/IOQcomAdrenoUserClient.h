/*
 * Qualcomm SM8150 V2 Adreno 640 UserClient (IOQcomAdrenoUserClient),
 * HakiosGPU IOKit service wrapper, and IOAcceleratorES ("sgx") Metal discovery service (G3).
 *
 * Implements the exact msm_drm struct-method ABI + 0x7c/0x7d host import + 0x7e SweetSurface
 * zero-copy import + IOConnectMapMemory64 (memoryType = 1-based GEM handle) used by
 * hakios-metal and hakios-drm.
 */
#ifndef IOQCOM_ADRENO_USER_CLIENT_H
#define IOQCOM_ADRENO_USER_CLIENT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>
#include "IOQcomAdrenoAbi.h"

class IOQcomAdreno640;
class IOMemoryDescriptor;
class IOMemoryMap;

struct QcomGpuSurfaceMeta {
	void               *surfaceOpaque; /* Retained SweetSurface* (or host test mock) */
	IOMemoryDescriptor *memory;        /* Unowned descriptor owned by surfaceOpaque */
	void               *kernelVa;      /* Optional kernel VA for cache cleaning */
	uint64_t            allocSize;
	uint32_t            offset;
	uint32_t            rowBytes;
	uint32_t            width;
	uint32_t            height;
	uint32_t            pixelFormat;
	uint32_t            planes;
	uint32_t            seed;
};

struct QcomGpuBoSlot {
	IOMemoryDescriptor *memory;        /* Retained descriptor (owned by BO) */
	IOMemoryMap        *kernelMap;     /* Optional kernel map (host BOs / cached flush) */
	void               *surfaceOpaque; /* Retained SweetSurface* for 0x7e BOs, else NULL */
	void               *cpuVa;         /* Kernel VA for cache flush (NULL if WC GEM) */
	uint64_t            iova;          /* GPU CB0 IOVA */
	uint64_t            size;          /* Logical size (4K-aligned) */
	uint64_t            mapSize;       /* Actual SMMU mapped size (>= size, includes surface tail pad) */
	uint64_t            flushSize;     /* Bytes to clean on submit (for host/surface BOs) */
	uint64_t            pushedNs;      /* Last surface cache-clean timestamp (ns) */
	uint32_t            flags;         /* MSM_BO_* | kQcomBoFlagHost */
	uint32_t            fence;         /* Latest submitted GPU fence touching this BO */
	uint32_t            seed;          /* Last cleaned SweetSurface seed */
	bool                seen;          /* True after clientMemoryForType() CPU-mapped it */
	bool                prepared;      /* True if memory->prepare() must be completed on free */
	bool                countsQuota;   /* True if accounted in fUsedQuotaBytes */
	bool                inUse;
};

/* ---- Thin IOKit service matched by IOServiceMatching("HakiosGPU") ---- */
class HakiosGPU : public IOService {
	OSDeclareDefaultStructors(HakiosGPU);

public:
	bool initWithGpu(IOQcomAdreno640 *gpu);
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOQcomAdreno640 *gpu(void) const { return fGpu; }

private:
	IOQcomAdreno640 *fGpu;
};

/* ---- Thin IOKit service matched by iOS Metal.framework IOServiceMatching("IOAcceleratorES") ---- */
class IOAcceleratorES : public IOService {
	OSDeclareDefaultStructors(IOAcceleratorES);

public:
	bool initForAdreno(bool enableMetalPlugin);
	void free(void) APPLE_KEXT_OVERRIDE;
};

/* ---- Production msm_drm + 0x7c/0x7d/0x7e UserClient ---- */
class IOQcomAdrenoUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOQcomAdrenoUserClient);

public:
	bool     initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool     start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	void     stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void     free(void) APPLE_KEXT_OVERRIDE;

	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch = NULL, OSObject *target = NULL,
	    void *reference = NULL) APPLE_KEXT_OVERRIDE;

	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;

	/* Host-testable entry point for direct struct-method dispatch. */
	IOReturn dispatchStructMethod(uint32_t selector, const void *inBuf, size_t inSize,
	    void *outBuf, size_t *outSizeInOut);

	uint64_t usedQuotaBytes(void) const { return fUsedQuotaBytes; }
	uint32_t leftCount(void) const { return fLeftCount; }
	uint32_t leakedCount(void) const { return fLeakedCount; }

	/* Virtual platform hooks for deterministic ASan/UBSan + mutation host tests. */
	virtual IOReturn hwCopyIn(uint64_t userAddr, void *dst, size_t len);
	virtual IOReturn hwCopyOut(const void *src, uint64_t userAddr, size_t len);
	virtual IOReturn hwAllocGemBuffer(uint64_t size, uint32_t flags,
	    IOMemoryDescriptor **descOut, void **cpuVaOut);
	virtual IOReturn hwImportHostBuffer(uint64_t userAddr, uint64_t rawSize,
	    uint32_t *flagsInOut, IOMemoryDescriptor **descOut, IOMemoryMap **mapOut,
	    void **cpuVaOut, uint64_t *descOffsetOut, uint64_t *alignedSizeOut);
	virtual IOReturn hwLookupSurface(uint32_t surfaceId, QcomGpuSurfaceMeta *metaOut);
	virtual void     hwAttachSurfaceDrawn(void *surfaceOpaque, uint32_t fence);
	virtual uint32_t hwSurfaceSeed(void *surfaceOpaque);
	virtual bool     hwSurfaceTakeCpuDirty(void *surfaceOpaque, uint32_t *seedOut);
	virtual void     hwSurfaceMarkCpuClean(void *surfaceOpaque, uint32_t seed);
	virtual void     hwReleaseSurface(void *surfaceOpaque);
	virtual void     hwCleanCpuCache(const void *va, size_t len);
	virtual uint64_t hwNowContinuousNs(void);

protected:
	IOReturn handleGetParam(QcomGpuParam *req);
	IOReturn handleGemNew(QcomGpuGemNew *req);
	IOReturn handleGemInfo(QcomGpuGemInfo *req);
	IOReturn handleGemClose(QcomGpuGemClose *req);
	IOReturn handleGemCpuPrep(QcomGpuGemCpuPrep *req);
	IOReturn handleGemCpuFini(QcomGpuGemCpuFini *req);
	IOReturn handleGemSubmit(QcomGpuGemSubmit *req);
	IOReturn handleWaitFence(QcomGpuWaitFence *req);
	IOReturn handleGemMadvise(QcomGpuGemMadvise *req);
	IOReturn handleSubmitQueueNew(QcomGpuSubmitQueueNew *req);
	IOReturn handleSubmitQueueQuery(QcomGpuSubmitQueueQuery *req);
	IOReturn handleHostImport(QcomGpuHostImport *req);
	IOReturn handleSurfaceImport(QcomGpuSurfaceImport *req);

	QcomGpuBoSlot *lookupBufferLocked(uint32_t handle);
	uint32_t       allocHandleSlotLocked(void);
	void           destroySlotLocked(QcomGpuBoSlot *slot);
	void           reapDeferredLocked(void);
	void           closeSlotLocked(uint32_t handle);
	void           releaseAllBuffers(void);
	void           logAllocFailLocked(const char *op, const char *reason,
	                   uint64_t reqBytes, IOReturn rc);

	task_t           fTask;
	IOQcomAdreno640 *fGpu;
	IOLock          *fLock;
	QcomGpuBoSlot   *fBuffers;       /* kQcomGpuClientMaxBuffers slots (handle = idx + 1) */
	QcomGpuBoSlot   *fLeft;          /* kQcomGpuClientMaxLeft deferred-free slots */
	uint32_t         fNextHandleIdx; /* Rotating cursor avoiding ABA handle reuse */
	uint32_t         fLeftCount;
	uint32_t         fLeakedCount;
	uint32_t         fEnomemLogs;    /* Rate-limit kernel alloc-failure diagnostics */
	uint32_t         fNextQueueId;
	uint32_t         fLastFence;
	uint64_t         fUsedQuotaBytes;
	bool             fRuntimeAcquired;
	bool             fClosed;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_ADRENO_USER_CLIENT_H */
