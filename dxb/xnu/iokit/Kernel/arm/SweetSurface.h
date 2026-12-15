/*
 * Built-in IOSurface for SWEET (see SweetSurface.cpp).
 *
 * Shared with SweetFramebuffer.cpp: the framebuffer looks surfaces up by
 * id when a swap names them and publishes the panel memory itself as the
 * default framebuffer surface.
 */
#ifndef _SWEET_SURFACE_H
#define _SWEET_SURFACE_H

#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>
#include <mach/mach_types.h>

#define SWEET_SURFACE_MAX_PLANES        20

struct sweet_surface_plane {
	uint32_t width, height, bytesPerRow, offset, size;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
};

class SweetSurface : public OSObject {
	OSDeclareDefaultStructors(SweetSurface);

public:
	uint32_t id;
	uint32_t width, height, bytesPerRow, offset, pixelFormat, allocSize;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
	uint32_t cacheMode, planeCount, parentID;
	struct sweet_surface_plane planes[SWEET_SURFACE_MAX_PLANES];

	IOMemoryDescriptor       *memory;       /* pixels (buffer or physical) */
	IOOptionBits              mapCache;     /* cache mode for user mappings */
	IOBufferMemoryDescriptor *state;        /* shared state page, read-only for users */
	IOMemoryMap              *kernelMap;    /* lazily created for kernel copies */
	uint64_t                  scanoutPhysAddr; /* D2: 32-bit contiguous DMA PA, or 0 */
	bool                      scanoutPrepared; /* D2: prepare(kIODirectionInOut) active */
	int8_t                    scanoutPoolSlot; /* D2b: pre-reserved ZC pool slot, or -1 */
	volatile uint32_t         drawn;           /* G3: latest GPU fence writing this surface (0 = idle) */
	volatile uint32_t         gpuDirty;        /* G6: GPU wrote DRAM since last CPU D-cache invalidate */
	volatile uint32_t         cpuDirty;        /* G6: CPU locked/wrote surface since last GPU D-cache clean */
	volatile uint32_t         cleanSeed;       /* G6: latest seed already flushed to DRAM for GPU */
	uint32_t                  origPixelFormat; /* diagnostic: requested format before downgrade */
	uint32_t                  purgeable;       /* IOSurfaceSetPurgeable state */

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;

	/* Kernel address of the pixels (mapped on first use), or 0. */
	uintptr_t kernelAddress();
	/* 32-bit physically contiguous scanout PA for D2 zero-copy, or 0. */
	uint64_t scanoutPhys() const { return scanoutPhysAddr; }
	/* Current shared-state seed counter (0 if unavailable). */
	uint32_t seedValue() const;
	/* G3: Wait for in-flight GPU rendering on this surface before scanout/CPU read. */
	bool waitDrawn(uint32_t timeoutMs = 500u);
};

/* G3: GPU driver registers/unregisters its fence-wait callback (decoupled from SweetSurface). */
typedef bool (*SweetSurfaceGpuWaitFn)(void *ctx, uint32_t fence, uint32_t timeoutMs);
void sweet_surface_register_gpu_wait(SweetSurfaceGpuWaitFn fn, void *ctx);
bool sweet_surface_wait_drawn(SweetSurface *surface, uint32_t timeoutMs = 500u);

/* Retained surface for an id, or NULL. */
SweetSurface *sweet_surface_copy(uint32_t id);

/*
 * Publish physical memory (the panel framebuffer) as a surface. Returns a
 * retained surface that stays in the id table until released by the caller
 * and every user.
 */
SweetSurface *sweet_surface_create_physical(uint64_t phys, uint32_t width,
    uint32_t height, uint32_t bytesPerRow, uint32_t pixelFormat);

/* Send right for the surface in task (IOSurfaceLookupFromMachPort). */
mach_port_name_t sweet_surface_port_in_task(SweetSurface *surface, task_t task);

#endif /* SWEET */
#endif /* _SWEET_SURFACE_H */
