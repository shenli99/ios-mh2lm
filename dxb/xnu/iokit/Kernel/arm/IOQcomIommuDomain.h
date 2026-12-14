/*
 * Qualcomm SM8150 ARMv8-A 4K Stage-1 IOMMU page-table engine (S2).
 *
 * Pure software translation engine (zero MMIO writes):
 *   - 39-bit 3-level 4 KiB granule page table (L1 -> L2 -> L3, T0SZ=25, OAS=48-bit)
 *   - Supports Stage-1 Translated domains and explicit Bypass domains
 *   - Atomic map() with overlap refusal and OOM rollback (zero partial state/leaks)
 *   - Strict unmap() with empty L3/L2 table pruning and TLBI generation tracking
 *   - Builds exact SMMU-500 context bank register image (TTBR0/TCR/TCR2/MAIR/SCTLR)
 *     for S3/S4 hardware programming.
 */
#ifndef IOQCOM_IOMMU_DOMAIN_H
#define IOQCOM_IOMMU_DOMAIN_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOReturn.h>

enum : uint64_t {
	kIOQcomIommuPageSize    = 4096ULL,
	kIOQcomIommuPageShift   = 12ULL,
	kIOQcomIommuPageMask    = 0xfffULL,
	kIOQcomIommuEntries     = 512ULL,
	kIOQcomIommuVaBits      = 39ULL,
	kIOQcomIommuPaBits      = 48ULL,
	kIOQcomIommuMaxIova     = (1ULL << kIOQcomIommuVaBits),
	kIOQcomIommuMaxPa       = (1ULL << kIOQcomIommuPaBits),

	/* Descriptor bits (ARMv8-A 4K Stage-1 Long-Descriptor) */
	kIOQcomPteValid         = (1ULL << 0),
	kIOQcomPteTableOrPage   = (1ULL << 1),
	kIOQcomPteTypeMask      = 0x3ULL,
	kIOQcomPteAttrShift     = 2ULL,
	kIOQcomPteApUnpriv      = (1ULL << 6),
	kIOQcomPteApRdOnly      = (1ULL << 7),
	kIOQcomPteShOuter       = (2ULL << 8),
	kIOQcomPteShInner       = (3ULL << 8),
	kIOQcomPteAf            = (1ULL << 10),
	kIOQcomPteNg            = (1ULL << 11),
	kIOQcomPtePxn           = (1ULL << 53),
	kIOQcomPteUxn           = (1ULL << 54),
	kIOQcomPteAddrMask      = 0x0000fffffffff000ULL,
};

/* MAIR attribute indices */
enum : uint32_t {
	kIOQcomIommuAttrDevice   = 0u, /* MAIR byte 0: 0x00 Device-nGnRnE */
	kIOQcomIommuAttrNormalNC = 1u, /* MAIR byte 1: 0x44 Normal Non-Cacheable */
	kIOQcomIommuAttrNormalWB = 2u, /* MAIR byte 2: 0xff Normal WB-RWA */
	kIOQcomIommuMair0Value   = 0x00ff4400u,
	kIOQcomIommuMair1Value   = 0x00000000u,
};

enum IOQcomIommuDomainMode : uint32_t {
	kIOQcomIommuDomainStage1 = 0u,
	kIOQcomIommuDomainBypass = 1u,
};

enum : uint32_t {
	kIOQcomIommuProtRead     = (1u << 0),
	kIOQcomIommuProtWrite    = (1u << 1),
	kIOQcomIommuMemDevice    = (1u << 2), /* Device-nGnRnE (default Normal-NC) */
	kIOQcomIommuMemCacheable = (1u << 3), /* Normal WB-RWA */
	kIOQcomIommuProtPriv     = (1u << 4), /* Privileged-only (omits AP_UNPRIV; GMU IOMMU_PRIV) */
	kIOQcomIommuProtExec     = (1u << 5), /* Executable (omits PXN/UXN; GMU icache_mem) */
	kIOQcomIommuValidFlags   = (kIOQcomIommuProtRead | kIOQcomIommuProtWrite |
	                            kIOQcomIommuMemDevice | kIOQcomIommuMemCacheable |
	                            kIOQcomIommuProtPriv | kIOQcomIommuProtExec),
};

struct IOQcomIommuPageOps {
	void *ctx;
	/* Allocate one zeroed 4 KiB-aligned page table page; returns VA and PA. */
	bool (*allocPage)(void *ctx, uint64_t **vaOut, uint64_t *paOut, void **cookieOut);
	void (*freePage)(void *ctx, uint64_t *va, uint64_t pa, void *cookie);
	/* Clean page table writes to PoC for non-coherent SMMU table walker. */
	void (*cleanRange)(void *ctx, const void *va, size_t len);
};

struct IOQcomIommuContextRegs {
	uint64_t ttbr0;
	uint32_t tcr;
	uint32_t tcr2;
	uint32_t mair0;
	uint32_t mair1;
	uint32_t sctlr;
	uint16_t asid;
	bool     bypass;
};

struct IOQcomIommuDomainStats {
	uint32_t mode;
	uint16_t asid;
	uint32_t l1Tables;
	uint32_t l2Tables;
	uint32_t l3Tables;
	uint64_t mappedPages;
	uint64_t tlbiGeneration;
};

struct IOQcomIommuTableNode {
	uint64_t *va;
	uint64_t  pa;
	void     *cookie;
	uint32_t  liveEntries;
	IOQcomIommuTableNode **children; /* 512 pointers for L1/L2; NULL for L3 */
};

class IOQcomIommuDomain {
public:
	IOQcomIommuDomain();
	~IOQcomIommuDomain();

	/* Initialize Stage-1 or Bypass domain. For Stage-1, ops must be non-NULL. */
	IOReturn init(IOQcomIommuDomainMode mode, uint16_t asid, const IOQcomIommuPageOps *ops);
	void     destroy(void);

	bool     isInitialized(void) const { return fInitialized; }
	uint32_t mode(void) const { return fMode; }
	uint64_t rootTablePa(void) const { return fRoot ? fRoot->pa : 0ULL; }

	/* Map/unmap 4K-aligned [iova, iova + size) -> [phys, phys + size). */
	IOReturn map(uint64_t iova, uint64_t phys, uint64_t size, uint32_t flags);
	IOReturn unmap(uint64_t iova, uint64_t size);

	/* Pure software page-table walk for verification and debugging. */
	IOReturn translate(uint64_t iova, uint64_t *physOut, uint64_t *pteOut = NULL) const;

	/* Build SMMU-500 CB register image (0 hardware writes). */
	IOReturn buildContextRegs(IOQcomIommuContextRegs *out) const;
	void     copyStats(IOQcomIommuDomainStats *out) const;

	/* Pure descriptor helper (exposed for unit tests). */
	static uint64_t encodeLeafPte(uint64_t phys, uint32_t flags);

private:
	IOQcomIommuPageOps   fOps;
	IOQcomIommuTableNode *fRoot;
	uint32_t             fMode;
	uint16_t             fAsid;
	uint32_t             fL2Count;
	uint32_t             fL3Count;
	uint64_t             fMappedPages;
	uint64_t             fTlbiGeneration;
	bool                 fInitialized;

	IOQcomIommuTableNode *allocTable(bool withChildren);
	void                  freeTable(IOQcomIommuTableNode *node);
	IOReturn              mapOnePage(uint64_t iova, uint64_t phys, uint64_t pte);
	void                  unmapOnePageUnchecked(uint64_t iova);
	void                  cleanEntry(const uint64_t *entryPtr);
	bool                  isMappedPage(uint64_t iova) const;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_IOMMU_DOMAIN_H */
