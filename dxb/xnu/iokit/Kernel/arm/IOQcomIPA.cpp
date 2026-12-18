/*
 * Qualcomm SM8150 (LG G8X mh2lm) IPA v4.1 + GSI v2.0 Native IOService (B3).
 */
#include "IOQcomIPA.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include "IOQcomPIL.h"
#include "IOQcomSMEM.h"
#include "IOQcomSMP2P.h"
#include "IOQcomQRTR.h"
#include "IOQcomQMP.h"
#include "IOQcomIpaQmap.h"
#include "SweetRPMh.h"
#include "../../../bsd/dev/sweet_pdp_net.h"

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern "C" void sweet_log_flush_now(void);
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);

#define super IOService
OSDefineMetaClassAndStructors(IOQcomIPA, IOService)

IOQcomSingletonSlot<IOQcomIPA> IOQcomIPA::sSlot;

namespace {

struct IpaBcmSpec {
	const char *name;
	uint32_t    voteX;
	uint32_t    voteY;
	bool        required;
};

/*
 * SM8150 IPA v4.1 SVS2 active BCM votes (derived from sm8150.dtsi:3634-3663 &
 * sm8150-bus.dtsi; CN0 config bus goes separately through SweetRPMh::requestRegisterBandwidth).
 * ACV uses BCM_TCS_CMD_ACV_APPS = 0x8 (msm_bus_arb_rpmh.c:31).
 */
static const IpaBcmSpec kIpaBcmTable[] = {
	{ "IP0",  0u,   125u, true  }, /* RPMH_IPA_CLK SVS2 (~100 MHz) */
	{ "SH5",  16u,  32u,  false }, /* config: mas_acm_apps */
	{ "SH2",  16u,  32u,  false }, /* config: slv_qns_gem_noc_snoc */
	{ "SN15", 16u,  32u,  false }, /* config: mas_qnm_gemnoc */
	{ "SN3",  16u,  32u,  false }, /* config: slv_qns_cnoc */
	{ "SN11", 32u,  256u, false }, /* memory/imem: mas_qnm_aggre2_noc */
	{ "SN1",  32u,  256u, false }, /* imem: slv_qxs_imem */
	{ "SN0",  32u,  256u, false }, /* memory: slv_qns_gemnoc_sf */
	{ "SH0",  32u,  256u, false }, /* memory: slv_qns_llcc */
	{ "MC0",  32u,  256u, false }, /* memory: slv_ebi */
	{ "ACV",  0u,   8u,   false }, /* DDR active-only vote (ACV_APPS) */
};
static constexpr uint32_t kIpaBcmCount = (uint32_t)(sizeof(kIpaBcmTable) / sizeof(kIpaBcmTable[0]));

static inline uint32_t
ipaMmioRead32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile const uint32_t *)(base + (vm_offset_t)off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void
ipaMmioWrite32(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + (vm_offset_t)off) = val;
	__asm__ volatile("dsb oshst" ::: "memory");
}

static uint32_t
ipaReadBootMode(void)
{
	/* Default to 2 (B4 full GSI TX/RX + pdp_ip0..3) when /arm-io/ipa is present in ADT;
	 * opt down to 1 (B3 drain only) or 0 (disable) via sweetipa=0/1. */
	uint32_t mode = 2u;
	(void)PE_parse_boot_argn("sweetipa", &mode, sizeof(mode));
	return mode;
}

static int
sysctl_sweet_ipa_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[240];
	IOQcomIPA *ipa = IOQcomIPA::copyController();
	if (!ipa) {
		int n = snprintf(buf, sizeof(buf), "ipa=absent mode=%u\n", IOQcomIPA::bootMode());
		return SYSCTL_OUT(req, buf, (size_t)((n > 0) ? n : 0));
	}
	IOQcomIpaSnapshot s = {};
	ipa->copySnapshot(&s);
	ipa->release();
	int n = snprintf(buf, sizeof(buf),
	    "m=%u hw=%u qmi=%u uc=%u pc=%u ver=%#x gsi=%#x ch=%#x imm=%u cb=%u flt=%u/%u "
	    "i20=%u i21=%u i22=%u i23=%u/%u dpm=%u wda=%u irq=%u/%u "
	    "tx=%llu/%llu rx=%llu/%u err=%u/%d\n",
	    s.mode, s.hwReady ? 1u : 0u, s.qmiReady ? 1u : 0u, s.ucReady ? 1u : 0u,
	    s.ipaPcSent ? 1u : 0u, s.ipaVersion, s.gsiStatus, s.chStartedMask, s.immCmdsOk,
	    s.smmuCb, s.smmuGlobalFaults, s.smmuCbFaults,
	    s.qmiIndReg, s.qmiInitDriverOk, s.qmiInitCompleteInd,
	    s.qmiFilterReqs, s.qmiFilterRules,
	    s.dpmOpenOk ? 1u : 0u, s.wdaFmtOk ? 1u : 0u,
	    s.ipaIrqCount, s.gsiIrqCount,
	    (unsigned long long)s.txDataPkts, (unsigned long long)s.txDataDrops,
	    (unsigned long long)s.rxDataPkts, s.rxBadFrames, s.errCount, (int)s.lastError);
	if (n < 0) n = 0;
	if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1u);
	return SYSCTL_OUT(req, buf, (size_t)n);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_ipa, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_ipa_handler, "A", "MH2LM SM8150 IPA v4.1 B3 telemetry");

} /* namespace */

IOQcomIPA *
IOQcomIPA::copyController(void)
{
	return sSlot.copy();
}

uint32_t
IOQcomIPA::bootMode(void)
{
	return ipaReadBootMode();
}

uint32_t IOQcomIPA::ipaRead32(uint32_t off) const { return ipaMmioRead32(fIpaRegBase, off); }
void     IOQcomIPA::ipaWrite32(uint32_t off, uint32_t val) const { ipaMmioWrite32(fIpaRegBase, off, val); }
uint32_t IOQcomIPA::sramRead32(uint32_t off) const { return ipaMmioRead32(fIpaSramBase, off); }
void     IOQcomIPA::sramWrite32(uint32_t off, uint32_t val) const { ipaMmioWrite32(fIpaSramBase, off, val); }
uint32_t IOQcomIPA::gsiRead32(uint32_t off) const { return ipaMmioRead32(fGsiBase, off); }
void     IOQcomIPA::gsiWrite32(uint32_t off, uint32_t val) const { ipaMmioWrite32(fGsiBase, off, val); }

void
IOQcomIPA::ringChDoorbell(uint32_t chId, uint64_t iova) const
{
	/* SM8150 GSI v2.0 requires MSB (DOORBELL_1) BEFORE LSB (DOORBELL_0)! */
	gsiWrite32(ioQcomGsiChDoorbellMsb(chId), (uint32_t)(iova >> 32));
	gsiWrite32(ioQcomGsiChDoorbellLsb(chId), (uint32_t)(iova & 0xffffffffULL));
}

void
IOQcomIPA::ringEvDoorbell(uint32_t evId, uint64_t iova) const
{
	gsiWrite32(ioQcomGsiEvDoorbellMsb(evId), (uint32_t)(iova >> 32));
	gsiWrite32(ioQcomGsiEvDoorbellLsb(evId), (uint32_t)(iova & 0xffffffffULL));
}

void
IOQcomIPA::cleanDmaRange(const void *va, size_t len) const
{
	if (!va || len == 0u) return;
	FlushPoC_DcacheRegion((vm_offset_t)va, len);
	__asm__ volatile("dsb sy" ::: "memory");
}

bool
IOQcomIPA::init(OSDictionary *dictionary)
{
	if (!super::init(dictionary)) return false;
	fProvider         = NULL;
	fLock             = NULL;
	fTxLock           = NULL;
	fWaitLock         = NULL;
	fWorkLoop         = NULL;
	fCmdGate          = NULL;
	fCmdGateAdded     = false;
	fMode             = 0u;
	fReady            = false;
	fStopping         = false;
	fPublished        = false;
	fSuperStarted     = false;
	fPmInitialized    = false;
	fPmPowerState     = 1u;
	fModemActive      = false;
	fBcmSuspended     = false;
	fIpaRegPa         = kIOQcomIpaRegBasePa;
	fIpaRegSize       = kIOQcomIpaRegSize;
	fIpaSramPa        = kIOQcomIpaSramBasePa;
	fIpaSramWinSize   = kIOQcomIpaSramWindowSize;
	fGsiPa            = kIOQcomIpaGsiBasePa;
	fGsiWinSize       = kIOQcomIpaGsiSize;
	fImemPa           = kIOQcomIpaImemPa;
	fImemSize         = kIOQcomIpaImemSize;
	fIovaBase         = kIOQcomIpaIovaBase;
	fIovaSize         = kIOQcomIpaIovaSize;
	fSmmuSidAp        = kIOQcomIpaSmmuSidAp;
	fSmmuSidUc        = kIOQcomIpaSmmuSidUc;
	fIpaRegBase       = 0u;
	fIpaRegMapSize    = 0u;
	fIpaSramBase      = 0u;
	fIpaSramSize      = 0u;
	fGsiBase          = 0u;
	fGsiSize          = 0u;
	fIpaIrqSource     = NULL;
	fGsiIrqSource     = NULL;
	fIpaIrqAdded      = false;
	fGsiIrqAdded      = false;
	fHwIrqsEnabled    = false;
	fGsiWaitChan      = 0u;
	fGsiChIrqLatched  = 0u;
	fGsiEvIrqLatched  = 0u;
	fGsiIeobLatched   = 0u;
	fGsiGlobErrLatched= 0u;
	fIpaIrqCount      = 0u;
	fGsiIrqCount      = 0u;
	fSmemFilterVa     = NULL;
	fSmemFilterPa     = 0ULL;
	fSmemFilterMappedIova = 0ULL;
	fSmemFilterMappedSize = 0ULL;
	fSmp2pRegistered  = false;
	fSmp2pInBits      = 0u;
	fSmp2pOutBits     = 0u;
	fRpmhClientId     = 0ULL;
	fRpmhCn0Voted     = false;
	fBcmVotedMask     = 0u;
	fIommuInit        = false;
	fSmmuActive       = false;
	fSmmuCb           = 0u;
	fSmmuCbToken      = 0ULL;
	fSmmuSmrAp        = 0u;
	fSmmuSmrApToken   = 0ULL;
	fSmmuSmrUc        = 0u;
	fSmmuSmrUcToken   = 0ULL;
	fNextIova         = kIOQcomIpaIovaBase;
	fImemMapped       = false;
	fHwReady          = false;
	fUcReady          = false;
	fIpaPcSent        = false;
	fIsSsrReload      = false;
	fIpaVersion       = 0u;
	fSmemHwSize       = 0u;
	fSmemRestrBytes   = 0u;
	fGsiStatus        = 0u;
	fGsiMaxCh         = 0u;
	fGsiMaxEv         = 0u;
	fImmCmdsOk        = 0u;
	fRxDrainPkts      = 0u;
	fTxDataPkts       = 0ULL;
	fTxDataBytes      = 0ULL;
	fTxDataDrops      = 0ULL;
	fRxDataPkts       = 0ULL;
	fRxDataBytes      = 0ULL;
	fRxBadFrames      = 0u;
	fErrCount         = 0u;
	fLastError        = kIOReturnSuccess;
	memset(fChans, 0, sizeof(fChans));
	memset(&fTableBuf, 0, sizeof(fTableBuf));
	memset(&fZeroBuf, 0, sizeof(fZeroBuf));
	memset(&fCmdScratch, 0, sizeof(fCmdScratch));
	memset(fLanRxBufs, 0, sizeof(fLanRxBufs));
	memset(fModemRxBufs, 0, sizeof(fModemRxBufs));
	memset(fModemTxPages, 0, sizeof(fModemTxPages));
	fPdpTxRegistered   = false;
	fIpaServerUp       = false;
	fWatchIdIpaQ6      = 0u;
	fWatchIdDpm        = 0u;
	fWatchIdWda        = 0u;
	fQmiIpaQ6Found     = false;
	fQmiDpmFound       = false;
	fQmiWdaFound       = false;
	fQmiIpaQ6Node      = 0u;
	fQmiIpaQ6Port      = 0u;
	fQmiDpmNode        = 0u;
	fQmiDpmPort        = 0u;
	fQmiWdaNode        = 0u;
	fQmiWdaPort        = 0u;
	fQmiReady          = false;
	fDpmOpenOk         = false;
	fWdaFmtOk          = false;
	fServerState.reset();
	fHandshakeCall     = NULL;
	return true;
}

bool
IOQcomIPA::start(IOService *provider)
{
	if (!provider) return false;
	if (!super::start(provider)) return false;
	fSuperStarted = true;
	fProvider     = provider;
	fMode         = ipaReadBootMode();
	parseAdtConfig(provider);

	if (sSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET IPA: planID=B3 phase=start detail=duplicate-instance\n");
		super::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOLockAlloc();
	fTxLock = IOLockAlloc();
	fWaitLock = IOSimpleLockAlloc();
	fWorkLoop = IOWorkLoop::workLoop();
	fCmdGate = IOCommandGate::commandGate(this);
	fHandshakeCall = thread_call_allocate(&IOQcomIPA::handshakeWorkTrampoline, (thread_call_param_t)this);
	if (!fLock || !fTxLock || !fWaitLock || !fWorkLoop || !fCmdGate || !fHandshakeCall ||
	    fWorkLoop->addEventSource(fCmdGate) != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=start result=%d detail=alloc-failed\n",
		    kIOReturnNoMemory);
		super::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fCmdGateAdded = true;

	/* Static SYSCTL_PROC auto-registers via __sysctl_set during bsd_init;
	 * never manually register it again (would create an SLIST cycle!). */

	/* Sanity-check static SM8150 v4.1 SRAM layout before touching hardware. */
	if (!ioQcomIpaValidateSramTable((uint32_t)kIOQcomIpaSramHwSize)) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=start detail=invalid-sram-table\n");
		fWorkLoop->removeEventSource(fCmdGate);
		fCmdGateAdded = false;
		super::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fReady = true;
	if (!sSlot.publish(this)) {
		SWEET_LOG_WARN("SWEET IPA: planID=B3 phase=start detail=publish-race\n");
		fReady = false;
		fWorkLoop->removeEventSource(fCmdGate);
		fCmdGateAdded = false;
		super::stop(provider);
		fSuperStarted = false;
		return false;
	}
	fPublished = true;
	{
		static IOPMPowerState kIpaPowerStates[2] = {
			{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
			  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
		};
		if (IOService *pmParent = provider->inPlane(gIOPowerPlane) ? provider : getPMRootDomain()) {
			PMinit();
			pmParent->joinPMtree(this);
			if (registerPowerDriver(this, kIpaPowerStates, 2u) == kIOReturnSuccess) {
				fPmInitialized = true;
				fPmPowerState = 1u;
			} else {
				PMstop();
			}
		}
	}
	registerService();
	SWEET_LOG_INFO(
	    "SWEET IPA: planID=B3 phase=ready result=0 mode=%u reg=%#llx sram=%#llx gsi=%#llx sids=%#x/%#x\n",
	    fMode, (unsigned long long)fIpaRegPa,
	    (unsigned long long)fIpaSramPa,
	    (unsigned long long)fGsiPa,
	    fSmmuSidAp, fSmmuSidUc);
	return true;
}

void
IOQcomIPA::parseAdtConfig(IOService *provider)
{
	if (!provider) return;
	if (IODeviceMemory *m0 = provider->getDeviceMemoryWithIndex(0)) {
		fIpaRegPa   = (uint64_t)m0->getPhysicalAddress();
		fIpaRegSize = (uint64_t)m0->getLength();
	}
	if (IODeviceMemory *m1 = provider->getDeviceMemoryWithIndex(1)) {
		fIpaSramPa      = (uint64_t)m1->getPhysicalAddress();
		fIpaSramWinSize = (uint64_t)m1->getLength();
	}
	if (IODeviceMemory *m2 = provider->getDeviceMemoryWithIndex(2)) {
		fGsiPa      = (uint64_t)m2->getPhysicalAddress();
		fGsiWinSize = (uint64_t)m2->getLength();
	}
	if (OSData *d = OSDynamicCast(OSData, provider->getProperty("ipa-imem-region"))) {
		if (d->getLength() == 16u) {
			uint64_t v[2] = {};
			memcpy(v, d->getBytesNoCopy(), 16u);
			if (v[0] != 0ULL && (v[0] & 0xfffULL) == 0ULL &&
			    v[1] >= 0x1000ULL && (v[1] & 0xfffULL) == 0ULL) {
				fImemPa   = v[0];
				fImemSize = v[1];
			}
		}
	}
	if (OSData *d = OSDynamicCast(OSData, provider->getProperty("ipa-smmu-sids"))) {
		if (d->getLength() == 8u) {
			uint32_t s[2] = {};
			memcpy(s, d->getBytesNoCopy(), 8u);
			if (s[0] != s[1] && s[0] < 0x8000u && s[1] < 0x8000u) {
				fSmmuSidAp = s[0];
				fSmmuSidUc = s[1];
			}
		}
	}
	if (OSData *d = OSDynamicCast(OSData, provider->getProperty("ipa-iova-range"))) {
		if (d->getLength() == 16u) {
			uint64_t r[2] = {};
			memcpy(r, d->getBytesNoCopy(), 16u);
			if (r[0] != 0ULL && (r[0] & 0xfffULL) == 0ULL &&
			    r[1] >= 0x100000ULL && (r[1] & 0xfffULL) == 0ULL &&
			    r[0] + r[1] > r[0]) {
				fIovaBase = r[0];
				fIovaSize = r[1];
			}
		}
	}
	fNextIova = fIovaBase;
}

IOReturn
IOQcomIPA::mapMmioRegions(void)
{
	if (fIpaRegBase != 0u && fIpaSramBase != 0u && fGsiBase != 0u) {
		return kIOReturnSuccess;
	}
	const uint64_t pa0 = fIpaRegPa,  sz0 = fIpaRegSize;
	const uint64_t pa1 = fIpaSramPa, sz1 = fIpaSramWinSize;
	const uint64_t pa2 = fGsiPa,     sz2 = fGsiWinSize;
	/* Validate ADT-provided alignment & minimum register window sizes (data-driven, no fixed PA). */
	if (pa0 == 0ULL || pa1 < pa0 || pa2 == 0ULL ||
	    (pa0 & 0x3fffULL) != 0ULL || (pa2 & 0x3fffULL) != 0ULL ||
	    sz0 < 0x4000u || sz1 < kIOQcomIpaSramHwSize || sz2 < 0x20000u ||
	    (pa1 - pa0) + sz1 > 0x40000ULL) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=mmio-bad reg=%#llx/%#llx sram=%#llx/%#llx gsi=%#llx/%#llx\n",
		    (unsigned long long)pa0, (unsigned long long)sz0,
		    (unsigned long long)pa1, (unsigned long long)sz1,
		    (unsigned long long)pa2, (unsigned long long)sz2);
		return kIOReturnBadArgument;
	}

	/* XNU on mh2lm uses 16 KiB pages (0x4000): pmap_remove_options() panics if
	 * ml_io_unmap() receives a non-16K-aligned base or size (e.g. 0x7000 or 0x01e47000).
	 * Map one 16K-aligned window covering both ipa-reg and ipa-shared, plus 16K-aligned gsi. */
	const uint64_t regEnd = (sz0 > (pa1 - pa0) + sz1) ? sz0 : ((pa1 - pa0) + sz1);
	const vm_size_t ipaCombinedSz = (vm_size_t)((regEnd + 0x3fffULL) & ~0x3fffULL);
	const vm_size_t gsiAlignedSz  = (vm_size_t)((sz2 + 0x3fffULL) & ~0x3fffULL);
	fIpaRegBase = ml_io_map_unmappable((vm_offset_t)pa0, ipaCombinedSz, VM_WIMG_IO);
	fGsiBase    = ml_io_map_unmappable((vm_offset_t)pa2, gsiAlignedSz, VM_WIMG_IO);
	if (!fIpaRegBase || !fGsiBase) {
		fIpaRegMapSize = fIpaRegBase ? ipaCombinedSz : 0u;
		fGsiSize       = fGsiBase ? gsiAlignedSz : 0u;
		unmapMmioRegions();
		return kIOReturnNoMemory;
	}
	fIpaRegMapSize = ipaCombinedSz;
	fIpaSramBase   = fIpaRegBase + (vm_offset_t)(pa1 - pa0); /* +0x7000 */
	fIpaSramSize   = (vm_size_t)sz1;
	fGsiSize       = gsiAlignedSz;
	return kIOReturnSuccess;
}

void
IOQcomIPA::unmapMmioRegions(void)
{
	fIpaSramBase = 0u;
	fIpaSramSize = 0u;
	if (fIpaRegBase) { ml_io_unmap(fIpaRegBase, fIpaRegMapSize); fIpaRegBase = 0u; fIpaRegMapSize = 0u; }
	if (fGsiBase)    { ml_io_unmap(fGsiBase, fGsiSize);          fGsiBase    = 0u; fGsiSize       = 0u; }
}

IOReturn
IOQcomIPA::registerInterrupts(void)
{
	if (!fProvider || !fWorkLoop) return kIOReturnNotReady;
	if (!fIpaIrqSource) {
		fIpaIrqSource = IOFilterInterruptEventSource::filterInterruptEventSource(
		    this, &IOQcomIPA::ipaIrqAction, &IOQcomIPA::ipaIrqFilter, fProvider, 0);
		if (!fIpaIrqSource) return kIOReturnNoResources;
		IOReturn rc = fWorkLoop->addEventSource(fIpaIrqSource);
		if (rc != kIOReturnSuccess) {
			OSSafeReleaseNULL(fIpaIrqSource);
			return rc;
		}
		fIpaIrqAdded = true;
		fIpaIrqSource->enable();
	}
	if (!fGsiIrqSource) {
		fGsiIrqSource = IOFilterInterruptEventSource::filterInterruptEventSource(
		    this, &IOQcomIPA::gsiIrqAction, &IOQcomIPA::gsiIrqFilter, fProvider, 1);
		if (!fGsiIrqSource) {
			teardownInterrupts();
			return kIOReturnNoResources;
		}
		IOReturn rc = fWorkLoop->addEventSource(fGsiIrqSource);
		if (rc != kIOReturnSuccess) {
			OSSafeReleaseNULL(fGsiIrqSource);
			teardownInterrupts();
			return rc;
		}
		fGsiIrqAdded = true;
		fGsiIrqSource->enable();
	}
	return kIOReturnSuccess;
}

void
IOQcomIPA::enableHwInterrupts(void)
{
	if (fIpaRegBase) {
		ipaWrite32(kIOQcomIpaRegIrqClrEe0, 0xffffffffu);
		ipaWrite32(kIOQcomIpaRegIrqEnEe0, kIOQcomIpaIrqUc0 | kIOQcomIpaIrqUc1);
	}
	if (fGsiBase) {
		gsiWrite32(kIOQcomGsiRegCntxtSrcChIrqClr, 0xffffffffu);
		gsiWrite32(kIOQcomGsiRegCntxtSrcEvIrqClr, 0xffffffffu);
		gsiWrite32(kIOQcomGsiRegCntxtSrcIeobIrqClr, 0xffffffffu);
		gsiWrite32(kIOQcomGsiRegCntxtGlobIrqClr, 0xffffffffu);
		gsiWrite32(kIOQcomGsiRegCntxtGsiIrqClr, 0xffffffffu);
		gsiWrite32(kIOQcomGsiRegCntxtSrcChIrqMsk, 0x0001ffffu);
		gsiWrite32(kIOQcomGsiRegCntxtSrcEvIrqMsk, 0x00000fffu);
		gsiWrite32(kIOQcomGsiRegCntxtSrcIeobIrqMsk, 0x00000fffu);
		gsiWrite32(kIOQcomGsiRegCntxtGlobIrqEn, 0x0000000fu);
		gsiWrite32(kIOQcomGsiRegCntxtGsiIrqEn, 0x0000000eu); /* keep BREAK_POINT bit 0 masked */
		gsiWrite32(kIOQcomGsiRegCntxtTypeIrqMsk, kIOQcomGsiIrqTypeAll);
	}
	fHwIrqsEnabled = true;
}

void
IOQcomIPA::maskHwInterrupts(void)
{
	if (!fHwIrqsEnabled) return;
	fHwIrqsEnabled = false;
	if (fIpaRegBase) {
		ipaWrite32(kIOQcomIpaRegIrqEnEe0, 0u);
		ipaWrite32(kIOQcomIpaRegIrqClrEe0, 0xffffffffu);
		(void)ipaRead32(kIOQcomIpaRegIrqEnEe0);
	}
	if (fGsiBase) {
		gsiWrite32(kIOQcomGsiRegCntxtTypeIrqMsk, 0u);
		gsiWrite32(kIOQcomGsiRegCntxtSrcChIrqMsk, 0u);
		gsiWrite32(kIOQcomGsiRegCntxtSrcEvIrqMsk, 0u);
		gsiWrite32(kIOQcomGsiRegCntxtSrcIeobIrqMsk, 0u);
		gsiWrite32(kIOQcomGsiRegCntxtGlobIrqEn, 0u);
		gsiWrite32(kIOQcomGsiRegCntxtGsiIrqEn, 0u);
		(void)gsiRead32(kIOQcomGsiRegCntxtTypeIrqMsk);
	}
}

void
IOQcomIPA::teardownInterrupts(void)
{
	maskHwInterrupts();
	if (fGsiIrqSource) {
		fGsiIrqSource->disable();
		if (fGsiIrqAdded && fWorkLoop) {
			fWorkLoop->removeEventSource(fGsiIrqSource);
			fGsiIrqAdded = false;
		}
		OSSafeReleaseNULL(fGsiIrqSource);
	}
	if (fIpaIrqSource) {
		fIpaIrqSource->disable();
		if (fIpaIrqAdded && fWorkLoop) {
			fWorkLoop->removeEventSource(fIpaIrqSource);
			fIpaIrqAdded = false;
		}
		OSSafeReleaseNULL(fIpaIrqSource);
	}
}

IOReturn
IOQcomIPA::allocSmemFilterTable(void)
{
	if (fSmemFilterVa && fSmemFilterPa != 0ULL) return kIOReturnSuccess;
	IOQcomSMEM *smem = IOQcomSMEM::waitForController(5000000000ULL);
	if (!smem) return kIOReturnNotReady;

	void *va = NULL;
	size_t sz = 0u;
	IOReturn rc = smem->allocItem(kIOQcomSmemHostMpss, kIOQcomIpaSmemFilterItem,
	    kIOQcomIpaSmemFilterSize, &va);
	if (rc == kIOReturnExclusiveAccess || rc == kIOReturnSuccess) {
		rc = smem->getItem(kIOQcomSmemHostMpss, kIOQcomIpaSmemFilterItem, &va, &sz);
	}
	uint64_t pa = 0ULL;
	if (rc == kIOReturnSuccess && va) {
		memset(va, 0, (sz >= kIOQcomIpaSmemFilterSize) ? kIOQcomIpaSmemFilterSize : sz);
		__asm__ volatile("dsb sy" ::: "memory");
		rc = smem->virtToPhys(va, &pa);
	}
	smem->release();
	if (rc != kIOReturnSuccess || !va || pa == 0ULL) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=smem497 result=%d sz=%zu\n", rc, sz);
		return (rc == kIOReturnSuccess) ? kIOReturnIOError : rc;
	}
	fSmemFilterVa = va;
	fSmemFilterPa = pa;
	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=smem497 result=0 pa=%#llx sz=%zu\n",
	    (unsigned long long)pa, sz);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::voteOneBcmSync(SweetRPMh *rpmh, const char *name,
    uint32_t voteX, uint32_t voteY, bool enable)
{
	if (!rpmh || !name || fRpmhClientId == 0ULL) return kIOReturnNotReady;
	uint64_t token = 0ULL;
	IOReturn rc = kIOReturnBusy;
	for (uint32_t attempt = 0u; attempt < 25u; ++attempt) {
		rc = rpmh->requestBcmVoteByName(fRpmhClientId, name, voteX, voteY, enable, &token);
		if (rc != kIOReturnBusy && rc != kIOReturnNotReady) break;
		if (rpmh->waitForSlot(50u, &fStopping) == kIOReturnAborted) return kIOReturnAborted;
	}
	if (rc != kIOReturnSuccess || token == 0ULL) return rc;

	SweetClockVoteStatus st = {};
	IOReturn qrc = rpmh->waitForClockVote(fRpmhClientId, token, &st, 500u, &fStopping);
	if (qrc != kIOReturnSuccess) return qrc;
	if (st.state == SweetRPMhComplete) return st.result;
	if (st.state == SweetRPMhFailed) {
		return (st.result != kIOReturnSuccess) ? st.result : kIOReturnIOError;
	}
	return kIOReturnTimeout;
}

IOReturn
IOQcomIPA::voteIpaClocksAndBcms(bool enable)
{
	OSDictionary *match = IOService::serviceMatching("SweetRPMh");
	if (!match) return kIOReturnNoMemory;
	IOService *matched = IOService::waitForMatchingService(match, 5000000000ULL);
	match->release();
	SweetRPMh *rpmh = OSDynamicCast(SweetRPMh, matched);
	if (!rpmh) {
		OSSafeReleaseNULL(matched);
		return kIOReturnNotReady;
	}
	/* Event-driven wait for delegated executor readiness (zero polling). */
	(void)rpmh->waitForExecutorReady(1000u, &fStopping);
	if (fRpmhClientId == 0ULL) {
		IOReturn arc = rpmh->attachConsumer(&fRpmhClientId);
		if (arc != kIOReturnSuccess || fRpmhClientId == 0ULL) {
			rpmh->release();
			return arc;
		}
	}

	/* Config bus CN0 uses SweetRPMh::requestRegisterBandwidth to avoid colliding with display. */
	if (enable && !fRpmhCn0Voted) {
		uint64_t tok = 0ULL;
		IOReturn crc = kIOReturnBusy;
		for (uint32_t a = 0u; a < 20u; ++a) {
			crc = rpmh->requestRegisterBandwidth(fRpmhClientId, 40000000ULL, &tok);
			if (crc != kIOReturnBusy && crc != kIOReturnNotReady) break;
			if (rpmh->waitForSlot(50u, &fStopping) == kIOReturnAborted) break;
		}
		if (crc == kIOReturnSuccess && tok != 0ULL) {
			SweetRegisterBandwidthStatus rst = {};
			if (rpmh->waitForRegisterBandwidth(fRpmhClientId, tok, &rst, 500u, &fStopping) == kIOReturnSuccess &&
			    rst.state == SweetRPMhComplete) {
				fRpmhCn0Voted = true;
			}
		}
	} else if (!enable && fRpmhCn0Voted) {
		uint64_t tok = 0ULL;
		IOReturn crc = kIOReturnBusy;
		for (uint32_t a = 0u; a < 10u; ++a) {
			crc = rpmh->requestRegisterBandwidth(fRpmhClientId, 0ULL, &tok);
			if (crc != kIOReturnBusy && crc != kIOReturnNotReady) break;
			if (rpmh->waitForSlot(50u, &fStopping) == kIOReturnAborted) break;
		}
		if (crc == kIOReturnSuccess && tok != 0ULL) {
			SweetRegisterBandwidthStatus rst = {};
			(void)rpmh->waitForRegisterBandwidth(fRpmhClientId, tok, &rst, 300u, &fStopping);
		}
		fRpmhCn0Voted = false;
	}

	uint32_t ip0VoteY = kIpaBcmTable[0].voteY;
	if (enable) {
		SweetBcmMetadata ip0Meta = {};
		if (rpmh->copyBcmMetadataByName("IP0", &ip0Meta) == kIOReturnSuccess && ip0Meta.unit > 0u) {
			/* SM8150 sm8150.dtsi:3645 IP0 SVS2 vector ib=125 KBps (125000 B/s) / unit(40) = 3125.
			 * (TURBO ib=600 KBps -> 15000, fitting cleanly inside 14-bit [1..0x3fff].) */
			uint64_t calc = (125000ULL + (uint64_t)ip0Meta.unit - 1ULL) / (uint64_t)ip0Meta.unit;
			if (calc < 1ULL) calc = 1ULL;
			if (calc > 0x3fffULL) calc = 0x3fffULL;
			ip0VoteY = (uint32_t)calc;
			SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=ip0-meta addr=%#x unit=%u width=%u vcd=%u voteY=%u\n",
			    ip0Meta.address, ip0Meta.unit, ip0Meta.width, ip0Meta.vcd, ip0VoteY);
		}
	}

	uint32_t okMask = 0u;
	IOReturn fatalRc = kIOReturnSuccess;
	for (uint32_t i = 0u; i < kIpaBcmCount; ++i) {
		const IpaBcmSpec &b = kIpaBcmTable[i];
		uint32_t vx = enable ? b.voteX : 0u;
		uint32_t vy = enable ? ((i == 0u) ? ip0VoteY : b.voteY) : 0u;
		IOReturn brc = voteOneBcmSync(rpmh, b.name, vx, vy, enable);
		if (brc == kIOReturnSuccess) {
			okMask |= (1u << i);
		} else if (enable && b.required) {
			SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=bcm-vote name=%s result=%d\n",
			    b.name, brc);
			fatalRc = brc;
			break;
		} else if (enable && brc != kIOReturnNotFound) {
			SWEET_LOG_WARN("SWEET IPA: planID=B3 phase=bcm-opt name=%s result=%d\n",
			    b.name, brc);
		}
	}
	fBcmVotedMask = enable ? okMask : 0u;
	if (!enable && fRpmhClientId != 0ULL) {
		(void)rpmh->detachConsumer(fRpmhClientId);
		fRpmhClientId = 0ULL;
	}
	rpmh->release();

	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=bcm en=%u mask=%#x cn0=%u result=%d\n",
	    enable ? 1u : 0u, fBcmVotedMask, fRpmhCn0Voted ? 1u : 0u, fatalRc);
	return fatalRc;
}

IOReturn
IOQcomIPA::allocAndMapDma(size_t size, IOQcomIpaDmaBuf *out)
{
	if (!out || size == 0u || !fSmmuActive) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	IOReturn rc = IOQcomSMMU::allocDmaBuffer(size, &out->buf);
	if (rc != kIOReturnSuccess) return rc;
	out->allocated = true;
	memset(out->buf.va, 0, out->buf.size);
	cleanDmaRange(out->buf.va, out->buf.size);

	uint64_t iova = fNextIova;
	uint64_t alignedSize = (out->buf.size + 0xfffULL) & ~0xfffULL;
	if (iova + alignedSize > fIovaBase + fIovaSize) {
		IOQcomSMMU::freeDmaBuffer(&out->buf);
		out->allocated = false;
		return kIOReturnNoSpace;
	}
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (!smmu) {
		IOQcomSMMU::freeDmaBuffer(&out->buf);
		out->allocated = false;
		return kIOReturnNotReady;
	}
	rc = smmu->mapDmaBuffer(&fIommuDomain, fSmmuCb, fSmmuCbToken, iova,
	    kIOQcomIommuProtRead | kIOQcomIommuProtWrite, &out->buf);
	smmu->release();
	if (rc != kIOReturnSuccess) {
		IOQcomSMMU::freeDmaBuffer(&out->buf);
		out->allocated = false;
		return rc;
	}
	out->mapped = true;
	fNextIova = iova + alignedSize;
	return kIOReturnSuccess;
}

void
IOQcomIPA::freeAndUnmapDma(IOQcomIpaDmaBuf *buf)
{
	if (!buf) return;
	if (buf->mapped && fSmmuActive) {
		IOQcomSMMU *smmu = IOQcomSMMU::copyController();
		if (smmu) {
			(void)smmu->unmapDmaBuffer(&fIommuDomain, fSmmuCb, fSmmuCbToken, &buf->buf);
			smmu->release();
		}
		buf->mapped = false;
	}
	if (buf->allocated) {
		IOQcomSMMU::freeDmaBuffer(&buf->buf);
		buf->allocated = false;
	}
}

IOReturn
IOQcomIPA::setupSmmu(void)
{
	if (fSmmuActive) return kIOReturnSuccess;
	IOQcomSMMU *smmu = IOQcomSMMU::waitForController(5000000000ULL);
	if (!smmu) return kIOReturnNotReady;

	uint32_t cb = 0u, smrAp = 0u, smrUc = 0u;
	uint64_t cbTok = 0ULL, smrApTok = 0ULL, smrUcTok = 0ULL;
	bool cbAlloc = false, domInit = false, cbProg = false;
	bool apAlloc = false, apProg = false, ucAlloc = false, ucProg = false;
	IOReturn rc = kIOReturnError;

	do {
		rc = smmu->allocateContextBank("qcom-ipa", &cb, &cbTok);
		if (rc != kIOReturnSuccess) break;
		cbAlloc = true;

		rc = fIommuDomain.init(kIOQcomIommuDomainStage1, (uint16_t)(cb + 1u),
		    IOQcomSMMU::kernelPageOps());
		if (rc != kIOReturnSuccess) break;
		domInit = true;

		/* 1:1 map ADT-configured IMEM modem IPA tables (Device-nGnRnE). */
		rc = fIommuDomain.map(fImemPa, fImemPa, fImemSize,
		    kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuMemDevice);
		if (rc != kIOReturnSuccess) break;
		fImemMapped = true;

		/* 1:1 map SMEM_IPA_FILTER_TABLE (497, page-rounded) so IPA HW can read modem filter tables. */
		if (fSmemFilterPa != 0ULL) {
			uint64_t paStart = fSmemFilterPa & ~0xfffULL;
			uint64_t paEnd   = (fSmemFilterPa + kIOQcomIpaSmemFilterSize + 0xfffULL) & ~0xfffULL;
			uint64_t mapSz   = paEnd - paStart;
			rc = fIommuDomain.map(paStart, paStart, mapSz,
			    kIOQcomIommuProtRead | kIOQcomIommuProtWrite);
			if (rc != kIOReturnSuccess) break;
			fSmemFilterMappedIova = paStart;
			fSmemFilterMappedSize = mapSz;
		}

		IOQcomIommuContextRegs regs;
		memset(&regs, 0, sizeof(regs));
		rc = fIommuDomain.buildContextRegs(&regs);
		if (rc != kIOReturnSuccess) break;

		rc = smmu->programContextBank(cb, cbTok, regs);
		if (rc != kIOReturnSuccess) break;
		cbProg = true;

		/* SM8150 HYP requires TWO separate mask=0 SMRs (merging with mask=0x2 fails!). */
		rc = smmu->allocateSmr(fSmmuSidAp, 0u, cb, cbTok, "ipa-smmu-ap", &smrAp, &smrApTok);
		if (rc != kIOReturnSuccess) break;
		apAlloc = true;
		rc = smmu->programSmr(smrAp, smrApTok);
		if (rc != kIOReturnSuccess) break;
		apProg = true;

		rc = smmu->allocateSmr(fSmmuSidUc, 0u, cb, cbTok, "ipa-smmu-uc", &smrUc, &smrUcTok);
		if (rc != kIOReturnSuccess) break;
		ucAlloc = true;
		rc = smmu->programSmr(smrUc, smrUcTok);
		if (rc != kIOReturnSuccess) break;
		ucProg = true;

		fIommuInit     = true;
		fSmmuCb        = cb;
		fSmmuCbToken   = cbTok;
		fSmmuSmrAp     = smrAp;
		fSmmuSmrApToken= smrApTok;
		fSmmuSmrUc     = smrUc;
		fSmmuSmrUcToken= smrUcTok;
		fSmmuActive    = true;
		fNextIova      = fIovaBase;
		smmu->release();

		SWEET_LOG_INFO(
		    "SWEET IPA: planID=B3 phase=smmu result=0 cb=%u smrAp=%u(%#x) smrUc=%u(%#x) imem=%#llx smem=%#llx\n",
		    cb, smrAp, fSmmuSidAp, smrUc, fSmmuSidUc,
		    (unsigned long long)fImemPa,
		    (unsigned long long)fSmemFilterMappedIova);
		return kIOReturnSuccess;
	} while (false);

	if (ucProg)  (void)smmu->unprogramSmr(smrUc, smrUcTok);
	if (ucAlloc) (void)smmu->releaseSmr(smrUc, smrUcTok);
	if (apProg)  (void)smmu->unprogramSmr(smrAp, smrApTok);
	if (apAlloc) (void)smmu->releaseSmr(smrAp, smrApTok);
	if (cbProg)  (void)smmu->unprogramContextBank(cb, cbTok);
	if (domInit) { fIommuDomain.destroy(); fImemMapped = false; fSmemFilterMappedIova = 0ULL; fSmemFilterMappedSize = 0ULL; }
	if (cbAlloc) (void)smmu->releaseContextBank(cb, cbTok);
	smmu->release();
	SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=smmu result=%d\n", rc);
	return rc;
}

void
IOQcomIPA::teardownSmmu(void)
{
	releaseDmaBuffers();
	if (!fSmmuActive) return;
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (smmu) {
		(void)smmu->unprogramSmr(fSmmuSmrUc, fSmmuSmrUcToken);
		(void)smmu->releaseSmr(fSmmuSmrUc, fSmmuSmrUcToken);
		(void)smmu->unprogramSmr(fSmmuSmrAp, fSmmuSmrApToken);
		(void)smmu->releaseSmr(fSmmuSmrAp, fSmmuSmrApToken);
		(void)smmu->unprogramContextBank(fSmmuCb, fSmmuCbToken);
		(void)smmu->releaseContextBank(fSmmuCb, fSmmuCbToken);
		smmu->release();
	}
	if (fIommuInit) {
		fIommuDomain.destroy();
		fIommuInit = false;
	}
	fImemMapped = false;
	fSmemFilterMappedIova = 0ULL;
	fSmemFilterMappedSize = 0ULL;
	fSmmuActive = false;
}

void
IOQcomIPA::releaseDmaBuffers(void)
{
	for (uint32_t i = 0u; i < kLanRxSlots; ++i) {
		freeAndUnmapDma(&fLanRxBufs[i]);
	}
	for (uint32_t i = 0u; i < kModemRxSlots; ++i) {
		freeAndUnmapDma(&fModemRxBufs[i]);
	}
	for (uint32_t i = 0u; i < kModemTxPages; ++i) {
		freeAndUnmapDma(&fModemTxPages[i]);
	}
	freeAndUnmapDma(&fCmdScratch);
	freeAndUnmapDma(&fZeroBuf);
	freeAndUnmapDma(&fTableBuf);
	for (uint32_t i = 0u; i < kIOQcomIpaApChanCount; ++i) {
		freeAndUnmapDma(&fChans[i].treRing);
		freeAndUnmapDma(&fChans[i].evRing);
		fChans[i].evAllocated = false;
		fChans[i].chAllocated = false;
		fChans[i].chStarted   = false;
	}
}

void
IOQcomIPA::checkSmmuFaults(uint32_t *gfsrOut, uint32_t *cbFsrOut)
{
	uint32_t gf = 0u, cf = 0u;
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (smmu) {
		IOQcomSmmuFaultStatus gs = {};
		if (smmu->queryGlobalFault(&gs) == kIOReturnSuccess && gs.faultActive) {
			gf = gs.gfsr;
		}
		if (fSmmuActive) {
			IOQcomSmmuCbFaultStatus cs = {};
			if (smmu->queryContextFault(fSmmuCb, &cs) == kIOReturnSuccess && cs.faultActive) {
				cf = cs.fsr;
			}
		}
		smmu->release();
	}
	if (gfsrOut) *gfsrOut = gf;
	if (cbFsrOut) *cbFsrOut = cf;
}

IOReturn
IOQcomIPA::initIpaHardware(void)
{
	uint32_t ver = ipaRead32(kIOQcomIpaRegVersion);
	fIpaVersion = ver;
	if (ver == 0u || ver == 0xffffffffu) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=hw-ver bad-version=%#x\n", ver);
		return kIOReturnIOError;
	}

	uint32_t smemReg = ipaRead32(kIOQcomIpaRegSharedMemSize);
	fSmemHwSize     = (smemReg & 0xffffu) * 8u;
	fSmemRestrBytes = ((smemReg >> 16) & 0xffffu) * 8u;
	if (fSmemHwSize < kIOQcomIpaMemEndOff || fSmemRestrBytes + fSmemHwSize > (uint32_t)fIpaSramSize) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=hw-sram bad smemReg=%#x sz=%#x restr=%#x\n",
		    smemReg, fSmemHwSize, fSmemRestrBytes);
		return kIOReturnIOError;
	}

	/* Exact SM8150 IPA v4.1 HW init (android_kernel_lge_sm8150 ipa_utils.c:4165-4236). */
	ipaWrite32(kIOQcomIpaRegBcr, kIOQcomIpaBcrV41Val);
	ipaWrite32(kIOQcomIpaRegClkonCfg, kIOQcomIpaClkonCfgInitVal);
	uint32_t txCfg = ipaRead32(kIOQcomIpaRegTxCfg);
	ipaWrite32(kIOQcomIpaRegTxCfg, txCfg & ~kIOQcomIpaTxCfgPaMaskBit);
	ipaWrite32(kIOQcomIpaRegQsbMaxWrites, kIOQcomIpaQsbMaxWritesV41);
	ipaWrite32(kIOQcomIpaRegQsbMaxReads, kIOQcomIpaQsbMaxReadsV41);
	ipaWrite32(kIOQcomIpaRegCounterCfg, kIOQcomIpaCounterCfgV41);
	uint32_t compCfg = ipaRead32(kIOQcomIpaRegCompCfg);
	ipaWrite32(kIOQcomIpaRegCompCfg, compCfg | kIOQcomIpaCompCfgInitBits);
	ipaWrite32(kIOQcomIpaRegIdleIndicationCfg, kIOQcomIpaIdleDebounceVal);

	for (uint32_t n = 0u; n < 5u; ++n) {
		ipaWrite32(kIOQcomIpaRegSrcRsrcGrp01Base + 0x20u * n, kIOQcomIpaSrcRsrcGrp01[n]);
		ipaWrite32(kIOQcomIpaRegSrcRsrcGrp23Base + 0x20u * n, kIOQcomIpaSrcRsrcGrp23[n]);
	}
	for (uint32_t n = 0u; n < 2u; ++n) {
		ipaWrite32(kIOQcomIpaRegDstRsrcGrp01Base + 0x20u * n, kIOQcomIpaDstRsrcGrp01[n]);
		ipaWrite32(kIOQcomIpaRegDstRsrcGrp23Base + 0x20u * n, kIOQcomIpaDstRsrcGrp23[n]);
	}
	ipaWrite32(kIOQcomIpaRegHpsFtchArbWeights, 0x01010101u);

	/* Keep EE=0 IRQs masked & cleared until GIC handlers are registered. */
	ipaWrite32(kIOQcomIpaRegIrqEnEe0, 0u);
	ipaWrite32(kIOQcomIpaRegIrqClrEe0, 0xffffffffu);

	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=hw-init result=0 ver=%#x sram=%#x restr=%#x\n",
	    fIpaVersion, fSmemHwSize, fSmemRestrBytes);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::initIpaSram(void)
{
	/* Leave uC shared + info area [0x0000..0x0280) untouched; zero regions & plant 0xDEADBEEF canaries. */
	for (uint32_t i = 0u; i < kIOQcomIpaV41SramRegionCount; ++i) {
		const IOQcomIpaSramRegion &r = kIOQcomIpaV41SramRegions[i];
		for (uint32_t c = 0u; c < (uint32_t)r.canariesBefore; ++c) {
			uint32_t cOff = fSmemRestrBytes + r.offset - (c + 1u) * 4u;
			sramWrite32(cOff, kIOQcomIpaCanaryWord);
		}
		if (r.zeroOnInit) {
			for (uint32_t w = 0u; w + 4u <= r.size; w += 4u) {
				sramWrite32(fSmemRestrBytes + r.offset + w, 0u);
			}
		}
	}
	/* Program LOCAL_PKT_PROC_CNTXT_BASE = smem_restricted_bytes + 0x07D0. */
	ipaWrite32(kIOQcomIpaRegLocalPktProcCntxt, fSmemRestrBytes + kIOQcomIpaMemModemProcCtxOff);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::initGsiHardware(void)
{
	uint32_t st = 0u;
	/* Bounded HW status register wait (<= 20 ms, typically ready immediately after ipa_fws). */
	for (uint32_t i = 0u; i < 200u; ++i) {
		st = gsiRead32(kIOQcomGsiRegStatus);
		if ((st & 1u) != 0u) break;
		IODelay(100u);
	}
	fGsiStatus = st;
	if ((st & 1u) == 0u) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=gsi-init disabled status=%#x\n", st);
		return kIOReturnNotReady;
	}

	uint32_t hw2 = gsiRead32(kIOQcomGsiRegHwParam2);
	fGsiMaxCh = (hw2 >> 3) & 0x1fu;
	fGsiMaxEv = (hw2 >> 8) & 0x1fu;

	/* Mask & clear inter-EE IRQs; enable EE=0 IRQ hierarchy for GIC SPI 432. */
	gsiWrite32(kIOQcomGsiRegInterEe0ChIrqMsk, 0u);
	gsiWrite32(kIOQcomGsiRegInterEe0EvIrqMsk, 0u);
	gsiWrite32(kIOQcomGsiRegInterEe0ChIrqClr, 0xffffffffu);
	gsiWrite32(kIOQcomGsiRegInterEe0EvIrqClr, 0xffffffffu);

	gsiWrite32(kIOQcomGsiRegCntxtSrcChIrqClr, 0xffffffffu);
	gsiWrite32(kIOQcomGsiRegCntxtSrcEvIrqClr, 0xffffffffu);
	gsiWrite32(kIOQcomGsiRegCntxtSrcIeobIrqClr, 0xffffffffu);
	gsiWrite32(kIOQcomGsiRegCntxtGlobIrqClr, 0xffffffffu);
	gsiWrite32(kIOQcomGsiRegCntxtGsiIrqClr, 0xffffffffu);

	gsiWrite32(kIOQcomGsiRegCntxtIntset, 1u); /* IRQ mode */
	gsiWrite32(kIOQcomGsiRegCntxtMsiBaseLsb, 0u);
	gsiWrite32(kIOQcomGsiRegCntxtMsiBaseMsb, 0u);
	gsiWrite32(kIOQcomGsiRegErrorLog, 0u);

	/* Keep GSI IRQ hierarchy masked until registerInterrupts() + enableHwInterrupts(). */
	gsiWrite32(kIOQcomGsiRegCntxtTypeIrqMsk, 0u);
	gsiWrite32(kIOQcomGsiRegCntxtSrcChIrqMsk, 0u);
	gsiWrite32(kIOQcomGsiRegCntxtSrcEvIrqMsk, 0u);
	gsiWrite32(kIOQcomGsiRegCntxtSrcIeobIrqMsk, 0u);
	gsiWrite32(kIOQcomGsiRegCntxtGlobIrqEn, 0u);
	gsiWrite32(kIOQcomGsiRegCntxtGsiIrqEn, 0u);

	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=gsi-init result=0 st=%#x maxCh=%u maxEv=%u\n",
	    fGsiStatus, fGsiMaxCh, fGsiMaxEv);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::waitGsiEvIrq(uint32_t evId, uint32_t timeoutMs)
{
	const uint32_t bit = 1u << evId;
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
	while (true) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		if ((fGsiEvIrqLatched & bit) != 0u) {
			fGsiEvIrqLatched &= ~bit;
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			return kIOReturnSuccess;
		}
		if (mach_absolute_time() >= deadline) {
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			return kIOReturnTimeout;
		}
		assert_wait_deadline((event_t)&fGsiWaitChan, THREAD_UNINT, deadline);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

IOReturn
IOQcomIPA::waitGsiChIrq(uint32_t chId, uint32_t timeoutMs)
{
	const uint32_t bit = 1u << chId;
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
	while (true) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		if ((fGsiChIrqLatched & bit) != 0u) {
			fGsiChIrqLatched &= ~bit;
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			return kIOReturnSuccess;
		}
		if (mach_absolute_time() >= deadline) {
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			return kIOReturnTimeout;
		}
		assert_wait_deadline((event_t)&fGsiWaitChan, THREAD_UNINT, deadline);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

void
IOQcomIPA::programEndpoint(uint32_t idx)
{
	const uint32_t ep = fChans[idx].spec.epId;
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitCtrlBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitCfgBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitNatBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrExtBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrMdMaskBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitModeBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitAggrBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHolBlockEnBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHolBlockTmrBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitDeaggrBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitRsrcGrpBase, ep), fChans[idx].spec.rsrcGrp);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitSeqBase, ep), 0u);
	ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpStatusBase, ep), 0u);

	if (ep == kIOQcomIpaEpApCmdTx) {
		/* DMA mode targeting AP_LAN_RX (ep 10), SEQ = DMA_ONLY (0x0000). */
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitModeBase, ep),
		    3u | (kIOQcomIpaEpApLanRx << 4));
	} else if (ep == kIOQcomIpaEpApLanRx) {
		/* Exception RX: no status packets, aggr disabled for clean exception drain. */
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrExtBase, ep), (2u << 10));
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpStatusBase, ep), 0u);
	} else if (ep == kIOQcomIpaEpApModemTx) {
		/* BASIC mode, SEQ=0x0804 (2_PASS_SKIP_LAST_UC + DMA_PARSER), QMAP v1 4B BE header, no status. */
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitSeqBase, ep), 0x0804u);
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrBase, ep), 4u | (1u << 6));
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrExtBase, ep), 1u);
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitAggrBase, ep), 2u | (6u << 2));
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpStatusBase, ep), 0u);
	} else if (ep == kIOQcomIpaEpApModemRx) {
		/* QMAP v1 4B BE header + GENERIC 8KB/500us aggr (fits 16 KiB RX pages) + SW_EOF_ACTIVE (bit 21 on v4.1!). */
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrBase, ep),
		    4u | (1u << 6) | (1u << 7) | (1u << 19) | (2u << 20));
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrExtBase, ep),
		    1u | (1u << 1) | (1u << 3));
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitHdrMdMaskBase, ep), 0xff000000u);
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpInitAggrBase, ep),
		    1u | (4u << 2) | (8u << 5) | (5u << 10) | (1u << 21));
		ipaWrite32(ioQcomIpaEndpReg(kIOQcomIpaEndpStatusBase, ep), 0u);
	}
}

IOReturn
IOQcomIPA::setupApChannel(uint32_t idx)
{
	IOQcomIpaChanState &cs = fChans[idx];
	cs.spec = kIOQcomIpaApChans[idx];
	const uint32_t chId = cs.spec.chId;
	const uint32_t evId = cs.spec.evId;
	const uint32_t treBytes = (uint32_t)cs.spec.treCount * kIOQcomGsiElemSize;
	const uint32_t evBytes  = (uint32_t)cs.spec.evCount  * kIOQcomGsiElemSize;

	IOReturn rc = allocAndMapDma(4096u, &cs.treRing);
	if (rc != kIOReturnSuccess) return rc;
	rc = allocAndMapDma(4096u, &cs.evRing);
	if (rc != kIOReturnSuccess) return rc;

	/* 1. Allocate event ring via GSI EV_CH_CMD (true GIC SPI 432 completion, 1 s timeout). */
	{
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		fGsiEvIrqLatched &= ~(1u << evId);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	}
	gsiWrite32(kIOQcomGsiRegEvCmd, (kIOQcomGsiEvCmdAlloc << 24) | evId);
	rc = waitGsiEvIrq(evId, kIOQcomGsiCmdTimeoutMs);
	uint32_t evState = ioQcomGsiStateFromCntxt0(gsiRead32(ioQcomGsiEvCntxtReg(evId, 0u)));
	if (rc != kIOReturnSuccess || evState != kIOQcomGsiStateAllocated) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=ev-alloc ch=%s ev=%u rc=%d st=%u\n",
		    cs.spec.name, evId, rc, evState);
		return (rc == kIOReturnSuccess) ? kIOReturnIOError : rc;
	}
	cs.evAllocated = true;

	/* Program EV_CH_k_CNTXT_0..13 & prime initial EV doorbell = base + (evCount - 1) * 16. */
	gsiWrite32(ioQcomGsiEvCntxtReg(evId, 0u),
	    kIOQcomGsiProtGpi | (1u << 16) | (kIOQcomGsiElemSize << 24));
	gsiWrite32(ioQcomGsiEvCntxtReg(evId, 1u), evBytes);
	gsiWrite32(ioQcomGsiEvCntxtReg(evId, 2u), (uint32_t)(cs.evRing.buf.iova & 0xffffffffULL));
	gsiWrite32(ioQcomGsiEvCntxtReg(evId, 3u), (uint32_t)(cs.evRing.buf.iova >> 32));
	gsiWrite32(ioQcomGsiEvCntxtReg(evId, 8u), 0u); /* immediate IRQ on completion */
	for (uint32_t w = 9u; w <= 13u; ++w) {
		gsiWrite32(ioQcomGsiEvCntxtReg(evId, w), 0u);
	}
	ringEvDoorbell(evId, cs.evRing.buf.iova + (uint64_t)(cs.spec.evCount - 1u) * kIOQcomGsiElemSize);

	/* 2. Allocate GSI channel via GSI_CH_CMD. */
	{
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		fGsiChIrqLatched &= ~(1u << chId);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	}
	gsiWrite32(kIOQcomGsiRegChCmd, (kIOQcomGsiChCmdAlloc << 24) | chId);
	rc = waitGsiChIrq(chId, kIOQcomGsiCmdTimeoutMs);
	uint32_t chState = ioQcomGsiStateFromCntxt0(gsiRead32(ioQcomGsiChCntxtReg(chId, 0u)));
	if (rc != kIOReturnSuccess || chState != kIOQcomGsiStateAllocated) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=ch-alloc ch=%s id=%u rc=%d st=%u\n",
		    cs.spec.name, chId, rc, chState);
		return (rc == kIOReturnSuccess) ? kIOReturnIOError : rc;
	}
	cs.chAllocated = true;

	/* Program CH_k_CNTXT_0..3, QOS, SCRATCH=0 (SM8150 v4.1 keeps SCRATCH 0). */
	uint32_t cntxt0 = kIOQcomGsiProtGpi | (cs.spec.towardIpa ? (1u << 3) : 0u) |
	    (evId << 14) | (kIOQcomGsiElemSize << 24);
	gsiWrite32(ioQcomGsiChCntxtReg(chId, 0u), cntxt0);
	gsiWrite32(ioQcomGsiChCntxtReg(chId, 1u), treBytes);
	gsiWrite32(ioQcomGsiChCntxtReg(chId, 2u), (uint32_t)(cs.treRing.buf.iova & 0xffffffffULL));
	gsiWrite32(ioQcomGsiChCntxtReg(chId, 3u), (uint32_t)(cs.treRing.buf.iova >> 32));
	gsiWrite32(ioQcomGsiChQosReg(chId), 1u | (1u << 8)); /* WRR=1, MAX_PREFETCH=1 */
	for (uint32_t s = 0u; s < 4u; ++s) {
		gsiWrite32(ioQcomGsiChScratchReg(chId, s), 0u);
	}

	/* 3. Program matching IPA endpoint registers before starting channel. */
	programEndpoint(idx);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::startApChannel(uint32_t idx)
{
	IOQcomIpaChanState &cs = fChans[idx];
	const uint32_t chId = cs.spec.chId;

	{
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		fGsiChIrqLatched &= ~(1u << chId);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	}
	gsiWrite32(kIOQcomGsiRegChCmd, (kIOQcomGsiChCmdStart << 24) | chId);
	IOReturn rc = waitGsiChIrq(chId, kIOQcomGsiCmdTimeoutMs);
	uint32_t st = ioQcomGsiStateFromCntxt0(gsiRead32(ioQcomGsiChCntxtReg(chId, 0u)));
	if (rc != kIOReturnSuccess || st != kIOQcomGsiStateStarted) {
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=ch-start ch=%s id=%u rc=%d st=%u\n",
		    cs.spec.name, chId, rc, st);
		return (rc == kIOReturnSuccess) ? kIOReturnIOError : rc;
	}
	cs.chStarted = true;
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::postRxDrainBuffers(uint32_t idx)
{
	IOQcomIpaChanState &cs = fChans[idx];
	if (cs.spec.towardIpa || !cs.chStarted) return kIOReturnSuccess;
	const bool isLan = (cs.spec.epId == kIOQcomIpaEpApLanRx);
	IOQcomIpaDmaBuf *pool = isLan ? fLanRxBufs : fModemRxBufs;
	const uint32_t poolCount = isLan ? kLanRxSlots : kModemRxSlots;

	for (uint32_t i = 0u; i < poolCount; ++i) {
		IOReturn rc = allocAndMapDma(kRxDataBufSize, &pool[i]);
		if (rc != kIOReturnSuccess) return rc;
		uint32_t slot = cs.treNext % cs.spec.treCount;
		uint8_t *tre = (uint8_t *)cs.treRing.buf.va + slot * kIOQcomGsiElemSize;
		ioQcomGsiEncodeTre(tre, pool[i].buf.iova, (uint16_t)kRxDataBufSize,
		    kIOQcomGsiTreFlagIeot, kIOQcomGsiReTypeXfer);
		cleanDmaRange(tre, kIOQcomGsiElemSize);
		cs.treNext++;
	}
	uint32_t wpSlot = cs.treNext % cs.spec.treCount;
	ringChDoorbell(cs.spec.chId, cs.treRing.buf.iova + (uint64_t)wpSlot * kIOQcomGsiElemSize);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::allocModemTxPool(void)
{
	for (uint32_t i = 0u; i < kModemTxPages; ++i) {
		IOReturn rc = allocAndMapDma(kRxDataBufSize, &fModemTxPages[i]);
		if (rc != kIOReturnSuccess) return rc;
	}
	return kIOReturnSuccess;
}

void
IOQcomIPA::reclaimModemTxLocked(void)
{
	IOQcomIpaChanState &cs = fChans[2]; /* AP_MODEM_TX (ep 2 / ch 3 / ev 2) */
	if (!cs.chStarted) return;
	uint32_t rpLo = gsiRead32(ioQcomGsiEvCntxtReg(cs.spec.evId, 4u));
	uint64_t evBaseLo = cs.evRing.buf.iova & 0xffffffffULL;
	uint32_t evBytes  = (uint32_t)cs.spec.evCount * kIOQcomGsiElemSize;
	if (rpLo < evBaseLo || (rpLo - evBaseLo) >= evBytes) return;
	uint32_t hwIdx = (uint32_t)((rpLo - evBaseLo) / kIOQcomGsiElemSize);

	uint32_t reclaimed = 0u;
	while ((cs.evNext % cs.spec.evCount) != hwIdx && reclaimed < cs.spec.evCount) {
		cs.evNext++;
		cs.treDone++;
		reclaimed++;
	}
	if (reclaimed > 0u) {
		uint32_t evDbSlot = (cs.evNext + cs.spec.evCount - 1u) % cs.spec.evCount;
		ringEvDoorbell(cs.spec.evId, cs.evRing.buf.iova + (uint64_t)evDbSlot * kIOQcomGsiElemSize);
	}
}

bool
IOQcomIPA::isDataPlaneReady(void) const
{
	return fMode >= 2u && fHwReady && fQmiReady && fDpmOpenOk && fWdaFmtOk &&
	       !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
}

IOReturn
IOQcomIPA::transmitPacket(uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen)
{
	if (!fTxLock || !isDataPlaneReady() || !ipPkt || ipLen == 0u || ipLen > kIOQcomQmapMaxMtu) {
		__atomic_fetch_add(&fTxDataDrops, 1ULL, __ATOMIC_RELAXED);
		return kIOReturnNotReady;
	}

	IOLockLock(fTxLock);
	IOQcomIpaChanState &cs = fChans[2]; /* AP_MODEM_TX (ep 2 / ch 3 / ev 2) */
	if (!cs.chStarted || !fModemTxPages[0].mapped || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(fTxLock);
		__atomic_fetch_add(&fTxDataDrops, 1ULL, __ATOMIC_RELAXED);
		return kIOReturnNotReady;
	}

	reclaimModemTxLocked();
	if ((cs.treNext - cs.treDone) >= (kModemTxSlots - 1u)) {
		IOLockUnlock(fTxLock);
		__atomic_fetch_add(&fTxDataDrops, 1ULL, __ATOMIC_RELAXED);
		return kIOReturnNoSpace;
	}

	const uint32_t bufSlot = cs.treNext % kModemTxSlots;
	const uint32_t pageIdx = bufSlot / (kRxDataBufSize / kModemTxSlotBytes);
	const uint32_t pageOff = (bufSlot % (kRxDataBufSize / kModemTxSlotBytes)) * kModemTxSlotBytes;
	uint8_t *bufVa = (uint8_t *)fModemTxPages[pageIdx].buf.va + pageOff;
	const uint64_t bufIova = fModemTxPages[pageIdx].buf.iova + (uint64_t)pageOff;

	const uint32_t frameLen = ioQcomQmapEncode(muxId, ipPkt, ipLen, bufVa, kModemTxSlotBytes);
	if (frameLen == 0u) {
		IOLockUnlock(fTxLock);
		__atomic_fetch_add(&fTxDataDrops, 1ULL, __ATOMIC_RELAXED);
		return kIOReturnBadArgument;
	}
	cleanDmaRange(bufVa, frameLen);

	const uint32_t treSlot = cs.treNext % cs.spec.treCount;
	uint8_t *tre = (uint8_t *)cs.treRing.buf.va + treSlot * kIOQcomGsiElemSize;
	ioQcomGsiEncodeTre(tre, bufIova, (uint16_t)frameLen,
	    kIOQcomGsiTreFlagIeot | kIOQcomGsiTreFlagBei, kIOQcomGsiReTypeXfer);
	cleanDmaRange(tre, kIOQcomGsiElemSize);

	cs.treNext++;
	const uint32_t wpSlot = cs.treNext % cs.spec.treCount;
	ringChDoorbell(cs.spec.chId, cs.treRing.buf.iova + (uint64_t)wpSlot * kIOQcomGsiElemSize);
	IOLockUnlock(fTxLock);

	__atomic_fetch_add(&fTxDataPkts, 1ULL, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fTxDataBytes, (uint64_t)ipLen, __ATOMIC_RELAXED);
	return kIOReturnSuccess;
}

int
IOQcomIPA::pdpTxTrampoline(void *ctx, uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen)
{
	IOQcomIPA *self = (IOQcomIPA *)ctx;
	if (!self) return ENXIO;
	return (self->transmitPacket(muxId, ipPkt, ipLen) == kIOReturnSuccess) ? 0 : ENOBUFS;
}

void
IOQcomIPA::qmapRxTrampoline(void *ctx, uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen)
{
	(void)ctx;
	(void)sweet_pdp_net_input(muxId, ipPkt, ipLen);
}

IOReturn
IOQcomIPA::submitImmediateCmd(const char *tag, uint16_t opcode,
    const void *payload, uint32_t len)
{
	IOQcomIpaChanState &cs = fChans[0]; /* AP_COMMAND_TX (ep 5 / ch 4 / ev 0) */
	if (!cs.chStarted || !fCmdScratch.mapped || len == 0u || len > 4096u) {
		return kIOReturnNotReady;
	}

	memcpy(fCmdScratch.buf.va, payload, len);
	cleanDmaRange(fCmdScratch.buf.va, len);

	const uint32_t slot = cs.treNext % cs.spec.treCount;
	const uint64_t treIova = cs.treRing.buf.iova + (uint64_t)slot * kIOQcomGsiElemSize;
	uint8_t *tre = (uint8_t *)cs.treRing.buf.va + slot * kIOQcomGsiElemSize;
	ioQcomGsiEncodeTre(tre, fCmdScratch.buf.iova, opcode,
	    kIOQcomGsiTreFlagIeot, kIOQcomGsiReTypeImmdCmd);
	cleanDmaRange(tre, kIOQcomGsiElemSize);

	{
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		fGsiIeobLatched &= ~(1u << cs.spec.evId);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	}

	cs.treNext++;
	const uint32_t wpSlot = cs.treNext % cs.spec.treCount;
	ringChDoorbell(cs.spec.chId, cs.treRing.buf.iova + (uint64_t)wpSlot * kIOQcomGsiElemSize);

	/* Wait via GIC SPI 432 IEOB IRQ with 1 s hard timeout (ZERO polling). */
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(kIOQcomGsiCmdTimeoutMs, kMillisecondScale, &deadline);
	const uint32_t evBit = 1u << cs.spec.evId;
	bool completed = false;
	uint8_t evCode = 0u;

	while (!completed) {
		/* Check hardware event ring WP against software evNext. */
		uint32_t rpLo = gsiRead32(ioQcomGsiEvCntxtReg(cs.spec.evId, 4u));
		uint64_t evBaseLo = cs.evRing.buf.iova & 0xffffffffULL;
		uint32_t evBytes  = (uint32_t)cs.spec.evCount * kIOQcomGsiElemSize;
		uint32_t hwIdx = (rpLo >= evBaseLo && (rpLo - evBaseLo) < evBytes)
		    ? (uint32_t)((rpLo - evBaseLo) / kIOQcomGsiElemSize)
		    : (cs.evNext % cs.spec.evCount);

		while ((cs.evNext % cs.spec.evCount) != hwIdx) {
			uint32_t eSlot = cs.evNext % cs.spec.evCount;
			const uint8_t *evPtr = (const uint8_t *)cs.evRing.buf.va + eSlot * kIOQcomGsiElemSize;
			cleanDmaRange(evPtr, kIOQcomGsiElemSize);
			IOQcomGsiDecodedEvent ev = {};
			ioQcomGsiDecodeEvent(evPtr, &ev);
			cs.evNext++;
			cs.treDone++;
			uint32_t dbSlot = (cs.evNext + cs.spec.evCount - 1u) % cs.spec.evCount;
			ringEvDoorbell(cs.spec.evId, cs.evRing.buf.iova + (uint64_t)dbSlot * kIOQcomGsiElemSize);
			if (ev.xferPtr == treIova) {
				completed = true;
				evCode = ev.code;
			}
		}
		if (completed) break;

		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		if ((fGsiIeobLatched & evBit) != 0u) {
			fGsiIeobLatched &= ~evBit;
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			continue;
		}
		if (mach_absolute_time() >= deadline) {
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			break;
		}
		assert_wait_deadline((event_t)&fGsiWaitChan, THREAD_UNINT, deadline);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
		thread_block(THREAD_CONTINUE_NULL);
	}

	if (!completed) {
		uint32_t errLog = gsiRead32(kIOQcomGsiRegErrorLog);
		SWEET_LOG_ERROR("SWEET IPA: planID=B3 phase=imm-cmd tag=%s op=%u timeout errLog=%#x\n",
		    tag, (unsigned)opcode, errLog);
		fErrCount++;
		return kIOReturnTimeout;
	}
	fImmCmdsOk++;
	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=imm-cmd tag=%s op=%u code=%u ok=%u\n",
	    tag, (unsigned)opcode, (unsigned)evCode, fImmCmdsOk);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::initEmptyTables(void)
{
	IOReturn rc = allocAndMapDma(4096u, &fTableBuf);
	if (rc != kIOReturnSuccess) return rc;
	rc = allocAndMapDma(4096u, &fZeroBuf);
	if (rc != kIOReturnSuccess) return rc;
	rc = allocAndMapDma(4096u, &fCmdScratch);
	if (rc != kIOReturnSuccess) return rc;

	uint32_t tBytes = ioQcomIpaFillEmptyTableBuf((uint8_t *)fTableBuf.buf.va, 4096u, fTableBuf.buf.iova);
	if (tBytes == 0u) return kIOReturnInternalError;
	cleanDmaRange(fTableBuf.buf.va, tBytes);

	const uint64_t fltSrcIova = fTableBuf.buf.iova + 8ULL;
	const uint64_t rtSrcIova  = fTableBuf.buf.iova + 16ULL;
	const uint32_t fltBytes   = kIOQcomIpaFilterEntryCount * 8u; /* 24 B */
	const uint32_t rtBytes    = kIOQcomIpaRouteEntryCount * 8u;  /* 120 B = 0x78 */

	uint8_t cmd24[24];
	ioQcomIpaEncodeTableInitCmd(cmd24, rtSrcIova, rtBytes,
	    kIOQcomIpaMemV4RtHashOff, kIOQcomIpaMemV4RtNhashOff, fSmemRestrBytes);
	rc = submitImmediateCmd("v4-rt", kIOQcomIpaImmCmdIpV4RoutingInit, cmd24, 24u);
	if (rc != kIOReturnSuccess) return rc;

	ioQcomIpaEncodeTableInitCmd(cmd24, rtSrcIova, rtBytes,
	    kIOQcomIpaMemV6RtHashOff, kIOQcomIpaMemV6RtNhashOff, fSmemRestrBytes);
	rc = submitImmediateCmd("v6-rt", kIOQcomIpaImmCmdIpV6RoutingInit, cmd24, 24u);
	if (rc != kIOReturnSuccess) return rc;

	ioQcomIpaEncodeTableInitCmd(cmd24, fltSrcIova, fltBytes,
	    kIOQcomIpaMemV4FltHashOff, kIOQcomIpaMemV4FltNhashOff, fSmemRestrBytes);
	rc = submitImmediateCmd("v4-flt", kIOQcomIpaImmCmdIpV4FilterInit, cmd24, 24u);
	if (rc != kIOReturnSuccess) return rc;

	ioQcomIpaEncodeTableInitCmd(cmd24, fltSrcIova, fltBytes,
	    kIOQcomIpaMemV6FltHashOff, kIOQcomIpaMemV6FltNhashOff, fSmemRestrBytes);
	rc = submitImmediateCmd("v6-flt", kIOQcomIpaImmCmdIpV6FilterInit, cmd24, 24u);
	if (rc != kIOReturnSuccess) return rc;

	uint8_t cmd16[16];
	ioQcomIpaEncodeHdrInitLocalCmd(cmd16, fZeroBuf.buf.iova,
	    kIOQcomIpaMemModemHdrSize, kIOQcomIpaMemModemHdrOff, fSmemRestrBytes);
	rc = submitImmediateCmd("hdr-init", kIOQcomIpaImmCmdHdrInitLocal, cmd16, 16u);
	if (rc != kIOReturnSuccess) return rc;

	/* Flush hashed filter/route caches and set default exception route -> AP_LAN_RX (ep 10). */
	ipaWrite32(kIOQcomIpaRegFiltRoutHashFlush, kIOQcomIpaHashFlushAll);
	uint32_t routeVal = (kIOQcomIpaEpApLanRx << 1) | (kIOQcomIpaEpApLanRx << 17) | (1u << 24);
	ipaWrite32(kIOQcomIpaRegRoute, routeVal);
	return kIOReturnSuccess;
}

IOReturn
IOQcomIPA::setupSmp2pIpa(void)
{
	IOQcomSMP2P *smp2p = IOQcomSMP2P::waitForController(5000000000ULL);
	if (!smp2p) return kIOReturnNotReady;

	IOReturn rc = smp2p->ensureOutboundReady(kIOQcomSmp2pEdgeMpss);
	if (rc == kIOReturnSuccess) {
		rc = smp2p->ensureOutboundEntry(kIOQcomSmp2pEdgeMpss, "ipa");
	}
	if (rc == kIOReturnSuccess) {
		rc = smp2p->updateOutboundBits(kIOQcomSmp2pEdgeMpss, "ipa",
		    kIOQcomIpaSmp2pOutBoth, kIOQcomIpaSmp2pOutBoth, true);
		if (rc == kIOReturnSuccess) {
			fSmp2pOutBits = kIOQcomIpaSmp2pOutBoth;
		}
	}
	if (rc == kIOReturnSuccess && !fSmp2pRegistered) {
		IOReturn cbRc = smp2p->registerInboundCallback(kIOQcomSmp2pEdgeMpss, "ipa",
		    &IOQcomIPA::smp2pCallback, this);
		if (cbRc == kIOReturnSuccess) {
			fSmp2pRegistered = true;
		}
	}
	smp2p->release();
	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=smp2p result=%d out=%#x cb=%u\n",
	    rc, fSmp2pOutBits, fSmp2pRegistered ? 1u : 0u);
	return rc;
}

IOReturn
IOQcomIPA::startQmiServices(void)
{
	IOQcomQRTR *qrtr = IOQcomQRTR::waitForController(5000000000ULL);
	if (!qrtr) return kIOReturnNotReady;

	IOReturn rc = kIOReturnSuccess;
	if (!fIpaServerUp) {
		rc = fIpaServer.start(kIOQcomIpaQmiSvcIpa, kIOQcomIpaQmiA5Inst,
		    &IOQcomIPA::ipaQmiServerReqCallback, this, qrtr);
		if (rc == kIOReturnSuccess) {
			fIpaServerUp = true;
		}
	}
	if (rc == kIOReturnSuccess) {
		if (fWatchIdIpaQ6 == 0u) {
			(void)qrtr->addServiceWatcher(kIOQcomIpaQmiSvcIpa, 0xffffffffu, kIOQcomIpaQmiQ6Inst,
			    &IOQcomIPA::qrtrLookupCallback, this, &fWatchIdIpaQ6);
		}
		if (fWatchIdDpm == 0u) {
			(void)qrtr->addServiceWatcher(kIOQcomIpaQmiSvcDpm, 0u, 0u,
			    &IOQcomIPA::qrtrLookupCallback, this, &fWatchIdDpm);
		}
		if (fWatchIdWda == 0u) {
			(void)qrtr->addServiceWatcher(kIOQcomIpaQmiSvcWda, 0u, 0u,
			    &IOQcomIPA::qrtrLookupCallback, this, &fWatchIdWda);
		}
	}
	qrtr->release();
	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=qmi-srv result=%d port=%u\n",
	    rc, fIpaServerUp ? fIpaServer.localPort() : 0u);
	return rc;
}

void
IOQcomIPA::stopQmiServices(void)
{
	if (fWatchIdIpaQ6 != 0u || fWatchIdDpm != 0u || fWatchIdWda != 0u) {
		IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
		if (qrtr) {
			if (fWatchIdIpaQ6 != 0u) { (void)qrtr->removeServiceWatcher(fWatchIdIpaQ6); fWatchIdIpaQ6 = 0u; }
			if (fWatchIdDpm   != 0u) { (void)qrtr->removeServiceWatcher(fWatchIdDpm);   fWatchIdDpm   = 0u; }
			if (fWatchIdWda   != 0u) { (void)qrtr->removeServiceWatcher(fWatchIdWda);   fWatchIdWda   = 0u; }
			qrtr->release();
		}
	}
	if (fIpaServerUp) {
		fIpaServer.stop();
		fIpaServerUp = false;
	}
}

IOReturn
IOQcomIPA::prepareBeforeModemBoot(IOQcomPIL *pil)
{
	if (fMode == 0u || !fReady || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnSuccess;
	}
	if (!pil) return kIOReturnBadArgument;

	IOLockLock(fLock);
	const bool alreadyReady = fHwReady;
	const bool wasSuspended = fBcmSuspended;
	IOLockUnlock(fLock);
	if (alreadyReady) {
		IOReturn revoteRc = kIOReturnSuccess;
		if (wasSuspended) {
			revoteRc = voteIpaClocksAndBcms(true);
		}
		IOLockLock(fLock);
		if (revoteRc == kIOReturnSuccess) {
			fBcmSuspended = false;
			fModemActive = true;
		}
		IOLockUnlock(fLock);
		return revoteRc;
	}

	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=prepare-begin mode=%u\n", fMode);
	sweet_log_flush_now();

	const char *failStage = "none";
	IOReturn rc = allocSmemFilterTable();
	if (rc != kIOReturnSuccess) failStage = "smem497";
	if (rc == kIOReturnSuccess) { rc = mapMmioRegions(); if (rc != kIOReturnSuccess) failStage = "mmio"; }
	if (rc == kIOReturnSuccess) { rc = voteIpaClocksAndBcms(true); if (rc != kIOReturnSuccess) failStage = "bcm"; }
	if (rc == kIOReturnSuccess) { rc = setupSmmu(); if (rc != kIOReturnSuccess) failStage = "smmu"; }

	/* Authenticate & load SM8150 image/ipa_fws (PAS 15 @ LG G8X 0x99900000/64 KiB). */
	if (rc == kIOReturnSuccess) {
		rc = pil->bootIpaFirmware();
		if (rc != kIOReturnSuccess) failStage = "ipa-fws";
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=ipa-fws pas=15 result=%d\n", rc);
	}
	if (rc == kIOReturnSuccess) {
		/* Bounded HW readiness check after TZ GSI IRAM release (<= 20 ms, zero blocking sleep). */
		for (uint32_t i = 0u; i < 200u; ++i) {
			if (ipaRead32(kIOQcomIpaRegVersion) != 0u) break;
			IODelay(100u);
		}
		rc = initIpaHardware();
		if (rc != kIOReturnSuccess) failStage = "hw-init";
	}
	if (rc == kIOReturnSuccess) { rc = initIpaSram(); if (rc != kIOReturnSuccess) failStage = "sram"; }
	if (rc == kIOReturnSuccess) { rc = initGsiHardware(); if (rc != kIOReturnSuccess) failStage = "gsi-init"; }
	if (rc == kIOReturnSuccess) {
		rc = registerInterrupts();
		if (rc != kIOReturnSuccess) {
			failStage = "irq";
		} else {
			enableHwInterrupts();
		}
	}

	if (rc == kIOReturnSuccess) {
		for (uint32_t i = 0u; i < kIOQcomIpaApChanCount; ++i) {
			rc = setupApChannel(i);
			if (rc != kIOReturnSuccess) { failStage = "ch-setup"; break; }
			rc = startApChannel(i);
			if (rc != kIOReturnSuccess) { failStage = "ch-start"; break; }
		}
	}
	if (rc == kIOReturnSuccess) { rc = initEmptyTables(); if (rc != kIOReturnSuccess) failStage = "imm-tbl"; }
	if (rc == kIOReturnSuccess) {
		rc = allocModemTxPool();
		if (rc != kIOReturnSuccess) failStage = "tx-pool";
	}
	if (rc == kIOReturnSuccess) {
		rc = postRxDrainBuffers(1u); /* AP_LAN_RX (ep 10 / ch 5) */
		if (rc == kIOReturnSuccess) rc = postRxDrainBuffers(3u); /* AP_MODEM_RX (ep 11 / ch 6) */
		if (rc != kIOReturnSuccess) failStage = "rx-pool";
	}
	if (rc == kIOReturnSuccess) { rc = setupSmp2pIpa(); if (rc != kIOReturnSuccess) failStage = "smp2p"; }
	if (rc == kIOReturnSuccess) { rc = startQmiServices(); if (rc != kIOReturnSuccess) failStage = "qmi-srv"; }

	uint32_t gf = 0u, cf = 0u;
	checkSmmuFaults(&gf, &cf);

	IOLockLock(fLock);
	fLastError = rc;
	if (rc == kIOReturnSuccess) {
		fHwReady = true;
		fModemActive = true;
		fBcmSuspended = false;
	} else {
		fErrCount++;
	}
	IOLockUnlock(fLock);

	if (rc == kIOReturnSuccess && fMode >= 2u && !fPdpTxRegistered) {
		sweet_pdp_net_register_tx_cb(&IOQcomIPA::pdpTxTrampoline, this);
		fPdpTxRegistered = true;
	}

	SWEET_LOG_INFO(
	    "SWEET IPA: planID=B3 phase=prepare-done result=%d fail=%s ver=%#x gsi=%#x imm=%u flt=%u/%u\n",
	    rc, failStage, fIpaVersion, fGsiStatus, fImmCmdsOk, gf, cf);
	sweet_log_flush_now();

	if (rc != kIOReturnSuccess) {
		/* Clean rollback so MPSS boot is never left with half-initialized IPA/SMMU! */
		stopQmiServices();
		teardownInterrupts();
		teardownSmmu();
		if (fBcmVotedMask != 0u || fRpmhCn0Voted || fRpmhClientId != 0ULL) {
			(void)voteIpaClocksAndBcms(false);
		}
		unmapMmioRegions();
	}
	return rc;
}

void
IOQcomIPA::notifyModemStopped(bool ssr)
{
	bool releaseBcms = false;
	IOLockLock(fLock);
	fModemActive   = false;
	fQmiIpaQ6Found = false;
	fQmiDpmFound   = false;
	fQmiWdaFound   = false;
	fQmiReady      = false;
	fDpmOpenOk     = false;
	fWdaFmtOk      = false;
	fServerState.driverInitSentOk    = false;
	fServerState.initCompleteIndSent = false;
	fServerState.modemInitComplete   = false;
	fServerState.indWanted           = false;
	if (ssr && fHwReady) {
		fIsSsrReload = true;
	} else if (!ssr && fHwReady && !fBcmSuspended &&
	    (fBcmVotedMask != 0u || fRpmhCn0Voted)) {
		releaseBcms = true;
	}
	IOLockUnlock(fLock);

	if (releaseBcms && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		(void)voteIpaClocksAndBcms(false);
		IOLockLock(fLock);
		fBcmSuspended = true;
		IOLockUnlock(fLock);
		SWEET_LOG_INFO("SWEET IPA: planID=B7 phase=bcm-gate active=0 suspended=1\n");
	}
}

IOReturn
IOQcomIPA::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (powerStateOrdinal >= 2u) return kIOPMNoSuchState;
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOPMAckImplied;
	}

	bool doSuspend = false;
	bool doResume = false;
	IOLockLock(fLock);
	fPmPowerState = (uint32_t)powerStateOrdinal;
	if (powerStateOrdinal == 0u) {
		/* Release IPA 11 BCM + CN0 votes ONLY when MPSS is inactive; while 4G/VoLTE
		 * is live during screen-off sleep, QMP ipa_pc=1 handles autonomous HW collapse
		 * without breaking incoming calls/SMS. */
		if (!fModemActive && fHwReady && !fBcmSuspended &&
		    (fBcmVotedMask != 0u || fRpmhCn0Voted)) {
			doSuspend = true;
		}
	} else if (fHwReady && fBcmSuspended) {
		doResume = true;
	}
	IOLockUnlock(fLock);

	if (doSuspend) {
		(void)voteIpaClocksAndBcms(false);
		IOLockLock(fLock);
		fBcmSuspended = true;
		IOLockUnlock(fLock);
		SWEET_LOG_INFO("SWEET IPA: planID=B7 phase=pm-state state=0 bcm=released\n");
	} else if (doResume) {
		if (voteIpaClocksAndBcms(true) == kIOReturnSuccess) {
			IOLockLock(fLock);
			fBcmSuspended = false;
			IOLockUnlock(fLock);
			SWEET_LOG_INFO("SWEET IPA: planID=B7 phase=pm-state state=1 bcm=restored\n");
		}
	}
	return kIOPMAckImplied;
}

bool
IOQcomIPA::ipaIrqFilter(OSObject *owner, IOFilterInterruptEventSource *sender)
{
	(void)sender;
	IOQcomIPA *self = (IOQcomIPA *)owner;
	if (!self || !self->fIpaRegBase) return false;

	uint32_t stts = self->ipaRead32(kIOQcomIpaRegIrqSttsEe0);
	if (stts != 0u) {
		self->ipaWrite32(kIOQcomIpaRegIrqClrEe0, stts);
	}
	__atomic_fetch_add(&self->fIpaIrqCount, 1u, __ATOMIC_RELAXED);
	return (stts & (kIOQcomIpaIrqUc0 | kIOQcomIpaIrqUc1)) != 0u;
}

void
IOQcomIPA::ipaIrqAction(OSObject *owner, IOInterruptEventSource *sender, int count)
{
	(void)sender; (void)count;
	IOQcomIPA *self = (IOQcomIPA *)owner;
	if (self) self->runUcWork();
}

bool
IOQcomIPA::gsiIrqFilter(OSObject *owner, IOFilterInterruptEventSource *sender)
{
	(void)sender;
	IOQcomIPA *self = (IOQcomIPA *)owner;
	if (!self || !self->fGsiBase) return false;

	uint32_t type = self->gsiRead32(kIOQcomGsiRegCntxtTypeIrq);
	uint32_t chIrq = 0u, evIrq = 0u, ieob = 0u, glob = 0u, gsiErr = 0u;

	if ((type & kIOQcomGsiIrqTypeChCtrl) != 0u) {
		chIrq = self->gsiRead32(kIOQcomGsiRegCntxtSrcChIrq);
		if (chIrq) self->gsiWrite32(kIOQcomGsiRegCntxtSrcChIrqClr, chIrq);
	}
	if ((type & kIOQcomGsiIrqTypeEvCtrl) != 0u) {
		evIrq = self->gsiRead32(kIOQcomGsiRegCntxtSrcEvIrq);
		if (evIrq) self->gsiWrite32(kIOQcomGsiRegCntxtSrcEvIrqClr, evIrq);
	}
	if ((type & kIOQcomGsiIrqTypeIeob) != 0u) {
		ieob = self->gsiRead32(kIOQcomGsiRegCntxtSrcIeobIrq);
		if (ieob) self->gsiWrite32(kIOQcomGsiRegCntxtSrcIeobIrqClr, ieob);
	}
	if ((type & kIOQcomGsiIrqTypeGlobEe) != 0u) {
		glob = self->gsiRead32(kIOQcomGsiRegCntxtGlobIrqStts);
		if (glob) self->gsiWrite32(kIOQcomGsiRegCntxtGlobIrqClr, glob);
	}
	if ((type & kIOQcomGsiIrqTypeGeneral) != 0u) {
		gsiErr = self->gsiRead32(kIOQcomGsiRegCntxtGsiIrqStts);
		if (gsiErr) self->gsiWrite32(kIOQcomGsiRegCntxtGsiIrqClr, gsiErr);
	}
	if ((type & kIOQcomGsiIrqTypeInterEeCh) != 0u) {
		uint32_t v = self->gsiRead32(kIOQcomGsiRegInterEe0ChIrq);
		if (v) self->gsiWrite32(kIOQcomGsiRegInterEe0ChIrqClr, v);
	}
	if ((type & kIOQcomGsiIrqTypeInterEeEv) != 0u) {
		uint32_t v = self->gsiRead32(kIOQcomGsiRegInterEe0EvIrq);
		if (v) self->gsiWrite32(kIOQcomGsiRegInterEe0EvIrqClr, v);
	}

	__atomic_fetch_add(&self->fGsiIrqCount, 1u, __ATOMIC_RELAXED);

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(self->fWaitLock);
	self->fGsiChIrqLatched  |= chIrq;
	self->fGsiEvIrqLatched  |= evIrq;
	self->fGsiIeobLatched   |= ieob;
	self->fGsiGlobErrLatched|= (glob | gsiErr);
	IOSimpleLockUnlockEnableInterrupt(self->fWaitLock, saved);

	if ((chIrq | evIrq | (ieob & 1u)) != 0u) {
		thread_wakeup((event_t)&self->fGsiWaitChan);
	}
	/* RX drain channels use evId 1 (AP_LAN_RX) and evId 3 (AP_MODEM_RX). */
	return (ieob & ((1u << 1) | (1u << 3))) != 0u;
}

void
IOQcomIPA::gsiIrqAction(OSObject *owner, IOInterruptEventSource *sender, int count)
{
	(void)sender; (void)count;
	IOQcomIPA *self = (IOQcomIPA *)owner;
	if (self) self->runRxDrain();
}

void
IOQcomIPA::smp2pCallback(void *ctx, uint32_t edgeIdx, const char *entryName,
    uint32_t oldVal, uint32_t newVal)
{
	(void)edgeIdx; (void)entryName; (void)oldVal;
	IOQcomIPA *self = (IOQcomIPA *)ctx;
	if (!self || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) return;

	self->fSmp2pInBits = newVal;
	if ((newVal & kIOQcomIpaSmp2pInClkQuery) != 0u) {
		IOQcomSMP2P *smp2p = IOQcomSMP2P::copyController();
		if (smp2p) {
			(void)smp2p->updateOutboundBits(kIOQcomSmp2pEdgeMpss, "ipa",
			    kIOQcomIpaSmp2pOutBoth, kIOQcomIpaSmp2pOutBoth, true);
			self->fSmp2pOutBits = kIOQcomIpaSmp2pOutBoth;
			smp2p->release();
		}
	}
	SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=smp2p-in old=%#x new=%#x out=%#x\n",
	    oldVal, newVal, self->fSmp2pOutBits);
}

void
IOQcomIPA::qrtrLookupCallback(void *ctx, bool arrived, uint32_t service,
    uint32_t instance, uint32_t node, uint32_t port)
{
	IOQcomIPA *self = (IOQcomIPA *)ctx;
	if (!self || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) return;

	bool kick = false;
	IOLockLock(self->fLock);
	if (service == kIOQcomIpaQmiSvcIpa && instance == kIOQcomIpaQmiQ6Inst) {
		self->fQmiIpaQ6Found = arrived;
		self->fQmiIpaQ6Node  = arrived ? node : 0u;
		self->fQmiIpaQ6Port  = arrived ? port : 0u;
		if (arrived) kick = true;
	} else if (service == kIOQcomIpaQmiSvcDpm) {
		self->fQmiDpmFound = arrived;
		self->fQmiDpmNode  = arrived ? node : 0u;
		self->fQmiDpmPort  = arrived ? port : 0u;
		if (arrived) kick = true;
	} else if (service == kIOQcomIpaQmiSvcWda) {
		self->fQmiWdaFound = arrived;
		self->fQmiWdaNode  = arrived ? node : 0u;
		self->fQmiWdaPort  = arrived ? port : 0u;
		if (arrived) kick = true;
	}
	IOLockUnlock(self->fLock);

	if (kick && self->fHandshakeCall) {
		thread_call_enter(self->fHandshakeCall);
	}
}

void
IOQcomIPA::ipaQmiServerReqCallback(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	IOQcomIPA *self = (IOQcomIPA *)ctx;
	if (!self || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) return;

	uint8_t *respBuf = (uint8_t *)IOMallocData(kQmiScratchBytes);
	if (!respBuf) return;

	bool sendIndNow = false;
	uint32_t indNode = 0u, indPort = 0u;

	IOLockLock(self->fLock);
	uint32_t respLen = self->fServerState.handleRequest(srcNode, srcPort, msgId,
	    tlvData, tlvLen, respBuf, kQmiScratchBytes, &sendIndNow);
	if (sendIndNow) {
		self->fServerState.initCompleteIndSent = true;
		indNode = self->fServerState.indClientNode;
		indPort = self->fServerState.indClientPort;
	}
	uint32_t rulesEchoed = self->fServerState.filterRulesEchoed;
	IOLockUnlock(self->fLock);

	if (respLen > 0u) {
		(void)self->fIpaServer.sendResponse(srcNode, srcPort, txnId, msgId, respBuf, respLen);
	}
	IOFreeData(respBuf, kQmiScratchBytes);

	if (sendIndNow) {
		uint8_t indBuf[16];
		uint32_t indLen = ioQcomIpaEncodeInitCompleteInd(indBuf, sizeof(indBuf));
		IOReturn irc = self->fIpaServer.sendIndication(indNode, indPort,
		    kIOQcomIpaMsgMasterInitCmpltInd, indBuf, indLen);
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=qmi-ind22 node=%u port=%u rc=%d\n",
		    indNode, indPort, irc);
	}

	if (msgId == kIOQcomIpaMsgIndReg || msgId == kIOQcomIpaMsgModemInitCmplt ||
	    msgId == kIOQcomIpaMsgInstallFilterRule) {
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=qmi-srv-req msg=%#x len=%u rules=%u\n",
		    (unsigned)msgId, tlvLen, rulesEchoed);
	}
}

void
IOQcomIPA::maybeSendInitCompleteInd(void)
{
	bool doSend = false;
	uint32_t node = 0u, port = 0u;
	IOLockLock(fLock);
	if (fServerState.shouldSendInitCompleteInd()) {
		fServerState.initCompleteIndSent = true;
		node = fServerState.indClientNode;
		port = fServerState.indClientPort;
		doSend = true;
	}
	IOLockUnlock(fLock);
	if (doSend) {
		uint8_t indBuf[16];
		uint32_t indLen = ioQcomIpaEncodeInitCompleteInd(indBuf, sizeof(indBuf));
		IOReturn irc = fIpaServer.sendIndication(node, port,
		    kIOQcomIpaMsgMasterInitCmpltInd, indBuf, indLen);
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=qmi-ind22 node=%u port=%u rc=%d\n",
		    node, port, irc);
	}
}

void
IOQcomIPA::handshakeWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomIPA *self = (IOQcomIPA *)p0;
	if (self) self->runQmiHandshake();
}

void
IOQcomIPA::runQmiHandshake(void)
{
	if (!fHwReady || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	bool needInit21 = false, isSsr = false;
	uint32_t q6Node = 0u, q6Port = 0u;
	bool needDpm = false;
	uint32_t dpmNode = 0u, dpmPort = 0u;
	bool needWda = false;
	uint32_t wdaNode = 0u, wdaPort = 0u;

	IOLockLock(fLock);
	if (fQmiIpaQ6Found && !fServerState.driverInitSentOk) {
		needInit21 = true;
		isSsr      = fIsSsrReload;
		q6Node     = fQmiIpaQ6Node;
		q6Port     = fQmiIpaQ6Port;
	}
	if (fServerState.driverInitSentOk && fQmiDpmFound && !fDpmOpenOk) {
		needDpm = true;
		dpmNode = fQmiDpmNode;
		dpmPort = fQmiDpmPort;
	}
	if (fDpmOpenOk && fQmiWdaFound && !fWdaFmtOk) {
		needWda = true;
		wdaNode = fQmiWdaNode;
		wdaPort = fQmiWdaPort;
	}
	IOLockUnlock(fLock);

	IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
	if (!qrtr) return;

	uint8_t *reqBuf  = (uint8_t *)IOMallocData(512u);
	uint8_t *respBuf = (uint8_t *)IOMallocData(512u);
	if (!reqBuf || !respBuf) {
		if (reqBuf)  IOFreeData(reqBuf, 512u);
		if (respBuf) IOFreeData(respBuf, 512u);
		qrtr->release();
		return;
	}

	/* 1. QMI IPA INIT_MODEM_DRIVER (0x31:0x0201, msg 0x0021). */
	if (needInit21) {
		IOQcomQmiClient clnt;
		IOReturn rc = clnt.open(qrtr);
		uint16_t qRes = 0xffffu, qErr = 0xffffu;
		uint32_t respLen = 0u;
		if (rc == kIOReturnSuccess) {
			uint32_t reqLen = ioQcomIpaEncodeInitModemDriverReq(reqBuf, 512u, fSmemRestrBytes, isSsr);
			rc = clnt.sendRequestSync(q6Node, q6Port, kIOQcomIpaMsgInitModemDriver,
			    reqBuf, reqLen, respBuf, 512u, &respLen, 5000u);
			clnt.close();
		}
		bool ok = (rc == kIOReturnSuccess &&
		    ioQcomIpaParseResultTlv(respBuf, respLen, &qRes, &qErr) && qRes == 0u);
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=qmi-init21 ssr=%u rc=%d qres=%u qerr=%u\n",
		    isSsr ? 1u : 0u, rc, (unsigned)qRes, (unsigned)qErr);
		if (ok) {
			IOLockLock(fLock);
			fServerState.driverInitSentOk = true;
			fQmiReady = true;
			fIsSsrReload = false;
			if (fQmiDpmFound && !fDpmOpenOk) {
				needDpm = true; dpmNode = fQmiDpmNode; dpmPort = fQmiDpmPort;
			}
			IOLockUnlock(fLock);
			maybeSendInitCompleteInd();
		} else {
			fErrCount++;
		}
	}

	/* 2. QMI DPM OPEN_PORT (0x2F, msg 0x0020): Embedded {4, 1, cons=2, prod=11}. */
	if (needDpm) {
		IOQcomQmiClient clnt;
		IOReturn rc = clnt.open(qrtr);
		uint16_t qRes = 0xffffu, qErr = 0xffffu;
		uint32_t respLen = 0u;
		if (rc == kIOReturnSuccess) {
			uint32_t reqLen = ioQcomIpaEncodeDpmOpenPortReq(reqBuf, 512u);
			rc = clnt.sendRequestSync(dpmNode, dpmPort, kIOQcomDpmMsgOpenPort,
			    reqBuf, reqLen, respBuf, 512u, &respLen, 3000u);
			clnt.close();
		}
		bool ok = (rc == kIOReturnSuccess &&
		    ioQcomIpaParseResultTlv(respBuf, respLen, &qRes, &qErr) && qRes == 0u);
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=dpm-open rc=%d qres=%u qerr=%u\n",
		    rc, (unsigned)qRes, (unsigned)qErr);
		if (ok) {
			IOLockLock(fLock);
			fDpmOpenOk = true;
			if (fQmiWdaFound && !fWdaFmtOk) {
				needWda = true; wdaNode = fQmiWdaNode; wdaPort = fQmiWdaPort;
			}
			IOLockUnlock(fLock);
		} else {
			fErrCount++;
		}
	}

	/* 3. QMI WDA SET_DATA_FORMAT (0x1A, msg 0x0020): Raw IP + QMAP v1 + {4, 1}. */
	if (needWda) {
		IOQcomQmiClient clnt;
		IOReturn rc = clnt.open(qrtr);
		uint16_t qRes = 0xffffu, qErr = 0xffffu;
		uint32_t respLen = 0u;
		if (rc == kIOReturnSuccess) {
			uint32_t reqLen = ioQcomIpaEncodeWdaSetDataFormatReq(reqBuf, 512u);
			rc = clnt.sendRequestSync(wdaNode, wdaPort, kIOQcomWdaMsgSetDataFormat,
			    reqBuf, reqLen, respBuf, 512u, &respLen, 3000u);
			clnt.close();
		}
		bool ok = (rc == kIOReturnSuccess &&
		    ioQcomIpaParseResultTlv(respBuf, respLen, &qRes, &qErr) && qRes == 0u);
		uint32_t gf = 0u, cf = 0u;
		checkSmmuFaults(&gf, &cf);
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=wda-fmt rc=%d qres=%u qerr=%u flt=%u/%u\n",
		    rc, (unsigned)qRes, (unsigned)qErr, gf, cf);
		if (ok) {
			IOLockLock(fLock);
			fWdaFmtOk = true;
			IOLockUnlock(fLock);
		} else {
			fErrCount++;
		}
	}

	IOFreeData(reqBuf, 512u);
	IOFreeData(respBuf, 512u);
	qrtr->release();
}

void
IOQcomIPA::runUcWork(void)
{
	if (!fIpaSramBase || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	uint32_t respOp = sramRead32(fSmemRestrBytes + kIOQcomIpaUcShmRespOpOff) & 0xffu;
	uint32_t respPm = sramRead32(fSmemRestrBytes + kIOQcomIpaUcShmRespParamsOff);
	uint32_t evtOp  = sramRead32(fSmemRestrBytes + kIOQcomIpaUcShmEventOpOff) & 0xffu;
	if (respOp == kIOQcomIpaUcRespInitCompleted && !fUcReady) {
		fUcReady = true;
		SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=uc-ready respOp=%u params=%#x evt=%u\n",
		    respOp, respPm, evtOp);
		/* Enable IPA power collapse via AOP QMP (ipa.c:9075-9104). */
		IOQcomQMP *qmp = IOQcomQMP::copyController();
		if (qmp) {
			IOReturn qrc = qmp->sendText("{class: bcm, res: ipa_pc, val: 1}");
			qmp->release();
			if (qrc == kIOReturnSuccess) fIpaPcSent = true;
			SWEET_LOG_INFO("SWEET IPA: planID=B3 phase=qmp-ipa-pc result=%d\n", qrc);
		}
	}
}

void
IOQcomIPA::runRxDrain(void)
{
	if (!fHwReady || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	static const uint32_t kRxIdx[2] = { 1u, 3u }; /* AP_LAN_RX & AP_MODEM_RX */
	for (uint32_t k = 0u; k < 2u; ++k) {
		const uint32_t chIdx = kRxIdx[k];
		IOQcomIpaChanState &cs = fChans[chIdx];
		if (!cs.chStarted) continue;
		const bool isModemRx = (chIdx == 3u);
		IOQcomIpaDmaBuf *pool = isModemRx ? fModemRxBufs : fLanRxBufs;
		const uint32_t poolCount = isModemRx ? kModemRxSlots : kLanRxSlots;

		uint32_t rpLo = gsiRead32(ioQcomGsiEvCntxtReg(cs.spec.evId, 4u));
		uint64_t evBaseLo = cs.evRing.buf.iova & 0xffffffffULL;
		uint32_t evBytes  = (uint32_t)cs.spec.evCount * kIOQcomGsiElemSize;
		if (rpLo < evBaseLo || (rpLo - evBaseLo) >= evBytes) continue;
		uint32_t hwIdx = (uint32_t)((rpLo - evBaseLo) / kIOQcomGsiElemSize);

		uint32_t drained = 0u;
		while ((cs.evNext % cs.spec.evCount) != hwIdx && drained < cs.spec.evCount) {
			uint32_t eSlot = cs.evNext % cs.spec.evCount;
			const uint8_t *evPtr = (const uint8_t *)cs.evRing.buf.va + eSlot * kIOQcomGsiElemSize;
			cleanDmaRange(evPtr, kIOQcomGsiElemSize);
			IOQcomGsiDecodedEvent ev = {};
			ioQcomGsiDecodeEvent(evPtr, &ev);
			cs.evNext++;

			if (ev.xferPtr >= cs.treRing.buf.iova) {
				uint64_t delta = ev.xferPtr - cs.treRing.buf.iova;
				uint32_t oldSlot = (uint32_t)(delta / kIOQcomGsiElemSize);
				if (oldSlot < cs.spec.treCount) {
					const uint8_t *oldTre = (const uint8_t *)cs.treRing.buf.va + oldSlot * kIOQcomGsiElemSize;
					uint64_t bufIova = ioQcomIpaGetLe64(oldTre);

					/* Deliver QMAP v1 aggregated RX packets from AP_MODEM_RX into BSD pdp_ip0..3. */
					if (isModemRx && fMode >= 2u && ev.len >= kIOQcomQmapHdrLen && ev.len <= kRxDataBufSize) {
						void *bufVa = NULL;
						for (uint32_t b = 0u; b < poolCount; ++b) {
							if (pool[b].mapped && pool[b].buf.iova == bufIova) {
								bufVa = pool[b].buf.va;
								break;
							}
						}
						if (bufVa) {
							cleanDmaRange(bufVa, ev.len);
							IOQcomQmapDemuxStats st = {};
							(void)ioQcomQmapDemuxBatch((const uint8_t *)bufVa, (uint32_t)ev.len,
							    &IOQcomIPA::qmapRxTrampoline, this, &st);
							if (st.dataPkts > 0u) {
								__atomic_fetch_add(&fRxDataPkts, (uint64_t)st.dataPkts, __ATOMIC_RELAXED);
								__atomic_fetch_add(&fRxDataBytes, (uint64_t)st.bytesDelivered, __ATOMIC_RELAXED);
							}
							if (st.badFrames > 0u) {
								__atomic_fetch_add(&fRxBadFrames, st.badFrames, __ATOMIC_RELAXED);
							}
						}
					}

					/* Recycle the completed buffer back onto the RX ring. */
					uint32_t newSlot = cs.treNext % cs.spec.treCount;
					uint8_t *newTre  = (uint8_t *)cs.treRing.buf.va + newSlot * kIOQcomGsiElemSize;
					ioQcomGsiEncodeTre(newTre, bufIova, (uint16_t)kRxDataBufSize,
					    kIOQcomGsiTreFlagIeot, kIOQcomGsiReTypeXfer);
					cleanDmaRange(newTre, kIOQcomGsiElemSize);
					cs.treNext++;
				}
			}
			drained++;
			__atomic_fetch_add(&fRxDrainPkts, 1u, __ATOMIC_RELAXED);
		}
		if (drained > 0u) {
			uint32_t evDbSlot = (cs.evNext + cs.spec.evCount - 1u) % cs.spec.evCount;
			ringEvDoorbell(cs.spec.evId, cs.evRing.buf.iova + (uint64_t)evDbSlot * kIOQcomGsiElemSize);
			uint32_t chWpSlot = cs.treNext % cs.spec.treCount;
			ringChDoorbell(cs.spec.chId, cs.treRing.buf.iova + (uint64_t)chWpSlot * kIOQcomGsiElemSize);
		}
	}
}

void
IOQcomIPA::copySnapshot(IOQcomIpaSnapshot *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	uint32_t gf = 0u, cf = 0u;
	checkSmmuFaults(&gf, &cf);

	IOLockLock(fLock);
	out->mode               = fMode;
	out->hwReady            = fHwReady;
	out->qmiReady           = fQmiReady;
	out->ucReady            = fUcReady;
	out->dpmOpenOk          = fDpmOpenOk;
	out->wdaFmtOk           = fWdaFmtOk;
	out->ipaPcSent          = fIpaPcSent;
	out->ipaVersion         = fIpaVersion;
	out->smemSize           = fSmemHwSize;
	out->smemRestrBytes     = fSmemRestrBytes;
	out->gsiStatus          = fGsiStatus;
	out->gsiMaxCh           = fGsiMaxCh;
	out->gsiMaxEv           = fGsiMaxEv;
	out->smmuCb             = fSmmuCb;
	out->smmuSmrAp          = fSmmuSmrAp;
	out->smmuSmrUc          = fSmmuSmrUc;
	out->smmuGlobalFaults   = gf;
	out->smmuCbFaults       = cf;
	uint32_t chMask = 0u;
	for (uint32_t i = 0u; i < kIOQcomIpaApChanCount; ++i) {
		if (fChans[i].chStarted) chMask |= (1u << i);
	}
	out->chStartedMask      = chMask;
	out->immCmdsOk          = fImmCmdsOk;
	out->smp2pInBits        = fSmp2pInBits;
	out->smp2pOutBits       = fSmp2pOutBits;
	out->ipaIrqCount        = __atomic_load_n(&fIpaIrqCount, __ATOMIC_RELAXED);
	out->gsiIrqCount        = __atomic_load_n(&fGsiIrqCount, __ATOMIC_RELAXED);
	out->rxDrainPkts        = __atomic_load_n(&fRxDrainPkts, __ATOMIC_RELAXED);
	out->txDataPkts         = __atomic_load_n(&fTxDataPkts, __ATOMIC_RELAXED);
	out->txDataBytes        = __atomic_load_n(&fTxDataBytes, __ATOMIC_RELAXED);
	out->txDataDrops        = __atomic_load_n(&fTxDataDrops, __ATOMIC_RELAXED);
	out->rxDataPkts         = __atomic_load_n(&fRxDataPkts, __ATOMIC_RELAXED);
	out->rxDataBytes        = __atomic_load_n(&fRxDataBytes, __ATOMIC_RELAXED);
	out->rxBadFrames        = __atomic_load_n(&fRxBadFrames, __ATOMIC_RELAXED);
	out->errCount           = fErrCount;
	out->qmiIndReg          = fServerState.indRegCount;
	out->qmiInitDriverOk    = fServerState.driverInitSentOk ? 1u : 0u;
	out->qmiInitCompleteInd = fServerState.initCompleteIndSent ? 1u : 0u;
	out->qmiModemCmplt      = fServerState.modemCmpltReqs;
	out->qmiFilterReqs      = fServerState.filterInstallReqs;
	out->qmiFilterRules     = fServerState.filterRulesEchoed;
	out->bcmVotedMask       = fBcmVotedMask;
	out->lastError          = fLastError;
	IOLockUnlock(fLock);
}

bool
IOQcomIPA::willTerminate(IOService *provider, IOOptionBits options)
{
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	return super::willTerminate(provider, options);
}

void
IOQcomIPA::stop(IOService *provider)
{
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	if (fPdpTxRegistered) {
		sweet_pdp_net_register_tx_cb(NULL, NULL);
		fPdpTxRegistered = false;
	}
	if (fTxLock) {
		/* Wait for any in-flight transmitPacket() to exit before freeing DMA. */
		IOLockLock(fTxLock);
		IOLockUnlock(fTxLock);
	}
	if (fHandshakeCall) thread_call_cancel_wait(fHandshakeCall);
	stopQmiServices();
	teardownInterrupts();
	if (fCmdGate && fCmdGateAdded && fWorkLoop) {
		fWorkLoop->removeEventSource(fCmdGate);
		fCmdGateAdded = false;
	}
	teardownSmmu();
	if (fBcmVotedMask != 0u || fRpmhCn0Voted || fRpmhClientId != 0ULL) {
		(void)voteIpaClocksAndBcms(false);
	}
	unmapMmioRegions();
	if (fPublished) {
		sSlot.unpublish(this);
		fPublished = false;
	}
	if (fPmInitialized) {
		fPmInitialized = false;
		PMstop();
	}
	if (fSmp2pRegistered) {
		IOQcomSMP2P *smp2p = IOQcomSMP2P::copyController();
		if (smp2p) {
			(void)smp2p->unregisterInboundCallback(kIOQcomSmp2pEdgeMpss,
			    &IOQcomIPA::smp2pCallback, this);
			smp2p->release();
		}
		fSmp2pRegistered = false;
	}
	if (fSuperStarted) {
		super::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomIPA::free(void)
{
	if (fHandshakeCall) { thread_call_free(fHandshakeCall); fHandshakeCall = NULL; }
	OSSafeReleaseNULL(fGsiIrqSource);
	OSSafeReleaseNULL(fIpaIrqSource);
	OSSafeReleaseNULL(fCmdGate);
	OSSafeReleaseNULL(fWorkLoop);
	if (fWaitLock)      { IOSimpleLockFree(fWaitLock); fWaitLock = NULL; }
	if (fTxLock)        { IOLockFree(fTxLock); fTxLock = NULL; }
	if (fLock)          { IOLockFree(fLock); fLock = NULL; }
	super::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
