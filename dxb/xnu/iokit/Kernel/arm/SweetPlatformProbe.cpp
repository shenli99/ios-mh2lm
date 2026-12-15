/*
 * MH2LM P0 / S0 / Q0 / G0 read-only hardware baseline probe.
 *
 * Contract:
 *   - Zero MMIO write helper in this translation unit.
 *   - QUPv3_2 / SE17 / GSI windows are NEVER touched unless GCC M_AHB and
 *     S_AHB CBCRs both report CLK_OFF (bit 31) == 0.
 *   - GSI probe touches ONLY HLOS-owned GPII 1 (bit 1 of sm8150 gpii-mask=0xfa,
 *     offset 0x24000 inside 0x00c00000); secure GPII 0/2 are never mapped.
 *   - Every emitted console row is strictly bounded under 254 bytes.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "SweetPlatformProbe.h"
#include <IOKit/IOLib.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size,
    unsigned int flags);
extern "C" void ml_io_unmap(vm_offset_t addr, vm_size_t size);

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

/* SM8150 physical windows (vendor android_kernel_lge_sm8150 verified). */
constexpr uint64_t kPdcPa        = 0x0b220000ULL;
constexpr uint32_t kPdcSize      = 0x00000400u;
constexpr uint32_t kPdcMaxPins   = 126u;
constexpr uint32_t kPdcEnBankOff = 0x10u;
constexpr uint32_t kPdcCfgOff    = 0x110u;

constexpr uint64_t kSmmuPa       = 0x15000000ULL;
constexpr uint32_t kSmmuSize     = 0x00002000u; /* GR0 + GR1 only */
constexpr uint32_t kSmmuMaxSmr   = 128u;
constexpr uint32_t kSmmuMaxCb    = 128u;

constexpr uint64_t kGccQup2Page  = 0x0011e000ULL;
constexpr uint64_t kGccVotePage  = 0x00152000ULL;
constexpr uint32_t kPageSize4K   = 0x00001000u;

constexpr uint64_t kQup2WrapPa   = 0x00cc0000ULL;
constexpr uint64_t kQup2Se17Pa   = 0x00c80000ULL;
constexpr uint64_t kQup2Gpii1Pa  = 0x00c24000ULL; /* 0x00c00000 + 0x20000 + 0x4000*1 */
constexpr uint32_t kQup2GpiiSize = 0x00004000u;

/* C8-03a: Apps RSC DRV2 (0x18220000) & TCS array (0x18220d00, stride 0x2a0). */
constexpr uint64_t kAppsRscDrvPa   = 0x18220000ULL;
constexpr uint32_t kAppsRscDrvSize = 0x00000100u;
constexpr uint64_t kAppsRscTcsPa   = 0x18220d00ULL;
constexpr uint32_t kAppsRscTcsSize = 0x00003000u;
constexpr uint32_t kAppsRscStride  = 0x000002a0u;
constexpr uint32_t kAppsRscMaxTcs  = 12u;

uintptr_t
hwMapRo(void *, uint64_t phys, uint32_t size)
{
	return (uintptr_t)ml_io_map_unmappable((vm_offset_t)phys, (vm_size_t)size, VM_WIMG_IO);
}

void
hwUnmapRo(void *, uintptr_t va, uint32_t size)
{
	if (!va) return;
	vm_offset_t addr = (vm_offset_t)va;
	ml_io_unmap(trunc_page(addr), round_page((vm_size_t)size + (addr & PAGE_MASK)));
}

uint32_t
hwRead32(void *, uintptr_t va, uint32_t off)
{
	uint32_t v = *(const volatile uint32_t *)(va + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

inline uint32_t
probeRd(const SweetPlatformProbeOps *ops, uintptr_t va, uint32_t off,
    SweetPlatformProbeSummary *sum)
{
	sum->totalReads++;
	return ops->read32(ops->ctx, va, off);
}

void
formatSmmuTarget(char *buf, size_t len, uint32_t sid,
    const uint32_t *smrs, const uint32_t *s2crs, uint32_t numSmr)
{
	for (uint32_t i = 0; i < numSmr; ++i) {
		uint32_t smr = smrs[i];
		if ((smr & 0x80000000u) == 0u) continue;
		uint32_t id = smr & 0x7fffu;
		uint32_t mask = (smr >> 16) & 0x7fffu;
		if ((sid & ~mask) == (id & ~mask)) {
			uint32_t s2cr = s2crs[i];
			uint32_t type = (s2cr >> 16) & 0x3u;
			uint32_t cb = s2cr & 0xffu;
			snprintf(buf, len, "i%u:t%u:cb%u", i, type, cb);
			return;
		}
	}
	snprintf(buf, len, "none");
}

void
probePdc(const SweetPlatformProbeOps *ops, SweetPlatformProbeSummary *sum)
{
	uintptr_t pdc = ops->map_ro(ops->ctx, kPdcPa, kPdcSize);
	if (!pdc) {
		SWEET_LOG_WARN("SWEET PDC PROBE: base=0xb220000 map-failed writes=0\n");
		return;
	}
	uint32_t banks[4] = {};
	uint32_t enabledCount = 0;
	for (uint32_t b = 0; b < 4u; ++b) {
		banks[b] = probeRd(ops, pdc, kPdcEnBankOff + b * 4u, sum);
	}
	uint32_t interestPins[kPdcMaxPins];
	uint32_t interestCount = 0;
	for (uint32_t pin = 0; pin < kPdcMaxPins; ++pin) {
		bool en = ((banks[pin / 32u] >> (pin % 32u)) & 1u) != 0u;
		if (en) enabledCount++;
		if (en || pin == 1u || pin == 6u || pin == 7u) {
			interestPins[interestCount++] = pin;
		}
	}
	sum->pdcOk = true;
	sum->pdcEnabledCount = enabledCount;
	SWEET_LOG_INFO("SWEET PDC PROBE: base=0xb220000 banks=%#x,%#x,%#x,%#x enabled=%u writes=0\n",
	    banks[0], banks[1], banks[2], banks[3], enabledCount);

	for (uint32_t i = 0; i < interestCount; ) {
		char row[192];
		size_t pos = 0;
		uint32_t batch = 0;
		while (i < interestCount && batch < 6u) {
			uint32_t pin = interestPins[i++];
			uint32_t cfg = probeRd(ops, pdc, kPdcCfgOff + pin * 4u, sum);
			bool en = ((banks[pin / 32u] >> (pin % 32u)) & 1u) != 0u;
			int n = snprintf(row + pos, sizeof(row) - pos, "%sp%u=%#x%s",
			    batch ? " " : "", pin, cfg, en ? "*" : "");
			if (n <= 0 || (size_t)n >= sizeof(row) - pos) break;
			pos += (size_t)n;
			batch++;
		}
		SWEET_LOG_INFO("SWEET PDC PROBE: cfg %s\n", row);
	}
	ops->unmap_ro(ops->ctx, pdc, kPdcSize);
}

void
probeSmmu(const SweetPlatformProbeOps *ops, SweetPlatformProbeSummary *sum)
{
	uintptr_t smmu = ops->map_ro(ops->ctx, kSmmuPa, kSmmuSize);
	if (!smmu) {
		SWEET_LOG_WARN("SWEET SMMU PROBE: base=0x15000000 map-failed writes=0\n");
		return;
	}
	uint32_t scr0 = probeRd(ops, smmu, 0x00u, sum);
	uint32_t id0  = probeRd(ops, smmu, 0x20u, sum);
	uint32_t id1  = probeRd(ops, smmu, 0x24u, sum);
	uint32_t id2  = probeRd(ops, smmu, 0x28u, sum);
	uint32_t gfsr = probeRd(ops, smmu, 0x48u, sum);

	uint32_t numSmr = id0 & 0xffu;
	uint32_t numCb  = id1 & 0xffu;
	if (numSmr > kSmmuMaxSmr) numSmr = kSmmuMaxSmr;
	if (numCb > kSmmuMaxCb) numCb = kSmmuMaxCb;

	uint32_t smrs[kSmmuMaxSmr];
	uint32_t s2crs[kSmmuMaxSmr];
	uint32_t validIdx[kSmmuMaxSmr];
	uint32_t validCount = 0, transCount = 0, bypassCount = 0, faultCount = 0;
	uint64_t cbUsedLo = 0, cbUsedHi = 0;

	for (uint32_t i = 0; i < numSmr; ++i) {
		smrs[i]  = probeRd(ops, smmu, 0x800u + i * 4u, sum);
		s2crs[i] = probeRd(ops, smmu, 0xc00u + i * 4u, sum);
		if ((smrs[i] & 0x80000000u) == 0u) continue;
		validIdx[validCount++] = i;
		uint32_t type = (s2crs[i] >> 16) & 0x3u;
		uint32_t cb   = s2crs[i] & 0xffu;
		if (type == 0u) {
			transCount++;
			if (cb < 64u) cbUsedLo |= (1ULL << cb);
			else if (cb < 128u) cbUsedHi |= (1ULL << (cb - 64u));
		} else if (type == 1u) {
			bypassCount++;
		} else if (type == 2u) {
			faultCount++;
		}
	}

	uint32_t cbarNz = 0, freeCb = 0;
	for (uint32_t k = 0; k < numCb; ++k) {
		uint32_t cbar = probeRd(ops, smmu, 0x1000u + k * 4u, sum);
		if (cbar != 0u) cbarNz++;
		bool used = (k < 64u) ? ((cbUsedLo >> k) & 1ULL) != 0u
		                      : ((cbUsedHi >> (k - 64u)) & 1ULL) != 0u;
		if (!used) freeCb++;
	}

	sum->smmuOk = true;
	sum->smmuNumSmr = numSmr;
	sum->smmuNumCb = numCb;
	sum->smmuValidSmr = validCount;
	sum->smmuFreeCb = freeCb;

	SWEET_LOG_INFO("SWEET SMMU PROBE: base=0x15000000 id0=%#x id1=%#x id2=%#x scr0=%#x gfsr=%#x smr=%u cb=%u writes=0\n",
	    id0, id1, id2, scr0, gfsr, numSmr, numCb);
	SWEET_LOG_INFO("SWEET SMMU PROBE: summary valid=%u trans=%u bypass=%u fault=%u cb-used=%#llx/%#llx cb-free=%u cbar-nz=%u\n",
	    validCount, transCount, bypassCount, faultCount,
	    (unsigned long long)cbUsedLo, (unsigned long long)cbUsedHi, freeCb, cbarNz);

	char tMdss[24], tQupSe[24], tQupGpi[24], tUsb0[24], tUfs[24];
	formatSmmuTarget(tMdss, sizeof(tMdss), 0x0800u, smrs, s2crs, numSmr);
	formatSmmuTarget(tQupSe, sizeof(tQupSe), 0x07a3u, smrs, s2crs, numSmr);
	formatSmmuTarget(tQupGpi, sizeof(tQupGpi), 0x07b6u, smrs, s2crs, numSmr);
	formatSmmuTarget(tUsb0, sizeof(tUsb0), 0x0140u, smrs, s2crs, numSmr);
	formatSmmuTarget(tUfs, sizeof(tUfs), 0x0100u, smrs, s2crs, numSmr);
	SWEET_LOG_INFO("SWEET SMMU PROBE: targets mdss=%s qup2-se=%s qup2-gpi=%s usb0=%s ufs=%s\n",
	    tMdss, tQupSe, tQupGpi, tUsb0, tUfs);

	for (uint32_t i = 0; i < validCount; ) {
		char row[192];
		size_t pos = 0;
		uint32_t batch = 0;
		while (i < validCount && batch < 4u) {
			uint32_t idx = validIdx[i++];
			uint32_t id = smrs[idx] & 0x7fffu;
			uint32_t mask = (smrs[idx] >> 16) & 0x7fffu;
			uint32_t type = (s2crs[idx] >> 16) & 0x3u;
			uint32_t cb = s2crs[idx] & 0xffu;
			int n = snprintf(row + pos, sizeof(row) - pos, "%s%u:%#x/%#x->t%u:c%u",
			    batch ? " " : "", idx, id, mask, type, cb);
			if (n <= 0 || (size_t)n >= sizeof(row) - pos) break;
			pos += (size_t)n;
			batch++;
		}
		SWEET_LOG_INFO("SWEET SMMU PROBE: smr %s\n", row);
	}
	ops->unmap_ro(ops->ctx, smmu, kSmmuSize);
}

void
probeQupv3AndGsi(const SweetPlatformProbeOps *ops, SweetPlatformProbeSummary *sum)
{
	uintptr_t gcc1e = ops->map_ro(ops->ctx, kGccQup2Page, kPageSize4K);
	uintptr_t gcc52 = ops->map_ro(ops->ctx, kGccVotePage, kPageSize4K);
	if (!gcc1e || !gcc52) {
		if (gcc1e) ops->unmap_ro(ops->ctx, gcc1e, kPageSize4K);
		if (gcc52) ops->unmap_ro(ops->ctx, gcc52, kPageSize4K);
		SWEET_LOG_WARN("SWEET QUPV3 PROBE: gcc-map-failed writes=0\n");
		return;
	}
	uint32_t mAhb  = probeRd(ops, gcc1e, 0x004u, sum);
	uint32_t sAhb  = probeRd(ops, gcc1e, 0x008u, sum);
	uint32_t s0Clk = probeRd(ops, gcc1e, 0x144u, sum);
	uint32_t vote2 = probeRd(ops, gcc52, 0x014u, sum);
	ops->unmap_ro(ops->ctx, gcc52, kPageSize4K);
	ops->unmap_ro(ops->ctx, gcc1e, kPageSize4K);

	sum->qupGccOk = true;
	bool ahbOn = ((mAhb & 0x80000000u) == 0u) && ((sAhb & 0x80000000u) == 0u);
	bool s0On  = ((s0Clk & 0x80000000u) == 0u);
	SWEET_LOG_INFO("SWEET QUPV3 PROBE: gcc m-ahb=%#x s-ahb=%#x s0=%#x vote2=%#x ahb-on=%u s0-on=%u writes=0\n",
	    mAhb, sAhb, s0Clk, vote2, ahbOn ? 1u : 0u, s0On ? 1u : 0u);

	if (!ahbOn) {
		SWEET_LOG_INFO("SWEET QUPV3 PROBE: wrap2-clocks-off; skipped 0xcc0000/0xc80000 reads safely (writes=0)\n");
		SWEET_LOG_INFO("SWEET GSI PROBE: gpi2-clocks-off; skipped gpii=1 reads safely (writes=0)\n");
		return;
	}

	uintptr_t wrap2 = ops->map_ro(ops->ctx, kQup2WrapPa, kPageSize4K);
	uintptr_t se17  = ops->map_ro(ops->ctx, kQup2Se17Pa, kPageSize4K);
	if (wrap2 && se17) {
		uint32_t hwVer = probeRd(ops, wrap2, 0x004u, sum);
		uint32_t st    = probeRd(ops, se17, 0x040u, sum);
		uint32_t mclk  = probeRd(ops, se17, 0x048u, sum);
		uint32_t fwRev = probeRd(ops, se17, 0x068u, sum);
		uint32_t dmaEn = probeRd(ops, se17, 0x258u, sum);
		uint32_t hwp0  = probeRd(ops, se17, 0xe24u, sum);
		uint32_t hwp1  = probeRd(ops, se17, 0xe28u, sum);
		uint32_t proto = (fwRev >> 28) & 0xfu;
		sum->qupSe17Read = true;
		sum->qupProto = proto;
		SWEET_LOG_INFO("SWEET QUPV3 PROBE: wrap2 ver=%#x se17=0xc80000 st=%#x mclk=%#x fw=%#x proto=%u dma=%#x hwp0=%#x hwp1=%#x writes=0\n",
		    hwVer, st, mclk, fwRev, proto, dmaEn, hwp0, hwp1);
	} else {
		SWEET_LOG_WARN("SWEET QUPV3 PROBE: wrap2/se17 map-failed writes=0\n");
	}
	if (se17) ops->unmap_ro(ops->ctx, se17, kPageSize4K);
	if (wrap2) ops->unmap_ro(ops->ctx, wrap2, kPageSize4K);

	uintptr_t gpii1 = ops->map_ro(ops->ctx, kQup2Gpii1Pa, kQup2GpiiSize);
	if (gpii1) {
		uint32_t ch0     = probeRd(ops, gpii1, 0x0000u, sum);
		uint32_t ch1     = probeRd(ops, gpii1, 0x0080u, sum);
		uint32_t ev0     = probeRd(ops, gpii1, 0x1000u, sum);
		uint32_t typeIrq = probeRd(ops, gpii1, 0x3080u, sum);
		uint32_t typeMsk = probeRd(ops, gpii1, 0x3088u, sum);
		uint32_t globSt  = probeRd(ops, gpii1, 0x3100u, sum);
		uint32_t errLog  = probeRd(ops, gpii1, 0x3200u, sum);
		sum->gsiRead = true;
		SWEET_LOG_INFO("SWEET GSI PROBE: gpi2=0xc00000 gpii=1 ch0=%#x ch1=%#x ev0=%#x irq=%#x msk=%#x glob=%#x err=%#x writes=0\n",
		    ch0, ch1, ev0, typeIrq, typeMsk, globSt, errLog);
		ops->unmap_ro(ops->ctx, gpii1, kQup2GpiiSize);
	} else {
		SWEET_LOG_WARN("SWEET GSI PROBE: gpi2 gpii=1 map-failed writes=0\n");
	}
}

void
probeAppsRscTcs(const SweetPlatformProbeOps *ops, SweetPlatformProbeSummary *sum)
{
	/* C8-03a: strictly read-only arrival snapshot of Apps RSC DRV2 SLEEP/WAKE
	 * TCS layout (slots 0..tcsCount-1, stride 0x2a0). Zero MMIO writes. */
	uintptr_t drv = ops->map_ro(ops->ctx, kAppsRscDrvPa, kAppsRscDrvSize);
	uintptr_t tcs = ops->map_ro(ops->ctx, kAppsRscTcsPa, kAppsRscTcsSize);
	if (!drv || !tcs) {
		if (tcs) ops->unmap_ro(ops->ctx, tcs, kAppsRscTcsSize);
		if (drv) ops->unmap_ro(ops->ctx, drv, kAppsRscDrvSize);
		SWEET_LOG_WARN("SWEET RSC TCS PROBE: planID=C8-03a map-failed writes=0\n");
		return;
	}
	uint32_t id     = probeRd(ops, drv, 0x00u, sum);
	uint32_t solver = probeRd(ops, drv, 0x04u, sum);
	uint32_t cfg    = probeRd(ops, drv, 0x0cu, sum);
	uint32_t irqEn  = probeRd(ops, tcs, 0x00u, sum);
	uint32_t irqSt  = probeRd(ops, tcs, 0x04u, sum);

	uint32_t tcsCount = (cfg >> 12) & 0x3fu;
	uint32_t ncpt     = (cfg >> 27) & 0x1fu;
	if (tcsCount > kAppsRscMaxTcs) tcsCount = kAppsRscMaxTcs;

	sum->rscTcsOk    = true;
	sum->rscTcsCount = tcsCount;
	sum->rscNcpt     = ncpt;
	SWEET_LOG_INFO(
	    "SWEET RSC TCS PROBE: planID=C8-03a drv=2 id=%#x solver=%#x tcs=%u ncpt=%u irq-en=%#x irq-st=%#x writes=0\n",
	    id, solver, tcsCount, ncpt, irqEn, irqSt);

	for (uint32_t baseSlot = 0; baseSlot < tcsCount; baseSlot += 4u) {
		char row[220];
		size_t pos = 0;
		uint32_t endSlot = (baseSlot + 4u < tcsCount) ? (baseSlot + 4u) : tcsCount;
		int n = snprintf(row, sizeof(row), "slots=%u..%u", baseSlot, endSlot - 1u);
		if (n > 0) pos = (size_t)n;
		for (uint32_t s = baseSlot; s < endSlot; ++s) {
			uint32_t off = s * kAppsRscStride;
			if (off + 0x40u > kAppsRscTcsSize) break;
			uint32_t ctrl  = probeRd(ops, tcs, off + 0x14u, sum);
			uint32_t st    = probeRd(ops, tcs, off + 0x18u, sum);
			uint32_t cmdEn = probeRd(ops, tcs, off + 0x1cu, sum);
			if (cmdEn != 0u) {
				sum->rscNonEmptySlots++;
				uint32_t c0Addr = probeRd(ops, tcs, off + 0x34u, sum);
				uint32_t c0Data = probeRd(ops, tcs, off + 0x38u, sum);
				if (pos < sizeof(row)) {
					int m = snprintf(row + pos, sizeof(row) - pos,
					    " s%u:c=%#x,st=%#x,en=%#x,a0=%#x,d0=%#x",
					    s, ctrl, st, cmdEn, c0Addr, c0Data);
					if (m > 0) pos += ((size_t)m < sizeof(row) - pos) ? (size_t)m : (sizeof(row) - pos - 1u);
				}
			} else if (pos < sizeof(row)) {
				int m = snprintf(row + pos, sizeof(row) - pos,
				    " s%u:c=%#x,st=%#x,en=0", s, ctrl, st);
				if (m > 0) pos += ((size_t)m < sizeof(row) - pos) ? (size_t)m : (sizeof(row) - pos - 1u);
			}
		}
		SWEET_LOG_INFO("SWEET RSC TCS PROBE: planID=C8-03a %s writes=0\n", row);
	}

	ops->unmap_ro(ops->ctx, tcs, kAppsRscTcsSize);
	ops->unmap_ro(ops->ctx, drv, kAppsRscDrvSize);
}

} /* namespace */

extern "C" void
sweet_platform_probe_execute(const SweetPlatformProbeOps *ops,
    SweetPlatformProbeSummary *summary)
{
	SweetPlatformProbeSummary local;
	memset(&local, 0, sizeof(local));
	SweetPlatformProbeSummary *sum = summary ? summary : &local;
	memset(sum, 0, sizeof(*sum));
	if (!ops || !ops->map_ro || !ops->unmap_ro || !ops->read32) {
		return;
	}
	probePdc(ops, sum);
	probeSmmu(ops, sum);
	probeQupv3AndGsi(ops, sum);
	probeAppsRscTcs(ops, sum);
	SWEET_LOG_INFO("SWEET PLATFORM PROBE: planID=P0S0Q0G0 result=0 pdc=%u smmu=%u qupv3=%u gsi=%u reads=%u writes=0\n",
	    sum->pdcOk ? 1u : 0u, sum->smmuOk ? 1u : 0u,
	    sum->qupSe17Read ? 1u : 0u, sum->gsiRead ? 1u : 0u,
	    sum->totalReads);
}

extern "C" void
sweet_platform_probe_run(void)
{
	static bool ran;
	if (ran) return;
	ran = true;
#if defined(KERNEL)
	/* Read-only bring-up baseline dump only when debug logging is enabled (sweetlog=3). */
	if (!sweet_log_level_enabled(3u)) {
		return;
	}
#endif
	const SweetPlatformProbeOps hwOps = {
		nullptr, hwMapRo, hwUnmapRo, hwRead32
	};
	sweet_platform_probe_execute(&hwOps, nullptr);
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
