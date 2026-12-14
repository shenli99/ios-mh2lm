/*
 * Qualcomm SM8150 ARMv8-A 4K Stage-1 IOMMU page-table engine (S2).
 *
 * Pure software implementation (zero MMIO access). Uses pluggable 4K page
 * allocator and cache-clean ops so the identical translation unit runs both
 * inside XNU and under host ASan/UBSan.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomIommuDomain.h"
#include <IOKit/IOLib.h>
#include <string.h>

static inline uint32_t
l1Index(uint64_t iova)
{
	return (uint32_t)((iova >> 30) & 0x1ffULL);
}

static inline uint32_t
l2Index(uint64_t iova)
{
	return (uint32_t)((iova >> 21) & 0x1ffULL);
}

static inline uint32_t
l3Index(uint64_t iova)
{
	return (uint32_t)((iova >> 12) & 0x1ffULL);
}

uint64_t
IOQcomIommuDomain::encodeLeafPte(uint64_t phys, uint32_t flags)
{
	uint32_t attrIdx = kIOQcomIommuAttrNormalNC;
	uint64_t sh = kIOQcomPteShInner;
	if (flags & kIOQcomIommuMemDevice) {
		attrIdx = kIOQcomIommuAttrDevice;
		sh = kIOQcomPteShOuter;
	} else if (flags & kIOQcomIommuMemCacheable) {
		attrIdx = kIOQcomIommuAttrNormalWB;
		sh = kIOQcomPteShInner;
	}

	uint64_t pte = (phys & kIOQcomPteAddrMask) |
	    kIOQcomPteValid | kIOQcomPteTableOrPage |
	    ((uint64_t)attrIdx << kIOQcomPteAttrShift) |
	    sh | kIOQcomPteAf | kIOQcomPteNg;
	if ((flags & kIOQcomIommuProtExec) == 0u) {
		pte |= (kIOQcomPtePxn | kIOQcomPteUxn);
	}
	if ((flags & kIOQcomIommuProtPriv) == 0u) {
		pte |= kIOQcomPteApUnpriv;
	}
	if ((flags & kIOQcomIommuProtWrite) == 0u) {
		pte |= kIOQcomPteApRdOnly;
	}
	return pte;
}

IOQcomIommuDomain::IOQcomIommuDomain()
    : fRoot(NULL), fMode(kIOQcomIommuDomainStage1), fAsid(0),
      fL2Count(0), fL3Count(0), fMappedPages(0), fTlbiGeneration(0),
      fInitialized(false)
{
	memset(&fOps, 0, sizeof(fOps));
}

IOQcomIommuDomain::~IOQcomIommuDomain()
{
	destroy();
}

void
IOQcomIommuDomain::cleanEntry(const uint64_t *entryPtr)
{
	if (fOps.cleanRange && entryPtr) {
		fOps.cleanRange(fOps.ctx, entryPtr, sizeof(uint64_t));
	}
}

IOQcomIommuTableNode *
IOQcomIommuDomain::allocTable(bool withChildren)
{
	if (!fOps.allocPage) return NULL;
	IOQcomIommuTableNode *node = (IOQcomIommuTableNode *)IOMalloc(sizeof(IOQcomIommuTableNode));
	if (!node) return NULL;
	memset(node, 0, sizeof(*node));

	if (withChildren) {
		size_t sz = sizeof(IOQcomIommuTableNode *) * (size_t)kIOQcomIommuEntries;
		node->children = (IOQcomIommuTableNode **)IOMalloc(sz);
		if (!node->children) {
			IOFree(node, sizeof(IOQcomIommuTableNode));
			return NULL;
		}
		memset(node->children, 0, sz);
	}

	uint64_t *va = NULL;
	uint64_t pa = 0;
	void *cookie = NULL;
	if (!fOps.allocPage(fOps.ctx, &va, &pa, &cookie) || !va ||
	    (pa & kIOQcomIommuPageMask) != 0ULL || pa >= kIOQcomIommuMaxPa) {
		if (va && fOps.freePage) fOps.freePage(fOps.ctx, va, pa, cookie);
		if (node->children) {
			IOFree(node->children,
			    sizeof(IOQcomIommuTableNode *) * (size_t)kIOQcomIommuEntries);
		}
		IOFree(node, sizeof(IOQcomIommuTableNode));
		return NULL;
	}
	memset(va, 0, (size_t)kIOQcomIommuPageSize);
	if (fOps.cleanRange) {
		fOps.cleanRange(fOps.ctx, va, (size_t)kIOQcomIommuPageSize);
	}
	node->va = va;
	node->pa = pa;
	node->cookie = cookie;
	node->liveEntries = 0;
	return node;
}

void
IOQcomIommuDomain::freeTable(IOQcomIommuTableNode *node)
{
	if (!node) return;
	if (node->children) {
		for (uint32_t i = 0; i < (uint32_t)kIOQcomIommuEntries; ++i) {
			if (node->children[i]) {
				freeTable(node->children[i]);
				node->children[i] = NULL;
			}
		}
		IOFree(node->children,
		    sizeof(IOQcomIommuTableNode *) * (size_t)kIOQcomIommuEntries);
		node->children = NULL;
	}
	if (node->va && fOps.freePage) {
		fOps.freePage(fOps.ctx, node->va, node->pa, node->cookie);
	}
	IOFree(node, sizeof(IOQcomIommuTableNode));
}

IOReturn
IOQcomIommuDomain::init(IOQcomIommuDomainMode mode, uint16_t asid,
    const IOQcomIommuPageOps *ops)
{
	if (fInitialized) return kIOReturnBusy;
	if (mode != kIOQcomIommuDomainStage1 && mode != kIOQcomIommuDomainBypass) {
		return kIOReturnBadArgument;
	}
	fMode = (uint32_t)mode;
	fAsid = asid;
	fL2Count = 0;
	fL3Count = 0;
	fMappedPages = 0;
	fTlbiGeneration = 0;

	if (mode == kIOQcomIommuDomainBypass) {
		memset(&fOps, 0, sizeof(fOps));
		fRoot = NULL;
		fInitialized = true;
		return kIOReturnSuccess;
	}

	if (!ops || !ops->allocPage || !ops->freePage) {
		return kIOReturnBadArgument;
	}
	fOps = *ops;
	fRoot = allocTable(true);
	if (!fRoot) {
		memset(&fOps, 0, sizeof(fOps));
		return kIOReturnNoMemory;
	}
	fInitialized = true;
	return kIOReturnSuccess;
}

void
IOQcomIommuDomain::destroy(void)
{
	if (!fInitialized) return;
	if (fRoot) {
		freeTable(fRoot);
		fRoot = NULL;
	}
	fL2Count = 0;
	fL3Count = 0;
	fMappedPages = 0;
	fInitialized = false;
	memset(&fOps, 0, sizeof(fOps));
}

bool
IOQcomIommuDomain::isMappedPage(uint64_t iova) const
{
	if (!fRoot) return false;
	IOQcomIommuTableNode *l2 = fRoot->children[l1Index(iova)];
	if (!l2) return false;
	IOQcomIommuTableNode *l3 = l2->children[l2Index(iova)];
	if (!l3) return false;
	return (l3->va[l3Index(iova)] & kIOQcomPteValid) != 0ULL;
}

IOReturn
IOQcomIommuDomain::mapOnePage(uint64_t iova, uint64_t phys, uint64_t pte)
{
	(void)phys;
	uint32_t i1 = l1Index(iova);
	uint32_t i2 = l2Index(iova);
	uint32_t i3 = l3Index(iova);

	IOQcomIommuTableNode *l2 = fRoot->children[i1];
	bool freshL2 = false;
	if (!l2) {
		l2 = allocTable(true);
		if (!l2) return kIOReturnNoMemory;
		freshL2 = true;
	}

	IOQcomIommuTableNode *l3 = l2->children[i2];
	if (!l3) {
		l3 = allocTable(false);
		if (!l3) {
			if (freshL2) freeTable(l2);
			return kIOReturnNoMemory;
		}
		l2->children[i2] = l3;
		l2->va[i2] = (l3->pa & kIOQcomPteAddrMask) | kIOQcomPteValid | kIOQcomPteTableOrPage;
		cleanEntry(&l2->va[i2]);
		l2->liveEntries++;
		fL3Count++;
	}

	if (freshL2) {
		fRoot->children[i1] = l2;
		fRoot->va[i1] = (l2->pa & kIOQcomPteAddrMask) | kIOQcomPteValid | kIOQcomPteTableOrPage;
		cleanEntry(&fRoot->va[i1]);
		fRoot->liveEntries++;
		fL2Count++;
	}

	l3->va[i3] = pte;
	cleanEntry(&l3->va[i3]);
	l3->liveEntries++;
	fMappedPages++;
	return kIOReturnSuccess;
}

void
IOQcomIommuDomain::unmapOnePageUnchecked(uint64_t iova)
{
	uint32_t i1 = l1Index(iova);
	uint32_t i2 = l2Index(iova);
	uint32_t i3 = l3Index(iova);
	IOQcomIommuTableNode *l2 = fRoot->children[i1];
	if (!l2) return;
	IOQcomIommuTableNode *l3 = l2->children[i2];
	if (!l3) return;
	if ((l3->va[i3] & kIOQcomPteValid) == 0ULL) return;

	l3->va[i3] = 0ULL;
	cleanEntry(&l3->va[i3]);
	if (l3->liveEntries > 0u) l3->liveEntries--;
	if (fMappedPages > 0ULL) fMappedPages--;

	if (l3->liveEntries == 0u) {
		l2->va[i2] = 0ULL;
		cleanEntry(&l2->va[i2]);
		l2->children[i2] = NULL;
		freeTable(l3);
		if (fL3Count > 0u) fL3Count--;
		if (l2->liveEntries > 0u) l2->liveEntries--;
		if (l2->liveEntries == 0u) {
			fRoot->va[i1] = 0ULL;
			cleanEntry(&fRoot->va[i1]);
			fRoot->children[i1] = NULL;
			freeTable(l2);
			if (fL2Count > 0u) fL2Count--;
			if (fRoot->liveEntries > 0u) fRoot->liveEntries--;
		}
	}
}

IOReturn
IOQcomIommuDomain::map(uint64_t iova, uint64_t phys, uint64_t size, uint32_t flags)
{
	if (!fInitialized) return kIOReturnNotReady;
	if (fMode != kIOQcomIommuDomainStage1) return kIOReturnUnsupported;
	if (!size || (iova & kIOQcomIommuPageMask) != 0ULL ||
	    (phys & kIOQcomIommuPageMask) != 0ULL ||
	    (size & kIOQcomIommuPageMask) != 0ULL) {
		return kIOReturnBadArgument;
	}
	if ((flags & ~kIOQcomIommuValidFlags) != 0u ||
	    (flags & kIOQcomIommuProtRead) == 0u ||
	    ((flags & kIOQcomIommuMemDevice) && (flags & kIOQcomIommuMemCacheable))) {
		return kIOReturnBadArgument;
	}
	if (iova > kIOQcomIommuMaxIova || size > kIOQcomIommuMaxIova - iova ||
	    phys > kIOQcomIommuMaxPa || size > kIOQcomIommuMaxPa - phys) {
		return kIOReturnBadArgument;
	}

	uint64_t pages = size >> kIOQcomIommuPageShift;
	/* Pre-scan to reject any overlap before mutating page tables. */
	for (uint64_t p = 0; p < pages; ++p) {
		if (isMappedPage(iova + (p << kIOQcomIommuPageShift))) {
			return kIOReturnBusy;
		}
	}

	for (uint64_t p = 0; p < pages; ++p) {
		uint64_t curIova = iova + (p << kIOQcomIommuPageShift);
		uint64_t curPhys = phys + (p << kIOQcomIommuPageShift);
		uint64_t pte = encodeLeafPte(curPhys, flags);
		IOReturn rc = mapOnePage(curIova, curPhys, pte);
		if (rc != kIOReturnSuccess) {
			/* Atomic rollback of every page mapped so far. */
			for (uint64_t r = 0; r < p; ++r) {
				unmapOnePageUnchecked(iova + (r << kIOQcomIommuPageShift));
			}
			return rc;
		}
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomIommuDomain::unmap(uint64_t iova, uint64_t size)
{
	if (!fInitialized) return kIOReturnNotReady;
	if (fMode != kIOQcomIommuDomainStage1) return kIOReturnUnsupported;
	if (!size || (iova & kIOQcomIommuPageMask) != 0ULL ||
	    (size & kIOQcomIommuPageMask) != 0ULL) {
		return kIOReturnBadArgument;
	}
	if (iova > kIOQcomIommuMaxIova || size > kIOQcomIommuMaxIova - iova) {
		return kIOReturnBadArgument;
	}

	uint64_t pages = size >> kIOQcomIommuPageShift;
	for (uint64_t p = 0; p < pages; ++p) {
		if (!isMappedPage(iova + (p << kIOQcomIommuPageShift))) {
			return kIOReturnNotFound;
		}
	}

	for (uint64_t p = 0; p < pages; ++p) {
		unmapOnePageUnchecked(iova + (p << kIOQcomIommuPageShift));
	}
	fTlbiGeneration++;
	return kIOReturnSuccess;
}

IOReturn
IOQcomIommuDomain::translate(uint64_t iova, uint64_t *physOut, uint64_t *pteOut) const
{
	if (!fInitialized || !physOut) return kIOReturnBadArgument;
	*physOut = 0;
	if (pteOut) *pteOut = 0;
	if (fMode == kIOQcomIommuDomainBypass) {
		if (iova >= kIOQcomIommuMaxPa) return kIOReturnBadArgument;
		*physOut = iova;
		return kIOReturnSuccess;
	}
	if (iova >= kIOQcomIommuMaxIova || !fRoot) return kIOReturnNotFound;

	uint32_t i1 = l1Index(iova);
	uint64_t e1 = fRoot->va[i1];
	if ((e1 & kIOQcomPteTypeMask) != (kIOQcomPteValid | kIOQcomPteTableOrPage)) {
		return kIOReturnNotFound;
	}
	IOQcomIommuTableNode *l2 = fRoot->children[i1];
	if (!l2 || (e1 & kIOQcomPteAddrMask) != l2->pa) return kIOReturnIOError;

	uint32_t i2 = l2Index(iova);
	uint64_t e2 = l2->va[i2];
	if ((e2 & kIOQcomPteTypeMask) != (kIOQcomPteValid | kIOQcomPteTableOrPage)) {
		return kIOReturnNotFound;
	}
	IOQcomIommuTableNode *l3 = l2->children[i2];
	if (!l3 || (e2 & kIOQcomPteAddrMask) != l3->pa) return kIOReturnIOError;

	uint32_t i3 = l3Index(iova);
	uint64_t pte = l3->va[i3];
	if ((pte & kIOQcomPteTypeMask) != (kIOQcomPteValid | kIOQcomPteTableOrPage)) {
		return kIOReturnNotFound;
	}
	*physOut = (pte & kIOQcomPteAddrMask) | (iova & kIOQcomIommuPageMask);
	if (pteOut) *pteOut = pte;
	return kIOReturnSuccess;
}

IOReturn
IOQcomIommuDomain::buildContextRegs(IOQcomIommuContextRegs *out) const
{
	if (!fInitialized || !out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	out->asid = fAsid;
	out->bypass = (fMode == kIOQcomIommuDomainBypass);
	if (out->bypass) {
		/* Bypass mode: M=0, HUPCF=1 (bit 8), CFIE=1 (bit 6), CFRE=1 (bit 5),
		 * AFE=1 (bit 2), TRE=1 (bit 1), SHCFG_NSH (3<<22). */
		out->sctlr = (3u << 22) | (1u << 8) | (1u << 6) | (1u << 5) |
		             (1u << 2) | (1u << 1);
		return kIOReturnSuccess;
	}
	/*
	 * ARM SMMU-500 AArch64 Stage-1 4KB 39-bit (T0SZ = 25), verbatim io-pgtable-arm.c:
	 *   TTBR0: ASID[63:48] | BADDR[47:12]
	 *   TCR:   EPD1=1 (23) | TG0=0 (4K) | SH0=2 (OS, non-coherent walk) | ORGN0=0 (NC) | IRGN0=0 (NC) | T0SZ=25
	 *   TCR2:  SEP_UPSTREAM=7 (15) | AS=1 (4, 16-bit ASID) | PASize=5 (48-bit)
	 *   SCTLR: SHCFG_NSH (22) | S1_ASIDPNE (12) | HUPCF (8) | CFIE (6) | CFRE (5) | AFE (2) | TRE (1) | M (0)
	 */
	out->ttbr0 = ((uint64_t)fAsid << 48) | (fRoot->pa & kIOQcomPteAddrMask);
	out->tcr   = (1u << 23) | (2u << 12) | 25u;
	out->tcr2  = (7u << 15) | (1u << 4) | 5u;
	out->mair0 = kIOQcomIommuMair0Value;
	out->mair1 = kIOQcomIommuMair1Value;
	out->sctlr = (3u << 22) | (1u << 12) | (1u << 8) | (1u << 6) |
	             (1u << 5) | (1u << 2) | (1u << 1) | (1u << 0);
	return kIOReturnSuccess;
}

void
IOQcomIommuDomain::copyStats(IOQcomIommuDomainStats *out) const
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	out->mode           = fMode;
	out->asid           = fAsid;
	out->l1Tables       = fRoot ? 1u : 0u;
	out->l2Tables       = fL2Count;
	out->l3Tables       = fL3Count;
	out->mappedPages    = fMappedPages;
	out->tlbiGeneration = fTlbiGeneration;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
