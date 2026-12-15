/*
 * Qualcomm SM8150 Operating State Manager (OSM) CPU & L3 Frequency Driver (P1).
 */
#include "IOQcomCpuOsm.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM) || defined(SWEET_CPU_OSM_HOST_TEST)

#if !defined(SWEET_CPU_OSM_HOST_TEST)
#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"
extern "C" uint64_t sweet_cpu_idle_ticks(unsigned int cpu);
#endif

/* ---- Pure host-testable SM8150 OSM LUT parser & DVFS policy ---- */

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
	out->idleIdx = osmClosestIdxForKhz(out, maxIdx, (maxKhz * 45u) / 100u);
	out->midIdx  = osmClosestIdxForKhz(out, maxIdx, (maxKhz * 75u) / 100u);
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
ioQcomCpuOsmStepTier(IOQcomOsmTier curTier, uint32_t utilPct,
                     uint32_t *quietTicksInOut, bool displaySleeping,
                     bool cycleCounterValid, uint32_t mode)
{
	if (displaySleeping) {
		if (quietTicksInOut) *quietTicksInOut = 0u;
		return kIOQcomOsmTierSleep;
	}
	if (mode == kIOQcomOsmModeMaxAwake || !cycleCounterValid) {
		if (quietTicksInOut) *quietTicksInOut = 0u;
		return kIOQcomOsmTierMax;
	}
	if (utilPct >= 20u) {
		if (quietTicksInOut) *quietTicksInOut = 0u;
		return kIOQcomOsmTierMax;
	}
	if (utilPct >= 8u) {
		if (quietTicksInOut) *quietTicksInOut = 0u;
		return (curTier == kIOQcomOsmTierMax) ? kIOQcomOsmTierMid : kIOQcomOsmTierMid;
	}
	/* Quiet (< 8% util): hold for kIOQcomOsmIdleHoldTicks (600 ms) before stepping down. */
	uint32_t q = quietTicksInOut ? (*quietTicksInOut + 1u) : kIOQcomOsmIdleHoldTicks;
	if (quietTicksInOut) *quietTicksInOut = q;
	if (q < kIOQcomOsmIdleHoldTicks) {
		return curTier;
	}
	if (curTier == kIOQcomOsmTierMax) return kIOQcomOsmTierMid;
	return kIOQcomOsmTierIdle;
}

/* ---- IOQcomCpuOsm IOKit Driver ---- */

namespace {
#if !defined(SWEET_CPU_OSM_HOST_TEST)
static IOQcomSingletonSlot<IOQcomCpuOsm> gCpuOsmSlot = { NULL, NULL };
#else
static IOQcomCpuOsm *gCpuOsmTestSlot = NULL;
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
	fGateAdded = false;
	fTimerAdded = false;
	fTimerArmed = false;
	fStopping = false;
	fDisplaySleeping = false;
	fSuperStarted = false;
	fMode = kIOQcomOsmModeDvfs;
	fLastTickNs = 0ULL;
	fTransitions = 0ULL;
	fLastLogTx = 0ULL;
	fDvfsLogCount = 0u;
	fSleepCycles = 0ULL;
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
IOQcomCpuOsm::hwCpuIdleTicks(uint32_t cpu) const
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	return sweet_cpu_idle_ticks(cpu);
#else
	(void)cpu;
	return 0ULL;
#endif
}

uint64_t
IOQcomCpuOsm::hwNowNs(void) const
{
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
	return ns;
#else
	return 0ULL;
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
	d.bootIdx    = cur;
	d.curIdx     = cur;
	d.tier       = kIOQcomOsmTierMax;
	d.enabled    = true;
	d.idleValid  = (dom != kIOQcomOsmDomainL3);
	d.idlePrimed = false;

	uint32_t curMhz = d.lut.entries[cur].freqKhz / 1000u;
	uint32_t minMhz = d.lut.entries[d.lut.minIdx].freqKhz / 1000u;
	uint32_t maxMhz = d.lut.entries[d.lut.maxIdx].freqKhz / 1000u;
	SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 dom=%s base=%#llx en=1 percore=%u rows=%u cur=%u(%uMHz) min=%uMHz max=%uMHz\n",
	    d.name, (unsigned long long)d.physBase, d.perCoreDcvs ? 1u : 0u,
	    d.lut.numEntries, cur, curMhz, minMhz, maxMhz);
	return true;
}

void
IOQcomCpuOsm::writeDomainIdx(uint32_t dom, uint32_t idx)
{
	if (dom >= kIOQcomOsmDomainCount) return;
	DomainState &d = fDom[dom];
	if (!d.enabled || fMode < kIOQcomOsmModeDvfs) return;
	if (idx >= d.lut.numEntries) idx = d.lut.maxIdx;
	if (idx == d.curIdx) return;

	uint32_t writers = d.perCoreDcvs ? d.cores : 1u;
	for (uint32_t n = 0u; n < writers; ++n) {
		hwWrite32(dom, kIOQcomOsmRegPerfDesired0 + 4u * n, idx);
	}
	/* Readback barrier matching clk-cpu-osm.c::clk_osm_mb(). */
	(void)hwRead32(dom, kIOQcomOsmRegEnable);
	d.curIdx = idx;
	fTransitions++;
}

uint32_t
IOQcomCpuOsm::sampleDomainUtilPct(uint32_t dom, uint64_t deltaNs)
{
	DomainState &d = fDom[dom];
	if (!d.enabled || dom == kIOQcomOsmDomainL3 || deltaNs == 0ULL) return 0u;

	/*
	 * Measure true cluster busyness from SweetCPU's per-CPU PSCI C1/C4 idle
	 * residency counters (19.2 MHz CNTVCT_EL0 ticks). SM8150 OSM's hardware
	 * cycle counter is an always-running clock counter (not idle-gated), so
	 * deriving busy% from real idle residency lets idle screens step down
	 * smoothly while bursting immediately to max OPP under real CPU load.
	 */
	uint64_t wallTicks = (deltaNs * (uint64_t)kIOQcomOsmXoKhz) / 1000000ULL;
	if (wallTicks == 0ULL) return 100u;

	uint32_t maxBusyPct = 0u;
	bool anyIdleMoved = false;
	for (uint32_t c = 0u; c < d.cores && c < 4u; ++c) {
		uint64_t cur = hwCpuIdleTicks(d.firstCpu + c);
		if (d.idlePrimed) {
			uint64_t idleDelta = (cur >= d.prevIdleTicks[c]) ? (cur - d.prevIdleTicks[c]) : 0ULL;
			if (idleDelta > 0ULL) anyIdleMoved = true;
			uint32_t busyPct = (idleDelta >= wallTicks)
			    ? 0u
			    : (uint32_t)(100ULL - ((idleDelta * 100ULL) / wallTicks));
			if (busyPct > maxBusyPct) maxBusyPct = busyPct;
		}
		d.prevIdleTicks[c] = cur;
	}
	if (!d.idlePrimed) {
		d.idlePrimed = true;
		return 100u;
	}
	if (!anyIdleMoved) {
		/* Either 100% busy on every core OR PSCI idle stats are disabled. */
		if (d.idleValid && ++d.idleZeroTicks >= 4u) {
			d.idleValid = false;
		}
		return 100u;
	}
	d.idleZeroTicks = 0u;
	d.idleValid = true;
	return maxBusyPct;
}

void
IOQcomCpuOsm::applyAllTierLocked(IOQcomOsmTier tier, const char *reason)
{
	for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
		if (!fDom[dom].enabled) continue;
		fDom[dom].tier = tier;
		fDom[dom].quietTicks = 0u;
		uint32_t idx = ioQcomCpuOsmIndexForTier(&fDom[dom].lut, tier);
		writeDomainIdx(dom, idx);
	}
	SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 phase=%s tier=%u l3=%uMHz s=%uMHz g=%uMHz p=%uMHz tx=%llu\n",
	    reason ? reason : "set", (unsigned)tier,
	    domainCurrentKhz(kIOQcomOsmDomainL3) / 1000u,
	    domainCurrentKhz(kIOQcomOsmDomainSilver) / 1000u,
	    domainCurrentKhz(kIOQcomOsmDomainGold) / 1000u,
	    domainCurrentKhz(kIOQcomOsmDomainPrime) / 1000u,
	    (unsigned long long)fTransitions);
}

void
IOQcomCpuOsm::handleTickLocked(void)
{
	fTimerArmed = false;
	if (fStopping || fDisplaySleeping || fMode < kIOQcomOsmModeDvfs) return;

	uint64_t nowNs = hwNowNs();
	uint64_t deltaNs = (fLastTickNs && nowNs > fLastTickNs) ? (nowNs - fLastTickNs) : ((uint64_t)kIOQcomOsmTickMs * 1000000ULL);
	fLastTickNs = nowNs;

	IOQcomOsmTier maxClusterTier = kIOQcomOsmTierIdle;
	uint32_t utilPct[kIOQcomOsmDomainCount] = {};
	for (uint32_t dom = kIOQcomOsmDomainSilver; dom <= kIOQcomOsmDomainPrime; ++dom) {
		if (!fDom[dom].enabled) {
			/* Prime (CPU 7) OSM may read en=0x2 before PSCI CPU_ON finishes during SMP boot.
			 * Retry probe cleanly for up to 5 s (25 ticks) so late-online clusters join DVFS. */
			if (fDom[dom].mapped && fDom[dom].probeRetries < 25u) {
				fDom[dom].probeRetries++;
				if (probeDomain(dom, true)) {
					writeDomainIdx(dom, ioQcomCpuOsmIndexForTier(&fDom[dom].lut, kIOQcomOsmTierMax));
					maxClusterTier = kIOQcomOsmTierMax;
				}
			}
			continue;
		}
		uint32_t util = sampleDomainUtilPct(dom, deltaNs);
		utilPct[dom] = util;
		IOQcomOsmTier nextTier = ioQcomCpuOsmStepTier(
		    fDom[dom].tier, util, &fDom[dom].quietTicks, false, fDom[dom].idleValid, fMode);
		fDom[dom].tier = nextTier;
		uint32_t idx = ioQcomCpuOsmIndexForTier(&fDom[dom].lut, nextTier);
		writeDomainIdx(dom, idx);
		if (nextTier > maxClusterTier) maxClusterTier = nextTier;
	}
	if (fDom[kIOQcomOsmDomainL3].enabled) {
		fDom[kIOQcomOsmDomainL3].tier = maxClusterTier;
		uint32_t l3Idx = ioQcomCpuOsmIndexForTier(&fDom[kIOQcomOsmDomainL3].lut, maxClusterTier);
		writeDomainIdx(kIOQcomOsmDomainL3, l3Idx);
	}
	if (fTransitions != fLastLogTx &&
	    (fDvfsLogCount < 8u || (fTransitions - fLastLogTx) >= 12u)) {
		fLastLogTx = fTransitions;
		fDvfsLogCount++;
		SWEET_LOG_INFO("SWEET CPUOSM: planID=P1 phase=dvfs l3=%uMHz s=%uMHz(%u%%) g=%uMHz(%u%%) p=%uMHz(%u%%) tx=%llu\n",
		    domainCurrentKhz(kIOQcomOsmDomainL3) / 1000u,
		    domainCurrentKhz(kIOQcomOsmDomainSilver) / 1000u, utilPct[kIOQcomOsmDomainSilver],
		    domainCurrentKhz(kIOQcomOsmDomainGold) / 1000u, utilPct[kIOQcomOsmDomainGold],
		    domainCurrentKhz(kIOQcomOsmDomainPrime) / 1000u, utilPct[kIOQcomOsmDomainPrime],
		    (unsigned long long)fTransitions);
	}

	if (fTimer && fMode == kIOQcomOsmModeDvfs) {
		fTimer->setTimeoutMS(kIOQcomOsmTickMs);
		fTimerArmed = true;
	}
}

void
IOQcomCpuOsm::handleDisplaySleepLocked(bool sleeping)
{
	if (fStopping || fMode < kIOQcomOsmModeDvfs) return;
	if (sleeping == fDisplaySleeping) return;
	fDisplaySleeping = sleeping;

	if (sleeping) {
		if (fTimer) fTimer->cancelTimeout();
		fTimerArmed = false;
		fSleepCycles++;
		applyAllTierLocked(kIOQcomOsmTierSleep, "sleep");
	} else {
		fLastTickNs = hwNowNs();
		for (uint32_t dom = kIOQcomOsmDomainSilver; dom <= kIOQcomOsmDomainPrime; ++dom) {
			fDom[dom].idlePrimed = false;
		}
		applyAllTierLocked(kIOQcomOsmTierMax, "wake");
		if (fTimer && fMode == kIOQcomOsmModeDvfs) {
			fTimer->setTimeoutMS(kIOQcomOsmTickMs);
			fTimerArmed = true;
		}
	}
}

void
IOQcomCpuOsm::tickAction(OSObject *owner, IOTimerEventSource *)
{
	IOQcomCpuOsm *self = (IOQcomCpuOsm *)owner;
	if (self) self->handleTickLocked();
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
	self->fStopping = true;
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
	if (dom >= kIOQcomOsmDomainCount || !fDom[dom].enabled) return 0u;
	uint32_t idx = fDom[dom].curIdx;
	if (idx >= fDom[dom].lut.numEntries) return 0u;
	return fDom[dom].lut.entries[idx].freqKhz;
}

uint32_t
IOQcomCpuOsm::domainTargetIdx(uint32_t dom) const
{
	if (dom >= kIOQcomOsmDomainCount || !fDom[dom].enabled) return 0u;
	return fDom[dom].curIdx;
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

	fLoop  = IOWorkLoop::workLoop();
	fGate  = IOCommandGate::commandGate(this);
	fTimer = IOTimerEventSource::timerEventSource(this, &IOQcomCpuOsm::tickAction);
	if (!fLoop || !fGate || !fTimer ||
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
		fLastTickNs = hwNowNs();
		applyAllTierLocked(kIOQcomOsmTierMax, "boot-boost");
		if (fMode == kIOQcomOsmModeDvfs && fTimer) {
			fTimer->setTimeoutMS(kIOQcomOsmTickMs);
			fTimerArmed = true;
		}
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
	for (uint32_t dom = 0u; dom < kIOQcomOsmDomainCount; ++dom) {
		hwUnmapDomain(dom);
		fDom[dom].enabled = false;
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
