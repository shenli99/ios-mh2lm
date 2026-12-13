/*
 * Qualcomm SM8150 SMEM v12 Shared Memory IOService (H1b).
 */
#include "IOQcomSMEM.h"
#include "IOQcomTcsrMutex.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);

namespace {

struct SmemProcComm {
	uint32_t command;
	uint32_t status;
	uint32_t params[2];
};

struct SmemGlobalEntry {
	uint32_t allocated;
	uint32_t offset;
	uint32_t size;
	uint32_t aux_base;
};

struct SmemHeader {
	SmemProcComm    proc_comm[4];
	uint32_t        version[32];
	uint32_t        initialized;
	uint32_t        free_offset;
	uint32_t        available;
	uint32_t        reserved;
	SmemGlobalEntry toc[kIOQcomSmemDefaultItems];
};

struct SmemPtableEntry {
	uint32_t offset;
	uint32_t size;
	uint32_t flags;
	uint16_t host0;
	uint16_t host1;
	uint32_t cacheline;
	uint32_t reserved[7];
};

struct SmemPtable {
	uint8_t         magic[4]; /* "$TOC" */
	uint32_t        version;
	uint32_t        num_entries;
	uint32_t        reserved[5];
	SmemPtableEntry entry[1];
};

struct SmemPartitionHeader {
	uint8_t  magic[4]; /* "$PRT" */
	uint16_t host0;
	uint16_t host1;
	uint32_t size;
	uint32_t offset_free_uncached;
	uint32_t offset_free_cached;
	uint32_t reserved[3];
};

struct SmemPrivateEntry {
	uint16_t canary; /* 0xa5a5 */
	uint16_t item;
	uint32_t size;   /* includes padding_data */
	uint16_t padding_data;
	uint16_t padding_hdr;
	uint32_t reserved;
};

struct SmemInfo {
	uint8_t  magic[4]; /* "SIII" */
	uint32_t size;
	uint32_t base_addr;
	uint32_t reserved;
	uint16_t num_items;
	uint16_t pad;
};

static_assert(sizeof(SmemPtableEntry) == 48u, "SmemPtableEntry size mismatch");
static_assert(sizeof(SmemPartitionHeader) == 32u, "SmemPartitionHeader size mismatch");
static_assert(sizeof(SmemPrivateEntry) == 16u, "SmemPrivateEntry size mismatch");

static inline void
smemWriteBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void
smemReadBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

static inline uint32_t
alignUpU32(uint32_t val, uint32_t align)
{
	if (align <= 1u) return val;
	uint32_t rem = val % align;
	return rem ? (val + (align - rem)) : val;
}

static bool
smemReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
smemReadReg0(IOService *provider, uint64_t *paOut, uint64_t *sizeOut)
{
	if (!provider || !paOut || !sizeOut) return false;
	IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0);
	if (!mem) return false;
	*paOut   = (uint64_t)mem->getPhysicalAddress();
	*sizeOut = (uint64_t)mem->getLength();
	return (*paOut != 0ULL && *sizeOut != 0ULL);
}

static IOQcomSingletonSlot<IOQcomSMEM> gSmemSlot = { NULL, NULL };

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomSMEM, IOService);

IOQcomSMEM *
IOQcomSMEM::copyController(void)
{
	return gSmemSlot.copy();
}

IONotifier *
IOQcomSMEM::watchController(IOQcomSmemReadyCallback cb, void *ctx)
{
	return ioQcomWatchService<IOQcomSMEM>("IOQcomSMEM", cb, ctx);
}

IOQcomSMEM *
IOQcomSMEM::waitForController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomSMEM>("IOQcomSMEM", gSmemSlot, timeoutNs);
}

bool
IOQcomSMEM::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fProvider = NULL;
	fTcsr = NULL;
	fTcsrNotifier = NULL;
	fBasePa = 0ULL;
	fRegionSize = 0ULL;
	fBase = 0;
	fSblVersion = 0u;
	fSmemMajor = 0u;
	fItemCount = kIOQcomSmemDefaultItems;
	fTocEntries = 0u;
	fPrivatePartMask = 0u;
	fPrivatePartCount = 0u;
	memset(&fGlobalPart, 0, sizeof(fGlobalPart));
	memset(fPrivateParts, 0, sizeof(fPrivateParts));
	fSocInfoFound = false;
	fSocInfoSize = 0u;
	fGetCount = 0ULL;
	fAllocCount = 0ULL;
	fReady = false;
	fPublished = false;
	fStopping = false;
	fSuperStarted = false;
	return true;
}

IOReturn
IOQcomSMEM::parseSmemReadOnlyLocked(void)
{
	const uint8_t *base = (const uint8_t *)fBase;
	const SmemHeader *hdr = (const SmemHeader *)base;
	smemReadBarrier();

	if (hdr->initialized != 1u || hdr->reserved != 0u) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=parse result=%d init=%u rsvd=%#x\n",
		    kIOReturnNotReady, hdr->initialized, hdr->reserved);
		return kIOReturnNotReady;
	}

	fSblVersion = hdr->version[kIOQcomSmemSblVerIndex];
	fSmemMajor  = (fSblVersion >> 16);
	if (fSmemMajor != kIOQcomSmemVerGlobalPart && fSmemMajor != kIOQcomSmemVerGlobalHeap) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=parse result=%d ver=%#x\n",
		    kIOReturnUnsupported, fSblVersion);
		return kIOReturnUnsupported;
	}

	/* Locate $TOC 4 KiB from the end of SMEM region. */
	const uint64_t ptableOff = fRegionSize - kIOQcomSmemPtableTailOff;
	const SmemPtable *pt = (const SmemPtable *)(base + ptableOff);
	if (memcmp(pt->magic, "$TOC", 4) != 0) {
		if (fSmemMajor == kIOQcomSmemVerGlobalPart) {
			SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=parse result=%d detail=bad-toc-magic\n",
			    kIOReturnIOError);
			return kIOReturnIOError;
		}
		fItemCount = kIOQcomSmemDefaultItems;
		return kIOReturnSuccess;
	}
	if (pt->version != 1u) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=parse result=%d detail=bad-toc-ver ver=%u\n",
		    kIOReturnUnsupported, pt->version);
		return kIOReturnUnsupported;
	}

	const uint32_t maxTocEntries =
	    (kIOQcomSmemPtableTailOff - (uint32_t)offsetof(SmemPtable, entry)) /
	    (uint32_t)sizeof(SmemPtableEntry);
	if (pt->num_entries > maxTocEntries) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=parse result=%d detail=toc-overflow n=%u\n",
		    kIOReturnBadArgument, pt->num_entries);
		return kIOReturnBadArgument;
	}
	fTocEntries = pt->num_entries;

	/* Parse optional SIII dynamic item count immediately after TOC entries. */
	fItemCount = kIOQcomSmemDefaultItems;
	uint32_t infoRelOff = (uint32_t)offsetof(SmemPtable, entry) +
	    pt->num_entries * (uint32_t)sizeof(SmemPtableEntry);
	if (infoRelOff + (uint32_t)sizeof(SmemInfo) <= kIOQcomSmemPtableTailOff) {
		const SmemInfo *info = (const SmemInfo *)(base + ptableOff + infoRelOff);
		if (memcmp(info->magic, "SIII", 4) == 0 && info->num_items > 0u &&
		    info->num_items <= kIOQcomSmemMaxItems) {
			fItemCount = info->num_items;
		}
	}

	/* Enumerate global partition (0xfffe) and all APPS (host 0) private partitions. */
	for (uint32_t i = 0u; i < pt->num_entries; ++i) {
		const SmemPtableEntry &e = pt->entry[i];
		if (e.offset == 0u || e.size < sizeof(SmemPartitionHeader)) continue;
		if ((uint64_t)e.offset > fRegionSize || (uint64_t)e.size > fRegionSize - (uint64_t)e.offset) {
			SWEET_LOG_WARN("SWEET SMEM: planID=H1 phase=parse skip-oob idx=%u off=%#x sz=%#x\n",
			    i, e.offset, e.size);
			continue;
		}

		const SmemPartitionHeader *ph = (const SmemPartitionHeader *)(base + e.offset);
		bool isGlobal = (e.host0 == kIOQcomSmemGlobalHost && e.host1 == kIOQcomSmemGlobalHost);
		bool isApps   = (e.host0 == kIOQcomSmemHostApps || e.host1 == kIOQcomSmemHostApps);
		if (!isGlobal && !isApps) continue;

		if (memcmp(ph->magic, "$PRT", 4) != 0 || ph->size != e.size ||
		    ph->offset_free_uncached > ph->size || ph->offset_free_cached > ph->size ||
		    ph->offset_free_uncached > ph->offset_free_cached) {
			SWEET_LOG_WARN("SWEET SMEM: planID=H1 phase=parse bad-prt idx=%u h=%u:%u\n",
			    i, (unsigned)e.host0, (unsigned)e.host1);
			continue;
		}

		IOQcomSmemPartInfo pi;
		memset(&pi, 0, sizeof(pi));
		pi.present      = true;
		pi.host0        = e.host0;
		pi.host1        = e.host1;
		pi.offset       = e.offset;
		pi.size         = e.size;
		pi.cacheline    = e.cacheline ? e.cacheline : 8u;
		pi.freeUncached = ph->offset_free_uncached;
		pi.freeCached   = ph->offset_free_cached;

		if (isGlobal) {
			if (ph->host0 == kIOQcomSmemGlobalHost && ph->host1 == kIOQcomSmemGlobalHost) {
				fGlobalPart = pi;
			}
		} else {
			uint32_t remote = (e.host0 == kIOQcomSmemHostApps) ? e.host1 : e.host0;
			if (remote < kIOQcomSmemHostCount && !fPrivateParts[remote].present &&
			    ((ph->host0 == kIOQcomSmemHostApps && ph->host1 == remote) ||
			     (ph->host1 == kIOQcomSmemHostApps && ph->host0 == remote))) {
				fPrivateParts[remote] = pi;
				fPrivatePartMask |= (1u << remote);
				fPrivatePartCount++;
			}
		}
	}

	if (fSmemMajor == kIOQcomSmemVerGlobalPart && !fGlobalPart.present) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=parse result=%d detail=missing-global-prt\n",
		    kIOReturnNotFound);
		return kIOReturnNotFound;
	}
	return kIOReturnSuccess;
}

bool
IOQcomSMEM::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!smemReadU32Prop(provider, "sweet,smem-abi", &abi) || abi != kIOQcomSmemAbiVersion) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t enabled = 1u;
	(void)PE_parse_boot_argn("sweetsmem", &enabled, sizeof(enabled));
	if (enabled == 0u) {
		SWEET_LOG_INFO("SWEET SMEM: planID=H1 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t pa = 0ULL, sz = 0ULL;
	if (!smemReadReg0(provider, &pa, &sz) || sz < kIOQcomSmemMinRegionSize) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=start result=%d detail=invalid-reg\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (gSmemSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET SMEM: planID=H1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fBasePa     = pa;
	fRegionSize = sz;
	/* Map SMEM with VM_WIMG_WCOMB via ml_io_map_unmappable (never ml_io_map!). */
	fBase = ml_io_map_unmappable((vm_offset_t)fBasePa, (vm_size_t)fRegionSize, VM_WIMG_WCOMB);
	if (!fBase) {
		SWEET_LOG_ERROR("SWEET SMEM: planID=H1 phase=start result=%d detail=map-failed\n",
		    kIOReturnNoMemory);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	provider->retain();
	fProvider = provider;

	IOLockLock(fLock);
	IOReturn rc = parseSmemReadOnlyLocked();
	if (rc == kIOReturnSuccess) {
		/* Purely read-only probe of SMEM_HW_SW_BUILD_ID (item 137), zero TCSR/SMEM writes. */
		void *socPtr = NULL;
		size_t socSz = 0u;
		IOReturn socRc = fGlobalPart.present
		    ? getPrivateItemLocked(fGlobalPart, kIOQcomSmemItemSocInfo, &socPtr, &socSz)
		    : getGlobalHeapItemLocked(kIOQcomSmemItemSocInfo, &socPtr, &socSz);
		if (socRc == kIOReturnSuccess && socPtr && socSz > 0u) {
			fSocInfoFound = true;
			fSocInfoSize  = (uint32_t)socSz;
		}
	}
	IOLockUnlock(fLock);

	if (rc != kIOReturnSuccess) {
		shutdown();
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* Ready-before-publish: bind IOQcomTcsrMutex BEFORE exposing gSmemSlot / registerService().
	 * If TCSR is not yet published, stay quiet and subscribe asynchronously (zero IOSleep polling). */
	IOQcomTcsrMutex *tcsr = IOQcomTcsrMutex::copyController();
	if (tcsr) {
		IOLockLock(fLock);
		fTcsr = tcsr;
		fReady = true;
		IOLockUnlock(fLock);
		if (!publishReady()) {
			shutdown();
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		return true;
	}

	SWEET_LOG_INFO("SWEET SMEM: planID=H1 phase=wait-tcsr result=0 base=%#llx writes=0\n",
	    (unsigned long long)fBasePa);
	IONotifier *notifier = IOQcomTcsrMutex::watchController(&IOQcomSMEM::tcsrMatchedHandler, this);
	if (notifier) {
		bool removeNow = false;
		IOLockLock(fLock);
		if (fStopping || fPublished) {
			removeNow = true;
		} else {
			fTcsrNotifier = notifier;
		}
		IOLockUnlock(fLock);
		if (removeNow) notifier->remove();
	}
	return true;
}

bool
IOQcomSMEM::tcsrMatchedHandler(void *ctx, IOQcomTcsrMutex *tcsr)
{
	IOQcomSMEM *self = (IOQcomSMEM *)ctx;
	if (!self || !tcsr || !self->fLock) return true;

	IOLockLock(self->fLock);
	if (self->fStopping || self->fPublished) {
		IOLockUnlock(self->fLock);
		return false;
	}
	if (!self->fTcsr) {
		tcsr->retain();
		self->fTcsr = tcsr;
	}
	self->fReady = true;
	IOLockUnlock(self->fLock);

	(void)self->publishReady();
	return false;
}

bool
IOQcomSMEM::publishReady(void)
{
	if (!fLock) return false;
	IOLockLock(fLock);
	if (fStopping || fPublished || !fReady || !fTcsr) {
		bool already = fPublished;
		IOLockUnlock(fLock);
		return already;
	}
	fPublished = true;
	IOLockUnlock(fLock);

	if (!gSmemSlot.publish(this)) {
		IOLockLock(fLock);
		fPublished = false;
		fReady = false;
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET SMEM: planID=H1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		return false;
	}

	uint32_t gFree = fGlobalPart.present ? (fGlobalPart.freeCached - fGlobalPart.freeUncached) : 0u;
	SWEET_LOG_INFO(
	    "SWEET SMEM: planID=H1 phase=start result=0 base=%#llx sz=%uKB ver=%#x(v%u) toc=%u items=%u gprt=%u(%uKB/%uKB) pmask=%#x(%u) soc137=%u(%uB) tcsr=1 writes=0\n",
	    (unsigned long long)fBasePa, (unsigned)(fRegionSize >> 10),
	    fSblVersion, fSmemMajor, fTocEntries, fItemCount,
	    fGlobalPart.present ? 1u : 0u, fGlobalPart.size >> 10, gFree >> 10,
	    fPrivatePartMask, fPrivatePartCount,
	    fSocInfoFound ? 1u : 0u, fSocInfoSize);

	setProperty("SweetSmemABI", (unsigned long long)kIOQcomSmemAbiVersion, 32);
	setProperty("SweetSmemVersion", (unsigned long long)fSmemMajor, 32);
	registerService();
	return true;
}

IOReturn
IOQcomSMEM::acquireHwLock(IOQcomTcsrMutex **heldOut)
{
	if (!heldOut) return kIOReturnBadArgument;
	*heldOut = NULL;
	IOQcomTcsrMutex *tcsr = NULL;
	if (fLock) {
		IOLockLock(fLock);
		if (fTcsr && !fStopping) {
			tcsr = fTcsr;
			tcsr->retain();
		}
		IOLockUnlock(fLock);
	}
	if (!tcsr) return kIOReturnNotReady;
	IOReturn rc = tcsr->lock(kIOQcomTcsrMutexSmemLockId, kIOQcomTcsrMutexDefaultMs);
	if (rc != kIOReturnSuccess) {
		tcsr->release();
		return rc;
	}
	*heldOut = tcsr;
	return kIOReturnSuccess;
}

void
IOQcomSMEM::releaseHwLock(IOQcomTcsrMutex *held)
{
	if (!held) return;
	(void)held->unlock(kIOQcomTcsrMutexSmemLockId);
	held->release();
}

IOReturn
IOQcomSMEM::getGlobalHeapItemLocked(uint32_t item, void **ptrOut, size_t *sizeOut) const
{
	if (item >= kIOQcomSmemDefaultItems) return kIOReturnBadArgument;
	const uint8_t *base = (const uint8_t *)fBase;
	const SmemHeader *hdr = (const SmemHeader *)base;
	smemReadBarrier();
	const SmemGlobalEntry &e = hdr->toc[item];
	if (e.allocated == 0u) return kIOReturnNotFound;
	uint32_t auxBase = e.aux_base & 0xfffffffcu;
	if (auxBase != 0u && auxBase != (uint32_t)fBasePa) return kIOReturnNotFound;
	if ((uint64_t)e.offset > fRegionSize || (uint64_t)e.size > fRegionSize - (uint64_t)e.offset) {
		return kIOReturnIOError;
	}
	if (ptrOut)  *ptrOut  = (void *)(base + e.offset);
	if (sizeOut) *sizeOut = (size_t)e.size;
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMEM::getPrivateItemLocked(const IOQcomSmemPartInfo &part, uint32_t item,
    void **ptrOut, size_t *sizeOut) const
{
	uint8_t *pBase = (uint8_t *)fBase + part.offset;
	const SmemPartitionHeader *ph = (const SmemPartitionHeader *)pBase;
	smemReadBarrier();

	uint32_t partSize    = part.size;
	uint32_t uncachedEnd = ph->offset_free_uncached;
	uint32_t cachedEnd   = ph->offset_free_cached;
	if (uncachedEnd < sizeof(SmemPartitionHeader) || uncachedEnd > cachedEnd ||
	    cachedEnd > partSize) {
		return kIOReturnIOError;
	}

	/* 1. Walk uncached list forward from offset sizeof(SmemPartitionHeader) -> uncachedEnd. */
	uint32_t pos = (uint32_t)sizeof(SmemPartitionHeader);
	while (pos + (uint32_t)sizeof(SmemPrivateEntry) <= uncachedEnd) {
		const SmemPrivateEntry *e = (const SmemPrivateEntry *)(pBase + pos);
		if (e->canary != kIOQcomSmemPrivateCanary) {
			return kIOReturnIOError;
		}
		uint32_t hdrStep = (uint32_t)sizeof(SmemPrivateEntry) + (uint32_t)e->padding_hdr;
		uint32_t eSize   = e->size;
		if (hdrStep > uncachedEnd - pos || eSize > uncachedEnd - pos - hdrStep) {
			return kIOReturnIOError;
		}
		if (e->item == item) {
			if (e->padding_data > eSize) return kIOReturnIOError;
			if (ptrOut)  *ptrOut  = (void *)(pBase + pos + hdrStep);
			if (sizeOut) *sizeOut = (size_t)(eSize - e->padding_data);
			return kIOReturnSuccess;
		}
		uint32_t nextPos = pos + hdrStep + eSize;
		if (nextPos <= pos) return kIOReturnIOError;
		pos = nextPos;
	}

	/* 2. Walk cached list backward from partSize -> cachedEnd. */
	if (cachedEnd == partSize) return kIOReturnNotFound;
	uint32_t hdrStride = alignUpU32((uint32_t)sizeof(SmemPrivateEntry), part.cacheline);
	if (hdrStride == 0u || hdrStride > partSize) return kIOReturnIOError;
	uint32_t cpos = partSize - hdrStride;
	while (cpos >= cachedEnd && cpos < partSize) {
		const SmemPrivateEntry *e = (const SmemPrivateEntry *)(pBase + cpos);
		if (e->canary != kIOQcomSmemPrivateCanary) {
			return kIOReturnIOError;
		}
		uint32_t eSize = e->size;
		if (eSize > cpos || (cpos - eSize) < cachedEnd) {
			return kIOReturnIOError;
		}
		if (e->item == item) {
			if (e->padding_data > eSize) return kIOReturnIOError;
			if (ptrOut)  *ptrOut  = (void *)(pBase + cpos - eSize);
			if (sizeOut) *sizeOut = (size_t)(eSize - e->padding_data);
			return kIOReturnSuccess;
		}
		uint32_t backStep = eSize + hdrStride;
		if (backStep > cpos) break;
		cpos -= backStep;
	}
	return kIOReturnNotFound;
}

IOReturn
IOQcomSMEM::allocPrivateItemLocked(const IOQcomSmemPartInfo &part, uint32_t item,
    size_t size, void **ptrOut)
{
	if (size == 0u || size > part.size) return kIOReturnBadArgument;
	uint8_t *pBase = (uint8_t *)fBase + part.offset;
	SmemPartitionHeader *ph = (SmemPartitionHeader *)pBase;
	smemReadBarrier();

	uint32_t partSize    = part.size;
	uint32_t uncachedEnd = ph->offset_free_uncached;
	uint32_t cachedEnd   = ph->offset_free_cached;
	if (uncachedEnd < sizeof(SmemPartitionHeader) || uncachedEnd > cachedEnd ||
	    cachedEnd > partSize) {
		return kIOReturnIOError;
	}

	/* Verify item does not already exist in uncached list. */
	uint32_t pos = (uint32_t)sizeof(SmemPartitionHeader);
	while (pos + (uint32_t)sizeof(SmemPrivateEntry) <= uncachedEnd) {
		const SmemPrivateEntry *e = (const SmemPrivateEntry *)(pBase + pos);
		if (e->canary != kIOQcomSmemPrivateCanary) {
			return kIOReturnIOError;
		}
		uint32_t hdrStep = (uint32_t)sizeof(SmemPrivateEntry) + (uint32_t)e->padding_hdr;
		uint32_t eSize   = e->size;
		if (hdrStep > uncachedEnd - pos || eSize > uncachedEnd - pos - hdrStep) {
			return kIOReturnIOError;
		}
		if (e->item == item) {
			return kIOReturnExclusiveAccess; /* already exists (-EEXIST) */
		}
		uint32_t nextPos = pos + hdrStep + eSize;
		if (nextPos <= pos) return kIOReturnIOError;
		pos = nextPos;
	}
	if (pos > uncachedEnd) return kIOReturnIOError;

	uint32_t alignedSize = alignUpU32((uint32_t)size, 8u);
	uint32_t allocTotal  = (uint32_t)sizeof(SmemPrivateEntry) + alignedSize;
	if (allocTotal < alignedSize || allocTotal >= cachedEnd - pos) {
		return kIOReturnNoSpace;
	}

	SmemPrivateEntry *dst = (SmemPrivateEntry *)(pBase + pos);
	dst->canary       = kIOQcomSmemPrivateCanary;
	dst->item         = (uint16_t)item;
	dst->size         = alignedSize;
	dst->padding_data = (uint16_t)(alignedSize - (uint32_t)size);
	dst->padding_hdr  = 0u;
	dst->reserved     = 0u;

	uint8_t *payload = pBase + pos + sizeof(SmemPrivateEntry);
	memset(payload, 0, alignedSize);

	/* Ensure entry header + zeroed payload are visible before advancing free pointer. */
	smemWriteBarrier();
	ph->offset_free_uncached = pos + allocTotal;
	smemWriteBarrier();

	if (ptrOut) *ptrOut = payload;
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMEM::getItem(uint32_t host, uint32_t item, void **ptrOut, size_t *sizeOut, bool lockHw)
{
	if (ptrOut)  *ptrOut  = NULL;
	if (sizeOut) *sizeOut = 0u;
	if (!fLock) return kIOReturnNotReady;

	IOQcomTcsrMutex *hwLock = NULL;
	if (lockHw) {
		IOReturn lrc = acquireHwLock(&hwLock);
		if (lrc != kIOReturnSuccess) return lrc;
	}

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		releaseHwLock(hwLock);
		return kIOReturnNotReady;
	}
	if (item >= fItemCount) {
		IOLockUnlock(fLock);
		releaseHwLock(hwLock);
		return kIOReturnBadArgument;
	}

	IOReturn rc = kIOReturnNotFound;
	if (host < kIOQcomSmemHostCount && fPrivateParts[host].present) {
		rc = getPrivateItemLocked(fPrivateParts[host], item, ptrOut, sizeOut);
	} else if (fGlobalPart.present) {
		rc = getPrivateItemLocked(fGlobalPart, item, ptrOut, sizeOut);
	} else {
		rc = getGlobalHeapItemLocked(item, ptrOut, sizeOut);
	}
	if (rc == kIOReturnSuccess) {
		fGetCount++;
	}
	IOLockUnlock(fLock);
	releaseHwLock(hwLock);
	return rc;
}

IOReturn
IOQcomSMEM::allocItem(uint32_t host, uint32_t item, size_t size, void **ptrOut)
{
	if (ptrOut) *ptrOut = NULL;
	if (!fLock) return kIOReturnNotReady;
	if (item < kIOQcomSmemFixedItems || size == 0u) return kIOReturnBadArgument;

	IOQcomTcsrMutex *hwLock = NULL;
	IOReturn lrc = acquireHwLock(&hwLock);
	if (lrc != kIOReturnSuccess) return lrc;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		releaseHwLock(hwLock);
		return kIOReturnNotReady;
	}
	if (item >= fItemCount) {
		IOLockUnlock(fLock);
		releaseHwLock(hwLock);
		return kIOReturnBadArgument;
	}

	IOReturn rc = kIOReturnUnsupported;
	if (host < kIOQcomSmemHostCount && fPrivateParts[host].present) {
		rc = allocPrivateItemLocked(fPrivateParts[host], item, size, ptrOut);
	} else if (fGlobalPart.present) {
		rc = allocPrivateItemLocked(fGlobalPart, item, size, ptrOut);
	}
	if (rc == kIOReturnSuccess) {
		fAllocCount++;
	}
	IOLockUnlock(fLock);
	releaseHwLock(hwLock);
	return rc;
}

IOReturn
IOQcomSMEM::getFreeSpace(uint32_t host, uint32_t *freeBytesOut)
{
	if (!freeBytesOut) return kIOReturnBadArgument;
	*freeBytesOut = 0u;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	const IOQcomSmemPartInfo *part = NULL;
	if (host < kIOQcomSmemHostCount && fPrivateParts[host].present) {
		part = &fPrivateParts[host];
	} else if (fGlobalPart.present) {
		part = &fGlobalPart;
	}
	if (!part) {
		IOLockUnlock(fLock);
		return kIOReturnNotFound;
	}
	const SmemPartitionHeader *ph = (const SmemPartitionHeader *)((const uint8_t *)fBase + part->offset);
	smemReadBarrier();
	if (ph->offset_free_cached >= ph->offset_free_uncached) {
		*freeBytesOut = ph->offset_free_cached - ph->offset_free_uncached;
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMEM::virtToPhys(const void *addr, uint64_t *physOut) const
{
	if (!addr || !physOut) return kIOReturnBadArgument;
	*physOut = 0ULL;
	if (!fBase || fRegionSize == 0ULL) return kIOReturnNotReady;
	uintptr_t p = (uintptr_t)addr;
	uintptr_t b = (uintptr_t)fBase;
	if (p < b || (p - b) >= (uintptr_t)fRegionSize) {
		return kIOReturnBadArgument;
	}
	*physOut = fBasePa + (uint64_t)(p - b);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMEM::copyPartitionInfo(uint32_t host, IOQcomSmemPartInfo *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (host == kIOQcomSmemHostAny || host == kIOQcomSmemGlobalHost) {
		*out = fGlobalPart;
	} else if (host < kIOQcomSmemHostCount) {
		*out = fPrivateParts[host];
	} else {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	IOLockUnlock(fLock);
	return out->present ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOQcomSMEM::copySnapshot(IOQcomSmemSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	out->ready            = fReady && !fStopping;
	out->basePa           = fBasePa;
	out->regionSize       = fRegionSize;
	out->sblVersion       = fSblVersion;
	out->smemMajor        = fSmemMajor;
	out->itemCount        = fItemCount;
	out->tocEntries       = fTocEntries;
	out->privatePartMask  = fPrivatePartMask;
	out->privatePartCount = fPrivatePartCount;
	out->hasGlobalPart    = fGlobalPart.present;
	out->globalPartSize   = fGlobalPart.size;
	if (fGlobalPart.present && fBase) {
		const SmemPartitionHeader *ph =
		    (const SmemPartitionHeader *)((const uint8_t *)fBase + fGlobalPart.offset);
		if (ph->offset_free_cached >= ph->offset_free_uncached) {
			out->globalFreeBytes = ph->offset_free_cached - ph->offset_free_uncached;
		}
	}
	out->socInfoFound     = fSocInfoFound;
	out->socInfoSize      = fSocInfoSize;
	out->getCount         = fGetCount;
	out->allocCount       = fAllocCount;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomSMEM::shutdown(void)
{
	gSmemSlot.unpublish(this);
	IONotifier *notifier = NULL;
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady = false;
		fPublished = false;
		notifier = fTcsrNotifier;
		fTcsrNotifier = NULL;
		IOLockUnlock(fLock);
	}
	if (notifier) {
		notifier->remove();
	}
}

void
IOQcomSMEM::releaseResources(void)
{
	if (fBase) {
		ml_io_unmap(fBase, (vm_size_t)fRegionSize);
		fBase = 0;
	}
	if (fTcsr) {
		fTcsr->release();
		fTcsr = NULL;
	}
	if (fProvider) {
		fProvider->release();
		fProvider = NULL;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
}

bool
IOQcomSMEM::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomSMEM::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomSMEM::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
