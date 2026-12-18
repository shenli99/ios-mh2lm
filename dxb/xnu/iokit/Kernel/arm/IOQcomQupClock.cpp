/*
 * Qualcomm SM8150 QUPv3_2 GCC clock controller (Q1) + clocked Q0b/G0b probe.
 *
 * Single MMIO writer of GCC_APCS_CLOCK_BRANCH_ENA_VOTE_2 (0x00152014) for
 * QUPv3_2 (M_AHB BIT(2), S_AHB BIT(1) with HW_CTL, SE17 S0 BIT(4)).
 *
 * Strictly disjoint from IOQcomGCC's C2/C5 windows; 0 writes at start().
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomQupClock.h"
#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#if defined(KERNEL)
#include <libkern/c++/OSData.h>
#endif
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);

enum : unsigned long {
	kIOQcomQupClkPowerStateOff   = 0,
	kIOQcomQupClkPowerStateOn    = 1,
	kIOQcomQupClkPowerStateCount = 2
};

static IOPMPowerState kIOQcomQupClkPowerStates[kIOQcomQupClkPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

OSDefineMetaClassAndStructors(IOQcomQupClock, IOService);
IOQcomSingletonSlot<IOQcomQupClock> IOQcomQupClock::sSlot = { NULL, NULL };
IOQcomSingletonSlot<IOQcomQupClock> IOQcomQupClock::sWrapperSlots[kIOQcomQupMaxWrappers] = {
	{ NULL, NULL }, { NULL, NULL }, { NULL, NULL }
};


static vm_offset_t
qupMapMMIO(vm_offset_t pa, vm_size_t size)
{
	return ml_io_map_unmappable(pa, size, VM_WIMG_IO);
}

static void
qupUnmapMMIO(vm_offset_t addr, vm_size_t size)
{
	ml_io_unmap(trunc_page(addr), round_page(size + (addr & PAGE_MASK)));
}

static uint32_t
qupRead32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(const volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
qupWrite32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
cbcrIsRunning(uint32_t val)
{
	if ((val & kIOQcomQup2CbcrClkOff) == 0u) return true;
	uint32_t fsm = val & (kIOQcomQup2CbcrClkOff | kIOQcomQup2CbcrFsmMask);
	return fsm == kIOQcomQup2CbcrFsmOn;
}

uint32_t
IOQcomQupClock::readClk(uint32_t off) const
{
	return qupRead32(fClkBase, off);
}

uint32_t
IOQcomQupClock::readVote(uint32_t off) const
{
	return qupRead32(fVoteBase, off);
}

void
IOQcomQupClock::writeVote(uint32_t off, uint32_t val)
{
	qupWrite32(fVoteBase, off, val);
	fWriteCount++;
}

IOQcomQupClock *
IOQcomQupClock::copyController(void)
{
	return sSlot.copy();
}

IOQcomQupClock *
IOQcomQupClock::copyControllerForWrapper(uint32_t wrapperId)
{
	if (wrapperId >= kIOQcomQupMaxWrappers) return NULL;
	return sWrapperSlots[wrapperId].copy();
}

IONotifier *
IOQcomQupClock::watchController(bool (*cb)(void *ctx, IOQcomQupClock *ctrl), void *ctx)
{
	return ioQcomWatchService<IOQcomQupClock>("IOQcomQupClock", cb, ctx);
}

IOQcomQupClock *
IOQcomQupClock::waitForController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomQupClock>("IOQcomQupClock", sSlot, timeoutNs);
}

bool
IOQcomQupClock::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fClkBase = 0;
	fVoteBase = 0;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fWrapperId = 2u;
	fVoteOff = kIOQcomQup2OffVote2;
	fOffMAhbCbcr = kIOQcomQup2OffMAhbCbcr;
	fOffSAhbCbcr = kIOQcomQup2OffSAhbCbcr;
	fOffSeCbcr = kIOQcomQup2OffS0Cbcr;
	fOffSeCmdRcg = kIOQcomQup2OffS0CmdRcg;
	fOffSeCfgRcg = kIOQcomQup2OffS0CfgRcg;
	fBitMAhb = kIOQcomQup2ClkMAhb;
	fBitSAhb = kIOQcomQup2ClkSAhb;
	fBitSe = kIOQcomQup2ClkS0;
	fAllMask = kIOQcomQup2ClkAllMask;
	fRefMAhb = 0;
	fRefSAhb = 0;
	fRefS0 = 0;
	fActiveVoteMask = 0;
	fWriteCount = 0;
	fPmAttachState = kIOQcomQupClkPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomQupClkPowerStateOn;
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
	return true;
}

bool
IOQcomQupClock::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	fLock = IOLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t wrapId = 2u;
	vm_offset_t clkPa = kIOQcomQup2GccClkPa;
	vm_offset_t votePa = kIOQcomQup2GccVotePa;
#if defined(KERNEL)
	if (OSData *widData = OSDynamicCast(OSData, provider->getProperty("qcom,wrapper-id"))) {
		if (widData->getLength() == sizeof(uint32_t)) {
			memcpy(&wrapId, widData->getBytesNoCopy(), sizeof(wrapId));
		}
	}
	if (IODeviceMemory *m0 = provider->getDeviceMemoryWithIndex(0)) {
		IODeviceMemory *m1 = provider->getDeviceMemoryWithIndex(1);
		uint64_t expectedClkPa = (wrapId == 0u) ? kIOQcomQup0GccClkPa : kIOQcomQup2GccClkPa;
		if (!m1 ||
		    (uint64_t)m0->getPhysicalAddress() != expectedClkPa ||
		    (uint64_t)m0->getLength() < kIOQcomQup2PageSize ||
		    (uint64_t)m1->getPhysicalAddress() != kIOQcomQup2GccVotePa ||
		    (uint64_t)m1->getLength() < kIOQcomQup2PageSize) {
			SWEET_LOG_ERROR("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=invalid-adt-reg wrap=%u\n",
			    kIOReturnBadArgument, wrapId);
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		clkPa  = (vm_offset_t)m0->getPhysicalAddress();
		votePa = (vm_offset_t)m1->getPhysicalAddress();
	} else if (wrapId == 0u) {
		clkPa = kIOQcomQup0GccClkPa;
	}
#endif
	if (wrapId != 0u && wrapId != 2u) {
		SWEET_LOG_ERROR("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=unsupported-wrap wrap=%u\n",
		    kIOReturnUnsupported, wrapId);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fWrapperId = wrapId;
	if (wrapId == 0u) {
		fVoteOff     = kIOQcomQup0OffVote0;
		fOffMAhbCbcr = kIOQcomQup0OffMAhbCbcr;
		fOffSAhbCbcr = kIOQcomQup0OffSAhbCbcr;
		fOffSeCbcr   = kIOQcomQup0OffS4Cbcr;
		fOffSeCmdRcg = kIOQcomQup0OffS4CmdRcg;
		fOffSeCfgRcg = kIOQcomQup0OffS4CfgRcg;
		fBitMAhb     = kIOQcomQup0ClkMAhb;
		fBitSAhb     = kIOQcomQup0ClkSAhb;
		fBitSe       = kIOQcomQup0ClkS4;
		fAllMask     = kIOQcomQup0ClkAllMask;
	} else {
		fVoteOff     = kIOQcomQup2OffVote2;
		fOffMAhbCbcr = kIOQcomQup2OffMAhbCbcr;
		fOffSAhbCbcr = kIOQcomQup2OffSAhbCbcr;
		fOffSeCbcr   = kIOQcomQup2OffS0Cbcr;
		fOffSeCmdRcg = kIOQcomQup2OffS0CmdRcg;
		fOffSeCfgRcg = kIOQcomQup2OffS0CfgRcg;
		fBitMAhb     = kIOQcomQup2ClkMAhb;
		fBitSAhb     = kIOQcomQup2ClkSAhb;
		fBitSe       = kIOQcomQup2ClkS0;
		fAllMask     = kIOQcomQup2ClkAllMask;
	}

	if (sWrapperSlots[fWrapperId].isOwned()) {
		SWEET_LOG_WARN("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=already-owned wrap=%u\n",
		    kIOReturnBusy, fWrapperId);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fClkBase  = qupMapMMIO(clkPa, kIOQcomQup2PageSize);
	fVoteBase = qupMapMMIO(votePa, kIOQcomQup2PageSize);
	if (!fClkBase || !fVoteBase) {
		SWEET_LOG_ERROR("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=map-failed\n",
		    kIOReturnNoMemory);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOLockLock(fLock);
	fReady = true;
	IOQcomQup2ClkSnapshot snap;
	fillSnapshotLocked(&snap);
	IOLockUnlock(fLock);

	attachPowerPlane(provider);
	IOQcomQupClkPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	if (!sWrapperSlots[fWrapperId].publish(this)) {
		shutdown();
		SWEET_LOG_WARN("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=already-owned wrap=%u\n",
		    kIOReturnBusy, fWrapperId);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	if (fWrapperId == 2u) {
		(void)sSlot.publish(this);
	}

	registerService();
	SWEET_LOG_INFO(
	    "SWEET QUPV3 CLK: planID=Q1 phase=start result=0 wrap=%u m-ahb=%#x s-ahb=%#x se=%#x cmd=%#x cfg=%#x vote=%#x reg-conn=%u parent=%s writes=0\n",
	    fWrapperId, snap.mAhbCbcr, snap.sAhbCbcr, snap.s0Cbcr, snap.s0CmdRcgr, snap.s0CfgRcgr,
	    snap.vote2, pmState.registryConnected ? 1u : 0u, pmState.parentName);
	return true;
}

void
IOQcomQupClock::fillSnapshotLocked(IOQcomQup2ClkSnapshot *out) const
{
	memset(out, 0, sizeof(*out));
	if (!fClkBase || !fVoteBase) return;
	out->mAhbCbcr       = readClk(fOffMAhbCbcr);
	out->sAhbCbcr       = readClk(fOffSAhbCbcr);
	out->s0Cbcr         = readClk(fOffSeCbcr);
	out->s0CmdRcgr      = readClk(fOffSeCmdRcg);
	out->s0CfgRcgr      = readClk(fOffSeCfgRcg);
	out->vote2          = readVote(fVoteOff);
	out->activeVoteMask = fActiveVoteMask;
	out->writeCount     = fWriteCount;
	out->refMAhb        = fRefMAhb;
	out->refSAhb        = fRefSAhb;
	out->refS0          = fRefS0;
	out->ready          = fReady && !fStopping;
}

IOReturn
IOQcomQupClock::enableOneBitLocked(uint32_t bit)
{
	uint32_t cur = readVote(fVoteOff);
	uint32_t want = cur | bit;
	writeVote(fVoteOff, want);

	bool voteOk = false;
	for (uint32_t i = 0; i < kIOQcomQup2ReadbackTry; ++i) {
		if ((readVote(fVoteOff) & bit) != 0u) {
			voteOk = true;
			break;
		}
		delay(1);
	}
	if (!voteOk) return kIOReturnIOError;

	/* Vendor clk-branch.c: wrap_N_s_ahb_clk has hwcg_bit=1 (HW_CTL). */
	if (bit == fBitSAhb) {
		uint32_t cbcr = readClk(fOffSAhbCbcr);
		if ((cbcr & kIOQcomQup2CbcrHwCtl) != 0u) {
			delay(kIOQcomQup2SettleUs);
			fActiveVoteMask |= bit;
			return kIOReturnSuccess;
		}
	}

	uint32_t haltOff = (bit == fBitMAhb) ? fOffMAhbCbcr :
	                   (bit == fBitSAhb) ? fOffSAhbCbcr :
	                                       fOffSeCbcr;
	for (uint32_t i = 0; i < kIOQcomQup2PollTries; ++i) {
		if (cbcrIsRunning(readClk(haltOff))) {
			fActiveVoteMask |= bit;
			return kIOReturnSuccess;
		}
		delay(1);
	}

	/* Unhalt timed out: retract our vote bit cleanly so hardware isn't left voted. */
	uint32_t rb = readVote(fVoteOff);
	writeVote(fVoteOff, rb & ~bit);
	delay(kIOQcomQup2SettleUs);
	return kIOReturnTimeout;
}

IOReturn
IOQcomQupClock::disableOneBitLocked(uint32_t bit)
{
	uint32_t cur = readVote(fVoteOff);
	writeVote(fVoteOff, cur & ~bit);

	bool cleared = false;
	for (uint32_t i = 0; i < kIOQcomQup2ReadbackTry; ++i) {
		if ((readVote(fVoteOff) & bit) == 0u) {
			cleared = true;
			break;
		}
		delay(1);
	}
	/* Vendor clk-branch.c: BRANCH_HALT_VOTED disable settles 10 us. */
	delay(kIOQcomQup2SettleUs);
	if (cleared) fActiveVoteMask &= ~bit;
	return cleared ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn
IOQcomQupClock::acquireClocks(uint32_t mask, const char *owner, IOQcomQup2ClkSnapshot *out)
{
	if (!owner || !owner[0] || mask == 0u || (mask & ~fAllMask) != 0u) {
		return kIOReturnBadArgument;
	}
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fClkBase || !fVoteBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}

	/* Exact vendor qcom-geni-se.c enable order: M_AHB -> S_AHB -> SE. */
	const uint32_t order[3] = { fBitMAhb, fBitSAhb, fBitSe };
	uint32_t *refs[3]       = { &fRefMAhb, &fRefSAhb, &fRefS0 };
	uint32_t newlyEnabled = 0u;
	uint32_t incremented = 0u;

	for (unsigned i = 0; i < 3u; ++i) {
		uint32_t bit = order[i];
		if ((mask & bit) == 0u) continue;
		if (*refs[i] == 0u) {
			IOReturn rc = enableOneBitLocked(bit);
			if (rc != kIOReturnSuccess) {
				/* Roll back any newly enabled bits in reverse order. */
				for (int j = (int)i - 1; j >= 0; --j) {
					uint32_t rbit = order[j];
					if (incremented & rbit) (*refs[j])--;
					if (newlyEnabled & rbit) disableOneBitLocked(rbit);
				}
				if (out) fillSnapshotLocked(out);
				IOLockUnlock(fLock);
				return rc;
			}
			newlyEnabled |= bit;
		}
		(*refs[i])++;
		incremented |= bit;
	}

	if (out) fillSnapshotLocked(out);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomQupClock::releaseClocks(uint32_t mask, const char *owner, IOQcomQup2ClkSnapshot *out)
{
	if (!owner || !owner[0] || mask == 0u || (mask & ~fAllMask) != 0u) {
		return kIOReturnBadArgument;
	}
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fClkBase || !fVoteBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	/* Reject unbalanced release before mutating any refcount or register. */
	if (((mask & fBitMAhb) && fRefMAhb == 0u) ||
	    ((mask & fBitSAhb) && fRefSAhb == 0u) ||
	    ((mask & fBitSe)   && fRefS0   == 0u)) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}

	/* Exact vendor qcom-geni-se.c disable order: SE -> S_AHB -> M_AHB. */
	const uint32_t order[3] = { fBitSe, fBitSAhb, fBitMAhb };
	uint32_t *refs[3]       = { &fRefS0, &fRefSAhb, &fRefMAhb };
	IOReturn firstErr = kIOReturnSuccess;

	for (unsigned i = 0; i < 3u; ++i) {
		uint32_t bit = order[i];
		if ((mask & bit) == 0u) continue;
		(*refs[i])--;
		if (*refs[i] == 0u) {
			IOReturn rc = disableOneBitLocked(bit);
			if (rc != kIOReturnSuccess && firstErr == kIOReturnSuccess) {
				firstErr = rc;
			}
		}
	}

	if (out) fillSnapshotLocked(out);
	IOLockUnlock(fLock);
	return firstErr;
}

IOReturn
IOQcomQupClock::copySnapshot(IOQcomQup2ClkSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping || !fClkBase || !fVoteBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	fillSnapshotLocked(out);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

/* ---- IOKit Power Plane (gIOPowerPlane) ---- */

bool
IOQcomQupClock::probePowerParent(char *nameBuf, unsigned nameSize) const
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
IOQcomQupClock::fillPowerPlaneState(IOQcomQupClkPowerPlaneState *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = (uint32_t)kIOQcomQupClkPowerStateCount;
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
IOQcomQupClock::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) {
		fPmAttachState = kIOQcomQupClkPmFailed;
		return false;
	}
	IOLockLock(fPmLock);
	if (fPmStopping) {
		IOLockUnlock(fPmLock);
		return false;
	}
	if (fPmAttachState == kIOQcomQupClkPmAttached) {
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
		if (!fPmStopping && fPmAttachState != kIOQcomQupClkPmAttached) {
			fPmAttachState = kIOQcomQupClkPmDeferred;
		}
		IOLockUnlock(fPmLock);
		return false;
	}

	PMinit();
	pmParent->joinPMtree(this);
	IOReturn regRc = registerPowerDriver(this, kIOQcomQupClkPowerStates,
	    kIOQcomQupClkPowerStateCount);
	if (regRc != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomQupClkPmFailed;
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
	fPmCurrentState = (uint32_t)kIOQcomQupClkPowerStateOn;
	fPmAttachState = kIOQcomQupClkPmAttached;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomQupClock::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = (!fPmStopping && fPmAttachState == kIOQcomQupClkPmDeferred);
	IOService *prov = fPmProvider;
	if (need && prov) prov->retain();
	IOLockUnlock(fPmLock);
	if (!need) return false;
	bool ok = attachPowerPlane(prov);
	if (prov) prov->release();
	return ok;
}

void
IOQcomQupClock::detachPowerPlane(void)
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
		fPmAttachState = kIOQcomQupClkPmStopped;
		prov = fPmProvider;
		fPmProvider = NULL;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
	if (prov) prov->release();
}

IOReturn
IOQcomQupClock::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || fPmAttachState == kIOQcomQupClkPmStopped) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnNotReady;
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kIOQcomQupClkPowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomQupClkPowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomQupClkPowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomQupClock::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities;
	(void)whatDevice;
	if (stateNumber >= kIOQcomQupClkPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomQupClkPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomQupClock::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities;
	(void)stateNumber;
	(void)whatDevice;
	return kIOPMAckImplied;
}

IOReturn
IOQcomQupClock::copyPowerPlaneState(IOQcomQupClkPowerPlaneState *out)
{
	if (!out) return kIOReturnBadArgument;
	retryPowerPlaneAttach();
	if (!fPmLock) {
		fillPowerPlaneState(out);
		return kIOReturnNotReady;
	}
	IOLockLock(fPmLock);
	fillPowerPlaneState(out);
	bool attached = (fPmAttachState == kIOQcomQupClkPmAttached && fPmInitialized);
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
IOQcomQupClock::requestPowerPlaneTransition(unsigned long targetState,
    IOQcomQupClkPowerPlaneState *out)
{
	retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return (rc == kIOPMAckImplied) ? kIOReturnSuccess : rc;
}

/* ---- Teardown ---- */

void
IOQcomQupClock::shutdown(void)
{
	if (fWrapperId < kIOQcomQupMaxWrappers) {
		sWrapperSlots[fWrapperId].unpublish(this);
	}
	sSlot.unpublish(this);
	detachPowerPlane();

	if (!fLock) return;
	IOLockLock(fLock);
	fStopping = true;
	fReady = false;
	if (fVoteBase && fActiveVoteMask) {
		if (fActiveVoteMask & fBitSe)   disableOneBitLocked(fBitSe);
		if (fActiveVoteMask & fBitSAhb) disableOneBitLocked(fBitSAhb);
		if (fActiveVoteMask & fBitMAhb) disableOneBitLocked(fBitMAhb);
	}
	fRefMAhb = 0;
	fRefSAhb = 0;
	fRefS0 = 0;
	IOLockUnlock(fLock);
}

void
IOQcomQupClock::releaseResources(void)
{
	if (fClkBase) {
		qupUnmapMMIO(fClkBase, kIOQcomQup2PageSize);
		fClkBase = 0;
	}
	if (fVoteBase) {
		qupUnmapMMIO(fVoteBase, kIOQcomQup2PageSize);
		fVoteBase = 0;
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
IOQcomQupClock::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomQupClock::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomQupClock::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
