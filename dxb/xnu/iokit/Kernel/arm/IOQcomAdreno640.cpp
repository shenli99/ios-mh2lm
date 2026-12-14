/*
 * Qualcomm SM8150 V2 Adreno 640 Native GPU Driver (IOQcomAdreno640) — G0 Zero-Write Recon.
 */
#include "IOQcomAdreno640.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
#include "IOQcomExt4.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <string.h>
#if !defined(SWEET_GPU_HOST_TEST)
#include <IOKit/IOMemoryDescriptor.h>
#include "IOQcomSMMU.h"
#include "IOQcomQMP.h"
#include "IOQcomSCM.h"
#include "IOQcomUFS.h"
#include "SweetRPMh.h"
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static const char kFwPathSqe[]    = "/firmware/a630_sqe.fw";
static const char kFwPathGmu[]    = "/firmware/a640_gmu.bin";
static const char kFwPathZapMdt[] = "/firmware/a640_zap.mdt";
static const char kFwPathZapB02[] = "/firmware/a640_zap.b02";

static inline uint16_t
gpuLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
gpuLe32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool
gpuReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
gpuReadU64Prop(IOService *provider, const char *key, uint64_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint64_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint64_t));
	return true;
}

static IOQcomSingletonSlot<IOQcomAdreno640> gAdrenoSlot = { NULL, NULL };

} /* namespace */

/* ---- Standalone Pure Firmware & Hardware Decoders (0 HW access, host-testable) ---- */

uint32_t
ioQcomAdrenoCrc32(const uint8_t *data, uint32_t len)
{
	uint32_t crc = 0xffffffffu;
	if (!data) return 0u;
	for (uint32_t i = 0u; i < len; ++i) {
		crc ^= (uint32_t)data[i];
		for (uint32_t b = 0u; b < 8u; ++b) {
			uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
			crc = (crc >> 1) ^ (0xedb88320u & mask);
		}
	}
	return ~crc;
}

void
ioQcomAdrenoDecodeSpeedBin(uint32_t rawQfpromWord, uint32_t *binOut, uint32_t *maxFreqMhzOut)
{
	uint32_t bin = (rawQfpromWord & 0xe0000000u) >> 29u;
	uint32_t maxMhz = (bin == 1u) ? 675u : 585u;
	if (binOut) *binOut = bin;
	if (maxFreqMhzOut) *maxFreqMhzOut = maxMhz;
}

bool
ioQcomAdrenoParseSqeFw(const uint8_t *buf, uint32_t len, IOQcomAdrenoSqeInfo *out)
{
	if (out) memset(out, 0, sizeof(*out));
	if (!buf || !out || len < 16u || len > kIOQcomGpuMaxFwBytes || (len & 3u) != 0u) {
		return false;
	}
	uint32_t hdr0 = gpuLe32(buf + 0u);
	uint32_t ver  = gpuLe32(buf + 4u);
	if (hdr0 != 0u || ver == 0u) return false;

	out->sizeBytes  = len;
	out->dwordCount = len / 4u;
	out->header0    = hdr0;
	out->fwVersion  = ver;
	out->crc32      = ioQcomAdrenoCrc32(buf, len);
	return true;
}

bool
ioQcomAdrenoParseGmuFw(const uint8_t *buf, uint32_t len, IOQcomAdrenoGmuFwInfo *out)
{
	if (out) memset(out, 0, sizeof(*out));
	if (!buf || !out || len < 16u || len > kIOQcomGpuMaxFwBytes) return false;

	uint32_t off = 0u;
	while (off < len) {
		if (len - off < 16u) return false;
		uint32_t addr  = gpuLe32(buf + off + 0u);
		uint32_t bsize = gpuLe32(buf + off + 4u);
		off += 16u;

		if (bsize == 0u) continue;
		if ((bsize & 3u) != 0u || bsize > (len - off)) return false;

		uint64_t endAddr = (uint64_t)addr + (uint64_t)bsize;
		if (addr >= kIOQcomGmuItcmStart &&
		    endAddr <= (uint64_t)kIOQcomGmuItcmStart + kIOQcomGmuItcmSize) {
			out->itcmBlocks++;
			out->itcmBytes += bsize;
		} else if (addr >= kIOQcomGmuIcacheStart &&
		           endAddr <= (uint64_t)kIOQcomGmuIcacheStart + kIOQcomGmuIcacheSize) {
			out->icacheBlocks++;
			out->icacheBytes += bsize;
			uint32_t span = (uint32_t)(endAddr - kIOQcomGmuIcacheStart);
			if (span > out->icacheSpan) out->icacheSpan = span;
		} else if (addr >= kIOQcomGmuDtcmStart &&
		           endAddr <= (uint64_t)kIOQcomGmuDtcmStart + kIOQcomGmuDtcmSize) {
			out->dtcmBlocks++;
			out->dtcmBytes += bsize;
		} else if (addr >= kIOQcomGmuDcacheStart &&
		           endAddr <= (uint64_t)kIOQcomGmuDcacheStart + kIOQcomGmuDcacheSize) {
			out->dcacheBlocks++;
			out->dcacheBytes += bsize;
			uint32_t span = (uint32_t)(endAddr - kIOQcomGmuDcacheStart);
			if (span > out->dcacheSpan) out->dcacheSpan = span;
		} else {
			return false; /* Block outside SM8150 A640 GMU VMA */
		}

		out->blockCount++;
		off += bsize;
	}

	if (off != len || out->blockCount == 0u ||
	    out->itcmBlocks == 0u || out->dtcmBlocks == 0u ||
	    out->icacheBlocks == 0u || out->dcacheBlocks == 0u) {
		return false;
	}

	out->sizeBytes = len;
	out->crc32     = ioQcomAdrenoCrc32(buf, len);
	return true;
}

bool
ioQcomAdrenoParseZapMdt(const uint8_t *mdtBuf, uint32_t mdtLen,
    const uint8_t *b02Buf, uint32_t b02Len, uint64_t reservedSize, IOQcomAdrenoZapInfo *out)
{
	if (out) memset(out, 0, sizeof(*out));
	if (!mdtBuf || !b02Buf || !out || mdtLen < 52u || b02Len == 0u || reservedSize == 0ULL) {
		return false;
	}

	/* ELF32 LE magic & class checks */
	if (mdtBuf[0] != 0x7fu || mdtBuf[1] != 'E' || mdtBuf[2] != 'L' || mdtBuf[3] != 'F') {
		return false;
	}
	if (mdtBuf[4] != 1u || mdtBuf[5] != 1u) return false; /* ELFCLASS32 + ELFDATA2LSB */

	uint32_t phoff     = gpuLe32(mdtBuf + 28u);
	uint16_t phentsize = gpuLe16(mdtBuf + 42u);
	uint16_t phnum     = gpuLe16(mdtBuf + 44u);
	if (phentsize != 32u || phnum == 0u || phnum > 16u) return false;
	if (phoff > mdtLen || (uint64_t)phnum * 32ULL > (uint64_t)(mdtLen - phoff)) return false;

	uint32_t loadCount = 0u;
	uint32_t loadIdx   = 0u;
	uint32_t loadPa    = 0u;
	uint32_t loadFsz   = 0u;
	uint32_t loadMsz   = 0u;

	for (uint16_t i = 0u; i < phnum; ++i) {
		const uint8_t *ph = mdtBuf + phoff + (uint32_t)i * 32u;
		uint32_t pType   = gpuLe32(ph + 0u);
		uint32_t pPaddr  = gpuLe32(ph + 12u);
		uint32_t pFilesz = gpuLe32(ph + 16u);
		uint32_t pMemsz  = gpuLe32(ph + 20u);
		if (pType != 1u) continue; /* PT_LOAD */
		loadCount++;
		loadIdx = (uint32_t)i;
		loadPa  = pPaddr;
		loadFsz = pFilesz;
		loadMsz = pMemsz;
	}

	if (loadCount != 1u || loadFsz == 0u || loadFsz != b02Len ||
	    loadMsz < loadFsz || (uint64_t)loadMsz > reservedSize) {
		return false;
	}

	out->mdtBytes    = mdtLen;
	out->b02Bytes    = b02Len;
	out->phnum       = phnum;
	out->loadPhdrIdx = loadIdx;
	out->loadPaddr   = loadPa;
	out->loadFilesz  = loadFsz;
	out->loadMemsz   = loadMsz;
	out->mdtCrc32    = ioQcomAdrenoCrc32(mdtBuf, mdtLen);
	out->b02Crc32    = ioQcomAdrenoCrc32(b02Buf, b02Len);
	return true;
}

/* ---- IOQcomAdreno640 IOKit Driver ---- */

OSDefineMetaClassAndStructors(IOQcomAdreno640, IOService);
static_assert(sizeof(IOQcomAdreno640) <= (16u * 1024u), "IOQcomAdreno640 exceeds XNU 16 KiB OSObject limit");

IOQcomAdreno640 *
IOQcomAdreno640::copyController(void)
{
	return gAdrenoSlot.copy();
}

bool
IOQcomAdreno640::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock              = NULL;
	fProvider          = NULL;
	fReconCall         = NULL;
	fMode              = 1u;
	fReady             = false;
	fStopping          = false;
	fSuperStarted      = false;
	fReconScheduled    = false;
	fReconDone         = false;
	fReconOk           = false;
	fChipId            = 0u;
	fGmemSize          = 0u;
	memset(fRegBase, 0, sizeof(fRegBase));
	memset(fRegSize, 0, sizeof(fRegSize));
	memset(fIntids, 0, sizeof(fIntids));
	fZapBase           = 0ULL;
	fZapSize           = 0ULL;
	fZapPasId          = 0u;
	fQfpromSpeedBinOff = 0u;
	fSidUser           = 0u;
	fMaskUser          = 0u;
	fSidGmu            = 0u;
	fMaskGmu           = 0u;
	fSpeedBinValid     = false;
	fSpeedBinRaw       = 0u;
	fSpeedBin          = 0u;
	fMaxFreqMhz        = 0u;
	fGpuSmmuPresent    = false;
	fGpuSmmuDeferred   = false;
	fQmpReady          = false;
	fScmReady          = false;
	fUfsReady          = false;
	memset(&fArcGfx, 0, sizeof(fArcGfx));
	memset(&fArcCx, 0, sizeof(fArcCx));
	memset(&fArcMx, 0, sizeof(fArcMx));
	memset(fBcm, 0, sizeof(fBcm));
	fSqeOk             = false;
	memset(&fSqe, 0, sizeof(fSqe));
	fGmuFwOk           = false;
	memset(&fGmuFw, 0, sizeof(fGmuFw));
	fZapOk             = false;
	memset(&fZap, 0, sizeof(fZap));
	fWrites            = 0u;
	return true;
}

bool
IOQcomAdreno640::parseAdtProperties(IOService *provider)
{
	if (!provider) return false;

	uint32_t abi = 0u;
	if (!gpuReadU32Prop(provider, "sweet,gpu-abi", &abi) || abi != kIOQcomGpuAbiVersion) {
		return false;
	}
	if (!gpuReadU32Prop(provider, "sweet,gpu-chip-id", &fChipId) || fChipId != kIOQcomGpuChipIdA640V2) {
		return false;
	}
	if (!gpuReadU32Prop(provider, "sweet,gpu-gmem-size", &fGmemSize) || fGmemSize != kIOQcomGpuGmemSize) {
		return false;
	}
	if (!gpuReadU64Prop(provider, "sweet,gpu-zap-base", &fZapBase) || fZapBase != kIOQcomGpuZapBase ||
	    !gpuReadU64Prop(provider, "sweet,gpu-zap-size", &fZapSize) || fZapSize != kIOQcomGpuZapSize ||
	    !gpuReadU32Prop(provider, "sweet,gpu-zap-pas-id", &fZapPasId) || fZapPasId != kIOQcomGpuZapPasId) {
		return false;
	}
	if (!gpuReadU32Prop(provider, "sweet,gpu-qfprom-speedbin-off", &fQfpromSpeedBinOff) ||
	    (fQfpromSpeedBinOff & 3u) != 0u || fQfpromSpeedBinOff >= kIOQcomGpuQfpromPageSize) {
		return false;
	}
	if (!gpuReadU32Prop(provider, "sweet,gpu-smmu-sid-user", &fSidUser) ||
	    !gpuReadU32Prop(provider, "sweet,gpu-smmu-mask-user", &fMaskUser) ||
	    !gpuReadU32Prop(provider, "sweet,gpu-smmu-sid-gmu", &fSidGmu) ||
	    !gpuReadU32Prop(provider, "sweet,gpu-smmu-mask-gmu", &fMaskGmu)) {
		return false;
	}

	/* Verify all 6 SM8150 V2 MMIO windows (0 writes, never maps core/GMU/PDC in G0). */
	static const uint64_t kExpectedBase[kIOQcomGpuRegCount] = {
		kIOQcomGpuCoreBase,
		kIOQcomGpuCxDbgcBase,
		kIOQcomGpuGmuBase,
		kIOQcomGpuPdcCfgBaseV2,
		kIOQcomGpuPdcSeqBaseV2,
		kIOQcomGpuQfpromPageBase,
	};
	static const uint64_t kExpectedSize[kIOQcomGpuRegCount] = {
		kIOQcomGpuCoreSize,
		kIOQcomGpuCxDbgcSize,
		kIOQcomGpuGmuSize,
		kIOQcomGpuPdcCfgSize,
		kIOQcomGpuPdcSeqSize,
		kIOQcomGpuQfpromPageSize,
	};

	if (provider->getDeviceMemoryCount() < kIOQcomGpuRegCount) return false;
	for (uint32_t i = 0u; i < kIOQcomGpuRegCount; ++i) {
		IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(i);
		if (!mem) return false;
		uint64_t pa = (uint64_t)mem->getPhysicalAddress();
		uint64_t sz = (uint64_t)mem->getLength();
		if (pa != kExpectedBase[i] || sz != kExpectedSize[i]) return false;
		fRegBase[i] = pa;
		fRegSize[i] = sz;
	}

	/* Verify 3 level-high GIC SPIs: core 332, GMU HFI 336, GMU AO 337. */
	OSData *irqs = OSDynamicCast(OSData, provider->getProperty("interrupts"));
	if (!irqs || irqs->getLength() != (kIOQcomGpuIrqCount * 3u * sizeof(uint32_t)) || !irqs->getBytesNoCopy()) {
		return false;
	}
	static const uint32_t kExpectedIntid[kIOQcomGpuIrqCount] = {
		kIOQcomGpuIntidCore,
		kIOQcomGpuIntidGmuHfi,
		kIOQcomGpuIntidGmuAo,
	};
	const uint8_t *rawIrq = (const uint8_t *)irqs->getBytesNoCopy();
	for (uint32_t i = 0u; i < kIOQcomGpuIrqCount; ++i) {
		uint32_t intid = gpuLe32(rawIrq + (i * 3u + 0u) * 4u);
		uint32_t flags = gpuLe32(rawIrq + (i * 3u + 2u) * 4u);
		if (intid != kExpectedIntid[i] || flags != kIOQcomGpuIrqLevelHigh) return false;
		fIntids[i] = intid;
	}
	return true;
}

bool
IOQcomAdreno640::hwReadQfpromSpeedBin(uint32_t *rawWordOut)
{
	if (rawWordOut) *rawWordOut = 0u;
	if (!rawWordOut || !fProvider) return false;
#if !defined(SWEET_GPU_HOST_TEST)
	IOMemoryMap *map = fProvider->mapDeviceMemoryWithIndex(kIOQcomGpuRegIdxQfprom);
	if (!map) return false;
	vm_offset_t va = map->getVirtualAddress();
	bool ok = (va != 0 && (fQfpromSpeedBinOff + 4u) <= map->getLength());
	if (ok) {
		*rawWordOut = *(volatile uint32_t *)(va + fQfpromSpeedBinOff);
		__asm__ volatile("dsb ld" ::: "memory");
	}
	map->release();
	return ok;
#else
	return false;
#endif
}

bool
IOQcomAdreno640::hwCheckPlatformDeps(bool *gpuSmmuPresent, bool *gpuSmmuDeferred,
    bool *qmpReady, bool *scmReady, bool *ufsReady)
{
	if (gpuSmmuPresent)  *gpuSmmuPresent  = false;
	if (gpuSmmuDeferred) *gpuSmmuDeferred = false;
	if (qmpReady)        *qmpReady        = false;
	if (scmReady)        *scmReady        = false;
	if (ufsReady)        *ufsReady        = false;
#if !defined(SWEET_GPU_HOST_TEST)
	const uint64_t kWaitNs = 10000000000ULL; /* 10 s async match, zero IOSleep */
	IOQcomSMMU *gsmmu = IOQcomSMMU::waitForGpuController(kWaitNs);
	if (gsmmu) {
		if (gpuSmmuPresent)  *gpuSmmuPresent  = true;
		if (gpuSmmuDeferred) *gpuSmmuDeferred = gsmmu->isDeferredClockGate();
		gsmmu->release();
	}
	IOQcomQMP *qmp = IOQcomQMP::waitForController(kWaitNs);
	if (qmp) {
		if (qmpReady) *qmpReady = true;
		qmp->release();
	}
	IOQcomSCM *scm = IOQcomSCM::waitForController(kWaitNs);
	if (scm) {
		if (scmReady) *scmReady = true;
		scm->release();
	}
	IOQcomUFS *ufs = IOQcomUFS::waitForController(kWaitNs);
	if (ufs) {
		if (ufsReady) *ufsReady = true;
		ufs->release();
	}
	return (*gpuSmmuPresent && *qmpReady && *scmReady && *ufsReady);
#else
	return false;
#endif
}

bool
IOQcomAdreno640::hwQueryRpmhTables(IOQcomAdrenoArcInfo *gfxOut,
    IOQcomAdrenoArcInfo *cxOut, IOQcomAdrenoArcInfo *mxOut,
    IOQcomAdrenoBcmInfo bcmOut[kIOQcomGpuBcmCount])
{
	if (gfxOut) memset(gfxOut, 0, sizeof(*gfxOut));
	if (cxOut)  memset(cxOut, 0, sizeof(*cxOut));
	if (mxOut)  memset(mxOut, 0, sizeof(*mxOut));
	if (bcmOut) memset(bcmOut, 0, sizeof(IOQcomAdrenoBcmInfo) * kIOQcomGpuBcmCount);
#if !defined(SWEET_GPU_HOST_TEST)
	OSDictionary *match = IOService::serviceMatching("SweetRPMh");
	if (!match) return false;
	IOService *svc = IOService::waitForMatchingService(match, 10000000000ULL);
	match->release();
	SweetRPMh *rpmh = OSDynamicCast(SweetRPMh, svc);
	if (!rpmh) {
		if (svc) svc->release();
		return false;
	}

	auto queryArc = [&](const char *name, IOQcomAdrenoArcInfo *dst) {
		if (!dst) return;
		SweetArcSupply sup;
		memset(&sup, 0, sizeof(sup));
		if (rpmh->copyArcLevelTable(name, &sup) == kIOReturnSuccess && sup.count > 0u) {
			dst->valid   = true;
			dst->address = sup.address;
			dst->count   = (sup.count > kIOQcomGpuArcMaxLevels) ? kIOQcomGpuArcMaxLevels : sup.count;
			for (uint32_t i = 0u; i < dst->count; ++i) dst->levels[i] = sup.levels[i];
		}
	};
	queryArc("gfx.lvl", gfxOut);
	queryArc("cx.lvl",  cxOut);
	queryArc("mx.lvl",  mxOut);

	static const SweetDisplayBCM kGpuBcms[kIOQcomGpuBcmCount] = {
		SweetBCMSH0, SweetBCMMC0, SweetBCMACV, SweetBCMCN0,
	};
	bool allBcm = true;
	for (uint32_t i = 0u; i < kIOQcomGpuBcmCount; ++i) {
		SweetBcmMetadata meta;
		memset(&meta, 0, sizeof(meta));
		if (rpmh->copyBcmMetadata(kGpuBcms[i], &meta) == kIOReturnSuccess && meta.address != 0u) {
			bcmOut[i].valid      = true;
			bcmOut[i].address    = meta.address;
			bcmOut[i].unit       = meta.unit;
			bcmOut[i].width      = meta.width;
			bcmOut[i].vcd        = meta.vcd;
			bcmOut[i].enableMask = meta.enableMask;
		} else {
			allBcm = false;
		}
	}

	rpmh->release();
	return (gfxOut && gfxOut->valid && cxOut && cxOut->valid && mxOut && mxOut->valid && allBcm);
#else
	return false;
#endif
}

IOReturn
IOQcomAdreno640::hwReadVendorFirmware(const char *absPath,
    uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut)
{
#if !defined(SWEET_GPU_HOST_TEST)
	return ioQcomExt4ReadPartitionFile("vendor_a", absPath, dst, dstCap, sizeOut);
#else
	(void)absPath; (void)dst; (void)dstCap;
	if (sizeOut) *sizeOut = 0u;
	return kIOReturnUnsupported;
#endif
}

void
IOQcomAdreno640::reconWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomAdreno640 *self = (IOQcomAdreno640 *)p0;
	if (!self) return;
	self->runG0ReconWork();
	self->release();
}

void
IOQcomAdreno640::runG0ReconWork(void)
{
	IOLockLock(fLock);
	if (fStopping) {
		fReconScheduled = false;
		IOLockUnlock(fLock);
		return;
	}
	uint64_t zapSize = fZapSize;
	IOLockUnlock(fLock);

	/* 1. Read-only QFPROM speed-bin fuse (0x00784130, 0 writes). */
	uint32_t rawSpeed = 0u, bin = 0u, maxMhz = 0u;
	bool speedOk = hwReadQfpromSpeedBin(&rawSpeed);
	if (speedOk) {
		ioQcomAdrenoDecodeSpeedBin(rawSpeed, &bin, &maxMhz);
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=qfprom result=0 raw=0x%08x bin=%u max-mhz=%u\n",
		    rawSpeed, bin, maxMhz);
	} else {
		SWEET_LOG_WARN("SWEET GPU: planID=G0 phase=qfprom result=-1\n");
	}

	/* 2. Asynchronous platform dependency check (gpu-smmu/QMP/SCM/UFS, 0 writes). */
	bool smmuPresent = false, smmuDeferred = false;
	bool qmpOk = false, scmOk = false, ufsOk = false;
	bool depsOk = hwCheckPlatformDeps(&smmuPresent, &smmuDeferred, &qmpOk, &scmOk, &ufsOk);
	SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=deps result=%d smmu=%u deferred=%u qmp=%u scm=%u ufs=%u\n",
	    depsOk ? 0 : -1, smmuPresent ? 1u : 0u, smmuDeferred ? 1u : 0u,
	    qmpOk ? 1u : 0u, scmOk ? 1u : 0u, ufsOk ? 1u : 0u);

	/* 3. Read-only SweetRPMh cmd-db ARC (gfx/cx/mx) & BCM (SH0/MC0/ACV/CN0) query. */
	IOQcomAdrenoArcInfo arcGfx, arcCx, arcMx;
	IOQcomAdrenoBcmInfo bcm[kIOQcomGpuBcmCount];
	bool rpmhOk = hwQueryRpmhTables(&arcGfx, &arcCx, &arcMx, bcm);
	SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=rpmh-arc result=%d gfx=%u@0x%x cx=%u@0x%x mx=%u@0x%x\n",
	    rpmhOk ? 0 : -1,
	    arcGfx.count, arcGfx.address,
	    arcCx.count,  arcCx.address,
	    arcMx.count,  arcMx.address);
	if (arcGfx.valid && arcGfx.count > 0u) {
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=gfx-ladder lo=%u hi=%u bcm-sh0=0x%x mc0=0x%x acv=0x%x cn0=0x%x\n",
		    arcGfx.levels[0], arcGfx.levels[arcGfx.count - 1u],
		    bcm[0].address, bcm[1].address, bcm[2].address, bcm[3].address);
	}

	/* 4. Strictly read-only vendor_a:/firmware/ validation for all 4 factory GPU binaries. */
	IOQcomAdrenoSqeInfo   sqeInfo;
	IOQcomAdrenoGmuFwInfo gmuInfo;
	IOQcomAdrenoZapInfo   zapInfo;
	memset(&sqeInfo, 0, sizeof(sqeInfo));
	memset(&gmuInfo, 0, sizeof(gmuInfo));
	memset(&zapInfo, 0, sizeof(zapInfo));
	bool sqeOk = false, gmuOk = false, zapOk = false;

	uint8_t *fwBuf = (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes);
	if (fwBuf) {
		uint32_t got = 0u;
		IOReturn rcSqe = hwReadVendorFirmware(kFwPathSqe, fwBuf, kIOQcomGpuMaxFwBytes, &got);
		if (rcSqe == kIOReturnSuccess) {
			sqeOk = ioQcomAdrenoParseSqeFw(fwBuf, got, &sqeInfo);
		}
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=fw-sqe result=%d bytes=%u ver=0x%08x crc=0x%08x\n",
		    sqeOk ? 0 : (int)(rcSqe == kIOReturnSuccess ? kIOReturnInvalid : rcSqe),
		    sqeInfo.sizeBytes, sqeInfo.fwVersion, sqeInfo.crc32);

		got = 0u;
		IOReturn rcGmu = hwReadVendorFirmware(kFwPathGmu, fwBuf, kIOQcomGpuMaxFwBytes, &got);
		if (rcGmu == kIOReturnSuccess) {
			gmuOk = ioQcomAdrenoParseGmuFw(fwBuf, got, &gmuInfo);
		}
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=fw-gmu result=%d bytes=%u blks=%u itcm=%u ic=%u dtcm=%u dc=%u\n",
		    gmuOk ? 0 : (int)(rcGmu == kIOReturnSuccess ? kIOReturnInvalid : rcGmu),
		    gmuInfo.sizeBytes, gmuInfo.blockCount,
		    gmuInfo.itcmBytes, gmuInfo.icacheBytes, gmuInfo.dtcmBytes, gmuInfo.dcacheBytes);

		uint32_t mdtGot = 0u, b02Got = 0u;
		IOReturn rcMdt = hwReadVendorFirmware(kFwPathZapMdt, fwBuf, kIOQcomGpuMaxFwBytes / 2u, &mdtGot);
		uint8_t *b02Buf = fwBuf + (kIOQcomGpuMaxFwBytes / 2u);
		IOReturn rcB02 = hwReadVendorFirmware(kFwPathZapB02, b02Buf, kIOQcomGpuMaxFwBytes / 2u, &b02Got);
		if (rcMdt == kIOReturnSuccess && rcB02 == kIOReturnSuccess) {
			zapOk = ioQcomAdrenoParseZapMdt(fwBuf, mdtGot, b02Buf, b02Got, zapSize, &zapInfo);
		}
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=fw-zap result=%d mdt=%u b02=%u memsz=0x%x fits=0x%llx\n",
		    zapOk ? 0 : -1,
		    zapInfo.mdtBytes, zapInfo.b02Bytes, zapInfo.loadMemsz, (unsigned long long)zapSize);

		IOFreeData(fwBuf, kIOQcomGpuMaxFwBytes);
	}

	bool allOk = (speedOk && depsOk && rpmhOk && sqeOk && gmuOk && zapOk);

	IOLockLock(fLock);
	fSpeedBinValid   = speedOk;
	fSpeedBinRaw     = rawSpeed;
	fSpeedBin        = bin;
	fMaxFreqMhz      = maxMhz;
	fGpuSmmuPresent  = smmuPresent;
	fGpuSmmuDeferred = smmuDeferred;
	fQmpReady        = qmpOk;
	fScmReady        = scmOk;
	fUfsReady        = ufsOk;
	fArcGfx          = arcGfx;
	fArcCx           = arcCx;
	fArcMx           = arcMx;
	memcpy(fBcm, bcm, sizeof(fBcm));
	fSqeOk           = sqeOk;
	fSqe             = sqeInfo;
	fGmuFwOk         = gmuOk;
	fGmuFw           = gmuInfo;
	fZapOk           = zapOk;
	fZap             = zapInfo;
	fReconDone       = true;
	fReconOk         = allOk;
	fReconScheduled  = false;
	uint32_t writes  = fWrites;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=g0-ready result=%d chip=0x%08x bin=%u fw=%u/%u/%u writes=%u\n",
	    allOk ? 0 : -1, fChipId, bin,
	    sqeOk ? 1u : 0u, gmuOk ? 1u : 0u, zapOk ? 1u : 0u, writes);
}

bool
IOQcomAdreno640::start(IOService *provider)
{
	uint32_t mode = 1u; /* Default G0 zero-write recon */
	(void)PE_parse_boot_argn("sweetgpu", &mode, sizeof(mode));
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=disabled sweetgpu=0 writes=0\n");
		return false;
	}
	if (mode > 3u) mode = 1u;

	if (!IOService::start(provider)) return false;
	fSuperStarted = true;
	fProvider     = provider;
	fMode         = mode;

	if (!parseAdtProperties(provider)) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G0 phase=adt-validate result=-1\n");
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}

	fLock = IOLockAlloc();
	if (!fLock) {
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}

	fReconCall = thread_call_allocate(&IOQcomAdreno640::reconWorkTrampoline, this);
	if (!fReconCall) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}

	fReady = true;
	if (!gAdrenoSlot.publish(this)) {
		fReady = false;
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}

	SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=ready result=0 mode=%u chip=0x%08x pdc=0x%llx/0x%llx zap=0x%llx/%u\n",
	    fMode, fChipId, (unsigned long long)fRegBase[kIOQcomGpuRegIdxPdcCfg],
	    (unsigned long long)fRegBase[kIOQcomGpuRegIdxPdcSeq],
	    (unsigned long long)fZapBase, fZapPasId);

	registerService();

#if !defined(SWEET_GPU_HOST_TEST)
	IOLockLock(fLock);
	if (!fStopping && !fReconScheduled) {
		fReconScheduled = true;
		retain();
		if (thread_call_enter(fReconCall)) {
			release(); /* Already pending */
		}
	}
	IOLockUnlock(fLock);
#endif
	return true;
}

IOReturn
IOQcomAdreno640::copySnapshot(IOQcomAdrenoSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	out->ready           = fReady;
	out->reconDone       = fReconDone;
	out->reconOk         = fReconOk;
	out->mode            = fMode;
	out->chipId          = fChipId;
	out->gmemSize        = fGmemSize;
	out->coreBase        = fRegBase[kIOQcomGpuRegIdxCore];
	out->gmuBase         = fRegBase[kIOQcomGpuRegIdxGmu];
	out->pdcCfgBase      = fRegBase[kIOQcomGpuRegIdxPdcCfg];
	out->pdcSeqBase      = fRegBase[kIOQcomGpuRegIdxPdcSeq];
	out->zapBase         = fZapBase;
	out->zapSize         = fZapSize;
	out->zapPasId        = fZapPasId;
	memcpy(out->intids, fIntids, sizeof(out->intids));
	out->speedBinValid   = fSpeedBinValid;
	out->speedBinRaw     = fSpeedBinRaw;
	out->speedBin        = fSpeedBin;
	out->maxFreqMhz      = fMaxFreqMhz;
	out->gpuSmmuPresent  = fGpuSmmuPresent;
	out->gpuSmmuDeferred = fGpuSmmuDeferred;
	out->qmpReady        = fQmpReady;
	out->scmReady        = fScmReady;
	out->ufsReady        = fUfsReady;
	out->arcGfx          = fArcGfx;
	out->arcCx           = fArcCx;
	out->arcMx           = fArcMx;
	memcpy(out->bcm, fBcm, sizeof(out->bcm));
	out->sqeOk           = fSqeOk;
	out->sqe             = fSqe;
	out->gmuFwOk         = fGmuFwOk;
	out->gmuFw           = fGmuFw;
	out->zapOk           = fZapOk;
	out->zap             = fZap;
	out->writes          = fWrites;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

bool
IOQcomAdreno640::willTerminate(IOService *provider, IOOptionBits options)
{
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		IOLockUnlock(fLock);
	}
	return IOService::willTerminate(provider, options);
}

void
IOQcomAdreno640::stop(IOService *provider)
{
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady    = false;
		IOLockUnlock(fLock);
	}
	gAdrenoSlot.unpublish(this);
	if (fReconCall) {
		if (thread_call_cancel(fReconCall)) {
			release();
		}
	}
	releaseResources();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
	fProvider = NULL;
}

void
IOQcomAdreno640::releaseResources(void)
{
	if (fReconCall) {
		thread_call_free(fReconCall);
		fReconCall = NULL;
	}
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
}

void
IOQcomAdreno640::free(void)
{
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
