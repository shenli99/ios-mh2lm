/*
 * Qualcomm SM8150 Power Domain Controller (PDC) single-writer IOKit driver.
 *
 * Owns 0x0b220000 (size 0x400) exclusively:
 *   - 0 writes at start(); snapshots arrival bank state read-only
 *   - Exclusive per-pin claim/release with reserved secure-pin refusal
 *   - Bounded readback verification on IRQ_ENABLE_BANK and IRQ_i_CFG stores
 *   - Attached to gIOPowerPlane under IOPMrootDomain (refuses unsolicited OFF)
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomPDC.h"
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

/* Verbatim SM8150 PDC pin -> GIC SPI table (vendor pdc-sm8150.c). */
static const uint16_t kSm8150PdcSpi[kIOQcomPdcPinCount] = {
	/*   0..  9 */ 512, 513, 514, 515, 516, 517, 518, 519, 520, 521,
	/*  10.. 19 */ 522, 523, 524, 525, 526, 527, 528, 529, 530, 531,
	/*  20.. 29 */ 532, 533, 534, 535, 536, 537, 538, 539, 540, 541,
	/*  30.. 39 */ 542, 543, 544, 545, 546, 547, 548, 549, 550, 551,
	/*  40.. 49 */ 552, 553, 554, 555, 556, 557, 558, 559, 560, 561,
	/*  50.. 59 */ 562, 563, 564, 565, 566, 567, 568, 569, 570, 571,
	/*  60.. 69 */ 572, 573, 574, 575, 576, 577, 578, 579, 580, 581,
	/*  70.. 79 */ 582, 583, 584, 585, 586, 587, 588, 589, 590, 591,
	/*  80.. 89 */ 592, 593, 594, 595, 596, 597, 598, 599, 600, 601,
	/*  90.. 99 */ 602, 603, 604, 605, 641, 642, 643, 644, 645, 646,
	/* 100..109 */ 647, 648, 649, 650, 651, 652, 653, 654, 655, 656,
	/* 110..119 */ 657, 658, 659, 660, 661, 662, 663, 664, 665, 666,
	/* 120..125 */ 667, 668, 669, 670, 671,  95,
};

/* P3: Verbatim SM8150 TLMM GPIO -> PDC pin wakeup table (vendor pdc-sm8150.c).
 * Note: GPIOs 39/51/88/144 use primary pins 118/116/117/115 so every wakeup
 * GPIO resolves unambiguously 1:1. */
struct Sm8150PdcGpioEntry {
	uint16_t gpio;
	uint8_t  pin;
};

static const Sm8150PdcGpioEntry kSm8150PdcGpioTable[] = {
	{   3,  31 }, {   5,  32 }, {   8,  33 }, {   9,  34 }, {  10, 100 },
	{  12, 104 }, {  24,  37 }, {  26,  38 }, {  27,  41 }, {  28,  42 },
	{  30,  39 }, {  36,  43 }, {  37,  44 }, {  38,  30 }, {  39, 118 },
	{  41,  47 }, {  42,  48 }, {  46,  50 }, {  47,  49 }, {  48,  51 },
	{  49,  53 }, {  50,  52 }, {  51, 116 }, {  53,  54 }, {  54,  55 },
	{  55,  56 }, {  56,  57 }, {  58,  58 }, {  60,  60 }, {  61,  61 },
	{  68,  62 }, {  70,  63 }, {  76,  71 }, {  77,  66 }, {  81,  64 },
	{  83,  65 }, {  86,  67 }, {  87,  84 }, {  88, 117 }, {  90,  69 },
	{  91,  70 }, {  93,  75 }, {  95,  72 }, {  96,  73 }, {  97,  74 },
	{ 101,  40 }, { 103,  77 }, { 104,  78 }, { 108,  79 }, { 112,  80 },
	{ 113,  81 }, { 114,  82 }, { 117,  85 }, { 118, 101 }, { 119,  87 },
	{ 120,  88 }, { 121,  89 }, { 122,  90 }, { 123,  91 }, { 124,  92 },
	{ 125,  93 }, { 129,  94 }, { 132, 105 }, { 133,  83 }, { 134,  36 },
	{ 136,  97 }, { 142, 103 }, { 144, 115 }, { 147, 102 }, { 150, 107 },
	{ 152, 108 }, { 153, 109 },
};
static constexpr uint32_t kSm8150PdcGpioTableCount =
    (uint32_t)(sizeof(kSm8150PdcGpioTable) / sizeof(kSm8150PdcGpioTable[0]));

enum : unsigned long {
	kIOQcomPdcPowerStateOff   = 0,
	kIOQcomPdcPowerStateOn    = 1,
	kIOQcomPdcPowerStateCount = 2
};

static IOPMPowerState kIOQcomPdcPowerStates[kIOQcomPdcPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

class IOQcomPDCDevice : public IOService {
	OSDeclareDefaultStructors(IOQcomPDCDevice);
};
OSDefineMetaClassAndStructors(IOQcomPDCDevice, IOService);

OSDefineMetaClassAndStructors(IOQcomPDC, IOService);

static IOQcomPDC *gPdcController;
static IOSimpleLock *gPdcGlobalLock;

static IOSimpleLock *
pdcGlobalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gPdcGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gPdcGlobalLock, &expected, fresh,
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
pdcMapMMIO(vm_offset_t pa, vm_size_t size)
{
	return ml_io_map_unmappable(pa, size, VM_WIMG_IO);
}

static void
pdcUnmapMMIO(vm_offset_t addr, vm_size_t size)
{
	ml_io_unmap(trunc_page(addr), round_page(size + (addr & PAGE_MASK)));
}

static uint32_t
pdcRead32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
pdcWrite32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

uint32_t
IOQcomPDC::readRegister(uint32_t off) const
{
	return pdcRead32(fBase, off);
}

void
IOQcomPDC::writeRegister(uint32_t off, uint32_t value)
{
	pdcWrite32(fBase, off, value);
	fWriteCount++;
}

bool
IOQcomPDC::lookupPinForSpi(uint32_t spi, uint32_t *pinOut)
{
	if (!pinOut) return false;
	for (uint32_t pin = 0; pin < kIOQcomPdcPinCount; ++pin) {
		if ((uint32_t)kSm8150PdcSpi[pin] == spi) {
			*pinOut = pin;
			return true;
		}
	}
	return false;
}

bool
IOQcomPDC::lookupSpiForPin(uint32_t pin, uint32_t *spiOut)
{
	if (!spiOut || pin >= kIOQcomPdcPinCount) return false;
	*spiOut = (uint32_t)kSm8150PdcSpi[pin];
	return true;
}

bool
IOQcomPDC::lookupPinForGpio(uint32_t gpio, uint32_t *pinOut, uint32_t *spiOut)
{
	if (!pinOut) return false;
	for (uint32_t i = 0; i < kSm8150PdcGpioTableCount; ++i) {
		if ((uint32_t)kSm8150PdcGpioTable[i].gpio == gpio) {
			uint32_t pin = (uint32_t)kSm8150PdcGpioTable[i].pin;
			if (isPinReserved(pin)) return false;
			*pinOut = pin;
			if (spiOut) *spiOut = (uint32_t)kSm8150PdcSpi[pin];
			return true;
		}
	}
	return false;
}

bool
IOQcomPDC::lookupGpioForPin(uint32_t pin, uint32_t *gpioOut)
{
	if (!gpioOut || pin >= kIOQcomPdcPinCount) return false;
	for (uint32_t i = 0; i < kSm8150PdcGpioTableCount; ++i) {
		if ((uint32_t)kSm8150PdcGpioTable[i].pin == pin) {
			*gpioOut = (uint32_t)kSm8150PdcGpioTable[i].gpio;
			return true;
		}
	}
	return false;
}

uint32_t
IOQcomPDC::wakeupGpioCount(void)
{
	return kSm8150PdcGpioTableCount;
}

bool
IOQcomPDC::isPinReserved(uint32_t pin)
{
	if (pin >= kIOQcomPdcPinCount) return true;
	/* Reserve TZ/secure/watchdog/XPU/VMIDMT/NC/AOSS-MPU lines from HLOS claims. */
	switch (pin) {
	case 2u:  /* ee1_apps_trustzone_spmi_periph_irq */
	case 3u:  /* secure_wdog_expired */
	case 4u:  /* secure_wdog_bark_irq */
	case 5u:  /* aop_wdog_expired_irq */
	case 13u: /* xpu_irq_summary */
	case 15u: /* vmidmt_irq_summary */
	case 17u: /* not-connected */
	case 18u: /* aoss_pmic_arb_mpu_xpu_summary_irq */
		return true;
	default:
		return false;
	}
}

bool
IOQcomPDC::isValidTrigger(uint32_t trigger)
{
	return trigger == kIOQcomPdcLevelLow ||
	       trigger == kIOQcomPdcEdgeFalling ||
	       trigger == kIOQcomPdcLevelHigh ||
	       trigger == kIOQcomPdcEdgeRising ||
	       trigger == kIOQcomPdcEdgeDual;
}

IOQcomPDC *
IOQcomPDC::copyController(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gPdcGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomPDC *ctrl = gPdcController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
}

bool
IOQcomPDC::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fBase = 0;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fNextToken = 0;
	fWriteCount = 0;
	fPmAttachState = kIOQcomPdcPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomPdcPowerStateOn;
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
	memset(fSlots, 0, sizeof(fSlots));
	return true;
}

bool
IOQcomPDC::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	fLock = IOSimpleLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = pdcGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* Single hardware owner: refuse a competing instance before mapping MMIO. */
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gPdcController != NULL);
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET PDC: planID=P1P2 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	vm_offset_t mapPa = kIOQcomPdcPa;
	vm_size_t mapSize = kIOQcomPdcSize;
#if defined(KERNEL)
	if (IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0)) {
		uint64_t pa = (uint64_t)mem->getPhysicalAddress();
		uint64_t sz = (uint64_t)mem->getLength();
		if (pa != kIOQcomPdcPa || sz < kIOQcomPdcSize) {
			SWEET_LOG_ERROR("SWEET PDC: planID=P1P2 phase=start result=%d detail=invalid-adt-reg pa=%#llx sz=%#llx\n",
			    kIOReturnBadArgument, (unsigned long long)pa, (unsigned long long)sz);
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
		mapPa = (vm_offset_t)pa;
		mapSize = (vm_size_t)sz;
	}
#endif
	fBase = pdcMapMMIO(mapPa, mapSize);
	if (!fBase) {
		SWEET_LOG_ERROR("SWEET PDC: planID=P1P2 phase=start result=%d detail=map-failed pa=%#x\n",
		    kIOReturnNoMemory, (unsigned)kIOQcomPdcPa);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* Read-only arrival snapshot (0 writes at start). */
	uint32_t banks[kIOQcomPdcBankCount] = {};
	uint32_t enabledCount = 0;
	for (uint32_t b = 0; b < kIOQcomPdcBankCount; ++b) {
		banks[b] = readRegister(kIOQcomPdcEnableBankOff + b * 4u);
		uint32_t bits = (b == 3u) ? (kIOQcomPdcPinCount - 96u) : 32u;
		for (uint32_t bit = 0; bit < bits; ++bit) {
			if ((banks[b] >> bit) & 1u) enabledCount++;
		}
	}

	IOInterruptState fSaved = IOSimpleLockLockDisableInterrupt(fLock);
	fReady = true;
	fStopping = false;
	IOSimpleLockUnlockEnableInterrupt(fLock, fSaved);

	(void)attachPowerPlane(provider);

	/* Ready-before-publish: expose singleton ONLY after MMIO map and fReady = true. */
	saved = IOSimpleLockLockDisableInterrupt(glock);
	taken = (gPdcController != NULL);
	if (!taken) {
		gPdcController = this;
	}
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		fSaved = IOSimpleLockLockDisableInterrupt(fLock);
		fReady = false;
		IOSimpleLockUnlockEnableInterrupt(fLock, fSaved);
		SWEET_LOG_WARN("SWEET PDC: planID=P1P2 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOQcomPdcPowerPlaneState pm = {};
	fillPowerPlaneState(&pm);
	SWEET_LOG_INFO("SWEET PDC: planID=P1P2 phase=start result=0 base=%#x pins=%u banks=%#x,%#x,%#x,%#x enabled=%u reg-conn=%u parent=%s writes=0\n",
	    (unsigned)kIOQcomPdcPa, (unsigned)kIOQcomPdcPinCount,
	    banks[0], banks[1], banks[2], banks[3], enabledCount,
	    pm.registryConnected ? 1u : 0u, pm.parentName[0] ? pm.parentName : "none");

	provider->setProperty("SweetPdcReady", true);
	setProperty("IOQcomPdcPinCount", (unsigned long long)kIOQcomPdcPinCount, 32);
	registerService();
	return true;
}

IOReturn
IOQcomPDC::setEnableLocked(uint32_t pin, bool enable)
{
	uint32_t bankIdx = pin / 32u;
	uint32_t mask = 1u << (pin % 32u);
	uint32_t off = kIOQcomPdcEnableBankOff + bankIdx * 4u;
	uint32_t cur = readRegister(off);
	uint32_t want = enable ? (cur | mask) : (cur & ~mask);
	writeRegister(off, want);

	for (uint32_t i = 0; i < kIOQcomPdcReadbackTries; ++i) {
		uint32_t rb = readRegister(off);
		if (((rb & mask) != 0) == enable) {
			fSlots[pin].enabled = enable;
			return kIOReturnSuccess;
		}
		delay(5);
	}
	return kIOReturnIOError;
}

IOReturn
IOQcomPDC::claimPin(uint32_t pin, const char *owner, uint64_t *tokenOut)
{
	if (!tokenOut || !owner || !owner[0]) return kIOReturnBadArgument;
	*tokenOut = 0;
	if (pin >= kIOQcomPdcPinCount) return kIOReturnBadArgument;
	if (isPinReserved(pin)) return kIOReturnNotPermitted;
	if (!fLock) return kIOReturnNotReady;

	(void)retryPowerPlaneAttach();

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	if (fSlots[pin].claimed) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnBusy;
	}
	uint64_t token = ++fNextToken;
	if (token == 0) token = ++fNextToken;
	uint32_t bank = readRegister(kIOQcomPdcEnableBankOff + (pin / 32u) * 4u);
	fSlots[pin].claimed = true;
	fSlots[pin].enabled = ((bank >> (pin % 32u)) & 1u) != 0;
	fSlots[pin].triggerSet = false;
	fSlots[pin].trigger = readRegister(kIOQcomPdcCfgBaseOff + pin * 4u) & 7u;
	fSlots[pin].token = token;
	fSlots[pin].owner = owner;
	uint32_t cfg = fSlots[pin].trigger;
	bool en = fSlots[pin].enabled;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);

	*tokenOut = token;
	SWEET_LOG_INFO("SWEET PDC: planID=P1P2 phase=claim pin=%u spi=%u owner=%s cfg=%#x enabled=%u\n",
	    pin, (unsigned)kSm8150PdcSpi[pin], owner, cfg, en ? 1u : 0u);
	return kIOReturnSuccess;
}

IOReturn
IOQcomPDC::claimSpi(uint32_t spi, const char *owner, uint32_t *pinOut, uint64_t *tokenOut)
{
	if (!pinOut || !tokenOut) return kIOReturnBadArgument;
	*pinOut = 0;
	*tokenOut = 0;
	uint32_t pin = 0;
	if (!lookupPinForSpi(spi, &pin)) return kIOReturnNotFound;
	IOReturn rc = claimPin(pin, owner, tokenOut);
	if (rc == kIOReturnSuccess) *pinOut = pin;
	return rc;
}

IOReturn
IOQcomPDC::claimGpioWake(uint32_t gpio, const char *owner, uint32_t *pinOut, uint64_t *tokenOut)
{
	if (!pinOut || !tokenOut) return kIOReturnBadArgument;
	*pinOut = 0;
	*tokenOut = 0;
	uint32_t pin = 0;
	if (!lookupPinForGpio(gpio, &pin, NULL)) return kIOReturnUnsupported;
	IOReturn rc = claimPin(pin, owner, tokenOut);
	if (rc == kIOReturnSuccess) *pinOut = pin;
	return rc;
}

IOReturn
IOQcomPDC::setWakeEnabled(uint32_t pin, uint64_t token, bool enable)
{
	return enable ? enablePin(pin, token) : disablePin(pin, token);
}

IOReturn
IOQcomPDC::releasePin(uint32_t pin, uint64_t token)
{
	if (pin >= kIOQcomPdcPinCount || !token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fSlots[pin].claimed || fSlots[pin].token != token) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	IOReturn disableRc = kIOReturnSuccess;
	if (fBase && fSlots[pin].enabled) {
		disableRc = setEnableLocked(pin, false);
	}
	fSlots[pin].claimed = false;
	fSlots[pin].enabled = false;
	fSlots[pin].triggerSet = false;
	fSlots[pin].token = 0;
	fSlots[pin].owner = NULL;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return disableRc;
}

IOReturn
IOQcomPDC::enablePin(uint32_t pin, uint64_t token)
{
	if (pin >= kIOQcomPdcPinCount || !token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	if (!fSlots[pin].claimed || fSlots[pin].token != token) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	IOReturn rc = setEnableLocked(pin, true);
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return rc;
}

IOReturn
IOQcomPDC::disablePin(uint32_t pin, uint64_t token)
{
	if (pin >= kIOQcomPdcPinCount || !token) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	if (!fSlots[pin].claimed || fSlots[pin].token != token) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	IOReturn rc = setEnableLocked(pin, false);
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return rc;
}

IOReturn
IOQcomPDC::setPinTrigger(uint32_t pin, uint64_t token, uint32_t trigger)
{
	if (pin >= kIOQcomPdcPinCount || !token || !isValidTrigger(trigger)) {
		return kIOReturnBadArgument;
	}
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	if (!fSlots[pin].claimed || fSlots[pin].token != token) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotPermitted;
	}
	uint32_t off = kIOQcomPdcCfgBaseOff + pin * 4u;
	writeRegister(off, trigger);
	IOReturn rc = kIOReturnIOError;
	for (uint32_t i = 0; i < kIOQcomPdcReadbackTries; ++i) {
		if ((readRegister(off) & 7u) == trigger) {
			fSlots[pin].trigger = trigger;
			fSlots[pin].triggerSet = true;
			rc = kIOReturnSuccess;
			break;
		}
		delay(5);
	}
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return rc;
}

IOReturn
IOQcomPDC::queryPin(uint32_t pin, IOQcomPdcPinState *out)
{
	if (!out || pin >= kIOQcomPdcPinCount) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	uint32_t bank = readRegister(kIOQcomPdcEnableBankOff + (pin / 32u) * 4u);
	uint32_t cfg = readRegister(kIOQcomPdcCfgBaseOff + pin * 4u);
	out->pin = pin;
	out->spi = (uint32_t)kSm8150PdcSpi[pin];
	out->bankValue = bank;
	out->config = cfg;
	out->claimed = fSlots[pin].claimed;
	out->reserved = isPinReserved(pin);
	out->enabled = ((bank >> (pin % 32u)) & 1u) != 0;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomPDC::copySnapshot(IOQcomPdcSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
	if (!fReady || fStopping || !fBase) {
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
		return kIOReturnNotReady;
	}
	for (uint32_t b = 0; b < kIOQcomPdcBankCount; ++b) {
		out->banks[b] = readRegister(kIOQcomPdcEnableBankOff + b * 4u);
		uint32_t bits = (b == 3u) ? (kIOQcomPdcPinCount - 96u) : 32u;
		for (uint32_t bit = 0; bit < bits; ++bit) {
			if ((out->banks[b] >> bit) & 1u) out->enabledCount++;
		}
	}
	for (uint32_t pin = 0; pin < kIOQcomPdcPinCount; ++pin) {
		if (fSlots[pin].claimed) out->claimedCount++;
	}
	out->writeCount = fWriteCount;
	out->ready = true;
	IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	return kIOReturnSuccess;
}

IOReturn
IOQcomPDC::copyWakeSummary(IOQcomPdcWakeSummary *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	IOQcomPdcSnapshot snap;
	IOReturn rc = copySnapshot(&snap);
	if (rc != kIOReturnSuccess) return rc;
	for (uint32_t b = 0; b < kIOQcomPdcBankCount; ++b) {
		out->banks[b] = snap.banks[b];
	}
	out->claimedCount  = snap.claimedCount;
	out->enabledCount  = snap.enabledCount;
	out->writeCount    = snap.writeCount;
	out->gpioWakeCount = kSm8150PdcGpioTableCount;
	out->ready         = snap.ready;
	return kIOReturnSuccess;
}

/* ---- IOKit Power Plane (gIOPowerPlane) ---- */

bool
IOQcomPDC::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	if (fPmRegistered && !fPmStopping) {
		IOLockUnlock(fPmLock);
		return true;
	}
	fPmProvider = provider;
	fPmStopping = false;
	if (!provider || !IOService::getPMRootDomain()) {
		fPmAttachState = kIOQcomPdcPmDeferred;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockUnlock(fPmLock);

	PMinit();
	IOLockLock(fPmLock);
	fPmInitialized = true;
	IOLockUnlock(fPmLock);

	provider->joinPMtree(this);
	IOLockLock(fPmLock);
	fPmJoined = true;
	IOLockUnlock(fPmLock);

	IOReturn rc = registerPowerDriver(this, kIOQcomPdcPowerStates, kIOQcomPdcPowerStateCount);
	if (rc != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomPdcPmFailed;
		fPmLastRefusal = rc;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockLock(fPmLock);
	fPmRegistered = true;
	fPmCurrentState = (uint32_t)kIOQcomPdcPowerStateOn;
	fPmAttachState = kIOQcomPdcPmAttached;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomPDC::retryPowerPlaneAttach(void)
{
	IOService *provider = NULL;
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool canRetry = (fPmAttachState == kIOQcomPdcPmDeferred) && !fPmStopping &&
	                !fPmRegistered && (fPmProvider != NULL);
	if (canRetry) provider = fPmProvider;
	IOLockUnlock(fPmLock);
	if (!canRetry) return false;
	return attachPowerPlane(provider);
}

void
IOQcomPDC::detachPowerPlane(void)
{
	bool needStop = false;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmStopping = true;
		fPmProvider = NULL;
		needStop = fPmInitialized;
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		if (needStop || fPmAttachState != kIOQcomPdcPmDetached)
			fPmAttachState = kIOQcomPdcPmStopped;
		IOLockUnlock(fPmLock);
	} else {
		needStop = fPmInitialized;
		fPmStopping = true;
		fPmProvider = NULL;
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		if (needStop) fPmAttachState = kIOQcomPdcPmStopped;
	}
	if (needStop) PMstop();
}

bool
IOQcomPDC::probePowerParent(char *nameBuf, unsigned nameSize) const
{
	if (nameBuf && nameSize) nameBuf[0] = '\0';
	if (!gIOPowerPlane) return false;
	IORegistryEntry *hop1 = copyParentEntry(gIOPowerPlane);
	if (!hop1) return false;
	IORegistryEntry *hop2 = hop1->copyParentEntry(gIOPowerPlane);
	IORegistryEntry *target = hop2 ? hop2 : hop1;
	IORegistryEntry *root = (IORegistryEntry *)IOService::getPMRootDomain();
	const char *nm = target->getName();
	bool matched = (root && target == root) || (nm && strcmp(nm, "IOPMrootDomain") == 0);
	if (nameBuf && nameSize && nm) snprintf(nameBuf, nameSize, "%s", nm);
	if (hop2) hop2->release();
	hop1->release();
	return matched;
}

void
IOQcomPDC::fillPowerPlaneState(IOQcomPdcPowerPlaneState *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->powerStates = (uint32_t)kIOQcomPdcPowerStateCount;
	out->offSupported = false;
	if (fPmLock) IOLockLock(fPmLock);
	out->attachState = fPmAttachState;
	out->currentState = fPmCurrentState;
	out->pmInitialized = fPmInitialized;
	out->joinedTree = fPmJoined;
	out->registeredDriver = fPmRegistered;
	out->onCallbacks = fPmOnCallbacks;
	out->refusedTransitions = fPmRefusedTransitions;
	out->lastRefusal = fPmLastRefusal;
	bool live = fPmRegistered && !fPmStopping;
	if (fPmLock) IOLockUnlock(fPmLock);
	if (live)
		out->registryConnected = probePowerParent(out->parentName, sizeof(out->parentName));
}

IOReturn
IOQcomPDC::copyPowerPlaneState(IOQcomPdcPowerPlaneState *out)
{
	if (!out) return kIOReturnBadArgument;
	(void)retryPowerPlaneAttach();
	fillPowerPlaneState(out);
	return kIOReturnSuccess;
}

IOReturn
IOQcomPDC::requestPowerPlaneTransition(unsigned long targetState, IOQcomPdcPowerPlaneState *out)
{
	if (out) memset(out, 0, sizeof(*out));
	(void)retryPowerPlaneAttach();
	bool live = false;
	if (fPmLock) {
		IOLockLock(fPmLock);
		live = fPmRegistered && !fPmStopping;
		IOLockUnlock(fPmLock);
	}
	if (!live) {
		fillPowerPlaneState(out);
		return kIOReturnNotReady;
	}
	IOReturn rc = setPowerState(targetState, this);
	fillPowerPlaneState(out);
	return rc;
}

IOReturn
IOQcomPDC::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	if (whatDevice != this) return kIOPMAckImplied;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || !fPmInitialized) {
		IOLockUnlock(fPmLock);
		return kIOPMAckImplied;
	}
	if (powerStateOrdinal == kIOQcomPdcPowerStateOn) {
		fPmCurrentState = (uint32_t)kIOQcomPdcPowerStateOn;
		fPmOnCallbacks++;
		IOLockUnlock(fPmLock);
		return kIOPMAckImplied;
	}
	fPmRefusedTransitions++;
	fPmLastRefusal = kIOReturnUnsupported;
	IOLockUnlock(fPmLock);
	return kIOReturnUnsupported;
}

IOReturn
IOQcomPDC::powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *)
{
	return kIOPMAckImplied;
}

IOReturn
IOQcomPDC::powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *)
{
	return kIOPMAckImplied;
}

/* ---- Shutdown & teardown ---- */

void
IOQcomPDC::shutdown(void)
{
	detachPowerPlane();
	IOSimpleLock *glock = __atomic_load_n(&gPdcGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gPdcController == this) gPdcController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
	if (fLock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fLock);
		fStopping = true;
		fReady = false;
		/* Disable any pins still enabled by HLOS consumers before unmapping. */
		if (fBase) {
			for (uint32_t pin = 0; pin < kIOQcomPdcPinCount; ++pin) {
				if (fSlots[pin].claimed && fSlots[pin].enabled) {
					(void)setEnableLocked(pin, false);
				}
			}
		}
		IOSimpleLockUnlockEnableInterrupt(fLock, saved);
	}
	if (getProvider()) {
		getProvider()->setProperty("SweetPdcReady", false);
	}
}

void
IOQcomPDC::releaseResources(void)
{
	if (fBase) {
		pdcUnmapMMIO(fBase, kIOQcomPdcSize);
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
IOQcomPDC::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomPDC::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomPDC::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

/* ---- C Board Publication & Diagnostic Facade ---- */

extern "C" int
sweet_pdc_start(void)
{
	if (IOQcomPDC *existing = IOQcomPDC::copyController()) {
		existing->release();
		return 0;
	}
	static bool requested;
	if (requested) return 0;
	requested = true;

	IOPlatformExpert *platform = IOService::getPlatform();
	if (!platform) return -1;

	IOQcomPDCDevice *nub = new IOQcomPDCDevice;
	if (!nub) return -1;
	if (!nub->init() || !nub->attach(platform)) {
		nub->release();
		return -1;
	}
	nub->setName("mh2lm-pdc");
	nub->registerService(kIOServiceSynchronous);
	bool ready = nub->getProperty("SweetPdcReady") == kOSBooleanTrue;
	if (!ready) {
		SWEET_LOG_ERROR("SWEET PDC: IOService matching/start failed\n");
		(void)nub->terminate(kIOServiceSynchronous);
	}
	nub->release();
	return ready ? 0 : -1;
}

extern "C" int
sweet_pdc_query_spi(uint32_t spi, uint32_t *pin_out, uint32_t *bank_out,
    uint32_t *enabled_out, uint32_t *config_out)
{
	uint32_t pin = 0;
	if (!IOQcomPDC::lookupPinForSpi(spi, &pin)) return -1;
	IOQcomPDC *ctrl = IOQcomPDC::copyController();
	if (!ctrl) return -1;
	IOQcomPdcPinState st = {};
	IOReturn rc = ctrl->queryPin(pin, &st);
	ctrl->release();
	if (rc != kIOReturnSuccess) return -1;
	if (pin_out) *pin_out = st.pin;
	if (bank_out) *bank_out = st.bankValue;
	if (enabled_out) *enabled_out = st.enabled ? 1u : 0u;
	if (config_out) *config_out = st.config;
	return 0;
}

extern "C" int
sweet_pdc_query_gpio(uint32_t gpio, uint32_t *pin_out, uint32_t *spi_out,
    uint32_t *enabled_out, uint32_t *config_out)
{
	uint32_t pin = 0, spi = 0;
	if (!IOQcomPDC::lookupPinForGpio(gpio, &pin, &spi)) return -1;
	IOQcomPDC *ctrl = IOQcomPDC::copyController();
	if (!ctrl) return -1;
	IOQcomPdcPinState st = {};
	IOReturn rc = ctrl->queryPin(pin, &st);
	ctrl->release();
	if (rc != kIOReturnSuccess) return -1;
	if (pin_out) *pin_out = pin;
	if (spi_out) *spi_out = spi;
	if (enabled_out) *enabled_out = st.enabled ? 1u : 0u;
	if (config_out) *config_out = st.config;
	return 0;
}

#else
#include <stdint.h>
extern "C" int sweet_pdc_start(void) { return -1; }
extern "C" int sweet_pdc_query_spi(uint32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return -1; }
extern "C" int sweet_pdc_query_gpio(uint32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return -1; }
#endif /* ARM64_BOARD_CONFIG_MH2LM */
