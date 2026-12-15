/*
 * Qualcomm SM8150 Operating State Manager (OSM) CPU & L3 Frequency Driver (P1).
 *
 * Zero-polling event-driven DVFS backed by XNU sched_perfcontrol callbacks
 * (csw, state_update, work_interval_notify, deadline_passed).
 */
#include "IOQcomCpuOsm.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM) || defined(SWEET_CPU_OSM_HOST_TEST)

#if !defined(SWEET_CPU_OSM_HOST_TEST)
#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"
#endif

/* ---- Pure host-testable SM8150 OSM LUT parser & event-driven DVFS policy ---- */

static uint32_t
osmClosestIdxForKhz(const IOQcomOsmDomainLut *lut, uint32_t maxIdx, uint32_t targetKhz)
{
	uint32_t best = 0u;
	uint32_t bestDiff = 0xFFFFFFFFu;
	for (uint32_t i = 0u; i <= maxIdx && i < lut->numEntries; ++i) {
		uint32_t f = lut->entries[i].freqKhz;
		uint32_t diff = (f >= targetKhz) ? (f - targetKhz) : (targetKhz - f);
		if (diff < bestDiff) {
			bestDiff = diff;
			best = i;
		}
	}
	return best;
}

bool
ioQcomCpuOsmParseLut(const uint32_t freqWords[kIOQcomOsmMaxRows],
                     const uint32_t voltWords[kIOQcomOsmMaxRows],
                     uint32_t clusterCores,
                     IOQcomOsmDomainLut *out)
{
	if (!freqWords || !voltWords || !out) return false;
	memset(out, 0, sizeof(*out));

	uint32_t count = 0u;
	for (uint32_t i = 0u; i < kIOQcomOsmMaxRows; ++i) {
		uint32_t fd = freqWords[i];
		uint32_t src = (fd >> 30) & 0x3u;
		uint32_t lval = fd & 0xFFu;
		uint32_t coreCount = (fd >> 16) & 0x7u;

		uint32_t khz = (src == 0u) ? kIOQcomOsmInitKhz : (kIOQcomOsmXoKhz * lval);
		if (khz < kIOQcomOsmInitKhz || khz > kIOQcomOsmMaxValidKhz) {
			break;
		}
		if (i > 0u && khz == out->entries[i - 1u].freqKhz) {
			/* SM8150 OSM LUT ends by repeating its final frequency entry. */
			break;
		}
		uint32_t vd = voltWords[i];
		out->entries[count].freqKhz       = khz;
		out->entries[count].openLoopMv    = (uint16_t)(vd & 0xFFFu);
		out->entries[count].virtualCorner = (uint8_t)((vd >> 16) & 0x3Fu);
		out->entries[count].coreCount     = (uint8_t)coreCount;
		count++;
	}

	if (count < 2u) return false;

	out->numEntries = count;
	out->minIdx = 0u;

	/*
	 * On multi-core clusters (Silver 4c / Gold 3c), rows tagged coreCount == 1
	 * are single-core boost rows (clk-cpu-osm.c). Pick the highest all-core row
	 * for multi-core clusters, while 1-core clusters (Prime / L3) use the top row.
	 */
	uint32_t maxIdx = count - 1u;
	if (clusterCores > 1u) {
		uint32_t bestAllCore = 0u;
		bool foundAllCore = false;
		for (uint32_t i = 0u; i < count; ++i) {
			if (out->entries[i].coreCount != 1u) {
				bestAllCore = i;
				foundAllCore = true;
			}
		}
		if (foundAllCore) {
			maxIdx = bestAllCore;
		}
	}
	out->maxIdx = maxIdx;

	uint32_t maxKhz = out->entries[maxIdx].freqKhz;
	out->idleIdx = osmClosestIdxForKhz(out, maxIdx, (maxKhz * 35u) / 100u);
	out->midIdx  = osmClosestIdxForKhz(out, maxIdx, (maxKhz * 70u) / 100u);
	if (out->midIdx < out->idleIdx) out->midIdx = out->idleIdx;
	if (out->maxIdx < out->midIdx)  out->maxIdx = out->midIdx;
	return true;
}

uint32_t
ioQcomCpuOsmIndexForTier(const IOQcomOsmDomainLut *lut, IOQcomOsmTier tier)
{
	if (!lut || lut->numEntries == 0u) return 0u;
	switch (tier) {
	case kIOQcomOsmTierSleep: return lut->minIdx;
	case kIOQcomOsmTierIdle:  return lut->idleIdx;
	case kIOQcomOsmTierMid:   return lut->midIdx;
	case kIOQcomOsmTierMax:
	default:                  return lut->maxIdx;
	}
}

IOQcomOsmTier
ioQcomCpuOsmTierForPerfClass(uint32_t perfClass)
{
	switch (perfClass) {
	case 0u:
	case kIOQcomOsmPerfIdle:
		return kIOQcomOsmTierSleep;
	case kIOQcomOsmPerfBackground:
	case kIOQcomOsmPerfUtility:
		return kIOQcomOsmTierIdle;
	case kIOQcomOsmPerfNonUi:
		return kIOQcomOsmTierMid;
	/*
	 * In XNU (sched_prim.c::thread_get_perfcontrol_class), PERFCONTROL_CLASS_KERNEL
	 * specifically denotes > BASEPRI_FOREGROUND high-priority kernel threads
	 * (IOWorkLoop IRQ handlers, RPMh, UFS, Touch, Display, GPU). Under AMP all
	 * kernel_task threads run on Silver E-cores, so throttling them to 35% can
	 * starve RPMh completion deadlines during boot; run them at Max while L3
	 * stays decoupled at Mid.
	 */
	case kIOQcomOsmPerfKernel:
	case kIOQcomOsmPerfRealtime:
	case kIOQcomOsmPerfUi:
	case kIOQcomOsmPerfAboveUi:
		return kIOQcomOsmTierMax;
	default:
		return kIOQcomOsmTierMid;
	}
}

IOQcomOsmTier
ioQcomCpuOsmL3Tier(IOQcomOsmTier silver, IOQcomOsmTier gold, IOQcomOsmTier prime)
{
	/*
	 * Decouple L3 from Silver: Silver alone caps L3 at Mid so E-core UI or
	 * background bursts never slam L3 to 1478 MHz, while Gold/Prime bursts
	 * drive full L3 bandwidth and idle drops L3 all the way to 300 MHz.
	 */
	IOQcomOsmTier big = (gold > prime) ? gold : prime;
	IOQcomOsmTier silverCap = (silver > kIOQcomOsmTierMid) ? kIOQcomOsmTierMid : silver;
	return (big > silverCap) ? big : silverCap;
}

uint32_t
ioQcomCpuOsmDomainForCpu(uint32_t cpu)
{
	if (cpu < 4u) return kIOQcomOsmDomainSilver;
	if (cpu < 7u) return kIOQcomOsmDomainGold;
	if (cpu == 7u) return kIOQcomOsmDomainPrime;
	return kIOQcomOsmDomainCount;
}

/* ---- IOQcomCpuOsm IOKit Driver ---- */

namespace {
#if !defined(SWEET_CPU_OSM_HOST_TEST)
static IOQcomSingletonSlot<IOQcomCpuOsm> gCpuOsmSlot = { NULL, NULL };
#else
static IOQcomCpuOsm *gCpuOsmTestSlot = NULL;
#endif
static IOQcomCpuOsm *gPerfCtrlOsm = NULL;

#if !defined(SWEET_CPU_OSM_HOST_TEST)
static void
osmPerfCswCallback(
    perfcontrol_event event __unused,
    uint32_t cpu_id,
    uint64_t timestamp,
    uint32_t flags __unused,
    struct perfcontrol_thread_data *offcore __unused,
    struct perfcontrol_thread_data *oncore,
    struct perfcontrol_cpu_counters *cpu_counters __unused,
    void *unused __unused)
{
	IOQcomCpuOsm *osm = __atomic_load_n(&gPerfCtrlOsm, __ATOMIC_ACQUIRE);
	if (!osm || !oncore) return;
	osm->onPerfCsw(cpu_id, timestamp, (uint32_t)oncore->perfctl_class);
}

static void
osmPerfStateUpdateCallback(
    perfcontrol_event event __unused,
    uint32_t cpu_id,
    uint64_t timestamp,
    uint32_t flags __unused,
    struct perfcontrol_thread_data *thr_data,
    void *unused __unused)
{
	IOQcomCpuOsm *osm = __atomic_load_n(&gPerfCtrlOsm, __ATOMIC_ACQUIRE);
	if (!osm || !thr_data) return;
	osm->onPerfStateUpdate(cpu_id, timestamp, (uint32_t)thr_data->perfctl_class);
}

static void
osmPerfWorkIntervalCallback(
    perfcontrol_state_t thread_state __unused,
    perfcontrol_work_interval_t wi __unused)
{
	IOQcomCpuOsm *osm = __atomic_load_n(&gPerfCtrlOsm, __ATOMIC_ACQUIRE);
	if (!osm) return;
	osm->onPerfWorkInterval(0xFFFFFFFFu, osm->hwNowTicks());
}

static void
osmPerfDeadlinePassedCallback(uint64_t deadline __unused)
{
	IOQcomCpuOsm *osm = __atomic_load_n(&gPerfCtrlOsm, __ATOMIC_ACQUIRE);
	if (!osm) return;
	osm->onPerfDeadlinePassed(osm->hwNowTicks());
}
#endif
} /* namespace */

OSDefineMetaClassAndStructors(IOQcomCpuOsm, IOService);

IOQcomCpuOsm *
IOQcomCpuOsm::copyController(void)
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	return gCpuOsmSlot.copy();
#else
	if (gCpuOsmTestSlot) gCpuOsmTestSlot->retain();
	return gCpuOsmTestSlot;
#endif
}

bool
IOQcomCpuOsm::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLoop = NULL;
	fGate = NULL;
	fTimer = NULL;
	fHwLock = NULL;
	fGateAdded = false;
	fTimerAdded = false;
	fTimerArmed = false;
	fPerfRegistered = false;
	fStopping = false;
	fDisplaySleeping = false;
	fSuperStarted = false;
	fMode = kIOQcomOsmModeDvfs;
	fHoldTicks = 0ULL;
	fWorkBoostTicks = 0ULL;
	fArmedDeadline = 0ULL;
	fTransitions = 0ULL;
	fSleepCycles = 0ULL;
	fCswCalls = 0ULL;
	fStateCalls = 0ULL;
	fWorkNotifyCalls = 0ULL;
	fDeadlineCalls = 0ULL;
	for (uint32_t c = 0u; c < kIOQcomOsmMaxCpus; ++c) {
		fCpuClass[c] = kIOQcomOsmPerfIdle;
	}
	memset(fDom, 0, sizeof(fDom));

	fDom[kIOQcomOsmDomainL3].name        = "l3";
	fDom[kIOQcomOsmDomainL3].physBase    = kIOQcomOsmBaseL3;
	fDom[kIOQcomOsmDomainL3].firstCpu    = 0u;
	fDom[kIOQcomOsmDomainL3].cores       = 1u;

	fDom[kIOQcomOsmDomainSilver].name    = "silver";
	fDom[kIOQcomOsmDomainSilver].physBase = kIOQcomOsmBaseSilver;
	fDom[kIOQcomOsmDomainSilver].firstCpu = 0u;
	fDom[kIOQcomOsmDomainSilver].cores   = 4u;

	fDom[kIOQcomOsmDomainGold].name      = "gold";
	fDom[kIOQcomOsmDomainGold].physBase  = kIOQcomOsmBaseGold;
	fDom[kIOQcomOsmDomainGold].firstCpu  = 4u;
	fDom[kIOQcomOsmDomainGold].cores     = 3u;

	fDom[kIOQcomOsmDomainPrime].name     = "prime";
	fDom[kIOQcomOsmDomainPrime].physBase = kIOQcomOsmBasePrime;
	fDom[kIOQcomOsmDomainPrime].firstCpu = 7u;
	fDom[kIOQcomOsmDomainPrime].cores    = 1u;
	return true;
}

bool
IOQcomCpuOsm::hwMapDomain(uint32_t dom, uint64_t physAddr, uint32_t size)
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	if (dom >= kIOQcomOsmDomainCount || !physAddr || !size) return false;
	IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)physAddr, (IOByteCount)size, kIODirectionInOut);
	if (!desc) return false;
	IOMemoryMap *map = desc->map(kIOMapInhibitCache);
	if (!map || !map->getVirtualAddress()) {
		OSSafeReleaseNULL(map);
		desc->release();
		return false;
	}
	fDom[dom].desc   = desc;
	fDom[dom].map    = map;
	fDom[dom].vbase  = map->getVirtualAddress();
	fDom[dom].mapped = true;
	return true;
#else
	(void)dom; (void)physAddr; (void)size;
	return false;
#endif
}

void
IOQcomCpuOsm::hwUnmapDomain(uint32_t dom)
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	if (dom >= kIOQcomOsmDomainCount) return;
	OSSafeReleaseNULL(fDom[dom].map);
	OSSafeReleaseNULL(fDom[dom].desc);
	fDom[dom].vbase  = 0;
	fDom[dom].mapped = false;
#else
	(void)dom;
#endif
}

uint32_t
IOQcomCpuOsm::hwRead32(uint32_t dom, uint32_t off) const
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	if (dom >= kIOQcomOsmDomainCount || !fDom[dom].mapped || off + 4u > kIOQcomOsmRegSize) return 0u;
	uint32_t val = *(volatile uint32_t *)(fDom[dom].vbase + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return val;
#else
	(void)dom; (void)off;
	return 0u;
#endif
}

void
IOQcomCpuOsm::hwWrite32(uint32_t dom, uint32_t off, uint32_t val)
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	if (dom >= kIOQcomOsmDomainCount || !fDom[dom].mapped || off + 4u > kIOQcomOsmRegSize) return;
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(fDom[dom].vbase + off) = val;
	__asm__ volatile("dsb oshst" ::: "memory");
#else
	(void)dom; (void)off; (void)val;
#endif
}

uint64_t
IOQcomCpuOsm::hwNowTicks(void) const
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	return mach_absolute_time();
#else
	return 0ULL;
#endif
}

uint64_t
IOQcomCpuOsm::hwMsToTicks(uint32_t ms) const
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	uint64_t absTicks = 0ULL;
	nanoseconds_to_absolutetime((uint64_t)ms * 1000000ULL, &absTicks);
	return absTicks;
#else
	return (uint64_t)ms * (uint64_t)kIOQcomOsmXoKhz;
#endif
}

uint32_t
IOQcomCpuOsm::hwCurrentCpu(void) const
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	int c = cpu_number();
	return (c >= 0 && (uint32_t)c < kIOQcomOsmMaxCpus) ? (uint32_t)c : 0u;
#else
	return 0u;
#endif
}

uint32_t
IOQcomCpuOsm::hwParseModeBootArg(void) const
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	int val = (int)kIOQcomOsmModeDvfs;
	(void)PE_parse_boot_argn("sweetcpufreq", &val, sizeof(val));
	if (val < 0) val = 0;
	if (val > (int)kIOQcomOsmModeMaxAwake) val = (int)kIOQcomOsmModeMaxAwake;
	return (uint32_t)val;
#else
	return kIOQcomOsmModeDvfs;
#endif
}

bool
IOQcomCpuOsm::hwRegisterPerfControl(bool enable)
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	if (enable) {
		__atomic_store_n(&gPerfCtrlOsm, this, __ATOMIC_RELEASE);
		struct sched_perfcontrol_callbacks cb;
		memset(&cb, 0, sizeof(cb));
		cb.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_CURRENT;
		cb.csw = &osmPerfCswCallback;
		cb.state_update = &osmPerfStateUpdateCallback;
		cb.work_interval_notify = &osmPerfWorkIntervalCallback;
		cb.deadline_passed = &osmPerfDeadlinePassedCallback;
		sched_perfcontrol_register_callbacks(&cb, 0);
		return true;
	}
	__atomic_store_n(&gPerfCtrlOsm, NULL, __ATOMIC_RELEASE);
	sched_perfcontrol_update_callback_deadline(0ULL);
	sched_perfcontrol_register_callbacks(NULL, 0);
	return true;
#else
	if (enable) {
		__atomic_store_n(&gPerfCtrlOsm, this, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&gPerfCtrlOsm, NULL, __ATOMIC_RELEASE);
	}
	return true;
#endif
}

void
IOQcomCpuOsm::hwUpdateCallbackDeadline(uint64_t deadlineTicks)
{
	__atomic_store_n(&fArmedDeadline, deadlineTicks, __ATOMIC_RELAXED);
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	(void)sched_perfcontrol_update_callback_deadline(deadlineTicks);
#endif
}

bool
IOQcomCpuOsm::probeDomain(uint32_t dom, bool quietRetry)
{
	DomainState &d = fDom[dom];
	if (!d.mapped && !hwMapDomain(dom, d.physBase, kIOQcomOsmRegSize)) {
		if (!quietRetry) {
			SWEET_LOG_WARN("SWEET CPUOSM: planID=P1 dom=%s phase=map result=-1 base=%#llx\n",
			    d.name, (unsigned long long)d.physBase);
		}
		return false;
	}

	uint32_t en = hwRead32(dom, kIOQcomOsmRegEnable);
	if ((en & 1u) == 0u) {
		if (!quietRetry) {
			SWEET_LOG_WARN("SWEET CPUOSM: planID=P1 dom=%s phase=probe result=-1 en=%#x disabled-by-fw\n",
			    d.name, en);
		}
		return false;
	}

	uint32_t dcvsCtrl = hwRead32(dom, kIOQcomOsmRegCoreDcvsCtrl);
	d.perCoreDcvs = (dom != kIOQcomOsmDomainL3) && ((dcvsCtrl & 1u) != 0u);

	uint32_t freqWords[kIOQcomOsmMaxRows];
	uint32_t voltWords[kIOQcomOsmMaxRows];
	for (uint32_t i = 0u; i < kIOQcomOsmMaxRows; ++i) {
		freqWords[i] = hwRead32(dom, kIOQcomOsmRegFreqBase + i * kIOQcomOsmLutStride);
		voltWords[i] = hwRead32(dom, kIOQcomOsmRegVoltBase + i * kIOQcomOsmLutStride);
	}
	if (!ioQcomCpuOsmParseLut(freqWords, voltWords, d.cores, &d.lut)) {
		SWEET_LOG_WARN("SWEET CPUOSM: planID=P1 dom=%s phase=lut result=-1 invalid-table\n", d.name);
		return false;
	}

	uint32_t cur = hwRead32(dom, kIOQcomOsmRegPerfDesired0) & 0x3Fu;
	if (cur >= d.lut.numEntries) cur = d.lut.numEntries - 1u;
	d.bootIdx = cur;
	d.curIdx  = cur;
	__atomic_store_n(&d.tier, (uint32_t)kIOQcomOsmTierMax, __ATOMIC_RELAXED);
	__atomic_store_n(&d.enabled, true, __ATOMIC_RELEASE);

	uint32_t curMhz = d.lut.entries[cur].freqKhz / 1000u;
	uint32_t minMhz = d.lut.entries[d.lut.minIdx].freqKhz / 1000u;
	uint32_t maxMhz = d.lut.entries[d.lut.maxIdx].freqKhz / 1000u;
	SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 dom=%s base=%#llx en=1 percore=%u rows=%u cur=%u(%uMHz) min=%uMHz max=%uMHz\n",
	    d.name, (unsigned long long)d.physBase, d.perCoreDcvs ? 1u : 0u,
	    d.lut.numEntries, cur, curMhz, minMhz, maxMhz);
	return true;
}

void
IOQcomCpuOsm::writeDomainIdxLocked(uint32_t dom, uint32_t idx)
{
	if (dom >= kIOQcomOsmDomainCount) return;
	DomainState &d = fDom[dom];
	if (!__atomic_load_n(&d.enabled, __ATOMIC_ACQUIRE) || fMode < kIOQcomOsmModeDvfs) return;
	if (idx >= d.lut.numEntries) idx = d.lut.maxIdx;
	if (idx == __atomic_load_n(&d.curIdx, __ATOMIC_RELAXED)) return;

	uint32_t writers = d.perCoreDcvs ? d.cores : 1u;
	for (uint32_t n = 0u; n < writers; ++n) {
		hwWrite32(dom, kIOQcomOsmRegPerfDesired0 + 4u * n, idx);
	}
	/* Readback barrier matching clk-cpu-osm.c::clk_osm_mb(). */
	(void)hwRead32(dom, kIOQcomOsmRegEnable);
	__atomic_store_n(&d.curIdx, idx, __ATOMIC_RELEASE);
	__atomic_add_fetch(&fTransitions, 1ULL, __ATOMIC_RELAXED);
}

IOQcomOsmTier
IOQcomCpuOsm::computeClusterWantTier(uint32_t dom, uint64_t nowTicks) const
{
	const DomainState &d = fDom[dom];
	IOQcomOsmTier want = kIOQcomOsmTierSleep;
	for (uint32_t c = 0u; c < d.cores; ++c) {
		uint32_t cpu = d.firstCpu + c;
		if (cpu >= kIOQcomOsmMaxCpus) break;
		uint32_t cls = __atomic_load_n(&fCpuClass[cpu], __ATOMIC_SEQ_CST);
		IOQcomOsmTier t = ioQcomCpuOsmTierForPerfClass(cls);
		if (t > want) want = t;
	}
	uint64_t wiUntil = __atomic_load_n(&d.workBoostUntilTicks, __ATOMIC_RELAXED);
	if (wiUntil != 0ULL && nowTicks < wiUntil) {
		want = kIOQcomOsmTierMax;
	}
	return want;
}

void
IOQcomCpuOsm::updateL3Locked(void)
{
	if (!__atomic_load_n(&fDom[kIOQcomOsmDomainL3].enabled, __ATOMIC_ACQUIRE)) return;
	IOQcomOsmTier s = __atomic_load_n(&fDom[kIOQcomOsmDomainSilver].enabled, __ATOMIC_ACQUIRE)
	    ? (IOQcomOsmTier)__atomic_load_n(&fDom[kIOQcomOsmDomainSilver].tier, __ATOMIC_RELAXED)
	    : kIOQcomOsmTierSleep;
	IOQcomOsmTier g = __atomic_load_n(&fDom[kIOQcomOsmDomainGold].enabled, __ATOMIC_ACQUIRE)
	    ? (IOQcomOsmTier)__atomic_load_n(&fDom[kIOQcomOsmDomainGold].tier, __ATOMIC_RELAXED)
	    : kIOQcomOsmTierSleep;
	IOQcomOsmTier p = __atomic_load_n(&fDom[kIOQcomOsmDomainPrime].enabled, __ATOMIC_ACQUIRE)
	    ? (IOQcomOsmTier)__atomic_load_n(&fDom[kIOQcomOsmDomainPrime].tier, __ATOMIC_RELAXED)
	    : kIOQcomOsmTierSleep;

	IOQcomOsmTier l3Tier = ioQcomCpuOsmL3Tier(s, g, p);
	__atomic_store_n(&fDom[kIOQcomOsmDomainL3].tier, (uint32_t)l3Tier, __ATOMIC_RELAXED);
	uint32_t l3Idx = ioQcomCpuOsmIndexForTier(&fDom[kIOQcomOsmDomainL3].lut, l3Tier);
	writeDomainIdxLocked(kIOQcomOsmDomainL3, l3Idx);
}

void
IOQcomCpuOsm::armDeadlineIfSooner(uint64_t deadlineTicks)
{
	if (deadlineTicks == 0ULL) return;
	uint64_t cur = __atomic_load_n(&fArmedDeadline, __ATOMIC_RELAXED);
	if (cur == 0ULL || deadlineTicks < cur) {
		hwUpdateCallbackDeadline(deadlineTicks);
	}
}

void
IOQcomCpuOsm::refreshCallbackDeadlineLocked(uint64_t nowTicks)
{
	uint64_t earliest = 0ULL;
	for (uint32_t dom = kIOQcomOsmDomainSilver; dom <= kIOQcomOsmDomainPrime; ++dom) {
		if (!__atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE)) continue;
		IOQcomOsmTier curTier = (IOQcomOsmTier)__atomic_load_n(&fDom[dom].tier, __ATOMIC_RELAXED);
		if (curTier < kIOQcomOsmTierMid) continue;

		uint64_t hold = __atomic_load_n(&fDom[dom].holdUntilTicks, __ATOMIC_RELAXED);
		uint64_t wi = __atomic_load_n(&fDom[dom].workBoostUntilTicks, __ATOMIC_RELAXED);
		uint64_t until = (wi > hold) ? wi : hold;
		if (until > nowTicks) {
			if (earliest == 0ULL || until < earliest) {
				earliest = until;
			}
		}
	}
	hwUpdateCallbackDeadline(earliest);
}

void
IOQcomCpuOsm::evaluateCluster(uint32_t dom, uint64_t nowTicks)
{
	if (dom < kIOQcomOsmDomainSilver || dom > kIOQcomOsmDomainPrime) return;
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) ||
	    fMode != kIOQcomOsmModeDvfs) {
		return;
	}
	DomainState &d = fDom[dom];
	if (!__atomic_load_n(&d.enabled, __ATOMIC_ACQUIRE)) return;

	/* Lock-free fast path: skip spinlock & MMIO if cluster tier is unchanged. */
	IOQcomOsmTier want = computeClusterWantTier(dom, nowTicks);
	IOQcomOsmTier cur = (IOQcomOsmTier)__atomic_load_n(&d.tier, __ATOMIC_SEQ_CST);

	if (want == cur) {
		if (want >= kIOQcomOsmTierMid && fHoldTicks > 0ULL) {
			__atomic_store_n(&d.holdUntilTicks, nowTicks + fHoldTicks, __ATOMIC_RELAXED);
		}
		return;
	}

	if (want < cur && cur >= kIOQcomOsmTierMid) {
		uint64_t hold = __atomic_load_n(&d.holdUntilTicks, __ATOMIC_RELAXED);
		if (hold != 0ULL && nowTicks < hold) {
			armDeadlineIfSooner(hold);
			return;
		}
	}

	if (!fHwLock) return;
	IOInterruptState istate = IOSimpleLockLockDisableInterrupt(fHwLock);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&d.enabled, __ATOMIC_ACQUIRE)) {
		/* Recompute under fHwLock so concurrent scale-ups are never lost. */
		IOQcomOsmTier lockedWant = computeClusterWantTier(dom, nowTicks);
		IOQcomOsmTier lockedCur = (IOQcomOsmTier)__atomic_load_n(&d.tier, __ATOMIC_SEQ_CST);
		uint64_t hold = __atomic_load_n(&d.holdUntilTicks, __ATOMIC_RELAXED);

		if (lockedWant >= kIOQcomOsmTierMid && fHoldTicks > 0ULL) {
			uint64_t newHold = nowTicks + fHoldTicks;
			if (newHold > hold) {
				hold = newHold;
				__atomic_store_n(&d.holdUntilTicks, hold, __ATOMIC_RELAXED);
			}
		}

		if (lockedWant < lockedCur && lockedCur >= kIOQcomOsmTierMid &&
		    hold != 0ULL && nowTicks < hold) {
			armDeadlineIfSooner(hold);
		} else if (lockedWant != lockedCur) {
			__atomic_store_n(&d.tier, (uint32_t)lockedWant, __ATOMIC_SEQ_CST);
			if (lockedWant < lockedCur) {
				/* Dekker re-check: catch a concurrent fast-path scale-up. */
				IOQcomOsmTier recheck = computeClusterWantTier(dom, nowTicks);
				if (recheck > lockedWant) {
					lockedWant = recheck;
					__atomic_store_n(&d.tier, (uint32_t)lockedWant, __ATOMIC_SEQ_CST);
					if (lockedWant >= kIOQcomOsmTierMid && fHoldTicks > 0ULL) {
						__atomic_store_n(&d.holdUntilTicks, nowTicks + fHoldTicks, __ATOMIC_RELAXED);
					}
				}
			}
			if (lockedWant < kIOQcomOsmTierMid) {
				__atomic_store_n(&d.holdUntilTicks, 0ULL, __ATOMIC_RELAXED);
			}
			uint32_t idx = ioQcomCpuOsmIndexForTier(&d.lut, lockedWant);
			writeDomainIdxLocked(dom, idx);
			updateL3Locked();
		}
	}
	IOSimpleLockUnlockEnableInterrupt(fHwLock, istate);
}

void
IOQcomCpuOsm::onPerfCsw(uint32_t cpuId, uint64_t nowTicks, uint32_t oncoreClass)
{
	if (cpuId >= kIOQcomOsmMaxCpus) return;
	__atomic_add_fetch(&fCswCalls, 1ULL, __ATOMIC_RELAXED);
	__atomic_store_n(&fCpuClass[cpuId], oncoreClass, __ATOMIC_SEQ_CST);
	uint32_t dom = ioQcomCpuOsmDomainForCpu(cpuId);
	if (dom < kIOQcomOsmDomainCount) {
		evaluateCluster(dom, nowTicks);
	}
}

void
IOQcomCpuOsm::onPerfStateUpdate(uint32_t cpuId, uint64_t nowTicks, uint32_t perfClass)
{
	if (cpuId >= kIOQcomOsmMaxCpus) return;
	__atomic_add_fetch(&fStateCalls, 1ULL, __ATOMIC_RELAXED);
	__atomic_store_n(&fCpuClass[cpuId], perfClass, __ATOMIC_SEQ_CST);
	uint32_t dom = ioQcomCpuOsmDomainForCpu(cpuId);
	if (dom < kIOQcomOsmDomainCount) {
		evaluateCluster(dom, nowTicks);
	}
}

void
IOQcomCpuOsm::onPerfWorkInterval(uint32_t cpuId, uint64_t nowTicks)
{
	__atomic_add_fetch(&fWorkNotifyCalls, 1ULL, __ATOMIC_RELAXED);
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) ||
	    fMode != kIOQcomOsmModeDvfs || !fHwLock) {
		return;
	}

	IOInterruptState istate = IOSimpleLockLockDisableInterrupt(fHwLock);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE)) {
		uint32_t effCpu = (cpuId == 0xFFFFFFFFu) ? hwCurrentCpu() : cpuId;
		uint32_t dom = ioQcomCpuOsmDomainForCpu(effCpu);
		if (dom >= kIOQcomOsmDomainSilver && dom <= kIOQcomOsmDomainPrime &&
		    __atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE)) {
			uint64_t wiUntil = nowTicks + fWorkBoostTicks;
			uint64_t holdUntil = nowTicks + fHoldTicks;
			if (wiUntil > __atomic_load_n(&fDom[dom].workBoostUntilTicks, __ATOMIC_RELAXED)) {
				__atomic_store_n(&fDom[dom].workBoostUntilTicks, wiUntil, __ATOMIC_RELAXED);
			}
			if (holdUntil > __atomic_load_n(&fDom[dom].holdUntilTicks, __ATOMIC_RELAXED)) {
				__atomic_store_n(&fDom[dom].holdUntilTicks, holdUntil, __ATOMIC_RELAXED);
			}
			__atomic_store_n(&fDom[dom].tier, (uint32_t)kIOQcomOsmTierMax, __ATOMIC_SEQ_CST);
			uint32_t idx = ioQcomCpuOsmIndexForTier(&fDom[dom].lut, kIOQcomOsmTierMax);
			writeDomainIdxLocked(dom, idx);
			updateL3Locked();
			armDeadlineIfSooner((wiUntil > holdUntil) ? wiUntil : holdUntil);
		}
	}
	IOSimpleLockUnlockEnableInterrupt(fHwLock, istate);
}

void
IOQcomCpuOsm::onPerfDeadlinePassed(uint64_t nowTicks)
{
	__atomic_add_fetch(&fDeadlineCalls, 1ULL, __ATOMIC_RELAXED);
	/* XNU already atomically cleared sched_perfcontrol_callback_deadline to 0. */
	__atomic_store_n(&fArmedDeadline, 0ULL, __ATOMIC_RELAXED);
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) ||
	    fMode != kIOQcomOsmModeDvfs) {
		hwUpdateCallbackDeadline(0ULL);
		return;
	}

	/* Clear expired work-interval boosts and re-evaluate all 3 CPU clusters. */
	for (uint32_t dom = kIOQcomOsmDomainSilver; dom <= kIOQcomOsmDomainPrime; ++dom) {
		uint64_t wi = __atomic_load_n(&fDom[dom].workBoostUntilTicks, __ATOMIC_RELAXED);
		if (wi != 0ULL && nowTicks >= wi) {
			__atomic_store_n(&fDom[dom].workBoostUntilTicks, 0ULL, __ATOMIC_RELAXED);
		}
		evaluateCluster(dom, nowTicks);
	}

	if (fHwLock) {
		IOInterruptState istate = IOSimpleLockLockDisableInterrupt(fHwLock);
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&
		    !__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE)) {
			refreshCallbackDeadlineLocked(nowTicks);
		}
		IOSimpleLockUnlockEnableInterrupt(fHwLock, istate);
	}
}

void
IOQcomCpuOsm::applyAllTierLocked(IOQcomOsmTier tier, uint64_t holdUntilTicks, const char *reason)
{
	if (fHwLock) {
		IOInterruptState istate = IOSimpleLockLockDisableInterrupt(fHwLock);
		for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
			if (!__atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE)) continue;
			__atomic_store_n(&fDom[dom].tier, (uint32_t)tier, __ATOMIC_SEQ_CST);
			__atomic_store_n(&fDom[dom].holdUntilTicks, holdUntilTicks, __ATOMIC_RELAXED);
			if (tier == kIOQcomOsmTierSleep) {
				__atomic_store_n(&fDom[dom].workBoostUntilTicks, 0ULL, __ATOMIC_RELAXED);
			}
			uint32_t idx = ioQcomCpuOsmIndexForTier(&fDom[dom].lut, tier);
			writeDomainIdxLocked(dom, idx);
		}
		IOSimpleLockUnlockEnableInterrupt(fHwLock, istate);
	}
	SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 phase=%s tier=%u l3=%uMHz s=%uMHz g=%uMHz p=%uMHz csw=%llu dl=%llu tx=%llu\n",
	    reason ? reason : "set", (unsigned)tier,
	    domainCurrentKhz(kIOQcomOsmDomainL3) / 1000u,
	    domainCurrentKhz(kIOQcomOsmDomainSilver) / 1000u,
	    domainCurrentKhz(kIOQcomOsmDomainGold) / 1000u,
	    domainCurrentKhz(kIOQcomOsmDomainPrime) / 1000u,
	    (unsigned long long)__atomic_load_n(&fCswCalls, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&fDeadlineCalls, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&fTransitions, __ATOMIC_RELAXED));
}

void
IOQcomCpuOsm::armProbeTimerIfNeededLocked(void)
{
	if (!fTimer || fStopping || fDisplaySleeping || fMode < kIOQcomOsmModeDvfs) return;
	bool needRetry = false;
	for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
		if (fDom[dom].mapped && !__atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE) &&
		    fDom[dom].probeRetries < kIOQcomOsmProbeMaxRetries) {
			needRetry = true;
			break;
		}
	}
	if (needRetry) {
		fTimer->setTimeoutMS(kIOQcomOsmProbeRetryMs);
		fTimerArmed = true;
	}
}

void
IOQcomCpuOsm::handleProbeTimerLocked(void)
{
	fTimerArmed = false;
	if (fStopping || fDisplaySleeping || fMode < kIOQcomOsmModeDvfs) return;

	/*
	 * One-shot boot probe retry ONLY for late-online domains (Prime CPU 7
	 * reads en=0x2 until PSCI CPU_ON finishes). Once every domain is enabled
	 * or retries are exhausted, fTimer stays disarmed forever (0 Hz).
	 */
	uint32_t okCount = 0u;
	bool anyPending = false;
	uint64_t nowTicks = hwNowTicks();
	for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
		if (__atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE)) {
			okCount++;
			continue;
		}
		if (fDom[dom].mapped && fDom[dom].probeRetries < kIOQcomOsmProbeMaxRetries) {
			fDom[dom].probeRetries++;
			if (probeDomain(dom, true)) {
				okCount++;
				if (fHwLock) {
					IOInterruptState istate = IOSimpleLockLockDisableInterrupt(fHwLock);
					IOQcomOsmTier initTier = (fMode == kIOQcomOsmModeMaxAwake)
					    ? kIOQcomOsmTierMax
					    : computeClusterWantTier(dom, nowTicks);
					__atomic_store_n(&fDom[dom].tier, (uint32_t)initTier, __ATOMIC_SEQ_CST);
					writeDomainIdxLocked(dom, ioQcomCpuOsmIndexForTier(&fDom[dom].lut, initTier));
					updateL3Locked();
					IOSimpleLockUnlockEnableInterrupt(fHwLock, istate);
				}
			} else if (fDom[dom].probeRetries < kIOQcomOsmProbeMaxRetries) {
				anyPending = true;
			}
		}
	}

	if (anyPending) {
		fTimer->setTimeoutMS(kIOQcomOsmProbeRetryMs);
		fTimerArmed = true;
	} else {
		SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 phase=ready domains=%u/4 perfctl=%u timer=0 l3=%uMHz s=%uMHz g=%uMHz p=%uMHz tx=%llu\n",
		    okCount, fPerfRegistered ? 1u : 0u,
		    domainCurrentKhz(kIOQcomOsmDomainL3) / 1000u,
		    domainCurrentKhz(kIOQcomOsmDomainSilver) / 1000u,
		    domainCurrentKhz(kIOQcomOsmDomainGold) / 1000u,
		    domainCurrentKhz(kIOQcomOsmDomainPrime) / 1000u,
		    (unsigned long long)__atomic_load_n(&fTransitions, __ATOMIC_RELAXED));
	}
}

void
IOQcomCpuOsm::handleDisplaySleepLocked(bool sleeping)
{
	if (fStopping || fMode < kIOQcomOsmModeDvfs) return;
	if (sleeping == __atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE)) return;

	if (sleeping) {
		if (fTimer) fTimer->cancelTimeout();
		fTimerArmed = false;
		__atomic_store_n(&fDisplaySleeping, true, __ATOMIC_RELEASE);
		hwUpdateCallbackDeadline(0ULL);
		fSleepCycles++;
		applyAllTierLocked(kIOQcomOsmTierSleep, 0ULL, "sleep");
	} else {
		uint64_t nowTicks = hwNowTicks();
		uint64_t holdUntil = (fMode == kIOQcomOsmModeDvfs) ? (nowTicks + fHoldTicks) : 0ULL;
		__atomic_store_n(&fDisplaySleeping, false, __ATOMIC_RELEASE);
		applyAllTierLocked(kIOQcomOsmTierMax, holdUntil, "wake");
		if (fMode == kIOQcomOsmModeDvfs && holdUntil != 0ULL) {
			hwUpdateCallbackDeadline(holdUntil);
		}
		armProbeTimerIfNeededLocked();
	}
}

void
IOQcomCpuOsm::probeTimerAction(OSObject *owner, IOTimerEventSource *)
{
	IOQcomCpuOsm *self = (IOQcomCpuOsm *)owner;
	if (self) self->handleProbeTimerLocked();
}

IOReturn
IOQcomCpuOsm::sleepAction(OSObject *owner, void *arg0, void *, void *, void *)
{
	IOQcomCpuOsm *self = (IOQcomCpuOsm *)owner;
	if (self) self->handleDisplaySleepLocked(arg0 != NULL);
	return kIOReturnSuccess;
}

IOReturn
IOQcomCpuOsm::stopAction(OSObject *owner, void *, void *, void *, void *)
{
	IOQcomCpuOsm *self = (IOQcomCpuOsm *)owner;
	if (!self) return kIOReturnSuccess;
	__atomic_store_n(&self->fStopping, true, __ATOMIC_RELEASE);
	if (self->fTimer) self->fTimer->cancelTimeout();
	self->fTimerArmed = false;
	return kIOReturnSuccess;
}

void
IOQcomCpuOsm::onDisplaySleep(bool sleeping)
{
	if (fGate && fGateAdded) {
		(void)fGate->runAction(&IOQcomCpuOsm::sleepAction, (void *)(uintptr_t)(sleeping ? 1u : 0u));
	}
}

uint32_t
IOQcomCpuOsm::domainCurrentKhz(uint32_t dom) const
{
	if (dom >= kIOQcomOsmDomainCount || !__atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE)) return 0u;
	uint32_t idx = __atomic_load_n(&fDom[dom].curIdx, __ATOMIC_ACQUIRE);
	if (idx >= fDom[dom].lut.numEntries) return 0u;
	return fDom[dom].lut.entries[idx].freqKhz;
}

uint32_t
IOQcomCpuOsm::domainTargetIdx(uint32_t dom) const
{
	if (dom >= kIOQcomOsmDomainCount || !__atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE)) return 0u;
	return __atomic_load_n(&fDom[dom].curIdx, __ATOMIC_ACQUIRE);
}

bool
IOQcomCpuOsm::start(IOService *provider)
{
	if (!IOService::start(provider)) return false;
	fSuperStarted = true;
	fMode = hwParseModeBootArg();
	if (fMode == kIOQcomOsmModeOff) {
		SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 phase=start mode=0 disabled-by-bootarg\n");
		return false;
	}

	fHwLock = IOSimpleLockAlloc();
	fLoop   = IOWorkLoop::workLoop();
	fGate   = IOCommandGate::commandGate(this);
	fTimer  = IOTimerEventSource::timerEventSource(this, &IOQcomCpuOsm::probeTimerAction);
	if (!fHwLock || !fLoop || !fGate || !fTimer ||
	    fLoop->addEventSource(fGate) != kIOReturnSuccess) {
		releaseResources();
		return false;
	}
	fGateAdded = true;
	if (fLoop->addEventSource(fTimer) != kIOReturnSuccess) {
		releaseResources();
		return false;
	}
	fTimerAdded = true;

	fHoldTicks = hwMsToTicks(kIOQcomOsmHoldMs);
	fWorkBoostTicks = hwMsToTicks(kIOQcomOsmWorkBoostMs);

	uint32_t okCount = 0u;
	for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
		if (probeDomain(dom)) okCount++;
	}
	if (okCount == 0u) {
		SWEET_LOG_ERROR("SWEET CPUOSM: planID=P1 phase=start result=-1 domains=0/4\n");
		releaseResources();
		return false;
	}

	if (fMode >= kIOQcomOsmModeDvfs) {
		uint64_t nowTicks = hwNowTicks();
		uint64_t holdUntil = (fMode == kIOQcomOsmModeDvfs) ? (nowTicks + fHoldTicks) : 0ULL;
		applyAllTierLocked(kIOQcomOsmTierMax, holdUntil, "boot-boost");
		if (fMode == kIOQcomOsmModeDvfs) {
			fPerfRegistered = hwRegisterPerfControl(true);
			if (holdUntil != 0ULL) {
				hwUpdateCallbackDeadline(holdUntil);
			}
			SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 phase=perfctl registered=%u hold-ms=%u wi-ms=%u domains=%u/4\n",
			    fPerfRegistered ? 1u : 0u, kIOQcomOsmHoldMs, kIOQcomOsmWorkBoostMs, okCount);
		}
		armProbeTimerIfNeededLocked();
	} else {
		SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 phase=probe-only domains=%u/4 writes=0\n", okCount);
	}

#if !defined(SWEET_CPU_OSM_HOST_TEST)
	gCpuOsmSlot.publish(this);
#else
	gCpuOsmTestSlot = this;
#endif
	setProperty("SweetCpuOsmMode", (unsigned long long)fMode, 32);
	setProperty("SweetCpuOsmDomains", (unsigned long long)okCount, 32);
	registerService();
	return true;
}

bool
IOQcomCpuOsm::willTerminate(IOService *provider, IOOptionBits options)
{
	if (fGate && fGateAdded) {
		(void)fGate->runAction(&IOQcomCpuOsm::stopAction);
	}
	return IOService::willTerminate(provider, options);
}

void
IOQcomCpuOsm::releaseResources(void)
{
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	if (fPerfRegistered) {
		(void)hwRegisterPerfControl(false);
		fPerfRegistered = false;
	}
	hwUpdateCallbackDeadline(0ULL);

#if !defined(SWEET_CPU_OSM_HOST_TEST)
	gCpuOsmSlot.unpublish(this);
#else
	if (gCpuOsmTestSlot == this) gCpuOsmTestSlot = NULL;
#endif
	if (fGate && fGateAdded) {
		(void)fGate->runAction(&IOQcomCpuOsm::stopAction);
	}
	if (fLoop && fTimer && fTimerAdded) {
		fTimer->cancelTimeout();
		fLoop->removeEventSource(fTimer);
		fTimerAdded = false;
	}
	if (fLoop && fGate && fGateAdded) {
		fLoop->removeEventSource(fGate);
		fGateAdded = false;
	}
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fGate);
	OSSafeReleaseNULL(fLoop);
	if (fHwLock) {
		/* Barrier against any in-flight scheduler callback before unmapping. */
		IOInterruptState istate = IOSimpleLockLockDisableInterrupt(fHwLock);
		for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
			__atomic_store_n(&fDom[dom].enabled, false, __ATOMIC_RELEASE);
		}
		IOSimpleLockUnlockEnableInterrupt(fHwLock, istate);
		IOSimpleLockFree(fHwLock);
		fHwLock = NULL;
	}
	for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
		hwUnmapDomain(dom);
		__atomic_store_n(&fDom[dom].enabled, false, __ATOMIC_RELEASE);
	}
}

void
IOQcomCpuOsm::stop(IOService *provider)
{
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomCpuOsm::free(void)
{
	releaseResources();
	IOService::free();
}

extern "C" void
sweet_cpufreq_on_display_sleep(bool sleeping)
{
	IOQcomCpuOsm *ctrl = IOQcomCpuOsm::copyController();
	if (ctrl) {
		ctrl->onDisplaySleep(sleeping);
		ctrl->release();
	}
}

#endif /* ARM64_BOARD_CONFIG_MH2LM || SWEET_CPU_OSM_HOST_TEST */
