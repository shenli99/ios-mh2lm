/*
 * Qualcomm SM8150 apps_smmu (ARM SMMU-500 @ 0x15000000) single-writer IOKit driver.
 *
 * S1 + S3 + S4 contract:
 *   - 0 MMIO writes at start(): maps GR0+GR1 (0x2000), snapshots geometry and
 *     permanently reserves every firmware/ABL-occupied SMR and CB (CB0..CB3, SMR[0..5]).
 *   - Hardware write helpers physically reject any firmware-owned or unallocated
 *     SMR/CB slot; ABL CB0..CB3 pages are never mapped.
 *   - S3/S4 controlled programming of free CB + SMR with ARM SMMU-500 readback
 *     verification, ASID TLBI sync, sGFSR/CB_FSR fault checks, and coherent 4K DMA/IOVA.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomSMMU.h"
#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);
extern "C" void flush_dcache(vm_offset_t addr, unsigned count, int phys);

enum : unsigned long {
	kIOQcomSmmuPowerStateOff   = 0,
	kIOQcomSmmuPowerStateOn    = 1,
	kIOQcomSmmuPowerStateCount = 2
};

static IOPMPowerState kIOQcomSmmuPowerStates[kIOQcomSmmuPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

class IOQcomSMMUDevice : public IOService {
	OSDeclareDefaultStructors(IOQcomSMMUDevice);
};
OSDefineMetaClassAndStructors(IOQcomSMMUDevice, IOService);

OSDefineMetaClassAndStructors(IOQcomSMMU, IOService);

static IOQcomSingletonSlot<IOQcomSMMU> gAppsSmmuSlot;
static IOQcomSingletonSlot<IOQcomSMMU> gGpuSmmuSlot;

static bool
smmuIsAllowedPa(uint64_t pa)
{
	return pa == (uint64_t)kIOQcomSmmuPa || pa == (uint64_t)kIOQcomGpuSmmuPa;
}

static const char *
smmuNameForPa(vm_offset_t pa)
{
	return (pa == (vm_offset_t)kIOQcomGpuSmmuPa) ? "gpu-smmu" : "apps-smmu";
}

static IOQcomSingletonSlot<IOQcomSMMU> &
smmuSlotForPa(vm_offset_t pa)
{
	return (pa == (vm_offset_t)kIOQcomGpuSmmuPa) ? gGpuSmmuSlot : gAppsSmmuSlot;
}

static vm_offset_t
smmuMapMMIO(vm_offset_t pa, vm_size_t size)
{
	return ml_io_map_unmappable(pa, size, VM_WIMG_IO);
}

static void
smmuUnmapMMIO(vm_offset_t addr, vm_size_t size)
{
	ml_io_unmap(trunc_page(addr), round_page(size + (addr & PAGE_MASK)));
}

static uint32_t
smmuRead32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(const volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
smmuWrite32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static uint64_t
smmuRead64(vm_offset_t base, uint32_t off)
{
	uint64_t v = *(const volatile uint64_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
smmuWrite64(vm_offset_t base, uint32_t off, uint64_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint64_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
smmuCleanRange(void *, const void *va, size_t len)
{
	if (!va || !len) return;
	flush_dcache((vm_offset_t)va, (unsigned)len, 0);
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
smmuKernelAllocPage(void *, uint64_t **vaOut, uint64_t *paOut, void **cookieOut)
{
	if (!vaOut || !paOut || !cookieOut) return false;
	*vaOut = NULL;
	*paOut = 0;
	*cookieOut = NULL;
	IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
	    kIOMemoryMapperNone | kIOMapWriteCombineCache,
	    (mach_vm_size_t)kIOQcomIommuPageSize, 0xffffffffULL);
	if (!bmd) return false;
	if (!bmd->getBytesNoCopy() || bmd->getLength() < kIOQcomIommuPageSize ||
	    bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		bmd->release();
		return false;
	}
	IOByteCount segLen = 0;
	IOPhysicalAddress pa = bmd->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	if (!pa || segLen < kIOQcomIommuPageSize || (pa & kIOQcomIommuPageMask) != 0ULL) {
		bmd->complete(kIODirectionInOut);
		bmd->release();
		return false;
	}
	*vaOut = (uint64_t *)bmd->getBytesNoCopy();
	*paOut = (uint64_t)pa;
	*cookieOut = (void *)bmd;
	return true;
}

static void
smmuKernelFreePage(void *, uint64_t *, uint64_t, void *cookie)
{
	if (!cookie) return;
	IOBufferMemoryDescriptor *bmd = (IOBufferMemoryDescriptor *)cookie;
	bmd->complete(kIODirectionInOut);
	bmd->release();
}

static const IOQcomIommuPageOps kSmmuKernelPageOps = {
	NULL,
	smmuKernelAllocPage,
	smmuKernelFreePage,
	smmuCleanRange,
};

const IOQcomIommuPageOps *
IOQcomSMMU::kernelPageOps(void)
{
	return &kSmmuKernelPageOps;
}

IOReturn
IOQcomSMMU::allocDmaBuffer(size_t size, IOQcomSmmuDmaBuffer *out)
{
	if (!out || size == 0u || (size & (size_t)kIOQcomIommuPageMask) != 0u) {
		return kIOReturnBadArgument;
	}
	memset(out, 0, sizeof(*out));
	IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
	    kIOMemoryMapperNone | kIOMapWriteCombineCache,
	    (mach_vm_size_t)size, 0xffffffffULL);
	if (!bmd) return kIOReturnNoMemory;
	if (!bmd->getBytesNoCopy() || bmd->getLength() < size ||
	    bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		bmd->release();
		return kIOReturnNoMemory;
	}
	IOByteCount segLen = 0;
	IOPhysicalAddress pa = bmd->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	if (!pa || segLen < size || (pa & kIOQcomIommuPageMask) != 0ULL) {
		bmd->complete(kIODirectionInOut);
		bmd->release();
		return kIOReturnNoMemory;
	}
	memset(bmd->getBytesNoCopy(), 0, size);
	smmuCleanRange(NULL, bmd->getBytesNoCopy(), size);
	out->va     = bmd->getBytesNoCopy();
	out->pa     = (uint64_t)pa;
	out->size   = size;
	out->cookie = (void *)bmd;
	return kIOReturnSuccess;
}

void
IOQcomSMMU::freeDmaBuffer(IOQcomSmmuDmaBuffer *buf)
{
	if (!buf) return;
	if (buf->cookie) {
		IOBufferMemoryDescriptor *bmd = (IOBufferMemoryDescriptor *)buf->cookie;
		bmd->complete(kIODirectionInOut);
		bmd->release();
	}
	memset(buf, 0, sizeof(*buf));
}

uint32_t
IOQcomSMMU::readRegister(uint32_t off) const
{
	return smmuRead32(fBase, off);
}

void
IOQcomSMMU::writeGrSmrOrS2crLocked(uint32_t smr, uint32_t off, uint32_t val)
{
	/* Hard guard: NEVER write firmware/ABL SMR[0..5] or S2CR[0..5]. */
	if (smr >= fNumSmr || fSmrSlots[smr].firmwareOwned ||
	    fSmrSlots[smr].state != kIOQcomSmmuSlotAllocated) {
		return;
	}
	if (off != (kIOQcomSmmuGr0SmrBase + smr * 4u) &&
	    off != (kIOQcomSmmuGr0S2crBase + smr * 4u)) {
		return;
	}
	smmuWrite32(fBase, off, val);
	fWriteCount++;
}

void
IOQcomSMMU::writeGr1CbLocked(uint32_t cb, uint32_t off, uint32_t val)
{
	/* Hard guard: NEVER write firmware/ABL CB0..CB3 CBAR/CBA2R. */
	if (cb >= fNumCb || fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].state != kIOQcomSmmuSlotAllocated) {
		return;
	}
	if (off != (kIOQcomSmmuGr1CbarBase + cb * 4u) &&
	    off != (kIOQcomSmmuGr1Cba2rBase + cb * 4u)) {
		return;
	}
	smmuWrite32(fBase, off, val);
	fWriteCount++;
}

uint32_t
IOQcomSMMU::readCb32Locked(uint32_t cb, uint32_t off) const
{
	if (cb >= fNumCb || !fCbSlots[cb].cbBase || off >= fPageSize) return 0u;
	return smmuRead32(fCbSlots[cb].cbBase, off);
}

uint64_t
IOQcomSMMU::readCb64Locked(uint32_t cb, uint32_t off) const
{
	if (cb >= fNumCb || !fCbSlots[cb].cbBase || (off & 7u) != 0u || off + 8u > fPageSize) {
		return 0ULL;
	}
	return smmuRead64(fCbSlots[cb].cbBase, off);
}

void
IOQcomSMMU::writeCb32Locked(uint32_t cb, uint32_t off, uint32_t val)
{
	if (cb >= fNumCb || fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].state != kIOQcomSmmuSlotAllocated ||
	    !fCbSlots[cb].cbBase || off >= fPageSize) {
		return;
	}
	smmuWrite32(fCbSlots[cb].cbBase, off, val);
	fWriteCount++;
}

void
IOQcomSMMU::writeCb64Locked(uint32_t cb, uint32_t off, uint64_t val)
{
	if (cb >= fNumCb || fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].state != kIOQcomSmmuSlotAllocated ||
	    !fCbSlots[cb].cbBase || (off & 7u) != 0u || off + 8u > fPageSize) {
		return;
	}
	smmuWrite64(fCbSlots[cb].cbBase, off, val);
	fWriteCount++;
}

IOReturn
IOQcomSMMU::tlbSyncLocked(uint32_t cb)
{
	if (cb >= fNumCb || fCbSlots[cb].firmwareOwned || !fCbSlots[cb].cbBase) {
		return kIOReturnNotPermitted;
	}
	writeCb32Locked(cb, kIOQcomSmmuCbTlbiasid, (uint32_t)fCbSlots[cb].asid);
	writeCb32Locked(cb, kIOQcomSmmuCbTlbsync, 0u);
	for (uint32_t i = 0; i < kIOQcomSmmuTlbSyncTries; ++i) {
		if ((readCb32Locked(cb, kIOQcomSmmuCbTlbstatus) & kIOQcomSmmuTlbActive) == 0u) {
			return kIOReturnSuccess;
		}
		delay(1);
	}
	return kIOReturnTimeout;
}

bool
IOQcomSMMU::verifyAblSlotsIntactLocked(void) const
{
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (!fSmrSlots[i].firmwareOwned) continue;
		uint32_t smr = readRegister(kIOQcomSmmuGr0SmrBase + i * 4u);
		uint32_t s2cr = readRegister(kIOQcomSmmuGr0S2crBase + i * 4u);
		if (smr != fSmrSlots[i].arrivalSmr || s2cr != fSmrSlots[i].arrivalS2cr) {
			return false;
		}
	}
	for (uint32_t k = 0; k < fNumCb; ++k) {
		if (!fCbSlots[k].firmwareOwned) continue;
		uint32_t cbar = readRegister(kIOQcomSmmuGr1CbarBase + k * 4u);
		uint32_t cba2r = readRegister(kIOQcomSmmuGr1Cba2rBase + k * 4u);
		if (cbar != fCbSlots[k].arrivalCbar || cba2r != fCbSlots[k].arrivalCba2r) {
			return false;
		}
	}
	return true;
}

bool
IOQcomSMMU::streamsOverlap(uint32_t idA, uint32_t maskA, uint32_t idB, uint32_t maskB)
{
	uint32_t a = idA & kIOQcomSmmuSidMask;
	uint32_t b = idB & kIOQcomSmmuSidMask;
	uint32_t care = (~(maskA | maskB)) & kIOQcomSmmuSidMask;
	return ((a ^ b) & care) == 0u;
}

bool
IOQcomSMMU::streamMatches(uint32_t sid, uint32_t smrId, uint32_t smrMask)
{
	uint32_t care = (~smrMask) & kIOQcomSmmuSidMask;
	return (((sid ^ smrId) & kIOQcomSmmuSidMask) & care) == 0u;
}

uint32_t
IOQcomSMMU::decodeAddrSizeBits(uint32_t enc)
{
	static const uint8_t kSizes[6] = { 32, 36, 40, 42, 44, 48 };
	return (enc < 6u) ? (uint32_t)kSizes[enc] : 0u;
}

IOQcomSMMU *
IOQcomSMMU::copyControllerByPa(vm_offset_t physBase)
{
	if (physBase == (vm_offset_t)kIOQcomSmmuPa)    return gAppsSmmuSlot.copy();
	if (physBase == (vm_offset_t)kIOQcomGpuSmmuPa) return gGpuSmmuSlot.copy();
	return NULL;
}

IOQcomSMMU *
IOQcomSMMU::copyController(void)
{
	return gAppsSmmuSlot.copy();
}

IOQcomSMMU *
IOQcomSMMU::copyGpuController(void)
{
	return gGpuSmmuSlot.copy();
}

IONotifier *
IOQcomSMMU::watchController(bool (*cb)(void *ctx, IOQcomSMMU *ctrl), void *ctx)
{
	return ioQcomWatchService<IOQcomSMMU>("IOQcomSMMU", cb, ctx,
	    "sweet,smmu-role", "apps-smmu");
}

IONotifier *
IOQcomSMMU::watchGpuController(bool (*cb)(void *ctx, IOQcomSMMU *ctrl), void *ctx)
{
	return ioQcomWatchService<IOQcomSMMU>("IOQcomSMMU", cb, ctx,
	    "sweet,smmu-role", "gpu-smmu");
}

IOQcomSMMU *
IOQcomSMMU::waitForController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomSMMU>("IOQcomSMMU", gAppsSmmuSlot, timeoutNs,
	    "sweet,smmu-role", "apps-smmu");
}

IOQcomSMMU *
IOQcomSMMU::waitForGpuController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomSMMU>("IOQcomSMMU", gGpuSmmuSlot, timeoutNs,
	    "sweet,smmu-role", "gpu-smmu");
}

uint32_t
IOQcomSMMU::instanceCount(void)
{
	return (gAppsSmmuSlot.isOwned() ? 1u : 0u) + (gGpuSmmuSlot.isOwned() ? 1u : 0u);
}

bool
IOQcomSMMU::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fBase = 0;
	fPhysBase = 0;
	fMapSize = kIOQcomSmmuGrSize;
	fClockGatePa = 0;
	fInstanceName = "apps-smmu";
	fGpuGccCfgAhb = 0;
	fGpuGccMemnoc = 0;
	fGpuGccSnoc = 0;
	fGpuGccDdrss = 0;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fNextToken = 0;
	fNumSmr = 0;
	fNumCb = 0;
	fPageSize = 0;
	fGrHalfSize = 0;
	fOasBits = 0;
	fIasBits = 0;
	fArrivalScr0 = 0;
	fArrivalId0 = 0;
	fArrivalId1 = 0;
	fArrivalId2 = 0;
	fArrivalGfsr = 0;
	fReservedSmrCount = 0;
	fReservedCbCount = 0;
	fWriteCount = 0;
	fPmAttachState = kIOQcomSmmuPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomSmmuPowerStateOn;
	fPmOnCallbacks = 0;
	fPmRefusedTransitions = 0;
	fPmLastRefusal = kIOReturnSuccess;
	fReady = false;
	fDeferredClockGate = false;
	fStopping = false;
	fSuperStarted = false;
	fPmInitialized = false;
	fPmJoined = false;
	fPmRegistered = false;
	fPmStopping = false;
	memset(fSmrSlots, 0, sizeof(fSmrSlots));
	memset(fCbSlots, 0, sizeof(fCbSlots));
	return true;
}

bool
IOQcomSMMU::probeGpuClocksOn(uint32_t *cfgAhbOut, uint32_t *memnocOut,
    uint32_t *snocOut, uint32_t *ddrssOut) const
{
	if (cfgAhbOut) *cfgAhbOut = 0u;
	if (memnocOut) *memnocOut = 0u;
	if (snocOut)   *snocOut = 0u;
	if (ddrssOut)  *ddrssOut = 0u;
	vm_offset_t gccPa = fClockGatePa ? fClockGatePa : (vm_offset_t)kIOQcomGpuSmmuGccPa;
	vm_offset_t gccBase = smmuMapMMIO(gccPa, 0x1000u);
	if (!gccBase) return false;
	/* Strictly 0 writes: check GCC GPU clock branches before touching 0x02ca0000. */
	uint32_t cfgAhb = smmuRead32(gccBase, kIOQcomGpuSmmuGccOffAhb);
	uint32_t memnoc = smmuRead32(gccBase, kIOQcomGpuSmmuGccOffMem);
	uint32_t snoc   = smmuRead32(gccBase, kIOQcomGpuSmmuGccOffSnoc);
	uint32_t ddrss  = smmuRead32(gccBase, kIOQcomGpuSmmuGccOffDdr);
	smmuUnmapMMIO(gccBase, 0x1000u);
	if (cfgAhbOut) *cfgAhbOut = cfgAhb;
	if (memnocOut) *memnocOut = memnoc;
	if (snocOut)   *snocOut = snoc;
	if (ddrssOut)  *ddrssOut = ddrss;
	/* Only allow GPU SMMU MMIO reads when cfg_ahb AND memnoc/ddrss clocks are unhalted. */
	return ((cfgAhb & kIOQcomGpuSmmuCbcrOff) == 0u) &&
	       ((memnoc & kIOQcomGpuSmmuCbcrOff) == 0u) &&
	       ((ddrss  & kIOQcomGpuSmmuCbcrOff) == 0u);
}

IOReturn
IOQcomSMMU::scanArrivalHardwareLocked(void)
{
	if (!fBase) return kIOReturnNotReady;
	/* Strictly read-only arrival scan (0 writes at start). */
	uint32_t scr0 = readRegister(kIOQcomSmmuGr0Scr0);
	uint32_t id0  = readRegister(kIOQcomSmmuGr0Id0);
	uint32_t id1  = readRegister(kIOQcomSmmuGr0Id1);
	uint32_t id2  = readRegister(kIOQcomSmmuGr0Id2);
	uint32_t gfsr = readRegister(kIOQcomSmmuGr0Gfsr);

	uint32_t numSmr = id0 & 0xffu;
	uint32_t numCb  = id1 & 0xffu;
	uint32_t pageSize = (id1 & 0x80000000u) ? 65536u : 4096u;
	uint32_t numPagesExp = ((id1 >> 28) & 0x7u) + 1u;

	if (numSmr == 0u || numSmr > kIOQcomSmmuMaxSmr ||
	    numCb == 0u || numCb > kIOQcomSmmuMaxCb ||
	    pageSize != 4096u || numPagesExp > 16u) {
		SWEET_LOG_ERROR("SWEET SMMU: planID=%s phase=start result=%d detail=bad-geometry base=%#x id0=%#x id1=%#x\n",
		    (fPhysBase == (vm_offset_t)kIOQcomGpuSmmuPa) ? "S5" : "S1",
		    kIOReturnUnsupported, (unsigned)fPhysBase, id0, id1);
		return kIOReturnUnsupported;
	}

	fNumSmr = numSmr;
	fNumCb = numCb;
	fPageSize = pageSize;
	fGrHalfSize = pageSize << numPagesExp;
	fIasBits = decodeAddrSizeBits(id2 & 0xfu);
	fOasBits = decodeAddrSizeBits((id2 >> 4) & 0xfu);
	fArrivalScr0 = scr0;
	fArrivalId0 = id0;
	fArrivalId1 = id1;
	fArrivalId2 = id2;
	fArrivalGfsr = gfsr;
	fReservedSmrCount = 0;
	fReservedCbCount = 0;

	/* Lock every firmware/ABL-valid SMR and its target CB. */
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		uint32_t smr = readRegister(kIOQcomSmmuGr0SmrBase + i * 4u);
		uint32_t s2cr = readRegister(kIOQcomSmmuGr0S2crBase + i * 4u);
		if ((smr & kIOQcomSmmuSmrValid) == 0u) continue;
		uint32_t type = (s2cr >> 16) & 0x3u;
		uint32_t cb = s2cr & 0xffu;
		fSmrSlots[i].state = kIOQcomSmmuSlotReserved;
		fSmrSlots[i].sid = smr & kIOQcomSmmuSidMask;
		fSmrSlots[i].mask = (smr >> 16) & kIOQcomSmmuSidMask;
		fSmrSlots[i].arrivalSmr = smr;
		fSmrSlots[i].arrivalS2cr = s2cr;
		fSmrSlots[i].s2cr = s2cr;
		fSmrSlots[i].type = type;
		fSmrSlots[i].cb = cb;
		fSmrSlots[i].owner = "firmware";
		fSmrSlots[i].firmwareOwned = true;
		fReservedSmrCount++;
		if (type == kIOQcomSmmuS2crTrans && cb < fNumCb) {
			if (fCbSlots[cb].state == kIOQcomSmmuSlotFree) {
				fCbSlots[cb].state = kIOQcomSmmuSlotReserved;
				fCbSlots[cb].owner = "firmware";
				fCbSlots[cb].firmwareOwned = true;
				fReservedCbCount++;
			}
			fCbSlots[cb].smrRefCount++;
		}
	}

	/* Also reserve any CB arriving with non-zero CBAR (defense-in-depth).
	 * On gpu-smmu (0x02ca0000) after normal slumber (gpu_cx_gdsc skip-disable),
	 * unprogramContextBank() clears SCTLR=0 & CBA2R=0 while Stage-1-only views may
	 * retain non-zero CBAR.TYPE; require cba2r != 0 on gpu-smmu so waking from
	 * slumber never falsely locks out our own CB0/CB1. */
	for (uint32_t k = 0; k < fNumCb; ++k) {
		uint32_t cbar = readRegister(kIOQcomSmmuGr1CbarBase + k * 4u);
		uint32_t cba2r = readRegister(kIOQcomSmmuGr1Cba2rBase + k * 4u);
		fCbSlots[k].arrivalCbar = cbar;
		fCbSlots[k].arrivalCba2r = cba2r;
		bool activeUnref = (fPhysBase == (vm_offset_t)kIOQcomGpuSmmuPa)
		    ? (cbar != 0u && cba2r != 0u)
		    : (cbar != 0u);
		if (activeUnref && fCbSlots[k].state == kIOQcomSmmuSlotFree) {
			fCbSlots[k].state = kIOQcomSmmuSlotReserved;
			fCbSlots[k].owner = "firmware";
			fCbSlots[k].firmwareOwned = true;
			fReservedCbCount++;
		}
	}

	fReady = true;
	fDeferredClockGate = false;
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::activateDeferredHardware(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fReady) {
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	if (!fDeferredClockGate || fPhysBase != (vm_offset_t)kIOQcomGpuSmmuPa) {
		IOLockUnlock(fLock);
		return kIOReturnUnsupported;
	}
	if (!probeGpuClocksOn(&fGpuGccCfgAhb, &fGpuGccMemnoc, &fGpuGccSnoc, &fGpuGccDdrss)) {
		SWEET_LOG_ERROR("SWEET SMMU: planID=G1 phase=gpu-smmu-clk-gate result=%d ahb=0x%x mem=0x%x snoc=0x%x ddr=0x%x\n",
		    kIOReturnNotReady, fGpuGccCfgAhb, fGpuGccMemnoc, fGpuGccSnoc, fGpuGccDdrss);
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	fBase = smmuMapMMIO(fPhysBase, kIOQcomSmmuGrSize);
	if (!fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	IOReturn rc = scanArrivalHardwareLocked();
	if (rc != kIOReturnSuccess) {
		smmuUnmapMMIO(fBase, kIOQcomSmmuGrSize);
		fBase = 0;
		IOLockUnlock(fLock);
		return rc;
	}
	/* Cold-reset gpu-smmu arrives with SCR0.CLIENTPD=1 (bypass all). Clear CLIENTPD
	 * and enable fault reporting (USFCFG|SMCFCFG|GFRE|GCFGFRE) so GMU/GPU streams
	 * translate cleanly through programmed Stage-1 context banks. */
	if ((fArrivalScr0 & kIOQcomSmmuScr0ClientPd) != 0u) {
		if (fArrivalGfsr != 0u) {
			smmuWrite32(fBase, kIOQcomSmmuGr0Gfsr, fArrivalGfsr);
			fWriteCount++;
		}
		uint32_t wantScr0 = (fArrivalScr0 & ~kIOQcomSmmuScr0ClientPd) |
		    kIOQcomSmmuScr0Gfre | kIOQcomSmmuScr0Gcfgfre |
		    kIOQcomSmmuScr0Usfcfg | kIOQcomSmmuScr0Smcfcfg;
		smmuWrite32(fBase, kIOQcomSmmuGr0Scr0, wantScr0);
		fWriteCount++;
		uint32_t rbScr0 = readRegister(kIOQcomSmmuGr0Scr0);
		fArrivalScr0 = rbScr0;
		if ((rbScr0 & kIOQcomSmmuScr0ClientPd) != 0u) {
			SWEET_LOG_ERROR("SWEET SMMU: planID=G1 phase=gpu-smmu-enable result=%d scr0=0x%x\n",
			    kIOReturnIOError, rbScr0);
			smmuUnmapMMIO(fBase, kIOQcomSmmuGrSize);
			fBase = 0;
			fReady = false;
			fDeferredClockGate = true;
			IOLockUnlock(fLock);
			return kIOReturnIOError;
		}
	}
	SWEET_LOG_INFO("SWEET SMMU: planID=G1 phase=gpu-smmu-active result=0 smrs=%u cbs=%u gr-half=0x%x scr0=0x%x\n",
	    fNumSmr, fNumCb, fGrHalfSize, fArrivalScr0);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::deactivateDeferredHardware(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (fPhysBase != (vm_offset_t)kIOQcomGpuSmmuPa) {
		IOLockUnlock(fLock);
		return kIOReturnUnsupported;
	}
	if (!fReady && fDeferredClockGate && !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (fSmrSlots[i].state == kIOQcomSmmuSlotAllocated || fSmrSlots[i].hwProgrammed) {
			IOLockUnlock(fLock);
			return kIOReturnBusy;
		}
	}
	for (uint32_t i = 0; i < fNumCb; ++i) {
		if (fCbSlots[i].state == kIOQcomSmmuSlotAllocated || fCbSlots[i].hwProgrammed) {
			IOLockUnlock(fLock);
			return kIOReturnBusy;
		}
	}
	if (fBase) {
		smmuUnmapMMIO(fBase, kIOQcomSmmuGrSize);
		fBase = 0;
	}
	memset(fSmrSlots, 0, sizeof(fSmrSlots));
	memset(fCbSlots, 0, sizeof(fCbSlots));
	fReady = false;
	fDeferredClockGate = true;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

bool
IOQcomSMMU::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	fLock = IOLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	vm_offset_t mapPa = kIOQcomSmmuPa;
	vm_size_t mapSize = kIOQcomSmmuGrSize;
	vm_offset_t clkGatePa = 0;
#if defined(KERNEL)
	if (IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0)) {
		uint64_t pa = (uint64_t)mem->getPhysicalAddress();
		uint64_t sz = (uint64_t)mem->getLength();
		if (!smmuIsAllowedPa(pa) || sz < kIOQcomSmmuGrSize) {
			SWEET_LOG_ERROR("SWEET SMMU: planID=S1 phase=start result=%d detail=invalid-adt-reg pa=%#llx sz=%#llx\n",
			    kIOReturnBadArgument, (unsigned long long)pa, (unsigned long long)sz);
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		mapPa = (vm_offset_t)pa;
		mapSize = (vm_size_t)sz;
	}
	if (mapPa == (vm_offset_t)kIOQcomGpuSmmuPa) {
		if (IODeviceMemory *clkMem = provider->getDeviceMemoryWithIndex(1)) {
			clkGatePa = (vm_offset_t)clkMem->getPhysicalAddress();
		} else {
			clkGatePa = (vm_offset_t)kIOQcomGpuSmmuGccPa;
		}
	}
#endif
	fPhysBase = mapPa;
	fMapSize = mapSize;
	fClockGatePa = clkGatePa;
	fInstanceName = smmuNameForPa(mapPa);
	bool isGpu = (mapPa == (vm_offset_t)kIOQcomGpuSmmuPa);
	IOQcomSingletonSlot<IOQcomSMMU> &slot = smmuSlotForPa(mapPa);

	/* Fast pre-check before touching MMIO (atomic publish happens ONLY after
	 * hardware scan + fReady = true, strictly before registerService()). */
	if (slot.isOwned()) {
		SWEET_LOG_WARN("SWEET SMMU: planID=%s phase=start result=%d detail=already-owned base=%#x\n",
		    isGpu ? "S5" : "S1", kIOReturnBusy, (unsigned)mapPa);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* S5 clock-gate safety guard: never dereference gpu_smmu (0x02ca0000) while
	 * GCC GPU AHB/MEMNOC/DDRSS branches are gated (prevents bus SError/watchdog). */
	if (isGpu && !probeGpuClocksOn(&fGpuGccCfgAhb, &fGpuGccMemnoc, &fGpuGccSnoc, &fGpuGccDdrss)) {
		IOLockLock(fLock);
		fDeferredClockGate = true;
		fReady = false;
		IOLockUnlock(fLock);

		attachPowerPlane(provider);
		IOQcomSmmuPowerPlaneState pmState;
		memset(&pmState, 0, sizeof(pmState));
		copyPowerPlaneState(&pmState);

		if (!slot.publish(this)) {
			shutdown();
			SWEET_LOG_WARN("SWEET SMMU: planID=S5 phase=start result=%d detail=already-owned base=%#x\n",
			    kIOReturnBusy, (unsigned)mapPa);
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}

#if defined(KERNEL)
		setProperty("sweet,smmu-role", fInstanceName);
#endif
		registerService();
		SWEET_LOG_INFO(
		    "SWEET SMMU: planID=S5 phase=start result=0 name=%s base=%#x clk-on=0 deferred=1 cfg-ahb=%#x memnoc=%#x snoc=%#x ddrss=%#x reg-conn=%u parent=%s writes=0\n",
		    fInstanceName, (unsigned)fPhysBase,
		    fGpuGccCfgAhb, fGpuGccMemnoc, fGpuGccSnoc, fGpuGccDdrss,
		    pmState.registryConnected ? 1u : 0u, pmState.parentName);
		return true;
	}

	fBase = smmuMapMMIO(mapPa, kIOQcomSmmuGrSize);
	if (!fBase) {
		SWEET_LOG_ERROR("SWEET SMMU: planID=%s phase=start result=%d detail=map-failed pa=%#x\n",
		    isGpu ? "S5" : "S1", kIOReturnNoMemory, (unsigned)mapPa);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOLockLock(fLock);
	IOReturn scanRc = scanArrivalHardwareLocked();
	IOLockUnlock(fLock);
	if (scanRc != kIOReturnSuccess) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	attachPowerPlane(provider);
	IOQcomSmmuPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	/* Ready-before-publish contract: publish into role-specific slot ONLY after
	 * scanArrivalHardwareLocked() has set fReady = true, and BEFORE registerService(). */
	if (!slot.publish(this)) {
		shutdown();
		SWEET_LOG_WARN("SWEET SMMU: planID=%s phase=start result=%d detail=already-owned base=%#x\n",
		    isGpu ? "S5" : "S1", kIOReturnBusy, (unsigned)mapPa);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

#if defined(KERNEL)
	setProperty("sweet,smmu-role", fInstanceName);
#endif
	registerService();
	if (isGpu) {
		SWEET_LOG_INFO(
		    "SWEET SMMU: planID=S5 phase=start result=0 name=%s base=%#x clk-on=1 smr=%u res-smr=%u free-smr=%u cb=%u res-cb=%u free-cb=%u scr0=%#x gfsr=%#x reg-conn=%u parent=%s writes=0\n",
		    fInstanceName, (unsigned)fPhysBase, fNumSmr, fReservedSmrCount, fNumSmr - fReservedSmrCount,
		    fNumCb, fReservedCbCount, fNumCb - fReservedCbCount,
		    fArrivalScr0, fArrivalGfsr, pmState.registryConnected ? 1u : 0u, pmState.parentName);
	} else {
		SWEET_LOG_INFO(
		    "SWEET SMMU: planID=S1 phase=start result=0 base=%#x smr=%u res-smr=%u free-smr=%u cb=%u res-cb=%u free-cb=%u scr0=%#x gfsr=%#x reg-conn=%u parent=%s writes=0\n",
		    (unsigned)fPhysBase, fNumSmr, fReservedSmrCount, fNumSmr - fReservedSmrCount,
		    fNumCb, fReservedCbCount, fNumCb - fReservedCbCount,
		    fArrivalScr0, fArrivalGfsr, pmState.registryConnected ? 1u : 0u, pmState.parentName);
	}
	return true;
}

IOReturn
IOQcomSMMU::allocateContextBank(const char *owner, uint32_t *cbOut, uint64_t *tokenOut)
{
	if (!owner || !owner[0] || !cbOut || !tokenOut) return kIOReturnBadArgument;
	*cbOut = 0;
	*tokenOut = 0;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	uint32_t chosen = fNumCb;
	for (uint32_t k = 0; k < fNumCb; ++k) {
		if (fCbSlots[k].state == kIOQcomSmmuSlotFree) {
			chosen = k;
			break;
		}
	}
	if (chosen >= fNumCb) {
		IOLockUnlock(fLock);
		return kIOReturnNoResources;
	}
	uint64_t token = ++fNextToken;
	if (!token) token = ++fNextToken;
	fCbSlots[chosen].state = kIOQcomSmmuSlotAllocated;
	fCbSlots[chosen].smrRefCount = 0;
	fCbSlots[chosen].hwSmrRefCount = 0;
	fCbSlots[chosen].asid = (uint16_t)(chosen + 1u);
	fCbSlots[chosen].token = token;
	fCbSlots[chosen].cbBase = 0;
	fCbSlots[chosen].owner = owner;
	fCbSlots[chosen].firmwareOwned = false;
	fCbSlots[chosen].hwProgrammed = false;
	*cbOut = chosen;
	*tokenOut = token;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::allocateSpecificContextBank(uint32_t cb, const char *owner, uint64_t *tokenOut)
{
	if (!owner || !owner[0] || !tokenOut) return kIOReturnBadArgument;
	*tokenOut = 0;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (cb >= fNumCb) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fCbSlots[cb].state != kIOQcomSmmuSlotFree || fCbSlots[cb].firmwareOwned) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}
	uint64_t token = ++fNextToken;
	if (!token) token = ++fNextToken;
	fCbSlots[cb].state = kIOQcomSmmuSlotAllocated;
	fCbSlots[cb].smrRefCount = 0;
	fCbSlots[cb].hwSmrRefCount = 0;
	fCbSlots[cb].asid = (uint16_t)(cb + 1u);
	fCbSlots[cb].token = token;
	fCbSlots[cb].cbBase = 0;
	fCbSlots[cb].owner = owner;
	fCbSlots[cb].firmwareOwned = false;
	fCbSlots[cb].hwProgrammed = false;
	*tokenOut = token;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::releaseContextBank(uint32_t cb, uint64_t token)
{
	if (!token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (cb >= fNumCb) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fCbSlots[cb].state == kIOQcomSmmuSlotReserved || fCbSlots[cb].firmwareOwned) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (fCbSlots[cb].state != kIOQcomSmmuSlotAllocated || fCbSlots[cb].token != token) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (fCbSlots[cb].smrRefCount != 0u || fCbSlots[cb].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}
	fCbSlots[cb].state = kIOQcomSmmuSlotFree;
	fCbSlots[cb].token = 0;
	fCbSlots[cb].asid = 0;
	fCbSlots[cb].owner = NULL;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::allocateSmr(uint32_t sid, uint32_t mask, uint32_t cb, uint64_t cbToken,
    const char *owner, uint32_t *smrOut, uint64_t *smrTokenOut)
{
	if (!owner || !owner[0] || !smrOut || !smrTokenOut || !cbToken) {
		return kIOReturnBadArgument;
	}
	*smrOut = 0;
	*smrTokenOut = 0;
	if ((sid & ~kIOQcomSmmuSidMask) != 0u || (mask & ~kIOQcomSmmuSidMask) != 0u ||
	    (sid & mask) != 0u) {
		return kIOReturnBadArgument;
	}
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (cb >= fNumCb) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fCbSlots[cb].state != kIOQcomSmmuSlotAllocated ||
	    fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].token != cbToken) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}

	uint32_t chosen = fNumSmr;
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (fSmrSlots[i].state == kIOQcomSmmuSlotFree) {
			if (chosen >= fNumSmr) chosen = i;
			continue;
		}
		if (streamsOverlap(sid, mask, fSmrSlots[i].sid, fSmrSlots[i].mask)) {
			IOReturn err = fSmrSlots[i].firmwareOwned ? kIOReturnNotPermitted : kIOReturnBusy;
			IOLockUnlock(fLock);
			return err;
		}
	}
	if (chosen >= fNumSmr) {
		IOLockUnlock(fLock);
		return kIOReturnNoResources;
	}

	uint64_t token = ++fNextToken;
	if (!token) token = ++fNextToken;
	fSmrSlots[chosen].state = kIOQcomSmmuSlotAllocated;
	fSmrSlots[chosen].sid = sid;
	fSmrSlots[chosen].mask = mask;
	fSmrSlots[chosen].s2cr = cb & 0xffu;
	fSmrSlots[chosen].type = kIOQcomSmmuS2crTrans;
	fSmrSlots[chosen].cb = cb;
	fSmrSlots[chosen].token = token;
	fSmrSlots[chosen].owner = owner;
	fSmrSlots[chosen].firmwareOwned = false;
	fSmrSlots[chosen].hwProgrammed = false;
	fCbSlots[cb].smrRefCount++;

	*smrOut = chosen;
	*smrTokenOut = token;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::releaseSmr(uint32_t smr, uint64_t smrToken)
{
	if (!smrToken) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (smr >= fNumSmr) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fSmrSlots[smr].state == kIOQcomSmmuSlotReserved || fSmrSlots[smr].firmwareOwned) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (fSmrSlots[smr].state != kIOQcomSmmuSlotAllocated || fSmrSlots[smr].token != smrToken) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (fSmrSlots[smr].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}
	uint32_t cb = fSmrSlots[smr].cb;
	if (cb < fNumCb && fCbSlots[cb].smrRefCount > 0u) {
		fCbSlots[cb].smrRefCount--;
	}
	memset(&fSmrSlots[smr], 0, sizeof(fSmrSlots[smr]));
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

/* ---- S3 / S4 Controlled Hardware Programming ---- */

IOReturn
IOQcomSMMU::programContextBank(uint32_t cb, uint64_t cbToken,
    const IOQcomIommuContextRegs &regs)
{
	if (!cbToken) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (cb >= fNumCb) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fCbSlots[cb].state != kIOQcomSmmuSlotAllocated ||
	    fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].token != cbToken) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (fCbSlots[cb].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}

	vm_offset_t cbPa = fPhysBase + (vm_offset_t)fGrHalfSize +
	    (vm_offset_t)cb * (vm_offset_t)fPageSize;
	vm_offset_t cbBase = smmuMapMMIO(cbPa, fPageSize);
	if (!cbBase) {
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	fCbSlots[cb].cbBase = cbBase;
	fCbSlots[cb].asid = regs.asid;

	/* Exact ARM SMMU-500 programming sequence (vendor arm-smmu.c:1933-2019). */
	writeGr1CbLocked(cb, kIOQcomSmmuGr1Cba2rBase + cb * 4u, kIOQcomSmmuCba2rRw64);
	writeGr1CbLocked(cb, kIOQcomSmmuGr1CbarBase + cb * 4u, kIOQcomSmmuCbarS1Bypass);

	/* TTBCR2 and TTBCR MUST be written before TTBR0/TTBR1. */
	writeCb32Locked(cb, kIOQcomSmmuCbTtbcr2, regs.tcr2);
	writeCb32Locked(cb, kIOQcomSmmuCbTtbcr, regs.tcr);
	writeCb64Locked(cb, kIOQcomSmmuCbTtbr0, regs.ttbr0);
	writeCb64Locked(cb, kIOQcomSmmuCbTtbr1, 0ULL);
	writeCb32Locked(cb, kIOQcomSmmuCbMair0, regs.mair0);
	writeCb32Locked(cb, kIOQcomSmmuCbMair1, regs.mair1);
	writeCb32Locked(cb, kIOQcomSmmuCbActlr, 0u);

	/* Clear any stale arrival CB_FSR fault bits (and stalled SS via CB_RESUME). */
	uint32_t staleFsr = readCb32Locked(cb, kIOQcomSmmuCbFsr);
	if ((staleFsr & kIOQcomSmmuFsrFaultMask) != 0u) {
		writeCb32Locked(cb, kIOQcomSmmuCbFsr, staleFsr & kIOQcomSmmuFsrFaultMask);
		if ((staleFsr & kIOQcomSmmuFsrSs) != 0u) {
			writeCb32Locked(cb, kIOQcomSmmuCbResume, kIOQcomSmmuCbResumeTerminate);
		}
	}
	writeCb32Locked(cb, kIOQcomSmmuCbSctlr, regs.sctlr);

	IOReturn syncRc = tlbSyncLocked(cb);
	uint32_t rbCba2r = readRegister(kIOQcomSmmuGr1Cba2rBase + cb * 4u);
	uint32_t rbCbar  = readRegister(kIOQcomSmmuGr1CbarBase + cb * 4u);
	uint64_t rbTtbr0 = readCb64Locked(cb, kIOQcomSmmuCbTtbr0);
	uint32_t rbSctlr = readCb32Locked(cb, kIOQcomSmmuCbSctlr);
	uint32_t rbFsr   = readCb32Locked(cb, kIOQcomSmmuCbFsr);

	bool ok = (syncRc == kIOReturnSuccess) &&
	    ((rbCba2r & 1u) == 1u) &&
	    ((rbCbar & 0x00030000u) == (1u << 16)) &&
	    (rbTtbr0 == regs.ttbr0) &&
	    ((rbSctlr & 1u) == (regs.sctlr & 1u)) &&
	    ((rbFsr & kIOQcomSmmuFsrFaultMask) == 0u);
	if (!ok) {
		SWEET_LOG_WARN(
		    "SWEET SMMU: planID=S3S4 phase=cb-diag cb=%u sync=%d cba2r=%#x cbar=%#x ttbr0=%#llx/%#llx sctlr=%#x/%#x fsr=%#x/%#x\n",
		    cb, syncRc, rbCba2r, rbCbar,
		    (unsigned long long)rbTtbr0, (unsigned long long)regs.ttbr0,
		    rbSctlr, regs.sctlr, staleFsr, rbFsr);
		writeCb32Locked(cb, kIOQcomSmmuCbSctlr, 0u);
		writeGr1CbLocked(cb, kIOQcomSmmuGr1CbarBase + cb * 4u, 0u);
		writeGr1CbLocked(cb, kIOQcomSmmuGr1Cba2rBase + cb * 4u, 0u);
		smmuUnmapMMIO(cbBase, fPageSize);
		fCbSlots[cb].cbBase = 0;
		IOLockUnlock(fLock);
		return (syncRc != kIOReturnSuccess) ? syncRc : kIOReturnIOError;
	}

	fCbSlots[cb].hwProgrammed = true;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::unprogramContextBank(uint32_t cb, uint64_t cbToken)
{
	if (!cbToken) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (cb >= fNumCb) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fCbSlots[cb].state != kIOQcomSmmuSlotAllocated ||
	    fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].token != cbToken) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (!fCbSlots[cb].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fCbSlots[cb].hwSmrRefCount != 0u) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}

	/*
	 * Disable translation (SCTLR=0) and flush ASID TLB; on Stage-1-only NS
	 * views (ID0.S2TS==0 on SM8150 apps_smmu), CBAR.TYPE cannot be forced to
	 * S2_TRANS (0b00), so matching vendor arm-smmu.c:1926 we clear SCTLR=0,
	 * clear CBA2R=0, and verify SCTLR.M == 0 on readback.
	 */
	writeCb32Locked(cb, kIOQcomSmmuCbSctlr, 0u);
	(void)tlbSyncLocked(cb);
	writeGr1CbLocked(cb, kIOQcomSmmuGr1Cba2rBase + cb * 4u, 0u);
	if (fPhysBase == (vm_offset_t)kIOQcomGpuSmmuPa) {
		writeGr1CbLocked(cb, kIOQcomSmmuGr1CbarBase + cb * 4u, 0u);
	}

	uint32_t rbSctlr = readCb32Locked(cb, kIOQcomSmmuCbSctlr);
	uint32_t rbCbar  = readRegister(kIOQcomSmmuGr1CbarBase + cb * 4u);
	if ((rbSctlr & 1u) != 0u) {
		SWEET_LOG_WARN(
		    "SWEET SMMU: planID=S3S4 phase=unbind-diag kind=cb cb=%u sctlr=%#x cbar=%#x\n",
		    cb, rbSctlr, rbCbar);
	}
	if (fCbSlots[cb].cbBase) {
		smmuUnmapMMIO(fCbSlots[cb].cbBase, fPageSize);
		fCbSlots[cb].cbBase = 0;
	}
	fCbSlots[cb].hwProgrammed = false;
	IOLockUnlock(fLock);
	return ((rbSctlr & 1u) == 0u) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn
IOQcomSMMU::programSmr(uint32_t smr, uint64_t smrToken)
{
	if (!smrToken) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (smr >= fNumSmr) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fSmrSlots[smr].state != kIOQcomSmmuSlotAllocated ||
	    fSmrSlots[smr].firmwareOwned ||
	    fSmrSlots[smr].token != smrToken) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (fSmrSlots[smr].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}
	uint32_t cb = fSmrSlots[smr].cb;
	if (cb >= fNumCb || fCbSlots[cb].firmwareOwned || !fCbSlots[cb].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}

	uint32_t s2crVal = ((fSmrSlots[smr].type & 0x3u) << 16) | (cb & 0xffu);
	uint32_t smrVal  = kIOQcomSmmuSmrValid |
	    ((fSmrSlots[smr].mask & kIOQcomSmmuSidMask) << 16) |
	    (fSmrSlots[smr].sid & kIOQcomSmmuSidMask);

	/* Write S2CR BEFORE setting SMR VALID so stream never transiently hits CB0! */
	writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0S2crBase + smr * 4u, s2crVal);
	writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0SmrBase + smr * 4u, smrVal);

	uint32_t rbS2cr = readRegister(kIOQcomSmmuGr0S2crBase + smr * 4u);
	uint32_t rbSmr  = readRegister(kIOQcomSmmuGr0SmrBase + smr * 4u);
	if (rbS2cr != s2crVal || rbSmr != smrVal) {
		SWEET_LOG_WARN(
		    "SWEET SMMU: planID=S3S4 phase=smr-diag smr=%u cb=%u s2cr=%#x/%#x smrval=%#x/%#x\n",
		    smr, cb, rbS2cr, s2crVal, rbSmr, smrVal);
		writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0SmrBase + smr * 4u, 0u);
		writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0S2crBase + smr * 4u, 0u);
		IOLockUnlock(fLock);
		return kIOReturnIOError;
	}

	fSmrSlots[smr].s2cr = s2crVal;
	fSmrSlots[smr].hwProgrammed = true;
	fCbSlots[cb].hwSmrRefCount++;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::unprogramSmr(uint32_t smr, uint64_t smrToken)
{
	if (!smrToken) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (smr >= fNumSmr) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	if (fSmrSlots[smr].state != kIOQcomSmmuSlotAllocated ||
	    fSmrSlots[smr].firmwareOwned ||
	    fSmrSlots[smr].token != smrToken) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	if (!fSmrSlots[smr].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}

	/* Clear SMR VALID FIRST, verify readback, then clear S2CR and TLBI sync. */
	writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0SmrBase + smr * 4u, 0u);
	uint32_t rbSmr = readRegister(kIOQcomSmmuGr0SmrBase + smr * 4u);
	if ((rbSmr & kIOQcomSmmuSmrValid) != 0u) {
		SWEET_LOG_WARN(
		    "SWEET SMMU: planID=S3S4 phase=unbind-diag kind=smr smr=%u val=%#x\n",
		    smr, rbSmr);
	}
	writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0S2crBase + smr * 4u, 0u);
	uint32_t cb = fSmrSlots[smr].cb;
	if (cb < fNumCb && fCbSlots[cb].hwProgrammed) {
		(void)tlbSyncLocked(cb);
	}
	if (cb < fNumCb && fCbSlots[cb].hwSmrRefCount > 0u) {
		fCbSlots[cb].hwSmrRefCount--;
	}
	fSmrSlots[smr].hwProgrammed = false;
	IOLockUnlock(fLock);
	return ((rbSmr & kIOQcomSmmuSmrValid) == 0u) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn
IOQcomSMMU::tlbSyncContextBank(uint32_t cb, uint64_t cbToken)
{
	if (!cbToken) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping || cb >= fNumCb || fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].state != kIOQcomSmmuSlotAllocated ||
	    fCbSlots[cb].token != cbToken || !fCbSlots[cb].hwProgrammed) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}
	IOReturn rc = tlbSyncLocked(cb);
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomSMMU::mapDmaBuffer(IOQcomIommuDomain *domain, uint32_t cb, uint64_t cbToken,
    uint64_t iova, uint32_t flags, IOQcomSmmuDmaBuffer *buf)
{
	if (!domain || !buf || !buf->va || !buf->pa || !buf->size || buf->mapped) {
		return kIOReturnBadArgument;
	}
	IOReturn rc = domain->map(iova, buf->pa, (uint64_t)buf->size, flags);
	if (rc != kIOReturnSuccess) return rc;
	buf->iova = iova;
	buf->mapped = true;
	if (cbToken) {
		/* Best-effort TLBI if CB is already programmed on hardware. */
		(void)tlbSyncContextBank(cb, cbToken);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::unmapDmaBuffer(IOQcomIommuDomain *domain, uint32_t cb, uint64_t cbToken,
    IOQcomSmmuDmaBuffer *buf)
{
	if (!domain || !buf || !buf->mapped) return kIOReturnBadArgument;
	IOReturn rc = domain->unmap(buf->iova, (uint64_t)buf->size);
	if (rc != kIOReturnSuccess) return rc;
	buf->iova = 0;
	buf->mapped = false;
	if (cbToken) {
		(void)tlbSyncContextBank(cb, cbToken);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::runS3S4Qup2Verification(IOQcomSmmuS3S4Report *out)
{
	IOQcomSmmuS3S4Report rep;
	memset(&rep, 0, sizeof(rep));

	IOQcomSmmuFaultStatus fsBefore;
	IOReturn rc = queryGlobalFault(&fsBefore);
	if (rc != kIOReturnSuccess) {
		if (out) *out = rep;
		return rc;
	}
	rep.gfsrBefore = fsBefore.gfsr;

	uint32_t cb = 0, smrGpi = 0, smrSe = 0;
	uint64_t cbTok = 0, smrGpiTok = 0, smrSeTok = 0;
	IOQcomIommuDomain domain;
	IOQcomSmmuDmaBuffer dmaBuf;
	memset(&dmaBuf, 0, sizeof(dmaBuf));
	bool cbAlloc = false, cbProg = false, gpiAlloc = false, gpiProg = false;
	bool seAlloc = false, seProg = false, domInit = false, ablMidOk = true;

	do {
		rc = allocateContextBank("qup2-s3s4", &cb, &cbTok);
		if (rc != kIOReturnSuccess) break;
		cbAlloc = true;
		rep.cb = cb;
		rep.asid = (uint16_t)(cb + 1u);

		rc = domain.init(kIOQcomIommuDomainStage1, rep.asid, kernelPageOps());
		if (rc != kIOReturnSuccess) break;
		domInit = true;

		rc = allocDmaBuffer((size_t)kIOQcomIommuPageSize, &dmaBuf);
		if (rc != kIOReturnSuccess) break;
		rep.dmaPa = dmaBuf.pa;
		rep.iova  = (uint64_t)kIOQcomSmmuQup2IovaBase;

		rc = mapDmaBuffer(&domain, cb, 0, rep.iova,
		    kIOQcomIommuProtRead | kIOQcomIommuProtWrite, &dmaBuf);
		if (rc != kIOReturnSuccess) break;

		uint64_t walkPa = 0;
		rc = domain.translate(rep.iova, &walkPa);
		if (rc != kIOReturnSuccess || walkPa != rep.dmaPa) {
			rc = kIOReturnIOError;
			break;
		}

		IOQcomIommuContextRegs regs;
		rc = domain.buildContextRegs(&regs);
		if (rc != kIOReturnSuccess) break;

		rc = programContextBank(cb, cbTok, regs);
		if (rc != kIOReturnSuccess) break;
		cbProg = true;

		rc = allocateSmr(kIOQcomSmmuSidQup2Gpi, 0u, cb, cbTok, "qup2-gpi", &smrGpi, &smrGpiTok);
		if (rc != kIOReturnSuccess) break;
		gpiAlloc = true;
		rep.smrGpi = smrGpi;

		rc = programSmr(smrGpi, smrGpiTok);
		if (rc != kIOReturnSuccess) break;
		gpiProg = true;

		rc = allocateSmr(kIOQcomSmmuSidQup2Se, 0u, cb, cbTok, "qup2-se", &smrSe, &smrSeTok);
		if (rc != kIOReturnSuccess) break;
		seAlloc = true;
		rep.smrSe = smrSe;

		rc = programSmr(smrSe, smrSeTok);
		if (rc != kIOReturnSuccess) break;
		seProg = true;

		/* Read back programmed CB + fault state + verify ABL SMR[0..5]/CB0..CB3 intact. */
		IOLockLock(fLock);
		rep.ttbr0Readback = readCb64Locked(cb, kIOQcomSmmuCbTtbr0);
		rep.sctlrReadback = readCb32Locked(cb, kIOQcomSmmuCbSctlr);
		rep.cbFsr         = readCb32Locked(cb, kIOQcomSmmuCbFsr);
		ablMidOk          = verifyAblSlotsIntactLocked();
		rep.ablIntact     = ablMidOk;
		IOLockUnlock(fLock);

		IOQcomSmmuFaultStatus fsMid;
		(void)queryGlobalFault(&fsMid);
		SWEET_LOG_INFO(
		    "SWEET SMMU: planID=S3S4 phase=bind result=0 cb=%u asid=%u smr=%u,%u iova=%#llx pa=%#llx ttbr0=%#llx sctlr=%#x cbfsr=%#x gfsr=%#x\n",
		    rep.cb, (unsigned)rep.asid, rep.smrGpi, rep.smrSe,
		    (unsigned long long)rep.iova, (unsigned long long)rep.dmaPa,
		    (unsigned long long)rep.ttbr0Readback, rep.sctlrReadback,
		    rep.cbFsr, fsMid.gfsr);

		if (!ablMidOk || (rep.cbFsr & kIOQcomSmmuFsrFaultMask) != 0u || fsMid.gfsr != 0u) {
			rc = kIOReturnIOError;
		}
	} while (false);

	/* Strict reverse teardown: unprogram SMRs -> unprogram CB -> release slots -> free DMA & PT. */
	IOReturn tearRc = kIOReturnSuccess;
	if (seProg)  { IOReturn r = unprogramSmr(smrSe, smrSeTok);   if (tearRc == kIOReturnSuccess) tearRc = r; }
	if (seAlloc) { IOReturn r = releaseSmr(smrSe, smrSeTok);     if (tearRc == kIOReturnSuccess) tearRc = r; }
	if (gpiProg) { IOReturn r = unprogramSmr(smrGpi, smrGpiTok); if (tearRc == kIOReturnSuccess) tearRc = r; }
	if (gpiAlloc){ IOReturn r = releaseSmr(smrGpi, smrGpiTok);   if (tearRc == kIOReturnSuccess) tearRc = r; }
	if (cbProg)  { IOReturn r = unprogramContextBank(cb, cbTok); if (tearRc == kIOReturnSuccess) tearRc = r; }
	if (cbAlloc) { IOReturn r = releaseContextBank(cb, cbTok);   if (tearRc == kIOReturnSuccess) tearRc = r; }
	if (dmaBuf.mapped && domInit) (void)unmapDmaBuffer(&domain, cb, 0, &dmaBuf);
	freeDmaBuffer(&dmaBuf);
	if (domInit) domain.destroy();

	IOQcomSmmuFaultStatus fsAfter;
	(void)queryGlobalFault(&fsAfter);
	IOLockLock(fLock);
	bool intactAfter = verifyAblSlotsIntactLocked();
	rep.writes = fWriteCount;
	IOLockUnlock(fLock);

	rep.gfsrAfter = fsAfter.gfsr;
	rep.ablIntact = ablMidOk && intactAfter;
	IOReturn finalRc = (rc != kIOReturnSuccess) ? rc : tearRc;
	if (finalRc == kIOReturnSuccess && (!rep.ablIntact || rep.gfsrAfter != 0u)) {
		finalRc = kIOReturnIOError;
	}
	rep.passed = (finalRc == kIOReturnSuccess);

	SWEET_LOG_INFO(
	    "SWEET SMMU: planID=S3S4 phase=verify-unbind result=%d abl-intact=%u cb=%u gfsr=%#x writes=%u\n",
	    finalRc, rep.ablIntact ? 1u : 0u, rep.cb, rep.gfsrAfter, rep.writes);

	if (out) *out = rep;
	return finalRc;
}

/* ---- Read-only Diagnostics ---- */

IOReturn
IOQcomSMMU::queryGlobalFault(IOQcomSmmuFaultStatus *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	out->scr0    = readRegister(kIOQcomSmmuGr0Scr0);
	out->gfsr    = readRegister(kIOQcomSmmuGr0Gfsr);
	out->gfsynr0 = readRegister(kIOQcomSmmuGr0Gfsynr0);
	out->gfsynr1 = readRegister(kIOQcomSmmuGr0Gfsynr1);
	out->clientPortDisabled = (out->scr0 & kIOQcomSmmuScr0ClientPd) != 0u;
	out->unidentifiedFault  = (out->scr0 & kIOQcomSmmuScr0Usfcfg) != 0u;
	out->faultActive        = (out->gfsr != 0u);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::queryContextFault(uint32_t cb, IOQcomSmmuCbFaultStatus *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || cb >= fNumCb || !fCbSlots[cb].hwProgrammed || !fCbSlots[cb].cbBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	out->fsr         = readCb32Locked(cb, kIOQcomSmmuCbFsr);
	out->far         = readCb64Locked(cb, kIOQcomSmmuCbFar);
	out->fsynr0      = readCb32Locked(cb, kIOQcomSmmuCbFsynr0);
	out->sctlr       = readCb32Locked(cb, kIOQcomSmmuCbSctlr);
	out->faultActive = ((out->fsr & kIOQcomSmmuFsrFaultMask) != 0u);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::querySmr(uint32_t smr, IOQcomSmmuSmrInfo *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (smr >= fNumSmr) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	out->index         = smr;
	out->state         = fSmrSlots[smr].state;
	out->sid           = fSmrSlots[smr].sid;
	out->mask          = fSmrSlots[smr].mask;
	out->s2cr          = fSmrSlots[smr].s2cr;
	out->type          = fSmrSlots[smr].type;
	out->cb            = fSmrSlots[smr].cb;
	out->owner         = fSmrSlots[smr].owner;
	out->firmwareOwned = fSmrSlots[smr].firmwareOwned;
	out->hwProgrammed  = fSmrSlots[smr].hwProgrammed;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::queryContextBank(uint32_t cb, IOQcomSmmuCbInfo *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (cb >= fNumCb) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	out->index         = cb;
	out->state         = fCbSlots[cb].state;
	out->arrivalCbar   = fCbSlots[cb].arrivalCbar;
	out->arrivalCba2r  = fCbSlots[cb].arrivalCba2r;
	out->smrRefCount   = fCbSlots[cb].smrRefCount;
	out->hwSmrRefCount = fCbSlots[cb].hwSmrRefCount;
	out->owner         = fCbSlots[cb].owner;
	out->firmwareOwned = fCbSlots[cb].firmwareOwned;
	out->hwProgrammed  = fCbSlots[cb].hwProgrammed;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::lookupStream(uint32_t sid, IOQcomSmmuStreamLookup *out)
{
	if (!out || (sid & ~kIOQcomSmmuSidMask) != 0u) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (fSmrSlots[i].state == kIOQcomSmmuSlotFree) continue;
		if (streamMatches(sid, fSmrSlots[i].sid, fSmrSlots[i].mask)) {
			out->found         = true;
			out->firmwareOwned = fSmrSlots[i].firmwareOwned;
			out->smrIndex      = i;
			out->smrSid        = fSmrSlots[i].sid;
			out->smrMask       = fSmrSlots[i].mask;
			out->type          = fSmrSlots[i].type;
			out->cb            = fSmrSlots[i].cb;
			out->owner         = fSmrSlots[i].owner;
			break;
		}
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::copySnapshot(IOQcomSmmuSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	out->basePa      = (uint32_t)fPhysBase;
	out->numSmr      = fNumSmr;
	out->numCb       = fNumCb;
	out->pageSize    = fPageSize;
	out->grHalfSize  = fGrHalfSize;
	out->oasBits     = fOasBits;
	out->iasBits     = fIasBits;
	out->scr0        = readRegister(kIOQcomSmmuGr0Scr0);
	out->id0         = fArrivalId0;
	out->id1         = fArrivalId1;
	out->id2         = fArrivalId2;
	out->gfsr        = readRegister(kIOQcomSmmuGr0Gfsr);
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (fSmrSlots[i].state == kIOQcomSmmuSlotReserved) out->reservedSmrCount++;
		else if (fSmrSlots[i].state == kIOQcomSmmuSlotAllocated) out->allocatedSmrCount++;
		else out->freeSmrCount++;
	}
	for (uint32_t k = 0; k < fNumCb; ++k) {
		if (fCbSlots[k].state == kIOQcomSmmuSlotReserved) out->reservedCbCount++;
		else if (fCbSlots[k].state == kIOQcomSmmuSlotAllocated) out->allocatedCbCount++;
		else out->freeCbCount++;
	}
	out->writeCount = fWriteCount;
	out->ready = true;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

/* ---- IOKit Power Plane (gIOPowerPlane) ---- */

bool
IOQcomSMMU::probePowerParent(char *nameBuf, unsigned nameSize) const
{
	if (!nameBuf || !nameSize) return false;
	nameBuf[0] = '\0';
	const IORegistryPlane *plane = gIOPowerPlane;
	if (!plane) return false;
	IORegistryEntry *parent = getParentEntry(plane);
	if (!parent) return false;
	const char *pname = parent->getName();
	if (pname && !strcmp(pname, "IOPowerConnection")) {
		IORegistryEntry *grand = parent->getParentEntry(plane);
		if (grand) parent = grand;
	}
	const char *finalName = parent->getName();
	if (!finalName || !finalName[0]) finalName = "unknown";
	strlcpy(nameBuf, finalName, nameSize);
	return true;
}

void
IOQcomSMMU::fillPowerPlaneState(IOQcomSmmuPowerPlaneState *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = (uint32_t)kIOQcomSmmuPowerStateCount;
	out->currentState       = fPmCurrentState;
	out->onCallbacks        = fPmOnCallbacks;
	out->refusedTransitions = fPmRefusedTransitions;
	out->lastRefusal        = fPmLastRefusal;
	out->pmInitialized      = fPmInitialized;
	out->joinedTree         = fPmJoined;
	out->registeredDriver   = fPmRegistered;
	out->offSupported       = false;
	strlcpy(out->parentName, "none", sizeof(out->parentName));
}

bool
IOQcomSMMU::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) {
		fPmAttachState = kIOQcomSmmuPmFailed;
		return false;
	}
	IOLockLock(fPmLock);
	if (fPmStopping) {
		IOLockUnlock(fPmLock);
		return false;
	}
	if (fPmAttachState == kIOQcomSmmuPmAttached) {
		IOLockUnlock(fPmLock);
		return true;
	}
	if (provider && !fPmProvider) {
		provider->retain();
		fPmProvider = provider;
	}
	IOLockUnlock(fPmLock);

	IOService *pmParent = getPMRootDomain();
	if (!pmParent) {
		IOLockLock(fPmLock);
		if (!fPmStopping && fPmAttachState != kIOQcomSmmuPmAttached) {
			fPmAttachState = kIOQcomSmmuPmDeferred;
		}
		IOLockUnlock(fPmLock);
		return false;
	}

	PMinit();
	pmParent->joinPMtree(this);
	IOReturn regRc = registerPowerDriver(this, kIOQcomSmmuPowerStates,
	    kIOQcomSmmuPowerStateCount);
	if (regRc != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomSmmuPmFailed;
		fPmLastRefusal = regRc;
		IOLockUnlock(fPmLock);
		return false;
	}

	IOLockLock(fPmLock);
	if (fPmStopping) {
		IOLockUnlock(fPmLock);
		PMstop();
		return false;
	}
	fPmInitialized = true;
	fPmJoined = true;
	fPmRegistered = true;
	fPmCurrentState = (uint32_t)kIOQcomSmmuPowerStateOn;
	fPmAttachState = kIOQcomSmmuPmAttached;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomSMMU::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = (!fPmStopping && fPmAttachState == kIOQcomSmmuPmDeferred);
	IOService *prov = fPmProvider;
	if (need && prov) prov->retain();
	IOLockUnlock(fPmLock);
	if (!need) return false;
	bool ok = attachPowerPlane(prov);
	if (prov) prov->release();
	return ok;
}

void
IOQcomSMMU::detachPowerPlane(void)
{
	bool needStop = false;
	IOService *prov = NULL;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmStopping = true;
		needStop = fPmInitialized;
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomSmmuPmStopped;
		prov = fPmProvider;
		fPmProvider = NULL;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
	if (prov) prov->release();
}

IOReturn
IOQcomSMMU::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || fPmAttachState == kIOQcomSmmuPmStopped) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnNotReady;
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kIOQcomSmmuPowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomSmmuPowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomSmmuPowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomSMMU::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities;
	(void)whatDevice;
	if (stateNumber >= kIOQcomSmmuPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomSmmuPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomSMMU::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities;
	(void)stateNumber;
	(void)whatDevice;
	return kIOPMAckImplied;
}

IOReturn
IOQcomSMMU::copyPowerPlaneState(IOQcomSmmuPowerPlaneState *out)
{
	if (!out) return kIOReturnBadArgument;
	retryPowerPlaneAttach();
	if (!fPmLock) {
		fillPowerPlaneState(out);
		return kIOReturnNotReady;
	}
	IOLockLock(fPmLock);
	fillPowerPlaneState(out);
	bool attached = (fPmAttachState == kIOQcomSmmuPmAttached && fPmInitialized);
	IOLockUnlock(fPmLock);
	if (attached) {
		char pname[32];
		if (probePowerParent(pname, sizeof(pname))) {
			out->registryConnected = true;
			strlcpy(out->parentName, pname, sizeof(out->parentName));
		}
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::requestPowerPlaneTransition(unsigned long targetState, IOQcomSmmuPowerPlaneState *out)
{
	retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return (rc == kIOPMAckImplied) ? kIOReturnSuccess : rc;
}

/* ---- Teardown ---- */

void
IOQcomSMMU::shutdown(void)
{
	gAppsSmmuSlot.unpublish(this);
	gGpuSmmuSlot.unpublish(this);
	detachPowerPlane();

	if (!fLock) return;
	IOLockLock(fLock);
	fStopping = true;
	fReady = false;
	/* Unprogram any remaining HLOS-owned SMRs before CBs; never touch firmware slots. */
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (fSmrSlots[i].state == kIOQcomSmmuSlotAllocated && !fSmrSlots[i].firmwareOwned) {
			if (fSmrSlots[i].hwProgrammed && fBase) {
				writeGrSmrOrS2crLocked(i, kIOQcomSmmuGr0SmrBase + i * 4u, 0u);
				writeGrSmrOrS2crLocked(i, kIOQcomSmmuGr0S2crBase + i * 4u, 0u);
			}
			memset(&fSmrSlots[i], 0, sizeof(fSmrSlots[i]));
		}
	}
	for (uint32_t k = 0; k < fNumCb; ++k) {
		if (fCbSlots[k].state == kIOQcomSmmuSlotAllocated && !fCbSlots[k].firmwareOwned) {
			if (fCbSlots[k].hwProgrammed && fCbSlots[k].cbBase) {
				writeCb32Locked(k, kIOQcomSmmuCbSctlr, 0u);
				(void)tlbSyncLocked(k);
				if (fBase) {
					writeGr1CbLocked(k, kIOQcomSmmuGr1CbarBase + k * 4u, 0u);
					writeGr1CbLocked(k, kIOQcomSmmuGr1Cba2rBase + k * 4u, 0u);
				}
			}
			if (fCbSlots[k].cbBase) {
				smmuUnmapMMIO(fCbSlots[k].cbBase, fPageSize);
				fCbSlots[k].cbBase = 0;
			}
			fCbSlots[k].state = kIOQcomSmmuSlotFree;
			fCbSlots[k].smrRefCount = 0;
			fCbSlots[k].hwSmrRefCount = 0;
			fCbSlots[k].token = 0;
			fCbSlots[k].owner = NULL;
			fCbSlots[k].hwProgrammed = false;
		}
	}
	IOLockUnlock(fLock);
}

void
IOQcomSMMU::releaseResources(void)
{
	if (fBase) {
		smmuUnmapMMIO(fBase, kIOQcomSmmuGrSize);
		fBase = 0;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	if (fPmLock) {
		IOLockFree(fPmLock);
		fPmLock = NULL;
	}
}

bool
IOQcomSMMU::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomSMMU::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomSMMU::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

/* ---- C board startup & verification / fault facades ---- */

extern "C" int
sweet_smmu_start(void)
{
	IOQcomSMMU *existing = IOQcomSMMU::copyController();
	if (existing) {
		existing->release();
		return 0;
	}
	IOService *platform = IOService::getPlatform();
	if (!platform) return -1;
	IOQcomSMMUDevice *nub = OSTypeAlloc(IOQcomSMMUDevice);
	if (!nub) return -1;
	if (!nub->init() || !nub->attach(platform)) {
		nub->release();
		return -1;
	}
	nub->setName("apps-smmu");
	nub->registerService(kIOServiceSynchronous);
	nub->release();

	IOQcomSMMU *ctrl = IOQcomSMMU::copyController();
	if (!ctrl) return -1;
	ctrl->release();
	return 0;
}

extern "C" int
sweet_smmu_verify_s3_s4(void)
{
	IOQcomSMMU *ctrl = IOQcomSMMU::copyController();
	if (!ctrl) return -1;
	IOQcomSmmuStreamLookup lk;
	memset(&lk, 0, sizeof(lk));
	if (ctrl->lookupStream(kIOQcomSmmuSidQup2Gpi, &lk) == kIOReturnSuccess &&
	    lk.found && !lk.firmwareOwned) {
		SWEET_LOG_DEBUG("SWEET SMMU: planID=S3S4 phase=skip result=0 detail=live-qup2-consumer sid=%#x smr=%u cb=%u\n",
		    (unsigned)kIOQcomSmmuSidQup2Gpi, lk.smrIndex, lk.cb);
		ctrl->release();
		return 0;
	}
	IOReturn rc = ctrl->runS3S4Qup2Verification(NULL);
	ctrl->release();
	return (rc == kIOReturnSuccess) ? 0 : -1;
}

extern "C" int
sweet_smmu_query_fault(uint32_t *scr0_out, uint32_t *gfsr_out,
    uint32_t *gfsynr0_out, uint32_t *gfsynr1_out)
{
	if (!scr0_out || !gfsr_out || !gfsynr0_out || !gfsynr1_out) return -1;
	IOQcomSMMU *ctrl = IOQcomSMMU::copyController();
	if (!ctrl) return -1;
	IOQcomSmmuFaultStatus st;
	IOReturn rc = ctrl->queryGlobalFault(&st);
	ctrl->release();
	if (rc != kIOReturnSuccess) return -1;
	*scr0_out    = st.scr0;
	*gfsr_out    = st.gfsr;
	*gfsynr0_out = st.gfsynr0;
	*gfsynr1_out = st.gfsynr1;
	return 0;
}

#else
#include <stdint.h>
extern "C" int sweet_smmu_start(void) { return -1; }
extern "C" int sweet_smmu_verify_s3_s4(void) { return -1; }
extern "C" int sweet_smmu_query_fault(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
	(void)a; (void)b; (void)c; (void)d;
	return -1;
}
#endif
