/*
 * Qualcomm SM8150 UFSHCI 2.1 lightweight IOService controller shell (L2-4a).
 *
 * Contract:
 *   - ZERO MMIO write helper in this translation unit.
 *   - Read-only UFSHCI 2.1 capability & AH8/H8 baseline snapshot only.
 *   - Never alters /sweet-ufs or sweet_ufs.c rootfs block I/O.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomUFSHCI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);

enum : unsigned long {
	kIOQcomUfshciPowerStateOff   = 0,
	kIOQcomUfshciPowerStateOn    = 1,
	kIOQcomUfshciPowerStateCount = 2
};

static IOPMPowerState kIOQcomUfshciPowerStates[kIOQcomUfshciPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

OSDefineMetaClassAndStructors(IOQcomUFSHCI, IOService);

static IOQcomUFSHCI *gUfshciController;
static IOSimpleLock *gUfshciGlobalLock;

static IOSimpleLock *
ufshciGlobalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gUfshciGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gUfshciGlobalLock, &expected, fresh,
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
ufshciMapMMIO(uint64_t pa, uint64_t size)
{
	return ml_io_map_unmappable((vm_offset_t)pa, (vm_size_t)size, VM_WIMG_IO);
}

static void
ufshciUnmapMMIO(vm_offset_t addr, uint64_t size)
{
	if (!addr) return;
	ml_io_unmap(trunc_page(addr), round_page((vm_size_t)size + (addr & PAGE_MASK)));
}

static uint32_t
ufshciRead32(vm_offset_t base, uint32_t off)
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
ufshciReadU32Prop(const IORegistryEntry *entry, const char *key, uint32_t *out)
{
	if (!entry || !key || !out) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
	if (!data || data->getLength() != sizeof(uint32_t)) return false;
	memcpy(out, data->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
ufshciReadReg0(IOService *provider, uint64_t *paOut, uint64_t *szOut)
{
	if (!provider || !paOut || !szOut) return false;
	if (IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0)) {
		*paOut = (uint64_t)mem->getPhysicalAddress();
		*szOut = (uint64_t)mem->getLength();
		return (*paOut != 0ULL && *szOut != 0ULL);
	}
	OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
	if (!reg || reg->getLength() < 2u * sizeof(uint64_t)) return false;
	const uint64_t *cells = (const uint64_t *)reg->getBytesNoCopy();
	*paOut = cells[0];
	*szOut = cells[1];
	return (*paOut != 0ULL && *szOut != 0ULL);
}

IOQcomUFSHCI *
IOQcomUFSHCI::copyController(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gUfshciGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomUFSHCI *ctrl = gUfshciController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
}

bool
IOQcomUFSHCI::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fPmLock = NULL;
	fPmProvider = NULL;
	fBasePa = 0ULL;
	fRegSize = 0ULL;
	fBase = 0;
	fPmAttachState = kIOQcomUfshciPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomUfshciPowerStateOn;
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

void
IOQcomUFSHCI::fillSnapshotLocked(IOQcomUfshciSnapshot *out) const
{
	memset(out, 0, sizeof(*out));
	out->basePa     = fBasePa;
	out->regSize    = fRegSize;
	out->writeCount = 0u;
	out->ready      = fReady && !fStopping;
	if (!fBase) return;

	out->cap    = ufshciRead32(fBase, kIOQcomUfshciRegCap);
	out->ver    = ufshciRead32(fBase, kIOQcomUfshciRegVer);
	out->hcddid = ufshciRead32(fBase, kIOQcomUfshciRegHcddid);
	out->hcpmid = ufshciRead32(fBase, kIOQcomUfshciRegHcpmid);
	out->ahit   = ufshciRead32(fBase, kIOQcomUfshciRegAhit);
	out->isReg  = ufshciRead32(fBase, kIOQcomUfshciRegIs);
	out->ieReg  = ufshciRead32(fBase, kIOQcomUfshciRegIe);
	out->hcs    = ufshciRead32(fBase, kIOQcomUfshciRegHcs);
	out->hce    = ufshciRead32(fBase, kIOQcomUfshciRegHce);

	out->nutrs          = (out->cap & kIOQcomUfshciCapNutrsMask) + 1u;
	out->nutmrs         = ((out->cap >> kIOQcomUfshciCapNutmrsSh) & kIOQcomUfshciCapNutmrsMsk) + 1u;
	out->cap64As        = ((out->cap & kIOQcomUfshciCap64AsBit) != 0u);
	out->capAh8         = ((out->cap & kIOQcomUfshciCapAh8Bit) != 0u);
	out->ahitTimerVal   = out->ahit & kIOQcomUfshciAhitValMask;
	out->ahitTimerScale = (out->ahit >> kIOQcomUfshciAhitScaleSh) & kIOQcomUfshciAhitScaleMsk;
	out->ahitEnabled    = (out->ahitTimerVal != 0u);
	out->hceEnabled     = ((out->hce & kIOQcomUfshciHceEnableBit) != 0u);
	out->devicePresent  = ((out->hcs & kIOQcomUfshciHcsDpBit) != 0u);
	out->utrlReady      = ((out->hcs & kIOQcomUfshciHcsUtrlRdy) != 0u);
	out->utmrlReady     = ((out->hcs & kIOQcomUfshciHcsUtmrlRdy) != 0u);
	out->uicCmdReady    = ((out->hcs & kIOQcomUfshciHcsUcRdy) != 0u);
	out->upmcrs         = (out->hcs >> kIOQcomUfshciHcsUpmcrsSh) & kIOQcomUfshciHcsUpmcrsMsk;
}

bool
IOQcomUFSHCI::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!ufshciReadU32Prop(provider, "sweet,ufshci-abi", &abi) || abi != kIOQcomUfshciAbiVersion) {
		SWEET_LOG_ERROR("SWEET UFSHCI: planID=L2-4a phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t pa = 0ULL, sz = 0ULL;
	if (!ufshciReadReg0(provider, &pa, &sz) || sz < kIOQcomUfshciMinRegSize) {
		SWEET_LOG_ERROR("SWEET UFSHCI: planID=L2-4a phase=start result=%d detail=invalid-reg\n",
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

	IOSimpleLock *glock = ufshciGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gUfshciController != NULL);
	if (!taken) gUfshciController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET UFSHCI: planID=L2-4a phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fBasePa  = pa;
	fRegSize = sz;
	fBase    = ufshciMapMMIO(fBasePa, fRegSize);
	if (!fBase) {
		saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gUfshciController == this) gUfshciController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
		SWEET_LOG_ERROR("SWEET UFSHCI: planID=L2-4a phase=start result=%d detail=map-failed\n",
		    kIOReturnNoMemory);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOLockLock(fLock);
	fReady = true;
	IOQcomUfshciSnapshot snap;
	fillSnapshotLocked(&snap);
	IOLockUnlock(fLock);

	attachPowerPlane(provider);
	IOQcomUfshciPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	setProperty("SweetUfshciABI", (unsigned long long)kIOQcomUfshciAbiVersion, 32);
	setProperty("SweetUfshciAH8Cap", snap.capAh8 ? kOSBooleanTrue : kOSBooleanFalse);
	registerService();

	/* Strictly 0 MMIO writes in L2-4a. */
	SWEET_LOG_INFO(
	    "SWEET UFSHCI: planID=L2-4a phase=start result=0 base=%#llx ver=%#x cap=%#x ah8=%u a64=%u slots=%u/%u ahit=%#x hce=%#x hcs=%#x dp=%u ucrdy=%u upmcrs=%u reg-conn=%u writes=0\n",
	    (unsigned long long)fBasePa, snap.ver, snap.cap,
	    snap.capAh8 ? 1u : 0u, snap.cap64As ? 1u : 0u,
	    snap.nutrs, snap.nutmrs, snap.ahit, snap.hce, snap.hcs,
	    snap.devicePresent ? 1u : 0u, snap.uicCmdReady ? 1u : 0u,
	    snap.upmcrs, pmState.registryConnected ? 1u : 0u);
	return true;
}

IOReturn
IOQcomUFSHCI::copySnapshot(IOQcomUfshciSnapshot *out)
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

/* ---- IOKit Power Plane (gIOPowerPlane) ---- */

bool
IOQcomUFSHCI::probePowerParent(char *nameBuf, unsigned nameSize) const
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
IOQcomUFSHCI::fillPowerPlaneState(IOQcomUfshciPowerPlaneState *out) const
{
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = kIOQcomUfshciPowerStateCount;
	out->currentState       = fPmCurrentState;
	out->onCallbacks        = fPmOnCallbacks;
	out->refusedTransitions = fPmRefusedTransitions;
	out->lastRefusal        = fPmLastRefusal;
	out->pmInitialized      = fPmInitialized;
	out->joinedTree         = fPmJoined;
	out->registeredDriver   = fPmRegistered;
	out->offSupported       = false;
	strlcpy(out->parentName, "none", sizeof(out->parentName));
	if (fPmAttachState == kIOQcomUfshciPmAttached && fPmInitialized) {
		char pname[32];
		if (probePowerParent(pname, sizeof(pname))) {
			out->registryConnected = true;
			strlcpy(out->parentName, pname, sizeof(out->parentName));
		}
	}
}

bool
IOQcomUFSHCI::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) return false;

	IOLockLock(fPmLock);
	if (fPmStopping) { IOLockUnlock(fPmLock); return false; }
	if (fPmAttachState == kIOQcomUfshciPmAttached) { IOLockUnlock(fPmLock); return true; }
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
		if (!fPmStopping) fPmAttachState = kIOQcomUfshciPmDeferred;
		IOLockUnlock(fPmLock);
		return false;
	}

	PMinit();
	pmParent->joinPMtree(this);
	IOReturn rc = registerPowerDriver(this, kIOQcomUfshciPowerStates, kIOQcomUfshciPowerStateCount);
	if (rc != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmAttachState = kIOQcomUfshciPmFailed;
		fPmLastRefusal = rc;
		IOLockUnlock(fPmLock);
		return false;
	}

	IOLockLock(fPmLock);
	fPmInitialized = true;
	fPmJoined = true;
	fPmRegistered = true;
	fPmAttachState = kIOQcomUfshciPmAttached;
	fPmCurrentState = (uint32_t)kIOQcomUfshciPowerStateOn;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomUFSHCI::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = !fPmStopping && fPmAttachState == kIOQcomUfshciPmDeferred;
	IOLockUnlock(fPmLock);
	return need ? attachPowerPlane(NULL) : false;
}

void
IOQcomUFSHCI::detachPowerPlane(void)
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
		fPmAttachState = kIOQcomUfshciPmStopped;
		prov = fPmProvider;
		fPmProvider = NULL;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
	if (prov) prov->release();
}

IOReturn
IOQcomUFSHCI::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || fPmAttachState == kIOQcomUfshciPmStopped) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnNotReady;
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kIOQcomUfshciPowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomUfshciPowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomUfshciPowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomUFSHCI::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomUfshciPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomUfshciPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomUFSHCI::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)stateNumber; (void)whatDevice;
	return kIOPMAckImplied;
}

IOReturn
IOQcomUFSHCI::copyPowerPlaneState(IOQcomUfshciPowerPlaneState *out)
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
IOQcomUFSHCI::requestPowerPlaneTransition(unsigned long targetState, IOQcomUfshciPowerPlaneState *out)
{
	retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return (rc == kIOPMAckImplied) ? kIOReturnSuccess : rc;
}

/* ---- Teardown ---- */

void
IOQcomUFSHCI::shutdown(void)
{
	detachPowerPlane();

	IOSimpleLock *glock = __atomic_load_n(&gUfshciGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gUfshciController == this) gUfshciController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}

	if (!fLock) return;
	IOLockLock(fLock);
	fStopping = true;
	fReady = false;
	IOLockUnlock(fLock);
}

void
IOQcomUFSHCI::releaseResources(void)
{
	if (fBase) {
		ufshciUnmapMMIO(fBase, fRegSize);
		fBase = 0;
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
IOQcomUFSHCI::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomUFSHCI::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomUFSHCI::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

/* ---- C Facade ---- */

extern "C" int
sweet_ufshci_is_active(void)
{
	IOQcomUFSHCI *ctrl = IOQcomUFSHCI::copyController();
	if (!ctrl) return 0;
	ctrl->release();
	return 1;
}

#else

extern "C" int sweet_ufshci_is_active(void) { return 0; }

#endif /* ARM64_BOARD_CONFIG_MH2LM */
