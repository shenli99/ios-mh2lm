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
	kIOQcomQupClkPowerStateOff   = 0,
	kIOQcomQupClkPowerStateOn    = 1,
	kIOQcomQupClkPowerStateCount = 2
};

static IOPMPowerState kIOQcomQupClkPowerStates[kIOQcomQupClkPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

class IOQcomQupClockDevice : public IOService {
	OSDeclareDefaultStructors(IOQcomQupClockDevice);
};
OSDefineMetaClassAndStructors(IOQcomQupClockDevice, IOService);

OSDefineMetaClassAndStructors(IOQcomQupClock, IOService);

static IOQcomQupClock *gQupClockController;
static IOSimpleLock *gQupClockGlobalLock;

static IOSimpleLock *
qupClockGlobalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gQupClockGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gQupClockGlobalLock, &expected, fresh,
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
	IOSimpleLock *lock = __atomic_load_n(&gQupClockGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomQupClock *ctrl = gQupClockController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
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

	IOSimpleLock *glock = qupClockGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gQupClockController != NULL);
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	vm_offset_t clkPa = kIOQcomQup2GccClkPa;
	vm_offset_t votePa = kIOQcomQup2GccVotePa;
#if defined(KERNEL)
	if (IODeviceMemory *m0 = provider->getDeviceMemoryWithIndex(0)) {
		IODeviceMemory *m1 = provider->getDeviceMemoryWithIndex(1);
		if (!m1 ||
		    (uint64_t)m0->getPhysicalAddress() != kIOQcomQup2GccClkPa ||
		    (uint64_t)m0->getLength() < kIOQcomQup2PageSize ||
		    (uint64_t)m1->getPhysicalAddress() != kIOQcomQup2GccVotePa ||
		    (uint64_t)m1->getLength() < kIOQcomQup2PageSize) {
			SWEET_LOG_ERROR("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=invalid-adt-reg\n",
			    kIOReturnBadArgument);
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		clkPa  = (vm_offset_t)m0->getPhysicalAddress();
		votePa = (vm_offset_t)m1->getPhysicalAddress();
	}
#endif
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

	saved = IOSimpleLockLockDisableInterrupt(glock);
	taken = (gQupClockController != NULL);
	if (!taken) gQupClockController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		IOLockLock(fLock);
		fReady = false;
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET QUPV3 CLK: planID=Q1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	registerService();
	SWEET_LOG_INFO(
	    "SWEET QUPV3 CLK: planID=Q1 phase=start result=0 m-ahb=%#x s-ahb=%#x s0=%#x cmd=%#x cfg=%#x vote2=%#x reg-conn=%u parent=%s writes=0\n",
	    snap.mAhbCbcr, snap.sAhbCbcr, snap.s0Cbcr, snap.s0CmdRcgr, snap.s0CfgRcgr,
	    snap.vote2, pmState.registryConnected ? 1u : 0u, pmState.parentName);
	return true;
}

void
IOQcomQupClock::fillSnapshotLocked(IOQcomQup2ClkSnapshot *out) const
{
	memset(out, 0, sizeof(*out));
	if (!fClkBase || !fVoteBase) return;
	out->mAhbCbcr       = readClk(kIOQcomQup2OffMAhbCbcr);
	out->sAhbCbcr       = readClk(kIOQcomQup2OffSAhbCbcr);
	out->s0Cbcr         = readClk(kIOQcomQup2OffS0Cbcr);
	out->s0CmdRcgr      = readClk(kIOQcomQup2OffS0CmdRcg);
	out->s0CfgRcgr      = readClk(kIOQcomQup2OffS0CfgRcg);
	out->vote2          = readVote(kIOQcomQup2OffVote2);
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
	uint32_t cur = readVote(kIOQcomQup2OffVote2);
	uint32_t want = cur | bit;
	writeVote(kIOQcomQup2OffVote2, want);

	bool voteOk = false;
	for (uint32_t i = 0; i < kIOQcomQup2ReadbackTry; ++i) {
		if ((readVote(kIOQcomQup2OffVote2) & bit) != 0u) {
			voteOk = true;
			break;
		}
		delay(1);
	}
	if (!voteOk) return kIOReturnIOError;

	/* Vendor clk-branch.c: gcc_qupv3_wrap_2_s_ahb_clk has hwcg_bit=1 (HW_CTL). */
	if (bit == kIOQcomQup2ClkSAhb) {
		uint32_t cbcr = readClk(kIOQcomQup2OffSAhbCbcr);
		if ((cbcr & kIOQcomQup2CbcrHwCtl) != 0u) {
			delay(kIOQcomQup2SettleUs);
			fActiveVoteMask |= bit;
			return kIOReturnSuccess;
		}
	}

	uint32_t haltOff = (bit == kIOQcomQup2ClkMAhb) ? kIOQcomQup2OffMAhbCbcr :
	                   (bit == kIOQcomQup2ClkSAhb) ? kIOQcomQup2OffSAhbCbcr :
	                                                 kIOQcomQup2OffS0Cbcr;
	for (uint32_t i = 0; i < kIOQcomQup2PollTries; ++i) {
		if (cbcrIsRunning(readClk(haltOff))) {
			fActiveVoteMask |= bit;
			return kIOReturnSuccess;
		}
		delay(1);
	}

	/* Unhalt timed out: retract our vote bit cleanly so hardware isn't left voted. */
	uint32_t rb = readVote(kIOQcomQup2OffVote2);
	writeVote(kIOQcomQup2OffVote2, rb & ~bit);
	delay(kIOQcomQup2SettleUs);
	return kIOReturnTimeout;
}

IOReturn
IOQcomQupClock::disableOneBitLocked(uint32_t bit)
{
	uint32_t cur = readVote(kIOQcomQup2OffVote2);
	writeVote(kIOQcomQup2OffVote2, cur & ~bit);

	bool cleared = false;
	for (uint32_t i = 0; i < kIOQcomQup2ReadbackTry; ++i) {
		if ((readVote(kIOQcomQup2OffVote2) & bit) == 0u) {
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
	if (!owner || !owner[0] || mask == 0u || (mask & ~kIOQcomQup2ClkAllMask) != 0u) {
		return kIOReturnBadArgument;
	}
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fClkBase || !fVoteBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}

	/* Exact vendor qcom-geni-se.c enable order: M_AHB -> S_AHB -> S0. */
	const uint32_t order[3] = { kIOQcomQup2ClkMAhb, kIOQcomQup2ClkSAhb, kIOQcomQup2ClkS0 };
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
	if (!owner || !owner[0] || mask == 0u || (mask & ~kIOQcomQup2ClkAllMask) != 0u) {
		return kIOReturnBadArgument;
	}
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fClkBase || !fVoteBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	/* Reject unbalanced release before mutating any refcount or register. */
	if (((mask & kIOQcomQup2ClkMAhb) && fRefMAhb == 0u) ||
	    ((mask & kIOQcomQup2ClkSAhb) && fRefSAhb == 0u) ||
	    ((mask & kIOQcomQup2ClkS0)   && fRefS0   == 0u)) {
		IOLockUnlock(fLock);
		return kIOReturnNotPermitted;
	}

	/* Exact vendor qcom-geni-se.c disable order: S0 -> S_AHB -> M_AHB. */
	const uint32_t order[3] = { kIOQcomQup2ClkS0, kIOQcomQup2ClkSAhb, kIOQcomQup2ClkMAhb };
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

IOReturn
IOQcomQupClock::runClockedSe17GpiiProbe(IOQcomQup2ProbeResult *out)
{
	IOQcomQup2ProbeResult local;
	memset(&local, 0, sizeof(local));

	IOQcomQup2ClkSnapshot onSnap, offSnap;
	IOReturn ahbRc = acquireClocks(kIOQcomQup2ClkAhbMask, "q0b-probe", &onSnap);
	if (ahbRc != kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET QUPV3 CLK: planID=Q1 phase=q0b-enable result=%d detail=ahb-failed vote2=%#x\n",
		    ahbRc, onSnap.vote2);
		if (out) *out = local;
		return ahbRc;
	}
	local.ahbAcquired = true;

	IOReturn s0Rc = acquireClocks(kIOQcomQup2ClkS0, "q0b-probe", &onSnap);
	local.s0Acquired = (s0Rc == kIOReturnSuccess);
	SWEET_LOG_INFO(
	    "SWEET QUPV3 CLK: planID=Q1 phase=q0b-enable result=0 ahb=1 s0-rc=%d m-ahb=%#x s-ahb=%#x s0=%#x vote2=%#x writes=%u\n",
	    s0Rc, onSnap.mAhbCbcr, onSnap.sAhbCbcr, onSnap.s0Cbcr, onSnap.vote2, onSnap.writeCount);

	/* Q0b: strictly read-only probe of QUPv3_2 wrapper (0x00cc0000) & SE17 (0x00c80000). */
	vm_offset_t wrap2 = qupMapMMIO(kIOQcomQup2WrapPa, kIOQcomQup2PageSize);
	vm_offset_t se17  = qupMapMMIO(kIOQcomQup2Se17Pa, kIOQcomQup2PageSize);
	if (wrap2 && se17) {
		local.wrapVer  = qupRead32(wrap2, 0x004u);
		local.seStatus = qupRead32(se17, 0x040u);
		local.seMclk   = qupRead32(se17, 0x048u);
		local.seFwRev  = qupRead32(se17, 0x068u);
		local.seDmaEn  = qupRead32(se17, 0x258u);
		local.seHwp0   = qupRead32(se17, 0xe24u);
		local.seHwp1   = qupRead32(se17, 0xe28u);
		local.seProto  = (local.seFwRev >> 28) & 0xfu;
		local.se17Read = true;
		SWEET_LOG_INFO(
		    "SWEET QUPV3 Q0B: wrap2 ver=%#x se17=0xc80000 st=%#x mclk=%#x fw=%#x proto=%u dma=%#x hwp0=%#x hwp1=%#x\n",
		    local.wrapVer, local.seStatus, local.seMclk, local.seFwRev,
		    local.seProto, local.seDmaEn, local.seHwp0, local.seHwp1);
	} else {
		SWEET_LOG_WARN("SWEET QUPV3 Q0B: map-failed wrap2=%u se17=%u\n",
		    wrap2 ? 1u : 0u, se17 ? 1u : 0u);
	}
	if (se17) qupUnmapMMIO(se17, kIOQcomQup2PageSize);
	if (wrap2) qupUnmapMMIO(wrap2, kIOQcomQup2PageSize);

	/* G0b: strictly read-only probe of HLOS GPII 1 (0x00c24000); never touch secure GPII 0/2. */
	vm_offset_t gpii1 = qupMapMMIO(kIOQcomQup2Gpii1Pa, kIOQcomQup2GpiiSize);
	if (gpii1) {
		local.gpiiCh0  = qupRead32(gpii1, 0x0000u);
		local.gpiiCh1  = qupRead32(gpii1, 0x0080u);
		local.gpiiEv0  = qupRead32(gpii1, 0x1000u);
		local.gpiiIrq  = qupRead32(gpii1, 0x3080u);
		local.gpiiMsk  = qupRead32(gpii1, 0x3088u);
		local.gpiiGlob = qupRead32(gpii1, 0x3100u);
		local.gpiiErr  = qupRead32(gpii1, 0x3200u);
		local.gsiRead  = true;
		SWEET_LOG_INFO(
		    "SWEET GSI G0B: gpi2=0xc00000 gpii=1 ch0=%#x ch1=%#x ev0=%#x irq=%#x msk=%#x glob=%#x err=%#x\n",
		    local.gpiiCh0, local.gpiiCh1, local.gpiiEv0, local.gpiiIrq,
		    local.gpiiMsk, local.gpiiGlob, local.gpiiErr);
		qupUnmapMMIO(gpii1, kIOQcomQup2GpiiSize);
	} else {
		SWEET_LOG_WARN("SWEET GSI G0B: gpii=1 map-failed\n");
	}

	/* Cleanly release QUPv3_2 clocks in reverse order so vote2 returns to idle. */
	IOReturn relRc = kIOReturnSuccess;
	if (local.s0Acquired) {
		relRc = releaseClocks(kIOQcomQup2ClkS0, "q0b-probe", &offSnap);
	}
	IOReturn relAhb = releaseClocks(kIOQcomQup2ClkAhbMask, "q0b-probe", &offSnap);
	if (relRc == kIOReturnSuccess) relRc = relAhb;
	local.voteAfter = offSnap.vote2;
	local.restoredClean = (relRc == kIOReturnSuccess &&
	    (offSnap.vote2 & kIOQcomQup2ClkAllMask) == 0u);
	SWEET_LOG_INFO(
	    "SWEET QUPV3 CLK: planID=Q1 phase=q0b-done result=%d se17=%u gsi=%u vote2=%#x restored=%u writes=%u\n",
	    relRc, local.se17Read ? 1u : 0u, local.gsiRead ? 1u : 0u,
	    offSnap.vote2, local.restoredClean ? 1u : 0u, offSnap.writeCount);

	if (out) *out = local;
	return relRc;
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
	detachPowerPlane();

	IOSimpleLock *glock = __atomic_load_n(&gQupClockGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState gsaved = IOSimpleLockLockDisableInterrupt(glock);
		if (gQupClockController == this) gQupClockController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, gsaved);
	}

	if (!fLock) return;
	IOLockLock(fLock);
	fStopping = true;
	fReady = false;
	if (fVoteBase && fActiveVoteMask) {
		if (fActiveVoteMask & kIOQcomQup2ClkS0)   disableOneBitLocked(kIOQcomQup2ClkS0);
		if (fActiveVoteMask & kIOQcomQup2ClkSAhb) disableOneBitLocked(kIOQcomQup2ClkSAhb);
		if (fActiveVoteMask & kIOQcomQup2ClkMAhb) disableOneBitLocked(kIOQcomQup2ClkMAhb);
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

/* ---- C board startup & Q0b/G0b probe entry points ---- */

extern "C" int
sweet_qup2_clock_start(void)
{
	IOQcomQupClock *existing = IOQcomQupClock::copyController();
	if (existing) {
		existing->release();
		return 0;
	}
	IOService *platform = IOService::getPlatform();
	if (!platform) return -1;
	IOQcomQupClockDevice *nub = OSTypeAlloc(IOQcomQupClockDevice);
	if (!nub) return -1;
	if (!nub->init() || !nub->attach(platform)) {
		nub->release();
		return -1;
	}
	nub->setName("qup2-clock");
	nub->registerService(kIOServiceSynchronous);
	nub->release();

	IOQcomQupClock *ctrl = IOQcomQupClock::copyController();
	if (!ctrl) return -1;
	ctrl->release();
	return 0;
}

extern "C" int
sweet_qup2_probe_clocked(void)
{
	IOQcomQupClock *ctrl = IOQcomQupClock::copyController();
	if (!ctrl) return -1;
	IOQcomQup2ClkSnapshot snap;
	if (ctrl->copySnapshot(&snap) == kIOReturnSuccess &&
	    (snap.refMAhb > 0u || snap.refSAhb > 0u || snap.refS0 > 0u)) {
		SWEET_LOG_INFO("SWEET QUPV3 CLK: planID=Q1 phase=q0b-skip result=0 detail=live-consumer refs=%u,%u,%u\n",
		    snap.refMAhb, snap.refSAhb, snap.refS0);
		ctrl->release();
		return 0;
	}
	IOReturn rc = ctrl->runClockedSe17GpiiProbe(NULL);
	ctrl->release();
	return (rc == kIOReturnSuccess) ? 0 : -1;
}

#else
#include <stdint.h>
extern "C" int sweet_qup2_clock_start(void) { return -1; }
extern "C" int sweet_qup2_probe_clocked(void) { return -1; }
#endif
