/*
 * Qualcomm SM8150 USB3 DWC3 controller IOService (L2-3a).
 *
 * Strictly 0 MMIO writes at start(). DWC3 core and QSCRATCH windows are NEVER
 * dereferenced unless GCC USB30_PRIM_GDSCR reports PWR_ON and MASTER/CFGNOC
 * CBCRs both report CLK_OFF == 0.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomDWC3.h"
#if defined(KERNEL) || defined(SWEET_TEST_P3)
#include "IOQcomPDC.h"
#endif
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);

enum : unsigned long {
	kIOQcomDwc3PowerStateOff   = 0,
	kIOQcomDwc3PowerStateOn    = 1,
	kIOQcomDwc3PowerStateCount = 2
};

static IOPMPowerState kIOQcomDwc3PowerStates[kIOQcomDwc3PowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

OSDefineMetaClassAndStructors(IOQcomDWC3, IOService);

IOQcomDWC3             *IOQcomDWC3::sController;
IOSimpleLock           *IOQcomDWC3::sGlobalLock;
IOLock                 *IOQcomDWC3::sSinkLock;
sweet_dwc3_current_cb_t IOQcomDWC3::sCurrentCb;
void                   *IOQcomDWC3::sCurrentCtx;
sweet_dwc3_vbus_hook_t  IOQcomDWC3::sVbusHook;
uint32_t                IOQcomDWC3::sUsbState;
uint32_t                IOQcomDWC3::sUsbMaxMa;
bool                    IOQcomDWC3::sUsbConfigured;
uint32_t                IOQcomDWC3::sUsbConfiguredMa = 500u;
uint32_t                IOQcomDWC3::sUsbUnconfMa = 100u;

IOLock *
IOQcomDWC3::sinkLock(void)
{
	IOLock *lock = __atomic_load_n(&sSinkLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *fresh = IOLockAlloc();
		if (!fresh) return NULL;
		IOLock *expected = NULL;
		if (__atomic_compare_exchange_n(&sSinkLock, &expected, fresh,
		    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			lock = fresh;
		} else {
			IOLockFree(fresh);
			lock = expected;
		}
	}
	return lock;
}

void
IOQcomDWC3::publishUsbCurrent(uint32_t state, uint32_t maxMa)
{
	IOLock *lock = sinkLock();
	if (!lock) {
		__atomic_store_n(&sUsbState, state, __ATOMIC_RELEASE);
		__atomic_store_n(&sUsbMaxMa, maxMa, __ATOMIC_RELEASE);
		return;
	}
	IOLockLock(lock);
	sUsbState = state;
	sUsbMaxMa = maxMa;
	if (sCurrentCb) {
		sCurrentCb(sCurrentCtx, state, maxMa);
	}
	IOLockUnlock(lock);
}

IOSimpleLock *
IOQcomDWC3::globalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&sGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&sGlobalLock, &expected, fresh,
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
dwc3MapMMIO(uint64_t pa, uint64_t size)
{
	return ml_io_map_unmappable((vm_offset_t)pa, (vm_size_t)size, VM_WIMG_IO);
}

static void
dwc3UnmapMMIO(vm_offset_t addr, uint64_t size)
{
	if (!addr) return;
	ml_io_unmap(trunc_page(addr), round_page((vm_size_t)size + (addr & PAGE_MASK)));
}

static uint32_t
dwc3Read32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(const volatile uint32_t *)(base + off);
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	return v;
}

static bool
dwc3ReadU32Prop(const IORegistryEntry *entry, const char *key, uint32_t *out)
{
	if (!entry || !key || !out) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
	if (!data || data->getLength() != sizeof(uint32_t)) return false;
	memcpy(out, data->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
dwc3ReadRegEntry(IOService *provider, unsigned idx, uint64_t *paOut, uint64_t *szOut)
{
	if (!provider || !paOut || !szOut) return false;
	if (IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(idx)) {
		*paOut = (uint64_t)mem->getPhysicalAddress();
		*szOut = (uint64_t)mem->getLength();
		return (*paOut != 0ULL && *szOut != 0ULL);
	}
	OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
	if (!reg) return false;
	size_t needed = (size_t)(idx + 1u) * 2u * sizeof(uint64_t);
	if (reg->getLength() < needed) return false;
	const uint64_t *cells = (const uint64_t *)reg->getBytesNoCopy();
	*paOut = cells[idx * 2u];
	*szOut = cells[idx * 2u + 1u];
	return (*paOut != 0ULL && *szOut != 0ULL);
}

IOQcomDWC3 *
IOQcomDWC3::copyController(void)
{
	IOSimpleLock *lock = __atomic_load_n(&sGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomDWC3 *ctrl = sController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
}

bool
IOQcomDWC3::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fDwc3Pa = fDwc3Size = 0ULL;
	fQscratchPa = fQscratchSize = 0ULL;
	fQusb2Pa = fQusb2Size = 0ULL;
	fGccPrimPa = fGccRefPa = 0ULL;
	fGccPrimBase = 0;
	fGccRefBase = 0;
	fDwc3Base = 0;
	fQscratchBase = 0;
	fGadgetRunning = false;
	fPhyAutoSuspend = false;
	fSavedPhyArrival = false;
	fArrivalUsb2PhyCfg = 0u;
	fArrivalUsb3PipeCtl = 0u;
	fLinkState = (uint32_t)kIOQcomDwc3LinkDisconnected;
	fDisconnects = 0u;
	fSuspendEnters = 0u;
	fSuspendExits = 0u;
	fGadgetLastDsts = 0u;
	fWriteCount = 0u;
	fUsbConfigured = false;
	fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentNone;
	fUsbMaxMa = 0u;
	fUsbConfiguredMa = 500u;
	fUsbUnconfMa = 100u;
	fVbusPresent = true;
	fEpcmdPhyDepth = 0u;
	fEpcmdPhySaved = 0u;
	fPdcWakePin = 0u;
	fPdcWakeToken = 0ULL;
	fPdcWakeClaimed = false;
	fPmAttachState = kIOQcomDwc3PmDetached;
	fPmCurrentState = (uint32_t)kIOQcomDwc3PowerStateOn;
	fPmOnCallbacks = 0u;
	fPmRefusedTransitions = 0u;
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
IOQcomDWC3::clocksOnLocked(void) const
{
	if (!fGccPrimBase || !fGccRefBase) return false;
	uint32_t gdscr  = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffGdscr);
	uint32_t master = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffMaster);
	uint32_t cfgnoc = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffCfgnoc);
	return ((gdscr & kIOQcomDwc3GdscrPwrOn) != 0u) &&
	       ((master & kIOQcomDwc3CbcrClkOff) == 0u) &&
	       ((cfgnoc & kIOQcomDwc3CbcrClkOff) == 0u);
}

/* Single-writer L2-3b PHY PM helper: ONLY GUSB2PHYCFG (0xc200) and
 * GUSB3PIPECTL (0xc2c0) are ever writable here, and ONLY while clocks are on. */
void
IOQcomDWC3::writePhyPmLocked(uint32_t off, uint32_t val)
{
	if (!fDwc3Base) return;
	if (off != kIOQcomDwc3OffGusb2phycfg && off != kIOQcomDwc3OffGusb3pipectl) return;
	if (!clocksOnLocked()) return;
#if defined(__aarch64__)
	__asm__ volatile("dmb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
	*(volatile uint32_t *)(fDwc3Base + off) = val;
#if defined(__aarch64__)
	__asm__ volatile("dsb osh" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
	fWriteCount++;
}

bool
IOQcomDWC3::ensureCoreMappedLocked(void)
{
	if (!fDwc3Base && fDwc3Pa && fDwc3Size >= kIOQcomDwc3CoreMinSize) {
		fDwc3Base = dwc3MapMMIO(fDwc3Pa, fDwc3Size);
	}
	if (!fQscratchBase && fQscratchPa && fQscratchSize >= kIOQcomDwc3QscratchMinSize) {
		fQscratchBase = dwc3MapMMIO(fQscratchPa, fQscratchSize);
	}
	return (fDwc3Base != 0 && fQscratchBase != 0);
}

void
IOQcomDWC3::fillSnapshotLocked(IOQcomDwc3Snapshot *out)
{
	memset(out, 0, sizeof(*out));
	out->dwc3Pa         = fDwc3Pa;
	out->qscratchPa     = fQscratchPa;
	out->qusb2Pa        = fQusb2Pa;
	out->gccPrimPa      = fGccPrimPa;
	out->gccRefPa       = fGccRefPa;
	out->gadgetRunning  = fGadgetRunning;
	out->phyAutoSuspend = fPhyAutoSuspend;
	out->linkState      = fLinkState;
	out->disconnects    = fDisconnects;
	out->suspendEnters  = fSuspendEnters;
	out->suspendExits   = fSuspendExits;
	out->gadgetLastDsts  = fGadgetLastDsts;
	out->writeCount      = fWriteCount;
	out->usbConfigured   = fUsbConfigured;
	out->usbCurrentState = fUsbCurrentState;
	out->usbMaxMa        = fUsbMaxMa;
	out->vbusPresent     = fVbusPresent;
	out->ready           = fReady && !fStopping;

	if (!fGccPrimBase || !fGccRefBase) return;

	out->gdscr      = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffGdscr);
	out->cbcrMaster = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffMaster);
	out->cbcrSleep  = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffSleep);
	out->cbcrUtmi   = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffUtmi);
	out->cbcrAux    = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffAux);
	out->cbcrCfgnoc = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffCfgnoc);
	out->cbcrAggre  = dwc3Read32(fGccPrimBase, kIOQcomDwc3GccOffAggre);
	out->cbcrClkref = dwc3Read32(fGccRefBase,  kIOQcomDwc3GccOffClkref);

	out->gdscOn = ((out->gdscr & kIOQcomDwc3GdscrPwrOn) != 0u);
	bool masterOn = ((out->cbcrMaster & kIOQcomDwc3CbcrClkOff) == 0u);
	bool cfgnocOn = ((out->cbcrCfgnoc & kIOQcomDwc3CbcrClkOff) == 0u);
	out->clocksOn = out->gdscOn && masterOn && cfgnocOn;

	if (out->clocksOn && ensureCoreMappedLocked()) {
		out->coreReadable    = true;
		out->gsnpsid         = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGsnpsid);
		out->gctl            = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGctl);
		out->gsts            = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGsts);
		out->ghwparams0      = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGhwparams0);
		out->gusb2phycfg     = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb2phycfg);
		out->gusb3pipectl    = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb3pipectl);
		out->dcfg            = dwc3Read32(fDwc3Base, kIOQcomDwc3OffDcfg);
		out->dctl            = dwc3Read32(fDwc3Base, kIOQcomDwc3OffDctl);
		out->dsts            = dwc3Read32(fDwc3Base, kIOQcomDwc3OffDsts);
		out->qscratchGeneral = dwc3Read32(fQscratchBase, kIOQcomDwc3QscratchGeneral);
		out->qscratchHsPhy   = dwc3Read32(fQscratchBase, kIOQcomDwc3QscratchHsPhy);
		out->qscratchSsPhy   = dwc3Read32(fQscratchBase, kIOQcomDwc3QscratchSsPhy);
	}
}

bool
IOQcomDWC3::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!dwc3ReadU32Prop(provider, "sweet,dwc3-abi", &abi) || abi != kIOQcomDwc3AbiVersion) {
		SWEET_LOG_ERROR("SWEET DWC3: planID=L2-3a phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t dwc3Pa = 0, dwc3Sz = 0;
	uint64_t qsPa = 0, qsSz = 0;
	uint64_t phyPa = 0, phySz = 0;
	uint64_t gcc0Pa = 0, gcc0Sz = 0;
	uint64_t gcc1Pa = 0, gcc1Sz = 0;
	if (!dwc3ReadRegEntry(provider, 0u, &dwc3Pa, &dwc3Sz) || dwc3Sz < kIOQcomDwc3CoreMinSize ||
	    !dwc3ReadRegEntry(provider, 1u, &qsPa, &qsSz) || qsSz < kIOQcomDwc3QscratchMinSize ||
	    !dwc3ReadRegEntry(provider, 2u, &phyPa, &phySz) || phySz < kIOQcomDwc3Qusb2MinSize ||
	    !dwc3ReadRegEntry(provider, 3u, &gcc0Pa, &gcc0Sz) || gcc0Sz < kIOQcomDwc3GccPageSize ||
	    !dwc3ReadRegEntry(provider, 4u, &gcc1Pa, &gcc1Sz) || gcc1Sz < kIOQcomDwc3GccPageSize) {
		SWEET_LOG_ERROR("SWEET DWC3: planID=L2-3a phase=start result=%d detail=invalid-reg\n",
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

	IOSimpleLock *glock = globalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (sController != NULL);
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET DWC3: planID=L2-3a phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fDwc3Pa       = dwc3Pa;
	fDwc3Size     = dwc3Sz;
	fQscratchPa   = qsPa;
	fQscratchSize = qsSz;
	fQusb2Pa      = phyPa;
	fQusb2Size    = phySz;
	fGccPrimPa    = gcc0Pa;
	fGccRefPa     = gcc1Pa;

	fGccPrimBase = dwc3MapMMIO(fGccPrimPa, kIOQcomDwc3GccPageSize);
	fGccRefBase  = dwc3MapMMIO(fGccRefPa, kIOQcomDwc3GccPageSize);
	if (!fGccPrimBase || !fGccRefBase) {
		SWEET_LOG_ERROR("SWEET DWC3: planID=L2-3a phase=start result=%d detail=gcc-map-failed\n",
		    kIOReturnNoMemory);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOLockLock(fLock);
	fReady = true;
	IOQcomDwc3Snapshot snap;
	fillSnapshotLocked(&snap);
	IOLockUnlock(fLock);

	attachPowerPlane(provider);
	IOQcomDwc3PowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	/* Ready-before-publish: expose singleton ONLY after MMIO map, fReady, and power plane. */
	saved = IOSimpleLockLockDisableInterrupt(glock);
	taken = (sController != NULL);
	if (!taken) sController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		IOLockLock(fLock);
		fReady = false;
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET DWC3: planID=L2-3a phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	setProperty("SweetDwc3ABI", (unsigned long long)kIOQcomDwc3AbiVersion, 32);
	registerService();

	/* Strictly 0 MMIO writes at start(). */
	SWEET_LOG_INFO(
	    "SWEET DWC3: planID=L2-3a phase=start result=0 base=%#llx gdsc=%#x clk-on=%u id=%#x gctl=%#x dsts=%#x hs=%#x reg-conn=%u parent=%s writes=0\n",
	    (unsigned long long)fDwc3Pa, snap.gdscr, snap.clocksOn ? 1u : 0u,
	    snap.gsnpsid, snap.gctl, snap.dsts, snap.qscratchHsPhy,
	    pmState.registryConnected ? 1u : 0u, pmState.parentName);

	ensurePdcWakeClaimed();
	return true;
}

void
IOQcomDWC3::ensurePdcWakeClaimed(void)
{
#if defined(KERNEL) || defined(SWEET_TEST_P3)
	if (!fLock) return;
	IOLockLock(fLock);
	bool skip = fPdcWakeClaimed || !fReady || fStopping;
	IOLockUnlock(fLock);
	if (skip) return;

	/* P3: claim SM8150 USB3 LFPS RXTERM wake line (pin 6 / SPI 518) via IOQcomPDC (0 writes).
	 * Called at start() and retried lazily on VBUS/gadget events if IOQcomPDC starts later. */
	IOQcomPDC *pdc = IOQcomPDC::copyController();
	if (!pdc) return;

	uint64_t tok = 0ULL;
	if (pdc->claimPin(kIOQcomPdcPinUsb3Lfps0, "usb-dwc3-lfps0", &tok) == kIOReturnSuccess) {
		bool committed = false;
		IOLockLock(fLock);
		if (!fPdcWakeClaimed && fReady && !fStopping) {
			fPdcWakePin = kIOQcomPdcPinUsb3Lfps0;
			fPdcWakeToken = tok;
			fPdcWakeClaimed = true;
			committed = true;
		}
		IOLockUnlock(fLock);
		if (committed) {
			IOQcomPdcPinState st = {};
			uint32_t spi = 0u;
			(void)IOQcomPDC::lookupSpiForPin(kIOQcomPdcPinUsb3Lfps0, &spi);
			(void)pdc->queryPin(kIOQcomPdcPinUsb3Lfps0, &st);
			SWEET_LOG_INFO(
			    "SWEET DWC3: planID=P3 phase=pdc-wake pin=%u spi=%u cfg=%#x enabled=%u owner=IOQcomPDC writes=0\n",
			    kIOQcomPdcPinUsb3Lfps0, spi, st.config, st.enabled ? 1u : 0u);
		} else {
			(void)pdc->releasePin(kIOQcomPdcPinUsb3Lfps0, tok);
		}
	}
	pdc->release();
#endif
}

IOReturn
IOQcomDWC3::copySnapshot(IOQcomDwc3Snapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	fillSnapshotLocked(out);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomDWC3::configurePhyAutoSuspend(bool enable, const char *reason)
{
	int pmEnabled = 1;
	(void)PE_parse_boot_argn("sweetusbpm", &pmEnabled, sizeof(pmEnabled));
	if (enable && pmEnabled == 0) {
		SWEET_LOG_INFO("SWEET DWC3: planID=L2-3b phase=phy-pm-skip result=0 detail=boot-arg-disabled writes=%u\n",
		    fWriteCount);
		return kIOReturnSuccess;
	}

	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (!clocksOnLocked() || !ensureCoreMappedLocked()) {
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET DWC3: planID=L2-3b phase=phy-pm result=%d detail=clocks-off\n",
		    kIOReturnNotReady);
		return kIOReturnNotReady;
	}

	uint32_t u2Before = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb2phycfg);
	uint32_t u3Before = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb3pipectl);
	if (!fSavedPhyArrival) {
		fArrivalUsb2PhyCfg  = u2Before;
		fArrivalUsb3PipeCtl = u3Before;
		fSavedPhyArrival    = true;
	}

	uint32_t u2Want = enable
	    ? (u2Before | kIOQcomDwc3Gusb2PhySusphy)
	    : (u2Before & ~kIOQcomDwc3Gusb2PhySusphy);
	uint32_t u3Want = enable
	    ? (u3Before | kIOQcomDwc3Gusb3PipeSusphy)
	    : (u3Before & ~kIOQcomDwc3Gusb3PipeSusphy);

	if (u2Want != u2Before) {
		writePhyPmLocked(kIOQcomDwc3OffGusb2phycfg, u2Want);
	}
	if (u3Want != u3Before) {
		writePhyPmLocked(kIOQcomDwc3OffGusb3pipectl, u3Want);
	}

	uint32_t u2After = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb2phycfg);
	uint32_t u3After = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb3pipectl);
	uint32_t dsts    = dwc3Read32(fDwc3Base, kIOQcomDwc3OffDsts);
	bool u2Ok = (((u2After & kIOQcomDwc3Gusb2PhySusphy) != 0u) == enable);
	bool u3Ok = (((u3After & kIOQcomDwc3Gusb3PipeSusphy) != 0u) == enable);
	fPhyAutoSuspend = (enable && u2Ok && u3Ok);
	uint32_t wrs = fWriteCount;
	IOLockUnlock(fLock);

	if (!u2Ok || !u3Ok) {
		SWEET_LOG_ERROR("SWEET DWC3: planID=L2-3b phase=phy-pm result=%d reason=%s u2=%#x u3=%#x writes=%u\n",
		    kIOReturnIOError, reason ? reason : "none", u2After, u3After, wrs);
		return kIOReturnIOError;
	}

	SWEET_LOG_INFO("SWEET DWC3: planID=L2-3b phase=phy-pm enable=%u reason=%s u2=%#x->%#x u3=%#x->%#x dsts=%#x writes=%u\n",
	    enable ? 1u : 0u, reason ? reason : "none",
	    u2Before, u2After, u3Before, u3After, dsts, wrs);
	return kIOReturnSuccess;
}

/*
 * DWC_usb31 Programming Guide §3.2.2 / SM8150 dwc3_send_gadget_ep_cmd():
 * Clear GUSB2PHYCFG.SUSPHY (bit 6) and ENBLSLPM (bit 8) before issuing any
 * DEPCMD in USB 2.0 mode so a suspended UTMI PHY cannot hang CMDACT=1, then
 * restore the saved bits once the outermost DEPCMD finishes.
 */
void
IOQcomDWC3::epcmdPhyBegin(void)
{
	if (!fLock) return;
	IOLockLock(fLock);
	if (!fReady || fStopping || !clocksOnLocked() || !ensureCoreMappedLocked()) {
		IOLockUnlock(fLock);
		return;
	}
	if (fEpcmdPhyDepth == 0u) {
		uint32_t reg  = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb2phycfg);
		uint32_t mask = kIOQcomDwc3Gusb2PhySusphy | kIOQcomDwc3Gusb2PhyEnblslpm;
		uint32_t saved = reg & mask;
		fEpcmdPhySaved = saved;
		if (saved != 0u) {
			writePhyPmLocked(kIOQcomDwc3OffGusb2phycfg, reg & ~mask);
		}
	}
	fEpcmdPhyDepth++;
	IOLockUnlock(fLock);
}

void
IOQcomDWC3::epcmdPhyEnd(void)
{
	if (!fLock) return;
	IOLockLock(fLock);
	if (fEpcmdPhyDepth == 0u) {
		IOLockUnlock(fLock);
		return;
	}
	fEpcmdPhyDepth--;
	if (fEpcmdPhyDepth == 0u && fEpcmdPhySaved != 0u &&
	    fReady && !fStopping && clocksOnLocked() && fDwc3Base) {
		uint32_t reg  = dwc3Read32(fDwc3Base, kIOQcomDwc3OffGusb2phycfg);
		uint32_t want = reg | fEpcmdPhySaved;
		if (want != reg) {
			writePhyPmLocked(kIOQcomDwc3OffGusb2phycfg, want);
		}
		fEpcmdPhySaved = 0u;
	}
	IOLockUnlock(fLock);
}

void
IOQcomDWC3::recordGadgetState(bool running, uint32_t dsts)
{
	if (!fLock) return;
	IOLockLock(fLock);
	if (fReady && !fStopping) {
		fGadgetRunning = running;
		fGadgetLastDsts = dsts;
	}
	uint32_t wrs = fWriteCount;
	IOLockUnlock(fLock);
	SWEET_LOG_INFO("SWEET DWC3: planID=L2-3a phase=gadget running=%u dsts=%#x writes=%u\n",
	    running ? 1u : 0u, dsts, wrs);
	if (running) {
		ensurePdcWakeClaimed();
		(void)configurePhyAutoSuspend(true, "gadget-ready");
	}
}

void
IOQcomDWC3::recordLinkEvent(uint32_t linkState, uint32_t dsts)
{
	if (!fLock) return;
	const char *stateName = "unknown";
	bool needAutoSuspend = false;

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return;
	}
	uint32_t prev = fLinkState;
	fLinkState = linkState;
	fGadgetLastDsts = dsts;
	bool notifyCurrent = false;
	uint32_t curState = fUsbCurrentState;
	uint32_t curMa = fUsbMaxMa;
	if (linkState == kIOQcomDwc3LinkDisconnected) {
		fDisconnects++;
		stateName = "disconnected";
		needAutoSuspend = !fPhyAutoSuspend;
		fUsbConfigured = false;
		fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentNone;
		fUsbMaxMa = 0u;
		curState = fUsbCurrentState;
		curMa = fUsbMaxMa;
		notifyCurrent = true;
	} else if (linkState == kIOQcomDwc3LinkSuspended) {
		fSuspendEnters++;
		stateName = "suspended";
		needAutoSuspend = !fPhyAutoSuspend;
		/* Only enter USB SUSPENDED (100 mA) from an active USB host session
		 * (UNCONFIGURED or CONFIGURED). Spurious suspend events on VBUS rise
		 * for a wall charger (when state is NONE) must stay NONE. */
		if (fUsbCurrentState == (uint32_t)kIOQcomDwc3UsbCurrentUnconfigured ||
		    fUsbCurrentState == (uint32_t)kIOQcomDwc3UsbCurrentConfigured) {
			fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentSuspended;
			fUsbMaxMa = 100u;
			curState = fUsbCurrentState;
			curMa = fUsbMaxMa;
			notifyCurrent = true;
		}
	} else if (linkState == kIOQcomDwc3LinkActive) {
		if (prev == kIOQcomDwc3LinkSuspended) {
			fSuspendExits++;
			if (fUsbCurrentState == (uint32_t)kIOQcomDwc3UsbCurrentSuspended) {
				fUsbCurrentState = fUsbConfigured
				    ? (uint32_t)kIOQcomDwc3UsbCurrentConfigured
				    : (uint32_t)kIOQcomDwc3UsbCurrentUnconfigured;
				fUsbMaxMa = fUsbConfigured ? fUsbConfiguredMa : fUsbUnconfMa;
				curState = fUsbCurrentState;
				curMa = fUsbMaxMa;
				notifyCurrent = true;
			}
		}
		stateName = "active";
	}
	bool susphy = fPhyAutoSuspend;
	uint32_t disc = fDisconnects, susp = fSuspendEnters, wake = fSuspendExits;
	IOLockUnlock(fLock);

	if (needAutoSuspend) {
		(void)configurePhyAutoSuspend(true, stateName);
		IOLockLock(fLock);
		susphy = fPhyAutoSuspend;
		IOLockUnlock(fLock);
	}
	if (notifyCurrent) {
		publishUsbCurrent(curState, curMa);
	}
	SWEET_LOG_INFO("SWEET DWC3: planID=L2-3b phase=link state=%s dsts=%#x susphy=%u disc=%u susp=%u wake=%u\n",
	    stateName, dsts, susphy ? 1u : 0u, disc, susp, wake);
}

void
IOQcomDWC3::recordUsbConfig(bool configured, uint32_t maxMa, uint32_t dsts)
{
	if (!fLock) return;
	uint32_t curState = (uint32_t)kIOQcomDwc3UsbCurrentNone;
	uint32_t curMa = 0u;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return;
	}
	fGadgetLastDsts = dsts;
	fUsbConfigured = configured;
	if (configured) {
		fUsbConfiguredMa = (maxMa >= 100u && maxMa <= 900u) ? maxMa : 500u;
		fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentConfigured;
		fUsbMaxMa = fUsbConfiguredMa;
	} else {
		fUsbUnconfMa = (maxMa == 150u) ? 150u : 100u;
		fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentUnconfigured;
		fUsbMaxMa = fUsbUnconfMa;
	}
	curState = fUsbCurrentState;
	curMa = fUsbMaxMa;
	IOLockUnlock(fLock);

	publishUsbCurrent(curState, curMa);
	SWEET_LOG_INFO("SWEET DWC3: planID=L2-3c phase=usb-current configured=%u state=%u max-ma=%u dsts=%#x\n",
	    configured ? 1u : 0u, curState, curMa, dsts);
}

void
IOQcomDWC3::handleVbusEvent(bool present)
{
	if (!fLock) return;
	bool gadgetRunning = false;
	uint32_t curState = (uint32_t)kIOQcomDwc3UsbCurrentNone;
	uint32_t curMa = 0u;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return;
	}
	fVbusPresent = present;
	gadgetRunning = fGadgetRunning;
	if (!present) {
		fUsbConfigured = false;
		fUsbCurrentState = (uint32_t)kIOQcomDwc3UsbCurrentNone;
		fUsbMaxMa = 0u;
	}
	curState = fUsbCurrentState;
	curMa = fUsbMaxMa;
	IOLockUnlock(fLock);

	if (!present) {
		publishUsbCurrent((uint32_t)kIOQcomDwc3UsbCurrentNone, 0u);
	}
	if (gadgetRunning) {
		sweet_dwc3_vbus_hook_t hook = NULL;
		IOLock *slock = sinkLock();
		if (slock) {
			IOLockLock(slock);
			hook = sVbusHook;
			if (hook) hook(present ? 1 : 0);
			IOLockUnlock(slock);
		}
	}
	SWEET_LOG_INFO("SWEET DWC3: planID=L2-3d phase=vbus present=%u gadget=%u state=%u max-ma=%u\n",
	    present ? 1u : 0u, gadgetRunning ? 1u : 0u, curState, curMa);
	ensurePdcWakeClaimed();
}

void
IOQcomDWC3::getWindows(uint64_t *dwc3Pa, uint64_t *qscratchPa, uint64_t *qusb2Pa) const
{
	if (dwc3Pa)     *dwc3Pa     = fDwc3Pa;
	if (qscratchPa) *qscratchPa = fQscratchPa;
	if (qusb2Pa)    *qusb2Pa    = fQusb2Pa;
}

/* ---- IOKit Power Plane (gIOPowerPlane) ---- */

bool
IOQcomDWC3::probePowerParent(char *nameBuf, unsigned nameSize) const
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
	strlcpy(nameBuf, finalName ? finalName : "unknown", nameSize);
	return true;
}

void
IOQcomDWC3::fillPowerPlaneState(IOQcomDwc3PowerPlaneState *out) const
{
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = kIOQcomDwc3PowerStateCount;
	out->currentState       = fPmCurrentState;
	out->onCallbacks        = fPmOnCallbacks;
	out->refusedTransitions = fPmRefusedTransitions;
	out->lastRefusal        = fPmLastRefusal;
	out->pmInitialized      = fPmInitialized;
	out->joinedTree         = fPmJoined;
	out->registeredDriver   = fPmRegistered;
	out->offSupported       = false;
	strlcpy(out->parentName, "none", sizeof(out->parentName));
	if (fPmAttachState == kIOQcomDwc3PmAttached && fPmInitialized) {
		char pname[32];
		if (probePowerParent(pname, sizeof(pname))) {
			out->registryConnected = true;
			strlcpy(out->parentName, pname, sizeof(out->parentName));
		}
	}
}

bool
IOQcomDWC3::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) return false;

	IOLockLock(fPmLock);
	if (fPmStopping) { IOLockUnlock(fPmLock); return false; }
	if (fPmAttachState == kIOQcomDwc3PmAttached) { IOLockUnlock(fPmLock); return true; }
	if (provider && !fPmProvider) { provider->retain(); fPmProvider = provider; }
	IOService *prov = fPmProvider;
	IOLockUnlock(fPmLock);

	IOService *pmParent = NULL;
	if (prov && prov->inPlane(gIOPowerPlane)) {
		pmParent = prov;
	} else {
		pmParent = getPMRootDomain();
	}
	if (!pmParent) {
		IOLockLock(fPmLock);
		if (!fPmStopping) fPmAttachState = kIOQcomDwc3PmDeferred;
		IOLockUnlock(fPmLock);
		return false;
	}

	PMinit();
	pmParent->joinPMtree(this);
	IOReturn rc = registerPowerDriver(this, kIOQcomDwc3PowerStates, kIOQcomDwc3PowerStateCount);
	if (rc != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmAttachState = kIOQcomDwc3PmFailed;
		fPmLastRefusal = rc;
		IOLockUnlock(fPmLock);
		return false;
	}

	IOLockLock(fPmLock);
	fPmInitialized = true;
	fPmJoined = true;
	fPmRegistered = true;
	fPmAttachState = kIOQcomDwc3PmAttached;
	fPmCurrentState = (uint32_t)kIOQcomDwc3PowerStateOn;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomDWC3::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = !fPmStopping && fPmAttachState == kIOQcomDwc3PmDeferred;
	IOLockUnlock(fPmLock);
	return need ? attachPowerPlane(NULL) : false;
}

void
IOQcomDWC3::detachPowerPlane(void)
{
	bool needStop = false;
	IOService *prov = NULL;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmStopping = true;
		needStop = fPmInitialized || fPmJoined || fPmRegistered;
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomDwc3PmStopped;
		prov = fPmProvider;
		fPmProvider = NULL;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
	if (prov) prov->release();
}

IOReturn
IOQcomDWC3::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || fPmAttachState == kIOQcomDwc3PmStopped) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnNotReady;
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kIOQcomDwc3PowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomDwc3PowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomDwc3PowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomDWC3::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomDwc3PowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomDwc3PowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomDWC3::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)stateNumber; (void)whatDevice;
	return kIOPMAckImplied;
}

IOReturn
IOQcomDWC3::copyPowerPlaneState(IOQcomDwc3PowerPlaneState *out)
{
	if (!out) return kIOReturnBadArgument;
	retryPowerPlaneAttach();
	if (!fPmLock) {
		fillPowerPlaneState(out);
		return kIOReturnNotReady;
	}
	IOLockLock(fPmLock);
	fillPowerPlaneState(out);
	IOLockUnlock(fPmLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomDWC3::requestPowerPlaneTransition(unsigned long targetState, IOQcomDwc3PowerPlaneState *out)
{
	retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return (rc == kIOPMAckImplied) ? kIOReturnSuccess : rc;
}

/* ---- Teardown ---- */

void
IOQcomDWC3::shutdown(void)
{
	detachPowerPlane();

	IOSimpleLock *glock = __atomic_load_n(&sGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (sController == this) sController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}

	if (!fLock) return;
	uint32_t pdcPin = 0u;
	uint64_t pdcTok = 0ULL;
	bool pdcClaimed = false;
	IOLockLock(fLock);
	if (fPdcWakeClaimed) {
		pdcPin = fPdcWakePin;
		pdcTok = fPdcWakeToken;
		pdcClaimed = true;
		fPdcWakeClaimed = false;
		fPdcWakeToken = 0ULL;
	}
	if (fSavedPhyArrival && fPhyAutoSuspend && fDwc3Base && clocksOnLocked()) {
		writePhyPmLocked(kIOQcomDwc3OffGusb2phycfg, fArrivalUsb2PhyCfg);
		writePhyPmLocked(kIOQcomDwc3OffGusb3pipectl, fArrivalUsb3PipeCtl);
		fPhyAutoSuspend = false;
	}
	fStopping = true;
	fReady = false;
	IOLockUnlock(fLock);
#if defined(KERNEL) || defined(SWEET_TEST_P3)
	if (pdcClaimed) {
		if (IOQcomPDC *pdc = IOQcomPDC::copyController()) {
			(void)pdc->releasePin(pdcPin, pdcTok);
			pdc->release();
		}
	}
#else
	(void)pdcPin;
	(void)pdcTok;
	(void)pdcClaimed;
#endif
}

void
IOQcomDWC3::releaseResources(void)
{
	if (fDwc3Base) {
		dwc3UnmapMMIO(fDwc3Base, fDwc3Size);
		fDwc3Base = 0;
	}
	if (fQscratchBase) {
		dwc3UnmapMMIO(fQscratchBase, fQscratchSize);
		fQscratchBase = 0;
	}
	if (fGccPrimBase) {
		dwc3UnmapMMIO(fGccPrimBase, kIOQcomDwc3GccPageSize);
		fGccPrimBase = 0;
	}
	if (fGccRefBase) {
		dwc3UnmapMMIO(fGccRefBase, kIOQcomDwc3GccPageSize);
		fGccRefBase = 0;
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
IOQcomDWC3::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomDWC3::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomDWC3::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

/* ---- C Facades for sweet_usb.c ---- */

extern "C" int
sweet_dwc3_is_active(void)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (!ctrl) return 0;
	ctrl->release();
	return 1;
}

extern "C" void
sweet_dwc3_notify_gadget(int running, uint32_t dsts)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (!ctrl) return;
	ctrl->recordGadgetState(running != 0, dsts);
	ctrl->release();
}

void
IOQcomDWC3::notifyLinkStatic(uint32_t link_state, uint32_t dsts)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (ctrl) {
		ctrl->recordLinkEvent(link_state, dsts);
		ctrl->release();
		return;
	}
	if (link_state == kIOQcomDwc3LinkDisconnected) {
		sUsbConfigured = false;
		publishUsbCurrent((uint32_t)kIOQcomDwc3UsbCurrentNone, 0u);
	} else if (link_state == kIOQcomDwc3LinkSuspended) {
		publishUsbCurrent((uint32_t)kIOQcomDwc3UsbCurrentSuspended, 100u);
	} else if (link_state == kIOQcomDwc3LinkActive &&
	    __atomic_load_n(&sUsbState, __ATOMIC_ACQUIRE) == (uint32_t)kIOQcomDwc3UsbCurrentSuspended) {
		publishUsbCurrent(
		    sUsbConfigured ? (uint32_t)kIOQcomDwc3UsbCurrentConfigured
		                   : (uint32_t)kIOQcomDwc3UsbCurrentUnconfigured,
		    sUsbConfigured ? sUsbConfiguredMa : sUsbUnconfMa);
	}
}

void
IOQcomDWC3::notifyConfigStatic(bool configured, uint32_t max_ma, uint32_t dsts)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (ctrl) {
		ctrl->recordUsbConfig(configured, max_ma, dsts);
		ctrl->release();
		return;
	}
	sUsbConfigured = configured;
	if (configured) {
		sUsbConfiguredMa = (max_ma >= 100u && max_ma <= 900u) ? max_ma : 500u;
		publishUsbCurrent((uint32_t)kIOQcomDwc3UsbCurrentConfigured, sUsbConfiguredMa);
	} else {
		sUsbUnconfMa = (max_ma == 150u) ? 150u : 100u;
		publishUsbCurrent((uint32_t)kIOQcomDwc3UsbCurrentUnconfigured, sUsbUnconfMa);
	}
}

int
IOQcomDWC3::getUsbCurrentStatic(uint32_t *state_out, uint32_t *max_ma_out)
{
	IOLock *lock = sinkLock();
	if (lock) IOLockLock(lock);
	uint32_t st = sUsbState;
	uint32_t ma = sUsbMaxMa;
	if (lock) IOLockUnlock(lock);
	if (state_out)  *state_out  = st;
	if (max_ma_out) *max_ma_out = ma;
	return 0;
}

void
IOQcomDWC3::setCurrentSinkStatic(sweet_dwc3_current_cb_t cb, void *context)
{
	IOLock *lock = sinkLock();
	if (!lock) return;
	IOLockLock(lock);
	sCurrentCb = cb;
	sCurrentCtx = context;
	IOLockUnlock(lock);
}

void
IOQcomDWC3::setVbusHookStatic(sweet_dwc3_vbus_hook_t hook)
{
	IOLock *lock = sinkLock();
	if (!lock) return;
	IOLockLock(lock);
	sVbusHook = hook;
	IOLockUnlock(lock);
}

void
IOQcomDWC3::notifyVbusStatic(bool present)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (ctrl) {
		ctrl->handleVbusEvent(present);
		ctrl->release();
		return;
	}
	if (!present) {
		sUsbConfigured = false;
		publishUsbCurrent((uint32_t)kIOQcomDwc3UsbCurrentNone, 0u);
	}
	IOLock *lock = sinkLock();
	if (lock) {
		IOLockLock(lock);
		if (sVbusHook) sVbusHook(present ? 1 : 0);
		IOLockUnlock(lock);
	}
}

extern "C" void
sweet_dwc3_notify_link(uint32_t link_state, uint32_t dsts)
{
	IOQcomDWC3::notifyLinkStatic(link_state, dsts);
}

extern "C" void
sweet_dwc3_notify_config(int configured, uint32_t max_ma, uint32_t dsts)
{
	IOQcomDWC3::notifyConfigStatic(configured != 0, max_ma, dsts);
}

extern "C" int
sweet_dwc3_get_usb_current(uint32_t *state_out, uint32_t *max_ma_out)
{
	return IOQcomDWC3::getUsbCurrentStatic(state_out, max_ma_out);
}

extern "C" void
sweet_dwc3_set_current_sink(sweet_dwc3_current_cb_t cb, void *context)
{
	IOQcomDWC3::setCurrentSinkStatic(cb, context);
}

extern "C" void
sweet_dwc3_set_vbus_hook(sweet_dwc3_vbus_hook_t hook)
{
	IOQcomDWC3::setVbusHookStatic(hook);
}

extern "C" void
sweet_dwc3_notify_vbus(int present)
{
	IOQcomDWC3::notifyVbusStatic(present != 0);
}

extern "C" int
sweet_dwc3_get_windows(uint64_t *dwc3_pa, uint64_t *qscratch_pa, uint64_t *qusb2_pa)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (!ctrl) return -1;
	ctrl->getWindows(dwc3_pa, qscratch_pa, qusb2_pa);
	ctrl->release();
	return 0;
}

extern "C" void
sweet_dwc3_epcmd_phy_begin(void)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (!ctrl) return;
	ctrl->epcmdPhyBegin();
	ctrl->release();
}

extern "C" void
sweet_dwc3_epcmd_phy_end(void)
{
	IOQcomDWC3 *ctrl = IOQcomDWC3::copyController();
	if (!ctrl) return;
	ctrl->epcmdPhyEnd();
	ctrl->release();
}

#else

#include <stdint.h>

extern "C" int  sweet_dwc3_is_active(void) { return 0; }
extern "C" void sweet_dwc3_notify_gadget(int running, uint32_t dsts) { (void)running; (void)dsts; }
extern "C" void sweet_dwc3_notify_link(uint32_t link_state, uint32_t dsts) { (void)link_state; (void)dsts; }
extern "C" void sweet_dwc3_notify_config(int configured, uint32_t max_ma, uint32_t dsts)
{
	(void)configured; (void)max_ma; (void)dsts;
}
extern "C" int  sweet_dwc3_get_usb_current(uint32_t *state_out, uint32_t *max_ma_out)
{
	if (state_out) *state_out = 0u;
	if (max_ma_out) *max_ma_out = 0u;
	return 0;
}
extern "C" void sweet_dwc3_set_current_sink(void (*cb)(void *, uint32_t, uint32_t), void *context)
{
	(void)cb; (void)context;
}
extern "C" void sweet_dwc3_set_vbus_hook(void (*hook)(int)) { (void)hook; }
extern "C" void sweet_dwc3_notify_vbus(int present) { (void)present; }
extern "C" int  sweet_dwc3_get_windows(uint64_t *a, uint64_t *b, uint64_t *c)
{
	(void)a; (void)b; (void)c;
	return -1;
}
extern "C" void sweet_dwc3_epcmd_phy_begin(void) {}
extern "C" void sweet_dwc3_epcmd_phy_end(void) {}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
