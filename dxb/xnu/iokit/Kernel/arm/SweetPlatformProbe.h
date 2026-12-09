/*
 * MH2LM P0 / S0 / Q0 / G0 read-only platform hardware baseline probe.
 *
 * Strictly zero-write observation of:
 *   - P0: SM8150 PDC (0x0b220000, size 0x400) enable banks & pin configs
 *   - S0: apps_smmu (0x15000000, GR0/GR1 size 0x2000) SMR/S2CR/CBAR occupancy
 *         and target Stream IDs (MDSS 0x800, QUPv3_2 SE 0x7a3, GPI 0x7b6,
 *         USB0 0x140, UFS 0x100)
 *   - Q0: GCC QUPv3_2 CBCRs (0x0011e004/008/144, 0x00152014) -> clock-gated
 *         read of QUPv3_2 wrapper (0x00cc0000) and SE17 (0x00c80000)
 *   - G0: clock-gated read of HLOS-owned gpi_dma2 GPII 1 (0x00c24000, never
 *         touching secure GPII 0/2)
 *
 * Zero MMIO writes exist anywhere in this module.
 */
#ifndef SWEET_PLATFORM_PROBE_H
#define SWEET_PLATFORM_PROBE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct SweetPlatformProbeOps {
	void *ctx;
	uintptr_t (*map_ro)(void *ctx, uint64_t phys, uint32_t size);
	void (*unmap_ro)(void *ctx, uintptr_t va, uint32_t size);
	uint32_t (*read32)(void *ctx, uintptr_t va, uint32_t off);
};

struct SweetPlatformProbeSummary {
	bool pdcOk;
	bool smmuOk;
	bool qupGccOk;
	bool qupSe17Read;
	bool gsiRead;
	bool rscTcsOk;
	uint32_t pdcEnabledCount;
	uint32_t smmuNumSmr;
	uint32_t smmuNumCb;
	uint32_t smmuValidSmr;
	uint32_t smmuFreeCb;
	uint32_t qupProto;
	uint32_t rscTcsCount;
	uint32_t rscNcpt;
	uint32_t rscNonEmptySlots;
	uint32_t totalReads;
	uint32_t totalWrites; /* structurally always 0 */
};

/* Kernel boot entry point (default hardware read-only ops, runs once). */
void sweet_platform_probe_run(void);

/* Testable entry point with injectable read-only MMIO ops. */
void sweet_platform_probe_execute(const struct SweetPlatformProbeOps *ops,
    struct SweetPlatformProbeSummary *summary);

#ifdef __cplusplus
}
#endif

#endif /* SWEET_PLATFORM_PROBE_H */
