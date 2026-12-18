/*
 * Qualcomm SM8150 QUPv3 GENI Serial Engine Wrapper driver (Q2).
 *
 * Matches /arm-io/qupv3-N ("qcom,qupv3-geni-se"), publishes IOQcomGeniSEDevice
 * child nubs from its gIODTPlane children, delegates QUPv3_2 clocks to
 * IOQcomQupClock, and provides common GENI SE helpers (incl. selectGsiMode).
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomQUPv3.h"
#include "IOQcomQupClock.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);

enum : unsigned long {
	kIOQcomQupPowerStateOff   = 0,
	kIOQcomQupPowerStateOn    = 1,
	kIOQcomQupPowerStateCount = 2
};

static IOPMPowerState kIOQcomQupPowerStates[kIOQcomQupPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

OSDefineMetaClassAndStructors(IOQcomGeniSEDevice, IOService);
OSDefineMetaClassAndStructors(IOQcomQUPv3, IOService);

static uint32_t
qupWrapRead32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(const volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
qupWrapWrite32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
qupReadU32Prop(const IORegistryEntry *entry, const char *key, uint32_t *out)
{
	if (!entry || !key || !out) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
	if (!data || data->getLength() != sizeof(uint32_t)) return false;
	uint32_t v = 0;
	memcpy(&v, data->getBytesNoCopy(), sizeof(v));
	*out = v;
	return true;
}

static bool
qupReadReg64Pair(const IORegistryEntry *entry, uint64_t *paOut, uint64_t *sizeOut)
{
	if (!entry || !paOut || !sizeOut) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty("reg"));
	if (!data || data->getLength() < 2u * sizeof(uint64_t)) return false;
	uint64_t cells[2] = { 0ULL, 0ULL };
	memcpy(cells, data->getBytesNoCopy(), sizeof(cells));
	*paOut = cells[0];
	*sizeOut = cells[1];
	return true;
}

static bool
qupPropEqualsCString(const IORegistryEntry *entry, const char *key, const char *expected)
{
	if (!entry || !key || !expected) return false;
	OSObject *prop = entry->getProperty(key);
	if (!prop) return false;
	OSString *str = OSDynamicCast(OSString, prop);
	if (str) return str->isEqualTo(expected);
	OSData *data = OSDynamicCast(OSData, prop);
	if (!data || !data->getLength()) return false;
	const char *bytes = (const char *)data->getBytesNoCopy();
	size_t elen = strlen(expected);
	if (data->getLength() < elen) return false;
	if (memcmp(bytes, expected, elen) != 0) return false;
	return (data->getLength() == elen) || (bytes[elen] == '\0');
}

/* ---- IOQcomGeniSEDevice ---- */

bool
IOQcomGeniSEDevice::initWithAdtNode(IOQcomQUPv3 *wrapper, IORegistryEntry *dtNode)
{
	if (!wrapper || !dtNode) return false;
	OSDictionary *props = dtNode->dictionaryWithProperties();
	if (!props) return false;
	bool ok = IOService::init(props);
	props->release();
	if (!ok) return false;

	const char *nodeName = dtNode->getName();
	if (nodeName && nodeName[0]) {
		setName(nodeName);
	}

	fWrapper    = wrapper;
	fDtNode     = dtNode;
	fDtNode->retain();
	fWrapperId  = wrapper->wrapperId();
	fSePhysBase = 0ULL;
	fSePhysSize = 0ULL;
	fSeId       = 0u;
	fClockHz    = 0u;
	fSdaGpio    = 0u;
	fSclGpio    = 0u;
	fPinFunc    = 0u;
	fGpii       = 0u;
	fIrqIndex   = 0u;
	fGpiMode    = false;
	fFifoMode   = false;

	(void)qupReadReg64Pair(dtNode, &fSePhysBase, &fSePhysSize);
	(void)qupReadU32Prop(dtNode, "qcom,se-id", &fSeId);
	(void)qupReadU32Prop(dtNode, "clock-frequency", &fClockHz);
	(void)qupReadU32Prop(dtNode, "qcom,sda-gpio", &fSdaGpio);
	(void)qupReadU32Prop(dtNode, "qcom,scl-gpio", &fSclGpio);
	(void)qupReadU32Prop(dtNode, "qcom,pin-func", &fPinFunc);
	(void)qupReadU32Prop(dtNode, "qcom,gpii", &fGpii);
	(void)qupReadU32Prop(dtNode, "qcom,irq-index", &fIrqIndex);
	fGpiMode = qupPropEqualsCString(dtNode, "qcom,dma-mode", "gpi");
	fFifoMode = qupPropEqualsCString(dtNode, "qcom,dma-mode", "fifo");
	return true;
}

bool
IOQcomGeniSEDevice::compareName(OSString *name, OSString **matched) const
{
	return IODTCompareNubName(this, name, matched);
}

void
IOQcomGeniSEDevice::free(void)
{
	if (fDtNode) {
		fDtNode->release();
		fDtNode = NULL;
	}
	fWrapper = NULL;
	IOService::free();
}

/* ---- IOQcomQUPv3 ---- */

bool
IOQcomQUPv3::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fPlatformProvider = NULL;
	fWrapperId = 0u;
	fWrapPhysBase = 0ULL;
	fWrapPhysSize = 0ULL;
	memset(fChildren, 0, sizeof(fChildren));
	fChildCount = 0u;
	fClockHoldCount = 0u;
	fPmAttachState = kIOQcomQupPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomQupPowerStateOn;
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
IOQcomQUPv3::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t wrapId = 0u;
	if (!qupReadU32Prop(provider, "qcom,wrapper-id", &wrapId)) {
		SWEET_LOG_ERROR("SWEET QUPV3: planID=Q2 phase=start result=%d detail=missing-wrapper-id\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t pa = 0ULL;
	uint64_t sz = 0ULL;
	IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0);
	if (mem) {
		pa = (uint64_t)mem->getPhysicalAddress();
		sz = (uint64_t)mem->getLength();
	} else {
		(void)qupReadReg64Pair(provider, &pa, &sz);
	}
	if (pa == 0ULL || sz < 0x1000ULL) {
		SWEET_LOG_ERROR("SWEET QUPV3: planID=Q2 phase=start result=%d detail=invalid-reg\n",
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

	IOLockLock(fLock);
	fWrapperId = wrapId;
	fPlatformProvider = provider;
	fWrapPhysBase = pa;
	fWrapPhysSize = sz;
	fReady = true;
	IOLockUnlock(fLock);

	attachPowerPlane(provider);
	IOQcomQupPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	uint32_t published = publishAdtChildren(provider);
	registerService();

	/* Strictly 0 MMIO writes & 0 unclocked bus accesses at start(). */
	SWEET_LOG_INFO(
	    "SWEET QUPV3: planID=Q2 phase=start result=0 wrap=%u base=%#llx children=%u reg-conn=%u parent=%s writes=0\n",
	    fWrapperId, (unsigned long long)fWrapPhysBase, published,
	    pmState.registryConnected ? 1u : 0u, pmState.parentName);
	return true;
}

uint32_t
IOQcomQUPv3::publishAdtChildren(IOService *provider)
{
	if (!provider) return 0u;
	OSIterator *iter = provider->getChildIterator(gIODTPlane);
	if (!iter) return 0u;

	uint32_t count = 0u;
	OSObject *obj = NULL;
	while ((obj = iter->getNextObject()) != NULL) {
		if (count >= kIOQcomQupMaxChildren) break;
		IORegistryEntry *dtChild = OSDynamicCast(IORegistryEntry, obj);
		if (!dtChild) continue;

		IOQcomGeniSEDevice *nub = new IOQcomGeniSEDevice;
		if (!nub) continue;
		if (!nub->initWithAdtNode(this, dtChild)) {
			nub->release();
			continue;
		}
		if (!nub->attach(this)) {
			nub->clearWrapper();
			nub->release();
			continue;
		}
		fChildren[count++] = nub;
		nub->registerService();
	}
	iter->release();
	fChildCount = count;
	return count;
}

void
IOQcomQUPv3::detachChildren(void)
{
	for (uint32_t i = 0; i < fChildCount; ++i) {
		IOQcomGeniSEDevice *nub = fChildren[i];
		fChildren[i] = NULL;
		if (nub) {
			nub->clearWrapper();
			nub->detach(this);
			nub->release();
		}
	}
	fChildCount = 0u;
}

IOReturn
IOQcomQUPv3::acquireSeClocks(uint32_t seId, const char *owner)
{
	if (!owner || !owner[0]) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	bool supported = (fWrapperId == 2u && seId == 0u) || (fWrapperId == 0u && seId == 4u);
	if (!supported) {
		IOLockUnlock(fLock);
		return kIOReturnUnsupported;
	}
	uint32_t wrapId = fWrapperId;
	IOLockUnlock(fLock);

	IOQcomQupClock *clk = IOQcomQupClock::copyControllerForWrapper(wrapId);
	if (!clk) return kIOReturnNotReady;
	IOReturn rc = clk->acquireClocks(clk->allClockMask(), owner);
	clk->release();
	if (rc == kIOReturnSuccess) {
		IOLockLock(fLock);
		fClockHoldCount++;
		IOLockUnlock(fLock);
	}
	return rc;
}

IOReturn
IOQcomQUPv3::releaseSeClocks(uint32_t seId, const char *owner, bool *restoredOut)
{
	if (restoredOut) *restoredOut = false;
	if (!owner || !owner[0]) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	bool supported = (fWrapperId == 2u && seId == 0u) || (fWrapperId == 0u && seId == 4u);
	if (!supported) {
		IOLockUnlock(fLock);
		return kIOReturnUnsupported;
	}
	if (fClockHoldCount == 0u) {
		IOLockUnlock(fLock);
		return kIOReturnNotOpen;
	}
	fClockHoldCount--;
	uint32_t wrapId = fWrapperId;
	IOLockUnlock(fLock);

	IOQcomQupClock *clk = IOQcomQupClock::copyControllerForWrapper(wrapId);
	if (!clk) return kIOReturnNotReady;
	uint32_t mask = clk->allClockMask();
	IOQcomQup2ClkSnapshot snap;
	memset(&snap, 0, sizeof(snap));
	IOReturn rc = clk->releaseClocks(mask, owner, &snap);
	clk->release();
	if (restoredOut) {
		*restoredOut = (rc == kIOReturnSuccess && (snap.vote2 & mask) == 0u);
	}
	return rc;
}

IOReturn
IOQcomQUPv3::readWrapperVersion(uint32_t *verOut)
{
	if (!verOut) return kIOReturnBadArgument;
	*verOut = 0u;
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || fClockHoldCount == 0u || !fWrapPhysBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	uint64_t pa = fWrapPhysBase;
	IOLockUnlock(fLock);

	vm_offset_t map = ml_io_map_unmappable((vm_offset_t)pa, (vm_size_t)0x1000u, VM_WIMG_IO);
	if (!map) return kIOReturnNoMemory;
	*verOut = qupWrapRead32(map, kIOQcomQupWrapHwVerOff);
	ml_io_unmap(trunc_page(map), round_page(0x1000u + (map & PAGE_MASK)));
	return kIOReturnSuccess;
}

IOReturn
IOQcomQUPv3::readSeInfo(vm_offset_t seBase, IOQcomGeniSeInfo *out)
{
	if (!seBase || !out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	out->fwRevRaw    = qupWrapRead32(seBase, kIOQcomGeniFwRevRoOff);
	out->proto       = (out->fwRevRaw >> 8) & 0xffu;
	out->fwVersion   = out->fwRevRaw & 0xffu;
	out->fifoDisable = qupWrapRead32(seBase, kIOQcomGeniIfFifoDisableRoOff);
	out->dmaModeEn   = qupWrapRead32(seBase, kIOQcomGeniDmaModeEnOff);
	out->gsiEventEn  = qupWrapRead32(seBase, kIOQcomGeniGsiEventEnOff);
	out->status      = qupWrapRead32(seBase, kIOQcomGeniSeStatusOff);
	out->ios         = qupWrapRead32(seBase, kIOQcomGeniIosOff);
	return kIOReturnSuccess;
}

IOReturn
IOQcomQUPv3::selectGsiMode(vm_offset_t seBase, uint32_t *writesOut)
{
	if (writesOut) *writesOut = 0u;
	if (!seBase) return kIOReturnBadArgument;

	/* Verbatim vendor qcom-geni-se.c:518-549 geni_se_select_gsi_mode(). */
	uint32_t mIrqEn = qupWrapRead32(seBase, kIOQcomGeniMIrqEnOff);
	uint32_t sIrqEn = qupWrapRead32(seBase, kIOQcomGeniSIrqEnOff);
	mIrqEn &= ~kIOQcomGeniMClearGsiMask;
	sIrqEn &= ~kIOQcomGeniSClearGsiMask;

	uint32_t dmaMode = qupWrapRead32(seBase, kIOQcomGeniDmaModeEnOff);
	uint32_t gsiEvt  = qupWrapRead32(seBase, kIOQcomGeniGsiEventEnOff);
	dmaMode |= kIOQcomGeniDmaModeEnBit;
	gsiEvt  |= kIOQcomGeniGsiEventAllMask;

	qupWrapWrite32(seBase, kIOQcomGeniSeIrqEnOff, 0u);
	qupWrapWrite32(seBase, kIOQcomGeniSIrqEnOff, sIrqEn);
	qupWrapWrite32(seBase, kIOQcomGeniMIrqEnOff, mIrqEn);
	qupWrapWrite32(seBase, kIOQcomGeniMIrqClearOff, 0xffffffffu);
	qupWrapWrite32(seBase, kIOQcomGeniSIrqClearOff, 0xffffffffu);
	qupWrapWrite32(seBase, kIOQcomGeniDmaTxIrqClrOff, 0xffffffffu);
	qupWrapWrite32(seBase, kIOQcomGeniDmaRxIrqClrOff, 0xffffffffu);
	qupWrapWrite32(seBase, kIOQcomGeniDmaModeEnOff, dmaMode);
	qupWrapWrite32(seBase, kIOQcomGeniGsiEventEnOff, gsiEvt);
	if (writesOut) *writesOut = 9u;

	uint32_t rbDma = qupWrapRead32(seBase, kIOQcomGeniDmaModeEnOff);
	uint32_t rbGsi = qupWrapRead32(seBase, kIOQcomGeniGsiEventEnOff);
	if ((rbDma & kIOQcomGeniDmaModeEnBit) == 0u ||
	    (rbGsi & kIOQcomGeniGsiEventAllMask) != kIOQcomGeniGsiEventAllMask) {
		return kIOReturnIOError;
	}
	return kIOReturnSuccess;
}

/* ---- Power Plane ---- */

bool
IOQcomQUPv3::probePowerParent(char *nameBuf, unsigned nameSize) const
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
IOQcomQUPv3::fillPowerPlaneState(IOQcomQupPowerPlaneState *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = (uint32_t)kIOQcomQupPowerStateCount;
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
IOQcomQUPv3::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) return false;

	IOLockLock(fPmLock);
	fPmProvider = provider;
	if (fPmStopping) { IOLockUnlock(fPmLock); return false; }
	if (fPmAttachState == kIOQcomQupPmAttached && fPmRegistered) { IOLockUnlock(fPmLock); return true; }
	fPmAttachState = kIOQcomQupPmDeferred;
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

	IOReturn r = registerPowerDriver(this, kIOQcomQupPowerStates, kIOQcomQupPowerStateCount);
	if (r != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomQupPmFailed;
		fPmLastRefusal = r;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockLock(fPmLock);
	fPmRegistered = true;
	fPmAttachState = kIOQcomQupPmAttached;
	fPmCurrentState = (uint32_t)kIOQcomQupPowerStateOn;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomQUPv3::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = !fPmStopping && fPmAttachState == kIOQcomQupPmDeferred && !fPmRegistered;
	IOService *prov = fPmProvider;
	IOLockUnlock(fPmLock);
	return need ? attachPowerPlane(prov) : false;
}

void
IOQcomQUPv3::detachPowerPlane(void)
{
	bool needStop = false;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmStopping = true;
		needStop = fPmInitialized || fPmJoined || fPmRegistered;
		fPmInitialized = false;
		fPmJoined = false;
		fPmRegistered = false;
		fPmAttachState = kIOQcomQupPmStopped;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
}

IOReturn
IOQcomQUPv3::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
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
	if (powerStateOrdinal >= kIOQcomQupPowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomQupPowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomQupPowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomQUPv3::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomQupPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomQupPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomQUPv3::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomQupPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomQupPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomQUPv3::copyPowerPlaneState(IOQcomQupPowerPlaneState *out)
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
IOQcomQUPv3::requestPowerPlaneTransition(unsigned long targetState, IOQcomQupPowerPlaneState *out)
{
	(void)retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return rc;
}

void
IOQcomQUPv3::shutdown(void)
{
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady = false;
		IOLockUnlock(fLock);
	}
	detachChildren();
	detachPowerPlane();
}

void
IOQcomQUPv3::releaseResources(void)
{
	if (fLock) { IOLockFree(fLock); fLock = NULL; }
	if (fPmLock) { IOLockFree(fPmLock); fPmLock = NULL; }
}

bool
IOQcomQUPv3::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomQUPv3::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomQUPv3::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
