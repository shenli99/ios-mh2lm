/*
 * Qualcomm SM8150 unified UFS host controller IOService (U1).
 *
 * Single MMIO owner for /arm-io/ufshci ("qcom,sm8150-ufshci", 0x01d84000/0x3000).
 *   - start() performs strictly 0 MMIO writes (read-only snapshot + power plane).
 *   - activateStorage() takes over UFSHCI UTRL, runs local UniPro DME_GET probe,
 *     scans LUN 0 / 4 / 5 GPT tables, applies default-RO + boot-arg write whitelist
 *     + immutable hard-RO blacklist, and enables UFSHCI 3.0 Auto-Hibernate8.
 *   - Every WRITE(10) / destructive command is checked by authorizeWriteRangeLocked()
 *     right before ringing UTRLDBR.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomUFS.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
extern "C" {
#include <vm/pmap.h>
}
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <sys/errno.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);
extern "C" void delay(int usec);
extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern "C" void CleanPoC_DcacheRegion(vm_offset_t va, size_t length);
extern "C" ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
extern "C" int get_preemption_level(void);

namespace {

constexpr uint64_t kUfsCmdTimeoutNs   = 5ull * 1000000000ull;
constexpr uint64_t kUfsCmdSpinNs      = 50ull * 1000ull;
constexpr uint64_t kUfsCmdSleepNs     = 200ull * 1000ull;
constexpr uint64_t kUfsUicTimeoutNs   = 50ull * 1000000ull;
constexpr uint64_t kUfsUicPwrTimeoutNs= 500ull * 1000000ull;
constexpr uint32_t kUfsMaxBounceBlks  = kIOQcomUfsBounceSize / kIOQcomUfsBlockSize;

struct UfsUtrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;          /* [31:16] response UPIU offset, [15:0] length, DWORDs */
	uint32_t prdt;          /* [31:16] PRDT offset (DWORDs), [15:0] entries */
};

struct UfsUcd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addrLo, addrHi, rsvd, dbc;
	} prdt[kIOQcomUfsPrdtMax];
};
static_assert(sizeof(UfsUcd) == kIOQcomUfsUcdStride, "UfsUcd stride mismatch");

static inline void
atomicMaxU64(uint64_t *slot, uint64_t val)
{
	uint64_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
	while (val > cur && !__atomic_compare_exchange_n(slot, &cur, val, true,
	    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
}

static inline uint32_t
uicArgMib(uint16_t attr)
{
	return ((uint32_t)attr & 0xffffu) << 16;
}

static inline void
ufsMemoryBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void
ufsReadBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

static inline char
asciiLower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool
asciiStartsWithSlotOrExact(const char *name, const char *base)
{
	if (!name || !base) return false;
	size_t i = 0;
	while (base[i] != '\0') {
		if (name[i] == '\0' || asciiLower(name[i]) != asciiLower(base[i])) {
			return false;
		}
		++i;
	}
	if (name[i] == '\0') return true;
	/* Match A/B slotted or suffixed variants (e.g. abl_a, xbl_b, xbl_config_a, fsg_a). */
	if (name[i] == '_') return true;
	return false;
}

static int
ioreturnToErrno(IOReturn rc)
{
	switch (rc) {
	case kIOReturnSuccess:     return 0;
	case kIOReturnNotWritable: return EROFS;
	case kIOReturnBadArgument: return EINVAL;
	case kIOReturnTimeout:     return ETIMEDOUT;
	case kIOReturnBusy:        return EBUSY;
	case kIOReturnNotFound:    return ENOENT;
	case kIOReturnNoMemory:    return ENOMEM;
	case kIOReturnNotReady:    return ENXIO;
	case kIOReturnUnsupported: return ENOTSUP;
	default:                   return EIO;
	}
}

enum : unsigned long {
	kIOQcomUfsPowerStateOff   = 0,
	kIOQcomUfsPowerStateOn    = 1,
	kIOQcomUfsPowerStateCount = 2
};

static IOPMPowerState kIOQcomUfsPowerStates[kIOQcomUfsPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
	  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

static IOQcomUFS *gUfsController;
static IOSimpleLock *gUfsGlobalLock;

static IOSimpleLock *
ufsGlobalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gUfsGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gUfsGlobalLock, &expected, fresh,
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
ufsMapMMIO(uint64_t pa, uint64_t size)
{
	return ml_io_map_unmappable((vm_offset_t)pa, (vm_size_t)size, VM_WIMG_IO);
}

static void
ufsUnmapMMIO(vm_offset_t addr, uint64_t size)
{
	if (!addr) return;
	ml_io_unmap(trunc_page(addr), round_page((vm_size_t)size + (addr & PAGE_MASK)));
}

static bool
ufsReadU32Prop(const IORegistryEntry *entry, const char *key, uint32_t *out)
{
	if (!entry || !key || !out) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
	if (!data || data->getLength() != sizeof(uint32_t)) return false;
	memcpy(out, data->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
ufsReadReg0(IOService *provider, uint64_t *paOut, uint64_t *szOut)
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

} /* namespace */

OSDefineMetaClassAndStructors(IOQcomUFS, IOService);

uint32_t
IOQcomUFS::read32(uint32_t off) const
{
	uint32_t v = *(const volatile uint32_t *)(fBase + off);
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	return v;
}

void
IOQcomUFS::write32(uint32_t off, uint32_t val) const
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
	*(volatile uint32_t *)(fBase + off) = val;
#if defined(__aarch64__)
	__asm__ volatile("dsb osh" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

void
IOQcomUFS::writeAhitLocked(uint32_t val)
{
	if (!fBase) return;
	write32(kIOQcomUfsRegAhit, val);
	fAhitWriteCount++;
}

void
IOQcomUFS::descSync(uint32_t off, uint32_t len) const
{
	if (fDescWcomb || !fDescVa || len == 0u) return;
	FlushPoC_DcacheRegion(fDescVa + off, (size_t)len);
}

void
IOQcomUFS::descClean(uint32_t off, uint32_t len) const
{
	if (fDescWcomb || !fDescVa || len == 0u) return;
	CleanPoC_DcacheRegion(fDescVa + off, (size_t)len);
}

void
IOQcomUFS::bounceSync(uint32_t off, uint32_t len) const
{
	if (!fBounceVa || len == 0u) return;
	FlushPoC_DcacheRegion(fBounceVa + off, (size_t)len);
}

void
IOQcomUFS::bounceClean(uint32_t off, uint32_t len) const
{
	if (!fBounceVa || len == 0u) return;
	CleanPoC_DcacheRegion(fBounceVa + off, (size_t)len);
}

uint32_t
IOQcomUFS::encodeAhitMs(uint32_t idleMs)
{
	if (idleMs == 0u) return 0u;
	if (idleMs > kIOQcomUfsAhitValMask) idleMs = kIOQcomUfsAhitValMask;
	return (kIOQcomUfsAhitScale1Ms << kIOQcomUfsAhitScaleSh) |
	       (idleMs & kIOQcomUfsAhitValMask);
}

bool
IOQcomUFS::isHardReadOnlyPartitionName(const char *name)
{
	if (!name || name[0] == '\0') return true;
	/*
	 * Immutable bootloader, TrustZone/hypervisor, factory calibration,
	 * and golden EFS backup partitions: NEVER writable even if listed
	 * in ufsrwparts= or ufsroot=.
	 */
	static const char * const kBlacklist[] = {
		"xbl", "abl", "tz", "hyp", "aop", "devcfg", "keymaster",
		"cmnlib", "cmnlib64", "qupfw", "uefisecapp", "storsec", "pmic",
		"fsg", "ftm", "misc", "drm", "sns", "mpt", "persist",
		"eksst", "encrypt", "ddr", "cdt", "secdata", "apdp", "msadp",
		"spinor", "limits", "logfs", "vbmeta", "dtbo", "boot", "recovery",
	};
	for (size_t i = 0; i < sizeof(kBlacklist) / sizeof(kBlacklist[0]); ++i) {
		if (asciiStartsWithSlotOrExact(name, kBlacklist[i])) {
			return true;
		}
	}
	return false;
}

bool
IOQcomUFS::csvListContainsName(const char *csv, const char *name)
{
	if (!csv || !name || csv[0] == '\0' || name[0] == '\0') return false;
	const char *p = csv;
	while (*p) {
		while (*p == ',' || *p == ' ' || *p == '\t') ++p;
		if (!*p) break;
		const char *start = p;
		while (*p && *p != ',' && *p != ' ' && *p != '\t') ++p;
		size_t tokLen = (size_t)(p - start);
		if (tokLen > 0u && strlen(name) == tokLen && strncmp(start, name, tokLen) == 0) {
			return true;
		}
	}
	return false;
}

IOQcomUFS *
IOQcomUFS::copyController(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gUfsGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomUFS *ctrl = gUfsController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
}

bool
IOQcomUFS::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fBounceLock = NULL;
	fPmLock = NULL;
	fSlotLock = NULL;
	fProvider = NULL;
	fPmProvider = NULL;
	fBasePa = 0ULL;
	fRegSize = 0ULL;
	fBase = 0;
	fDescMem = NULL;
	fDescVa = 0;
	fDescPa = 0ULL;
	fDescWcomb = false;
	fCap64As = false;
	fBounceMem = NULL;
	fBounceVa = 0;
	fBouncePa = 0ULL;
	fTag = 0u;
	fStorageActive = false;
	fCacheOpt = true;
	fWaitSleep = false;
	fSsdAttrs = true;
	fDirectSgEnabled = true;
	fQueueDepth = kIOQcomUfsCommandPool;
	fSlotLimitMask = 0xffffffffu;
	fLinkTxLanes = 0u;
	fLinkRxLanes = 0u;
	fLinkGear = 0u;
	fLinkSeries = 0u;
	fIrqRegistered = false;
	fIrqEnabled = false;
	fSlotAllocMask = 0u;
	fInFlightMask = 0u;
	fSlotDoneMask = 0u;
	fSlotWaiters = 0u;
	fMaxInFlight = 0u;
	memset(fSlotWaitChan, 0, sizeof(fSlotWaitChan));
	fSlotFreeWaitChan = 0u;
	memset(fPartitions, 0, sizeof(fPartitions));
	fPartitionCount = 0u;
	fRootPartIndex = -1;
	memset(&fStats, 0, sizeof(fStats));
	fAh8Configured = false;
	fAh8IdleMs = 0u;
	fAh8AhitValue = 0u;
	fHibern8Enters = 0u;
	fHibern8Exits = 0u;
	fAhitWriteCount = 0u;
	fPmAttachState = kIOQcomUfsPmDetached;
	fPmCurrentState = (uint32_t)kIOQcomUfsPowerStateOn;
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
IOQcomUFS::fillSnapshotLocked(IOQcomUfsSnapshot *out) const
{
	memset(out, 0, sizeof(*out));
	out->basePa         = fBasePa;
	out->regSize        = fRegSize;
	out->ah8Configured  = fAh8Configured;
	out->ah8IdleMs      = fAh8IdleMs;
	out->hibern8Enters  = __atomic_load_n(&fHibern8Enters, __ATOMIC_ACQUIRE);
	out->hibern8Exits   = __atomic_load_n(&fHibern8Exits, __ATOMIC_ACQUIRE);
	out->ahitWriteCount = fAhitWriteCount;
	out->storageActive   = fStorageActive;
	out->descWcomb       = fDescWcomb;
	out->irqEnabled      = __atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE);
	out->directSgEnabled = fDirectSgEnabled;
	out->queueDepth      = fQueueDepth;
	out->maxInFlight     = __atomic_load_n(&fMaxInFlight, __ATOMIC_ACQUIRE);
	out->linkTxLanes     = fLinkTxLanes;
	out->linkRxLanes     = fLinkRxLanes;
	out->linkGear        = fLinkGear;
	out->linkSeries      = fLinkSeries;
	out->partitionCount  = fPartitionCount;
	uint32_t rwCnt = 0u;
	for (uint32_t i = 0u; i < fPartitionCount; ++i) {
		if (fPartitions[i].writable) rwCnt++;
	}
	out->writablePartitionCount = rwCnt;
	out->ready          = fReady && !fStopping;
	if (!fBase) return;

	out->cap    = read32(kIOQcomUfsRegCap);
	out->ver    = read32(kIOQcomUfsRegVer);
	out->hcddid = read32(kIOQcomUfsRegHcddid);
	out->hcpmid = read32(kIOQcomUfsRegHcpmid);
	out->ahit   = read32(kIOQcomUfsRegAhit);
	out->isReg  = read32(kIOQcomUfsRegIs);
	out->ieReg  = read32(kIOQcomUfsRegIe);
	out->hcs    = read32(kIOQcomUfsRegHcs);
	out->hce    = read32(kIOQcomUfsRegHce);

	out->nutrs          = (out->cap & kIOQcomUfsCapNutrsMask) + 1u;
	out->nutmrs         = ((out->cap >> kIOQcomUfsCapNutmrsSh) & kIOQcomUfsCapNutmrsMsk) + 1u;
	out->cap64As        = ((out->cap & kIOQcomUfsCap64AsBit) != 0u);
	out->capAh8         = ((out->cap & kIOQcomUfsCapAh8Bit) != 0u);
	out->capCrypto      = ((out->cap & kIOQcomUfsCapCryptoBit) != 0u);
	out->ahitTimerVal   = out->ahit & kIOQcomUfsAhitValMask;
	out->ahitTimerScale = (out->ahit >> kIOQcomUfsAhitScaleSh) & kIOQcomUfsAhitScaleMsk;
	out->ahitEnabled    = (out->ahitTimerVal != 0u);
	out->hceEnabled     = ((out->hce & kIOQcomUfsHceEnableBit) != 0u);
	out->devicePresent  = ((out->hcs & kIOQcomUfsHcsDpBit) != 0u);
	out->utrlReady      = ((out->hcs & kIOQcomUfsHcsUtrlRdy) != 0u);
	out->utmrlReady     = ((out->hcs & kIOQcomUfsHcsUtmrlRdy) != 0u);
	out->uicCmdReady    = ((out->hcs & kIOQcomUfsHcsUcRdy) != 0u);
	out->upmcrs         = (out->hcs >> kIOQcomUfsHcsUpmcrsSh) & kIOQcomUfsHcsUpmcrsMsk;
}

bool
IOQcomUFS::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!ufsReadU32Prop(provider, "sweet,ufshci-abi", &abi) || abi != kIOQcomUfsAbiVersion) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint64_t pa = 0ULL, sz = 0ULL;
	if (!ufsReadReg0(provider, &pa, &sz) || sz < kIOQcomUfsMinRegSize) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=start result=%d detail=invalid-reg\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOLockAlloc();
	fBounceLock = IOLockAlloc();
	fSlotLock = IOSimpleLockAlloc();
	if (!fLock || !fBounceLock || !fSlotLock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = ufsGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gUfsController != NULL);
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fBasePa  = pa;
	fRegSize = sz;
	fBase    = ufsMapMMIO(fBasePa, fRegSize);
	if (!fBase) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=start result=%d detail=map-failed\n",
		    kIOReturnNoMemory);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	provider->retain();
	fProvider = provider;

	IOLockLock(fLock);
	fReady = true;
	IOQcomUfsSnapshot snap;
	fillSnapshotLocked(&snap);
	IOLockUnlock(fLock);

	attachPowerPlane(provider);
	IOQcomUfsPowerPlaneState pmState;
	memset(&pmState, 0, sizeof(pmState));
	copyPowerPlaneState(&pmState);

	saved = IOSimpleLockLockDisableInterrupt(glock);
	taken = (gUfsController != NULL);
	if (!taken) gUfsController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		IOLockLock(fLock);
		fReady = false;
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	setProperty("SweetUfsABI", (unsigned long long)kIOQcomUfsAbiVersion, 32);
	setProperty("SweetUfsAH8Cap", snap.capAh8 ? kOSBooleanTrue : kOSBooleanFalse);
	registerService();

	/* Strictly 0 MMIO writes in start(). */
	SWEET_LOG_INFO(
	    "SWEET UFS: planID=U1 phase=start result=0 base=%#llx ver=%#x cap=%#x ah8=%u cs=%u a64=%u slots=%u/%u ahit=%#x hce=%#x hcs=%#x dp=%u ucrdy=%u upmcrs=%u reg-conn=%u writes=0\n",
	    (unsigned long long)fBasePa, snap.ver, snap.cap,
	    snap.capAh8 ? 1u : 0u, snap.capCrypto ? 1u : 0u, snap.cap64As ? 1u : 0u,
	    snap.nutrs, snap.nutmrs, snap.ahit, snap.hce, snap.hcs,
	    snap.devicePresent ? 1u : 0u, snap.uicCmdReady ? 1u : 0u,
	    snap.upmcrs, pmState.registryConnected ? 1u : 0u);
	return true;
}

/* ---- UFSHCI Hardware Operations (caller holds fLock) ---- */

IOReturn
IOQcomUFS::takeOverHostLocked(void)
{
	uint32_t hce = read32(kIOQcomUfsRegHce);
	uint32_t hcs = read32(kIOQcomUfsRegHcs);
	if (!(hce & kIOQcomUfsHceEnableBit) || !(hcs & kIOQcomUfsHcsDpBit) ||
	    !(hcs & kIOQcomUfsHcsUtrlRdy)) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=takeover result=%d hce=%#x hcs=%#x\n",
		    kIOReturnNotReady, hce, hcs);
		return kIOReturnNotReady;
	}
	if (read32(kIOQcomUfsRegUtrldbr) != 0u) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=takeover result=%d detail=doorbell-busy\n",
		    kIOReturnBusy);
		return kIOReturnBusy;
	}
	bool has64 = ((read32(kIOQcomUfsRegCap) & kIOQcomUfsCap64AsBit) != 0u);
	if (!has64 && ((((fDescPa + kIOQcomUfsDescTotalSize - 1ULL) >> 32) != 0ULL) ||
	    (((fBouncePa + kIOQcomUfsBounceSize - 1ULL) >> 32) != 0ULL))) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=takeover result=%d detail=no-64as desc=%#llx\n",
		    kIOReturnUnsupported, (unsigned long long)fDescPa);
		return kIOReturnUnsupported;
	}

	write32(kIOQcomUfsRegIe, 0u);
	write32(kIOQcomUfsRegIs, read32(kIOQcomUfsRegIs));
	write32(kIOQcomUfsRegUtrlrsr, 0u);
	uint64_t listPa = fDescPa + kIOQcomUfsDescUtrlOff;
	write32(kIOQcomUfsRegUtrlba, (uint32_t)listPa);
	write32(kIOQcomUfsRegUtrlbau, (uint32_t)(listPa >> 32));
	write32(kIOQcomUfsRegUtrlrsr, 1u);

	if (read32(kIOQcomUfsRegUtrlba) != (uint32_t)listPa ||
	    read32(kIOQcomUfsRegUtrlbau) != (uint32_t)(listPa >> 32) ||
	    !(read32(kIOQcomUfsRegUtrlrsr) & 1u)) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=takeover result=%d detail=utrl-mismatch\n",
		    kIOReturnIOError);
		return kIOReturnIOError;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::dmeGetLocked(uint16_t attr, uint32_t *valOut)
{
	if (!valOut) return kIOReturnBadArgument;
	*valOut = 0u;
	if (!(read32(kIOQcomUfsRegHcs) & kIOQcomUfsHcsUcRdy) ||
	    read32(kIOQcomUfsRegUtrldbr) != 0u) {
		return kIOReturnBusy;
	}
	write32(kIOQcomUfsRegIs, kIOQcomUfsIsUccsBit);
	write32(kIOQcomUfsRegUicArg1, uicArgMib(attr));
	write32(kIOQcomUfsRegUicArg2, 0u);
	write32(kIOQcomUfsRegUicArg3, 0u);
	write32(kIOQcomUfsRegUicCmd, kIOQcomUfsUicDmeGet);
	ufsMemoryBarrier();

	uint64_t deadline = 0ULL;
	nanoseconds_to_absolutetime(kUfsUicTimeoutNs, &deadline);
	deadline += mach_absolute_time();
	while (!(read32(kIOQcomUfsRegIs) & kIOQcomUfsIsUccsBit)) {
		if (mach_absolute_time() > deadline) {
			return kIOReturnTimeout;
		}
		delay(1);
	}
	ufsMemoryBarrier();
	write32(kIOQcomUfsRegIs, kIOQcomUfsIsUccsBit);
	uint32_t res = read32(kIOQcomUfsRegUicArg2) & 0xffu;
	if (res != 0u) {
		return kIOReturnIOError;
	}
	*valOut = read32(kIOQcomUfsRegUicArg3);
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::dmeSetLocked(uint16_t attr, uint32_t val)
{
	if (!(read32(kIOQcomUfsRegHcs) & kIOQcomUfsHcsUcRdy) ||
	    read32(kIOQcomUfsRegUtrldbr) != 0u) {
		return kIOReturnBusy;
	}
	write32(kIOQcomUfsRegIs, kIOQcomUfsIsUccsBit);
	write32(kIOQcomUfsRegUicArg1, uicArgMib(attr));
	write32(kIOQcomUfsRegUicArg2, 0u);
	write32(kIOQcomUfsRegUicArg3, val);
	write32(kIOQcomUfsRegUicCmd, kIOQcomUfsUicDmeSet);
	ufsMemoryBarrier();

	uint64_t deadline = 0ULL;
	nanoseconds_to_absolutetime(kUfsUicTimeoutNs, &deadline);
	deadline += mach_absolute_time();
	while (!(read32(kIOQcomUfsRegIs) & kIOQcomUfsIsUccsBit)) {
		if (mach_absolute_time() > deadline) {
			return kIOReturnTimeout;
		}
		delay(1);
	}
	ufsMemoryBarrier();
	write32(kIOQcomUfsRegIs, kIOQcomUfsIsUccsBit);
	uint32_t res = read32(kIOQcomUfsRegUicArg2) & 0xffu;
	return (res == 0u) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn
IOQcomUFS::dmeSetPwrModeLocked(uint32_t pwrMode, uint32_t *upmcrsOut)
{
	if (upmcrsOut) *upmcrsOut = 0u;
	if (!(read32(kIOQcomUfsRegHcs) & kIOQcomUfsHcsUcRdy) ||
	    read32(kIOQcomUfsRegUtrldbr) != 0u) {
		return kIOReturnBusy;
	}
	/* Clear both UCCS and UPMS before issuing PA_PWRMODE DME_SET. */
	write32(kIOQcomUfsRegIs, kIOQcomUfsIsUccsBit | kIOQcomUfsIsUpmsBit);
	write32(kIOQcomUfsRegUicArg1, uicArgMib(kIOQcomUfsPaPwrMode));
	write32(kIOQcomUfsRegUicArg2, 0u);
	write32(kIOQcomUfsRegUicArg3, pwrMode);
	write32(kIOQcomUfsRegUicCmd, kIOQcomUfsUicDmeSet);
	ufsMemoryBarrier();

	/* Phase 1: wait for DME_SET command completion (IS.UCCS) without clearing IS.UPMS. */
	uint64_t cmdDeadline = 0ULL;
	nanoseconds_to_absolutetime(kUfsUicTimeoutNs, &cmdDeadline);
	cmdDeadline += mach_absolute_time();
	while (!(read32(kIOQcomUfsRegIs) & kIOQcomUfsIsUccsBit)) {
		if (mach_absolute_time() > cmdDeadline) {
			return kIOReturnTimeout;
		}
		delay(1);
	}
	ufsMemoryBarrier();
	write32(kIOQcomUfsRegIs, kIOQcomUfsIsUccsBit);
	if ((read32(kIOQcomUfsRegUicArg2) & 0xffu) != 0u) {
		return kIOReturnIOError;
	}

	/* Phase 2: wait for UniPro PACP_PWR handshake completion (IS.UPMS). */
	uint64_t pwrDeadline = 0ULL;
	nanoseconds_to_absolutetime(kUfsUicPwrTimeoutNs, &pwrDeadline);
	pwrDeadline += mach_absolute_time();
	while (!(read32(kIOQcomUfsRegIs) & kIOQcomUfsIsUpmsBit)) {
		if (mach_absolute_time() > pwrDeadline) {
			return kIOReturnTimeout;
		}
		delay(10);
	}
	ufsMemoryBarrier();
	write32(kIOQcomUfsRegIs, kIOQcomUfsIsUpmsBit);

	uint32_t upmcrs = (read32(kIOQcomUfsRegHcs) >> kIOQcomUfsHcsUpmcrsSh) & kIOQcomUfsHcsUpmcrsMsk;
	if (upmcrsOut) *upmcrsOut = upmcrs;
	return (upmcrs == kIOQcomUfsUpmcrsLocal) ? kIOReturnSuccess : kIOReturnIOError;
}

void
IOQcomUFS::probeUniProLinkLocked(UniProLinkInfo *out)
{
	if (out) memset(out, 0, sizeof(*out));
	uint32_t enabled = 1u;
	(void)PE_parse_boot_argn("ufsuicprobe", &enabled, sizeof(enabled));
	if (!enabled) {
		SWEET_LOG_INFO("SWEET UFS: planID=U0 phase=unipro-probe result=0 detail=skipped\n");
		return;
	}
	UniProLinkInfo info;
	memset(&info, 0, sizeof(info));
	IOReturn firstErr = kIOReturnSuccess, err;

	if ((err = dmeGetLocked(kIOQcomUfsPaTxGear, &info.txGear)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaRxGear, &info.rxGear)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaMaxRxHsGear, &info.maxHs)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaHsSeries, &info.series)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaActTxLanes, &info.actTx)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaActRxLanes, &info.actRx)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaConnTxLanes, &info.connTx)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaConnRxLanes, &info.connRx)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaAvailTxLanes, &info.availTx)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaAvailRxLanes, &info.availRx)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;
	if ((err = dmeGetLocked(kIOQcomUfsPaPwrMode, &info.pwrMode)) != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = err;

	fLinkTxLanes = info.actTx;
	fLinkRxLanes = info.actRx;
	fLinkGear    = info.rxGear;
	fLinkSeries  = info.series;
	if (out) *out = info;

	SWEET_LOG_INFO(
	    "SWEET UFS: planID=U0 phase=unipro-probe result=%d tx-g=%u rx-g=%u max-hs=%u ser=%u lanes=%u/%u conn=%u/%u avail=%u/%u pwr=%#x hcs=%#x\n",
	    ioreturnToErrno(firstErr), info.txGear, info.rxGear, info.maxHs, info.series,
	    info.actTx, info.actRx, info.connTx, info.connRx, info.availTx, info.availRx,
	    info.pwrMode, read32(kIOQcomUfsRegHcs));
}

void
IOQcomUFS::upgradeUniProLanesLocked(UniProLinkInfo *link)
{
	if (!link) return;
	uint32_t wantLanes = 2u;
	(void)PE_parse_boot_argn("ufslanes", &wantLanes, sizeof(wantLanes));
	if (wantLanes <= 1u) {
		SWEET_LOG_INFO("SWEET UFS: planID=U4 phase=lane-upgrade result=0 lanes=%u/%u->%u/%u conn=%u/%u detail=boot-arg-1lane\n",
		    link->actTx, link->actRx, link->actTx, link->actRx, link->connTx, link->connRx);
		return;
	}
	if (link->actTx >= 2u && link->actRx >= 2u) {
		SWEET_LOG_INFO("SWEET UFS: planID=U4 phase=lane-upgrade result=0 lanes=%u/%u->%u/%u conn=%u/%u detail=already-2lane\n",
		    link->actTx, link->actRx, link->actTx, link->actRx, link->connTx, link->connRx);
		return;
	}
	if (link->connTx < 2u || link->connRx < 2u || link->availTx < 2u || link->availRx < 2u) {
		SWEET_LOG_INFO("SWEET UFS: planID=U4 phase=lane-upgrade result=0 lanes=%u/%u->%u/%u conn=%u/%u avail=%u/%u detail=single-lane-connected\n",
		    link->actTx, link->actRx, link->actTx, link->actRx,
		    link->connTx, link->connRx, link->availTx, link->availRx);
		return;
	}
	uint32_t txMode = link->pwrMode & 0xfu;
	uint32_t rxMode = (link->pwrMode >> 4) & 0xfu;
	bool isHsFast = ((txMode == 1u || txMode == 4u) && (rxMode == 1u || rxMode == 4u));
	if (!isHsFast || link->txGear == 0u || link->rxGear == 0u ||
	    (link->series != 1u && link->series != 2u)) {
		SWEET_LOG_WARN("SWEET UFS: planID=U4 phase=lane-upgrade result=%d lanes=%u/%u pwr=%#x g=%u/%u ser=%u detail=unsupported-mode\n",
		    kIOReturnUnsupported, link->actTx, link->actRx, link->pwrMode,
		    link->txGear, link->rxGear, link->series);
		return;
	}
	if (read32(kIOQcomUfsRegAhit) != 0u || read32(kIOQcomUfsRegUtrldbr) != 0u) {
		SWEET_LOG_WARN("SWEET UFS: planID=U4 phase=lane-upgrade result=%d detail=host-not-idle\n",
		    kIOReturnBusy);
		return;
	}

	const uint32_t prevTx = link->actTx;
	const uint32_t prevRx = link->actRx;
	const uint32_t targetTx = 2u;
	const uint32_t targetRx = 2u;
	const uint32_t ver = read32(kIOQcomUfsRegVer);

	auto programMode = [&](uint32_t txLanes, uint32_t rxLanes, uint32_t *upmcrsOut) -> IOReturn {
		IOReturn rc = kIOReturnSuccess;
		if ((rc = dmeSetLocked(kIOQcomUfsPaRxGear, link->rxGear)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaActRxLanes, rxLanes)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaRxTerm, 1u)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaTxGear, link->txGear)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaActTxLanes, txLanes)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaTxTerm, 1u)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaHsSeries, link->series)) != kIOReturnSuccess) return rc;
		if (ver >= 0x300u && link->txGear <= 3u) {
			if ((rc = dmeSetLocked(kIOQcomUfsPaTxHsAdapt, kIOQcomUfsPaNoAdapt)) != kIOReturnSuccess) return rc;
		}
		if ((rc = dmeSetLocked(kIOQcomUfsPaPwrModeUd0, kIOQcomUfsDlFc0Def)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaPwrModeUd1, kIOQcomUfsDlTc0Def)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsPaPwrModeUd2, kIOQcomUfsDlAfc0Def)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsDmeLocalFc0, kIOQcomUfsDlFc0Def)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsDmeLocalTc0, kIOQcomUfsDlTc0Def)) != kIOReturnSuccess) return rc;
		if ((rc = dmeSetLocked(kIOQcomUfsDmeLocalAfc0, kIOQcomUfsDlAfc0Def)) != kIOReturnSuccess) return rc;
		return dmeSetPwrModeLocked(link->pwrMode, upmcrsOut);
	};

	uint32_t upmcrs = 0u;
	IOReturn rc = programMode(targetTx, targetRx, &upmcrs);
	uint32_t afterTx = prevTx, afterRx = prevRx, afterGear = link->rxGear, afterPwr = link->pwrMode;
	if (rc == kIOReturnSuccess) {
		(void)dmeGetLocked(kIOQcomUfsPaActTxLanes, &afterTx);
		(void)dmeGetLocked(kIOQcomUfsPaActRxLanes, &afterRx);
		(void)dmeGetLocked(kIOQcomUfsPaRxGear, &afterGear);
		(void)dmeGetLocked(kIOQcomUfsPaPwrMode, &afterPwr);
	}
	if (rc != kIOReturnSuccess || afterTx != targetTx || afterRx != targetRx) {
		/* Safe automatic rollback to arrival 1-lane config if 2-lane switch did not stick. */
		uint32_t rbUpmcrs = 0u;
		IOReturn rbRc = programMode(prevTx, prevRx, &rbUpmcrs);
		(void)dmeGetLocked(kIOQcomUfsPaActTxLanes, &afterTx);
		(void)dmeGetLocked(kIOQcomUfsPaActRxLanes, &afterRx);
		link->actTx = afterTx;
		link->actRx = afterRx;
		fLinkTxLanes = afterTx;
		fLinkRxLanes = afterRx;
		SWEET_LOG_WARN(
		    "SWEET UFS: planID=U4 phase=lane-upgrade result=%d lanes=%u/%u->%u/%u conn=%u/%u upmcrs=%u rollback=%d\n",
		    (rc != kIOReturnSuccess) ? rc : kIOReturnIOError,
		    prevTx, prevRx, afterTx, afterRx, link->connTx, link->connRx, upmcrs, rbRc);
		return;
	}

	link->actTx = afterTx;
	link->actRx = afterRx;
	link->rxGear = afterGear;
	link->pwrMode = afterPwr;
	fLinkTxLanes = afterTx;
	fLinkRxLanes = afterRx;
	fLinkGear = afterGear;
	SWEET_LOG_INFO(
	    "SWEET UFS: planID=U4 phase=lane-upgrade result=0 lanes=%u/%u->%u/%u conn=%u/%u gear=%u/%u ser=%u pwr=%#x upmcrs=%u\n",
	    prevTx, prevRx, afterTx, afterRx, link->connTx, link->connRx,
	    link->txGear, afterGear, link->series, afterPwr, upmcrs);
}

bool
IOQcomUFS::authorizeWriteRange(uint8_t lun, uint64_t lba, uint32_t count) const
{
	if (count == 0u || count > kUfsMaxBounceBlks || lba > UINT32_MAX ||
	    (uint64_t)lba + (uint64_t)count - 1ULL > UINT32_MAX) {
		return false;
	}
	uint32_t nParts = __atomic_load_n(&fPartitionCount, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0u; i < nParts; ++i) {
		const sweet_ufs_part_info_t &p = fPartitions[i];
		if (p.lun != lun || !p.writable || p.hard_ro) continue;
		if (lba >= p.first_block &&
		    (lba - p.first_block) < p.block_count &&
		    (uint64_t)count <= p.block_count - (lba - p.first_block)) {
			return true;
		}
	}
	return false;
}

/* ---- U2/U3: GIC SPI 265 (INTID 297) Direct Primary Interrupt Handler ---- */

void
IOQcomUFS::interruptHandler(OSObject *target, void *refCon, IOService *nub, int source)
{
	(void)refCon; (void)nub; (void)source;
	IOQcomUFS *self = (IOQcomUFS *)target;
	if (self) self->handlePrimaryInterrupt();
}

void
IOQcomUFS::handlePrimaryInterrupt(void)
{
	if (!fBase) return;
	uint32_t isVal = read32(kIOQcomUfsRegIs);
	if (isVal == 0u) {
		__atomic_add_fetch(&fStats.irq_spurious, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	/* W1C immediately in primary handler so level-high GIC SPI 265 drops before EOI. */
	write32(kIOQcomUfsRegIs, isVal);
	__atomic_add_fetch(&fStats.irq_hits, 1ULL, __ATOMIC_RELAXED);

	if (isVal & (kIOQcomUfsIsUhesBit | kIOQcomUfsIsUhxsBit)) {
		observeInterruptStatus(isVal);
	}
	if (isVal & kIOQcomUfsIsErrMask) {
		__atomic_add_fetch(&fStats.irq_errors, 1ULL, __ATOMIC_RELAXED);
	}

	if (!fSlotLock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSlotLock);
	uint32_t activeHw = read32(kIOQcomUfsRegUtrldbr);
	uint32_t completed = fInFlightMask & ~activeHw;
	if (completed != 0u) {
		fInFlightMask &= ~completed;
		fSlotDoneMask |= completed;
		while (completed != 0u) {
			uint32_t s = (uint32_t)__builtin_ctz(completed);
			completed &= ~(1u << s);
			thread_wakeup((event_t)&fSlotWaitChan[s]);
		}
	} else if ((isVal & kIOQcomUfsIsErrMask) != 0u && fInFlightMask != 0u) {
		/* Wake all in-flight waiters immediately on host/UTP error. */
		uint32_t wakeMask = fInFlightMask;
		while (wakeMask != 0u) {
			uint32_t s = (uint32_t)__builtin_ctz(wakeMask);
			wakeMask &= ~(1u << s);
			thread_wakeup((event_t)&fSlotWaitChan[s]);
		}
	}
	IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
}

void
IOQcomUFS::setupInterrupts(bool wantIrq)
{
	if (!wantIrq) {
		SWEET_LOG_INFO("SWEET UFS: planID=U2 phase=irq-wcomb result=0 intid=%u irq-en=0 wcomb=%u qd=%u sg=%u desc-pa=%#llx bounce-pa=%#llx ie=0x0 detail=boot-arg-polled\n",
		    kIOQcomUfsIntId, fDescWcomb ? 1u : 0u, fQueueDepth, fDirectSgEnabled ? 1u : 0u,
		    (unsigned long long)fDescPa, (unsigned long long)fBouncePa);
		return;
	}
	if (!fProvider || !fProvider->propertyExists("IOInterruptSpecifiers")) {
		SWEET_LOG_WARN("SWEET UFS: planID=U2 phase=irq-wcomb result=0 intid=%u irq-en=0 wcomb=%u qd=%u sg=%u desc-pa=%#llx bounce-pa=%#llx ie=0x0 detail=no-adt-irq\n",
		    kIOQcomUfsIntId, fDescWcomb ? 1u : 0u, fQueueDepth, fDirectSgEnabled ? 1u : 0u,
		    (unsigned long long)fDescPa, (unsigned long long)fBouncePa);
		return;
	}
	IOReturn rc = fProvider->registerInterrupt(0, this,
	    (IOInterruptAction)&IOQcomUFS::interruptHandler, NULL);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET UFS: planID=U2 phase=irq-wcomb result=%d intid=%u irq-en=0 wcomb=%u detail=register-failed\n",
		    rc, kIOQcomUfsIntId, fDescWcomb ? 1u : 0u);
		return;
	}
	fIrqRegistered = true;

	IOLockLock(fLock);
	if (fBase && !fStopping) {
		write32(kIOQcomUfsRegIs, read32(kIOQcomUfsRegIs));
		write32(kIOQcomUfsRegIe, kIOQcomUfsIeEnableMask);
	}
	IOLockUnlock(fLock);

	rc = fProvider->enableInterrupt(0);
	if (rc != kIOReturnSuccess) {
		IOLockLock(fLock);
		if (fBase) write32(kIOQcomUfsRegIe, 0u);
		IOLockUnlock(fLock);
		(void)fProvider->unregisterInterrupt(0);
		fIrqRegistered = false;
		SWEET_LOG_WARN("SWEET UFS: planID=U2 phase=irq-wcomb result=%d intid=%u irq-en=0 wcomb=%u detail=enable-failed\n",
		    rc, kIOQcomUfsIntId, fDescWcomb ? 1u : 0u);
		return;
	}

	__atomic_store_n(&fIrqEnabled, true, __ATOMIC_RELEASE);
	SWEET_LOG_INFO("SWEET UFS: planID=U2 phase=irq-wcomb result=0 intid=%u irq-en=1 wcomb=%u qd=%u sg=%u desc-pa=%#llx bounce-pa=%#llx ie=%#x\n",
	    kIOQcomUfsIntId, fDescWcomb ? 1u : 0u, fQueueDepth, fDirectSgEnabled ? 1u : 0u,
	    (unsigned long long)fDescPa, (unsigned long long)fBouncePa,
	    kIOQcomUfsIeEnableMask);
}

void
IOQcomUFS::teardownInterrupts(void)
{
	__atomic_store_n(&fIrqEnabled, false, __ATOMIC_RELEASE);
	if (fBase) {
		write32(kIOQcomUfsRegIe, 0u);
		write32(kIOQcomUfsRegIs, read32(kIOQcomUfsRegIs));
	}
	if (fIrqRegistered && fProvider) {
		(void)fProvider->disableInterrupt(0);
		(void)fProvider->unregisterInterrupt(0);
		fIrqRegistered = false;
	}
}

/* ---- U3: Direct Scatter-Gather PRDT & 32-Slot Parallel UTRL Engine ---- */

bool
IOQcomUFS::buildDirectSg(const void *vaddr, uint32_t byteLen,
    SgEntry *outEntries, uint32_t maxEntries, uint32_t *countOut) const
{
	if (!fDirectSgEnabled || !vaddr || !outEntries || !countOut || maxEntries == 0u) {
		return false;
	}
	if (byteLen == 0u || (byteLen % kIOQcomUfsBlockSize) != 0u || byteLen > kIOQcomUfsBounceSize) {
		return false;
	}
	/* Require 64-byte ARM64 cacheline alignment (also satisfies UFSHCI 4-byte PRDT DBA). */
	if (((uintptr_t)vaddr & 63u) != 0u) {
		return false;
	}

	uintptr_t curVa = (uintptr_t)vaddr;
	uint32_t rem = byteLen;
	uint32_t n = 0u;
	while (rem > 0u) {
		uintptr_t pageOff = curVa & (uintptr_t)PAGE_MASK;
		uint32_t availInPage = (uint32_t)(PAGE_SIZE - pageOff);
		uint32_t chunk = (rem < availInPage) ? rem : availInPage;

		ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)curVa);
		if (pn == 0u) {
			return false;
		}
		uint64_t pa = ((uint64_t)pn * (uint64_t)PAGE_SIZE) + (uint64_t)pageOff;
		if (!fCap64As && (((pa + (uint64_t)chunk - 1ULL) >> 32) != 0ULL)) {
			return false;
		}
		if (n > 0u &&
		    outEntries[n - 1u].pa + outEntries[n - 1u].len == pa &&
		    outEntries[n - 1u].len + chunk <= kIOQcomUfsPrdtChunk) {
			outEntries[n - 1u].len += chunk;
		} else {
			if (n >= maxEntries) {
				return false;
			}
			outEntries[n].pa = pa;
			outEntries[n].len = chunk;
			n++;
		}
		curVa += chunk;
		rem -= chunk;
	}
	*countOut = n;
	return (n > 0u);
}

IOReturn
IOQcomUFS::allocSlot(uint32_t *slotOut, uint8_t *tagOut)
{
	if (!fSlotLock || !slotOut || !tagOut) return kIOReturnNotReady;
	bool canSleep = ml_get_interrupts_enabled() && !ml_at_interrupt_context() &&
	    get_preemption_level() == 0;
	uint64_t deadline = 0ULL;
	nanoseconds_to_absolutetime(kUfsCmdTimeoutNs, &deadline);
	deadline += mach_absolute_time();

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSlotLock);
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
			return kIOReturnNotReady;
		}
		uint32_t freeMask = (~fSlotAllocMask) & fSlotLimitMask;
		if (freeMask != 0u) {
			uint32_t slot = (uint32_t)__builtin_ctz(freeMask);
			uint32_t bit = (1u << slot);
			fSlotAllocMask |= bit;
			fSlotDoneMask &= ~bit;
			uint8_t tag = ++fTag;
			IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
			*slotOut = slot;
			*tagOut = tag;
			return kIOReturnSuccess;
		}
		__atomic_add_fetch(&fStats.slot_waits, 1ULL, __ATOMIC_RELAXED);
		uint64_t now = mach_absolute_time();
		if (now > deadline) {
			IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
			return kIOReturnTimeout;
		}
		if (canSleep) {
			fSlotWaiters++;
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&fSlotFreeWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
			IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
			saved = IOSimpleLockLockDisableInterrupt(fSlotLock);
			if (fSlotWaiters > 0u) fSlotWaiters--;
			IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
		} else {
			IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
			delay(1);
		}
	}
}

void
IOQcomUFS::freeSlot(uint32_t slot)
{
	if (!fSlotLock || slot >= kIOQcomUfsMaxSlots) return;
	uint32_t bit = (1u << slot);
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSlotLock);
	fInFlightMask &= ~bit;
	fSlotDoneMask &= ~bit;
	fSlotAllocMask &= ~bit;
	if (fSlotWaiters > 0u) {
		thread_wakeup((event_t)&fSlotFreeWaitChan);
	}
	IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
}

IOReturn
IOQcomUFS::executeScsiSlot(uint8_t lun, const uint8_t *cdb, unsigned cdbLen,
    uint32_t len, bool write, bool authorizedWrite,
    const SgEntry *sg, uint32_t sgCount, void *cacheVa, bool isBounce)
{
	if (!cdb || cdbLen == 0u || cdbLen > 16u || len > kIOQcomUfsBounceSize) {
		return kIOReturnBadArgument;
	}
	if (len > 0u && (!sg || sgCount == 0u || sgCount > kIOQcomUfsPrdtMax)) {
		return kIOReturnBadArgument;
	}
	/* Defense-in-depth gate: never allow write/destructive opcodes without explicit authorization. */
	const uint8_t op = cdb[0];
	const bool isDestructiveOp = (write || op == 0x2au || op == 0x8au || op == 0x42u || op == 0x04u);
	if (isDestructiveOp && !authorizedWrite) {
		__atomic_add_fetch(&fStats.write_refusals, 1ULL, __ATOMIC_RELAXED);
		SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=write-refuse lun=%u op=%#x reason=unauth-gate\n",
		    lun, op);
		return kIOReturnNotWritable;
	}

	uint32_t slot = 0u;
	uint8_t tag = 0u;
	IOReturn allocRc = allocSlot(&slot, &tag);
	if (allocRc != kIOReturnSuccess) {
		return allocRc;
	}

	const uint32_t bit = (1u << slot);
	const uint32_t utrdOff = kIOQcomUfsDescUtrlOff + slot * (uint32_t)sizeof(UfsUtrd);
	const uint32_t ucdOff  = kIOQcomUfsDescUcdOff + slot * kIOQcomUfsUcdStride;
	UfsUtrd *utrd = (UfsUtrd *)(fDescVa + utrdOff);
	UfsUcd *ucd   = (UfsUcd *)(fDescVa + ucdOff);
	uint64_t ucdPa = fDescPa + ucdOff;

	memset(utrd, 0, sizeof(*utrd));
	memset(ucd, 0, offsetof(UfsUcd, prdt));

	ucd->cmd[0]  = 0x01u;
	ucd->cmd[1]  = len ? (write ? 0x20u : 0x40u) : 0x00u;
	ucd->cmd[2]  = lun;
	ucd->cmd[3]  = tag;
	ucd->cmd[12] = (uint8_t)(len >> 24);
	ucd->cmd[13] = (uint8_t)(len >> 16);
	ucd->cmd[14] = (uint8_t)(len >> 8);
	ucd->cmd[15] = (uint8_t)len;
	memcpy(&ucd->cmd[16], cdb, cdbLen);

	utrd->dw0    = (1u << 28) | ((len ? (write ? 1u : 2u) : 0u) << 25) | (1u << 24);
	utrd->dw2    = 0x0fu;
	utrd->ucdba  = (uint32_t)ucdPa;
	utrd->ucdbau = (uint32_t)(ucdPa >> 32);
	utrd->resp   = ((512u / 4u) << 16) | (512u / 4u);
	if (len) {
		for (uint32_t n = 0u; n < sgCount; ++n) {
			ucd->prdt[n].addrLo = (uint32_t)sg[n].pa;
			ucd->prdt[n].addrHi = (uint32_t)(sg[n].pa >> 32);
			ucd->prdt[n].rsvd   = 0u;
			ucd->prdt[n].dbc    = sg[n].len - 1u;
		}
		utrd->prdt = ((1024u / 4u) << 16) | sgCount;
	}

	/* Zero descriptor cache flushes when fDescWcomb == true! */
	if (!fDescWcomb) {
		if (fCacheOpt) {
			descClean(utrdOff, sizeof(*utrd));
			descClean(ucdOff, 16u + cdbLen);
			descSync(ucdOff + (uint32_t)offsetof(UfsUcd, resp), sizeof(ucd->resp));
			if (len) {
				descClean(ucdOff + (uint32_t)offsetof(UfsUcd, prdt),
				    sgCount * (uint32_t)sizeof(ucd->prdt[0]));
			}
		} else {
			descSync(utrdOff, sizeof(*utrd));
			descSync(ucdOff, sizeof(*ucd));
		}
	}
	if (len && cacheVa) {
		if (fCacheOpt && write) {
			CleanPoC_DcacheRegion((vm_offset_t)cacheVa, (size_t)len);
		} else {
			FlushPoC_DcacheRegion((vm_offset_t)cacheVa, (size_t)len);
		}
	}
	ufsMemoryBarrier();

	bool canSleep = ml_get_interrupts_enabled() && !ml_at_interrupt_context() &&
	    get_preemption_level() == 0;
	bool irqActive = __atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE);
	bool useIrq = irqActive && canSleep;

	uint64_t cmdT0 = mach_absolute_time();
	{
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSlotLock);
		fSlotDoneMask &= ~bit;
		fInFlightMask |= bit;
		uint32_t inFlight = (uint32_t)__builtin_popcount(fInFlightMask);
		if (inFlight > fMaxInFlight) {
			fMaxInFlight = inFlight;
		}
		write32(kIOQcomUfsRegUtrldbr, bit);
		IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
	}

	uint64_t deadline = 0ULL;
	nanoseconds_to_absolutetime(kUfsCmdTimeoutNs, &deadline);
	deadline += cmdT0;

	bool sleepable = !useIrq && fWaitSleep && fStorageActive && canSleep;
	uint64_t spinUntil = 0ULL, sleepInterval = 0ULL;
	if (sleepable) {
		nanoseconds_to_absolutetime(kUfsCmdSpinNs, &spinUntil);
		spinUntil += cmdT0;
		nanoseconds_to_absolutetime(kUfsCmdSleepNs, &sleepInterval);
	}

	for (;;) {
		if (useIrq && !__atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE)) {
			useIrq = false;
		}
		if (useIrq) {
			IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSlotLock);
			bool done = ((fSlotDoneMask & bit) != 0u) ||
			    ((read32(kIOQcomUfsRegUtrldbr) & bit) == 0u);
			if (done) {
				fInFlightMask &= ~bit;
				fSlotDoneMask |= bit;
				IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
				break;
			}
			uint64_t now = mach_absolute_time();
			if (now > deadline) {
				fInFlightMask &= ~bit;
				uint32_t peerWake = fInFlightMask;
				__atomic_store_n(&fIrqEnabled, false, __ATOMIC_RELEASE);
				write32(kIOQcomUfsRegIe, 0u);
				write32(kIOQcomUfsRegUtrlclr, ~bit);
				while (peerWake != 0u) {
					uint32_t ps = (uint32_t)__builtin_ctz(peerWake);
					peerWake &= ~(1u << ps);
					thread_wakeup((event_t)&fSlotWaitChan[ps]);
				}
				IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
				freeSlot(slot);
				(void)disableAutoHibernate("scsi-timeout");
				SWEET_LOG_WARN("SWEET UFS: planID=U2 phase=irq-fallback reason=timeout op=%#x slot=%u\n", op, slot);
				SWEET_LOG_ERROR("SWEET UFS: command %#x lun=%u slot=%u timed out\n", op, lun, slot);
				return kIOReturnTimeout;
			}
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&fSlotWaitChan[slot], THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
			IOSimpleLockUnlockEnableInterrupt(fSlotLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			if ((read32(kIOQcomUfsRegUtrldbr) & bit) == 0u) {
				break;
			}
			uint64_t now = mach_absolute_time();
			if (now > deadline) {
				write32(kIOQcomUfsRegUtrlclr, ~bit);
				freeSlot(slot);
				(void)disableAutoHibernate("scsi-timeout");
				SWEET_LOG_ERROR("SWEET UFS: command %#x lun=%u slot=%u timed out\n", op, lun, slot);
				return kIOReturnTimeout;
			}
			if (sleepable && now >= spinUntil) {
				uint64_t rem = deadline - now;
				uint64_t wake = now + ((sleepInterval < rem) ? sleepInterval : rem);
				if (assert_wait_deadline_with_leeway((event_t)&fSlotWaitChan[slot], THREAD_UNINT,
				    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0) == THREAD_WAITING) {
					thread_block(THREAD_CONTINUE_NULL);
				}
			} else {
				delay(1);
			}
		}
	}
	ufsReadBarrier();

	if (useIrq) {
		__atomic_add_fetch(&fStats.irq_cmds, 1ULL, __ATOMIC_RELAXED);
	} else {
		__atomic_add_fetch(&fStats.poll_cmds, 1ULL, __ATOMIC_RELAXED);
		if (!irqActive) {
			uint32_t isVal = read32(kIOQcomUfsRegIs);
			if (isVal != 0u) {
				write32(kIOQcomUfsRegIs, isVal);
				if (isVal & (kIOQcomUfsIsUhesBit | kIOQcomUfsIsUhxsBit)) {
					observeInterruptStatus(isVal);
				}
			}
		}
	}

	if (!fDescWcomb) {
		descSync(utrdOff, sizeof(*utrd));
		if (fCacheOpt) {
			descSync(ucdOff + (uint32_t)offsetof(UfsUcd, resp), sizeof(ucd->resp));
		} else {
			descSync(ucdOff, sizeof(*ucd));
		}
	}
	if (len && cacheVa && !(fCacheOpt && write)) {
		FlushPoC_DcacheRegion((vm_offset_t)cacheVa, (size_t)len);
	}

	uint32_t ocs = utrd->dw2 & 0xffu;
	uint8_t rsp0 = ucd->resp[0], rsp6 = ucd->resp[6], rsp7 = ucd->resp[7];
	freeSlot(slot);

	if (ocs != 0u || rsp0 != 0x21u || rsp6 != 0u || rsp7 != 0u) {
		if (!(op == 0x00u && ocs == 0u && rsp0 == 0x21u && rsp7 == 0x02u)) {
			SWEET_LOG_WARN("SWEET UFS: cmd %#x lun=%u slot=%u failed ocs=%#x upiu=%#x rsp=%#x st=%#x\n",
			    op, lun, slot, ocs, rsp0, rsp6, rsp7);
		}
		return kIOReturnIOError;
	}

	uint64_t cmdNs = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time() - cmdT0, &cmdNs);
	uint64_t cmdUs = cmdNs / 1000ULL;
	if (op == 0x28u || op == 0x2au) {
		unsigned bucket = 4u;
		if (cmdUs < 100ULL) bucket = 0u;
		else if (cmdUs < 500ULL) bucket = 1u;
		else if (cmdUs < 2000ULL) bucket = 2u;
		else if (cmdUs < 10000ULL) bucket = 3u;
		__atomic_add_fetch(&fStats.lat_hist[bucket], 1ULL, __ATOMIC_RELAXED);
		if (isBounce) {
			__atomic_add_fetch(&fStats.bounce_cmds, 1ULL, __ATOMIC_RELAXED);
		} else {
			__atomic_add_fetch(&fStats.sg_cmds, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&fStats.sg_bytes, (uint64_t)len, __ATOMIC_RELAXED);
		}
		if (op == 0x28u) {
			__atomic_add_fetch(&fStats.rd_cmds, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&fStats.rd_bytes, (uint64_t)len, __ATOMIC_RELAXED);
			__atomic_add_fetch(&fStats.rd_us, cmdUs, __ATOMIC_RELAXED);
			atomicMaxU64(&fStats.rd_max_us, cmdUs);
		} else {
			__atomic_add_fetch(&fStats.wr_cmds, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&fStats.wr_bytes, (uint64_t)len, __ATOMIC_RELAXED);
			__atomic_add_fetch(&fStats.wr_us, cmdUs, __ATOMIC_RELAXED);
			atomicMaxU64(&fStats.wr_max_us, cmdUs);
		}
	} else if (op == 0x35u) {
		__atomic_add_fetch(&fStats.sync_cmds, 1ULL, __ATOMIC_RELAXED);
		__atomic_add_fetch(&fStats.sync_us, cmdUs, __ATOMIC_RELAXED);
		atomicMaxU64(&fStats.sync_max_us, cmdUs);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::issueReadBlocksBounceLocked(uint8_t lun, uint64_t lba, uint32_t count)
{
	if (count == 0u || count > kUfsMaxBounceBlks || lba > UINT32_MAX ||
	    lba + (uint64_t)count - 1ULL > UINT32_MAX) {
		return kIOReturnBadArgument;
	}
	uint32_t len = count * kIOQcomUfsBlockSize;
	SgEntry sg[kIOQcomUfsBounceSize / kIOQcomUfsPrdtChunk];
	uint32_t n = 0u;
	for (uint32_t done = 0u; done < len; done += kIOQcomUfsPrdtChunk, ++n) {
		uint32_t chunk = (len - done < kIOQcomUfsPrdtChunk) ? (len - done) : kIOQcomUfsPrdtChunk;
		sg[n].pa = fBouncePa + done;
		sg[n].len = chunk;
	}
	uint8_t cdb[10] = {
		0x28u, 0u,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0u, (uint8_t)(count >> 8), (uint8_t)count, 0u
	};
	return executeScsiSlot(lun, cdb, sizeof(cdb), len, false, false, sg, n, (void *)fBounceVa, true);
}

IOReturn
IOQcomUFS::issueWriteBlocksBounceLocked(uint8_t lun, uint64_t lba, uint32_t count)
{
	if (!authorizeWriteRange(lun, lba, count)) {
		__atomic_add_fetch(&fStats.write_refusals, 1ULL, __ATOMIC_RELAXED);
		SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=write-refuse lun=%u lba=%#llx cnt=%u reason=policy\n",
		    lun, (unsigned long long)lba, count);
		return kIOReturnNotWritable;
	}
	uint32_t len = count * kIOQcomUfsBlockSize;
	SgEntry sg[kIOQcomUfsBounceSize / kIOQcomUfsPrdtChunk];
	uint32_t n = 0u;
	for (uint32_t done = 0u; done < len; done += kIOQcomUfsPrdtChunk, ++n) {
		uint32_t chunk = (len - done < kIOQcomUfsPrdtChunk) ? (len - done) : kIOQcomUfsPrdtChunk;
		sg[n].pa = fBouncePa + done;
		sg[n].len = chunk;
	}
	uint8_t cdb[10] = {
		0x2au, 0u,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0u, (uint8_t)(count >> 8), (uint8_t)count, 0u
	};
	return executeScsiSlot(lun, cdb, sizeof(cdb), len, true, true, sg, n, (void *)fBounceVa, true);
}

IOReturn
IOQcomUFS::issueReadBlocksDirect(uint8_t lun, uint64_t lba, uint32_t count, void *buf)
{
	if (count == 0u || count > kUfsMaxBounceBlks || lba > UINT32_MAX ||
	    lba + (uint64_t)count - 1ULL > UINT32_MAX || !buf) {
		return kIOReturnBadArgument;
	}
	uint32_t len = count * kIOQcomUfsBlockSize;
	SgEntry sg[kIOQcomUfsPrdtMax];
	uint32_t sgCount = 0u;
	if (!buildDirectSg(buf, len, sg, kIOQcomUfsPrdtMax, &sgCount)) {
		return kIOReturnUnsupported;
	}
	uint8_t cdb[10] = {
		0x28u, 0u,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0u, (uint8_t)(count >> 8), (uint8_t)count, 0u
	};
	return executeScsiSlot(lun, cdb, sizeof(cdb), len, false, false, sg, sgCount, buf, false);
}

IOReturn
IOQcomUFS::issueWriteBlocksDirect(uint8_t lun, uint64_t lba, uint32_t count, const void *buf)
{
	if (!authorizeWriteRange(lun, lba, count)) {
		__atomic_add_fetch(&fStats.write_refusals, 1ULL, __ATOMIC_RELAXED);
		SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=write-refuse lun=%u lba=%#llx cnt=%u reason=policy\n",
		    lun, (unsigned long long)lba, count);
		return kIOReturnNotWritable;
	}
	if (!buf) return kIOReturnBadArgument;
	uint32_t len = count * kIOQcomUfsBlockSize;
	SgEntry sg[kIOQcomUfsPrdtMax];
	uint32_t sgCount = 0u;
	if (!buildDirectSg(buf, len, sg, kIOQcomUfsPrdtMax, &sgCount)) {
		return kIOReturnUnsupported;
	}
	uint8_t cdb[10] = {
		0x2au, 0u,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0u, (uint8_t)(count >> 8), (uint8_t)count, 0u
	};
	return executeScsiSlot(lun, cdb, sizeof(cdb), len, true, true, sg, sgCount, const_cast<void *>(buf), false);
}

IOReturn
IOQcomUFS::issueSyncCache(uint8_t lun, bool fromLogThread)
{
	static const uint8_t cdb[10] = { 0x35u };
	uint64_t t0 = fromLogThread ? mach_absolute_time() : 0ULL;
	IOReturn rc = executeScsiSlot(lun, cdb, sizeof(cdb), 0u, false, false, NULL, 0u, NULL, true);
	if (fromLogThread && rc == kIOReturnSuccess) {
		uint64_t ns = 0ULL;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_add_fetch(&fStats.log_sync_cmds, 1ULL, __ATOMIC_RELAXED);
		__atomic_add_fetch(&fStats.log_sync_us, ns / 1000ULL, __ATOMIC_RELAXED);
	}
	return rc;
}

IOReturn
IOQcomUFS::scanLunGptLocked(uint8_t lun, const char *rootName, bool rootRw,
    const char *rwPartsCsv, uint32_t *addedOut)
{
	if (addedOut) *addedOut = 0u;
	static const uint8_t tur[6] = { 0x00u };
	IOReturn rc = kIOReturnIOError;
	for (int i = 0; i < 3; ++i) {
		rc = executeScsiSlot(lun, tur, sizeof(tur), 0u, false, false, NULL, 0u, NULL, true);
		if (rc == kIOReturnSuccess) break;
	}
	if (rc != kIOReturnSuccess) {
		return rc;
	}

	rc = issueReadBlocksBounceLocked(lun, 1ULL, 1u);
	if (rc != kIOReturnSuccess) return rc;

	const uint8_t *b = (const uint8_t *)fBounceVa;
	if (memcmp(b, "EFI PART", 8) != 0) {
		return kIOReturnNotFound;
	}

	uint64_t entryLba = 0ULL;
	uint32_t nent = 0u, esz = 0u;
	memcpy(&entryLba, b + 72, 8);
	memcpy(&nent, b + 80, 4);
	memcpy(&esz, b + 84, 4);
	if (esz != 128u || nent == 0u || (uint64_t)nent * (uint64_t)esz > kIOQcomUfsBounceSize) {
		return kIOReturnUnsupported;
	}

	uint32_t entryBlocks = (uint32_t)(((uint64_t)nent * (uint64_t)esz + kIOQcomUfsBlockSize - 1ULL) /
	    kIOQcomUfsBlockSize);
	rc = issueReadBlocksBounceLocked(lun, entryLba, entryBlocks);
	if (rc != kIOReturnSuccess) return rc;

	uint32_t added = 0u;
	for (uint32_t i = 0u; i < nent; ++i) {
		const uint8_t *e = b + (size_t)i * esz;
		/* Skip empty GPT entries (all-zero type GUID). */
		bool emptyGuid = true;
		for (unsigned g = 0u; g < 16u; ++g) {
			if (e[g] != 0u) { emptyGuid = false; break; }
		}
		if (emptyGuid) continue;

		uint64_t first = 0ULL, last = 0ULL;
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (last < first) continue;

		char name[40];
		unsigned c = 0u;
		for (; c < 36u; ++c) {
			uint16_t ch = (uint16_t)(e[56 + 2u * c] | ((uint16_t)e[57 + 2u * c] << 8));
			if (ch == 0u || ch > 0x7fu) break;
			name[c] = (char)ch;
		}
		name[c] = '\0';
		if (c == 0u) continue;

		if (fPartitionCount >= kIOQcomUfsMaxPartitions) {
			SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=gpt-scan detail=table-full max=%u\n",
			    kIOQcomUfsMaxPartitions);
			break;
		}

		bool hardRo = isHardReadOnlyPartitionName(name);
		bool wantRwByRoot = (rootRw && lun == 0u && rootName && strcmp(name, rootName) == 0);
		bool wantRwByCsv  = csvListContainsName(rwPartsCsv, name);
		bool allowRw = false;
		if (wantRwByRoot || wantRwByCsv) {
			if (hardRo) {
				SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=policy-refuse part=%s lun=%u reason=hard-ro\n",
				    name, lun);
			} else {
				allowRw = true;
			}
		}

		sweet_ufs_part_info_t &dst = fPartitions[fPartitionCount];
		memset(&dst, 0, sizeof(dst));
		dst.lun         = lun;
		dst.writable    = allowRw ? 1u : 0u;
		dst.hard_ro     = hardRo ? 1u : 0u;
		dst.first_block = first;
		dst.block_count = last - first + 1ULL;
		strlcpy(dst.name, name, sizeof(dst.name));

		if (lun == 0u && rootName && strcmp(name, rootName) == 0 && fRootPartIndex < 0) {
			fRootPartIndex = (int)fPartitionCount;
		}
		fPartitionCount++;
		added++;
	}
	if (addedOut) *addedOut = added;
	return kIOReturnSuccess;
}

void
IOQcomUFS::recordLockWait(uint64_t waitStartTicks)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time() - waitStartTicks, &ns);
	uint64_t us = ns / 1000ULL;
	if (us >= 10ULL) {
		__atomic_add_fetch(&fStats.lock_waits, 1ULL, __ATOMIC_RELAXED);
		__atomic_add_fetch(&fStats.lock_wait_us, us, __ATOMIC_RELAXED);
		atomicMaxU64(&fStats.lock_wait_max_us, us);
	}
}

/* ---- Storage Activation (DMA + Takeover + Multi-LUN GPT + AH8) ---- */

IOReturn
IOQcomUFS::activateStorage(sweet_ufs_part_info_t *rootOut, bool *ssdAttrsOut)
{
	if (!fLock) return kIOReturnNotReady;

	char rootName[64];
	strlcpy(rootName, "userdata", sizeof(rootName));
	(void)PE_parse_boot_argn("ufsroot", rootName, sizeof(rootName));

	uint32_t rwFlag = 0u, cacheFlag = 1u, waitFlag = 0u, ssdFlag = 1u;
	uint32_t irqFlag = 1u, wcombFlag = 1u, sgFlag = 1u, qdArg = kIOQcomUfsCommandPool;
	(void)PE_parse_boot_argn("ufsrw", &rwFlag, sizeof(rwFlag));
	(void)PE_parse_boot_argn("ufscache", &cacheFlag, sizeof(cacheFlag));
	(void)PE_parse_boot_argn("ufswait", &waitFlag, sizeof(waitFlag));
	(void)PE_parse_boot_argn("ufsssd", &ssdFlag, sizeof(ssdFlag));
	(void)PE_parse_boot_argn("ufsirq", &irqFlag, sizeof(irqFlag));
	(void)PE_parse_boot_argn("ufswcomb", &wcombFlag, sizeof(wcombFlag));
	(void)PE_parse_boot_argn("ufssg", &sgFlag, sizeof(sgFlag));
	(void)PE_parse_boot_argn("ufsqd", &qdArg, sizeof(qdArg));

	char rwPartsCsv[128];
	rwPartsCsv[0] = '\0';
	(void)PE_parse_boot_argn("ufsrwparts", rwPartsCsv, sizeof(rwPartsCsv));

	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (fStorageActive) {
		if (rootOut && fRootPartIndex >= 0) *rootOut = fPartitions[fRootPartIndex];
		if (ssdAttrsOut) *ssdAttrsOut = fSsdAttrs;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}

	uint32_t cap = read32(kIOQcomUfsRegCap);
	uint32_t hwSlots = (cap & kIOQcomUfsCapNutrsMask) + 1u;
	if (hwSlots == 0u || hwSlots > kIOQcomUfsMaxSlots) hwSlots = kIOQcomUfsMaxSlots;
	if (qdArg == 0u) qdArg = 1u;
	if (qdArg > hwSlots) qdArg = hwSlots;

	fCacheOpt        = (cacheFlag != 0u);
	fWaitSleep       = (waitFlag == 1u);
	fSsdAttrs        = (ssdFlag != 0u);
	fDirectSgEnabled = (sgFlag != 0u);
	fQueueDepth      = qdArg;
	fSlotLimitMask   = (qdArg >= 32u) ? 0xffffffffu : ((1u << qdArg) - 1u);
	bool wantWcomb   = (wcombFlag != 0u);
	bool cap64       = ((cap & kIOQcomUfsCap64AsBit) != 0u);
	fCap64As         = cap64;
	mach_vm_address_t physMask = cap64 ? 0ULL : 0xffffffffULL;

	IOOptionBits descOpts = kIODirectionInOut | kIOMemoryPhysicallyContiguous |
	    kIOMemoryMapperNone | (wantWcomb ? (IOOptionBits)kIOMapWriteCombineCache : 0u);
	IOBufferMemoryDescriptor *descBmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, descOpts, (mach_vm_size_t)kIOQcomUfsDescTotalSize, physMask);
	if (!descBmd) {
		IOLockUnlock(fLock);
		SWEET_LOG_ERROR("SWEET UFS: planID=U2 phase=activate result=%d detail=desc-alloc-failed\n",
		    kIOReturnNoMemory);
		return kIOReturnNoMemory;
	}
	if (!descBmd->getBytesNoCopy() || descBmd->getLength() < kIOQcomUfsDescTotalSize ||
	    descBmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		descBmd->release();
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	IOByteCount descSegLen = 0u;
	IOPhysicalAddress descPa = descBmd->getPhysicalSegment(0, &descSegLen, kIOMemoryMapperNone);
	if (!descPa || descSegLen < kIOQcomUfsDescTotalSize || (descPa & 0xfffULL) != 0ULL) {
		descBmd->complete(kIODirectionInOut);
		descBmd->release();
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}

	IOBufferMemoryDescriptor *bounceBmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
	    (mach_vm_size_t)kIOQcomUfsBounceSize, physMask);
	if (!bounceBmd) {
		descBmd->complete(kIODirectionInOut);
		descBmd->release();
		IOLockUnlock(fLock);
		SWEET_LOG_ERROR("SWEET UFS: planID=U2 phase=activate result=%d detail=bounce-alloc-failed\n",
		    kIOReturnNoMemory);
		return kIOReturnNoMemory;
	}
	if (!bounceBmd->getBytesNoCopy() || bounceBmd->getLength() < kIOQcomUfsBounceSize ||
	    bounceBmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		bounceBmd->release();
		descBmd->complete(kIODirectionInOut);
		descBmd->release();
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}
	IOByteCount bounceSegLen = 0u;
	IOPhysicalAddress bouncePa = bounceBmd->getPhysicalSegment(0, &bounceSegLen, kIOMemoryMapperNone);
	if (!bouncePa || bounceSegLen < kIOQcomUfsBounceSize || (bouncePa & 0xfffULL) != 0ULL) {
		bounceBmd->complete(kIODirectionInOut);
		bounceBmd->release();
		descBmd->complete(kIODirectionInOut);
		descBmd->release();
		IOLockUnlock(fLock);
		return kIOReturnNoMemory;
	}

	fDescMem   = descBmd;
	fDescVa    = (vm_offset_t)descBmd->getBytesNoCopy();
	fDescPa    = (uint64_t)descPa;
	fDescWcomb = wantWcomb;
	memset((void *)fDescVa, 0, kIOQcomUfsDescTotalSize);

	fBounceMem = bounceBmd;
	fBounceVa  = (vm_offset_t)bounceBmd->getBytesNoCopy();
	fBouncePa  = (uint64_t)bouncePa;
	memset((void *)fBounceVa, 0, kIOQcomUfsBounceSize);

	IOReturn rc = takeOverHostLocked();
	if (rc != kIOReturnSuccess) {
		IOLockUnlock(fLock);
		return rc;
	}

	/* Probe UniPro link state and upgrade 1/1 -> 2/2 lanes while link is awake and AH8 is off. */
	UniProLinkInfo linkInfo;
	probeUniProLinkLocked(&linkInfo);
	upgradeUniProLanesLocked(&linkInfo);

	/* Scan LUN 0 (required root), LUN 4 (firmware), and LUN 5 (modem EFS). */
	fPartitionCount = 0u;
	fRootPartIndex = -1;
	uint32_t l0 = 0u, l4 = 0u, l5 = 0u;
	rc = scanLunGptLocked(0u, rootName, (rwFlag != 0u), rwPartsCsv, &l0);
	if (rc != kIOReturnSuccess || fRootPartIndex < 0) {
		IOLockUnlock(fLock);
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=gpt-scan result=%d detail=root-not-found root=%s\n",
		    (rc != kIOReturnSuccess) ? rc : kIOReturnNotFound, rootName);
		return (rc != kIOReturnSuccess) ? rc : kIOReturnNotFound;
	}
	(void)scanLunGptLocked(4u, rootName, false, rwPartsCsv, &l4);
	(void)scanLunGptLocked(5u, rootName, false, rwPartsCsv, &l5);

	/* Read-only proof on LUN 4 modem_a (FAT BPB 0x55AA) & LUN 5 modemst1/fsg presence. */
	bool hasModemA = false, modemAFatOk = false;
	uint32_t efsFound = 0u, rwCount = 0u;
	for (uint32_t i = 0u; i < fPartitionCount; ++i) {
		const sweet_ufs_part_info_t &p = fPartitions[i];
		if (p.writable) rwCount++;
		if (p.lun == 4u && strcmp(p.name, "modem_a") == 0) {
			hasModemA = true;
			if (issueReadBlocksBounceLocked(4u, p.first_block, 1u) == kIOReturnSuccess) {
				const uint8_t *sec0 = (const uint8_t *)fBounceVa;
				modemAFatOk = (sec0[510] == 0x55u && sec0[511] == 0xAAu);
			}
		} else if (p.lun == 5u && (strcmp(p.name, "modemst1") == 0 ||
		    strcmp(p.name, "modemst2") == 0 || strcmp(p.name, "fsg") == 0 ||
		    strcmp(p.name, "fsc") == 0)) {
			efsFound++;
		}
	}

	__atomic_store_n(&fPartitionCount, fPartitionCount, __ATOMIC_RELEASE);
	__atomic_store_n(&fStorageActive, true, __ATOMIC_RELEASE);
	sweet_ufs_part_info_t rootCopy = fPartitions[fRootPartIndex];
	uint32_t totalParts = fPartitionCount;
	uint64_t dmaPaCopy = fDescPa;
	bool ssdCopy = fSsdAttrs;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET UFS: planID=U1 phase=gpt-scan result=0 parts=%u(l0=%u,l4=%u,l5=%u) rw=%u root=%s(l0,rw=%u) modem_a=%u(fat=%u) efs=%u dma=%#llx\n",
	    totalParts, l0, l4, l5, rwCount, rootCopy.name, (unsigned)rootCopy.writable,
	    hasModemA ? 1u : 0u, modemAFatOk ? 1u : 0u, efsFound,
	    (unsigned long long)dmaPaCopy);

	/* Arm GIC SPI 265 (INTID 297) direct IRQ completion before rootfs mount I/O begins. */
	setupInterrupts(irqFlag != 0u);

	if (rootOut) *rootOut = rootCopy;
	if (ssdAttrsOut) *ssdAttrsOut = ssdCopy;

	(void)enableAutoHibernate(kIOQcomUfsAh8DefaultMs);
	notifyStorageReadyCallbacks();
	return kIOReturnSuccess;
}

/* ---- IOBlockStorageDevice-Style Public Methods ---- */

IOReturn
IOQcomUFS::reportBlockSize(uint64_t *blockSizeOut) const
{
	if (!blockSizeOut) return kIOReturnBadArgument;
	*blockSizeOut = kIOQcomUfsBlockSize;
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::reportMaxReadTransfer(uint64_t *maxBytesOut) const
{
	if (!maxBytesOut) return kIOReturnBadArgument;
	*maxBytesOut = kIOQcomUfsBounceSize;
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::reportMaxWriteTransfer(uint64_t *maxBytesOut) const
{
	if (!maxBytesOut) return kIOReturnBadArgument;
	*maxBytesOut = kIOQcomUfsBounceSize;
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::reportIsSolidState(bool *isSsdOut) const
{
	if (!isSsdOut) return kIOReturnBadArgument;
	*isSsdOut = true;
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::reportCommandPoolSize(uint32_t *depthOut) const
{
	if (!depthOut) return kIOReturnBadArgument;
	*depthOut = fQueueDepth ? fQueueDepth : kIOQcomUfsCommandPool;
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::doSyncReadWrite(uint8_t lun, uint64_t blockStart, uint32_t blockCount,
    void *buffer, bool isWrite)
{
	if (!buffer || blockCount == 0u) return kIOReturnBadArgument;
	if (!__atomic_load_n(&fStorageActive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}

	uint8_t *p = (uint8_t *)buffer;
	IOReturn rc = kIOReturnSuccess;
	uint32_t done = 0u;
	while (done < blockCount) {
		uint32_t chunk = blockCount - done;
		if (chunk > kUfsMaxBounceBlks) chunk = kUfsMaxBounceBlks;
		uint64_t lba = blockStart + done;
		uint8_t *chunkPtr = p + (size_t)done * kIOQcomUfsBlockSize;

		if (isWrite && !authorizeWriteRange(lun, lba, chunk)) {
			__atomic_add_fetch(&fStats.write_refusals, 1ULL, __ATOMIC_RELAXED);
			SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=write-refuse lun=%u lba=%#llx cnt=%u reason=policy\n",
			    lun, (unsigned long long)lba, chunk);
			rc = kIOReturnNotWritable;
			break;
		}

		/* U3 fast path: zero-copy direct Scatter-Gather PRDT, ZERO bounce lock! */
		rc = isWrite ? issueWriteBlocksDirect(lun, lba, chunk, chunkPtr)
		             : issueReadBlocksDirect(lun, lba, chunk, chunkPtr);
		if (rc == kIOReturnUnsupported) {
			/* Fallback path: bounce buffer (only for unaligned/non-kernel VAs or ufssg=0). */
			uint64_t lkT0 = mach_absolute_time();
			IOLockLock(fBounceLock);
			recordLockWait(lkT0);
			uint32_t bytes = chunk * kIOQcomUfsBlockSize;
			void *bounce = (void *)fBounceVa;
			if (isWrite) {
				memcpy(bounce, chunkPtr, bytes);
				rc = issueWriteBlocksBounceLocked(lun, lba, chunk);
			} else {
				rc = issueReadBlocksBounceLocked(lun, lba, chunk);
				if (rc == kIOReturnSuccess) {
					memcpy(chunkPtr, bounce, bytes);
				}
			}
			IOLockUnlock(fBounceLock);
		}
		if (rc != kIOReturnSuccess) break;
		done += chunk;
	}
	return rc;
}

IOReturn
IOQcomUFS::doAsyncReadWrite(uint8_t lun, uint64_t blockStart, uint32_t blockCount,
    void *buffer, bool isWrite, IOQcomUFSCompletion completion, void *context)
{
	IOReturn rc = doSyncReadWrite(lun, blockStart, blockCount, buffer, isWrite);
	if (completion) {
		uint64_t actual = (rc == kIOReturnSuccess) ?
		    ((uint64_t)blockCount * kIOQcomUfsBlockSize) : 0ULL;
		completion(context, rc, actual);
	}
	return rc;
}

IOReturn
IOQcomUFS::doSynchronizeCache(uint8_t lun, bool fromLogThread)
{
	if (!__atomic_load_n(&fStorageActive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	return issueSyncCache(lun, fromLogThread);
}

IOReturn
IOQcomUFS::doReadWritePartitionBytes(uint8_t lun, uint64_t partFirstBlock,
    uint64_t partBlockCount, uint64_t byteOffset, void *buffer, uint32_t byteLen, bool isWrite)
{
	if (byteLen == 0u) return kIOReturnSuccess;
	if (!buffer || !fBounceLock) return kIOReturnBadArgument;

	uint64_t partBytes = partBlockCount * (uint64_t)kIOQcomUfsBlockSize;
	if (byteOffset > partBytes || (uint64_t)byteLen > partBytes - byteOffset) {
		return kIOReturnBadArgument;
	}
	if (!__atomic_load_n(&fStorageActive, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}

	/* U3 fast path: 4 KiB block-aligned I/O bypasses bounce lock & RMW completely! */
	if ((byteOffset % kIOQcomUfsBlockSize) == 0u && (byteLen % kIOQcomUfsBlockSize) == 0u) {
		return doSyncReadWrite(lun, partFirstBlock + (byteOffset / kIOQcomUfsBlockSize),
		    byteLen / kIOQcomUfsBlockSize, buffer, isWrite);
	}

	/* Fallback path for unaligned 512-byte offset/length edges (serialized RMW on fBounceLock). */
	uint64_t lkT0 = mach_absolute_time();
	IOLockLock(fBounceLock);
	recordLockWait(lkT0);

	uint8_t *vaddr = (uint8_t *)buffer;
	uint8_t *bounce = (uint8_t *)fBounceVa;
	IOReturn rc = kIOReturnSuccess;
	uint32_t done = 0u;
	while (done < byteLen) {
		uint64_t pos = byteOffset + done;
		uint64_t relLba = pos / kIOQcomUfsBlockSize;
		uint32_t skip = (uint32_t)(pos % kIOQcomUfsBlockSize);
		uint32_t rem = byteLen - done;
		uint32_t cap = kIOQcomUfsBounceSize - skip;
		uint32_t want = (rem < cap) ? rem : cap;
		uint32_t blocks = (skip + want + kIOQcomUfsBlockSize - 1u) / kIOQcomUfsBlockSize;
		uint64_t absLba = partFirstBlock + relLba;

		if (!isWrite) {
			rc = issueReadBlocksBounceLocked(lun, absLba, blocks);
			if (rc == kIOReturnSuccess) {
				memcpy(vaddr + done, bounce + skip, want);
			}
		} else {
			if (!authorizeWriteRange(lun, absLba, blocks)) {
				__atomic_add_fetch(&fStats.write_refusals, 1ULL, __ATOMIC_RELAXED);
				SWEET_LOG_WARN("SWEET UFS: planID=U1 phase=write-refuse lun=%u lba=%#llx cnt=%u reason=policy\n",
				    lun, (unsigned long long)absLba, blocks);
				rc = kIOReturnNotWritable;
				break;
			}
			if (skip != 0u || (want % kIOQcomUfsBlockSize) != 0u) {
				rc = issueReadBlocksBounceLocked(lun, absLba, blocks);
			}
			if (rc == kIOReturnSuccess) {
				memcpy(bounce + skip, vaddr + done, want);
				rc = issueWriteBlocksBounceLocked(lun, absLba, blocks);
			}
		}
		if (rc != kIOReturnSuccess) break;
		done += want;
	}
	IOLockUnlock(fBounceLock);
	return rc;
}

/* ---- Multi-LUN Partition Lookup & Read-Only Kernel API ---- */

IOReturn
IOQcomUFS::findPartition(const char *name, int lunFilter, sweet_ufs_part_info_t *out)
{
	if (!name || name[0] == '\0' || !out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fStorageActive) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	for (uint32_t i = 0u; i < fPartitionCount; ++i) {
		const sweet_ufs_part_info_t &p = fPartitions[i];
		if (lunFilter >= 0 && (int)p.lun != lunFilter) continue;
		if (strcmp(p.name, name) == 0) {
			*out = p;
			IOLockUnlock(fLock);
			return kIOReturnSuccess;
		}
	}
	IOLockUnlock(fLock);
	return kIOReturnNotFound;
}

IOReturn
IOQcomUFS::readPartitionBytes(const char *name, uint64_t byteOffset, void *buffer,
    uint32_t byteLen, uint32_t *actualOut)
{
	if (actualOut) *actualOut = 0u;
	if (!name || !buffer) return kIOReturnBadArgument;
	sweet_ufs_part_info_t part;
	IOReturn rc = findPartition(name, -1, &part);
	if (rc != kIOReturnSuccess) return rc;

	uint64_t partBytes = part.block_count * (uint64_t)kIOQcomUfsBlockSize;
	if (byteOffset >= partBytes) return kIOReturnSuccess;
	uint64_t avail = partBytes - byteOffset;
	uint32_t toRead = ((uint64_t)byteLen < avail) ? byteLen : (uint32_t)avail;
	if (toRead == 0u) return kIOReturnSuccess;

	rc = doReadWritePartitionBytes(part.lun, part.first_block, part.block_count,
	    byteOffset, buffer, toRead, false);
	if (rc == kIOReturnSuccess && actualOut) {
		*actualOut = toRead;
	}
	return rc;
}

/* ---- Auto-Hibernate8 Control ---- */

IOReturn
IOQcomUFS::enableAutoHibernate(uint32_t idleMs)
{
	int requested = (int)idleMs;
	(void)PE_parse_boot_argn("sweetufsah8", &requested, sizeof(requested));
	if (requested == 0) {
		SWEET_LOG_INFO("SWEET UFS: planID=L2-4b phase=ah8-skip result=0 detail=boot-arg-disabled writes=%u\n",
		    fAhitWriteCount);
		return kIOReturnSuccess;
	}
	if (requested < (int)kIOQcomUfsAh8MinMs || requested > (int)kIOQcomUfsAh8MaxMs) {
		SWEET_LOG_WARN("SWEET UFS: planID=L2-4b phase=ah8-enable result=%d detail=invalid-ms ms=%d\n",
		    kIOReturnBadArgument, requested);
		return kIOReturnBadArgument;
	}
	uint32_t ms = (uint32_t)requested;

	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping || !fBase) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}

	uint32_t ver = read32(kIOQcomUfsRegVer);
	uint32_t cap = read32(kIOQcomUfsRegCap);
	uint32_t hce = read32(kIOQcomUfsRegHce);
	uint32_t hcs = read32(kIOQcomUfsRegHcs);
	bool capAh8  = ((cap & kIOQcomUfsCapAh8Bit) != 0u);
	bool hceOn   = ((hce & kIOQcomUfsHceEnableBit) != 0u);
	bool linkRdy = ((hcs & (kIOQcomUfsHcsDpBit | kIOQcomUfsHcsUtrlRdy)) ==
	                (kIOQcomUfsHcsDpBit | kIOQcomUfsHcsUtrlRdy));
	if (ver < kIOQcomUfsMinAh8Ver || !capAh8 || !hceOn || !linkRdy) {
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET UFS: planID=L2-4b phase=ah8-refuse result=%d ver=%#x ah8=%u hce=%#x hcs=%#x\n",
		    kIOReturnUnsupported, ver, capAh8 ? 1u : 0u, hce, hcs);
		return kIOReturnUnsupported;
	}

	bool idle = false;
	for (unsigned tries = 0u; tries < 100u; ++tries) {
		uint32_t tr = read32(kIOQcomUfsRegUtrldbr);
		uint32_t tm = read32(kIOQcomUfsRegUtmrldbr);
		if (tr == 0u && tm == 0u) {
			idle = true;
			break;
		}
		delay(100);
	}
	if (!idle) {
		IOLockUnlock(fLock);
		SWEET_LOG_WARN("SWEET UFS: planID=L2-4b phase=ah8-refuse result=%d detail=doorbell-busy\n",
		    kIOReturnBusy);
		return kIOReturnBusy;
	}

	uint32_t before = read32(kIOQcomUfsRegAhit);
	uint32_t want   = encodeAhitMs(ms);
	writeAhitLocked(want);
	uint32_t after  = read32(kIOQcomUfsRegAhit);
	if (after != want) {
		writeAhitLocked(0u);
		fAh8Configured = false;
		fAh8IdleMs = 0u;
		fAh8AhitValue = 0u;
		uint32_t wrs = fAhitWriteCount;
		IOLockUnlock(fLock);
		SWEET_LOG_ERROR("SWEET UFS: planID=L2-4b phase=ah8-enable result=%d detail=readback-mismatch want=%#x got=%#x writes=%u\n",
		    kIOReturnIOError, want, after, wrs);
		return kIOReturnIOError;
	}

	fAh8Configured = true;
	fAh8IdleMs     = ms;
	fAh8AhitValue  = want;
	uint32_t wrs   = fAhitWriteCount;
	IOLockUnlock(fLock);

	setProperty("SweetUfsAH8Ms", (unsigned long long)ms, 32);
	SWEET_LOG_INFO("SWEET UFS: planID=L2-4b phase=ah8-enable result=0 ms=%u ahit=%#x->%#x ver=%#x writes=%u\n",
	    ms, before, after, ver, wrs);
	return kIOReturnSuccess;
}

IOReturn
IOQcomUFS::disableAutoHibernate(const char *reason)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fBase || !fAh8Configured) {
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	uint32_t before = read32(kIOQcomUfsRegAhit);
	writeAhitLocked(0u);
	uint32_t after  = read32(kIOQcomUfsRegAhit);
	fAh8Configured  = false;
	fAh8IdleMs      = 0u;
	fAh8AhitValue   = 0u;
	uint32_t wrs    = fAhitWriteCount;
	uint32_t enters = __atomic_load_n(&fHibern8Enters, __ATOMIC_ACQUIRE);
	uint32_t exits  = __atomic_load_n(&fHibern8Exits, __ATOMIC_ACQUIRE);
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET UFS: planID=L2-4b phase=ah8-disable result=0 reason=%s ahit=%#x->%#x enters=%u exits=%u writes=%u\n",
	    reason ? reason : "unspecified", before, after, enters, exits, wrs);
	return kIOReturnSuccess;
}

void
IOQcomUFS::observeInterruptStatus(uint32_t isVal)
{
	bool entered = ((isVal & kIOQcomUfsIsUhesBit) != 0u);
	bool exited  = ((isVal & kIOQcomUfsIsUhxsBit) != 0u);
	if (!entered && !exited) return;

	uint32_t enters = entered
	    ? __atomic_add_fetch(&fHibern8Enters, 1u, __ATOMIC_ACQ_REL)
	    : __atomic_load_n(&fHibern8Enters, __ATOMIC_ACQUIRE);
	uint32_t exits = exited
	    ? __atomic_add_fetch(&fHibern8Exits, 1u, __ATOMIC_ACQ_REL)
	    : __atomic_load_n(&fHibern8Exits, __ATOMIC_ACQUIRE);
	uint32_t total = enters + exits;
	if (total <= 4u || (total & 63u) == 0u) {
		SWEET_LOG_INFO("SWEET UFS: planID=L2-4b phase=ah8-cycle enters=%u exits=%u is=%#x ahit=%#x\n",
		    enters, exits, isVal, fAh8AhitValue);
	}
}

IOReturn
IOQcomUFS::copySnapshot(IOQcomUfsSnapshot *out)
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
IOQcomUFS::copyStats(sweet_ufs_stats_t *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	out->rd_cmds         = __atomic_load_n(&fStats.rd_cmds, __ATOMIC_ACQUIRE);
	out->rd_bytes        = __atomic_load_n(&fStats.rd_bytes, __ATOMIC_ACQUIRE);
	out->rd_us           = __atomic_load_n(&fStats.rd_us, __ATOMIC_ACQUIRE);
	out->rd_max_us       = __atomic_load_n(&fStats.rd_max_us, __ATOMIC_ACQUIRE);
	out->wr_cmds         = __atomic_load_n(&fStats.wr_cmds, __ATOMIC_ACQUIRE);
	out->wr_bytes        = __atomic_load_n(&fStats.wr_bytes, __ATOMIC_ACQUIRE);
	out->wr_us           = __atomic_load_n(&fStats.wr_us, __ATOMIC_ACQUIRE);
	out->wr_max_us       = __atomic_load_n(&fStats.wr_max_us, __ATOMIC_ACQUIRE);
	out->sync_cmds       = __atomic_load_n(&fStats.sync_cmds, __ATOMIC_ACQUIRE);
	out->sync_us         = __atomic_load_n(&fStats.sync_us, __ATOMIC_ACQUIRE);
	out->sync_max_us     = __atomic_load_n(&fStats.sync_max_us, __ATOMIC_ACQUIRE);
	out->log_sync_cmds   = __atomic_load_n(&fStats.log_sync_cmds, __ATOMIC_ACQUIRE);
	out->log_sync_us     = __atomic_load_n(&fStats.log_sync_us, __ATOMIC_ACQUIRE);
	out->lock_waits      = __atomic_load_n(&fStats.lock_waits, __ATOMIC_ACQUIRE);
	out->lock_wait_us    = __atomic_load_n(&fStats.lock_wait_us, __ATOMIC_ACQUIRE);
	out->lock_wait_max_us= __atomic_load_n(&fStats.lock_wait_max_us, __ATOMIC_ACQUIRE);
	out->write_refusals  = __atomic_load_n(&fStats.write_refusals, __ATOMIC_ACQUIRE);
	out->irq_cmds        = __atomic_load_n(&fStats.irq_cmds, __ATOMIC_ACQUIRE);
	out->poll_cmds       = __atomic_load_n(&fStats.poll_cmds, __ATOMIC_ACQUIRE);
	out->irq_hits        = __atomic_load_n(&fStats.irq_hits, __ATOMIC_ACQUIRE);
	out->irq_spurious    = __atomic_load_n(&fStats.irq_spurious, __ATOMIC_ACQUIRE);
	out->irq_errors      = __atomic_load_n(&fStats.irq_errors, __ATOMIC_ACQUIRE);
	out->sg_cmds         = __atomic_load_n(&fStats.sg_cmds, __ATOMIC_ACQUIRE);
	out->bounce_cmds     = __atomic_load_n(&fStats.bounce_cmds, __ATOMIC_ACQUIRE);
	out->sg_bytes        = __atomic_load_n(&fStats.sg_bytes, __ATOMIC_ACQUIRE);
	out->slot_waits      = __atomic_load_n(&fStats.slot_waits, __ATOMIC_ACQUIRE);
	out->max_inflight    = __atomic_load_n(&fMaxInFlight, __ATOMIC_ACQUIRE);
	out->queue_depth     = fQueueDepth;
	out->desc_wcomb      = fDescWcomb ? 1u : 0u;
	out->irq_active      = __atomic_load_n(&fIrqEnabled, __ATOMIC_ACQUIRE) ? 1u : 0u;
	out->direct_sg       = fDirectSgEnabled ? 1u : 0u;
	out->link_tx_lanes   = fLinkTxLanes;
	out->link_rx_lanes   = fLinkRxLanes;
	out->link_gear       = fLinkGear;
	out->link_series     = fLinkSeries;
	for (unsigned i = 0u; i < 5u; ++i) {
		out->lat_hist[i] = __atomic_load_n(&fStats.lat_hist[i], __ATOMIC_ACQUIRE);
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

/* ---- IOKit Power Plane (gIOPowerPlane) ---- */

bool
IOQcomUFS::probePowerParent(char *nameBuf, unsigned nameSize) const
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
IOQcomUFS::fillPowerPlaneState(IOQcomUfsPowerPlaneState *out) const
{
	memset(out, 0, sizeof(*out));
	out->attachState        = fPmAttachState;
	out->powerStates        = kIOQcomUfsPowerStateCount;
	out->currentState       = fPmCurrentState;
	out->onCallbacks        = fPmOnCallbacks;
	out->refusedTransitions = fPmRefusedTransitions;
	out->lastRefusal        = fPmLastRefusal;
	out->pmInitialized      = fPmInitialized;
	out->joinedTree         = fPmJoined;
	out->registeredDriver   = fPmRegistered;
	out->offSupported       = false;
	strlcpy(out->parentName, "none", sizeof(out->parentName));
	if (fPmAttachState == kIOQcomUfsPmAttached && fPmInitialized) {
		char pname[32];
		if (probePowerParent(pname, sizeof(pname))) {
			out->registryConnected = true;
			strlcpy(out->parentName, pname, sizeof(out->parentName));
		}
	}
}

bool
IOQcomUFS::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) fPmLock = IOLockAlloc();
	if (!fPmLock) return false;

	IOLockLock(fPmLock);
	if (fPmStopping) { IOLockUnlock(fPmLock); return false; }
	if (fPmAttachState == kIOQcomUfsPmAttached) { IOLockUnlock(fPmLock); return true; }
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
		if (!fPmStopping) fPmAttachState = kIOQcomUfsPmDeferred;
		IOLockUnlock(fPmLock);
		return false;
	}

	PMinit();
	pmParent->joinPMtree(this);
	IOReturn rc = registerPowerDriver(this, kIOQcomUfsPowerStates, kIOQcomUfsPowerStateCount);
	if (rc != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmAttachState = kIOQcomUfsPmFailed;
		fPmLastRefusal = rc;
		IOLockUnlock(fPmLock);
		return false;
	}

	IOLockLock(fPmLock);
	fPmInitialized = true;
	fPmJoined = true;
	fPmRegistered = true;
	fPmAttachState = kIOQcomUfsPmAttached;
	fPmCurrentState = (uint32_t)kIOQcomUfsPowerStateOn;
	IOLockUnlock(fPmLock);
	return true;
}

bool
IOQcomUFS::retryPowerPlaneAttach(void)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	bool need = !fPmStopping && fPmAttachState == kIOQcomUfsPmDeferred;
	IOLockUnlock(fPmLock);
	return need ? attachPowerPlane(NULL) : false;
}

void
IOQcomUFS::detachPowerPlane(void)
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
		fPmAttachState = kIOQcomUfsPmStopped;
		prov = fPmProvider;
		fPmProvider = NULL;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
	if (prov) prov->release();
}

IOReturn
IOQcomUFS::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || fPmAttachState == kIOQcomUfsPmStopped) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnNotReady;
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kIOQcomUfsPowerStateCount) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnBadArgument;
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomUfsPowerStateOff) {
		fPmRefusedTransitions++;
		fPmLastRefusal = kIOReturnUnsupported;
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomUfsPowerStateOn;
	fPmOnCallbacks++;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomUFS::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomUfsPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomUfsPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomUFS::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)stateNumber; (void)whatDevice;
	return kIOPMAckImplied;
}

IOReturn
IOQcomUFS::copyPowerPlaneState(IOQcomUfsPowerPlaneState *out)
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
IOQcomUFS::requestPowerPlaneTransition(unsigned long targetState, IOQcomUfsPowerPlaneState *out)
{
	retryPowerPlaneAttach();
	IOReturn rc = setPowerState(targetState, this);
	if (out) copyPowerPlaneState(out);
	return (rc == kIOPMAckImplied) ? kIOReturnSuccess : rc;
}

/* ---- Teardown ---- */

void
IOQcomUFS::shutdown(void)
{
	teardownInterrupts();
	detachPowerPlane();

	IOSimpleLock *glock = __atomic_load_n(&gUfsGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gUfsController == this) gUfsController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}

	if (!fLock) return;
	IOLockLock(fLock);
	if (fBase && fAh8Configured) {
		writeAhitLocked(0u);
		fAh8Configured = false;
		fAh8IdleMs = 0u;
		fAh8AhitValue = 0u;
	}
	fStorageActive = false;
	fStopping = true;
	fReady = false;
	IOLockUnlock(fLock);
}

void
IOQcomUFS::releaseResources(void)
{
	if (fDescMem) {
		fDescMem->complete(kIODirectionInOut);
		fDescMem->release();
		fDescMem = NULL;
		fDescVa = 0;
		fDescPa = 0ULL;
		fDescWcomb = false;
	}
	if (fBounceMem) {
		fBounceMem->complete(kIODirectionInOut);
		fBounceMem->release();
		fBounceMem = NULL;
		fBounceVa = 0;
		fBouncePa = 0ULL;
	}
	if (fProvider) {
		fProvider->release();
		fProvider = NULL;
	}
	if (fBase) {
		ufsUnmapMMIO(fBase, fRegSize);
		fBase = 0;
	}
	if (fSlotLock) {
		IOSimpleLockFree(fSlotLock);
		fSlotLock = NULL;
	}
	if (fBounceLock) {
		IOLockFree(fBounceLock);
		fBounceLock = NULL;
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
IOQcomUFS::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomUFS::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomUFS::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

/* ---- C Facade ---- */

extern "C" int
sweet_ufs_ctrl_is_active(void)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return 0;
	ctrl->release();
	return 1;
}

extern "C" int
sweet_ufs_ctrl_activate_root(sweet_ufs_part_info_t *root_out, int *ssd_attrs_out)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) {
		SWEET_LOG_ERROR("SWEET UFS: planID=U1 phase=activate result=%d detail=no-controller\n",
		    kIOReturnNotReady);
		return ENXIO;
	}
	bool ssd = true;
	IOReturn rc = ctrl->activateStorage(root_out, &ssd);
	ctrl->release();
	if (ssd_attrs_out) *ssd_attrs_out = ssd ? 1 : 0;
	return ioreturnToErrno(rc);
}

extern "C" int
sweet_ufs_ctrl_rw_bytes(uint8_t lun, uint64_t part_first_blk, uint64_t part_nblocks,
    uint64_t byte_off, void *buf, uint32_t len, int is_write)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return ENXIO;
	IOReturn rc = ctrl->doReadWritePartitionBytes(lun, part_first_blk, part_nblocks,
	    byte_off, buf, len, is_write != 0);
	ctrl->release();
	return ioreturnToErrno(rc);
}

extern "C" int
sweet_ufs_ctrl_read_blocks(uint8_t lun, uint64_t abs_lba, uint32_t count, void *buf)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return ENXIO;
	IOReturn rc = ctrl->doSyncReadWrite(lun, abs_lba, count, buf, false);
	ctrl->release();
	return ioreturnToErrno(rc);
}

extern "C" int
sweet_ufs_ctrl_write_blocks(uint8_t lun, uint64_t abs_lba, uint32_t count, const void *buf)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return ENXIO;
	IOReturn rc = ctrl->doSyncReadWrite(lun, abs_lba, count, const_cast<void *>(buf), true);
	ctrl->release();
	return ioreturnToErrno(rc);
}

extern "C" int
sweet_ufs_ctrl_sync_cache(uint8_t lun, int from_log_thread)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return ENXIO;
	IOReturn rc = ctrl->doSynchronizeCache(lun, from_log_thread != 0);
	ctrl->release();
	return ioreturnToErrno(rc);
}

extern "C" int
sweet_ufs_ctrl_find_partition(const char *name, int lun_filter, sweet_ufs_part_info_t *out)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return ENXIO;
	IOReturn rc = ctrl->findPartition(name, lun_filter, out);
	ctrl->release();
	return ioreturnToErrno(rc);
}

extern "C" int
sweet_ufs_ctrl_read_partition(const char *name, uint64_t byte_off, void *buf,
    uint32_t len, uint32_t *actual_out)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return ENXIO;
	IOReturn rc = ctrl->readPartitionBytes(name, byte_off, buf, len, actual_out);
	ctrl->release();
	return ioreturnToErrno(rc);
}

extern "C" int
sweet_ufs_ctrl_get_stats(sweet_ufs_stats_t *out)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return ENXIO;
	IOReturn rc = ctrl->copyStats(out);
	ctrl->release();
	return ioreturnToErrno(rc);
}

extern "C" uint32_t
sweet_ufs_ctrl_max_transfer_bytes(void)
{
	return kIOQcomUfsBounceSize;
}

extern "C" uint32_t
sweet_ufs_ctrl_block_size(void)
{
	return kIOQcomUfsBlockSize;
}

extern "C" uint32_t
sweet_ufs_ctrl_command_pool_size(void)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return kIOQcomUfsCommandPool;
	uint32_t qd = kIOQcomUfsCommandPool;
	(void)ctrl->reportCommandPoolSize(&qd);
	ctrl->release();
	return qd;
}

extern "C" int
sweet_ufs_ctrl_enable_ah8(void)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return -1;
	IOReturn rc = ctrl->enableAutoHibernate(kIOQcomUfsAh8DefaultMs);
	ctrl->release();
	return (rc == kIOReturnSuccess) ? 0 : -1;
}

extern "C" void
sweet_ufs_ctrl_disable_ah8(const char *reason)
{
	IOQcomUFS *ctrl = IOQcomUFS::copyController();
	if (!ctrl) return;
	(void)ctrl->disableAutoHibernate(reason);
	ctrl->release();
}

namespace {
struct UfsReadySlot {
	void (*cb)(void *);
	void *ctx;
};
static constexpr uint32_t kUfsMaxReadyCbs = 4u;
static UfsReadySlot gUfsReadySlots[kUfsMaxReadyCbs] = {};
static bool gUfsStorageReadyNotified = false;
} /* namespace */

void
IOQcomUFS::notifyStorageReadyCallbacks(void)
{
	UfsReadySlot copies[kUfsMaxReadyCbs] = {};
	uint32_t count = 0u;
	IOSimpleLock *glock = ufsGlobalLock();
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		gUfsStorageReadyNotified = true;
		for (uint32_t i = 0u; i < kUfsMaxReadyCbs; ++i) {
			if (gUfsReadySlots[i].cb) {
				copies[count++] = gUfsReadySlots[i];
			}
		}
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
	for (uint32_t i = 0u; i < count; ++i) {
		copies[i].cb(copies[i].ctx);
	}
}

extern "C" int
sweet_ufs_ctrl_register_ready_callback(void (*cb)(void *ctx), void *ctx)
{
	if (!cb) return EINVAL;
	bool fireNow = false;
	IOSimpleLock *glock = ufsGlobalLock();
	if (!glock) return ENOMEM;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool placed = false;
	for (uint32_t i = 0u; i < kUfsMaxReadyCbs; ++i) {
		if (!gUfsReadySlots[i].cb) {
			gUfsReadySlots[i].cb = cb;
			gUfsReadySlots[i].ctx = ctx;
			placed = true;
			break;
		}
	}
	fireNow = gUfsStorageReadyNotified;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (!placed) return ENOSPC;
	if (fireNow) cb(ctx);
	return 0;
}

extern "C" void
sweet_ufs_ctrl_unregister_ready_callback(void (*cb)(void *ctx), void *ctx)
{
	if (!cb) return;
	IOSimpleLock *glock = ufsGlobalLock();
	if (!glock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	for (uint32_t i = 0u; i < kUfsMaxReadyCbs; ++i) {
		if (gUfsReadySlots[i].cb == cb && gUfsReadySlots[i].ctx == ctx) {
			gUfsReadySlots[i].cb = NULL;
			gUfsReadySlots[i].ctx = NULL;
		}
	}
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
}

#else

#include "IOQcomUFS.h"
#include <sys/errno.h>

extern "C" int  sweet_ufs_ctrl_is_active(void) { return 0; }
extern "C" int  sweet_ufs_ctrl_activate_root(sweet_ufs_part_info_t *r, int *s) { (void)r; (void)s; return ENXIO; }
extern "C" int  sweet_ufs_ctrl_rw_bytes(uint8_t l, uint64_t f, uint64_t n, uint64_t o, void *b, uint32_t len, int w) {
	(void)l; (void)f; (void)n; (void)o; (void)b; (void)len; (void)w; return ENXIO;
}
extern "C" int  sweet_ufs_ctrl_read_blocks(uint8_t l, uint64_t a, uint32_t c, void *b) { (void)l; (void)a; (void)c; (void)b; return ENXIO; }
extern "C" int  sweet_ufs_ctrl_write_blocks(uint8_t l, uint64_t a, uint32_t c, const void *b) { (void)l; (void)a; (void)c; (void)b; return ENXIO; }
extern "C" int  sweet_ufs_ctrl_sync_cache(uint8_t l, int f) { (void)l; (void)f; return ENXIO; }
extern "C" int  sweet_ufs_ctrl_find_partition(const char *n, int lf, sweet_ufs_part_info_t *o) { (void)n; (void)lf; (void)o; return ENXIO; }
extern "C" int  sweet_ufs_ctrl_read_partition(const char *n, uint64_t o, void *b, uint32_t l, uint32_t *a) {
	(void)n; (void)o; (void)b; (void)l; (void)a; return ENXIO;
}
extern "C" int  sweet_ufs_ctrl_get_stats(sweet_ufs_stats_t *o) { (void)o; return ENXIO; }
extern "C" uint32_t sweet_ufs_ctrl_max_transfer_bytes(void) { return 1u << 20; }
extern "C" uint32_t sweet_ufs_ctrl_block_size(void) { return 4096u; }
extern "C" uint32_t sweet_ufs_ctrl_command_pool_size(void) { return 1u; }
extern "C" int  sweet_ufs_ctrl_enable_ah8(void) { return -1; }
extern "C" void sweet_ufs_ctrl_disable_ah8(const char *r) { (void)r; }
extern "C" int  sweet_ufs_ctrl_register_ready_callback(void (*cb)(void *), void *c) { (void)cb; (void)c; return ENXIO; }
extern "C" void sweet_ufs_ctrl_unregister_ready_callback(void (*cb)(void *), void *c) { (void)cb; (void)c; }

#endif /* ARM64_BOARD_CONFIG_MH2LM */
