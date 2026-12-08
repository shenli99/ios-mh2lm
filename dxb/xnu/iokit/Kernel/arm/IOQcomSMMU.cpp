/*
 * Qualcomm SM8150 apps_smmu (ARM SMMU-500 @ 0x15000000) single-writer IOKit driver.
 *
 * S1 contract:
 *   - Zero MMIO write helper in this translation unit (strictly read-only hardware access).
 *   - Permanently reserves all firmware/ABL-occupied SMR and CB slots discovered at arrival.
 *   - Provides token-owned free CB and SMR allocators with exact SMMU-500 Stream-ID
 *     overlap rejection so HLOS consumers can never collide with ABL/MDSS/USB or each other.
 *   - Attached to gIOPowerPlane under IOPMrootDomain (refuses unsolicited OFF).
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomSMMU.h"
#include <IOKit/IOLib.h>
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

static IOQcomSMMU *gSmmuController;
static IOSimpleLock *gSmmuGlobalLock;

static IOSimpleLock *
smmuGlobalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gSmmuGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gSmmuGlobalLock, &expected, fresh,
		    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			lock = fresh;
		} else {
			IOSimpleLockFree(fresh);
			lock = expected;
		}
	}
	return lock;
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

uint32_t
IOQcomSMMU::readRegister(uint32_t off) const
{
	return smmuRead32(fBase, off);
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
IOQcomSMMU::copyController(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gSmmuGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomSMMU *ctrl = gSmmuController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
}

bool
IOQcomSMMU::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fBase = 0;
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
IOQcomSMMU::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	fLock = IOSimpleLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = smmuGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* Single hardware owner: refuse a competing instance before mapping MMIO. */
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gSmmuController != NULL);
	if (!taken) {
		gSmmuController = this;
	}
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET SMMU: planID=S1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fBase = smmuMapMMIO(kIOQcomSmmuPa, kIOQcomSmmuGrSize);
	if (!fBase) {
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gSmmuController == this) gSmmuController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		SWEET_LOG_ERROR("SWEET SMMU: planID=S1 phase=start result=%d detail=map-failed pa=%#x\n",
		    kIOReturnNoMemory, (unsigned)kIOQcomSmmuPa);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* Strictly read-only arrival scan (0 writes). */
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
		SWEET_LOG_ERROR("SWEET SMMU: planID=S1 phase=start result=%d detail=bad-geometry id0=%#x id1=%#x\n",
		    kIOReturnUnsupported, id0, id1);
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gSmmuController == this) gSmmuController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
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

	/* Also reserve any CB arriving with non-zero CBAR (defense-in-depth). */
	for (uint32_t k = 0; k < fNumCb; ++k) {
		uint32_t cbar = readRegister(kIOQcomSmmuGr1CbarBase + k * 4u);
		uint32_t cba2r = readRegister(kIOQcomSmmuGr1Cba2rBase + k * 4u);
		fCbSlots[k].arrivalCbar = cbar;
		fCbSlots[k].arrivalCba2r = cba2r;
		if (cbar != 0u && fCbSlots[k].state == kIOQcomSmmuSlotFree) {
			fCbSlots[k].state = kIOQcomSmmuSlotReserved;
			fCbSlots[k].owner = "firmware";
			fCbSlots[k].firmwareOwned = true;
			fReservedCbCount++;
		}
	}

	saved = IOSimpleLockLockDisableInterrupt(fLock);
	fReady = true;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);

	attachPowerPlane(provider);
	IOQcomSmmuPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	registerService();
	SWEET_LOG_INFO(
	    "SWEET SMMU: planID=S1 phase=start result=0 base=%#x smr=%u res-smr=%u free-smr=%u cb=%u res-cb=%u free-cb=%u scr0=%#x gfsr=%#x reg-conn=%u parent=%s writes=0\n",
	    (unsigned)kIOQcomSmmuPa, fNumSmr, fReservedSmrCount, fNumSmr - fReservedSmrCount,
	    fNumCb, fReservedCbCount, fNumCb - fReservedCbCount,
	    fArrivalScr0, fArrivalGfsr, pmState.registryConnected ? 1u : 0u, pmState.parentName);
	return true;
}

IOReturn
IOQcomSMMU::allocateContextBank(const char *owner, uint32_t *cbOut, uint64_t *tokenOut)
{
	if (!owner || !owner[0] || !cbOut || !tokenOut) return kIOReturnBadArgument;
	*cbOut = 0;
	*tokenOut = 0;
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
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
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNoResources;
	}
	uint64_t token = ++fNextToken;
	if (!token) token = ++fNextToken;
	fCbSlots[chosen].state = kIOQcomSmmuSlotAllocated;
	fCbSlots[chosen].smrRefCount = 0;
	fCbSlots[chosen].token = token;
	fCbSlots[chosen].owner = owner;
	fCbSlots[chosen].firmwareOwned = false;
	*cbOut = chosen;
	*tokenOut = token;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::releaseContextBank(uint32_t cb, uint64_t token)
{
	if (!token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (cb >= fNumCb) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnBadArgument;
	}
	if (fCbSlots[cb].state == kIOQcomSmmuSlotReserved || fCbSlots[cb].firmwareOwned) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	if (fCbSlots[cb].state != kIOQcomSmmuSlotAllocated || fCbSlots[cb].token != token) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	if (fCbSlots[cb].smrRefCount != 0u) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnBusy;
	}
	fCbSlots[cb].state = kIOQcomSmmuSlotFree;
	fCbSlots[cb].token = 0;
	fCbSlots[cb].owner = NULL;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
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
	if ((sid & ~kIOQcomSmmuSidMask) != 0u || (mask & ~kIOQcomSmmuSidMask) != 0u) {
		return kIOReturnBadArgument;
	}
	/* Require canonical masked Stream ID: masked don't-care bits in sid must be zero. */
	if ((sid & mask) != 0u) {
		return kIOReturnBadArgument;
	}
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	if (cb >= fNumCb) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnBadArgument;
	}
	/* Unconditionally protect firmware/ABL CBs (e.g., CB0..CB3, MDSS CB2) and unowned CBs. */
	if (fCbSlots[cb].state != kIOQcomSmmuSlotAllocated ||
	    fCbSlots[cb].firmwareOwned ||
	    fCbSlots[cb].token != cbToken) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}

	/* Reject any masked Stream-ID overlap against reserved or already-allocated SMRs. */
	uint32_t chosen = fNumSmr;
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (fSmrSlots[i].state == kIOQcomSmmuSlotFree) {
			if (chosen >= fNumSmr) chosen = i;
			continue;
		}
		if (streamsOverlap(sid, mask, fSmrSlots[i].sid, fSmrSlots[i].mask)) {
			IOReturn err = fSmrSlots[i].firmwareOwned ? kIOReturnNotPermitted : kIOReturnBusy;
			IOSimpleLockUnlockEnableInterrupt(fLock, saved);
			return err;
		}
	}
	if (chosen >= fNumSmr) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNoResources;
	}

	uint64_t token = ++fNextToken;
	if (!token) token = ++fNextToken;
	fSmrSlots[chosen].state = kIOQcomSmmuSlotAllocated;
	fSmrSlots[chosen].sid = sid;
	fSmrSlots[chosen].mask = mask;
	fSmrSlots[chosen].s2cr = cb & 0xffu; /* planned TRANS -> cb; 0 MMIO writes in S1 */
	fSmrSlots[chosen].type = kIOQcomSmmuS2crTrans;
	fSmrSlots[chosen].cb = cb;
	fSmrSlots[chosen].token = token;
	fSmrSlots[chosen].owner = owner;
	fSmrSlots[chosen].firmwareOwned = false;
	fCbSlots[cb].smrRefCount++;

	*smrOut = chosen;
	*smrTokenOut = token;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::releaseSmr(uint32_t smr, uint64_t smrToken)
{
	if (!smrToken) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (smr >= fNumSmr) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnBadArgument;
	}
	if (fSmrSlots[smr].state == kIOQcomSmmuSlotReserved || fSmrSlots[smr].firmwareOwned) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	if (fSmrSlots[smr].state != kIOQcomSmmuSlotAllocated || fSmrSlots[smr].token != smrToken) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	uint32_t cb = fSmrSlots[smr].cb;
	if (cb < fNumCb && fCbSlots[cb].smrRefCount > 0u) {
		fCbSlots[cb].smrRefCount--;
	}
	memset(&fSmrSlots[smr], 0, sizeof(fSmrSlots[smr]));
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::queryGlobalFault(IOQcomSmmuFaultStatus *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	out->scr0    = readRegister(kIOQcomSmmuGr0Scr0);
	out->gfsr    = readRegister(kIOQcomSmmuGr0Gfsr);
	out->gfsynr0 = readRegister(kIOQcomSmmuGr0Gfsynr0);
	out->gfsynr1 = readRegister(kIOQcomSmmuGr0Gfsynr1);
	out->clientPortDisabled = (out->scr0 & kIOQcomSmmuScr0ClientPd) != 0u;
	out->unidentifiedFault  = (out->scr0 & kIOQcomSmmuScr0Usfcfg) != 0u;
	out->faultActive        = (out->gfsr != 0u);
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::querySmr(uint32_t smr, IOQcomSmmuSmrInfo *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	if (smr >= fNumSmr) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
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
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::queryContextBank(uint32_t cb, IOQcomSmmuCbInfo *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	if (cb >= fNumCb) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnBadArgument;
	}
	out->index         = cb;
	out->state         = fCbSlots[cb].state;
	out->arrivalCbar   = fCbSlots[cb].arrivalCbar;
	out->arrivalCba2r  = fCbSlots[cb].arrivalCba2r;
	out->smrRefCount   = fCbSlots[cb].smrRefCount;
	out->owner         = fCbSlots[cb].owner;
	out->firmwareOwned = fCbSlots[cb].firmwareOwned;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::lookupStream(uint32_t sid, IOQcomSmmuStreamLookup *out)
{
	if (!out || (sid & ~kIOQcomSmmuSidMask) != 0u) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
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
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomSMMU::copySnapshot(IOQcomSmmuSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	out->basePa      = kIOQcomSmmuPa;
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
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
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
	detachPowerPlane();

	IOSimpleLock *glock = __atomic_load_n(&gSmmuGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState gsaved = IOSimpleLockLockDisableInterrupt(glock);
		if (gSmmuController == this) gSmmuController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, gsaved);
	}

	if (!fLock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	fStopping = true;
	fReady = false;
	for (uint32_t i = 0; i < fNumSmr; ++i) {
		if (fSmrSlots[i].state == kIOQcomSmmuSlotAllocated) {
			memset(&fSmrSlots[i], 0, sizeof(fSmrSlots[i]));
		}
	}
	for (uint32_t k = 0; k < fNumCb; ++k) {
		if (fCbSlots[k].state == kIOQcomSmmuSlotAllocated) {
			fCbSlots[k].state = kIOQcomSmmuSlotFree;
			fCbSlots[k].smrRefCount = 0;
			fCbSlots[k].token = 0;
			fCbSlots[k].owner = NULL;
		}
	}
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
}

void
IOQcomSMMU::releaseResources(void)
{
	if (fBase) {
		smmuUnmapMMIO(fBase, kIOQcomSmmuGrSize);
		fBase = 0;
	}
	if (fLock) {
		IOSimpleLockFree(fLock);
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

/* ---- C board startup & read-only fault facade ---- */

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
extern "C" int sweet_smmu_query_fault(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
	(void)a; (void)b; (void)c; (void)d;
	return -1;
}
#endif
