/*
 * Built-in IOSurface for SWEET.
 *
 * Apple's IOSurface kext is closed. IOSurface.framework (iOS 16.7) finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x18, u16 at +0x16 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xa68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc), +0x10 timestamps, then id, sizes and geometry (layout in
 * sweet_surface_fill_result). Every surface is wired kernel memory mapped
 * into each task that creates or looks it up; mappings are counted per
 * client and dropped on release or close.
 *
 * Values, notifications, accelerators and shared events are accepted and
 * ignored (logged once per selector).
 */
#include "SweetSurface.h"

#if defined(SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/system.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSUnserialize.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

enum {
	kSweetSurfaceCreate             = 0,
	kSweetSurfaceLookup             = 4,
	kSweetSurfaceLimits             = 13,
	kSweetSurfaceSetPurgeable       = 20,
	kSweetSurfaceLookupFromPort     = 34,
	kSweetSurfaceCreatePort         = 35,
};

static inline void
sweet_surface_dc_civac(const void *va, size_t len)
{
#if defined(__aarch64__)
	if (va != NULL && len > 0u) {
		const uintptr_t line = 64u;
		uintptr_t p   = (uintptr_t)va & ~(line - 1u);
		uintptr_t end = (uintptr_t)va + len;
		__asm__ volatile("dsb sy" ::: "memory");
		while (p < end) {
			__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
			p += line;
		}
		__asm__ volatile("dsb sy" ::: "memory");
	}
#else
	(void)va; (void)len;
#endif
}

enum {
	kSweetSurfaceTrapIncrementUse   = 0,
	kSweetSurfaceTrapDecrementUse   = 1,
	kSweetSurfaceTrapLock           = 2,
	kSweetSurfaceTrapUnlock         = 3,
	kSweetSurfaceTrapRelease        = 4,
	kSweetSurfaceTrapReleaseFailed  = 5,
};

#define SWEET_SURFACE_RESULT_SIZE       0xa68
#define SWEET_SURFACE_MAX_ID            4096
#define SWEET_SURFACE_MAX_DIM           16384
#define SWEET_SURFACE_MAX_ALLOC         (256u << 20)
#define SWEET_SURFACE_MAX_PROPS         (64u << 10)
#define SWEET_SURFACE_ROW_ALIGN         64
#define SWEET_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define SWEET_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
#define kIOSurfaceLockReadOnly          0x1

static IOLock       *sweet_surface_lock;
static SweetSurface *sweet_surface_table[SWEET_SURFACE_MAX_ID];
static uint32_t      sweet_surface_users[SWEET_SURFACE_MAX_ID];
static SweetSurfaceGpuWaitFn sweet_surface_gpu_wait_fn = NULL;
static void                 *sweet_surface_gpu_wait_ctx = NULL;
static void sweet_surface_init_lock(void);
static uint32_t      sweet_surface_next_id = 1;
static uint32_t      sweet_surface_creates_logged;
static uint64_t      sweet_surface_wired;       /* bytes of buffer surfaces */
static volatile SInt32 sweet_surface_zc_count;  /* D2: live contiguous scanout surfaces */
#define SWEET_SURFACE_WIRED_MAX         (1536ull << 20)
#define SWEET_SURFACE_ZC_MAX            3
#define SWEET_SURFACE_ZC_POOL_SLOTS     3
#define SWEET_SURFACE_ZC_POOL_BYTES     11239424u /* 686 x 16 KiB: exact 1125x2436 BGRA bpr=4608 */
#define SWEET_SURFACE_ZC_FORMAT_BGRA    0x42475241u
#define SWEET_SURFACE_ZC_MIN_BYTES      (4608u * 2436u)
#define SWEET_SURFACE_ZC_MAX_BYTES      (12u << 20)
#define SWEET_SURFACE_ABL_BASE          0x9d200000ULL
#define SWEET_SURFACE_ABL_END           0x9e400000ULL

struct sweet_zc_pool_slot {
	IOBufferMemoryDescriptor *mem;
	uint64_t phys;
	bool inUse;
};
static struct sweet_zc_pool_slot sweet_zc_pool[SWEET_SURFACE_ZC_POOL_SLOTS];
static bool sweet_zc_pool_ready;

static bool
sweet_surface_zc_enabled(void)
{
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	int zc = 1;
	(void)PE_parse_boot_argn("sweetfbzc", &zc, sizeof(zc));
	return zc != 0;
#else
	return false;
#endif
}

static bool
sweet_surface_zc_eligible(const SweetSurface *s)
{
	return sweet_surface_zc_enabled() &&
	    s->width == 1125u && s->height == 2436u &&
	    s->pixelFormat == SWEET_SURFACE_ZC_FORMAT_BGRA &&
	    s->bytesPerElement == 4u && s->bytesPerRow == 4608u &&
	    s->elementWidth == 1u && s->elementHeight == 1u &&
	    s->planeCount == 0u && s->offset == 0u &&
	    s->allocSize >= SWEET_SURFACE_ZC_MIN_BYTES &&
	    s->allocSize <= SWEET_SURFACE_ZC_MAX_BYTES;
}

static IOBufferMemoryDescriptor *
sweet_surface_alloc_contig32(uint32_t bytes, uint64_t *physOut)
{
	IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
	    kIOMemoryKernelUserShared | kIOMemoryMapperNone,
	    bytes, 0xffffffffULL);
	if (mem == NULL || mem->getLength() < bytes || mem->getBytesNoCopy() == NULL) {
		OSSafeReleaseNULL(mem);
		return NULL;
	}
	if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		mem->release();
		return NULL;
	}
	IOByteCount contiguous = 0;
	uint64_t pa = mem->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
	bool overlapABL = (pa < SWEET_SURFACE_ABL_END && SWEET_SURFACE_ABL_BASE < pa + bytes);
	if (!pa || (pa & 4095u) || pa >= 0x100000000ULL ||
	    bytes > 0x100000000ULL - pa || contiguous < bytes || overlapABL) {
		(void)mem->complete(kIODirectionInOut);
		mem->release();
		return NULL;
	}
	*physOut = pa;
	return mem;
}

/*
 * D2b: Pre-reserve two <4 GiB contiguous slots at early boot (before userspace
 * fragments low-4G RAM) so BOTH backboardd fullscreen surfaces (id=2 & id=3)
 * achieve 100% zero-copy direct scanout.
 */
static void
sweet_surface_init_zc_pool(void)
{
	if (!sweet_surface_zc_enabled() || sweet_zc_pool_ready) {
		return;
	}
	sweet_zc_pool_ready = true;
	uint32_t allocated = 0;
	for (uint32_t i = 0; i < SWEET_SURFACE_ZC_POOL_SLOTS; i++) {
		uint64_t pa = 0;
		IOBufferMemoryDescriptor *mem = sweet_surface_alloc_contig32(
		    SWEET_SURFACE_ZC_POOL_BYTES, &pa);
		if (mem != NULL) {
			sweet_zc_pool[i].mem = mem;
			sweet_zc_pool[i].phys = pa;
			sweet_zc_pool[i].inUse = false;
			++allocated;
		}
	}
	SWEET_LOG_INFO("SWEET SURF ZC: planID=D2b phase=pool-init slots=%u/%u slot0=%#llx slot1=%#llx slot2=%#llx bytes=%u\n",
	    allocated, SWEET_SURFACE_ZC_POOL_SLOTS,
	    sweet_zc_pool[0].phys, sweet_zc_pool[1].phys, sweet_zc_pool[2].phys, SWEET_SURFACE_ZC_POOL_BYTES);
}

static IOBufferMemoryDescriptor *
sweet_surface_alloc_zc(SweetSurface *s)
{
	if (!sweet_surface_zc_eligible(s)) {
		return NULL;
	}
	if (OSIncrementAtomic(&sweet_surface_zc_count) >= SWEET_SURFACE_ZC_MAX) {
		OSDecrementAtomic(&sweet_surface_zc_count);
		return NULL;
	}
	/* Fast path: hand out a pre-reserved early-boot contiguous slot. */
	if (s->allocSize <= SWEET_SURFACE_ZC_POOL_BYTES && sweet_surface_lock != NULL) {
		IOBufferMemoryDescriptor *pooled = NULL;
		uint64_t pa = 0;
		int8_t slotIdx = -1;
		IOLockLock(sweet_surface_lock);
		for (int8_t i = 0; i < SWEET_SURFACE_ZC_POOL_SLOTS; i++) {
			if (sweet_zc_pool[i].mem != NULL && !sweet_zc_pool[i].inUse) {
				sweet_zc_pool[i].inUse = true;
				pooled = sweet_zc_pool[i].mem;
				pooled->retain();
				pa = sweet_zc_pool[i].phys;
				slotIdx = i;
				break;
			}
		}
		IOLockUnlock(sweet_surface_lock);
		if (pooled != NULL) {
			s->scanoutPhysAddr = pa;
			s->scanoutPrepared = false; /* pool owns prepare/complete lifetime */
			s->scanoutPoolSlot = slotIdx;
			return pooled;
		}
	}
	/* Never invoke dynamic vm_page_find_contiguous(686) at runtime: once all pre-reserved
	 * early-boot ZC scanout slots are occupied, offscreen fullscreen surfaces must immediately
	 * fall back to fast non-contiguous pages instead of triggering 60ms+ zone_gc stalls! */
	OSDecrementAtomic(&sweet_surface_zc_count);
	return NULL;
}

OSDefineMetaClassAndStructors(SweetSurface, OSObject);

void
SweetSurface::free()
{
	int8_t poolSlot = scanoutPoolSlot;
	scanoutPoolSlot = -1;
	if (scanoutPrepared && memory != NULL) {
		(void)memory->complete(kIODirectionInOut);
		scanoutPrepared = false;
		scanoutPhysAddr = 0;
		OSDecrementAtomic(&sweet_surface_zc_count);
	}
	if (OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&sweet_surface_wired);
	}
	OSSafeReleaseNULL(kernelMap);
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(state);
	if (poolSlot >= 0 && poolSlot < SWEET_SURFACE_ZC_POOL_SLOTS && sweet_surface_lock != NULL) {
		IOLockLock(sweet_surface_lock);
		sweet_zc_pool[poolSlot].inUse = false;
		IOLockUnlock(sweet_surface_lock);
		scanoutPhysAddr = 0;
		OSDecrementAtomic(&sweet_surface_zc_count);
	}
	OSObject::free();
}

uintptr_t
SweetSurface::kernelAddress()
{
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	if (buffer != NULL) {
		return (uintptr_t)buffer->getBytesNoCopy();
	}
	IOLockLock(sweet_surface_lock);
	if (kernelMap == NULL && memory != NULL) {
		kernelMap = memory->map(kIOMapWriteCombineCache);
	}
	IOLockUnlock(sweet_surface_lock);
	return kernelMap != NULL ? (uintptr_t)kernelMap->getVirtualAddress() : 0;
}

static uint32_t *
sweet_surface_seed(SweetSurface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + SWEET_SURFACE_STATE_SEED);
}

uint32_t
SweetSurface::seedValue() const
{
	if (state == NULL || state->getBytesNoCopy() == NULL) {
		return 0u;
	}
	return *(const volatile uint32_t *)((const uint8_t *)state->getBytesNoCopy() + SWEET_SURFACE_STATE_SEED);
}

void
sweet_surface_register_gpu_wait(SweetSurfaceGpuWaitFn fn, void *ctx)
{
	sweet_surface_init_lock();
	IOLockLock(sweet_surface_lock);
	sweet_surface_gpu_wait_ctx = ctx;
	__atomic_store_n(&sweet_surface_gpu_wait_fn, fn, __ATOMIC_RELEASE);
	IOLockUnlock(sweet_surface_lock);
}

bool
SweetSurface::waitDrawn(uint32_t timeoutMs)
{
	uint32_t fence = __atomic_load_n(&drawn, __ATOMIC_ACQUIRE);
	if (fence == 0u) {
		return true;
	}
	SweetSurfaceGpuWaitFn fn = __atomic_load_n(&sweet_surface_gpu_wait_fn, __ATOMIC_ACQUIRE);
	if (fn == NULL) {
		return true;
	}
	bool ok = fn(sweet_surface_gpu_wait_ctx, fence, timeoutMs);
	if (ok) {
		(void)__atomic_compare_exchange_n(&drawn, &fence, 0u, false,
		    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
	}
	return ok;
}

bool
sweet_surface_wait_drawn(SweetSurface *surface, uint32_t timeoutMs)
{
	return surface ? surface->waitDrawn(timeoutMs) : true;
}

/*
 * Give the surface an id and a table slot; the table holds one retain and a
 * user count (creators, client mappings, kernel holders). Lock held.
 */
static bool
sweet_surface_insert_locked(SweetSurface *s)
{
	for (uint32_t n = 0; n < SWEET_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = sweet_surface_next_id;
		sweet_surface_next_id = id + 1 < SWEET_SURFACE_MAX_ID ? id + 1 : 1;
		if (sweet_surface_table[id] == NULL) {
			s->id = id;
			s->retain();
			sweet_surface_table[id] = s;
			sweet_surface_users[id] = 1;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

/* Add a user to a surface that may have left the table (port lookups). */
static bool
sweet_surface_get(SweetSurface *s)
{
	bool ok = true;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s) {
		sweet_surface_users[s->id]++;
	} else if (sweet_surface_table[s->id] == NULL) {
		s->retain();
		sweet_surface_table[s->id] = s;
		sweet_surface_users[s->id] = 1;
	} else {
		ok = false;
	}
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

/* Drop a user; the last one removes the surface from the table. */
static void
sweet_surface_put(SweetSurface *s)
{
	bool drop = false;
	IOLockLock(sweet_surface_lock);
	if (sweet_surface_table[s->id] == s && --sweet_surface_users[s->id] == 0) {
		sweet_surface_table[s->id] = NULL;
		drop = true;
	}
	IOLockUnlock(sweet_surface_lock);
	if (drop) {
		s->release();
	}
}

SweetSurface *
sweet_surface_copy(uint32_t id)
{
	SweetSurface *s = NULL;
	if (id == 0 || id >= SWEET_SURFACE_MAX_ID || sweet_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(sweet_surface_lock);
	s = sweet_surface_table[id];
	if (s != NULL) {
		s->retain();
	}
	IOLockUnlock(sweet_surface_lock);
	return s;
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static void
sweet_surface_init_lock(void)
{
	if (sweet_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
		if (!OSCompareAndSwapPtr(NULL, lock, &sweet_surface_lock)) {
			IOLockFree(lock);
		}
	}
}

static SweetSurface *
sweet_surface_alloc(void)
{
	sweet_surface_init_lock();
	SweetSurface *s = OSTypeAlloc(SweetSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->scanoutPoolSlot = -1;
	s->drawn = 0u;
	s->gpuDirty = 0u;
	s->cpuDirty = 0u;
	s->cleanSeed = 0u;
	s->origPixelFormat = 0u;
	s->purgeable = 0u;
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), page_size);
	return s;
}

static bool
sweet_surface_publish(SweetSurface *s)
{
	bool ok;
	IOLockLock(sweet_surface_lock);
	ok = sweet_surface_insert_locked(s);
	IOLockUnlock(sweet_surface_lock);
	return ok;
}

SweetSurface *
sweet_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory == NULL || !sweet_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

mach_port_name_t
sweet_surface_port_in_task(SweetSurface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
sweet_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? n->unsigned32BitValue() : def;
}

static uint32_t
sweet_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

static uint32_t
sweet_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)sweet_div_up(width, ew) * bpe;
	return (uint32_t)((row + SWEET_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(SWEET_SURFACE_ROW_ALIGN - 1));
}

/* Geometry from the creation properties (IOSurface.h keys). */
static IOReturn
sweet_surface_layout(SweetSurface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = sweet_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = sweet_dict_u32(props, "IOSurfaceHeight", 0);
	s->bytesPerElement = (uint16_t)sweet_dict_u32(props, "IOSurfaceBytesPerElement", 4);
	s->elementWidth = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementWidth", 1);
	s->elementHeight = (uint8_t)sweet_dict_u32(props, "IOSurfaceElementHeight", 1);
	s->pixelFormat = sweet_dict_u32(props, "IOSurfacePixelFormat", 0);
	s->origPixelFormat = s->pixelFormat;
	s->cacheMode = sweet_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = sweet_dict_u32(props, "IOSurfaceOffset", 0);
	/*
	 * Downgrade wide-gamut 10-bit formats ('w30r', 'l10r', 'w30R', 'b3a8') to
	 * single-plane 8-bit 'BGRA'. Neither our panel scanout nor HakiosMetal serves
	 * 10-bit XR formats (MTLPixelFormat 550/554); CoreAnimation reads the created
	 * pixelFormat/planeCount back from the surface and renders BGRA8Unorm (80).
	 */
	bool onePlane = false;
	if (s->pixelFormat == 0x77333072u /* 'w30r' */ ||
	    s->pixelFormat == 0x6c313072u /* 'l10r' */ ||
	    s->pixelFormat == 0x77333052u /* 'w30R' */) {
		s->pixelFormat = SWEET_SURFACE_ZC_FORMAT_BGRA;
		s->bytesPerElement = 4;
	} else if (s->pixelFormat == 0x62336138u /* 'b3a8' */) {
		s->pixelFormat = SWEET_SURFACE_ZC_FORMAT_BGRA;
		s->bytesPerElement = 4;
		onePlane = true;
	}
	if (s->width > SWEET_SURFACE_MAX_DIM || s->height > SWEET_SURFACE_MAX_DIM ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	s->bytesPerRow = onePlane ? sweet_row_bytes(s->width, s->elementWidth, s->bytesPerElement) :
	    sweet_dict_u32(props, "IOSurfaceBytesPerRow",
	        sweet_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	/* Match MDSS D2 zero-copy scanout stride (4608 B, 64-byte aligned) for fullscreen
	 * 1125x2436 single-plane BGRA surfaces (CoreAnimation Metal requests 4544 B). */
	if (s->width == 1125u && s->height == 2436u &&
	    s->pixelFormat == SWEET_SURFACE_ZC_FORMAT_BGRA &&
	    s->bytesPerElement == 4u && s->elementWidth == 1u && s->elementHeight == 1u &&
	    s->offset == 0u && s->bytesPerRow >= 4500u && s->bytesPerRow < 4608u) {
		s->bytesPerRow = 4608u;
	}
	if (s->bytesPerRow < (uint64_t)sweet_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	/* Pad single-plane backing allocation to 4-row granularity so Adreno 640 GMEM
	 * 16x4 event blit loads/stores never run past buffer length on H % 4 != 0
	 * 3x-retina IOSurfaces (e.g. WebKit.GPU 1125x1506 / 1125x1674); width/height/
	 * bytesPerRow stay unchanged and 1125x2436 zero-copy scanout (2436%4==0) is untouched. */
	uint64_t rows = sweet_div_up(s->height, s->elementHeight);
	uint64_t gmemRows = (rows + 3ULL) & ~3ULL;
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * gmemRows;

	OSArray *planes = onePlane ? NULL : OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	s->planeCount = 0;
	if (planes != NULL) {
		uint64_t next = s->offset;
		if (planes->getCount() > SWEET_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		end = 0;
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct sweet_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			p->width = sweet_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = sweet_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			p->bytesPerElement = (uint16_t)sweet_dict_u32(pd, "IOSurfacePlaneBytesPerElement", 1);
			p->elementWidth = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementWidth", 1);
			p->elementHeight = (uint8_t)sweet_dict_u32(pd, "IOSurfacePlaneElementHeight", 1);
			if (p->width > SWEET_SURFACE_MAX_DIM || p->height > SWEET_SURFACE_MAX_DIM ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = sweet_dict_u32(pd, "IOSurfacePlaneBytesPerRow",
			    sweet_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			p->offset = sweet_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			p->size = sweet_dict_u32(pd, "IOSurfacePlaneSize",
			    p->bytesPerRow * sweet_div_up(p->height, p->elementHeight));
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
		if (s->planeCount > 0) {
			if (sweet_dict_u32(props, "IOSurfaceBytesPerElement", 0) == 0) {
				s->bytesPerElement = s->planes[0].bytesPerElement;
			}
			if (sweet_dict_u32(props, "IOSurfaceBytesPerRow", 0) == 0) {
				s->bytesPerRow = s->planes[0].bytesPerRow;
			}
		}
	}

	uint64_t alloc = onePlane ? 0 : sweet_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
	alloc = round_page(alloc);
	if (alloc == 0 || alloc > SWEET_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;
	return kIOReturnSuccess;
}

/* Per-client mapping of one surface. */
class SweetSurfaceRef : public OSObject {
	OSDeclareDefaultStructors(SweetSurfaceRef);

public:
	SweetSurface *surface;
	IOMemoryMap  *data;
	IOMemoryMap  *state;
	uint32_t      count;

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetSurfaceRef, OSObject);

void
SweetSurfaceRef::free()
{
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(state);
	if (surface != NULL) {
		sweet_surface_put(surface);
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	sweet_surface_init_lock();
	sweet_surface_init_zc_pool();
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("SWEET SURF: IOCoreSurfaceRoot registered\n");
	return true;
}

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;

	SweetSurfaceRef *findRef(uint32_t id, unsigned int *index);
	IOReturn addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing);
	IOReturn returnSurface(SweetSurface *s, IOExternalMethodArguments *args);
	IOReturn create(IOExternalMethodArguments *args);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

	IOReturn trapUseCount(void *id, void *category, void *, void *, void *, void *);
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static uint64_t sweet_surf_logged;      /* selectors / traps already logged (< 64) */

static void
sweet_surf_log_once(const char *what, uint32_t n)
{
	uint32_t bit = (what[0] == 't' ? 48 : 0) + n;
	if (bit >= 64 || (sweet_surf_logged & (1ULL << bit))) {
		return;
	}
	sweet_surf_logged |= 1ULL << bit;
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("SWEET SURF: %s %s %u\n", name, what, n);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	return fLock != NULL && fRefs != NULL;
}

void
IOSurfaceRootUserClient::free()
{
	OSSafeReleaseNULL(fRefs);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	IOLockLock(fLock);
	fRefs->flushCollection();
	IOLockUnlock(fLock);
	terminate();
	return kIOReturnSuccess;
}

/* Lock held. */
SweetSurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index)
{
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id) {
			if (index != NULL) {
				*index = i;
			}
			return ref;
		}
	}
	return NULL;
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. Takes over the caller's user count on s.
 *
 * A lookup of a surface this client already has maps nothing and counts
 * nothing (*existing): IOSurface.framework then gets base address -1 in the
 * lock result and reuses its cached IOSurfaceClient. Counting it instead
 * made the framework build a second client for the same id; releasing that
 * one (traps 4 + 5) unmapped the memory under the first (backboardd
 * snapshot crash in CGDataProviderCreateWithData).
 */
IOReturn
IOSurfaceRootUserClient::addRef(SweetSurface *s, SweetSurfaceRef **refOut, bool *existing)
{
	*existing = false;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef(s->id, NULL);
	if (ref != NULL && ref->surface == s) {
		IOLockUnlock(fLock);
		sweet_surface_put(s);
		*refOut = ref;
		*existing = true;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(SweetSurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		sweet_surface_put(s);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->count = 1;
	ref->data = s->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | s->mapCache);
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (ref->data == NULL || ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	IOLockLock(fLock);
	SweetSurfaceRef *raced = findRef(s->id, NULL);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: count there, drop ours. */
		raced->count++;
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	fRefs->setObject(ref);
	IOLockUnlock(fLock);
	ref->release();         /* fRefs holds it */
	*refOut = ref;
	return kIOReturnSuccess;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

/* IOSurface.framework's lock result (copied to IOSurfaceClient + 0x68). */
static void
sweet_surface_fill_result(SweetSurface *s, SweetSurfaceRef *ref, uint8_t *out)
{
	bzero(out, SWEET_SURFACE_RESULT_SIZE);
	put64(out, 0x00, ref->data->getAddress());
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + SWEET_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	put32(out, 0x1c, s->allocSize);
	put32(out, 0x20, s->width);
	put32(out, 0x24, s->height);
	put32(out, 0x28, s->bytesPerRow);
	put32(out, 0x2c, s->offset);
	put32(out, 0x30, s->pixelFormat);
	put32(out, 0x34, s->allocSize);
	put32(out, 0x38, s->planeCount);
	memcpy(out + 0x40, &s->bytesPerElement, 2);
	out[0x42] = s->elementWidth;
	out[0x43] = s->elementHeight;
	put32(out, 0x44, s->cacheMode);
	put32(out, 0x50, s->parentID);
	put32(out, 0x54, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x68 + i * 0x80;
		const struct sweet_surface_plane *pl = &s->planes[i];
		put32(p, 0x00, pl->width);
		put32(p, 0x04, pl->height);
		put32(p, 0x0c, pl->offset);
		put32(p, 0x10, pl->bytesPerRow);
		put32(p, 0x14, pl->size);
		memcpy(p + 0x18, &pl->bytesPerElement, 2);
		p[0x1a] = pl->elementWidth;
		p[0x1b] = pl->elementHeight;
	}
}

static IOReturn
sweet_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		args->structureOutputDescriptor->writeBytes(0, buf, len);
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Takes s's user count. */
IOReturn
IOSurfaceRootUserClient::returnSurface(SweetSurface *s, IOExternalMethodArguments *args)
{
	SweetSurfaceRef *ref = NULL;
	bool existing = false;
	IOReturn ret = addRef(s, &ref, &existing);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint8_t *out = (uint8_t *)IOMallocZeroData(SWEET_SURFACE_RESULT_SIZE);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		sweet_surface_fill_result(s, ref, out);
		if (existing) {
			put64(out, 0x00, ~0ULL);        /* "already yours": use the cached client */
		}
		ret = sweet_struct_out(args, out, SWEET_SURFACE_RESULT_SIZE);
		IOFreeData(out, SWEET_SURFACE_RESULT_SIZE);
	}
	if (ret != kIOReturnSuccess && !existing) {
		/* The caller never learns the id: undo this create/lookup. */
		trapRelease((void *)(uintptr_t)s->id, NULL, NULL, NULL, NULL, NULL);
	}
	return ret;
}

/* Bound diagnostics independently of failed/retried creates. Never dump payloads. */
static volatile SInt32 sweet_surface_trace_creates;
static void
sweet_surface_trace_properties(uint32_t id, OSDictionary *props)
{
	int trace = 0;
	(void)PE_parse_boot_argn("sweetfbtrace", &trace, sizeof(trace));
	if (!trace || !sweet_log_level_enabled(2u) ||
	    OSIncrementAtomic(&sweet_surface_trace_creates) >= 32) { return; }
	OSCollectionIterator *it = OSCollectionIterator::withCollection(props);
	if (!it) {
		SWEET_LOG_WARN("SWEET SURF TRACE: properties iterator allocation failed\n");
		return;
	}
	SWEET_LOG_INFO("SWEET SURF TRACE: v2 id=%u keys=%u limit=64\n", id, props->getCount());
	OSObject *key;
	uint32_t count = 0;
	while (count < 64 && (key = it->getNextObject()) != NULL) {
		++count;
		OSString *name = OSDynamicCast(OSString, key);
		if (!name) { continue; }
		OSObject *value = props->getObject(name);
		OSNumber *number = OSDynamicCast(OSNumber, value);
		OSBoolean *boolean = OSDynamicCast(OSBoolean, value);
		OSString *string = OSDynamicCast(OSString, value);
		if (number) {
			SWEET_LOG_INFO("SWEET SURF TRACE: id=%u key=%.96s number=%#llx bits=%u\n",
			    id, name->getCStringNoCopy(), number->unsigned64BitValue(), number->numberOfBits());
		} else if (boolean) {
			SWEET_LOG_INFO("SWEET SURF TRACE: id=%u key=%.96s bool=%u\n",
			    id, name->getCStringNoCopy(), boolean->isTrue());
		} else {
			SWEET_LOG_INFO("SWEET SURF TRACE: id=%u key=%.96s type=%s string=%.96s\n",
			    id, name->getCStringNoCopy(), value ? value->getMetaClass()->getClassName() : "null",
			    string ? string->getCStringNoCopy() : "-");
		}
	}
	if (props->getCount() > count) {
		SWEET_LOG_INFO("SWEET SURF TRACE: id=%u remaining=%u omitted\n", id, props->getCount()-count);
	}
	it->release();
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	char *copy = NULL;
	IOReturn ret;

	if (args->structureInputDescriptor != NULL) {
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > SWEET_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		args->structureInputDescriptor->readBytes(0, copy, len);
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("SWEET SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	SweetSurface *s = sweet_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	ret = sweet_surface_layout(s, props);
	if (ret == kIOReturnSuccess) {
		IOBufferMemoryDescriptor *mem = NULL;
		if ((uint64_t)OSAddAtomic64(s->allocSize, (volatile SInt64 *)&sweet_surface_wired) +
		    s->allocSize <= SWEET_SURFACE_WIRED_MAX) {
			mem = sweet_surface_alloc_zc(s);
			if (mem == NULL) {
				mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
				    kIODirectionInOut | kIOMemoryKernelUserShared, s->allocSize, page_size);
			}
		}
		if (mem == NULL) {
			OSAddAtomic64(-(SInt64)s->allocSize, (volatile SInt64 *)&sweet_surface_wired);
			ret = kIOReturnNoMemory;
		} else {
			bzero(mem->getBytesNoCopy(), s->allocSize);
			/* Flush & evict dirty zero lines from CPU D-cache so non-coherent Adreno 640
			 * renders can never be clobbered by later CPU cache evictions. */
			sweet_surface_dc_civac(mem->getBytesNoCopy(), s->allocSize);
			s->memory = mem;
			s->mapCache = kIOMapDefaultCache;
			if (!sweet_surface_publish(s)) {
				ret = kIOReturnNoResources;
			} else if (s->scanoutPhysAddr != 0) {
				static uint32_t sweet_surf_zc_logged;
				if (sweet_surf_zc_logged < 16u) {
					sweet_surf_zc_logged++;
					SWEET_LOG_INFO("SWEET SURF ZC: planID=D2 id=%u pa=%#llx bytes=%u 1125x2436 BGRA bpr=4608 contiguous32=1\n",
					    s->id, s->scanoutPhysAddr, s->allocSize);
				}
			}
		}
	}
	if (ret != kIOReturnSuccess || sweet_surface_creates_logged < 64) {
		char name[32];
		proc_selfname(name, sizeof(name));
		sweet_surface_creates_logged++;
		uint32_t displayable = props->getObject("IOSurfaceIsDisplayable") != NULL;
		uint32_t gpu = props->getObject("IOSurfaceIsGPUAddressable") != NULL;
		IOLog("SWEET SURF: %s create id %u parent %u %ux%u fmt 0x%x(req 0x%x) bpe %u bpr %u planes %u size %u alloc %u cache %#x offset %u displayable=%u gpu=%u keys %u -> 0x%x\n",
		    name, s->id, s->parentID, s->width, s->height, s->pixelFormat, s->origPixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, s->allocSize, s->cacheMode,
		    s->offset, displayable, gpu, props->getCount(), ret);
	}
	sweet_surface_trace_properties(s->id, props);
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* takes the creator's user count */
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kSweetSurfaceLimits: {
		uint8_t limits[0x18] = { 0 };
		put32(limits, 0x0, SWEET_SURFACE_ROW_ALIGN - 1);
		put32(limits, 0x4, SWEET_SURFACE_ROW_ALIGN - 1);
		limits[0x16] = 1;
		sweet_surf_log_once("sel", selector);
		return sweet_struct_out(args, limits, sizeof(limits));
	}
	case kSweetSurfaceCreate:
		return create(args);
	case kSweetSurfaceLookup: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = sweet_surface_get(s) ? returnSurface(s, args) : kIOReturnNotFound;
			s->release();
		}
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		SweetSurface *s = OSDynamicCast(SweetSurface, obj);
		if (ret == kIOReturnSuccess) {
			ret = (s != NULL && sweet_surface_get(s)) ? returnSurface(s, args) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		sweet_surf_log_once("sel", selector);
		return ret;
	}
	case kSweetSurfaceSetPurgeable: {
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		IOLockLock(sweet_surface_lock);
		uint32_t oldState = s->purgeable;
		if (args->scalarInput[1] != 3u) {
			s->purgeable = (uint32_t)args->scalarInput[1];
		}
		IOLockUnlock(sweet_surface_lock);
		if (args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = oldState;
			args->scalarOutputCount = 1;
		}
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	case kSweetSurfaceCreatePort: {
		SweetSurface *s = sweet_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = sweet_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	default:
		/* Values, notifications, ownership, timestamps...: accept and ignore. */
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			args->scalarOutput[i] = 0;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		sweet_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
}

IOReturn
IOSurfaceRootUserClient::trapUseCount(__unused void *id, __unused void *category,
    void *, void *, void *, void *)
{
	return kIOReturnSuccess;
}

static IOReturn
sweet_surface_seed_out(SweetSurface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)sweet_surface_seed(s)) + 1 :
	    *sweet_surface_seed(s);
	if (seedOut != NULL && copyout(&seed, (user_addr_t)seedOut, sizeof(seed)) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

/* Retained surface this client created or looked up, or NULL. */
static SweetSurface *
sweet_surface_held(IOLock *lock, OSArray *refs, uint32_t id)
{
	SweetSurface *s = NULL;
	IOLockLock(lock);
	for (unsigned int i = 0; i < refs->getCount(); i++) {
		SweetSurfaceRef *ref = (SweetSurfaceRef *)refs->getObject(i);
		if (ref->surface->id == id) {
			s = ref->surface;
			s->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	return s;
}

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	SweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	/* If Adreno 640 (non-coherent SMMU) wrote this surface in DRAM, wait for the
	 * GPU fence and invalidate stale ARM64 CPU D-cache lines before CPU reads/writes. */
	if (__atomic_load_n(&s->gpuDirty, __ATOMIC_ACQUIRE) != 0u) {
		(void)s->waitDrawn(500u);
		uintptr_t kva = s->kernelAddress();
		if (kva != 0u && s->allocSize > 0u) {
			sweet_surface_dc_civac((const void *)kva, s->allocSize);
		}
		__atomic_store_n(&s->gpuDirty, 0u, __ATOMIC_RELEASE);
	}
	const bool writable = !((uintptr_t)options & kIOSurfaceLockReadOnly);
	if (writable) {
		__atomic_store_n(&s->cpuDirty, 1u, __ATOMIC_RELEASE);
	}
	IOReturn ret = sweet_surface_seed_out(s, seedOut, false);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	SweetSurface *s = sweet_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	const bool writable = !((uintptr_t)options & kIOSurfaceLockReadOnly);
	/* Note: bumping seed + setting cpuDirty triggers a single dc civac in
	 * IOQcomAdrenoUserClient::handleGemSubmit right before GPU reads,
	 * avoiding redundant double or per-frame cache flushes on WebKit tiles. */
	IOReturn ret = sweet_surface_seed_out(s, seedOut, writable);
	if (writable && ret == kIOReturnSuccess) {
		__atomic_store_n(&s->cpuDirty, 1u, __ATOMIC_RELEASE);
	}
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	unsigned int index;
	IOLockLock(fLock);
	SweetSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, &index);
	if (ref != NULL && --ref->count == 0) {
		fRefs->removeObject(index);     /* unmaps and drops the user count */
	}
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

static IOExternalTrap sweet_surface_traps[] = {
	[kSweetSurfaceTrapIncrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[kSweetSurfaceTrapDecrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUseCount },
	[kSweetSurfaceTrapLock]          = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kSweetSurfaceTrapUnlock]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	[kSweetSurfaceTrapRelease]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
	[kSweetSurfaceTrapReleaseFailed] = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(sweet_surface_traps) / sizeof(sweet_surface_traps[0])) {
		sweet_surf_log_once("trap", index);
		return NULL;
	}
	sweet_surf_log_once("trap", index);
	*targetP = this;
	return &sweet_surface_traps[index];
}
#endif /* SWEET */
