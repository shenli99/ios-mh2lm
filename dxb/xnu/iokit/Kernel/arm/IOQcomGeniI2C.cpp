/*
 * Qualcomm SM8150 generic GENI I2C Controller driver (Q3 + G3).
 *
 * ADT-driven protocol driver matching IOQcomGeniSEDevice ("qcom,i2c-geni").
 * Coordinates IOQcomQUPv3 clocks/SE GSI mode, TLMMGPIOController AGPIO pinmux,
 * and IOQcomGPIDMA TRE/event rings for hardware I2C transfers.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomGeniI2C.h"
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <kern/clock.h>
#include <string.h>
#if defined(KERNEL)
#include <sys/errno.h>
#else
#include <errno.h>
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);
extern "C" void sweet_log_flush_now(void);

enum : unsigned long {
	kIOQcomGeniI2cPowerStateOff   = 0,
	kIOQcomGeniI2cPowerStateOn    = 1,
	kIOQcomGeniI2cPowerStateCount = 2
};

static IOPMPowerState kIOQcomGeniI2cPowerStates[kIOQcomGeniI2cPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

/* Verbatim SM8150 19.2 MHz S-clock I2C timing table (i2c-qcom-geni.c:180-184). */
static const IOQcomGeniI2cClkTiming kGeniI2cClkTable[] = {
	{  100000u, 7u, 10u, 11u, 26u },
	{  400000u, 2u,  5u, 12u, 24u },
	{ 1000000u, 1u,  3u,  9u, 18u },
};

OSDefineMetaClassAndStructors(IOQcomGeniI2CDevice, IOService);
OSDefineMetaClassAndStructors(IOQcomGeniI2C, IOService);

static uint32_t
geniFifoRead32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(const volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
geniFifoWrite32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

struct IOQcomGeniFifoXferReq {
	uint8_t  addr7;
	bool     isRead;
	bool     stretch;
	uint8_t *buf;
	uint32_t len;
};

static bool
i2cReadClientAddr(const IORegistryEntry *entry, uint8_t *addrOut)
{
	if (!entry || !addrOut) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty("reg"));
	if (!data) return false;
	uint64_t raw = 0ULL;
	if (data->getLength() == sizeof(uint32_t)) {
		uint32_t v = 0u;
		memcpy(&v, data->getBytesNoCopy(), sizeof(v));
		raw = v;
	} else if (data->getLength() >= sizeof(uint64_t)) {
		memcpy(&raw, data->getBytesNoCopy(), sizeof(raw));
	} else {
		return false;
	}
	if (raw == 0ULL || raw > 0x7fULL) return false;
	*addrOut = (uint8_t)raw;
	return true;
}

/* ---- IOQcomGeniI2CDevice ---- */

bool
IOQcomGeniI2CDevice::initWithAdtNode(IOQcomGeniI2C *controller, IORegistryEntry *dtNode)
{
	if (!controller || !dtNode) return false;
	uint8_t addr = 0u;
	if (!i2cReadClientAddr(dtNode, &addr)) return false;

	OSDictionary *props = dtNode->dictionaryWithProperties();
	if (!props) return false;
	bool ok = IOService::init(props);
	props->release();
	if (!ok) return false;

	const char *nodeName = dtNode->getName();
	if (nodeName && nodeName[0]) {
		setName(nodeName);
	}

	fController = controller;
	fSlaveAddr  = addr;
	fValidAddr  = true;
	return true;
}

bool
IOQcomGeniI2CDevice::compareName(OSString *name, OSString **matched) const
{
	return IODTCompareNubName(this, name, matched);
}

void
IOQcomGeniI2CDevice::free(void)
{
	fController = NULL;
	fValidAddr = false;
	IOService::free();
}

uint32_t
IOQcomGeniI2CDevice::wrapperId(void) const
{
	return fController ? fController->wrapperId() : 0u;
}

uint32_t
IOQcomGeniI2CDevice::seId(void) const
{
	return fController ? fController->seId() : 0u;
}

uint32_t
IOQcomGeniI2CDevice::clockFrequency(void) const
{
	return fController ? fController->clockFrequency() : 0u;
}

IOReturn
IOQcomGeniI2CDevice::openBus(IOQcomGeniI2cSessionInfo *out)
{
	return fController ? fController->openSession(out) : kIOReturnNotReady;
}

IOReturn
IOQcomGeniI2CDevice::closeBus(bool *clocksRestoredOut, bool *pinsRestoredOut)
{
	return fController ? fController->closeSession(clocksRestoredOut, pinsRestoredOut) : kIOReturnNotReady;
}

IOReturn
IOQcomGeniI2CDevice::acquireBus(IOQcomGeniI2cSessionInfo *out)
{
	return fController ? fController->acquireSession(out) : kIOReturnNotReady;
}

IOReturn
IOQcomGeniI2CDevice::releaseBus(bool *clocksRestoredOut, bool *pinsRestoredOut)
{
	return fController ? fController->releaseSession(clocksRestoredOut, pinsRestoredOut) : kIOReturnNotReady;
}

IOReturn
IOQcomGeniI2CDevice::writeBytes(const uint8_t *tx, uint32_t txLen, bool stretch)
{
	if (!fController || !fValidAddr) return kIOReturnNotReady;
	return fController->writeBytes(fSlaveAddr, tx, txLen, stretch);
}

IOReturn
IOQcomGeniI2CDevice::readBytes(uint8_t *rx, uint32_t rxLen, bool stretch)
{
	if (!fController || !fValidAddr) return kIOReturnNotReady;
	return fController->readBytes(fSlaveAddr, rx, rxLen, stretch);
}

IOReturn
IOQcomGeniI2CDevice::transfer(const uint8_t *tx, uint32_t txLen, uint8_t *rx, uint32_t rxLen)
{
	if (!fController || !fValidAddr) return kIOReturnNotReady;
	return fController->transfer(fSlaveAddr, tx, txLen, rx, rxLen);
}

IOReturn
IOQcomGeniI2CDevice::recoverBus(void)
{
	return fController ? fController->recoverBus() : kIOReturnNotReady;
}

IOQcomGeniI2C *IOQcomGeniI2C::sControllers[kIOQcomGeniI2cMaxControllers];
IOSimpleLock  *IOQcomGeniI2C::sGlobalLock;

IOSimpleLock *
IOQcomGeniI2C::globalLock(void)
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

static inline uint16_t
i2cLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
i2cLe32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool
IOQcomGeniI2C::lookupClockTiming(uint32_t freqHz, IOQcomGeniI2cClkTiming *out)
{
	for (size_t i = 0; i < sizeof(kGeniI2cClkTable) / sizeof(kGeniI2cClkTable[0]); ++i) {
		if (kGeniI2cClkTable[i].freqHz == freqHz) {
			if (out) *out = kGeniI2cClkTable[i];
			return true;
		}
	}
	return false;
}

IOQcomGeniI2C *
IOQcomGeniI2C::copyController(uint32_t wrapperId, uint32_t seId)
{
	IOSimpleLock *lock = __atomic_load_n(&sGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOQcomGeniI2C *found = NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	for (uint32_t i = 0; i < kIOQcomGeniI2cMaxControllers; ++i) {
		IOQcomGeniI2C *c = sControllers[i];
		if (c && c->fWrapperId == wrapperId && c->fSeId == seId) {
			c->retain();
			found = c;
			break;
		}
	}
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return found;
}

bool
IOQcomGeniI2C::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fNub = NULL;
	fWrapper = NULL;
	fDma = NULL;
	memset(fClients, 0, sizeof(fClients));
	fClientCount = 0u;
	fSdaPin = NULL;
	fSclPin = NULL;
	memset(&fSavedSda, 0, sizeof(fSavedSda));
	memset(&fSavedScl, 0, sizeof(fSavedScl));
	fSeBase = 0;
	fSePhysBase = 0ULL;
	fSePhysSize = 0ULL;
	fWrapperId = 0u;
	fSeId = 0u;
	fClockHz = 0u;
	fSdaGpio = 0u;
	fSclGpio = 0u;
	fPinFunc = 0u;
	fGpii = 0u;
	fIrqIndex = 0u;
	fFifoMode = false;
	memset(&fTiming, 0, sizeof(fTiming));
	fFifoWorkLoop = NULL;
	fFifoGate = NULL;
	fFifoIrqSource = NULL;
	fFifoGateAdded = false;
	fFifoIrqAdded = false;
	fFifoTxWm = 15u;
	fFifoTxBuf = NULL;
	fFifoRxBuf = NULL;
	fFifoLen = 0u;
	fFifoPos = 0u;
	fFifoErrKind = kGeniFifoErrNone;
	fFifoIsRead = false;
	fFifoActive = false;
	fFifoDone = false;
	fFifoIrqCount = 0u;
	fTxCount = 0u;
	fRxCount = 0u;
	fRecoveryCount = 0u;
	fTimeoutCount = 0u;
	fNackCount = 0u;
	fSessionRefCount = 0u;
	memset(&fSessionInfo, 0, sizeof(fSessionInfo));
	fPmAttachState = kIOQcomGeniI2cPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomGeniI2cPowerStateOn;
	fPmOnCallbacks = 0u;
	fPmRefusedTransitions = 0u;
	fPmLastRefusal = kIOReturnSuccess;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fSessionOpen = false;
	fClocksHeld = false;
	fPinsActive = false;
	fDmaOpen = false;
	fCfgSent = false;
	fPmInitialized = false;
	fPmJoined = false;
	fPmRegistered = false;
	fPmStopping = false;
	return true;
}

bool
IOQcomGeniI2C::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	IOQcomGeniSEDevice *nub = OSDynamicCast(IOQcomGeniSEDevice, provider);
	if (!nub || !nub->wrapper() || !nub->hasValidReg()) {
		SWEET_LOG_ERROR("SWEET GENI-I2C: planID=Q3 phase=start result=%d detail=invalid-nub\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOQcomGeniI2cClkTiming timing;
	if (!lookupClockTiming(nub->clockFrequency(), &timing)) {
		SWEET_LOG_ERROR("SWEET GENI-I2C: planID=Q3 phase=start result=%d detail=unsupported-freq\n",
		    kIOReturnUnsupported);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	bool validMode = (nub->isGpiMode() && IOQcomGPIDMA::isHlosGpiiAllowed(nub->gpii())) ||
	                 nub->isFifoMode();
	if (!validMode ||
	    nub->sdaGpio() == nub->sclGpio() || nub->pinFunc() == 0u) {
		SWEET_LOG_ERROR("SWEET GENI-I2C: planID=Q3 phase=start result=%d detail=invalid-config\n",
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

	fNub        = nub;
	fWrapper    = nub->wrapper();
	fWrapperId  = nub->wrapperId();
	fSePhysBase = nub->sePhysBase();
	fSePhysSize = nub->sePhysSize();
	fSeId       = nub->seId();
	fClockHz    = nub->clockFrequency();
	fSdaGpio    = nub->sdaGpio();
	fSclGpio    = nub->sclGpio();
	fPinFunc    = nub->pinFunc();
	fGpii       = nub->gpii();
	fIrqIndex   = nub->irqIndex();
	fFifoMode   = nub->isFifoMode();
	fTiming     = timing;

	if (fFifoMode) {
		if (!fWrapper || !fWrapper->platformProvider()) {
			SWEET_LOG_ERROR("SWEET GENI-I2C: planID=Q3 phase=start result=%d detail=no-irq-provider\n",
			    kIOReturnNotReady);
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		fFifoWorkLoop = IOWorkLoop::workLoop();
		fFifoGate = IOCommandGate::commandGate(this);
		fFifoIrqSource = IOFilterInterruptEventSource::filterInterruptEventSource(
		    this, &IOQcomGeniI2C::fifoIrqAction, &IOQcomGeniI2C::fifoIrqFilter,
		    fWrapper->platformProvider(), (int)fIrqIndex);
		if (!fFifoWorkLoop || !fFifoGate || !fFifoIrqSource ||
		    fFifoWorkLoop->addEventSource(fFifoGate) != kIOReturnSuccess) {
			fifoTeardownIrqLocked();
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		fFifoGateAdded = true;
		/* Keep IRQ disabled until openLocked() clocks & configures SE registers. */
		fFifoIrqSource->disable();
		if (fFifoWorkLoop->addEventSource(fFifoIrqSource) != kIOReturnSuccess) {
			fifoTeardownIrqLocked();
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		fFifoIrqAdded = true;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool duplicate = false;
	int slot = -1;
	for (uint32_t i = 0; i < kIOQcomGeniI2cMaxControllers; ++i) {
		if (sControllers[i] &&
		    sControllers[i]->fWrapperId == fWrapperId &&
		    sControllers[i]->fSeId == fSeId) {
			duplicate = true;
			break;
		}
		if (!sControllers[i] && slot < 0) slot = (int)i;
	}
	if (!duplicate && slot >= 0) {
		sControllers[slot] = this;
	}
	IOSimpleLockUnlockEnableInterrupt(glock, saved);

	if (duplicate || slot < 0) {
		SWEET_LOG_WARN("SWEET GENI-I2C: planID=Q3 phase=start result=%d detail=slot-busy\n",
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
	IOQcomGeniI2cPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	uint32_t clients = publishI2cClients(nub);
	registerService();
	/* Strictly 0 MMIO writes & 0 TLMM/clock/DMA calls at start(). */
	SWEET_LOG_INFO(
	    "SWEET GENI-I2C: planID=Q3 phase=start result=0 wrap=%u se=%u base=%#llx freq=%u sda=%u scl=%u fn=%u mode=%s gpii=%u reg-conn=%u writes=0 clients=%u\n",
	    fWrapperId, fSeId, (unsigned long long)fSePhysBase, fClockHz,
	    fSdaGpio, fSclGpio, fPinFunc, fFifoMode ? "fifo" : "gpi",
	    fGpii, pmState.registryConnected ? 1u : 0u, clients);
	return true;
}

uint32_t
IOQcomGeniI2C::publishI2cClients(IOQcomGeniSEDevice *nub)
{
	if (!nub) return 0u;
	IORegistryEntry *dtNode = nub->dtNode();
	if (!dtNode) return 0u;
	OSIterator *iter = dtNode->getChildIterator(gIODTPlane);
	if (!iter) return 0u;

	uint32_t count = 0u;
	OSObject *obj = NULL;
	while ((obj = iter->getNextObject()) != NULL) {
		if (count >= kIOQcomGeniI2cMaxClients) break;
		IORegistryEntry *dtChild = OSDynamicCast(IORegistryEntry, obj);
		if (!dtChild) continue;

		IOQcomGeniI2CDevice *client = new IOQcomGeniI2CDevice;
		if (!client) continue;
		if (!client->initWithAdtNode(this, dtChild)) {
			client->release();
			continue;
		}
		if (!client->attach(this)) {
			client->clearController();
			client->release();
			continue;
		}
		fClients[count++] = client;
		client->registerService();
	}
	iter->release();
	fClientCount = count;
	return count;
}

void
IOQcomGeniI2C::detachClients(void)
{
	for (uint32_t i = 0; i < fClientCount; ++i) {
		IOQcomGeniI2CDevice *client = fClients[i];
		fClients[i] = NULL;
		if (client) {
			client->clearController();
			client->detach(this);
			client->release();
		}
	}
	fClientCount = 0u;
}

IOReturn
IOQcomGeniI2C::openLocked(IOQcomGeniI2cSessionInfo *out)
{
	IOQcomGeniI2cSessionInfo info;
	memset(&info, 0, sizeof(info));
	info.gpii = fGpii;
	IOReturn rc = kIOReturnSuccess;

	do {
		/* 1) Acquire QUPv3 wrapper + SE clocks BEFORE any SE/GPII MMIO. */
		rc = fWrapper->acquireSeClocks(fSeId, "geni-i2c");
		if (rc != kIOReturnSuccess) break;
		fClocksHeld = true;

		/* 2) Read QUPv3 wrapper HW version while clocks are held. */
		rc = fWrapper->readWrapperVersion(&info.wrapVer);
		if (rc != kIOReturnSuccess) break;

		/* 3) Map SE registers, verify protocol == I2C & GSI-only, select GSI mode. */
		fSeBase = ml_io_map_unmappable((vm_offset_t)fSePhysBase,
		    (vm_size_t)fSePhysSize, VM_WIMG_IO);
		if (!fSeBase) { rc = kIOReturnNoMemory; break; }

		IOQcomGeniSeInfo seInfo;
		rc = IOQcomQUPv3::readSeInfo(fSeBase, &seInfo);
		if (rc != kIOReturnSuccess) break;
		info.seProto     = seInfo.proto;
		info.seFwVer     = seInfo.fwVersion;
		info.fifoDisable = seInfo.fifoDisable;

		if (seInfo.proto != kIOQcomGeniProtoI2c) {
			SWEET_LOG_WARN(
			    "SWEET GENI-I2C: planID=Q3 phase=open unsupported wrap=%u se=%u proto=%u fw=%u fifoDis=%#x\n",
			    fWrapperId, fSeId, seInfo.proto, seInfo.fwVersion, seInfo.fifoDisable);
			rc = kIOReturnUnsupported;
			break;
		}
		bool hwFifoDis = ((seInfo.fifoDisable & kIOQcomGeniFifoIfDisable) != 0u);
		if (fFifoMode ? hwFifoDis : !hwFifoDis) {
			SWEET_LOG_WARN(
			    "SWEET GENI-I2C: planID=Q3 phase=open mode-mismatch wrap=%u se=%u mode=%s fifoDis=%#x\n",
			    fWrapperId, fSeId, fFifoMode ? "fifo" : "gpi", seInfo.fifoDisable);
			rc = kIOReturnUnsupported;
			break;
		}

		if (!fFifoMode) {
			rc = IOQcomQUPv3::selectGsiMode(fSeBase, &info.seWrites);
			if (rc != kIOReturnSuccess) break;
		}

		/* 4) Acquire SDA/SCL pads via retained TLMMGPIOController, save prior config, switch to qup mux. */
		TLMMGPIOController *tlmm = TLMMGPIOController::copyController();
		if (!tlmm) { rc = kIOReturnNotReady; break; }

		fSdaPin = tlmm->acquirePin(fSdaGpio, "geni-i2c");
		if (fSdaPin) {
			fSclPin = tlmm->acquirePin(fSclGpio, "geni-i2c");
		}
		tlmm->release();
		if (!fSdaPin || !fSclPin) { rc = kIOReturnBusy; break; }

		rc = fSdaPin->getConfig(&fSavedSda);
		if (rc != kIOReturnSuccess) break;
		rc = fSclPin->getConfig(&fSavedScl);
		if (rc != kIOReturnSuccess) break;

		/* Verbatim sm8150-pinctrl.dtsi: func=qupN, 2mA, bias-disable. */
		rc = fSdaPin->configure(fPinFunc, TLMM_GPIO_PULL_NONE,
		    TLMM_GPIO_DRIVE_2MA, false, false);
		if (rc != kIOReturnSuccess) break;
		rc = fSclPin->configure(fPinFunc, TLMM_GPIO_PULL_NONE,
		    TLMM_GPIO_DRIVE_2MA, false, false);
		if (rc != kIOReturnSuccess) break;
		fPinsActive = true;

		/* 5) Open transport backend: GENI FIFO + GIC SPI IRQ OR HLOS GPI DMA. */
		if (fFifoMode) {
			rc = fifoInitHwLocked();
			if (rc != kIOReturnSuccess) break;
		} else {
			fDma = IOQcomGPIDMA::copyControllerForWrapper(fWrapperId);
			if (!fDma) { rc = kIOReturnNotReady; break; }

			IOQcomGpiDmaOpenInfo dmaInfo;
			rc = fDma->openChannel(fGpii, fSeId, kIOQcomGpi2ProtoI2c, &dmaInfo);
			if (rc != kIOReturnSuccess) break;
			fDmaOpen       = true;
			info.smmuCb    = dmaInfo.cb;
			info.smmuSmr   = dmaInfo.smr;
			info.smmuSmrSe = dmaInfo.smrSe;
		}

		fCfgSent     = false;
		fSessionOpen = true;
		info.opened  = true;
		fSessionInfo = info;
	} while (false);

	if (rc != kIOReturnSuccess) {
		(void)closeLocked(NULL, NULL);
	}
	if (out) *out = info;
	return rc;
}

IOReturn
IOQcomGeniI2C::openSession(IOQcomGeniI2cSessionInfo *out)
{
	if (out) memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fWrapper) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fSessionOpen) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}
	IOReturn rc = openLocked(out);
	if (rc == kIOReturnSuccess) {
		fSessionRefCount = 1u;
	}
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGeniI2C::acquireSession(IOQcomGeniI2cSessionInfo *out)
{
	if (out) memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fWrapper) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fSessionOpen) {
		fSessionRefCount++;
		if (out) *out = fSessionInfo;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	IOReturn rc = openLocked(out);
	if (rc == kIOReturnSuccess) {
		fSessionRefCount = 1u;
	}
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGeniI2C::closeLocked(bool *clocksRestoredOut, bool *pinsRestoredOut)
{
	IOReturn firstErr = kIOReturnSuccess;
	if (clocksRestoredOut) *clocksRestoredOut = false;
	if (pinsRestoredOut) *pinsRestoredOut = false;

	/* 1) Disable FIFO IRQ (keeping persistent fFifoWorkLoop alive) or close GPI DMA. */
	if (fFifoMode) {
		__atomic_store_n(&fFifoActive, false, __ATOMIC_RELEASE);
		if (fFifoIrqSource) {
			fFifoIrqSource->disable();
		}
		if (fSeBase) {
			geniFifoWrite32(fSeBase, kGeniTxWatermarkRegOff, 0u);
			geniFifoWrite32(fSeBase, kIOQcomGeniSeIrqEnOff, 0u);
			geniFifoWrite32(fSeBase, kIOQcomGeniMIrqEnOff, 0u);
			geniFifoWrite32(fSeBase, kIOQcomGeniMIrqClearOff, 0xffffffffu);
		}
	}
	if (fDma) {
		if (fDmaOpen) {
			IOReturn r = fDma->closeChannel(NULL);
			if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
			fDmaOpen = false;
		}
		fDma->release();
		fDma = NULL;
	}

	/* 2) Restore SDA/SCL pins to exact saved pre-session TLMM config and release AGPIOs. */
	bool sdaOk = true;
	bool sclOk = true;
	if (fSclPin) {
		if (fPinsActive) {
			IOReturn r = fSclPin->configure(fSavedScl.func, fSavedScl.pull,
			    fSavedScl.drive, fSavedScl.output != 0, fSavedScl.high != 0);
			if (r != kIOReturnSuccess) {
				sclOk = false;
				if (firstErr == kIOReturnSuccess) firstErr = r;
			}
		}
		fSclPin->put();
		fSclPin = NULL;
	}
	if (fSdaPin) {
		if (fPinsActive) {
			IOReturn r = fSdaPin->configure(fSavedSda.func, fSavedSda.pull,
			    fSavedSda.drive, fSavedSda.output != 0, fSavedSda.high != 0);
			if (r != kIOReturnSuccess) {
				sdaOk = false;
				if (firstErr == kIOReturnSuccess) firstErr = r;
			}
		}
		fSdaPin->put();
		fSdaPin = NULL;
	}
	if (pinsRestoredOut) *pinsRestoredOut = (fPinsActive && sdaOk && sclOk);
	fPinsActive = false;

	/* 3) Unmap SE MMIO BEFORE releasing SE clocks. */
	if (fSeBase) {
		ml_io_unmap(trunc_page(fSeBase),
		    round_page(fSePhysSize + (fSeBase & PAGE_MASK)));
		fSeBase = 0;
	}

	/* 4) Release QUPv3 wrapper + SE clocks LAST. */
	if (fClocksHeld && fWrapper) {
		bool rest = false;
		IOReturn r = fWrapper->releaseSeClocks(fSeId, "geni-i2c", &rest);
		if (firstErr == kIOReturnSuccess && r != kIOReturnSuccess) firstErr = r;
		if (clocksRestoredOut) *clocksRestoredOut = rest;
		fClocksHeld = false;
	}

	fSessionOpen = false;
	fSessionRefCount = 0u;
	memset(&fSessionInfo, 0, sizeof(fSessionInfo));
	fCfgSent = false;
	return firstErr;
}

IOReturn
IOQcomGeniI2C::closeSession(bool *clocksRestoredOut, bool *pinsRestoredOut)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	IOReturn rc = closeLocked(clocksRestoredOut, pinsRestoredOut);
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGeniI2C::releaseSession(bool *clocksRestoredOut, bool *pinsRestoredOut)
{
	if (clocksRestoredOut) *clocksRestoredOut = false;
	if (pinsRestoredOut) *pinsRestoredOut = false;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fSessionOpen || fSessionRefCount == 0u) {
		IOLockUnlock(fLock);
		return kIOReturnNotOpen;
	}
	if (fSessionRefCount > 1u) {
		fSessionRefCount--;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	IOReturn rc = closeLocked(clocksRestoredOut, pinsRestoredOut);
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGeniI2C::buildConfig0TreLocked(IOQcomGpiTre *out) const
{
	IOQcomGpiI2cConfig0 cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.pack       = (uint8_t)kIOQcomGeniI2cPackEn;
	cfg.tCycle     = fTiming.tCycle;
	cfg.tHigh      = fTiming.tHigh;
	cfg.tLow       = fTiming.tLow;
	cfg.interDelay = 0u;
	cfg.noiseRej   = 0u;
	cfg.clkSrc     = 0u;
	cfg.clkDiv     = fTiming.clkDiv;

	IOQcomGpiTreFlags fl;
	memset(&fl, 0, sizeof(fl));
	fl.chain = true;
	return ioQcomGpiEncodeI2cConfig0(cfg, fl, out);
}

IOReturn
IOQcomGeniI2C::decodeEventError(const IOQcomGpiDecodedEvent &ev) const
{
	if (ev.type == kIOQcomGpiEvQupNotif) {
		if (ev.qupStatus & kIOQcomGeniI2cMGP1Nack) return kIOReturnNotResponding;
		if (ev.qupStatus & (kIOQcomGeniI2cMGP3Proto | kIOQcomGeniI2cMGP4Arb)) {
			return kIOReturnIOError;
		}
		return kIOReturnSuccess;
	}
	if (ev.type == kIOQcomGpiEvXferComplete) {
		if (ev.status & kIOQcomGeniI2cCbNack) return kIOReturnNotResponding;
		if (ev.status & (kIOQcomGeniI2cCbProto | kIOQcomGeniI2cCbArb)) {
			return kIOReturnIOError;
		}
		return kIOReturnSuccess;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomGeniI2C::fifoInitHwLocked(void)
{
	if (!fSeBase || !fWrapper || !fWrapper->platformProvider()) return kIOReturnNotReady;

	/* Verbatim qcom-geni-se.c se_io_init() + se_io_set_mode() + se_config_packing(8,4,true). */
	uint32_t cgc = geniFifoRead32(fSeBase, kGeniCgcCtrlOff) | kGeniDefaultCgcEn;
	uint32_t dmaCfg = geniFifoRead32(fSeBase, kGeniDmaGeneralCfgOff) | kGeniDmaGenCfgDefault;
	geniFifoWrite32(fSeBase, kGeniCgcCtrlOff, cgc);
	geniFifoWrite32(fSeBase, kGeniDmaGeneralCfgOff, dmaCfg);
	geniFifoWrite32(fSeBase, kGeniOutputCtrlOff, kGeniDefaultOutputCtrl);
	geniFifoWrite32(fSeBase, kGeniForceDefaultRegOff, kGeniForceDefaultBit);

	uint32_t txDepth = ioQcomGeniDecodeTxFifoDepth(geniFifoRead32(fSeBase, kGeniHwParam0Off));
	fFifoTxWm = (txDepth > 1u) ? (txDepth - 1u) : 1u;
	geniFifoWrite32(fSeBase, kGeniRxWatermarkRegOff, fFifoTxWm);
	geniFifoWrite32(fSeBase, kGeniRxRfrWatermarkRegOff, txDepth);

	geniFifoWrite32(fSeBase, kGeniTxPackingCfg0Off, kGeniPack8x4Cfg0);
	geniFifoWrite32(fSeBase, kGeniTxPackingCfg1Off, kGeniPack8x4Cfg1);
	geniFifoWrite32(fSeBase, kGeniRxPackingCfg0Off, kGeniPack8x4Cfg0);
	geniFifoWrite32(fSeBase, kGeniRxPackingCfg1Off, kGeniPack8x4Cfg1);
	geniFifoWrite32(fSeBase, kGeniByteGranOff, 0u);

	/* Verbatim geni_se_select_fifo_mode() + qcom_geni_i2c_conf(). */
	geniFifoWrite32(fSeBase, kIOQcomGeniGsiEventEnOff, 0u);
	geniFifoWrite32(fSeBase, kIOQcomGeniMIrqClearOff, 0xffffffffu);
	geniFifoWrite32(fSeBase, kIOQcomGeniSIrqClearOff, 0xffffffffu);
	geniFifoWrite32(fSeBase, kIOQcomGeniDmaTxIrqClrOff, 0xffffffffu);
	geniFifoWrite32(fSeBase, kIOQcomGeniDmaRxIrqClrOff, 0xffffffffu);
	geniFifoWrite32(fSeBase, kGeniTxWatermarkRegOff, 0u);

	uint32_t dmaMode = geniFifoRead32(fSeBase, kIOQcomGeniDmaModeEnOff);
	dmaMode &= ~kIOQcomGeniDmaModeEnBit;
	geniFifoWrite32(fSeBase, kIOQcomGeniDmaModeEnOff, dmaMode);

	geniFifoWrite32(fSeBase, kGeniClkSelOff, 0u);
	geniFifoWrite32(fSeBase, kGeniSerMClkCfgOff, ioQcomGeniEncodeSerClkCfg(fTiming.clkDiv));
	geniFifoWrite32(fSeBase, kGeniI2cSclCountersOff,
	    ioQcomGeniEncodeSclCounters(fTiming.tHigh, fTiming.tLow, fTiming.tCycle));

	geniFifoWrite32(fSeBase, kIOQcomGeniMIrqEnOff, kGeniMIrqI2cFifoMask);
	geniFifoWrite32(fSeBase, kIOQcomGeniSeIrqEnOff, kGeniSeIrqEnFifo);

	if (!fFifoWorkLoop || !fFifoGate || !fFifoIrqSource) return kIOReturnNotReady;
	fFifoIrqSource->enable();
	return kIOReturnSuccess;
}

void
IOQcomGeniI2C::fifoTeardownIrqLocked(void)
{
	fFifoActive = false;
	if (fFifoIrqSource) {
		fFifoIrqSource->disable();
	}
	if (fFifoWorkLoop) {
		if (fFifoIrqSource && fFifoIrqAdded) {
			fFifoWorkLoop->removeEventSource(fFifoIrqSource);
			fFifoIrqAdded = false;
		}
		if (fFifoGate && fFifoGateAdded) {
			fFifoWorkLoop->removeEventSource(fFifoGate);
			fFifoGateAdded = false;
		}
	}
	if (fFifoIrqSource) { fFifoIrqSource->release(); fFifoIrqSource = NULL; }
	if (fFifoGate) { fFifoGate->release(); fFifoGate = NULL; }
	if (fFifoWorkLoop) { fFifoWorkLoop->release(); fFifoWorkLoop = NULL; }
}

bool
IOQcomGeniI2C::fifoIrqFilter(OSObject *owner, IOFilterInterruptEventSource *src)
{
	(void)src;
	IOQcomGeniI2C *self = OSDynamicCast(IOQcomGeniI2C, owner);
	if (!self || !self->fSeBase) return false;

	uint32_t mStat = geniFifoRead32(self->fSeBase, kGeniMIrqStatusOff);
	if (mStat == 0u) return false;
	self->fFifoIrqCount++;

	bool active = __atomic_load_n(&self->fFifoActive, __ATOMIC_ACQUIRE);
	if (!active) {
		geniFifoWrite32(self->fSeBase, kIOQcomGeniMIrqClearOff, mStat);
		return false;
	}

	bool wake = false;
	if ((mStat & kGeniMIrqErrAnyMask) != 0u) {
		__atomic_store_n(&self->fFifoErrKind, ioQcomGeniClassifyFifoIrqErr(mStat), __ATOMIC_RELAXED);
		geniFifoWrite32(self->fSeBase, kGeniTxWatermarkRegOff, 0u);
		__atomic_store_n(&self->fFifoDone, true, __ATOMIC_RELEASE);
		wake = true;
	} else if (self->fFifoIsRead &&
	           (mStat & (kGeniMIrqRxFifoWm | kGeniMIrqRxFifoLast)) != 0u) {
		uint32_t rxSt = geniFifoRead32(self->fSeBase, kGeniRxFifoStatusOff);
		uint32_t words = rxSt & kGeniRxFifoWcMask;
		for (uint32_t j = 0u; j < words && self->fFifoPos < self->fFifoLen; ++j) {
			uint32_t w = geniFifoRead32(self->fSeBase, kGeniRxFifo0Off);
			ioQcomGeniUnpackRxWord(w, self->fFifoRxBuf, self->fFifoLen, &self->fFifoPos);
		}
	} else if (!self->fFifoIsRead && (mStat & kGeniMIrqTxFifoWm) != 0u) {
		for (uint32_t j = 0u; j < self->fFifoTxWm && self->fFifoPos < self->fFifoLen; ++j) {
			uint32_t w = ioQcomGeniPackTxWord(self->fFifoTxBuf, self->fFifoLen, &self->fFifoPos);
			geniFifoWrite32(self->fSeBase, kGeniTxFifo0Off, w);
		}
		if (self->fFifoPos >= self->fFifoLen) {
			geniFifoWrite32(self->fSeBase, kGeniTxWatermarkRegOff, 0u);
		}
	}

	geniFifoWrite32(self->fSeBase, kIOQcomGeniMIrqClearOff, mStat);

	if ((mStat & kGeniMIrqCmdDone) != 0u) {
		__atomic_store_n(&self->fFifoDone, true, __ATOMIC_RELEASE);
		wake = true;
	}
	return wake;
}

void
IOQcomGeniI2C::fifoIrqAction(OSObject *owner, IOInterruptEventSource *src, int count)
{
	(void)src; (void)count;
	IOQcomGeniI2C *self = OSDynamicCast(IOQcomGeniI2C, owner);
	if (self && self->fFifoGate) {
		self->fFifoGate->commandWakeup(&self->fFifoDone);
	}
}

IOReturn
IOQcomGeniI2C::fifoXferGateAction(OSObject *owner, void *arg0, void *arg1, void *arg2, void *arg3)
{
	(void)arg1; (void)arg2; (void)arg3;
	IOQcomGeniI2C *self = OSDynamicCast(IOQcomGeniI2C, owner);
	IOQcomGeniFifoXferReq *req = (IOQcomGeniFifoXferReq *)arg0;
	if (!self || !req || !self->fSeBase || !self->fFifoGate) return kIOReturnNotReady;

	self->fFifoIsRead  = req->isRead;
	self->fFifoTxBuf   = req->isRead ? NULL : req->buf;
	self->fFifoRxBuf   = req->isRead ? req->buf : NULL;
	self->fFifoLen     = req->len;
	self->fFifoPos     = 0u;
	__atomic_store_n(&self->fFifoErrKind, kGeniFifoErrNone, __ATOMIC_RELAXED);
	__atomic_store_n(&self->fFifoDone, false, __ATOMIC_RELAXED);
	__atomic_store_n(&self->fFifoActive, true, __ATOMIC_RELEASE);

	uint32_t mCmd = ioQcomGeniEncodeI2cMCmd0(
	    req->isRead ? kGeniI2cMCmdRead : kGeniI2cMCmdWrite, req->addr7, req->stretch);
	if (req->isRead) {
		geniFifoWrite32(self->fSeBase, kGeniI2cRxTransLenOff, req->len);
		geniFifoWrite32(self->fSeBase, kGeniMCmd0Off, mCmd);
	} else {
		geniFifoWrite32(self->fSeBase, kGeniI2cTxTransLenOff, req->len);
		geniFifoWrite32(self->fSeBase, kGeniMCmd0Off, mCmd);
		geniFifoWrite32(self->fSeBase, kGeniTxWatermarkRegOff, 1u);
	}

	AbsoluteTime deadline;
	clock_interval_to_deadline(100u, kMillisecondScale, &deadline);
	while (!__atomic_load_n(&self->fFifoDone, __ATOMIC_ACQUIRE)) {
		IOReturn wr = self->fFifoGate->commandSleep(&self->fFifoDone, deadline, THREAD_UNINT);
		if (wr == THREAD_TIMED_OUT) break;
	}

	bool timedOut = !__atomic_load_n(&self->fFifoDone, __ATOMIC_ACQUIRE);
	uint32_t errKind = __atomic_load_n(&self->fFifoErrKind, __ATOMIC_RELAXED);
	IOReturn rc = kIOReturnSuccess;
	if (timedOut) {
		rc = kIOReturnTimeout;
	} else if (errKind == kGeniFifoErrNack) {
		rc = kIOReturnNotResponding;
	} else if (errKind != kGeniFifoErrNone) {
		rc = kIOReturnIOError;
	} else if (self->fFifoPos < req->len) {
		rc = kIOReturnUnderrun;
	}

	if (rc != kIOReturnSuccess) {
		/* Verbatim i2c-qcom-geni.c:842-859 cancel/abort cleanup so next transfer stays clean. */
		__atomic_store_n(&self->fFifoDone, false, __ATOMIC_RELEASE);
		uint32_t irqEn = geniFifoRead32(self->fSeBase, kIOQcomGeniMIrqEnOff);
		geniFifoWrite32(self->fSeBase, kIOQcomGeniMIrqEnOff, irqEn & ~kGeniMIrqCmdDone);
		geniFifoWrite32(self->fSeBase, kGeniMCmdCtrlRegOff, kGeniMCmdCancel);

		AbsoluteTime cancelDeadline;
		clock_interval_to_deadline(50u, kMillisecondScale, &cancelDeadline);
		while (!__atomic_load_n(&self->fFifoDone, __ATOMIC_ACQUIRE)) {
			IOReturn wr = self->fFifoGate->commandSleep(&self->fFifoDone, cancelDeadline, THREAD_UNINT);
			if (wr == THREAD_TIMED_OUT) break;
		}
		if (!__atomic_load_n(&self->fFifoDone, __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&self->fFifoDone, false, __ATOMIC_RELEASE);
			geniFifoWrite32(self->fSeBase, kGeniMCmdCtrlRegOff, kGeniMCmdAbort);
			AbsoluteTime abortDeadline;
			clock_interval_to_deadline(50u, kMillisecondScale, &abortDeadline);
			while (!__atomic_load_n(&self->fFifoDone, __ATOMIC_ACQUIRE)) {
				IOReturn wr = self->fFifoGate->commandSleep(&self->fFifoDone, abortDeadline, THREAD_UNINT);
				if (wr == THREAD_TIMED_OUT) break;
			}
		}
		geniFifoWrite32(self->fSeBase, kGeniTxWatermarkRegOff, 0u);
		geniFifoWrite32(self->fSeBase, kIOQcomGeniMIrqEnOff, kGeniMIrqI2cFifoMask);
	}

	__atomic_store_n(&self->fFifoActive, false, __ATOMIC_RELEASE);
	self->fFifoTxBuf  = NULL;
	self->fFifoRxBuf  = NULL;
	return rc;
}

IOReturn
IOQcomGeniI2C::fifoXferLocked(uint8_t addr7, bool isRead, uint8_t *buf, uint32_t len, bool stretch)
{
	if (!fSessionOpen || !fSeBase || !fFifoGate) return kIOReturnNotReady;
	if (addr7 > 0x7fu || !buf || len == 0u || len > kIOQcomGpi2MaxDataBytes) {
		return kIOReturnBadArgument;
	}
	IOQcomGeniFifoXferReq req;
	req.addr7   = addr7;
	req.isRead  = isRead;
	req.stretch = stretch;
	req.buf     = buf;
	req.len     = len;
	IOReturn rc = fFifoGate->runAction(&IOQcomGeniI2C::fifoXferGateAction, &req);
	if (rc != kIOReturnSuccess) {
		if (rc == kIOReturnTimeout) fTimeoutCount++;
		else if (rc == kIOReturnNotResponding) fNackCount++;
		fRecoveryCount++;
	} else {
		if (isRead) fRxCount++;
		else fTxCount++;
	}
	return rc;
}

IOReturn
IOQcomGeniI2C::writeLocked(uint8_t addr7, const uint8_t *tx, uint32_t txLen, bool stretch)
{
	if (fFifoMode) {
		return fifoXferLocked(addr7, false, const_cast<uint8_t *>(tx), txLen, stretch);
	}
	if (!fSessionOpen || !fDma || !fDmaOpen) return kIOReturnNotReady;
	if (addr7 > 0x7fu || !tx || txLen == 0u || txLen > kIOQcomGpi2MaxDataBytes) {
		return kIOReturnBadArgument;
	}
	uint64_t dataIova = fDma->dataBufferIova();
	if (!dataIova) return kIOReturnNotReady;

	IOReturn rc = fDma->writeDataBuffer(tx, txLen);
	if (rc != kIOReturnSuccess) return rc;

	IOQcomGpiTre tres[3];
	uint32_t n = 0u;
	if (!fCfgSent) {
		rc = buildConfig0TreLocked(&tres[n++]);
		if (rc != kIOReturnSuccess) return rc;
	}

	IOQcomGpiI2cGo go;
	memset(&go, 0, sizeof(go));
	go.flags     = stretch ? (uint8_t)kIOQcomGeniI2cFlagStretch : 0u;
	go.slaveAddr = addr7;
	go.opcode    = (uint8_t)kIOQcomGpiI2cOpWrite;
	go.rxLength  = 0u;

	IOQcomGpiTreFlags goFl;
	memset(&goFl, 0, sizeof(goFl));
	goFl.chain = true;
	rc = ioQcomGpiEncodeI2cGo(go, goFl, &tres[n++]);
	if (rc != kIOReturnSuccess) return rc;

	IOQcomGpiTreFlags dmaFl;
	memset(&dmaFl, 0, sizeof(dmaFl));
	dmaFl.ieot = true;
	rc = ioQcomGpiEncodeDmaBuffer(dataIova, txLen, dmaFl, &tres[n++]);
	if (rc != kIOReturnSuccess) return rc;

	rc = fDma->submitTxTres(tres, n);
	if (rc != kIOReturnSuccess) return rc;
	fCfgSent = true;

	bool gotTx = false;
	for (uint32_t i = 0; i < kIOQcomGeniI2cMaxEvPerXfer; ++i) {
		IOQcomGpiDecodedEvent ev;
		rc = fDma->pollEvent(&ev, kIOQcomGeniI2cXferTimeoutUs);
		if (rc != kIOReturnSuccess) break;

		IOReturn errRc = decodeEventError(ev);
		if (errRc != kIOReturnSuccess) {
			rc = errRc;
			break;
		}
		if (ev.type == kIOQcomGpiEvXferComplete && ev.chid == 0u) {
			gotTx = true;
			rc = kIOReturnSuccess;
			break;
		}
	}
	if (rc == kIOReturnSuccess && !gotTx) rc = kIOReturnTimeout;

	if (rc != kIOReturnSuccess) {
		if (rc == kIOReturnTimeout) fTimeoutCount++;
		else if (rc == kIOReturnNotResponding) fNackCount++;
		(void)fDma->resetChannels();
		fRecoveryCount++;
		fCfgSent = false;
	} else {
		fTxCount++;
	}
	return rc;
}

IOReturn
IOQcomGeniI2C::readLocked(uint8_t addr7, uint8_t *rx, uint32_t rxLen, bool stretch)
{
	if (fFifoMode) {
		return fifoXferLocked(addr7, true, rx, rxLen, stretch);
	}
	if (!fSessionOpen || !fDma || !fDmaOpen) return kIOReturnNotReady;
	if (addr7 > 0x7fu || !rx || rxLen == 0u || rxLen > kIOQcomGpi2MaxDataBytes) {
		return kIOReturnBadArgument;
	}
	uint64_t dataIova = fDma->dataBufferIova();
	if (!dataIova) return kIOReturnNotReady;

	IOReturn rc = fDma->prepareRxDataBuffer(rxLen);
	if (rc != kIOReturnSuccess) return rc;

	/* Vendor i2c-qcom-geni.c:592-620: issue RX DMA Buffer TRE FIRST. */
	IOQcomGpiTre rxTre;
	IOQcomGpiTreFlags rxFl;
	memset(&rxFl, 0, sizeof(rxFl));
	rxFl.ieot = true;
	rc = ioQcomGpiEncodeDmaBuffer(dataIova, rxLen, rxFl, &rxTre);
	if (rc != kIOReturnSuccess) return rc;

	rc = fDma->submitRxTres(&rxTre, 1u);
	if (rc != kIOReturnSuccess) return rc;

	/* Issue TX [Config0] + I2C Go (READ, linkRx=1, ieob=1). */
	IOQcomGpiTre txTres[2];
	uint32_t n = 0u;
	if (!fCfgSent) {
		rc = buildConfig0TreLocked(&txTres[n++]);
		if (rc != kIOReturnSuccess) {
			(void)fDma->resetChannels();
			fCfgSent = false;
			return rc;
		}
	}

	IOQcomGpiI2cGo go;
	memset(&go, 0, sizeof(go));
	go.flags     = stretch ? (uint8_t)kIOQcomGeniI2cFlagStretch : 0u;
	go.slaveAddr = addr7;
	go.opcode    = (uint8_t)kIOQcomGpiI2cOpRead;
	go.rxLength  = rxLen;

	IOQcomGpiTreFlags goFl;
	memset(&goFl, 0, sizeof(goFl));
	goFl.linkRx = true;
	goFl.ieob   = true;
	rc = ioQcomGpiEncodeI2cGo(go, goFl, &txTres[n++]);
	if (rc != kIOReturnSuccess) {
		(void)fDma->resetChannels();
		fCfgSent = false;
		return rc;
	}

	rc = fDma->submitTxTres(txTres, n);
	if (rc != kIOReturnSuccess) {
		(void)fDma->resetChannels();
		fCfgSent = false;
		return rc;
	}
	fCfgSent = true;

	bool gotRx = false;
	bool gotTx = false;
	for (uint32_t i = 0; i < kIOQcomGeniI2cMaxEvPerXfer && !(gotRx && gotTx); ++i) {
		uint32_t waitUs = gotRx ? kIOQcomGeniI2cDrainTimeoutUs : kIOQcomGeniI2cXferTimeoutUs;
		IOQcomGpiDecodedEvent ev;
		IOReturn prc = fDma->pollEvent(&ev, waitUs);
		if (prc != kIOReturnSuccess) {
			if (gotRx) {
				/* RX DMA completed cleanly; companion TX EOB absent. */
				rc = kIOReturnSuccess;
				break;
			}
			rc = prc;
			break;
		}
		IOReturn errRc = decodeEventError(ev);
		if (errRc != kIOReturnSuccess) {
			rc = errRc;
			break;
		}
		if (ev.type == kIOQcomGpiEvXferComplete) {
			if (ev.chid == 1u) gotRx = true;
			else if (ev.chid == 0u) gotTx = true;
		}
	}
	if (rc == kIOReturnSuccess && !gotRx) rc = kIOReturnTimeout;

	if (rc == kIOReturnSuccess) {
		rc = fDma->readDataBuffer(rx, rxLen);
	}
	if (rc != kIOReturnSuccess) {
		if (rc == kIOReturnTimeout) fTimeoutCount++;
		else if (rc == kIOReturnNotResponding) fNackCount++;
		(void)fDma->resetChannels();
		fRecoveryCount++;
		fCfgSent = false;
	} else {
		fRxCount++;
	}
	return rc;
}

IOReturn
IOQcomGeniI2C::writeBytes(uint8_t addr7, const uint8_t *tx, uint32_t txLen, bool stretch)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	IOReturn rc = writeLocked(addr7, tx, txLen, stretch);
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGeniI2C::readBytes(uint8_t addr7, uint8_t *rx, uint32_t rxLen, bool stretch)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	IOReturn rc = readLocked(addr7, rx, rxLen, stretch);
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGeniI2C::transfer(uint8_t addr7, const uint8_t *tx, uint32_t txLen,
    uint8_t *rx, uint32_t rxLen)
{
	if (txLen == 0u && rxLen == 0u) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	IOReturn rc = kIOReturnSuccess;
	if (txLen > 0u) {
		rc = writeLocked(addr7, tx, txLen, rxLen > 0u);
	}
	if (rc == kIOReturnSuccess && rxLen > 0u) {
		rc = readLocked(addr7, rx, rxLen, false);
	}
	IOLockUnlock(fLock);
	return rc;
}

IOReturn
IOQcomGeniI2C::recoverBus(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fSessionOpen) {
		IOLockUnlock(fLock);
		return kIOReturnNotOpen;
	}
	if (fFifoMode) {
		fRecoveryCount++;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	if (!fDma || !fDmaOpen) {
		IOLockUnlock(fLock);
		return kIOReturnNotOpen;
	}
	IOReturn rc = fDma->resetChannels();
	fRecoveryCount++;
	fCfgSent = false;
	IOLockUnlock(fLock);
	return rc;
}

void
IOQcomGeniI2C::copyStats(IOQcomGeniI2cStats *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->txCount       = fTxCount;
	out->rxCount       = fRxCount;
	out->recoveryCount = fRecoveryCount;
	out->timeoutCount  = fTimeoutCount;
	out->nackCount     = fNackCount;
	out->sessionOpen   = fSessionOpen;
}

IOReturn
IOQcomGeniI2C::probeS3618Touch(IOQcomGeniI2cProbeReport *out)
{
	IOQcomGeniI2cProbeReport rep;
	memset(&rep, 0, sizeof(rep));
	strlcpy(rep.part, "none", sizeof(rep.part));

	uint32_t txBefore = fTxCount;
	uint32_t rxBefore = fRxCount;

	IOReturn rc = openSession(&rep.session);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET GENI-I2C: planID=Q3G3 phase=probe-open result=%d wrap=%u se=%u\n",
		    rc, fWrapperId, fSeId);
		if (out) *out = rep;
		return rc;
	}
	SWEET_LOG_INFO(
	    "SWEET GENI-I2C: planID=Q3G3 phase=open result=0 wrap=%#x se-proto=%u fifo-dis=%u cb=%u smr=%u,%u\n",
	    rep.session.wrapVer, rep.session.seProto, rep.session.fifoDisable,
	    rep.session.smmuCb, rep.session.smmuSmr, rep.session.smmuSmrSe);
	sweet_log_flush_now();
	IOSleep(50);

	uint8_t hdr[4] = { 0, 0, 0, 0 };
	uint8_t body[264];
	memset(body, 0, sizeof(body));
	const char *stage = "drain-hdr";

	do {
		/* 1) Drain any unsolicited power-on IDENTIFY report (0x10) so buffer is clean. */
		rc = readBytes(0x20u, hdr, 4u, false);
		if (rc != kIOReturnSuccess) break;
		if (hdr[0] == 0xa5u && hdr[1] != 0x00u) {
			uint32_t preLen = (uint32_t)i2cLe16(hdr + 2);
			if (preLen > 0u && preLen <= 256u) {
				stage = "drain-body";
				rc = readBytes(0x20u, body, preLen + 7u, false);
				if (rc != kIOReturnSuccess) break;
			}
		}

		/* 2) Execute explicit TouchComm v1 CMD_IDENTIFY (0x02) Write + Read round-trip. */
		stage = "write-id";
		const uint8_t identifyCmd[3] = { 0x02u, 0x00u, 0x00u };
		rc = writeBytes(0x20u, identifyCmd, 3u, false);
		if (rc != kIOReturnSuccess) break;

		stage = "poll-hdr";
		uint32_t payloadLen = 0u;
		bool gotHdr = false;
		for (uint32_t tries = 0; tries < 15u; ++tries) {
			IOSleep(10);
			rc = readBytes(0x20u, hdr, 4u, false);
			if (rc != kIOReturnSuccess) break;
			if (hdr[0] == 0xa5u && (hdr[1] == 0x01u || hdr[1] == 0x10u)) {
				payloadLen = (uint32_t)i2cLe16(hdr + 2);
				gotHdr = true;
				break;
			}
			if (hdr[0] == 0xa5u && hdr[1] != 0x00u) {
				uint32_t skipLen = (uint32_t)i2cLe16(hdr + 2);
				if (skipLen > 0u && skipLen <= 256u) {
					rc = readBytes(0x20u, body, skipLen + 7u, false);
					if (rc != kIOReturnSuccess) break;
				}
			}
		}
		if (rc != kIOReturnSuccess) break;
		if (!gotHdr || payloadLen < 24u || payloadLen > 256u) {
			rc = kIOReturnIOError;
			break;
		}

		/* 3) Continued read: [0xa5, 0x03, payload[0..len-1], 0x5a, ...]. */
		stage = "read-body";
		memset(body, 0, sizeof(body));
		rc = readBytes(0x20u, body, payloadLen + 7u, false);
		if (rc != kIOReturnSuccess) break;
		if (body[0] != 0xa5u || body[1] != 0x03u || body[payloadLen + 2u] != 0x5au) {
			stage = "bad-body";
			rc = kIOReturnIOError;
			break;
		}
		stage = "ok";

		const uint8_t *pl = body + 2;
		rep.proto    = pl[0];
		rep.mode     = pl[1];
		rep.build    = i2cLe32(pl + 18);
		rep.maxWrite = i2cLe16(pl + 22);
		memcpy(rep.part, pl + 2, 16u);
		rep.part[16] = '\0';
		for (uint32_t i = 0; i < 16u; ++i) {
			if (rep.part[i] && ((uint8_t)rep.part[i] < 0x20u || (uint8_t)rep.part[i] > 0x7eu)) {
				rep.part[i] = '?';
			}
		}
	} while (false);

	/* 4) ALWAYS close session: tear down GPII 1 + SMMU + clocks & restore gpio55/56. */
	IOReturn closeRc = closeSession(&rep.clocksRestored, &rep.pinsRestored);
	rep.txCount = fTxCount - txBefore;
	rep.rxCount = fRxCount - rxBefore;

	if (rc == kIOReturnSuccess && closeRc == kIOReturnSuccess &&
	    rep.mode == 1u && rep.txCount >= 1u && rep.rxCount >= 2u &&
	    rep.clocksRestored && rep.pinsRestored) {
		rep.passed = true;
	}
	IOReturn finalRc = (rc != kIOReturnSuccess) ? rc : closeRc;
	if (finalRc == kIOReturnSuccess && !rep.passed) finalRc = kIOReturnIOError;

	if (finalRc != kIOReturnSuccess) {
		SWEET_LOG_WARN(
		    "SWEET GENI-I2C: planID=Q3G3 phase=probe-diag stage=%s rc=%d close=%d hdr=%02x%02x%02x%02x body=%02x%02x\n",
		    stage, rc, closeRc, hdr[0], hdr[1], hdr[2], hdr[3], body[0], body[1]);
	}
	SWEET_LOG_INFO(
	    "SWEET GENI-I2C: planID=Q3G3 phase=probe result=%d addr=0x20 wrap=%#x proto=%u tx=%u rx=%u mode=%u part=\"%s\" build=%u maxw=%u clk=%u pin=%u\n",
	    finalRc, rep.session.wrapVer, rep.proto, rep.txCount, rep.rxCount,
	    rep.mode, rep.part, rep.build, rep.maxWrite,
	    rep.clocksRestored ? 1u : 0u, rep.pinsRestored ? 1u : 0u);

	if (out) *out = rep;
	return finalRc;
}

/* ---- Power Plane ---- */

bool
IOQcomGeniI2C::probePowerParent(char *nameBuf, unsigned nameSize) const
{
	if (nameBuf && nameSize) nameBuf[0] = '\0';
	IORegistryEntry *parent = getParentEntry(gIOPowerPlane);
	if (!parent) return false;
	const char *pname = parent->getName();
	if (nameBuf && nameSize) {
		strlcpy(nameBuf, pname ? pname : "unknown", nameSize);
	}
	if (pname && strcmp(pname, "IOPMrootDomain") == 0) return true;
	IORegistryEntry *grand = parent->getParentEntry(gIOPowerPlane);
	if (grand) {
		const char *gname = grand->getName();
		if (gname && strcmp(gname, "IOPMrootDomain") == 0) return true;
	}
	return false;
}

void
IOQcomGeniI2C::fillPowerPlaneState(IOQcomGeniI2cPowerPlaneState *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = (uint32_t)kIOQcomGeniI2cPowerStateCount;
	out->currentState       = fPmCurrentState;
	out->onCallbacks        = fPmOnCallbacks;
	out->refusedTransitions = fPmRefusedTransitions;
	out->lastRefusal        = fPmLastRefusal;
	out->pmInitialized      = fPmInitialized;
	out->joinedTree         = fPmJoined;
	out->registeredDriver   = fPmRegistered;
	out->offSupported       = false;
	out->registryConnected  = fPmRegistered && probePowerParent(out->parentName, sizeof(out->parentName));
	if (!out->parentName[0]) strlcpy(out->parentName, "none", sizeof(out->parentName));
}

bool
IOQcomGeniI2C::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) return false;

	IOLockLock(fPmLock);
	fPmProvider = provider;
	if (fPmStopping) { IOLockUnlock(fPmLock); return false; }
	if (fPmAttachState == kIOQcomGeniI2cPmAttached && fPmRegistered) { IOLockUnlock(fPmLock); return true; }
	fPmAttachState = kIOQcomGeniI2cPmDeferred;
	IOLockUnlock(fPmLock);

	IOService *pmParent = NULL;
	if (provider && provider->inPlane(gIOPowerPlane)) {
		pmParent = provider;
	} else {
		pmParent = getPMRootDomain();
	}
	if (!pmParent) return false;

	PMinit();
	IOLockLock(fPmLock);
	fPmInitialized = true;
	IOLockUnlock(fPmLock);

	pmParent->joinPMtree(this);
	IOLockLock(fPmLock);
	fPmJoined = true;
	IOLockUnlock(fPmLock);

	IOReturn r = registerPowerDriver(this, kIOQcomGeniI2cPowerStates, kIOQcomGeniI2cPowerStateCount);
	if (r != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomGeniI2cPmFailed;
		fPmLastRefusal = r;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockLock(fPmLock);
	fPmRegistered = true;
	fPmAttachState = kIOQcomGeniI2cPmAttached;
	fPmCurrentState = (uint32_t)kIOQcomGeniI2cPowerStateOn;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomGeniI2C::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = !fPmStopping && fPmAttachState == kIOQcomGeniI2cPmDeferred && !fPmRegistered;
	IOService *prov = fPmProvider;
	IOLockUnlock(fPmLock);
	return need ? attachPowerPlane(prov) : false;
}

void
IOQcomGeniI2C::detachPowerPlane(void)
{
	bool needStop = false;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmStopping = true;
		needStop = fPmInitialized || fPmJoined || fPmRegistered;
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomGeniI2cPmStopped;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
}

IOReturn
IOQcomGeniI2C::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || !fPmRegistered) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnNotReady;
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kIOQcomGeniI2cPowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomGeniI2cPowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomGeniI2cPowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomGeniI2C::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomGeniI2cPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomGeniI2cPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomGeniI2C::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomGeniI2cPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomGeniI2cPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomGeniI2C::copyPowerPlaneState(IOQcomGeniI2cPowerPlaneState *out)
{
	if (!out) return kIOReturnBadArgument;
	(void)retryPowerPlaneAttach();
	if (!fPmLock) {
		fillPowerPlaneState(out);
		return kIOReturnSuccess;
	}
	IOLockLock(fPmLock);
	fillPowerPlaneState(out);
	IOLockUnlock(fPmLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGeniI2C::requestPowerPlaneTransition(unsigned long targetState, IOQcomGeniI2cPowerPlaneState *out)
{
	(void)retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return rc;
}

void
IOQcomGeniI2C::shutdown(void)
{
	detachClients();
	IOSimpleLock *glock = __atomic_load_n(&sGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		for (uint32_t i = 0; i < kIOQcomGeniI2cMaxControllers; ++i) {
			if (sControllers[i] == this) sControllers[i] = NULL;
		}
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady = false;
		if (fSessionOpen || fClocksHeld || fDmaOpen || fPinsActive || fSeBase) {
			(void)closeLocked(NULL, NULL);
		}
		IOLockUnlock(fLock);
	}
	detachPowerPlane();
}

void
IOQcomGeniI2C::releaseResources(void)
{
	fifoTeardownIrqLocked();
	if (fLock) { IOLockFree(fLock); fLock = NULL; }
	if (fPmLock) { IOLockFree(fPmLock); fPmLock = NULL; }
}

bool
IOQcomGeniI2C::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomGeniI2C::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomGeniI2C::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
