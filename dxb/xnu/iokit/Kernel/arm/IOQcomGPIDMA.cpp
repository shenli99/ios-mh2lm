/*
 * Qualcomm SM8150 QUPv3_2 GPI DMA (GSI) hardware engine (G2).
 *
 * Single MMIO owner of HLOS GPII 1 (0x00c24000, size 0x4000).
 * Coordinates IOQcomQupClock, IOQcomSMMU + IOQcomIommuDomain, and IOQcomGpiRing.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomGPIDMA.h"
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
extern "C" void flush_dcache(vm_offset_t addr, unsigned count, int phys);

enum : unsigned long {
	kIOQcomGpiDmaPowerStateOff   = 0,
	kIOQcomGpiDmaPowerStateOn    = 1,
	kIOQcomGpiDmaPowerStateCount = 2
};

static IOPMPowerState kIOQcomGpiDmaPowerStates[kIOQcomGpiDmaPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

class IOQcomGPIDMADevice : public IOService {
	OSDeclareDefaultStructors(IOQcomGPIDMADevice);
};
OSDefineMetaClassAndStructors(IOQcomGPIDMADevice, IOService);

OSDefineMetaClassAndStructors(IOQcomGPIDMA, IOService);

static IOQcomGPIDMA *gGpiDmaController;
static IOSimpleLock *gGpiDmaGlobalLock;

static IOSimpleLock *
gpiGlobalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gGpiDmaGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gGpiDmaGlobalLock, &expected, fresh,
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
gpiMapMMIO(vm_offset_t pa, vm_size_t size)
{
	return ml_io_map_unmappable(pa, size, VM_WIMG_IO);
}

static void
gpiUnmapMMIO(vm_offset_t addr, vm_size_t size)
{
	ml_io_unmap(trunc_page(addr), round_page(size + (addr & PAGE_MASK)));
}

static uint32_t
gpiRead32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(const volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
gpiWrite32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
gpiFlushRange(const void *va, size_t len)
{
	if (!va || !len) return;
	flush_dcache((vm_offset_t)va, (unsigned)len, 0);
	__asm__ volatile("dsb osh" ::: "memory");
}

bool
IOQcomGPIDMA::isHlosGpiiAllowed(uint32_t gpii)
{
	if (gpii >= 13u) return false;
	return ((kIOQcomGpi2HlosMask & (1u << gpii)) != 0u);
}

bool
IOQcomGPIDMA::isSessionOpen(void)
{
	if (!fLock) return false;
	IOLockLock(fLock);
	bool open = fReady && !fStopping && fOpened;
	IOLockUnlock(fLock);
	return open;
}

IOQcomGPIDMA *
IOQcomGPIDMA::copyController(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gGpiDmaGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomGPIDMA *ctrl = gGpiDmaController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
}

uint32_t
IOQcomGPIDMA::readGpii(uint32_t off) const
{
	if (!fGpiiBase || !fClocksHeld || off >= kIOQcomGpi2GpiiSize) return 0u;
	return gpiRead32(fGpiiBase, off);
}

void
IOQcomGPIDMA::writeGpii(uint32_t off, uint32_t val)
{
	if (!fGpiiBase || !fClocksHeld || off >= kIOQcomGpi2GpiiSize) return;
	gpiWrite32(fGpiiBase, off, val);
	fWriteCount++;
}

bool
IOQcomGPIDMA::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fGpiiBase = 0;
	fClkCtrl = NULL;
	fSmmuCtrl = NULL;
	memset(&fEvBuf, 0, sizeof(fEvBuf));
	memset(&fTxBuf, 0, sizeof(fTxBuf));
	memset(&fRxBuf, 0, sizeof(fRxBuf));
	memset(&fDataBuf, 0, sizeof(fDataBuf));
	fCb = 0;
	fCbToken = 0;
	fSmr = 0;
	fSmrToken = 0;
	fSmrSe = 0;
	fSmrSeToken = 0;
	fSeId = 0;
	fProto = 0;
	fResetCount = 0;
	fWriteCount = 0;
	fPmAttachState = kIOQcomGpiDmaPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomGpiDmaPowerStateOn;
	fPmOnCallbacks = 0;
	fPmRefusedTransitions = 0;
	fPmLastRefusal = kIOReturnSuccess;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fOpened = false;
	fClocksHeld = false;
	fDomainInit = false;
	fCbAlloc = false;
	fCbProg = false;
	fSmrAlloc = false;
	fSmrProg = false;
	fSmrSeAlloc = false;
	fSmrSeProg = false;
	fIrqConfigured = false;
	fEvAlloc = false;
	fChAlloc[0] = fChAlloc[1] = false;
	fChStarted[0] = fChStarted[1] = false;
	fPmInitialized = false;
	fPmJoined = false;
	fPmRegistered = false;
	fPmStopping = false;
	return true;
}

bool
IOQcomGPIDMA::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	if (!isHlosGpiiAllowed(kIOQcomGpi2DefaultGpii)) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
#if defined(KERNEL)
	if (IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0)) {
		uint64_t pa = (uint64_t)mem->getPhysicalAddress();
		uint64_t sz = (uint64_t)mem->getLength();
		if (pa != kIOQcomGpi2Gpii1Pa || sz < kIOQcomGpi2GpiiSize) {
			SWEET_LOG_ERROR("SWEET GPI: planID=G2 phase=start result=%d detail=invalid-adt-reg pa=%#llx sz=%#llx\n",
			    kIOReturnBadArgument, (unsigned long long)pa, (unsigned long long)sz);
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
	}
	if (OSData *gpiiData = OSDynamicCast(OSData, provider->getProperty("qcom,gpii"))) {
		if (gpiiData->getLength() != sizeof(uint32_t) ||
		    *(const uint32_t *)gpiiData->getBytesNoCopy() != kIOQcomGpi2DefaultGpii) {
			SWEET_LOG_ERROR("SWEET GPI: planID=G2 phase=start result=%d detail=invalid-adt-gpii\n",
			    kIOReturnBadArgument);
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
	}
#endif

	fLock = IOLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = gpiGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gGpiDmaController != NULL);
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET GPI: planID=G2 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOLockLock(fLock);
	fReady = true;
	IOLockUnlock(fLock);

	attachPowerPlane(provider);
	IOQcomGpiDmaPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	saved = IOSimpleLockLockDisableInterrupt(glock);
	taken = (gGpiDmaController != NULL);
	if (!taken) {
		gGpiDmaController = this;
	}
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		IOLockLock(fLock);
		fReady = false;
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET GPI: planID=G2 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	registerService();
	/* Strictly 0 MMIO writes & 0 unclocked bus accesses at start(). */
	SWEET_LOG_INFO(
	    "SWEET GPI: planID=G2 phase=start result=0 base=%#x gpii=%u reg-conn=%u parent=%s writes=0\n",
	    (unsigned)kIOQcomGpi2Gpii1Pa, (unsigned)kIOQcomGpi2DefaultGpii,
	    pmState.registryConnected ? 1u : 0u, pmState.parentName);
	return true;
}

void
IOQcomGPIDMA::configureInterruptsLocked(void)
{
	/* Verbatim vendor gpi.c:932-1028 DEFAULT_IRQ_SETTINGS on HLOS GPII 1. */
	writeGpii(kIOQcomGpiOffTypeIrqMsk, kIOQcomGpiIrqDefaultMsk);
	writeGpii(kIOQcomGpiOffSrcIeobMsk, 0x1u);
	writeGpii(kIOQcomGpiOffSrcChIrqMsk, 0x3u);
	writeGpii(kIOQcomGpiOffSrcEvIrqMsk, 0x1u);
	writeGpii(kIOQcomGpiOffGlobIrqEn, 0x1u);
	writeGpii(kIOQcomGpiOffGpiiIrqEn, 0xfu);
	writeGpii(kIOQcomGpiOffMsiBaseLo, 0u);
	writeGpii(kIOQcomGpiOffMsiBaseHi, 0u);
	writeGpii(kIOQcomGpiOffScratch0, 0u);
	writeGpii(kIOQcomGpiOffScratch1, 0u);
	writeGpii(kIOQcomGpiOffIntSet, 0x1u);
	writeGpii(kIOQcomGpiOffErrorLog, 0u);

	/* Clear any pre-existing latched IRQ sources cleanly. */
	uint32_t chIrq = readGpii(kIOQcomGpiOffSrcChIrq);
	if (chIrq) writeGpii(kIOQcomGpiOffSrcChIrqClr, chIrq);
	uint32_t evIrq = readGpii(kIOQcomGpiOffSrcEvIrq);
	if (evIrq) writeGpii(kIOQcomGpiOffSrcEvIrqClr, evIrq);
	uint32_t ieob = readGpii(kIOQcomGpiOffSrcIeobIrq);
	if (ieob) writeGpii(kIOQcomGpiOffSrcIeobClr, ieob);
	uint32_t glob = readGpii(kIOQcomGpiOffGlobIrqStts);
	if (glob) writeGpii(kIOQcomGpiOffGlobIrqClr, glob);
	uint32_t gpiiIrq = readGpii(kIOQcomGpiOffGpiiIrqStts);
	if (gpiiIrq) writeGpii(kIOQcomGpiOffGpiiIrqClr, gpiiIrq);

	fIrqConfigured = true;
}

void
IOQcomGPIDMA::disableInterruptsLocked(void)
{
	/* Verbatim vendor gpi.c:853-920 gpi_disable_interrupts(). */
	writeGpii(kIOQcomGpiOffTypeIrqMsk, 0u);
	writeGpii(kIOQcomGpiOffSrcIeobMsk, 0u);
	writeGpii(kIOQcomGpiOffSrcChIrqMsk, 0u);
	writeGpii(kIOQcomGpiOffSrcEvIrqMsk, 0u);
	writeGpii(kIOQcomGpiOffGlobIrqEn, 0u);
	writeGpii(kIOQcomGpiOffGpiiIrqEn, 0u);
	writeGpii(kIOQcomGpiOffIntSet, 0u);

	uint32_t chIrq = readGpii(kIOQcomGpiOffSrcChIrq);
	if (chIrq) writeGpii(kIOQcomGpiOffSrcChIrqClr, chIrq);
	uint32_t evIrq = readGpii(kIOQcomGpiOffSrcEvIrq);
	if (evIrq) writeGpii(kIOQcomGpiOffSrcEvIrqClr, evIrq);
	uint32_t ieob = readGpii(kIOQcomGpiOffSrcIeobIrq);
	if (ieob) writeGpii(kIOQcomGpiOffSrcIeobClr, ieob);
	uint32_t glob = readGpii(kIOQcomGpiOffGlobIrqStts);
	if (glob) writeGpii(kIOQcomGpiOffGlobIrqClr, glob);

	fIrqConfigured = false;
}

IOReturn
IOQcomGPIDMA::sendEvCmdLocked(uint32_t opcode, uint32_t expectedState, bool checkState, uint32_t *stateOut)
{
	if (stateOut) *stateOut = 0u;
	uint32_t pre = readGpii(kIOQcomGpiOffSrcEvIrq);
	if (pre) writeGpii(kIOQcomGpiOffSrcEvIrqClr, pre);

	writeGpii(kIOQcomGpiOffEvCmd, (opcode << 24) | 0u);

	uint32_t irq = 0u;
	for (uint32_t i = 0; i < kIOQcomGpiCmdPollTries; ++i) {
		irq = readGpii(kIOQcomGpiOffSrcEvIrq);
		if ((irq & 1u) != 0u) break;
		delay(10);
	}
	if ((irq & 1u) == 0u) {
		uint32_t st = (readGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt0Cfg) >> 20) & 0xfu;
		SWEET_LOG_WARN(
		    "SWEET GPI: planID=G2 phase=cmd-diag is-ev=1 ch=0 op=%u irq=%#x type=%#x st=%u err=%#x glob=%#x\n",
		    opcode, irq, readGpii(kIOQcomGpiOffTypeIrq), st,
		    readGpii(kIOQcomGpiOffErrorLog), readGpii(kIOQcomGpiOffGlobIrqStts));
		return kIOReturnTimeout;
	}
	writeGpii(kIOQcomGpiOffSrcEvIrqClr, irq);

	uint32_t st = (readGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt0Cfg) >> 20) & 0xfu;
	if (opcode == kIOQcomGpiHwOpDealloc) {
		/* Vendor gpi.c:1404: EV_CMD_DEALLOC leaves HW CHSTATE unchanged. */
		st = 0u;
	}
	if (stateOut) *stateOut = st;
	if (checkState && st != expectedState) {
		SWEET_LOG_WARN(
		    "SWEET GPI: planID=G2 phase=cmd-diag is-ev=1 ch=0 op=%u irq=%#x type=%#x st=%u err=%#x glob=%#x\n",
		    opcode, irq, readGpii(kIOQcomGpiOffTypeIrq), st,
		    readGpii(kIOQcomGpiOffErrorLog), readGpii(kIOQcomGpiOffGlobIrqStts));
		return kIOReturnIOError;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomGPIDMA::sendChCmdLocked(uint32_t chid, uint32_t opcode, uint32_t expectedState, bool checkState, uint32_t *stateOut)
{
	if (stateOut) *stateOut = 0u;
	if (chid >= kIOQcomGpi2NumChannels) return kIOReturnBadArgument;

	uint32_t bit = 1u << chid;
	uint32_t pre = readGpii(kIOQcomGpiOffSrcChIrq);
	if (pre & bit) writeGpii(kIOQcomGpiOffSrcChIrqClr, pre & bit);

	writeGpii(kIOQcomGpiOffChCmd, (opcode << 24) | chid);

	uint32_t irq = 0u;
	for (uint32_t i = 0; i < kIOQcomGpiCmdPollTries; ++i) {
		irq = readGpii(kIOQcomGpiOffSrcChIrq);
		if ((irq & bit) != 0u) break;
		delay(10);
	}
	uint32_t chOff = kIOQcomGpiOffCh0Cntxt + chid * kIOQcomGpiOffChStride;
	if ((irq & bit) == 0u) {
		uint32_t st = (readGpii(chOff + kIOQcomGpiOffCntxt0Cfg) >> 20) & 0xfu;
		SWEET_LOG_WARN(
		    "SWEET GPI: planID=G2 phase=cmd-diag is-ev=0 ch=%u op=%u irq=%#x type=%#x st=%u err=%#x glob=%#x\n",
		    chid, opcode, irq, readGpii(kIOQcomGpiOffTypeIrq), st,
		    readGpii(kIOQcomGpiOffErrorLog), readGpii(kIOQcomGpiOffGlobIrqStts));
		return kIOReturnTimeout;
	}
	writeGpii(kIOQcomGpiOffSrcChIrqClr, irq & bit);

	uint32_t st = (readGpii(chOff + kIOQcomGpiOffCntxt0Cfg) >> 20) & 0xfu;
	if (opcode == kIOQcomGpiHwOpDealloc) {
		/* Vendor gpi.c:1218: CH_CMD_DE_ALLOC leaves HW CHSTATE unchanged. */
		st = (uint32_t)kIOQcomGpiChNotAllocated;
	}
	if (stateOut) *stateOut = st;
	if (checkState && st != expectedState) {
		SWEET_LOG_WARN(
		    "SWEET GPI: planID=G2 phase=cmd-diag is-ev=0 ch=%u op=%u irq=%#x type=%#x st=%u err=%#x glob=%#x\n",
		    chid, opcode, irq, readGpii(kIOQcomGpiOffTypeIrq), st,
		    readGpii(kIOQcomGpiOffErrorLog), readGpii(kIOQcomGpiOffGlobIrqStts));
		return kIOReturnIOError;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomGPIDMA::openSe17I2c(IOQcomGpiDmaOpenInfo *out)
{
	return openChannel(kIOQcomGpi2DefaultGpii, kIOQcomGpi2Se17Seid,
	    kIOQcomGpi2ProtoI2c, out);
}

IOReturn
IOQcomGPIDMA::openChannel(uint32_t gpii, uint32_t seId, uint32_t proto,
    IOQcomGpiDmaOpenInfo *out)
{
	if (out) memset(out, 0, sizeof(*out));
	if (!isHlosGpiiAllowed(gpii)) return kIOReturnNotPermitted;
	if (gpii != kIOQcomGpi2DefaultGpii || seId != kIOQcomGpi2Se17Seid ||
	    proto == 0u || proto > 15u) {
		return kIOReturnUnsupported;
	}
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fOpened) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}

	IOQcomGpiDmaOpenInfo info;
	memset(&info, 0, sizeof(info));
	info.gpii = gpii;

	IOReturn rc = kIOReturnSuccess;
	do {
		/* 1) Acquire QUPv3_2 clocks (M_AHB + S_AHB + SE17 S0) BEFORE any GPII MMIO! */
		fClkCtrl = IOQcomQupClock::copyController();
		if (!fClkCtrl) { rc = kIOReturnNotReady; break; }
		rc = fClkCtrl->acquireClocks(kIOQcomQup2ClkAllMask, "gpi-dma2");
		if (rc != kIOReturnSuccess) break;
		fClocksHeld = true;

		/* 2) Acquire IOQcomSMMU, build 4K Stage-1 domain, allocate & map EV/TX/RX rings. */
		fSmmuCtrl = IOQcomSMMU::copyController();
		if (!fSmmuCtrl) { rc = kIOReturnNotReady; break; }

		rc = fSmmuCtrl->allocateContextBank("gpi-dma2", &fCb, &fCbToken);
		if (rc != kIOReturnSuccess) break;
		fCbAlloc = true;
		info.cb = fCb;

		rc = fDomain.init(kIOQcomIommuDomainStage1, (uint16_t)(fCb + 1u),
		    IOQcomSMMU::kernelPageOps());
		if (rc != kIOReturnSuccess) break;
		fDomainInit = true;

		rc = IOQcomSMMU::allocDmaBuffer((size_t)kIOQcomIommuPageSize, &fEvBuf);
		if (rc != kIOReturnSuccess) break;
		rc = IOQcomSMMU::allocDmaBuffer((size_t)kIOQcomIommuPageSize, &fTxBuf);
		if (rc != kIOReturnSuccess) break;
		rc = IOQcomSMMU::allocDmaBuffer((size_t)kIOQcomIommuPageSize, &fRxBuf);
		if (rc != kIOReturnSuccess) break;
		rc = IOQcomSMMU::allocDmaBuffer((size_t)kIOQcomIommuPageSize, &fDataBuf);
		if (rc != kIOReturnSuccess) break;

		uint32_t rw = kIOQcomIommuProtRead | kIOQcomIommuProtWrite;
		rc = fSmmuCtrl->mapDmaBuffer(&fDomain, fCb, 0, kIOQcomGpi2EvRingIova, rw, &fEvBuf);
		if (rc != kIOReturnSuccess) break;
		rc = fSmmuCtrl->mapDmaBuffer(&fDomain, fCb, 0, kIOQcomGpi2TxRingIova, rw, &fTxBuf);
		if (rc != kIOReturnSuccess) break;
		rc = fSmmuCtrl->mapDmaBuffer(&fDomain, fCb, 0, kIOQcomGpi2RxRingIova, rw, &fRxBuf);
		if (rc != kIOReturnSuccess) break;
		rc = fSmmuCtrl->mapDmaBuffer(&fDomain, fCb, 0, kIOQcomGpi2DataIova, rw, &fDataBuf);
		if (rc != kIOReturnSuccess) break;

		IOQcomIommuContextRegs regs;
		rc = fDomain.buildContextRegs(&regs);
		if (rc != kIOReturnSuccess) break;
		rc = fSmmuCtrl->programContextBank(fCb, fCbToken, regs);
		if (rc != kIOReturnSuccess) break;
		fCbProg = true;

		rc = fSmmuCtrl->allocateSmr(kIOQcomSmmuSidQup2Gpi, 0u, fCb, fCbToken,
		    "gpi-dma2", &fSmr, &fSmrToken);
		if (rc != kIOReturnSuccess) break;
		fSmrAlloc = true;
		info.smr = fSmr;

		rc = fSmmuCtrl->programSmr(fSmr, fSmrToken);
		if (rc != kIOReturnSuccess) break;
		fSmrProg = true;

		/* Bind QUPv3_2 SE data-path SID (0x07a3) onto the same Stage-1 CB so
		 * both gpi_dma2 ring accesses (0x07b6) and QUPv3_2 payload DMA (0x07a3)
		 * translate cleanly without hitting apps_smmu USFCFG=1 Global Fault. */
		rc = fSmmuCtrl->allocateSmr(kIOQcomSmmuSidQup2Se, 0u, fCb, fCbToken,
		    "qup2-se", &fSmrSe, &fSmrSeToken);
		if (rc != kIOReturnSuccess) break;
		fSmrSeAlloc = true;
		info.smrSe = fSmrSe;

		rc = fSmmuCtrl->programSmr(fSmrSe, fSmrSeToken);
		if (rc != kIOReturnSuccess) break;
		fSmrSeProg = true;

		/* 3) Initialize pure-SW G1 ring & FSM instances over the coherent DMA pages. */
		rc = fEvRing.init((IOQcomGpiTre *)fEvBuf.va, fEvBuf.iova, kIOQcomGpi2EvRingElems);
		if (rc != kIOReturnSuccess) break;
		gpiFlushRange(fEvBuf.va, (size_t)(fEvRing.capacity() * kIOQcomGpiElemBytes));
		rc = fTxRing.init((IOQcomGpiTre *)fTxBuf.va, fTxBuf.iova, kIOQcomGpi2TxRingElems);
		if (rc != kIOReturnSuccess) break;
		rc = fRxRing.init((IOQcomGpiTre *)fRxBuf.va, fRxBuf.iova, kIOQcomGpi2RxRingElems);
		if (rc != kIOReturnSuccess) break;
		fChFsm[0] = IOQcomGpiChannelFsm();
		fChFsm[1] = IOQcomGpiChannelFsm();

		/* 4) Map HLOS GPII window now that clocks & SMMU are live. */
		vm_offset_t gpiiPa = (vm_offset_t)(kIOQcomGpi2TopPa + kIOQcomGpi2GpiiBaseOff +
		    gpii * kIOQcomGpi2GpiiStride);
		fGpiiBase = gpiMapMMIO(gpiiPa, kIOQcomGpi2GpiiSize);
		if (!fGpiiBase) { rc = kIOReturnNoMemory; break; }

		/* 5) Configure GPII 1 interrupts & clear stale state. */
		configureInterruptsLocked();

		/* 6) Allocate Event Ring 0, program context, and ring initial EV doorbell. */
		rc = sendEvCmdLocked(kIOQcomGpiHwOpAllocate, 1u, true, &info.evState);
		if (rc != kIOReturnSuccess) break;
		fEvAlloc = true;

		uint32_t evCfg0 = (kIOQcomGpiElemBytes << 24) | (1u << 16) | 2u; /* 0x10010002 */
		uint32_t evByteLen = fEvRing.capacity() * kIOQcomGpiElemBytes;
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt0Cfg, evCfg0);
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt1Len, evByteLen);
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt2BaseLo, (uint32_t)fEvBuf.iova);
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt3BaseHi, (uint32_t)(fEvBuf.iova >> 32));
		writeGpii(kIOQcomGpiOffEvDbBase + 4u, (uint32_t)(fEvBuf.iova >> 32));
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt8IntMod, 0u);
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt10MsiLo, 0u);
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt11MsiHi, 0u);
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt12RpUpLo, 0u);
		writeGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt13RpUpHi, 0u);
		/* Arm Event Ring doorbell to last element (vendor gpi.c:2007, 2016). */
		writeGpii(kIOQcomGpiOffEvDbBase, (uint32_t)fEvRing.doorbellIova());

		/* 7) Allocate & configure CH0 (TX OUT) and CH1 (RX IN) for SE17 I2C. */
		fSeId = seId;
		fProto = proto;
		for (uint32_t ch = 0; ch < kIOQcomGpi2NumChannels; ++ch) {
			uint32_t chSt = 0u;
			rc = sendChCmdLocked(ch, kIOQcomGpiHwOpAllocate,
			    (uint32_t)kIOQcomGpiChAllocated, true, &chSt);
			if (rc != kIOReturnSuccess) break;
			fChAlloc[ch] = true;
			rc = fChFsm[ch].applyCommand(kIOQcomGpiCmdAllocate);
			if (rc != kIOReturnSuccess) break;

			programChannelContextLocked(ch);
		}
		if (rc != kIOReturnSuccess) break;

		/* 8) Start CH0 & CH1 and verify CHSTATE == STARTED (2). */
		for (uint32_t ch = 0; ch < kIOQcomGpi2NumChannels; ++ch) {
			uint32_t chSt = 0u;
			rc = sendChCmdLocked(ch, kIOQcomGpiHwOpStart,
			    (uint32_t)kIOQcomGpiChStarted, true, &chSt);
			if (rc != kIOReturnSuccess) break;
			fChStarted[ch] = true;
			rc = fChFsm[ch].applyCommand(kIOQcomGpiCmdStart);
			if (rc != kIOReturnSuccess) break;
			if (ch == 0u) info.ch0State = chSt;
			else info.ch1State = chSt;
		}
		if (rc != kIOReturnSuccess) break;

		info.errorLog = readGpii(kIOQcomGpiOffErrorLog);
		info.globIrq  = readGpii(kIOQcomGpiOffGlobIrqStts);

		IOQcomSmmuFaultStatus gfs;
		IOQcomSmmuCbFaultStatus cbfs;
		if (fSmmuCtrl->queryGlobalFault(&gfs) == kIOReturnSuccess) {
			info.smmuGfsr = gfs.gfsr;
		}
		if (fSmmuCtrl->queryContextFault(fCb, &cbfs) == kIOReturnSuccess) {
			info.smmuCbFsr = cbfs.fsr;
		}
		if (info.globIrq != 0u || info.smmuGfsr != 0u ||
		    (info.smmuCbFsr & kIOQcomSmmuFsrFaultMask) != 0u) {
			rc = kIOReturnIOError;
			break;
		}

		fOpened = true;
		info.opened = true;
	} while (false);

	if (rc != kIOReturnSuccess) {
		(void)closeLocked(NULL);
	}
	if (out) *out = info;
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGPIDMA::closeLocked(bool *clocksRestoredOut)
{
	IOReturn firstErr = kIOReturnSuccess;
	if (clocksRestoredOut) *clocksRestoredOut = false;

	if (fGpiiBase && fClocksHeld) {
		/* Reverse channel teardown: STOP -> RESET -> DE_ALLOC (CH1 then CH0). */
		for (int ch = (int)kIOQcomGpi2NumChannels - 1; ch >= 0; --ch) {
			uint32_t u = (uint32_t)ch;
			if (fChStarted[u]) {
				IOReturn r = sendChCmdLocked(u, kIOQcomGpiHwOpStop,
				    (uint32_t)kIOQcomGpiChStopped, true, NULL);
				if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
				(void)fChFsm[u].applyCommand(kIOQcomGpiCmdStop);
				(void)fChFsm[u].completeStop();
				fChStarted[u] = false;

				r = sendChCmdLocked(u, kIOQcomGpiHwOpReset,
				    (uint32_t)kIOQcomGpiChAllocated, true, NULL);
				if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
				(void)fChFsm[u].applyCommand(kIOQcomGpiCmdReset);
			}
			if (fChAlloc[u]) {
				IOReturn r = sendChCmdLocked(u, kIOQcomGpiHwOpDealloc,
				    (uint32_t)kIOQcomGpiChNotAllocated, false, NULL);
				if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
				(void)fChFsm[u].applyCommand(kIOQcomGpiCmdDealloc);
				fChAlloc[u] = false;
			}
		}
		if (fEvAlloc) {
			IOReturn r = sendEvCmdLocked(kIOQcomGpiHwOpDealloc, 0u, false, NULL);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fEvAlloc = false;
		}
		if (fIrqConfigured) {
			disableInterruptsLocked();
		}
		gpiUnmapMMIO(fGpiiBase, kIOQcomGpi2GpiiSize);
		fGpiiBase = 0;
	}

	/* Unbind SMMU SMRs (0x07a3 then 0x07b6) -> CB -> unmap/free rings -> destroy page tables. */
	if (fSmmuCtrl) {
		if (fSmrSeProg) {
			IOReturn r = fSmmuCtrl->unprogramSmr(fSmrSe, fSmrSeToken);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fSmrSeProg = false;
		}
		if (fSmrSeAlloc) {
			IOReturn r = fSmmuCtrl->releaseSmr(fSmrSe, fSmrSeToken);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fSmrSeAlloc = false;
		}
		if (fSmrProg) {
			IOReturn r = fSmmuCtrl->unprogramSmr(fSmr, fSmrToken);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fSmrProg = false;
		}
		if (fSmrAlloc) {
			IOReturn r = fSmmuCtrl->releaseSmr(fSmr, fSmrToken);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fSmrAlloc = false;
		}
		if (fCbProg) {
			IOReturn r = fSmmuCtrl->unprogramContextBank(fCb, fCbToken);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fCbProg = false;
		}
		if (fCbAlloc) {
			IOReturn r = fSmmuCtrl->releaseContextBank(fCb, fCbToken);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fCbAlloc = false;
		}
		if (fDataBuf.mapped && fDomainInit) (void)fSmmuCtrl->unmapDmaBuffer(&fDomain, fCb, 0, &fDataBuf);
		if (fRxBuf.mapped && fDomainInit) (void)fSmmuCtrl->unmapDmaBuffer(&fDomain, fCb, 0, &fRxBuf);
		if (fTxBuf.mapped && fDomainInit) (void)fSmmuCtrl->unmapDmaBuffer(&fDomain, fCb, 0, &fTxBuf);
		if (fEvBuf.mapped && fDomainInit) (void)fSmmuCtrl->unmapDmaBuffer(&fDomain, fCb, 0, &fEvBuf);
		fSmmuCtrl->release();
		fSmmuCtrl = NULL;
	}

	IOQcomSMMU::freeDmaBuffer(&fDataBuf);
	IOQcomSMMU::freeDmaBuffer(&fRxBuf);
	IOQcomSMMU::freeDmaBuffer(&fTxBuf);
	IOQcomSMMU::freeDmaBuffer(&fEvBuf);
	if (fDomainInit) {
		fDomain.destroy();
		fDomainInit = false;
	}
	fCb = 0; fCbToken = 0; fSmr = 0; fSmrToken = 0; fSmrSe = 0; fSmrSeToken = 0;
	fOpened = false;

	/* Release QUPv3_2 clocks LAST (after all GPII MMIO is unmapped). */
	if (fClkCtrl) {
		if (fClocksHeld) {
			IOQcomQup2ClkSnapshot snap;
			memset(&snap, 0, sizeof(snap));
			IOReturn r = fClkCtrl->releaseClocks(kIOQcomQup2ClkAllMask, "gpi-dma2", &snap);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			if (clocksRestoredOut) *clocksRestoredOut = (r == kIOReturnSuccess && snap.vote2 == 0u);
			fClocksHeld = false;
		}
		fClkCtrl->release();
		fClkCtrl = NULL;
	}

	return firstErr;
}

IOReturn
IOQcomGPIDMA::closeSe17I2c(bool *clocksRestoredOut)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	IOReturn rc = closeLocked(clocksRestoredOut);
	IOLockUnlock(fLock);
	return rc;
}

uint64_t
IOQcomGPIDMA::dataBufferIova(void) const
{
	return (fOpened && fDataBuf.mapped) ? fDataBuf.iova : 0ULL;
}

IOReturn
IOQcomGPIDMA::writeDataBuffer(const void *src, uint32_t len)
{
	if (!src || len == 0u || len > kIOQcomGpi2MaxDataBytes) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fOpened || !fDataBuf.va || !fDataBuf.mapped) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	memcpy(fDataBuf.va, src, (size_t)len);
	gpiFlushRange(fDataBuf.va, (size_t)len);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGPIDMA::prepareRxDataBuffer(uint32_t len)
{
	if (len == 0u || len > kIOQcomGpi2MaxDataBytes) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fOpened || !fDataBuf.va || !fDataBuf.mapped) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	memset(fDataBuf.va, 0, (size_t)len);
	gpiFlushRange(fDataBuf.va, (size_t)len);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGPIDMA::readDataBuffer(void *dst, uint32_t len)
{
	if (!dst || len == 0u || len > kIOQcomGpi2MaxDataBytes) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fOpened || !fDataBuf.va || !fDataBuf.mapped) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	gpiFlushRange(fDataBuf.va, (size_t)len);
	memcpy(dst, fDataBuf.va, (size_t)len);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGPIDMA::submitTxTres(const IOQcomGpiTre *tres, uint32_t count)
{
	if (!tres || !count) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fOpened || !fGpiiBase || !fClocksHeld) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	uint64_t newWp = 0;
	IOReturn rc = fTxRing.enqueueBatch(tres, count, &newWp);
	if (rc == kIOReturnSuccess) {
		gpiFlushRange(fTxBuf.va, (size_t)(fTxRing.capacity() * kIOQcomGpiElemBytes));
		writeGpii(kIOQcomGpiOffChDbBase + 0u, (uint32_t)newWp);
	}
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGPIDMA::submitRxTres(const IOQcomGpiTre *tres, uint32_t count)
{
	if (!tres || !count) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fOpened || !fGpiiBase || !fClocksHeld) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	uint64_t newWp = 0;
	IOReturn rc = fRxRing.enqueueBatch(tres, count, &newWp);
	if (rc == kIOReturnSuccess) {
		gpiFlushRange(fRxBuf.va, (size_t)(fRxRing.capacity() * kIOQcomGpiElemBytes));
		writeGpii(kIOQcomGpiOffChDbBase + 8u, (uint32_t)newWp);
	}
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGPIDMA::pollEvent(IOQcomGpiDecodedEvent *out, uint32_t timeoutUs)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fOpened || !fGpiiBase || !fClocksHeld) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	uint32_t elapsedUs = 0u;
	uint64_t evBase = fEvBuf.iova;
	uint64_t evLen = (uint64_t)fEvRing.capacity() * kIOQcomGpiElemBytes;

	for (;;) {
		uint32_t hwRpLo = readGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt4RpLo);
		uint64_t hwRp = (evBase & ~0xffffffffULL) | (uint64_t)hwRpLo;
		if (hwRp >= evBase && hwRp < evBase + evLen && hwRp != fEvRing.rpIova()) {
			gpiFlushRange(fEvBuf.va, (size_t)evLen);
			IOQcomGpiDecodedEvent dec;
			uint32_t cnt = 0;
			IOReturn crc = fEvRing.consumeUntil(hwRp, &dec, 1u, &cnt);
			gpiFlushRange(fEvBuf.va, (size_t)evLen);
			writeGpii(kIOQcomGpiOffEvDbBase, (uint32_t)fEvRing.doorbellIova());
			uint32_t ieob = readGpii(kIOQcomGpiOffSrcIeobIrq);
			if (ieob) writeGpii(kIOQcomGpiOffSrcIeobClr, ieob);
			if (crc == kIOReturnSuccess && cnt > 0u && dec.valid) {
				if (dec.type == kIOQcomGpiEvXferComplete && dec.chid < kIOQcomGpi2NumChannels) {
					IOQcomGpiTreRing &ring = (dec.chid == 0u) ? fTxRing : fRxRing;
					uint64_t rBase = ring.baseIova();
					uint64_t rBytes = (uint64_t)ring.capacity() * kIOQcomGpiElemBytes;
					if (dec.trePtr >= rBase && dec.trePtr < rBase + rBytes &&
					    ((dec.trePtr - rBase) % kIOQcomGpiElemBytes) == 0ULL) {
						/* Vendor gpi.c:1615-1621: trePtr is last processed TRE; RP = ptr + 1 slot. */
						uint64_t nextIova = rBase +
						    (((dec.trePtr - rBase) + kIOQcomGpiElemBytes) % rBytes);
						(void)ring.advanceReadPointer(nextIova);
					}
				}
				*out = dec;
				IOLockUnlock(fLock);
				return kIOReturnSuccess;
			}
		}
		if (elapsedUs >= timeoutUs) break;
		if (elapsedUs < 2000u) {
			delay(10);
			elapsedUs += 10u;
		} else {
			IOSleep(1);
			elapsedUs += 1000u;
		}
	}
	IOLockUnlock(fLock);
	return kIOReturnTimeout;
}

void
IOQcomGPIDMA::programChannelContextLocked(uint32_t ch)
{
	IOQcomGpiTreRing &ring = (ch == 0u) ? fTxRing : fRxRing;
	uint32_t chByteLen = ring.capacity() * kIOQcomGpiElemBytes;
	uint32_t dir = (ch == 0u) ? 1u : 0u; /* GPII_CHAN_DIR: CH0=OUT(1), CH1=IN(0) */
	uint32_t pair = (ch == 0u) ? 1u : 0u;
	uint32_t chOff = kIOQcomGpiOffCh0Cntxt + ch * kIOQcomGpiOffChStride;
	uint32_t chCfg0 = (kIOQcomGpiElemBytes << 24) | (0u << 14) | (dir << 3) | 2u;
	uint32_t scratch0 = (pair << 16) | ((fProto & 0xfu) << 4) | (fSeId & 0xfu);

	writeGpii(chOff + kIOQcomGpiOffCntxt0Cfg, chCfg0);
	writeGpii(chOff + kIOQcomGpiOffCntxt1Len, chByteLen);
	writeGpii(chOff + kIOQcomGpiOffCntxt2BaseLo, (uint32_t)ring.baseIova());
	writeGpii(chOff + kIOQcomGpiOffCntxt3BaseHi, (uint32_t)(ring.baseIova() >> 32));
	writeGpii(kIOQcomGpiOffChDbBase + ch * 8u + 4u, (uint32_t)(ring.baseIova() >> 32));
	writeGpii(chOff + kIOQcomGpiOffChScratch0, scratch0);
	writeGpii(chOff + kIOQcomGpiOffChScratch1, 0u);
	writeGpii(chOff + kIOQcomGpiOffChScratch2, 0u);
	writeGpii(chOff + kIOQcomGpiOffChScratch3, 0u);
	writeGpii(chOff + kIOQcomGpiOffChQos, 1u);
}

void
IOQcomGPIDMA::drainStaleEventsLocked(void)
{
	uint64_t evBase = fEvBuf.iova;
	uint64_t evLen = (uint64_t)fEvRing.capacity() * kIOQcomGpiElemBytes;
	uint32_t hwRpLo = readGpii(kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt4RpLo);
	uint64_t hwRp = (evBase & ~0xffffffffULL) | (uint64_t)hwRpLo;
	if (hwRp >= evBase && hwRp < evBase + evLen && hwRp != fEvRing.rpIova()) {
		gpiFlushRange(fEvBuf.va, (size_t)evLen);
		IOQcomGpiDecodedEvent discard;
		uint32_t cnt = 0;
		for (uint32_t guard = 0; guard < fEvRing.capacity() && fEvRing.rpIova() != hwRp; ++guard) {
			if (fEvRing.consumeUntil(hwRp, &discard, 1u, &cnt) != kIOReturnSuccess || cnt == 0u) {
				break;
			}
		}
		gpiFlushRange(fEvBuf.va, (size_t)evLen);
		writeGpii(kIOQcomGpiOffEvDbBase, (uint32_t)fEvRing.doorbellIova());
	}
	uint32_t ieob = readGpii(kIOQcomGpiOffSrcIeobIrq);
	if (ieob) writeGpii(kIOQcomGpiOffSrcIeobClr, ieob);
	uint32_t glob = readGpii(kIOQcomGpiOffGlobIrqStts);
	if (glob) writeGpii(kIOQcomGpiOffGlobIrqClr, glob);
}

IOReturn
IOQcomGPIDMA::resetChannels(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fOpened || !fGpiiBase || !fClocksHeld) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	/* Verbatim vendor gpi.c:2166-2222 gpi_terminate_all() lockstep recovery:
	 * 1) STOP both channels -> 2) RESET both + reprogram CH_CNTXT + drain stale EVs
	 * -> 3) START both channels. */
	IOReturn rc = kIOReturnSuccess;
	for (uint32_t ch = 0; ch < kIOQcomGpi2NumChannels; ++ch) {
		if (fChStarted[ch]) {
			IOReturn r = sendChCmdLocked(ch, kIOQcomGpiHwOpStop,
			    (uint32_t)kIOQcomGpiChStopped, true, NULL);
			if (rc == kIOReturnSuccess && r != kIOReturnSuccess) rc = r;
			(void)fChFsm[ch].applyCommand(kIOQcomGpiCmdStop);
			(void)fChFsm[ch].completeStop();
			fChStarted[ch] = false;
		}
	}
	fTxRing.reset();
	fRxRing.reset();
	gpiFlushRange(fTxBuf.va, (size_t)(fTxRing.capacity() * kIOQcomGpiElemBytes));
	gpiFlushRange(fRxBuf.va, (size_t)(fRxRing.capacity() * kIOQcomGpiElemBytes));

	for (uint32_t ch = 0; ch < kIOQcomGpi2NumChannels; ++ch) {
		if (fChAlloc[ch]) {
			IOReturn r = sendChCmdLocked(ch, kIOQcomGpiHwOpReset,
			    (uint32_t)kIOQcomGpiChAllocated, true, NULL);
			if (rc == kIOReturnSuccess && r != kIOReturnSuccess) rc = r;
			(void)fChFsm[ch].applyCommand(kIOQcomGpiCmdReset);
			programChannelContextLocked(ch);
		}
	}
	drainStaleEventsLocked();

	for (uint32_t ch = 0; ch < kIOQcomGpi2NumChannels; ++ch) {
		if (fChAlloc[ch]) {
			IOReturn r = sendChCmdLocked(ch, kIOQcomGpiHwOpStart,
			    (uint32_t)kIOQcomGpiChStarted, true, NULL);
			if (rc == kIOReturnSuccess && r != kIOReturnSuccess) rc = r;
			if (r == kIOReturnSuccess) {
				fChStarted[ch] = true;
				(void)fChFsm[ch].applyCommand(kIOQcomGpiCmdStart);
			}
		}
	}
	fResetCount++;
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGPIDMA::runG2LifecycleVerification(IOQcomGpiDmaG2Report *out)
{
	IOQcomGpiDmaG2Report rep;
	memset(&rep, 0, sizeof(rep));

	IOReturn openRc = openSe17I2c(&rep.openInfo);
	if (openRc == kIOReturnSuccess) {
		SWEET_LOG_INFO(
		    "SWEET GPI: planID=G2 phase=open result=0 gpii=%u cb=%u smr=%u ev=%u ch0=%u ch1=%u err=%#x glob=%#x gfsr=%#x\n",
		    rep.openInfo.gpii, rep.openInfo.cb, rep.openInfo.smr,
		    rep.openInfo.evState, rep.openInfo.ch0State, rep.openInfo.ch1State,
		    rep.openInfo.errorLog, rep.openInfo.globIrq, rep.openInfo.smmuGfsr);
	}

	IOReturn closeRc = closeSe17I2c(&rep.clocksRestored);
	rep.deallocated = (closeRc == kIOReturnSuccess);

	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (smmu) {
		IOQcomSmmuFaultStatus gfs;
		if (smmu->queryGlobalFault(&gfs) == kIOReturnSuccess) {
			rep.gfsrAfter = gfs.gfsr;
		}
		smmu->release();
	}

	IOLockLock(fLock);
	rep.writes = fWriteCount;
	IOLockUnlock(fLock);

	IOReturn finalRc = (openRc != kIOReturnSuccess) ? openRc : closeRc;
	if (finalRc == kIOReturnSuccess && (!rep.clocksRestored || rep.gfsrAfter != 0u)) {
		finalRc = kIOReturnIOError;
	}
	rep.passed = (finalRc == kIOReturnSuccess);

	SWEET_LOG_INFO(
	    "SWEET GPI: planID=G2 phase=close result=%d dealloc=%u clk-rest=%u gfsr=%#x writes=%u\n",
	    finalRc, rep.deallocated ? 1u : 0u, rep.clocksRestored ? 1u : 0u,
	    rep.gfsrAfter, rep.writes);

	if (out) *out = rep;
	return finalRc;
}

/* ---- IOKit Power Plane (gIOPowerPlane) ---- */

bool
IOQcomGPIDMA::probePowerParent(char *nameBuf, unsigned nameSize) const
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
IOQcomGPIDMA::fillPowerPlaneState(IOQcomGpiDmaPowerPlaneState *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = (uint32_t)kIOQcomGpiDmaPowerStateCount;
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
IOQcomGPIDMA::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) {
		fPmAttachState = kIOQcomGpiDmaPmFailed;
		return false;
	}
	IOLockLock(fPmLock);
	if (fPmStopping) {
		IOLockUnlock(fPmLock);
		return false;
	}
	if (fPmAttachState == kIOQcomGpiDmaPmAttached) {
		IOLockUnlock(fPmLock);
		return true;
	}
	if (!fPmProvider) {
		fPmProvider = provider;
		if (fPmProvider) fPmProvider->retain();
	}
	bool alreadyInit = fPmInitialized;
	IOLockUnlock(fPmLock);

	IOService *pmParent = getPMRootDomain();
	if (!pmParent) {
		IOLockLock(fPmLock);
		if (!fPmStopping && fPmAttachState != kIOQcomGpiDmaPmAttached) {
			fPmAttachState = kIOQcomGpiDmaPmDeferred;
		}
		IOLockUnlock(fPmLock);
		return false;
	}
	if (!alreadyInit) {
		PMinit();
		IOLockLock(fPmLock);
		if (fPmStopping) {
			IOLockUnlock(fPmLock);
			PMstop();
			return false;
		}
		fPmInitialized = true;
		IOLockUnlock(fPmLock);
	}
	pmParent->joinPMtree(this);
	IOLockLock(fPmLock);
	fPmJoined = true;
	IOLockUnlock(fPmLock);

	IOReturn regRc = registerPowerDriver(this, kIOQcomGpiDmaPowerStates,
	    kIOQcomGpiDmaPowerStateCount);
	if (regRc != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomGpiDmaPmFailed;
		fPmLastRefusal = regRc;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockLock(fPmLock);
	fPmRegistered = true;
	fPmAttachState = kIOQcomGpiDmaPmAttached;
	fPmCurrentState = (uint32_t)kIOQcomGpiDmaPowerStateOn;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomGPIDMA::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = (!fPmStopping && fPmAttachState == kIOQcomGpiDmaPmDeferred);
	IOService *prov = fPmProvider;
	if (prov) prov->retain();
	IOLockUnlock(fPmLock);
	bool ok = false;
	if (need) ok = attachPowerPlane(prov);
	if (prov) prov->release();
	return ok;
}

void
IOQcomGPIDMA::detachPowerPlane(void)
{
	if (!fPmLock) return;
	IOLockLock(fPmLock);
	fPmStopping = true;
	bool needStop = fPmInitialized;
	fPmInitialized = false;
	fPmJoined = false;
	fPmRegistered = false;
	fPmAttachState = kIOQcomGpiDmaPmStopped;
	IOService *prov = fPmProvider;
	fPmProvider = NULL;
	IOLockUnlock(fPmLock);
	if (needStop) PMstop();
	if (prov) prov->release();
}

IOReturn
IOQcomGPIDMA::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (powerStateOrdinal == (unsigned long)kIOQcomGpiDmaPowerStateOn) {
		if (fPmLock) {
			IOLockLock(fPmLock);
			fPmCurrentState = (uint32_t)kIOQcomGpiDmaPowerStateOn;
			fPmOnCallbacks++;
			IOLockUnlock(fPmLock);
		}
		return kIOPMAckImplied;
	}
	IOReturn rc = (powerStateOrdinal == (unsigned long)kIOQcomGpiDmaPowerStateOff)
	    ? kIOReturnUnsupported : kIOReturnBadArgument;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmRefusedTransitions++;
		fPmLastRefusal = rc;
		IOLockUnlock(fPmLock);
	}
	return rc;
}

IOReturn
IOQcomGPIDMA::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber == (unsigned long)kIOQcomGpiDmaPowerStateOn) return kIOPMAckImplied;
	return (stateNumber == (unsigned long)kIOQcomGpiDmaPowerStateOff)
	    ? kIOReturnUnsupported : kIOReturnBadArgument;
}

IOReturn
IOQcomGPIDMA::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)stateNumber; (void)whatDevice;
	return kIOPMAckImplied;
}

IOReturn
IOQcomGPIDMA::copyPowerPlaneState(IOQcomGpiDmaPowerPlaneState *out)
{
	if (!out) return kIOReturnBadArgument;
	(void)retryPowerPlaneAttach();
	if (fPmLock) IOLockLock(fPmLock);
	fillPowerPlaneState(out);
	if (fPmLock) IOLockUnlock(fPmLock);
	char parentBuf[32];
	if (probePowerParent(parentBuf, sizeof(parentBuf))) {
		out->registryConnected = true;
		strlcpy(out->parentName, parentBuf, sizeof(out->parentName));
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomGPIDMA::requestPowerPlaneTransition(unsigned long targetState, IOQcomGpiDmaPowerPlaneState *out)
{
	(void)retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) (void)copyPowerPlaneState(out);
	return (rc == (IOReturn)kIOPMAckImplied) ? kIOReturnSuccess : rc;
}

/* ---- Teardown ---- */

void
IOQcomGPIDMA::shutdown(void)
{
	IOSimpleLock *glock = __atomic_load_n(&gGpiDmaGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gGpiDmaController == this) gGpiDmaController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady = false;
		(void)closeLocked(NULL);
		IOLockUnlock(fLock);
	}
	detachPowerPlane();
}

void
IOQcomGPIDMA::releaseResources(void)
{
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
IOQcomGPIDMA::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomGPIDMA::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomGPIDMA::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

/* ---- C Board Facades ---- */

extern "C" int
sweet_gpi_dma_start(void)
{
	IOQcomGPIDMA *existing = IOQcomGPIDMA::copyController();
	if (existing) {
		existing->release();
		return 0;
	}
	IOService *platform = IOService::getPlatform();
	if (!platform) return -1;

	IOQcomGPIDMADevice *nub = OSTypeAlloc(IOQcomGPIDMADevice);
	if (!nub) return -1;
	if (!nub->init()) {
		nub->release();
		return -1;
	}
	nub->setName("gpi-dma2");
	if (!nub->attach(platform)) {
		nub->release();
		return -1;
	}
	nub->registerService(kIOServiceSynchronous);
	nub->release();

	IOQcomGPIDMA *ctrl = IOQcomGPIDMA::copyController();
	if (!ctrl) return -1;
	ctrl->release();
	return 0;
}

extern "C" int
sweet_gpi_verify_g2(void)
{
	IOQcomGPIDMA *ctrl = IOQcomGPIDMA::copyController();
	if (!ctrl) return -1;
	if (ctrl->isSessionOpen()) {
		SWEET_LOG_INFO("SWEET GPI: planID=G2 phase=skip result=0 detail=live-session-active\n");
		ctrl->release();
		return 0;
	}
	IOReturn rc = ctrl->runG2LifecycleVerification(NULL);
	ctrl->release();
	return (rc == kIOReturnSuccess) ? 0 : -1;
}

#else

#include <stdint.h>

extern "C" int
sweet_gpi_dma_start(void)
{
	return -1;
}

extern "C" int
sweet_gpi_verify_g2(void)
{
	return -1;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
