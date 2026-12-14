/*
 * Qualcomm SM8150 Adreno 640 User-Kernel ABI (msm_drm compatible + 0x7c/0x7d/0x7e)
 * and pure, host-testable coalescing GPU IOVA allocator (G3).
 *
 * Byte-for-byte compatible with ref/hakios-metal/include/hakios-metal/gpu.hpp,
 * ref/hakios-xnu-kernel/drivers/gpu/hakios.gpu.cpp, and ref/nx789j RedwoodGPU.cpp.
 */
#ifndef IOQCOM_ADRENO_ABI_H
#define IOQCOM_ADRENO_ABI_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

/* ---- IOConnectCallStructMethod Selectors (verbatim msm_drm + hakios/redwood) ---- */
enum : uint32_t {
	kQcomGpuSelGemClose         = 0x09u,
	kQcomGpuSelGetParam         = 0x40u,
	kQcomGpuSelSetParam         = 0x41u,
	kQcomGpuSelGemNew           = 0x42u,
	kQcomGpuSelGemInfo          = 0x43u,
	kQcomGpuSelGemCpuPrep       = 0x44u,
	kQcomGpuSelGemCpuFini       = 0x45u,
	kQcomGpuSelGemSubmit        = 0x46u,
	kQcomGpuSelWaitFence        = 0x47u,
	kQcomGpuSelGemMadvise       = 0x48u,
	kQcomGpuSelSubmitQueueNew   = 0x4Au,
	kQcomGpuSelSubmitQueueClose = 0x4Bu,
	kQcomGpuSelSubmitQueueQuery = 0x4Cu,
	kQcomGpuSelHostImportAlt    = 0x7Cu, /* RedwoodGPU host import (24 B) */
	kQcomGpuSelHostImport       = 0x7Du, /* HakiosGPU user memory import (24 B) */
	kQcomGpuSelSurfaceImport    = 0x7Eu, /* HakiosGPU/RedwoodGPU IOSurface import (40 B) */
};

/* ---- MSM_GET_PARAM IDs ---- */
enum : uint32_t {
	kMsmParamGpuId          = 0x01u,
	kMsmParamGmemSize       = 0x02u,
	kMsmParamChipId         = 0x03u,
	kMsmParamMaxFreq        = 0x04u,
	kMsmParamTimestamp      = 0x05u,
	kMsmParamGmemBase       = 0x06u,
	kMsmParamPriorities     = 0x07u, /* aka MSM_PARAM_NR_RINGS */
	kMsmParamPpPgtable      = 0x08u,
	kMsmParamFaults         = 0x09u,
	kMsmParamSuspends       = 0x0Au,
	kMsmParamVaStart        = 0x0Eu,
	kMsmParamVaSize         = 0x0Fu,
	kMsmParamHighestBankBit = 0x10u,
	kMsmParamRaytracing     = 0x11u,
	kMsmParamUbwcSwizzle    = 0x12u,
	kMsmParamMacrotileMode  = 0x13u,
};

/* ---- MSM_GEM_INFO / BO / Submit / Prep Flags ---- */
enum : uint32_t {
	kMsmInfoGetOffset       = 0u,
	kMsmInfoGetIova         = 1u,
	kMsmInfoSetName         = 2u,
	kMsmInfoSetIova         = 4u,
	kMsmInfoGetFlags        = 5u,

	kMsmBoGpuReadOnly       = 0x00000002u,
	kMsmBoWc                = 0x00020000u,
	kMsmBoCachedCoherent    = 0x00080000u,
	kQcomBoFlagHost         = 0x40000000u, /* internal: imported userptr BO */

	kMsmPrepRead            = 0x00000001u,
	kMsmPrepWrite           = 0x00000002u,
	kMsmPrepNoSync          = 0x00000004u,

	kMsmSubmitBoRead        = 0x00000001u,
	kMsmSubmitBoWrite       = 0x00000002u,
	kMsmSubmitBoTrack       = 0x00008000u, /* nx789j: track fence/surface, skip cache clean */

	kMsmSubmitCmdBuf        = 1u,
	kMsmSubmitFenceFdOut    = 0x20000000u,

	kQcomSurfaceDescribe    = 0xFFFFFFFFu,
};

/* ---- Limits & Quotas ---- */
enum : uint32_t {
	kQcomGpuClientMaxBuffers = 1024u, /* 1-based handles 1..1024 (heap-allocated per client) */
	kQcomGpuClientMaxLeft    = 64u,   /* Deferred-free queue for in-flight closed BOs */
	kQcomGpuMaxSubmitCmds    = 128u,
	kQcomGpuMaxSubmitBos     = 1024u,
	kQcomGpuMaxWaitMs        = 5000u,
	kQcomGpuHangTimeoutMs    = 1000u,
	kQcomGpuSurfacePushMs    = 4u,
};

enum : uint64_t {
	kQcomGpuMaxBoBytes       = (256ULL << 20), /* 256 MiB single BO cap */
	kQcomGpuClientQuotaBytes = (512ULL << 20), /* 512 MiB per-client BO cap (OOM safety) */
	/* Dynamic user GPU IOVA arena: disjoint from GMEM (0x100000..0x1FFFFF) and G2 fixed slots (0x10000000..0x103FFFFF). */
	kQcomGpuUserVaBase       = 0x20000000ULL,
	kQcomGpuUserVaSize       = 0xE0000000ULL,  /* 3.5 GiB: [0x20000000, 0x100000000) */
	kQcomGpuVaPageSize       = 4096ULL,
};

/* ---- Exact LP64 / arm64 ABI Structs (static_assert verified against hakios-metal/gpu.hpp) ---- */

struct QcomGpuTimespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};

struct QcomGpuGemClose {
	uint32_t handle;
	uint32_t pad;
};

struct QcomGpuParam {
	uint32_t pipe;
	uint32_t param;
	uint64_t value;
	uint32_t len;
	uint32_t pad;
};

struct QcomGpuGemNew {
	uint64_t size;
	uint32_t flags;
	uint32_t handle;
};

struct QcomGpuGemInfo {
	uint32_t handle;
	uint32_t info;
	uint64_t value;
	uint32_t len;
	uint32_t pad;
};

struct QcomGpuGemCpuPrep {
	uint32_t        handle;
	uint32_t        op;
	QcomGpuTimespec timeout;
};

struct QcomGpuGemCpuFini {
	uint32_t handle;
};

struct QcomGpuSubmitBo {
	uint32_t flags;
	uint32_t handle;
	uint64_t presumed;
};

struct QcomGpuSubmitCmd {
	uint32_t type;
	uint32_t submit_idx;
	uint32_t submit_offset;
	uint32_t size;
	uint32_t pad;
	uint32_t nr_relocs;
	uint64_t relocs;
};

struct QcomGpuGemSubmit {
	uint32_t flags;
	uint32_t fence;
	uint32_t nr_bos;
	uint32_t nr_cmds;
	uint64_t bos;
	uint64_t cmds;
	int32_t  fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs;
	uint64_t out_syncobjs;
	uint32_t nr_in_syncobjs;
	uint32_t nr_out_syncobjs;
	uint32_t syncobj_stride;
	uint32_t pad;
};

struct QcomGpuWaitFence {
	uint32_t        fence;
	uint32_t        flags;
	QcomGpuTimespec timeout;
	uint32_t        queueid;
	uint32_t        pad;
};

struct QcomGpuGemMadvise {
	uint32_t handle;
	uint32_t madv;
	uint32_t retained;
};

struct QcomGpuSubmitQueueNew {
	uint32_t flags;
	uint32_t prio;
	uint32_t id;
};

struct QcomGpuSubmitQueueClose {
	uint32_t id;
};

struct QcomGpuSubmitQueueQuery {
	uint64_t data;
	uint32_t id;
	uint32_t param;
	uint32_t len;
	uint32_t pad;
};

struct QcomGpuHostImport {
	uint64_t address;
	uint64_t size;
	uint32_t handle;
	uint32_t flags;
};

struct QcomGpuSurfaceImport {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset;
	uint32_t rowBytes;
	uint32_t width;
	uint32_t height;
	uint32_t pixelFormat;
	uint32_t planes;
};

static_assert(sizeof(QcomGpuGemClose)         == 8u,  "GemClose size mismatch");
static_assert(sizeof(QcomGpuParam)            == 24u, "Param size mismatch");
static_assert(sizeof(QcomGpuGemNew)           == 16u, "GemNew size mismatch");
static_assert(sizeof(QcomGpuGemInfo)          == 24u, "GemInfo size mismatch");
static_assert(sizeof(QcomGpuGemCpuPrep)       == 24u, "GemCpuPrep size mismatch");
static_assert(sizeof(QcomGpuGemCpuFini)       == 4u,  "GemCpuFini size mismatch");
static_assert(sizeof(QcomGpuSubmitBo)         == 16u, "SubmitBo size mismatch");
static_assert(sizeof(QcomGpuSubmitCmd)        == 32u, "SubmitCmd size mismatch");
static_assert(sizeof(QcomGpuGemSubmit)        == 72u, "GemSubmit size mismatch");
static_assert(sizeof(QcomGpuWaitFence)        == 32u, "WaitFence size mismatch");
static_assert(sizeof(QcomGpuGemMadvise)       == 12u, "GemMadvise size mismatch");
static_assert(sizeof(QcomGpuSubmitQueueNew)   == 12u, "SubmitQueueNew size mismatch");
static_assert(sizeof(QcomGpuSubmitQueueClose) == 4u,  "SubmitQueueClose size mismatch");
static_assert(sizeof(QcomGpuSubmitQueueQuery) == 24u, "SubmitQueueQuery size mismatch");
static_assert(sizeof(QcomGpuHostImport)       == 24u, "HostImport size mismatch");
static_assert(sizeof(QcomGpuSurfaceImport)    == 40u, "SurfaceImport size mismatch");

/* ---- Pure Signed-Wrap Fence Comparison ---- */
static inline bool
ioQcomGpuFenceReached(uint32_t completed, uint32_t target)
{
	if (target == 0u) return true;
	return (int32_t)(completed - target) >= 0;
}

/* ---- Pure, Host-Testable Coalescing GPU IOVA Free-List Allocator ---- */
struct IOQcomGpuVaRange {
	uint64_t base;
	uint64_t size;
};

class IOQcomGpuVaAllocator {
public:
	static constexpr uint32_t kMaxRanges = 2048u;

	IOQcomGpuVaAllocator();
	void     reset(uint64_t arenaBase = kQcomGpuUserVaBase, uint64_t arenaSize = kQcomGpuUserVaSize);
	bool     alloc(uint64_t sizeBytes, uint64_t *iovaOut);
	bool     free(uint64_t iova, uint64_t sizeBytes);
	uint64_t usedBytes(void) const { return fUsedBytes; }
	uint64_t arenaBase(void) const { return fArenaBase; }
	uint64_t arenaSize(void) const { return fArenaSize; }
	uint32_t freeRangeCount(void) const { return fCount; }

private:
	uint64_t         fArenaBase;
	uint64_t         fArenaSize;
	uint64_t         fUsedBytes;
	uint32_t         fCount;
	IOQcomGpuVaRange fFree[kMaxRanges];
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_ADRENO_ABI_H */
