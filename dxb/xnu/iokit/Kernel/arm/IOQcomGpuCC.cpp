/*
 * Qualcomm SM8150 Single-Writer GPU Clock & CX GDSC Controller (IOQcomGpuCC) — G1.
 */
#include "IOQcomGpuCC.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <string.h>
#if !defined(SWEET_GPU_HOST_TEST)
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include "IOQcomQMP.h"
#include "SweetRPMh.h"
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

#if !defined(SWEET_GPU_HOST_TEST)
static const char kQmpGpuNocWaMsg[] = "{class: clock, res: gpu_noc_wa}";
#endif
static IOQcomSingletonSlot<IOQcomGpuCC> gGpuCcSlot = { NULL, NULL };

static bool
gpuCcReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomGpuCC, IOService);
static_assert(sizeof(IOQcomGpuCC) <= (16u * 1024u), "IOQcomGpuCC exceeds XNU 16 KiB OSObject limit");

IOQcomGpuCC *
IOQcomGpuCC::copyController(void)
{
	return gGpuCcSlot.copy();
}

IOQcomGpuCC *
IOQcomGpuCC::waitForController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomGpuCC>("IOQcomGpuCC", gGpuCcSlot, timeoutNs);
}

bool
IOQcomGpuCC::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock          = NULL;
	fProvider      = NULL;
	fRpmh          = NULL;
	fRpmhClient    = 0ULL;
	memset(fMaps, 0, sizeof(fMaps));
	memset(fVirt, 0, sizeof(fVirt));
	memset(fRegBase, 0, sizeof(fRegBase));
	memset(fRegSize, 0, sizeof(fRegSize));
	fReady         = false;
	fStopping      = false;
	fSuperStarted  = false;
	fMapped        = false;
	fCxPowered     = false;
	fCxFloorVoted  = false;
	fQmpWaSent     = false;
	fCxGdscrBefore = 0u;
	fCxGdscrAfter  = 0u;
	fCxHwCtrl      = 0u;
	fGmuCfgRcgr    = 0u;
	fGmuCbcr       = 0u;
	fMemnocCbcr    = 0u;
	fSnocDvmCbcr   = 0u;
	fWrites        = 0u;
	return true;
}

bool
IOQcomGpuCC::parseAdtProperties(IOService *provider)
{
	if (!provider) return false;
	uint32_t abi = 0u;
	if (!gpuCcReadU32Prop(provider, "sweet,gpucc-abi", &abi) || abi != kIOQcomGpuCcAbiVersion) {
		return false;
	}
	static const uint64_t kExpectedPa[kIOQcomGpuCcRegCount] = {
		kIOQcomGpuCcPaGpucc,
		kIOQcomGpuCcPaGccGpu,
		kIOQcomGpuCcPaGccGpll0,
		kIOQcomGpuCcPaGccIref,
	};
	static const uint64_t kExpectedSz[kIOQcomGpuCcRegCount] = {
		kIOQcomGpuCcSizeGpucc,
		kIOQcomGpuCcSizePage,
		kIOQcomGpuCcSizePage,
		kIOQcomGpuCcSizePage,
	};
	if (provider->getDeviceMemoryCount() < kIOQcomGpuCcRegCount) return false;
	for (uint32_t i = 0u; i < kIOQcomGpuCcRegCount; ++i) {
		IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(i);
		if (!mem) return false;
		uint64_t pa = (uint64_t)mem->getPhysicalAddress();
		uint64_t sz = (uint64_t)mem->getLength();
		if (pa != kExpectedPa[i] || sz != kExpectedSz[i]) return false;
		fRegBase[i] = pa;
		fRegSize[i] = sz;
	}
	return true;
}

IOReturn
IOQcomGpuCC::hwMapWindows(void)
{
	if (fMapped) return kIOReturnSuccess;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fProvider) return kIOReturnNotReady;
	for (uint32_t i = 0u; i < kIOQcomGpuCcRegCount; ++i) {
		fMaps[i] = fProvider->mapDeviceMemoryWithIndex(i);
		if (!fMaps[i] || !fMaps[i]->getVirtualAddress()) {
			hwUnmapWindows();
			return kIOReturnNoMemory;
		}
		fVirt[i] = fMaps[i]->getVirtualAddress();
	}
	fMapped = true;
	return kIOReturnSuccess;
#else
	fMapped = true;
	return kIOReturnSuccess;
#endif
}

void
IOQcomGpuCC::hwUnmapWindows(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	for (uint32_t i = 0u; i < kIOQcomGpuCcRegCount; ++i) {
		if (fMaps[i]) {
			fMaps[i]->release();
			fMaps[i] = NULL;
		}
		fVirt[i] = 0;
	}
#endif
	fMapped = false;
}

uint32_t
IOQcomGpuCC::hwRead32(uint32_t winIdx, uint32_t off) const
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (winIdx >= kIOQcomGpuCcRegCount || !fVirt[winIdx] || (off + 4u) > fRegSize[winIdx]) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)(fVirt[winIdx] + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
#else
	(void)winIdx; (void)off;
	return 0u;
#endif
}

void
IOQcomGpuCC::hwWrite32(uint32_t winIdx, uint32_t off, uint32_t val)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (winIdx >= kIOQcomGpuCcRegCount || !fVirt[winIdx] || (off + 4u) > fRegSize[winIdx]) {
		return;
	}
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(fVirt[winIdx] + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)winIdx; (void)off; (void)val;
#endif
	fWrites++;
}

void
IOQcomGpuCC::hwDelayUs(uint32_t us)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (us > 0u) delay(us);
#else
	(void)us;
#endif
}

IOReturn
IOQcomGpuCC::hwSetCxFloor(uint32_t minRawLevel)
{
#if !defined(SWEET_GPU_HOST_TEST)
	SweetRPMh *rpmh = NULL;
	uint64_t clientId = 0ULL;

	IOLockLock(fLock);
	if (fRpmh && fRpmhClient != 0ULL) {
		rpmh = fRpmh;
		rpmh->retain();
		clientId = fRpmhClient;
	}
	IOLockUnlock(fLock);

	if (!rpmh) {
		OSDictionary *match = IOService::serviceMatching("SweetRPMh");
		if (!match) return kIOReturnNoMemory;
		IOService *svc = IOService::waitForMatchingService(match, 10000000000ULL);
		match->release();
		rpmh = OSDynamicCast(SweetRPMh, svc);
		if (!rpmh) {
			if (svc) svc->release();
			return kIOReturnNotReady;
		}
		uint64_t cid = 0ULL;
		IOReturn arc = rpmh->attachConsumer(&cid);
		if (arc != kIOReturnSuccess || cid == 0ULL) {
			rpmh->release();
			return (arc == kIOReturnSuccess) ? kIOReturnNoResources : arc;
		}
		IOLockLock(fLock);
		if (!fRpmh) {
			rpmh->retain();
			fRpmh = rpmh;
			fRpmhClient = cid;
			clientId = cid;
		} else {
			clientId = fRpmhClient;
			rpmh->detachConsumer(cid);
			rpmh->release();
			rpmh = fRpmh;
			rpmh->retain();
		}
		IOLockUnlock(fLock);
	}

	auto yieldMs = [](uint32_t ms) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
		assert_wait_deadline((event_t)dl, THREAD_UNINT, dl);
		(void)thread_block(THREAD_CONTINUE_NULL);
	};

	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(5000u, NSEC_PER_MSEC, &deadline);
	while (!rpmh->isExecutorReady()) {
		if (mach_absolute_time() >= deadline) {
			rpmh->release();
			return kIOReturnNotReady;
		}
		yieldMs(20u);
	}

	uint64_t token = 0ULL;
	IOReturn rc = kIOReturnNotReady;
	for (;;) {
		rc = rpmh->requestCxFloor(clientId, minRawLevel, &token);
		if (rc == kIOReturnSuccess) break;
		if (rc != kIOReturnNotReady && rc != kIOReturnBusy) break;
		if (mach_absolute_time() >= deadline) break;
		yieldMs(20u);
	}
	if (rc == kIOReturnSuccess && token != 0ULL) {
		SweetDisplayPowerStatus st;
		memset(&st, 0, sizeof(st));
		rc = kIOReturnTimeout;
		for (;;) {
			IOReturn qrc = rpmh->copyDisplayPowerStatus(clientId, token, &st);
			if (qrc != kIOReturnSuccess) { rc = qrc; break; }
			if (st.state == SweetRPMhComplete) { rc = st.result; break; }
			if (st.state == SweetRPMhFailed) {
				rc = (st.result != kIOReturnSuccess) ? st.result : kIOReturnIOError;
				break;
			}
			if (mach_absolute_time() >= deadline) break;
			yieldMs(2u);
		}
	}
	rpmh->release();
	return rc;
#else
	(void)minRawLevel;
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomGpuCC::hwSendQmpGpuNocWa(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	IOQcomQMP *qmp = IOQcomQMP::waitForController(10000000000ULL);
	if (!qmp) return kIOReturnNotReady;
	IOReturn orc = qmp->openChannel(kIOQcomQmpDefaultTimeoutMs);
	if (orc != kIOReturnSuccess) {
		qmp->release();
		return orc;
	}
	/* gdsc-regulator.c:234-251 sends exact 96-byte NUL-padded "{class: clock, res: gpu_noc_wa}". */
	uint8_t pkt[kIOQcomGpuCcQmpPktBytes];
	memset(pkt, 0, sizeof(pkt));
	memcpy(pkt, kQmpGpuNocWaMsg, sizeof(kQmpGpuNocWaMsg));
	IOReturn rc = qmp->sendPacket(pkt, (uint32_t)sizeof(pkt), kIOQcomQmpDefaultTimeoutMs);
	qmp->release();
	return rc;
#else
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomGpuCC::enableBranchLocked(uint32_t winIdx, uint32_t off, bool haltCheck, uint32_t delayUs)
{
	uint32_t v = hwRead32(winIdx, off);
	if ((v & kIOQcomClkEnableBit) == 0u) {
		hwWrite32(winIdx, off, v | kIOQcomClkEnableBit);
	}
	if (delayUs > 0u) {
		hwDelayUs(delayUs);
	}
	if (!haltCheck) return kIOReturnSuccess;
	for (uint32_t i = 0u; i < 500u; ++i) {
		uint32_t cur = hwRead32(winIdx, off);
		if ((cur & kIOQcomClkOffBit) == 0u ||
		    (cur & kIOQcomClkNocFsmMask) == kIOQcomClkNocFsmOn) {
			return kIOReturnSuccess;
		}
		hwDelayUs(1u);
	}
	return kIOReturnTimeout;
}

void
IOQcomGpuCC::disableBranchLocked(uint32_t winIdx, uint32_t off)
{
	uint32_t v = hwRead32(winIdx, off);
	if ((v & kIOQcomClkEnableBit) != 0u) {
		hwWrite32(winIdx, off, v & ~kIOQcomClkEnableBit);
	}
}

IOReturn
IOQcomGpuCC::setGmuRcgLocked(uint32_t cfgVal)
{
	hwWrite32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGmuCfgRcgr, cfgVal);
	uint32_t cmd = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGmuCmdRcgr);
	hwWrite32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGmuCmdRcgr, cmd | kIOQcomRcgrUpdateBit);
	for (uint32_t i = 0u; i < 500u; ++i) {
		if ((hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGmuCmdRcgr) & kIOQcomRcgrUpdateBit) == 0u) {
			fGmuCfgRcgr = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGmuCfgRcgr);
			return kIOReturnSuccess;
		}
		hwDelayUs(1u);
	}
	return kIOReturnTimeout;
}

IOReturn
IOQcomGpuCC::powerOnCx(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fCxPowered) {
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	IOReturn rc = hwMapWindows();
	if (rc != kIOReturnSuccess) {
		IOLockUnlock(fLock);
		return rc;
	}

	/* 1. Vote CX ARC floor >= LOW_SVS (64) via single-writer SweetRPMh before CX GDSC/200 MHz GMU. */
	IOLockUnlock(fLock);
	rc = hwSetCxFloor(kIOQcomGpuCcCxFloorLowSvs);
	IOLockLock(fLock);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=cx-floor result=%d\n", rc);
		IOLockUnlock(fLock);
		return rc;
	}
	fCxFloorVoted = true;

	/* 2. Ensure GCC_GPU_MISC (0x71028) |= 0x3 (gcc-sm8150.c:4293) + enable GPLL0/GPLL0_DIV
	 *    votes (+500 us settle) BEFORE enabling gpu_cx_gdsc & 200 MHz GMU RCG. */
	uint32_t misc = hwRead32(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMiscOff);
	if ((misc & 0x3u) != 0x3u) {
		hwWrite32(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMiscOff, misc | 0x3u);
	}
	uint32_t gpll = hwRead32(kIOQcomGpuCcRegGccGpll0, kIOQcomGccGpll0VoteOff);
	uint32_t wantGpll = gpll | kIOQcomGccGpuGpll0Bit | kIOQcomGccGpuGpll0DivBit;
	if (wantGpll != gpll) {
		hwWrite32(kIOQcomGpuCcRegGccGpll0, kIOQcomGccGpll0VoteOff, wantGpll);
		hwDelayUs(500u);
	}

	/* 3. Power ON gpu_cx_gdsc (0x02c9106c) FIRST (matching kgsl_gmu.c:1647 & smmu DT vdd-supply)
	 *    via SM8150 AOP QMP gpu_noc_wa when SW_COLLAPSE=1.
	 *    GCC_GPU_MEMNOC_GFX_CLK / GCC_GPU_SNOC_DVM_GFX_CLK stay gated (CLK_OFF=1) until
	 *    gpu_cx_gdsc + AOP gpu_noc_wa release the GPU NOC clamp!
	 *    Per gdsc-regulator.c:121-128, PWR_ON (BIT 31) is polled on gpu_cx_hw_ctrl (0x02c91540). */
	uint32_t gdscr = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr);
	fCxGdscrBefore = gdscr;
	fCxHwCtrl      = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxHwCtrl);
	fQmpWaSent     = false;

	if ((gdscr & kIOQcomGdscHwCtrlBit) != 0u) {
		SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=cx-gdsc result=%d detail=hw-ctrl gdscr=0x%x\n",
		    kIOReturnBusy, gdscr);
		powerOffCxLocked();
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}
	uint32_t initGdscr = (gdscr & ~(kIOQcomGdscHwCtrlBit | kIOQcomGdscSwOverrideBit | kIOQcomGdscClkDisWaitMask)) |
	    kIOQcomGdscClkDisWaitVal8;
	if (initGdscr != gdscr) {
		hwWrite32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr, initGdscr);
		gdscr = initGdscr;
	}
	if ((gdscr & kIOQcomGdscSwCollapseBit) != 0u) {
		IOLockUnlock(fLock);
		rc = hwSendQmpGpuNocWa();
		IOLockLock(fLock);
		if (rc != kIOReturnSuccess) {
			SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=cx-qmp-wa result=%d\n", rc);
			powerOffCxLocked();
			IOLockUnlock(fLock);
			return rc;
		}
		fQmpWaSent = true;
		(void)hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr);
		hwDelayUs(1u);
	}

	bool pwrOn = false;
	for (uint32_t i = 0u; i < 1000u; ++i) {
		uint32_t hwCtrl = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxHwCtrl);
		gdscr = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr);
		fCxHwCtrl = hwCtrl;
		if ((hwCtrl & kIOQcomGdscPwrOnBit) != 0u || (gdscr & kIOQcomGdscPwrOnBit) != 0u) {
			pwrOn = true;
			break;
		}
		hwDelayUs(1u);
	}
	hwDelayUs(2u);
	fCxGdscrAfter = gdscr;
	if (!pwrOn) {
		SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=cx-gdsc-poll result=%d gdscr=0x%x hw=0x%x\n",
		    kIOReturnTimeout, gdscr, fCxHwCtrl);
		powerOffCxLocked();
		IOLockUnlock(fLock);
		return kIOReturnTimeout;
	}

	/* 4. Now that gpu_cx_gdsc is ON, enable GCC GPU MEMNOC, SNOC_DVM & DDRSS_GPU_AXI branches
	 *    (sm8150-gpu.dtsi:376-377 & msm-arm-smmu-sm8150-v2.dtsi:30-31). */
	rc = enableBranchLocked(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMemnocOff, true);
	if (rc == kIOReturnSuccess) {
		rc = enableBranchLocked(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuSnocDvmOff, true);
	}
	if (rc == kIOReturnSuccess) {
		rc = enableBranchLocked(kIOQcomGpuCcRegGccGpu, kIOQcomGccDdrssGpuAxiOff, true);
	}
	if (rc != kIOReturnSuccess) {
		uint32_t curMem  = hwRead32(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMemnocOff);
		uint32_t curSnoc = hwRead32(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuSnocDvmOff);
		uint32_t curDdr  = hwRead32(kIOQcomGpuCcRegGccGpu, kIOQcomGccDdrssGpuAxiOff);
		SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=gcc-clks result=%d mem=0x%x snoc=0x%x ddr=0x%x hw=0x%x\n",
		    rc, curMem, curSnoc, curDdr, fCxHwCtrl);
		powerOffCxLocked();
		IOLockUnlock(fLock);
		return rc;
	}

	/* 5. Configure gpu_cc_gmu_clk_src to 200 MHz (GPLL0_OUT_MAIN_DIV / 1.5). */
	rc = setGmuRcgLocked(kIOQcomGpuCcGmuCfg200Mhz);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=gmu-rcg result=%d\n", rc);
		powerOffCxLocked();
		IOLockUnlock(fLock);
		return rc;
	}

	/* 5. Enable GPUCC CX branch clocks (AON, AHB, CXO, SLEEP, SNOC_DVM, CX_GMU). */
	rc = enableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxoAonCbcr, true);
	if (rc == kIOReturnSuccess) {
		rc = enableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcAhbCbcr, false, 10u);
	}
	if (rc == kIOReturnSuccess) {
		rc = enableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxoCbcr, true);
	}
	if (rc == kIOReturnSuccess) {
		rc = enableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcSleepCbcr, true);
	}
	if (rc == kIOReturnSuccess) {
		rc = enableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxSnocDvmCbcr, true);
	}
	if (rc == kIOReturnSuccess) {
		rc = enableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGmuCbcr, true);
	}
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=cx-branches result=%d\n", rc);
		powerOffCxLocked();
		IOLockUnlock(fLock);
		return rc;
	}

	fGmuCbcr     = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGmuCbcr);
	fMemnocCbcr  = hwRead32(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMemnocOff);
	fSnocDvmCbcr = hwRead32(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuSnocDvmOff);
	uint32_t curDdr = hwRead32(kIOQcomGpuCcRegGccGpu, kIOQcomGccDdrssGpuAxiOff);
	fCxPowered   = true;

	SWEET_LOG_INFO("SWEET GPUCC: planID=G1 phase=cx-on result=0 qmp-wa=%u gdsc=0x%x->0x%x gmu=0x%x mem=0x%x ddr=0x%x\n",
	    fQmpWaSent ? 1u : 0u, fCxGdscrBefore, fCxGdscrAfter, fGmuCbcr, fMemnocCbcr, curDdr);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGpuCC::powerOffCxLocked(bool collapseCxGdsc)
{
	IOReturn collapseRc = kIOReturnSuccess;
	if (fMapped) {
		/* Reverse-disable GPUCC CX branches (normal path keeps qcom,skip-disable on gpu_cx_gdsc). */
		disableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGmuCbcr);
		disableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxSnocDvmCbcr);
		disableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcSleepCbcr);
		disableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxoCbcr);
		disableBranchLocked(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxoAonCbcr);
		(void)setGmuRcgLocked(kIOQcomGpuCcGmuCfgXo);

		/* Disable GCC GPU branches we enabled (never touch CFG_AHB). */
		disableBranchLocked(kIOQcomGpuCcRegGccGpu, kIOQcomGccDdrssGpuAxiOff);
		disableBranchLocked(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuSnocDvmOff);
		disableBranchLocked(kIOQcomGpuCcRegGccGpu, kIOQcomGccGpuMemnocOff);
		uint32_t gpll = hwRead32(kIOQcomGpuCcRegGccGpll0, kIOQcomGccGpll0VoteOff);
		uint32_t clr  = gpll & ~(kIOQcomGccGpuGpll0Bit | kIOQcomGccGpuGpll0DivBit);
		if (clr != gpll) {
			hwWrite32(kIOQcomGpuCcRegGccGpll0, kIOQcomGccGpll0VoteOff, clr);
		}

		/* kgsl_gmu.c:1599-1605 + gdsc-regulator.c:462-475: during GMU hang recovery ONLY,
		 * bypass qcom,skip-disable (REGULATOR_MODE_IDLE) to collapse gpu_cx_gdsc (0x106c)
		 * so GMU CM3 / RSCC / GPU-SMMU undergo a clean cold power-reset. */
		if (collapseCxGdsc) {
			uint32_t gdscr = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr);
			hwWrite32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr, gdscr | kIOQcomGdscSwCollapseBit);
			(void)hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr);
			hwDelayUs(1u);

			bool pwrOff = false;
			uint32_t hwCtrl = 0u;
			for (uint32_t i = 0u; i < 2000u; ++i) {
				hwCtrl = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxHwCtrl);
				gdscr  = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcCxGdscr);
				if ((hwCtrl & kIOQcomGdscPwrOnBit) == 0u &&
				    (gdscr & kIOQcomGdscPwrOnBit) == 0u) {
					pwrOff = true;
					break;
				}
				hwDelayUs(50u);
			}
			fCxHwCtrl     = hwCtrl;
			fCxGdscrAfter = gdscr;
			collapseRc    = pwrOff ? kIOReturnSuccess : kIOReturnTimeout;
		}
	}
	fCxPowered = false;

	if (fCxFloorVoted) {
		fCxFloorVoted = false;
		IOLockUnlock(fLock);
		(void)hwSetCxFloor(0u);
		IOLockLock(fLock);
	}
	return collapseRc;
}

IOReturn
IOQcomGpuCC::powerOffGxForRecovery(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping || !fMapped || !fCxPowered) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	/* adreno_a6xx_gmu.c:1289-1310: assert SW_COLLAPSE on gpu_gx_gdsc (0x100c)
	 * while GMU CM3 is held in reset and poll PWR_ON (BIT 31) == 0. */
	uint32_t v = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGxGdscr);
	if ((v & kIOQcomGdscSwCollapseBit) == 0u) {
		hwWrite32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGxGdscr, v | kIOQcomGdscSwCollapseBit);
	}
	bool off = false;
	for (uint32_t i = 0u; i < 1000u; ++i) {
		uint32_t cur = hwRead32(kIOQcomGpuCcRegGpucc, kIOQcomGpuCcGxGdscr);
		if ((cur & kIOQcomGdscPwrOnBit) == 0u) {
			off = true;
			break;
		}
		hwDelayUs(10u);
	}
	IOLockUnlock(fLock);
	return off ? kIOReturnSuccess : kIOReturnTimeout;
}

IOReturn
IOQcomGpuCC::powerOffCxForRecovery(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	IOReturn rc = powerOffCxLocked(true);
	SWEET_LOG_INFO("SWEET GPUCC: planID=G2 phase=cx-collapse result=%d gdsc=0x%x hw=0x%x\n",
	    rc, fCxGdscrAfter, fCxHwCtrl);
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGpuCC::powerOffCx(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	bool wasOn = fCxPowered || fCxFloorVoted;
	(void)powerOffCxLocked(false);
	if (wasOn) {
		SWEET_LOG_INFO("SWEET GPUCC: planID=G1 phase=cx-off result=0 writes=%u\n", fWrites);
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

bool
IOQcomGpuCC::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	fSuperStarted = true;
	fProvider     = provider;

	if (!parseAdtProperties(provider)) {
		SWEET_LOG_ERROR("SWEET GPUCC: planID=G1 phase=adt-validate result=-1\n");
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}

	fLock = IOLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}

	fReady = true;
	if (!gGpuCcSlot.publish(this)) {
		fReady = false;
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}

	SWEET_LOG_INFO("SWEET GPUCC: planID=G1 phase=ready result=0 base=0x%llx writes=0\n",
	    (unsigned long long)fRegBase[kIOQcomGpuCcRegGpucc]);
	registerService();
	return true;
}

IOReturn
IOQcomGpuCC::copySnapshot(IOQcomGpuCcSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	out->ready         = fReady;
	out->cxPowered     = fCxPowered;
	out->qmpWaSent     = fQmpWaSent;
	out->cxGdscrBefore = fCxGdscrBefore;
	out->cxGdscrAfter  = fCxGdscrAfter;
	out->cxHwCtrl      = fCxHwCtrl;
	out->gmuCfgRcgr    = fGmuCfgRcgr;
	out->gmuCbcr       = fGmuCbcr;
	out->memnocCbcr    = fMemnocCbcr;
	out->snocDvmCbcr   = fSnocDvmCbcr;
	out->writes        = fWrites;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

bool
IOQcomGpuCC::willTerminate(IOService *provider, IOOptionBits options)
{
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		IOLockUnlock(fLock);
	}
	return IOService::willTerminate(provider, options);
}

void
IOQcomGpuCC::stop(IOService *provider)
{
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady    = false;
		powerOffCxLocked();
		hwUnmapWindows();
		IOLockUnlock(fLock);
	}
	gGpuCcSlot.unpublish(this);
	releaseResources();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
	fProvider = NULL;
}

void
IOQcomGpuCC::releaseResources(void)
{
	hwUnmapWindows();
#if !defined(SWEET_GPU_HOST_TEST)
	if (fRpmh) {
		if (fRpmhClient != 0ULL) {
			fRpmh->detachConsumer(fRpmhClient);
			fRpmhClient = 0ULL;
		}
		fRpmh->release();
		fRpmh = NULL;
	}
#endif
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
}

void
IOQcomGpuCC::free(void)
{
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
