/*
 * Qualcomm SM8150 V2 Adreno 640 Native GPU Driver (IOQcomAdreno640) — G0 Recon + G1 GMU/GX Bring-Up.
 */
#include "IOQcomAdreno640.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomAdrenoGmu.h"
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
#include "IOQcomGpuCC.h"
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
	fCoreMap           = NULL;
	fGmuMap            = NULL;
	fPdcCfgMap         = NULL;
	fPdcSeqMap         = NULL;
	fCoreVirt          = 0;
	fGmuVirt           = 0;
	fPdcCfgVirt        = 0;
	fPdcSeqVirt        = 0;
	fG1Mapped          = false;
	fPdcLoaded         = false;
	fHfiSeqNum         = 0u;
#if !defined(SWEET_GPU_HOST_TEST)
	fGpuCc             = NULL;
	fGpuSmmu           = NULL;
	fGmuSmmuActive     = false;
	fGmuCb             = 0u;
	fGmuCbToken        = 0ULL;
	fGmuSmr            = 0u;
	fGmuSmrToken       = 0ULL;
	memset(fGmuDma, 0, sizeof(fGmuDma));
#endif
	fMode              = 1u;
	fReady             = false;
	fStopping          = false;
	fSuperStarted      = false;
	fUfsCbRegistered   = false;
	fReconScheduled    = false;
	fReconDone         = false;
	fReconOk           = false;
	fG1Done            = false;
	fG1Ok              = false;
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
	memset(fCnocBcm, 0, sizeof(fCnocBcm));
	fSqeOk             = false;
	memset(&fSqe, 0, sizeof(fSqe));
	fGmuFwOk           = false;
	memset(&fGmuFw, 0, sizeof(fGmuFw));
	fZapOk             = false;
	memset(&fZap, 0, sizeof(fZap));
	fGmuInitResult     = 0u;
	fHfiVersion        = 0u;
	fGmuFwVersion      = 0u;
	fGxPwrClkStatus    = 0u;
	fRpmhPowerState    = 0u;
	fRbbmStatus        = 0u;
	fRbbmStatus3       = 0u;
	fRbbmInt0          = 0u;
	fSleepGxPwrClk     = 0u;
	fSmmuGfsr          = 0u;
	fSmmuCbFsr         = 0u;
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

/* ---- Platform Hardware Hooks ---- */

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
	const uint64_t kWaitNs = 10000000000ULL;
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

bool
IOQcomAdreno640::hwQueryCnocBcms(IOQcomAdrenoBcmInfo cnocOut[kIOQcomGpuCnocBcmCount])
{
	if (cnocOut) memset(cnocOut, 0, sizeof(IOQcomAdrenoBcmInfo) * kIOQcomGpuCnocBcmCount);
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
	static const char *const kCnocNames[kIOQcomGpuCnocBcmCount] = { "SH2", "SN15", "SN3" };
	bool ok = true;
	for (uint32_t i = 0u; i < kIOQcomGpuCnocBcmCount; ++i) {
		SweetBcmMetadata meta;
		memset(&meta, 0, sizeof(meta));
		if (rpmh->copyBcmMetadataByName(kCnocNames[i], &meta) == kIOReturnSuccess && meta.address != 0u) {
			cnocOut[i].valid      = true;
			cnocOut[i].address    = meta.address;
			cnocOut[i].unit       = meta.unit;
			cnocOut[i].width      = meta.width;
			cnocOut[i].vcd        = meta.vcd;
			cnocOut[i].enableMask = meta.enableMask;
		} else {
			ok = false;
		}
	}
	rpmh->release();
	return ok;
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

IOReturn
IOQcomAdreno640::hwPowerCx(bool enable)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGpuCc) {
		fGpuCc = IOQcomGpuCC::waitForController(10000000000ULL);
		if (!fGpuCc) return kIOReturnNotReady;
	}
	return enable ? fGpuCc->powerOnCx() : fGpuCc->powerOffCx();
#else
	(void)enable;
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomAdreno640::hwSetupGmuSmmu(void **persistVa, void **icacheVa,
    void **dcacheVa, void **hfiVa, void **logVa)
{
	if (persistVa) *persistVa = NULL;
	if (icacheVa)  *icacheVa  = NULL;
	if (dcacheVa)  *dcacheVa  = NULL;
	if (hfiVa)     *hfiVa     = NULL;
	if (logVa)     *logVa     = NULL;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGpuSmmu) {
		fGpuSmmu = IOQcomSMMU::waitForGpuController(10000000000ULL);
		if (!fGpuSmmu) {
			SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=smmu-step step=wait result=%d\n", kIOReturnNotReady);
			return kIOReturnNotReady;
		}
	}
	IOReturn rc = fGpuSmmu->activateDeferredHardware();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=smmu-step step=activate result=%d\n", rc);
		return rc;
	}

	fGmuCb = kIOQcomGpuCbGmuKernel;
	rc = fGpuSmmu->allocateSpecificContextBank(fGmuCb, "gmu_kernel", &fGmuCbToken);
	if (rc != kIOReturnSuccess) {
		/* Fallback to any free CB if CB1 was pre-reserved by firmware. */
		rc = fGpuSmmu->allocateContextBank("gmu_kernel", &fGmuCb, &fGmuCbToken);
	}
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=smmu-step step=alloc-cb result=%d\n", rc);
		(void)fGpuSmmu->deactivateDeferredHardware();
		return rc;
	}

	rc = fGmuDomain.init(kIOQcomIommuDomainStage1, (uint16_t)(fGmuCb + 1u),
	    IOQcomSMMU::kernelPageOps());
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=smmu-step step=dom-init result=%d\n", rc);
		(void)fGpuSmmu->releaseContextBank(fGmuCb, fGmuCbToken);
		fGmuCbToken = 0ULL;
		(void)fGpuSmmu->deactivateDeferredHardware();
		return rc;
	}

	/* Exact kgsl_gmu.c gmu_kernel VA map & PRIV vs non-PRIV attributes:
	 *   [0] persist: 0x60000000,   4 KiB, R|W|PRIV
	 *   [1] dcache:  0x00044000, 240 KiB, R|W|PRIV
	 *   [2] icache:  0x00004000, 240 KiB, R|W|PRIV
	 *   [3] hfi:     0x60100000,  20 KiB, R|W (NO PRIV!)
	 *   [4] log:     0x60200000,   4 KiB, R|W|PRIV */
	static const uint64_t kIova[kIOQcomGmuDmaBufCount] = {
		kGmuVaPersistMem,
		kIOQcomGmuDcacheStart,
		kIOQcomGmuIcacheStart,
		kGmuVaHfiMem,
		kGmuVaLogMem,
	};
	static const size_t kSize[kIOQcomGmuDmaBufCount] = {
		kGmuSizePersistMem,
		kIOQcomGmuDcacheSize,
		kIOQcomGmuIcacheSize,
		kGmuSizeHfiMem,
		kGmuSizeLogMem,
	};
	static const uint32_t kFlags[kIOQcomGmuDmaBufCount] = {
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtPriv,
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtPriv,
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtPriv | kIOQcomIommuProtExec,
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite,
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtPriv,
	};

	for (uint32_t i = 0u; i < kIOQcomGmuDmaBufCount; ++i) {
		rc = IOQcomSMMU::allocDmaBuffer(kSize[i], &fGmuDma[i]);
		if (rc == kIOReturnSuccess) {
			rc = fGpuSmmu->mapDmaBuffer(&fGmuDomain, fGmuCb, 0ULL, kIova[i], kFlags[i], &fGmuDma[i]);
		}
		if (rc != kIOReturnSuccess) {
			fGmuSmmuActive = true;
			hwTeardownGmuSmmu(NULL, NULL);
			return rc;
		}
	}

	IOQcomIommuContextRegs regs;
	memset(&regs, 0, sizeof(regs));
	rc = fGmuDomain.buildContextRegs(&regs);
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->programContextBank(fGmuCb, fGmuCbToken, regs);
	}
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->allocateSmr(fSidGmu, fMaskGmu, fGmuCb, fGmuCbToken,
		    "gmu_kernel", &fGmuSmr, &fGmuSmrToken);
	}
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->programSmr(fGmuSmr, fGmuSmrToken);
	}
	fGmuSmmuActive = true;
	if (rc != kIOReturnSuccess) {
		hwTeardownGmuSmmu(NULL, NULL);
		return rc;
	}

	if (persistVa) *persistVa = fGmuDma[0].va;
	if (dcacheVa)  *dcacheVa  = fGmuDma[1].va;
	if (icacheVa)  *icacheVa  = fGmuDma[2].va;
	if (hfiVa)     *hfiVa     = fGmuDma[3].va;
	if (logVa)     *logVa     = fGmuDma[4].va;
	return kIOReturnSuccess;
#else
	return kIOReturnUnsupported;
#endif
}

void
IOQcomAdreno640::hwTeardownGmuSmmu(uint32_t *gfsrOut, uint32_t *cbFsrOut)
{
	if (gfsrOut)  *gfsrOut  = 0u;
	if (cbFsrOut) *cbFsrOut = 0u;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGpuSmmu || !fGmuSmmuActive) return;

	if (gfsrOut) {
		IOQcomSmmuFaultStatus gf;
		memset(&gf, 0, sizeof(gf));
		if (fGpuSmmu->queryGlobalFault(&gf) == kIOReturnSuccess) *gfsrOut = gf.gfsr;
	}
	if (cbFsrOut && fGmuCbToken != 0ULL) {
		IOQcomSmmuCbFaultStatus cf;
		memset(&cf, 0, sizeof(cf));
		if (fGpuSmmu->queryContextFault(fGmuCb, &cf) == kIOReturnSuccess) {
			*cbFsrOut = cf.fsr;
			if ((cf.fsr & 0xC00001FEu) != 0u) {
				SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=smmu-fault cb=%u fsr=0x%x far=0x%llx synr=0x%x\n",
				    fGmuCb, cf.fsr, (unsigned long long)cf.far, cf.fsynr0);
			}
		}
	}

	if (fGmuSmrToken != 0ULL) {
		(void)fGpuSmmu->unprogramSmr(fGmuSmr, fGmuSmrToken);
		(void)fGpuSmmu->releaseSmr(fGmuSmr, fGmuSmrToken);
		fGmuSmrToken = 0ULL;
	}
	if (fGmuCbToken != 0ULL) {
		(void)fGpuSmmu->unprogramContextBank(fGmuCb, fGmuCbToken);
	}
	for (uint32_t i = 0u; i < kIOQcomGmuDmaBufCount; ++i) {
		if (fGmuDma[i].mapped) {
			(void)fGpuSmmu->unmapDmaBuffer(&fGmuDomain, fGmuCb, 0ULL, &fGmuDma[i]);
		}
		IOQcomSMMU::freeDmaBuffer(&fGmuDma[i]);
	}
	fGmuDomain.destroy();
	if (fGmuCbToken != 0ULL) {
		(void)fGpuSmmu->releaseContextBank(fGmuCb, fGmuCbToken);
		fGmuCbToken = 0ULL;
	}
	(void)fGpuSmmu->deactivateDeferredHardware();
	fGmuSmmuActive = false;
#endif
}

IOReturn
IOQcomAdreno640::hwMapG1Mmio(void)
{
	if (fG1Mapped) return kIOReturnSuccess;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fProvider) return kIOReturnNotReady;
	const uint32_t idxCore   = kIOQcomGpuRegIdxCore;
	const uint32_t idxGmu    = kIOQcomGpuRegIdxGmu;
	const uint32_t idxPdcCfg = kIOQcomGpuRegIdxPdcCfg;
	const uint32_t idxPdcSeq = kIOQcomGpuRegIdxPdcSeq;
	fCoreMap   = fProvider->mapDeviceMemoryWithIndex(idxCore);
	fGmuMap    = fProvider->mapDeviceMemoryWithIndex(idxGmu);
	fPdcCfgMap = fProvider->mapDeviceMemoryWithIndex(idxPdcCfg);
	fPdcSeqMap = fProvider->mapDeviceMemoryWithIndex(idxPdcSeq);
	if (!fCoreMap || !fGmuMap || !fPdcCfgMap || !fPdcSeqMap ||
	    !fCoreMap->getVirtualAddress() || !fGmuMap->getVirtualAddress() ||
	    !fPdcCfgMap->getVirtualAddress() || !fPdcSeqMap->getVirtualAddress()) {
		hwUnmapG1Mmio();
		return kIOReturnNoMemory;
	}
	fCoreVirt   = fCoreMap->getVirtualAddress();
	fGmuVirt    = fGmuMap->getVirtualAddress();
	fPdcCfgVirt = fPdcCfgMap->getVirtualAddress();
	fPdcSeqVirt = fPdcSeqMap->getVirtualAddress();
	fG1Mapped   = true;
	return kIOReturnSuccess;
#else
	fG1Mapped = true;
	return kIOReturnSuccess;
#endif
}

void
IOQcomAdreno640::hwUnmapG1Mmio(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (fCoreMap)   { fCoreMap->release();   fCoreMap = NULL; }
	if (fGmuMap)    { fGmuMap->release();    fGmuMap = NULL; }
	if (fPdcCfgMap) { fPdcCfgMap->release(); fPdcCfgMap = NULL; }
	if (fPdcSeqMap) { fPdcSeqMap->release(); fPdcSeqMap = NULL; }
#endif
	fCoreVirt = 0; fGmuVirt = 0; fPdcCfgVirt = 0; fPdcSeqVirt = 0;
	fG1Mapped = false;
}

uint32_t
IOQcomAdreno640::hwReadCore32(uint32_t dwordOff) const
{
#if !defined(SWEET_GPU_HOST_TEST)
	uint32_t byteOff = dwordOff << 2;
	if (!fCoreVirt || byteOff + 4u > kIOQcomGpuCoreSize) return 0u;
	uint32_t v = *(volatile uint32_t *)(fCoreVirt + byteOff);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
#else
	(void)dwordOff;
	return 0u;
#endif
}

void
IOQcomAdreno640::hwWriteCore32(uint32_t dwordOff, uint32_t val)
{
#if !defined(SWEET_GPU_HOST_TEST)
	uint32_t byteOff = dwordOff << 2;
	if (!fCoreVirt || byteOff + 4u > kIOQcomGpuCoreSize) return;
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(fCoreVirt + byteOff) = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)dwordOff; (void)val;
#endif
	fWrites++;
}

uint32_t
IOQcomAdreno640::hwReadGmu32(uint32_t gmuDwordOff) const
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGmuVirt || gmuDwordOff < kIOQcomGmu2GpuDwordOff) return 0u;
	uint32_t byteOff = ioQcomGmuDwordToByteOff(gmuDwordOff);
	if (byteOff + 4u > kIOQcomGpuGmuSize) return 0u;
	uint32_t v = *(volatile uint32_t *)(fGmuVirt + byteOff);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
#else
	(void)gmuDwordOff;
	return 0u;
#endif
}

void
IOQcomAdreno640::hwWriteGmu32(uint32_t gmuDwordOff, uint32_t val)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGmuVirt || gmuDwordOff < kIOQcomGmu2GpuDwordOff) return;
	uint32_t byteOff = ioQcomGmuDwordToByteOff(gmuDwordOff);
	if (byteOff + 4u > kIOQcomGpuGmuSize) return;
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(fGmuVirt + byteOff) = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)gmuDwordOff; (void)val;
#endif
	fWrites++;
}

uint32_t
IOQcomAdreno640::hwReadPdcCfg32(uint32_t dwordOff) const
{
#if !defined(SWEET_GPU_HOST_TEST)
	uint32_t byteOff = dwordOff << 2;
	if (!fPdcCfgVirt || byteOff + 4u > kIOQcomGpuPdcCfgSize) return 0u;
	uint32_t v = *(volatile uint32_t *)(fPdcCfgVirt + byteOff);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
#else
	(void)dwordOff;
	return 0u;
#endif
}

void
IOQcomAdreno640::hwWritePdcCfg32(uint32_t dwordOff, uint32_t val)
{
#if !defined(SWEET_GPU_HOST_TEST)
	uint32_t byteOff = dwordOff << 2;
	if (!fPdcCfgVirt || byteOff + 4u > kIOQcomGpuPdcCfgSize) return;
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(fPdcCfgVirt + byteOff) = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)dwordOff; (void)val;
#endif
	fWrites++;
}

void
IOQcomAdreno640::hwWritePdcSeq32(uint32_t dwordOff, uint32_t val)
{
#if !defined(SWEET_GPU_HOST_TEST)
	uint32_t byteOff = dwordOff << 2;
	if (!fPdcSeqVirt || byteOff + 4u > kIOQcomGpuPdcSeqSize) return;
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(fPdcSeqVirt + byteOff) = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)dwordOff; (void)val;
#endif
	fWrites++;
}

void
IOQcomAdreno640::hwDelayUs(uint32_t us)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (us > 0u) delay(us);
#else
	(void)us;
#endif
}

void
IOQcomAdreno640::hwDmaBarrier(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* ---- G1 RSCC / V2 PDC / GMU / HFI Helpers ---- */

void
IOQcomAdreno640::loadRsccAndPdcUcode(void)
{
	/* Exact _load_gmu_rpmh_ucode() from adreno_a6xx_gmu.c:195-286 for SM8150 V2 A640. */
	hwWriteGmu32(kA6xxRsccRscStatus0Drv0, (1u << 24)); /* Disable SDE clock gating */

	hwWriteGmu32(kA6xxRsccPdcSlaveIdDrv0, 1u);
	hwWriteGmu32(kA6xxRsccHiddenTcsCmd0Data,      0u);
	hwWriteGmu32(kA6xxRsccHiddenTcsCmd0Addr,      0u);
	hwWriteGmu32(kA6xxRsccHiddenTcsCmd0Data + 2u, 0u);
	hwWriteGmu32(kA6xxRsccHiddenTcsCmd0Addr + 2u, 0u);
	hwWriteGmu32(kA6xxRsccHiddenTcsCmd0Data + 4u, 0x80000000u);
	hwWriteGmu32(kA6xxRsccHiddenTcsCmd0Addr + 4u, 0u);
	hwWriteGmu32(kA6xxRsccOverrideStartAddr,      0u);
	hwWriteGmu32(kA6xxRsccPdcSeqStartAddr,        0x4520u);
	hwWriteGmu32(kA6xxRsccPdcMatchValueLo,        0x4510u);
	hwWriteGmu32(kA6xxRsccPdcMatchValueHi,        0x4514u);

	/* RSCC sequencer uCode (sleep & wakeup) */
	hwWriteGmu32(kA6xxRsccSeqMem0Drv0 + 0u, 0xA7A506A0u);
	hwWriteGmu32(kA6xxRsccSeqMem0Drv0 + 1u, 0xA1E6A6E7u);
	hwWriteGmu32(kA6xxRsccSeqMem0Drv0 + 2u, 0xA2E081E1u);
	hwWriteGmu32(kA6xxRsccSeqMem0Drv0 + 3u, 0xE9A982E2u);
	hwWriteGmu32(kA6xxRsccSeqMem0Drv0 + 4u, 0x0020E8A8u);

	/* SM8150 V2 PDC SEQ (0x0b490000) uCode */
	hwWritePdcSeq32(kPdcSeqMem0 + 0u, 0xFEBEA1E1u);
	hwWritePdcSeq32(kPdcSeqMem0 + 1u, 0xA5A4A3A2u);
	hwWritePdcSeq32(kPdcSeqMem0 + 2u, 0x8382A6E0u);
	hwWritePdcSeq32(kPdcSeqMem0 + 3u, 0xBCE3E284u);
	hwWritePdcSeq32(kPdcSeqMem0 + 4u, 0x002081FCu);

	/* SM8150 V2 PDC CFG (0x0b290000) TCS1 (sleep) & TCS3 (wake): A640 uses 0x30090 (xo.lvl)! */
	hwWritePdcCfg32(kPdcGpuTcs1CmdEnableBank,      7u);
	hwWritePdcCfg32(kPdcGpuTcs1CmdWaitForCmplBank, 0u);
	hwWritePdcCfg32(kPdcGpuTcs1Control,            0u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Msgid,                      0x10108u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Addr,                       0x30010u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Data,                       1u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Msgid + kPdcCmdOffset,      0x10108u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Addr  + kPdcCmdOffset,      0x30000u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Data  + kPdcCmdOffset,      0u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Msgid + kPdcCmdOffset * 2u, 0x10108u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Addr  + kPdcCmdOffset * 2u, 0x30090u);
	hwWritePdcCfg32(kPdcGpuTcs1Cmd0Data  + kPdcCmdOffset * 2u, 0u);

	hwWritePdcCfg32(kPdcGpuTcs3CmdEnableBank,      7u);
	hwWritePdcCfg32(kPdcGpuTcs3CmdWaitForCmplBank, 0u);
	hwWritePdcCfg32(kPdcGpuTcs3Control,            0u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Msgid,                      0x10108u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Addr,                       0x30010u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Data,                       2u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Msgid + kPdcCmdOffset,      0x10108u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Addr  + kPdcCmdOffset,      0x30000u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Data  + kPdcCmdOffset,      3u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Msgid + kPdcCmdOffset * 2u, 0x10108u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Addr  + kPdcCmdOffset * 2u, 0x30090u);
	hwWritePdcCfg32(kPdcGpuTcs3Cmd0Data  + kPdcCmdOffset * 2u, 3u);

	hwWritePdcCfg32(kPdcGpuSeqStartAddr, 0u);
	hwWritePdcCfg32(kPdcGpuEnablePdc,    kPdcEnableRegValue);
	hwDmaBarrier();
	fPdcLoaded = true;
}

bool
IOQcomAdreno640::loadGmuFirmwareBlocks(const uint8_t *fwBuf, uint32_t fwLen,
    uint8_t *icacheVa, uint8_t *dcacheVa)
{
	if (!fwBuf || fwLen < 16u || !icacheVa || !dcacheVa) return false;
	uint32_t off = 0u;
	while (off < fwLen) {
		if (fwLen - off < 16u) return false;
		uint32_t addr  = gpuLe32(fwBuf + off + 0u);
		uint32_t bsize = gpuLe32(fwBuf + off + 4u);
		off += 16u;
		if (bsize == 0u) continue;
		if ((bsize & 3u) != 0u || bsize > (fwLen - off)) return false;

		const uint8_t *payload = fwBuf + off;
		uint64_t endAddr = (uint64_t)addr + (uint64_t)bsize;
		if (addr >= kIOQcomGmuItcmStart &&
		    endAddr <= (uint64_t)kIOQcomGmuItcmStart + kIOQcomGmuItcmSize) {
			uint32_t tcmBase = kA6xxGmuCm3ItcmStart + ((addr - kIOQcomGmuItcmStart) >> 2);
			for (uint32_t w = 0u; w < (bsize >> 2); ++w) {
				hwWriteGmu32(tcmBase + w, gpuLe32(payload + (w << 2)));
			}
		} else if (addr >= kIOQcomGmuDtcmStart &&
		           endAddr <= (uint64_t)kIOQcomGmuDtcmStart + kIOQcomGmuDtcmSize) {
			uint32_t tcmBase = kA6xxGmuCm3DtcmStart + ((addr - kIOQcomGmuDtcmStart) >> 2);
			for (uint32_t w = 0u; w < (bsize >> 2); ++w) {
				hwWriteGmu32(tcmBase + w, gpuLe32(payload + (w << 2)));
			}
		} else if (addr >= kIOQcomGmuIcacheStart &&
		           endAddr <= (uint64_t)kIOQcomGmuIcacheStart + kIOQcomGmuIcacheSize) {
			memcpy(icacheVa + (addr - kIOQcomGmuIcacheStart), payload, bsize);
		} else if (addr >= kIOQcomGmuDcacheStart &&
		           endAddr <= (uint64_t)kIOQcomGmuDcacheStart + kIOQcomGmuDcacheSize) {
			memcpy(dcacheVa + (addr - kIOQcomGmuDcacheStart), payload, bsize);
		} else {
			return false;
		}
		off += bsize;
	}
	hwDmaBarrier();
#if !defined(SWEET_GPU_HOST_TEST)
	const IOQcomIommuPageOps *ops = IOQcomSMMU::kernelPageOps();
	if (ops && ops->cleanRange) {
		ops->cleanRange(ops->ctx, icacheVa, kIOQcomGmuIcacheSize);
		ops->cleanRange(ops->ctx, dcacheVa, kIOQcomGmuDcacheSize);
	}
#endif
	return (off == fwLen);
}

bool
IOQcomAdreno640::pollGmuRegMask(uint32_t gmuDwordOff, uint32_t mask, uint32_t expected,
    uint32_t timeoutUs, uint32_t *lastValOut)
{
	uint32_t stepUs = (timeoutUs >= 1000u) ? 50u : 1u;
	uint32_t tries  = (timeoutUs + stepUs - 1u) / stepUs;
	if (tries == 0u) tries = 1u;
	uint32_t val = 0u;
	for (uint32_t i = 0u; i <= tries; ++i) {
		val = hwReadGmu32(gmuDwordOff);
		if ((val & mask) == expected) {
			if (lastValOut) *lastValOut = val;
			return true;
		}
		if (i < tries) hwDelayUs(stepUs);
	}
	if (lastValOut) *lastValOut = val;
	return false;
}

IOReturn
IOQcomAdreno640::sendHfiSync(void *hfiVa, uint32_t *cmdWords, uint32_t dwords,
    uint32_t ackOut[16], uint32_t *ackDwordsOut)
{
	if (ackDwordsOut) *ackDwordsOut = 0u;
	if (!hfiVa || !cmdWords || dwords == 0u || !ackOut) return kIOReturnBadArgument;

	fHfiSeqNum = (fHfiSeqNum + 1u) & 0xFFFu;
	if (fHfiSeqNum == 0u) fHfiSeqNum = 1u;
	cmdWords[0] = (cmdWords[0] & 0x000FFFFFu) | (fHfiSeqNum << 20);
	uint32_t sentHdr = cmdWords[0];

	if (!ioQcomGmuHfiRingWrite(hfiVa, kHfiCmdIdx, cmdWords, dwords)) {
		return kIOReturnNoSpace;
	}
	hwDmaBarrier();
	hwWriteGmu32(kA6xxGmuHost2GmuIntrSet, 0x1u);

	uint32_t intrInfo = 0u;
	if (!pollGmuRegMask(kA6xxGmuGmu2HostIntrInfo, kGmuHfiIrqMsgqMask,
	    kGmuHfiIrqMsgqMask, 100000u, &intrInfo)) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-timeout id=%u seq=%u intr=0x%x\n",
		    sentHdr & 0xFFu, (sentHdr >> 20) & 0xFFFu, intrInfo);
		return kIOReturnTimeout;
	}
	hwWriteGmu32(kA6xxGmuGmu2HostIntrClr, kGmuHfiIrqMsgqMask);
	hwDmaBarrier();

	/* Drain MSGQ until matching ACK is observed (max 8 iterations). */
	for (uint32_t iter = 0u; iter < 8u; ++iter) {
		memset(ackOut, 0, sizeof(uint32_t) * 16u);
		int32_t r = ioQcomGmuHfiRingRead(hfiVa, kHfiMsgIdx, ackOut, 16u);
		if (r <= 0) break;
		uint32_t ackType = (ackOut[0] >> 16) & 0xFu;
		uint32_t ackSeq  = (r >= 2) ? ((ackOut[1] >> 20) & 0xFFFu) : 0u;
		if (ackType == kHfiMsgTypeAck && ackSeq == fHfiSeqNum) {
			if (ackDwordsOut) *ackDwordsOut = (uint32_t)r;
			uint32_t err = (r >= 3) ? ackOut[2] : 0u;
			if (err != 0u) {
				SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-err id=%u seq=%u err=0x%x\n",
				    sentHdr & 0xFFu, fHfiSeqNum, err);
				return kIOReturnIOError;
			}
			return kIOReturnSuccess;
		}
	}
	return kIOReturnIOError;
}

IOReturn
IOQcomAdreno640::setOobGpu(bool enable, uint32_t hfiVer)
{
	/* Match adreno_a6xx_gmu.c:603-612 & 656-666 verbatim for A640:
	 *   branch == 0 -> legacy intermediate OOB bits: set/ack=BIT(16), clr=BIT(24)
	 *   branch != 0 -> modern A640 OOB bits: set=BIT(30), ack=BIT(31), clr=BIT(31). */
	const bool legacyOob = ((hfiVer & 0x1Fu) == 0u);
	if (enable) {
		const uint32_t setBit = legacyOob ? (1u << 16) : kGmuOobGpuSetBit;
		const uint32_t ackBit = legacyOob ? (1u << 16) : kGmuOobGpuAckBit;
		hwWriteGmu32(kA6xxGmuHost2GmuIntrSet, setBit);
		uint32_t info = 0u;
		if (!pollGmuRegMask(kA6xxGmuGmu2HostIntrInfo, ackBit,
		    ackBit, 100000u, &info)) {
			SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=oob-gpu-on result=%d ver=0x%x intr=0x%x\n",
			    kIOReturnTimeout, hfiVer, info);
			return kIOReturnTimeout;
		}
		hwWriteGmu32(kA6xxGmuGmu2HostIntrClr, ackBit);
	} else {
		const uint32_t clrBit = legacyOob ? (1u << 24) : kGmuOobGpuClrBit;
		hwWriteGmu32(kA6xxGmuHost2GmuIntrSet, clrBit);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdreno640::rsccPowerOffGpu(void)
{
	hwWriteGmu32(kA6xxGmuCm3Sysreset, 1u);
	hwDmaBarrier();
	hwWriteGmu32(kA6xxGmuRsccControlReq, 1u);
	hwDmaBarrier();
	uint32_t rscSt = 0u;
	bool ok = pollGmuRegMask(kA6xxRsccRscStatus0Drv0, (1u << 16), (1u << 16), 100000u, &rscSt);
	hwWriteGmu32(kA6xxGmuRsccControlReq, 0u);
	if (!ok) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=rscc-off result=%d st=0x%x\n",
		    kIOReturnTimeout, rscSt);
		return kIOReturnTimeout;
	}
	return kIOReturnSuccess;
}

/* ---- G0 Recon & G1 Bring-Up Self-Test ---- */

void
IOQcomAdreno640::ufsReadyTrampoline(void *ctx)
{
	IOQcomAdreno640 *self = (IOQcomAdreno640 *)ctx;
	if (!self || !self->fLock || !self->fReconCall) return;
	IOLockLock(self->fLock);
	if (!self->fStopping && !self->fReconScheduled && !self->fReconDone) {
		self->fReconScheduled = true;
		self->retain();
		if (thread_call_enter(self->fReconCall)) {
			self->release(); /* Already pending */
		}
	}
	IOLockUnlock(self->fLock);
}

void
IOQcomAdreno640::reconWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomAdreno640 *self = (IOQcomAdreno640 *)p0;
	if (!self) return;
	self->runG0ReconWork();
	if (self->fMode >= 1u && self->fReconOk && !self->fStopping) {
		(void)self->runG1BringupSelfTest();
	}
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

	/* 3. Read-only SweetRPMh cmd-db ARC (gfx/cx/mx) & BCM (SH0/MC0/ACV/CN0 + SH2/SN15/SN3) query. */
	IOQcomAdrenoArcInfo arcGfx, arcCx, arcMx;
	IOQcomAdrenoBcmInfo bcm[kIOQcomGpuBcmCount];
	IOQcomAdrenoBcmInfo cnocBcm[kIOQcomGpuCnocBcmCount];
	bool rpmhOk = hwQueryRpmhTables(&arcGfx, &arcCx, &arcMx, bcm);
	bool cnocOk = hwQueryCnocBcms(cnocBcm);
	SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=rpmh-arc result=%d gfx=%u@0x%x cx=%u@0x%x mx=%u@0x%x cnoc=%u\n",
	    rpmhOk ? 0 : -1,
	    arcGfx.count, arcGfx.address,
	    arcCx.count,  arcCx.address,
	    arcMx.count,  arcMx.address,
	    cnocOk ? 1u : 0u);
	if (arcGfx.valid && arcGfx.count > 0u) {
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=gfx-ladder lo=%u hi=%u sh0=0x%x mc0=0x%x acv=0x%x sh2=0x%x\n",
		    arcGfx.levels[0], arcGfx.levels[arcGfx.count - 1u],
		    bcm[0].address, bcm[1].address, bcm[2].address, cnocBcm[0].address);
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
	memcpy(fCnocBcm, cnocBcm, sizeof(fCnocBcm));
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

IOReturn
IOQcomAdreno640::runG1BringupSelfTest(void)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (fStopping || !fReconOk) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	uint32_t chipId = fChipId;
	uint32_t speedBin = fSpeedBin;
	IOQcomAdrenoArcInfo arcGfx = fArcGfx;
	IOQcomAdrenoArcInfo arcCx  = fArcCx;
	IOQcomAdrenoArcInfo arcMx  = fArcMx;
	IOQcomAdrenoBcmInfo ddrBcms[3]  = { fBcm[0], fBcm[1], fBcm[2] };
	IOQcomAdrenoBcmInfo cnocBcms[3] = { fCnocBcm[0], fCnocBcm[1], fCnocBcm[2] };
	IOLockUnlock(fLock);

	/* Allocate heap scratch for a640_gmu.bin + HFI command tables (0 >=256B stack!). */
	uint8_t *gmuFwBuf = (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes);
	IOQcomHfiDcvsTableCmd *perfCmd = (IOQcomHfiDcvsTableCmd *)IOMallocData(sizeof(IOQcomHfiDcvsTableCmd));
	IOQcomHfiBwTableCmd   *bwCmd   = (IOQcomHfiBwTableCmd *)IOMallocData(sizeof(IOQcomHfiBwTableCmd));
	if (!gmuFwBuf || !perfCmd || !bwCmd) {
		if (gmuFwBuf) IOFreeData(gmuFwBuf, kIOQcomGpuMaxFwBytes);
		if (perfCmd)  IOFreeData(perfCmd, sizeof(IOQcomHfiDcvsTableCmd));
		if (bwCmd)    IOFreeData(bwCmd, sizeof(IOQcomHfiBwTableCmd));
		return kIOReturnNoMemory;
	}

	IOReturn rc = kIOReturnSuccess;
	bool cxOn = false, smmuOn = false, mmioOn = false, oobHeld = false, gmuRunning = false;
	void *persistVa = NULL, *icacheVa = NULL, *dcacheVa = NULL, *hfiVa = NULL, *logVa = NULL;
	uint32_t initRes = 0u, hfiVer = 0u, gmuFwVer = 0u;
	uint32_t gxPwr = 0u, rpmhSt = 0u, rbbmSt = 0u, rbbmSt3 = 0u, rbbmInt0 = 0u;
	uint32_t sleepGx = 0u, smmuGfsr = 0u, smmuCbFsr = 0u;
	uint32_t ack[16];

	/* 1. Read a640_gmu.bin + build HFI PERF_TBL & BW_VOTE_TBL before touching HW. */
	uint32_t gmuFwLen = 0u;
	rc = hwReadVendorFirmware(kFwPathGmu, gmuFwBuf, kIOQcomGpuMaxFwBytes, &gmuFwLen);
	if (rc == kIOReturnSuccess && !ioQcomGmuBuildPerfTable(arcGfx, arcCx, arcMx, speedBin, perfCmd)) {
		rc = kIOReturnBadArgument;
	}
	if (rc == kIOReturnSuccess && !ioQcomGmuBuildBwTable(ddrBcms, cnocBcms, bwCmd)) {
		rc = kIOReturnBadArgument;
	}
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=prep-tables result=%d\n", rc);
		goto cleanup;
	}

	/* 2. Power CX GDSC (via AOP QMP gpu_noc_wa) + GCC/GPUCC 200 MHz GMU clocks. */
	rc = hwPowerCx(true);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=cx-on result=%d\n", rc);
		goto cleanup;
	}
	cxOn = true;

	/* 3. Activate gpu-smmu + bind gmu_kernel CB1 + map 5 GMU DMA buffers. */
	rc = hwSetupGmuSmmu(&persistVa, &icacheVa, &dcacheVa, &hfiVa, &logVa);
	if (rc != kIOReturnSuccess || !icacheVa || !dcacheVa || !hfiVa) {
		if (rc == kIOReturnSuccess) rc = kIOReturnNoMemory;
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=smmu-setup result=%d\n", rc);
		goto cleanup;
	}
	smmuOn = true;
	ioQcomGmuInitHfiQueueTable(hfiVa, kGmuVaHfiMem);

	/* 4. Map GPU Core + GMU + SM8150 V2 PDC CFG/SEQ MMIO. */
	rc = hwMapG1Mmio();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=mmio-map result=%d\n", rc);
		goto cleanup;
	}
	mmioOn = true;

	/* 5. Clear & configure GMU host interrupts + TCM retention + RSCC/V2 PDC ucode. */
	hwWriteGmu32(kA6xxGmuGmu2HostIntrClr,    0xFFFFFFFFu);
	hwWriteGmu32(kA6xxGmuAoHostInterruptClr, 0xFFFFFFFFu);
	hwWriteGmu32(kA6xxGmuGmu2HostIntrMask,   ~kGmuHfiIrqMask);
	hwWriteGmu32(kA6xxGmuAoHostInterruptMask,~kGmuAoIntMask);
	hwWriteGmu32(kA6xxGmuGeneral7,           1u);

	if (!fPdcLoaded && hwReadPdcCfg32(kPdcGpuEnablePdc) != kPdcEnableRegValue) {
		loadRsccAndPdcUcode();
	} else {
		fPdcLoaded = true;
	}
	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=pdc-ucode result=0 pdc-en=0x%08x\n",
	    hwReadPdcCfg32(kPdcGpuEnablePdc));

	/* 6. Load a640_gmu.bin all 7 blocks (ITCM/DTCM MMIO + ICACHE/DCACHE SMMU DRAM). */
	if (!loadGmuFirmwareBlocks(gmuFwBuf, gmuFwLen, (uint8_t *)icacheVa, (uint8_t *)dcacheVa)) {
		rc = kIOReturnInvalid;
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=gmu-fw-load result=%d\n", rc);
		goto cleanup;
	}

	/* 7. Program GMU boot/HFI/power config and release Cortex-M3 reset -> 0xBABEFACE. */
	hwWriteGmu32(kA6xxGmuCm3FwInitResult,  0u);
	hwWriteGmu32(kA6xxGmuCm3BootConfig,    kGmuTcmBootMode);
	hwWriteGmu32(kA6xxGmuHfiQtblAddr,      kGmuVaHfiMem);
	hwWriteGmu32(kA6xxGmuHfiQtblInfo,      1u);
	hwWriteGmu32(kA6xxGmuAhbFenceRange0,   kGmuAhbFenceRangeMask);
	hwWriteGmu32(kA6xxGmuCm3Cfg,           kGmuCm3CfgResetVal);
	hwWriteGmu32(kA6xxGmuHfiSfrAddr,       ioQcomGmuBuildChipIdSfr(chipId));
	hwWriteGmu32(kA6xxGmuCxPwrColCpMsg,    kGmuVaLogMem);

	hwWriteGmu32(kA6xxGmuSysBusConfig,     1u);
	hwWriteGmu32(kA6xxGmuIcacheConfig,     1u);
	hwWriteGmu32(kA6xxGmuDcacheConfig,     1u);
	hwWriteGmu32(kA6xxGmuPwrColInterFrameCtrl, kGmuPwrColInterFrameDefault);
	hwWriteGmu32(kA6xxGmuRpmhCtrl, hwReadGmu32(kA6xxGmuRpmhCtrl) | kGmuRpmhEnableMask);

	hwWriteGmu32(kA6xxGmuCxWfiConfig,      0u);
	hwWriteGmu32(kA6xxGmuCm3Sysreset,      0u);
	hwDmaBarrier();
	gmuRunning = true;

	if (!pollGmuRegMask(kA6xxGmuCm3FwInitResult, 0xFFFFFFFFu, kGmuFwInitMagic, 100000u, &initRes)) {
		rc = kIOReturnTimeout;
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=cm3-boot result=%d init=0x%08x\n", rc, initRes);
		goto cleanup;
	}
	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=cm3-boot result=0 init=0x%08x\n", initRes);

	/* 8. Start HFI controller & read HFI version. */
	hwWriteGmu32(kA6xxGmuHfiCtrlInit, 1u);
	if (!pollGmuRegMask(kA6xxGmuHfiCtrlStatus, 1u, 1u, 100000u)) {
		rc = kIOReturnTimeout;
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-start result=%d\n", rc);
		goto cleanup;
	}
	hwDmaBarrier();
	hfiVer = hwReadGmu32(kA6xxGmuHfiVersionInfo);

	/* 9. HFI v2 handshake: FW_VER -> PERF_TBL -> BW_VOTE_TBL -> ECP=0 -> CORE_FW_START -> VOTE. */
	{
		IOQcomHfiFwVerCmd fwCmd;
		fwCmd.hdr          = ioQcomHfiMakeHdr(kH2fMsgFwVer, (uint32_t)sizeof(fwCmd), kHfiMsgTypeCmd, 0u);
		fwCmd.supportedVer = kGmuFwSupportedVerA640;
		rc = sendHfiSync(hfiVa, (uint32_t *)&fwCmd, (uint32_t)(sizeof(fwCmd) >> 2), ack);
		if (rc == kIOReturnSuccess) gmuFwVer = ack[3];
	}
	if (rc == kIOReturnSuccess) {
		rc = sendHfiSync(hfiVa, (uint32_t *)perfCmd, (uint32_t)(sizeof(*perfCmd) >> 2), ack);
	}
	if (rc == kIOReturnSuccess) {
		rc = sendHfiSync(hfiVa, (uint32_t *)bwCmd, (uint32_t)(sizeof(*bwCmd) >> 2), ack);
	}
	if (rc == kIOReturnSuccess) {
		IOQcomHfiFeatureCtrlCmd fcmd;
		fcmd.hdr     = ioQcomHfiMakeHdr(kH2fMsgFeatureCtrl, (uint32_t)sizeof(fcmd), kHfiMsgTypeCmd, 0u);
		fcmd.feature = kHfiFeatureEcp;
		fcmd.enable  = 0u;
		fcmd.data    = 0u;
		rc = sendHfiSync(hfiVa, (uint32_t *)&fcmd, (uint32_t)(sizeof(fcmd) >> 2), ack);
	}
	if (rc == kIOReturnSuccess) {
		IOQcomHfiCoreFwStartCmd ccmd;
		ccmd.hdr    = ioQcomHfiMakeHdr(kH2fMsgCoreFwStart, (uint32_t)sizeof(ccmd), kHfiMsgTypeCmd, 0u);
		ccmd.handle = 0u;
		rc = sendHfiSync(hfiVa, (uint32_t *)&ccmd, (uint32_t)(sizeof(ccmd) >> 2), ack);
	}
	if (rc == kIOReturnSuccess) {
		IOQcomHfiGxBwPerfVoteCmd vcmd;
		vcmd.hdr     = ioQcomHfiMakeHdr(kH2fMsgGxBwPerfVote, (uint32_t)sizeof(vcmd), kHfiMsgTypeCmd, 0u);
		vcmd.ackType = kHfiDcvsAckBlock;
		vcmd.freq    = kGmuDefaultFreqIdxBin0; /* 257 MHz */
		vcmd.bw      = kGmuDefaultBwIdxBin0;   /* 451 MHz DDR */
		rc = sendHfiSync(hfiVa, (uint32_t *)&vcmd, (uint32_t)(sizeof(vcmd) >> 2), ack);
	}
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-handshake result=%d hfi-ver=0x%x\n", rc, hfiVer);
		goto cleanup;
	}

	/* 10. Assert oob_gpu & send H2F_MSG_START -> GX powers ON! */
	rc = setOobGpu(true, hfiVer);
	if (rc != kIOReturnSuccess) goto cleanup;
	oobHeld = true;

	{
		IOQcomHfiStartCmd scmd;
		scmd.hdr = ioQcomHfiMakeHdr(kH2fMsgStart, (uint32_t)sizeof(scmd), kHfiMsgTypeCmd, 0u);
		rc = sendHfiSync(hfiVa, (uint32_t *)&scmd, (uint32_t)(sizeof(scmd) >> 2), ack);
		if (rc != kIOReturnSuccess) {
			SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-start-msg result=%d\n", rc);
			goto cleanup;
		}
	}

	/* 11. Verify GX GDSC + GX clock ON, clear AHB fence, read live RBBM registers! */
	gxPwr  = hwReadGmu32(kA6xxGmuSptpracPwrClkStatus);
	rpmhSt = hwReadGmu32(kA6xxGmuCxRpmhPowerState);
	if ((gxPwr & (kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff)) != 0u) {
		rc = kIOReturnNotReady;
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=gx-on result=%d pwr=0x%x rpmh=0x%x\n", rc, gxPwr, rpmhSt);
		goto cleanup;
	}

	hwWriteGmu32(kA6xxGmuAoAhbFenceCtrl, 0u);
	hwWriteCore32(kA6xxGbifHalt, 0u);
	rbbmSt   = hwReadCore32(kA6xxRbbmStatus);
	rbbmSt3  = hwReadCore32(kA6xxRbbmStatus3);
	rbbmInt0 = hwReadCore32(kA6xxRbbmInt0Status);
	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=gx-on result=0 fw=0x%08x hfi=0x%x pwr=0x%x rbbm=0x%x st3=0x%x\n",
	    gmuFwVer, hfiVer, gxPwr, rbbmSt, rbbmSt3);

cleanup:
	/* 12. Clean symmetric teardown (HFI_PREPARE_SLUMBER -> RSCC sleep -> SMMU -> GPUCC). */
	if (oobHeld) {
		(void)setOobGpu(false, hfiVer);
		oobHeld = false;
	}
	if (gmuRunning && mmioOn) {
		if (rc == kIOReturnSuccess && hfiVa) {
			hwWriteGmu32(kA6xxGmuCxPowerCounterEnable, 0u);
			IOQcomHfiPrepSlumberCmd sl;
			sl.hdr  = ioQcomHfiMakeHdr(kH2fMsgPrepSlumber, (uint32_t)sizeof(sl), kHfiMsgTypeCmd, 0u);
			sl.bw   = kGmuDefaultBwIdxBin0;
			sl.freq = kGmuDefaultFreqIdxBin0;
			(void)sendHfiSync(hfiVa, (uint32_t *)&sl, (uint32_t)(sizeof(sl) >> 2), ack);
			hwWriteGmu32(kA6xxGmuAoAhbFenceCtrl, 0u);
			(void)pollGmuRegMask(kA6xxGmuAoGpuCxBusyStatus, kGmuCxBusyIgnAhb, 0u, 100000u);
		}
		hwWriteGmu32(kA6xxGmuGmu2HostIntrMask,    0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuAoHostInterruptMask, 0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuGmu2HostIntrClr,     0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuAoHostInterruptClr,  0xFFFFFFFFu);
		(void)rsccPowerOffGpu();
		sleepGx = hwReadGmu32(kA6xxGmuSptpracPwrClkStatus);
		gmuRunning = false;
	}
	if (mmioOn) {
		hwUnmapG1Mmio();
		mmioOn = false;
	}
	if (smmuOn) {
		hwTeardownGmuSmmu(&smmuGfsr, &smmuCbFsr);
		smmuOn = false;
	}
	if (cxOn) {
		(void)hwPowerCx(false);
		cxOn = false;
	}

	IOFreeData(gmuFwBuf, kIOQcomGpuMaxFwBytes);
	IOFreeData(perfCmd, sizeof(IOQcomHfiDcvsTableCmd));
	IOFreeData(bwCmd, sizeof(IOQcomHfiBwTableCmd));

	/* QSMMU-500 sets CB_FSR bit 10 (0x400 = FORMAT) on clean AArch64 CBs;
	 * mask against ARM SMMU FSR_FAULT (0xC00001FE: MULTI|SS|UUT|ASF|TLBLKF|TLBMCF|EF|PF|TF|AFF). */
	bool passed = (rc == kIOReturnSuccess) && (smmuGfsr == 0u) && ((smmuCbFsr & 0xC00001FEu) == 0u);

	IOLockLock(fLock);
	fG1Done         = true;
	fG1Ok           = passed;
	fGmuInitResult  = initRes;
	fHfiVersion     = hfiVer;
	fGmuFwVersion   = gmuFwVer;
	fGxPwrClkStatus = gxPwr;
	fRpmhPowerState = rpmhSt;
	fRbbmStatus     = rbbmSt;
	fRbbmStatus3    = rbbmSt3;
	fRbbmInt0       = rbbmInt0;
	fSleepGxPwrClk  = sleepGx;
	fSmmuGfsr       = smmuGfsr;
	fSmmuCbFsr      = smmuCbFsr;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=g1-ready result=%d chip=0x%08x fw=0x%08x fsr=0x%x/0x%x slp=0x%x\n",
	    passed ? 0 : (int)(rc == kIOReturnSuccess ? kIOReturnIOError : rc),
	    chipId, gmuFwVer, smmuGfsr, smmuCbFsr, sleepGx);
	return passed ? kIOReturnSuccess : (rc == kIOReturnSuccess ? kIOReturnIOError : rc);
}

bool
IOQcomAdreno640::start(IOService *provider)
{
	uint32_t mode = 1u; /* Default: G0 recon + G1 self-test & clean teardown */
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
	/* Event-driven: wait until IOQcomUFS finishes GPT scan across LUN 0 (vendor_a).
	 * Fires immediately if UFS GPT is already scanned; zero sleep/polling. */
	if (sweet_ufs_ctrl_register_ready_callback(&IOQcomAdreno640::ufsReadyTrampoline, this) == 0) {
		fUfsCbRegistered = true;
	} else {
		ufsReadyTrampoline(this);
	}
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
	out->g1Done          = fG1Done;
	out->g1Ok            = fG1Ok;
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
	memcpy(out->cnocBcm, fCnocBcm, sizeof(out->cnocBcm));
	out->sqeOk           = fSqeOk;
	out->sqe             = fSqe;
	out->gmuFwOk         = fGmuFwOk;
	out->gmuFw           = fGmuFw;
	out->zapOk           = fZapOk;
	out->zap             = fZap;
	out->gmuInitResult   = fGmuInitResult;
	out->hfiVersion      = fHfiVersion;
	out->gmuFwVersion    = fGmuFwVersion;
	out->gxPwrClkStatus  = fGxPwrClkStatus;
	out->rpmhPowerState  = fRpmhPowerState;
	out->rbbmStatus      = fRbbmStatus;
	out->rbbmStatus3     = fRbbmStatus3;
	out->rbbmInt0        = fRbbmInt0;
	out->sleepGxPwrClk   = fSleepGxPwrClk;
	out->smmuGfsr        = fSmmuGfsr;
	out->smmuCbFsr       = fSmmuCbFsr;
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
#if !defined(SWEET_GPU_HOST_TEST)
	if (fUfsCbRegistered) {
		sweet_ufs_ctrl_unregister_ready_callback(&IOQcomAdreno640::ufsReadyTrampoline, this);
		fUfsCbRegistered = false;
	}
#endif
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
#if !defined(SWEET_GPU_HOST_TEST)
	if (fUfsCbRegistered) {
		sweet_ufs_ctrl_unregister_ready_callback(&IOQcomAdreno640::ufsReadyTrampoline, this);
		fUfsCbRegistered = false;
	}
#endif
	hwUnmapG1Mmio();
#if !defined(SWEET_GPU_HOST_TEST)
	hwTeardownGmuSmmu(NULL, NULL);
	if (fGpuCc) {
		fGpuCc->release();
		fGpuCc = NULL;
	}
	if (fGpuSmmu) {
		fGpuSmmu->release();
		fGpuSmmu = NULL;
	}
#endif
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
