/*
 * Qualcomm SM8150 V2 Adreno 640 Native GPU Driver (IOQcomAdreno640) — G0 Recon + G1 GMU/GX Bring-Up.
 */
#include "IOQcomAdreno640.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomAdrenoGmu.h"
#include "IOQcomAdrenoCp.h"
#include "IOQcomAdrenoAbi.h"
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
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include "IOQcomAdrenoUserClient.h"
#include "IOQcomGpuCC.h"
#include "IOQcomQMP.h"
#include "IOQcomSCM.h"
#include "IOQcomUFS.h"
#include "SweetRPMh.h"
#include "SweetSurface.h"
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
	fRuntimeLock       = NULL;
	fMapLock           = NULL;
	fIrqLock           = NULL;
	fProvider          = NULL;
	fHakiosGpuSvc      = NULL;
	fAccelSvc          = NULL;
	fReconCall         = NULL;
	fPmCall            = NULL;
	fDvfsCall          = NULL;
	fDisplaySleeping   = false;
	fRtSlumber         = false;
	fSlumberCount      = 0ULL;
	fWakeCount         = 0ULL;
	memset(&fDvfs, 0, sizeof(fDvfs));
	fDvfsTimerArmed    = false;
	fDvfsLastLogMs     = 0ULL;
	fHostNowMs         = 1000ULL;
	fFenceWaitChan     = 0u;
	fGpuIrqRegistered  = false;
	fGpuIrqActive      = false;
	fIrqCount          = 0u;
	fLastIrqStatus     = 0u;
	fLastCpIntStatus   = 0u;
	fLastCpHwFault     = 0u;
	fZapLoaded         = false;
	fRuntimeUsers      = 0u;
	fRuntimeOnline     = false;
	fMapDomainReady    = false;
	fRtCxOn            = false;
	fRtSmmuOn          = false;
	fRtUserSmmuOn      = false;
	fRtMmioOn          = false;
	fRtOobHeld         = false;
	fRtGmuRunning      = false;
	fRtGmuHfiReady     = false;
	fRtGpuIrqOn        = false;
	fRtHfiVer          = 0u;
	fRtNextFence       = 1u;
	fRtLastSubmittedFence = 0u;
	fRtCompletedFloor  = 0u;
	fRtFaultCount      = 0ULL;
	fRtRingWptr        = 0u;
	fRtHfiVa           = NULL;
	fRtIcacheVa        = NULL;
	fRtDcacheVa        = NULL;
	fRtSqeVa           = NULL;
	fRtRingVa          = NULL;
	fRtScratchVa       = NULL;
	fRtGmuFwBuf        = NULL;
	fRtGmuFwLen        = 0u;
	fRtSqeFwBuf        = NULL;
	fRtSqeFwLen        = 0u;
	fRtZapMdtBuf       = NULL;
	fRtZapMdtLen       = 0u;
	fRtZapB02Buf       = NULL;
	fRtZapB02Len       = 0u;
	fRtPerfCmd         = NULL;
	fRtBwCmd           = NULL;
	fVaAlloc           = NULL;
	fG3Done            = false;
	fG3Ok              = false;
	fSurfaceHookRegistered = false;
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
	fRsccSleepDone     = false;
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
	fUserSmmuActive    = false;
	fUserCb            = 0u;
	fUserCbToken       = 0ULL;
	fUserSmr           = 0u;
	fUserSmrToken      = 0ULL;
	memset(fUserDma, 0, sizeof(fUserDma));
#endif
	fMode              = 2u;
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
	fG2Done            = false;
	fG2Ok              = false;
	fSecvidTrustAfter  = 0u;
	fG2IrqCount        = 0u;
	fG2LastIrqStatus   = 0u;
	fG2MemWriteReadback= 0u;
	fG2FenceReadback   = 0u;
	fG2BlitPixelsOk    = 0u;
	fG2BlitFirstBad    = 0u;
	fG2RecoverOk       = false;
	fG2RecoverMagic    = 0u;
	fSmmuUserCbFsr     = 0u;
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

/* ---- G2 ZAP + gfx3d_user CB0 + GIC SPI 300 Virtual Hardware Hooks ---- */

IOReturn
IOQcomAdreno640::hwSetupUserSmmu(void **sqeVa, void **ringVa,
    void **scratchVa, void **blitVa)
{
	if (sqeVa)     *sqeVa     = NULL;
	if (ringVa)    *ringVa    = NULL;
	if (scratchVa) *scratchVa = NULL;
	if (blitVa)    *blitVa    = NULL;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGpuSmmu || !fGmuSmmuActive) return kIOReturnNotReady;
	if (fUserSmmuActive) {
		if (sqeVa)     *sqeVa     = fUserDma[0].va;
		if (ringVa)    *ringVa    = fUserDma[1].va;
		if (scratchVa) *scratchVa = fUserDma[2].va;
		if (blitVa)    *blitVa    = fUserDma[3].va;
		return kIOReturnSuccess;
	}

	fUserCb = kIOQcomGpuCbGfx3dUser;
	IOReturn rc = fGpuSmmu->allocateSpecificContextBank(fUserCb, "gfx3d_user", &fUserCbToken);
	if (rc != kIOReturnSuccess) {
		rc = fGpuSmmu->allocateContextBank("gfx3d_user", &fUserCb, &fUserCbToken);
	}
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=cb0-step step=alloc-cb result=%d\n", rc);
		return rc;
	}

	rc = fUserDomain.init(kIOQcomIommuDomainStage1, (uint16_t)(fUserCb + 1u),
	    IOQcomSMMU::kernelPageOps());
	if (rc != kIOReturnSuccess) {
		(void)fGpuSmmu->releaseContextBank(fUserCb, fUserCbToken);
		fUserCbToken = 0ULL;
		return rc;
	}

	static const uint64_t kIova[kIOQcomUserDmaBufCount] = {
		kG2UserVaSqeFw,
		kG2UserVaRing,
		kG2UserVaScratch,
		kG2UserVaBlitDst,
	};
	static const size_t kSize[kIOQcomUserDmaBufCount] = {
		kG2UserSizeSqeFw,
		kG2UserSizeRing,
		kG2UserSizeScratch,
		kG2UserSizeBlitDst,
	};
	static const uint32_t kFlags[kIOQcomUserDmaBufCount] = {
		kIOQcomIommuProtRead | kIOQcomIommuProtExec, /* SQE instruction fetch (FSYNR0.IND=1)! */
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite,
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite,
		kIOQcomIommuProtRead | kIOQcomIommuProtWrite,
	};

	for (uint32_t i = 0u; i < kIOQcomUserDmaBufCount; ++i) {
		rc = IOQcomSMMU::allocDmaBuffer(kSize[i], &fUserDma[i]);
		if (rc == kIOReturnSuccess) {
			rc = fGpuSmmu->mapDmaBuffer(&fUserDomain, fUserCb, 0ULL, kIova[i], kFlags[i], &fUserDma[i]);
		}
		if (rc != kIOReturnSuccess) {
			fUserSmmuActive = true;
			hwTeardownUserSmmu(NULL);
			return rc;
		}
	}

	IOQcomIommuContextRegs regs;
	memset(&regs, 0, sizeof(regs));
	rc = fUserDomain.buildContextRegs(&regs);
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->programContextBank(fUserCb, fUserCbToken, regs);
	}
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->allocateSmr(fSidUser, fMaskUser, fUserCb, fUserCbToken,
		    "gfx3d_user", &fUserSmr, &fUserSmrToken);
	}
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->programSmr(fUserSmr, fUserSmrToken);
	}
	fUserSmmuActive = true;
	if (rc != kIOReturnSuccess) {
		hwTeardownUserSmmu(NULL);
		return rc;
	}

	if (sqeVa)     *sqeVa     = fUserDma[0].va;
	if (ringVa)    *ringVa    = fUserDma[1].va;
	if (scratchVa) *scratchVa = fUserDma[2].va;
	if (blitVa)    *blitVa    = fUserDma[3].va;
	return kIOReturnSuccess;
#else
	return kIOReturnUnsupported;
#endif
}

void
IOQcomAdreno640::hwTeardownUserSmmu(uint32_t *userCbFsrOut)
{
	if (userCbFsrOut) *userCbFsrOut = 0u;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGpuSmmu || (!fUserSmmuActive && !fUserDomain.isInitialized())) return;

	if (userCbFsrOut && fUserCbToken != 0ULL) {
		IOQcomSmmuCbFaultStatus cf;
		memset(&cf, 0, sizeof(cf));
		if (fGpuSmmu->queryContextFault(fUserCb, &cf) == kIOReturnSuccess) {
			*userCbFsrOut = cf.fsr;
			if ((cf.fsr & 0xC00001FEu) != 0u) {
				SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=cb0-fault cb=%u fsr=0x%x far=0x%llx synr=0x%x\n",
				    fUserCb, cf.fsr, (unsigned long long)cf.far, cf.fsynr0);
			}
		}
	}

	if (fUserSmrToken != 0ULL) {
		(void)fGpuSmmu->unprogramSmr(fUserSmr, fUserSmrToken);
		(void)fGpuSmmu->releaseSmr(fUserSmr, fUserSmrToken);
		fUserSmrToken = 0ULL;
	}
	if (fUserCbToken != 0ULL) {
		(void)fGpuSmmu->unprogramContextBank(fUserCb, fUserCbToken);
	}
	for (uint32_t i = 0u; i < kIOQcomUserDmaBufCount; ++i) {
		if (fUserDma[i].mapped) {
			(void)fGpuSmmu->unmapDmaBuffer(&fUserDomain, fUserCb, 0ULL, &fUserDma[i]);
		}
		IOQcomSMMU::freeDmaBuffer(&fUserDma[i]);
	}
	fUserDomain.destroy();
	if (fUserCbToken != 0ULL) {
		(void)fGpuSmmu->releaseContextBank(fUserCb, fUserCbToken);
		fUserCbToken = 0ULL;
	}
	fUserSmmuActive = false;
#endif
}

IOReturn
IOQcomAdreno640::hwLoadZapShader(const uint8_t *mdtBuf, uint32_t mdtLen,
    const uint8_t *b02Buf, uint32_t b02Len, uint32_t loadMemsz)
{
	if (fZapLoaded) return kIOReturnSuccess;
	if (!mdtBuf || mdtLen == 0u || !b02Buf || b02Len == 0u || loadMemsz == 0u) {
		return kIOReturnBadArgument;
	}
	uint64_t alignedSpan = ((uint64_t)loadMemsz + 0xFFFULL) & ~0xFFFULL;
	if (alignedSpan == 0ULL || alignedSpan > fZapSize || b02Len > alignedSpan) {
		return kIOReturnBadArgument;
	}
#if !defined(SWEET_GPU_HOST_TEST)
	IOQcomSCM *scm = IOQcomSCM::waitForController(10000000000ULL);
	if (!scm) return kIOReturnNotReady;

	/* 1. Copy a640_zap.mdt into 4K-aligned WCOMB DMA buffer & call TZ pasInitImage(13). */
	size_t mdtAlloc = ((size_t)mdtLen + 0xFFFu) & ~(size_t)0xFFFu;
	IOQcomSmmuDmaBuffer mdtDma;
	memset(&mdtDma, 0, sizeof(mdtDma));
	IOReturn rc = IOQcomSMMU::allocDmaBuffer(mdtAlloc, &mdtDma);
	if (rc != kIOReturnSuccess) {
		scm->release();
		return rc;
	}
	memcpy(mdtDma.va, mdtBuf, mdtLen);
	hwCleanDmaRange(mdtDma.va, mdtAlloc);

	rc = scm->pasInitImage(fZapPasId, mdtDma.pa);
	IOQcomSMMU::freeDmaBuffer(&mdtDma);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=zap-init pas=%u result=%d\n", fZapPasId, rc);
		scm->release();
		return rc;
	}

	/* 2. Register LG G8X carve-out 0x99915000 with TZ pasMemSetup(13). */
	rc = scm->pasMemSetup(fZapPasId, fZapBase, alignedSpan);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=zap-mem base=0x%llx span=0x%llx result=%d\n",
		    (unsigned long long)fZapBase, (unsigned long long)alignedSpan, rc);
		scm->release();
		return rc;
	}

	/* 3. Map LG G8X carve-out 0x99915000 WCOMB, copy a640_zap.b02, flush PoC, unmap BEFORE auth! */
	IOMemoryDescriptor *zapDesc = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)fZapBase, (IOByteCount)fZapSize, kIODirectionOut);
	if (!zapDesc) {
		scm->release();
		return kIOReturnNoMemory;
	}
	IOMemoryMap *zapMap = zapDesc->map(kIOMapWriteCombineCache);
	if (!zapMap || !zapMap->getVirtualAddress()) {
		if (zapMap) zapMap->release();
		zapDesc->release();
		scm->release();
		return kIOReturnNoMemory;
	}
	uint8_t *dst = (uint8_t *)zapMap->getVirtualAddress();
	memset(dst, 0, (size_t)alignedSpan);
	memcpy(dst, b02Buf, b02Len);
	hwCleanDmaRange(dst, (size_t)alignedSpan);
	zapMap->release();
	zapDesc->release();

	/* 4. Authenticate & hand 0x99915000 to TrustZone (never touch carve-out afterwards!). */
	rc = scm->pasAuthAndReset(fZapPasId);
	scm->release();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=zap-auth pas=%u result=%d\n", fZapPasId, rc);
		return rc;
	}
	fZapLoaded = true;
	SWEET_LOG_INFO("SWEET GPU: planID=G2 phase=zap-auth result=0 pas=%u base=0x%llx span=0x%llx\n",
	    fZapPasId, (unsigned long long)fZapBase, (unsigned long long)alignedSpan);
	return kIOReturnSuccess;
#else
	fZapLoaded = true;
	return kIOReturnSuccess;
#endif
}

void
IOQcomAdreno640::gpuInterruptAction(OSObject *target, void *refCon, IOService *nub, int source)
{
	(void)refCon; (void)nub; (void)source;
	IOQcomAdreno640 *self = (IOQcomAdreno640 *)target;
	if (self) self->handleGpuPrimaryInterrupt();
}

void
IOQcomAdreno640::handleGpuPrimaryInterrupt(void)
{
	if (!__atomic_load_n(&fGpuIrqActive, __ATOMIC_ACQUIRE)) return;

	uint32_t st = hwReadCore32(kA6xxRbbmInt0Status);
	if (st == 0u) return;

	uint32_t cpIntSt = 0u, cpHwFault = 0u;
	uint32_t fatal = st & kA6xxIntFatalStickyMask;
	if (fatal != 0u) {
		/* Mask sticky level-triggered HW error sources so a fault cannot IRQ-storm. */
		uint32_t mask = hwReadCore32(kA6xxRbbmInt0Mask);
		hwWriteCore32(kA6xxRbbmInt0Mask, mask & ~fatal);
		if ((fatal & kA6xxIntCpHwError) != 0u) {
			cpIntSt   = hwReadCore32(kA6xxCpInterruptStatus);
			cpHwFault = hwReadCore32(kA6xxCpHwFault);
		}
	}

	/* adreno.c:640-715: clear non-AHB_ERROR bits first, then AHB_ERROR if set. */
	uint32_t nonAhb = st & ~kA6xxIntCpAhbError;
	if (nonAhb != 0u) {
		hwWriteCore32(kA6xxRbbmIntClearCmd, nonAhb);
	}
	if ((st & kA6xxIntCpAhbError) != 0u) {
		hwWriteCore32(kA6xxRbbmIntClearCmd, kA6xxIntCpAhbError);
	}

	if (fIrqLock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fIrqLock);
		fIrqCount++;
		fLastIrqStatus |= st;
		if (cpIntSt != 0u)   fLastCpIntStatus |= cpIntSt;
		if (cpHwFault != 0u) fLastCpHwFault    = cpHwFault;
#if !defined(SWEET_GPU_HOST_TEST)
		thread_wakeup((event_t)&fFenceWaitChan);
#endif
		IOSimpleLockUnlockEnableInterrupt(fIrqLock, saved);
	}
}

IOReturn
IOQcomAdreno640::hwRegisterGpuIrq(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (fGpuIrqRegistered) return kIOReturnSuccess;
	if (!fProvider || !fProvider->propertyExists("IOInterruptSpecifiers")) {
		return kIOReturnNotFound;
	}
	__atomic_store_n(&fGpuIrqActive, true, __ATOMIC_RELEASE);
	IOReturn rc = fProvider->registerInterrupt(0, this,
	    (IOInterruptAction)&IOQcomAdreno640::gpuInterruptAction, NULL);
	if (rc != kIOReturnSuccess) {
		__atomic_store_n(&fGpuIrqActive, false, __ATOMIC_RELEASE);
		return rc;
	}
	fGpuIrqRegistered = true;
	rc = fProvider->enableInterrupt(0);
	if (rc != kIOReturnSuccess) {
		__atomic_store_n(&fGpuIrqActive, false, __ATOMIC_RELEASE);
		(void)fProvider->unregisterInterrupt(0);
		fGpuIrqRegistered = false;
		return rc;
	}
	return kIOReturnSuccess;
#else
	__atomic_store_n(&fGpuIrqActive, true, __ATOMIC_RELEASE);
	fGpuIrqRegistered = true;
	return kIOReturnSuccess;
#endif
}

void
IOQcomAdreno640::hwUnregisterGpuIrq(void)
{
	__atomic_store_n(&fGpuIrqActive, false, __ATOMIC_RELEASE);
#if !defined(SWEET_GPU_HOST_TEST)
	if (fGpuIrqRegistered && fProvider) {
		(void)fProvider->disableInterrupt(0);
		(void)fProvider->unregisterInterrupt(0);
		fGpuIrqRegistered = false;
	}
#else
	fGpuIrqRegistered = false;
#endif
}

IOReturn
IOQcomAdreno640::hwWaitFenceIrq(const volatile uint32_t *fenceWord,
    uint32_t targetFence, uint32_t timeoutMs)
{
	if (!fenceWord) return kIOReturnBadArgument;
#if !defined(SWEET_GPU_HOST_TEST)
	uint64_t timeoutAbs = 0ULL;
	uint64_t stepAbs    = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	for (;;) {
		hwInvalidateDmaRange((const void *)fenceWord, sizeof(uint32_t));
		if (*fenceWord >= targetFence) return kIOReturnSuccess;
		uint64_t now = mach_absolute_time();
		if (now >= deadline) return kIOReturnTimeout;
		uint64_t nextDl = now + stepAbs;
		if (nextDl > deadline) nextDl = deadline;
		assert_wait_deadline((event_t)&fFenceWaitChan, THREAD_UNINT, nextDl);
		hwInvalidateDmaRange((const void *)fenceWord, sizeof(uint32_t));
		if (*fenceWord >= targetFence) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			return kIOReturnSuccess;
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
#else
	(void)timeoutMs;
	return (*fenceWord >= targetFence) ? kIOReturnSuccess : kIOReturnTimeout;
#endif
}

void
IOQcomAdreno640::hwCleanDmaRange(const void *va, size_t len)
{
	hwDmaBarrier();
#if !defined(SWEET_GPU_HOST_TEST)
	const IOQcomIommuPageOps *ops = IOQcomSMMU::kernelPageOps();
	if (ops && ops->cleanRange && va && len > 0u) {
		ops->cleanRange(ops->ctx, va, len);
	}
#else
	(void)va; (void)len;
#endif
}

void
IOQcomAdreno640::hwInvalidateDmaRange(const void *va, size_t len)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (va && len > 0u) {
		const uintptr_t line = 64u;
		uintptr_t p   = (uintptr_t)va & ~(line - 1u);
		uintptr_t end = (uintptr_t)va + len;
		__asm__ volatile("dsb sy" ::: "memory");
		while (p < end) {
			__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
			p += line;
		}
		__asm__ volatile("dsb sy" ::: "memory");
	}
#else
	(void)va; (void)len;
#endif
}

IOReturn
IOQcomAdreno640::hwPowerOffGxForRecovery(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	return fGpuCc ? fGpuCc->powerOffGxForRecovery() : kIOReturnNotReady;
#else
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomAdreno640::hwPowerOffCxForRecovery(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	return fGpuCc ? fGpuCc->powerOffCxForRecovery() : kIOReturnNotReady;
#else
	return kIOReturnSuccess;
#endif
}

/* ---- G1 RSCC / V2 PDC / GMU / HFI Helpers ---- */

void
IOQcomAdreno640::loadRsccUcode(void)
{
	/* RSCC lives in gpu_cx and resets on every CX GDSC power collapse; program on every boot! */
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
	hwDmaBarrier();
}

void
IOQcomAdreno640::loadPdcUcode(void)
{
	/* SM8150 V2 PDC SEQ (0x0b490000) uCode (in AOSS; survives gpu_cx collapse once enabled). */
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

bool
IOQcomAdreno640::pollCoreRegMask(uint32_t coreDwordOff, uint32_t mask, uint32_t expected,
    uint32_t timeoutUs, uint32_t *lastValOut)
{
	uint32_t stepUs = (timeoutUs >= 1000u) ? 50u : 1u;
	uint32_t tries  = (timeoutUs + stepUs - 1u) / stepUs;
	if (tries == 0u) tries = 1u;
	uint32_t val = 0u;
	for (uint32_t i = 0u; i <= tries; ++i) {
		val = hwReadCore32(coreDwordOff);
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
IOQcomAdreno640::bootGmuAndPowerGx(const uint8_t *gmuFwBuf, uint32_t gmuFwLen,
    void *icacheVa, void *dcacheVa, void *hfiVa,
    const void *perfCmd, uint32_t perfDwords,
    const void *bwCmd, uint32_t bwDwords,
    uint32_t chipId, bool *oobHeldOut, bool *gmuRunningOut, bool *gmuHfiReadyOut,
    uint32_t *initResOut, uint32_t *hfiVerOut, uint32_t *gmuFwVerOut,
    uint32_t *gxPwrOut, uint32_t *rpmhStOut)
{
	*oobHeldOut     = false;
	*gmuRunningOut  = false;
	*gmuHfiReadyOut = false;
	uint32_t ack[16];

	ioQcomGmuInitHfiQueueTable(hfiVa, kGmuVaHfiMem);
	hwCleanDmaRange(hfiVa, kGmuSizeHfiMem);

	hwWriteGmu32(kA6xxGmuGmu2HostIntrClr,    0xFFFFFFFFu);
	hwWriteGmu32(kA6xxGmuAoHostInterruptClr, 0xFFFFFFFFu);
	hwWriteGmu32(kA6xxGmuGmu2HostIntrMask,   ~kGmuHfiIrqMask);
	hwWriteGmu32(kA6xxGmuAoHostInterruptMask,~kGmuAoIntMask);
	hwWriteGmu32(kA6xxGmuGeneral7,           1u);

	if (fRsccSleepDone) {
		IOReturn wrc = rsccPowerOnGpu();
		if (wrc != kIOReturnSuccess) return wrc;
	} else {
		loadRsccUcode();
		if (!fPdcLoaded && hwReadPdcCfg32(kPdcGpuEnablePdc) != kPdcEnableRegValue) {
			loadPdcUcode();
		} else {
			fPdcLoaded = true;
		}
	}
	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=pdc-ucode result=0 pdc-en=0x%08x\n",
	    hwReadPdcCfg32(kPdcGpuEnablePdc));

	if (!loadGmuFirmwareBlocks(gmuFwBuf, gmuFwLen, (uint8_t *)icacheVa, (uint8_t *)dcacheVa)) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=gmu-fw-load result=%d\n", kIOReturnInvalid);
		return kIOReturnInvalid;
	}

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
	*gmuRunningOut = true;

	uint32_t initRes = 0u;
	if (!pollGmuRegMask(kA6xxGmuCm3FwInitResult, 0xFFFFFFFFu, kGmuFwInitMagic, 100000u, &initRes)) {
		*initResOut = initRes;
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=cm3-boot result=%d init=0x%08x\n", kIOReturnTimeout, initRes);
		return kIOReturnTimeout;
	}
	*initResOut = initRes;
	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=cm3-boot result=0 init=0x%08x\n", initRes);

	hwWriteGmu32(kA6xxGmuHfiCtrlInit, 1u);
	if (!pollGmuRegMask(kA6xxGmuHfiCtrlStatus, 1u, 1u, 100000u)) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-start result=%d\n", kIOReturnTimeout);
		return kIOReturnTimeout;
	}
	hwDmaBarrier();
	uint32_t hfiVer = hwReadGmu32(kA6xxGmuHfiVersionInfo);
	*hfiVerOut = hfiVer;

	IOReturn rc = kIOReturnSuccess;
	uint32_t gmuFwVer = 0u;
	{
		IOQcomHfiFwVerCmd fwCmd;
		fwCmd.hdr          = ioQcomHfiMakeHdr(kH2fMsgFwVer, (uint32_t)sizeof(fwCmd), kHfiMsgTypeCmd, 0u);
		fwCmd.supportedVer = kGmuFwSupportedVerA640;
		rc = sendHfiSync(hfiVa, (uint32_t *)&fwCmd, (uint32_t)(sizeof(fwCmd) >> 2), ack);
		if (rc == kIOReturnSuccess) gmuFwVer = ack[3];
	}
	if (rc == kIOReturnSuccess) {
		rc = sendHfiSync(hfiVa, (uint32_t *)const_cast<void *>(perfCmd), perfDwords, ack);
	}
	if (rc == kIOReturnSuccess) {
		rc = sendHfiSync(hfiVa, (uint32_t *)const_cast<void *>(bwCmd), bwDwords, ack);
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
		vcmd.freq    = kGmuActiveFreqIdxBin0;
		vcmd.bw      = kGmuActiveBwIdxBin0;
		rc = sendHfiSync(hfiVa, (uint32_t *)&vcmd, (uint32_t)(sizeof(vcmd) >> 2), ack);
	}
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-handshake result=%d hfi-ver=0x%x\n", rc, hfiVer);
		return rc;
	}
	*gmuFwVerOut = gmuFwVer;

	rc = setOobGpu(true, hfiVer);
	if (rc != kIOReturnSuccess) return rc;
	*oobHeldOut = true;

	{
		IOQcomHfiStartCmd scmd;
		scmd.hdr = ioQcomHfiMakeHdr(kH2fMsgStart, (uint32_t)sizeof(scmd), kHfiMsgTypeCmd, 0u);
		rc = sendHfiSync(hfiVa, (uint32_t *)&scmd, (uint32_t)(sizeof(scmd) >> 2), ack);
		if (rc != kIOReturnSuccess) {
			SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=hfi-start-msg result=%d\n", rc);
			return rc;
		}
	}

	uint32_t gxPwr  = hwReadGmu32(kA6xxGmuSptpracPwrClkStatus);
	uint32_t rpmhSt = hwReadGmu32(kA6xxGmuCxRpmhPowerState);
	*gxPwrOut  = gxPwr;
	*rpmhStOut = rpmhSt;
	if ((gxPwr & (kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff)) != 0u) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=gx-on result=%d pwr=0x%x rpmh=0x%x\n",
		    kIOReturnNotReady, gxPwr, rpmhSt);
		return kIOReturnNotReady;
	}

	hwWriteGmu32(kA6xxGmuAoAhbFenceCtrl, 0u);
	hwWriteCore32(kA6xxGbifHalt, 0u);
	*gmuHfiReadyOut = true;
	return kIOReturnSuccess;
}

void
IOQcomAdreno640::initA640CoreRegs(void)
{
	/* Verbatim SM8150 V2 A640 core init (adreno.c:1804-1827, adreno_a6xx.c:574-970). */
	hwWriteCore32(kA6xxRbbmSecvidTsbCntl,          0u);
	hwWriteCore32(kA6xxRbbmSecvidTsbTrustedBaseLo, 0u);
	hwWriteCore32(kA6xxRbbmSecvidTsbTrustedBaseHi, 0u);
	hwWriteCore32(kA6xxRbbmSecvidTsbTrustedSize,   0u);

	/* Enable 64-bit addressing on all 12 blocks. */
	uint32_t addrCnt = 0u;
	const uint32_t *addrRegs = ioQcomA640AddrModeRegs(&addrCnt);
	for (uint32_t i = 0u; i < addrCnt; ++i) {
		hwWriteCore32(addrRegs[i], 1u);
	}

	/* GBIF QSB + Client QoS */
	hwWriteCore32(kA6xxGbifQsbSide0,          kA640GbifQsbSide);
	hwWriteCore32(kA6xxGbifQsbSide1,          kA640GbifQsbSide);
	hwWriteCore32(kA6xxGbifQsbSide2,          kA640GbifQsbSide);
	hwWriteCore32(kA6xxGbifQsbSide3,          kA640GbifQsbSide);
	hwWriteCore32(kA6xxRbbmGbifClientQosCntl, 3u);

	hwWriteCore32(kA6xxRbbmPerfctrGpuBusyMasked, 0xFFFFFFFFu);

	/* UCHE range, GMEM (1 MiB @ 0x00100000..0x001FFFFF), filter & cache ways */
	hwWriteCore32(kA6xxUcheWriteRangeMaxLo, 0xFFFFFFC0u);
	hwWriteCore32(kA6xxUcheWriteRangeMaxHi, 0x0001FFFFu);
	hwWriteCore32(kA6xxUcheTrapBaseLo,      0xFFFFF000u);
	hwWriteCore32(kA6xxUcheTrapBaseHi,      0x0001FFFFu);
	hwWriteCore32(kA6xxUcheWriteThruBaseLo, 0xFFFFF000u);
	hwWriteCore32(kA6xxUcheWriteThruBaseHi, 0x0001FFFFu);
	hwWriteCore32(kA6xxUcheGmemRangeMinLo,  kA640UcheGmemBase);
	hwWriteCore32(kA6xxUcheGmemRangeMinHi,  0u);
	hwWriteCore32(kA6xxUcheGmemRangeMaxLo,  kA640UcheGmemMax);
	hwWriteCore32(kA6xxUcheGmemRangeMaxHi,  0u);
	hwWriteCore32(kA6xxUcheFilterCntl,      0x00000804u);
	hwWriteCore32(kA6xxUcheCacheWays,       0x00000004u);

	/* CP ROQ, Mem Pool, PC ECO, AHB & PerfCtr */
	hwWriteCore32(kA6xxCpRoqThresholds2, kA640CpRoqThresholds2);
	hwWriteCore32(kA6xxCpRoqThresholds1, kA640CpRoqThresholds1);
	hwWriteCore32(kA6xxCpMemPoolSize,    kA640CpMemPoolSize);
	hwWriteCore32(kA6xxPcDbgEcoCntl,     kA640PcDbgEcoCntl);
	hwWriteCore32(kA6xxCpAhbCntl,        1u);
	hwWriteCore32(kA6xxRbbmPerfctrCntl,  1u);

	/* SM8150 UBWC 3.0 / highest-bank-bit=15 */
	hwWriteCore32(kA6xxRbNcModeCntl,   kA640RbNcModeCntl);
	hwWriteCore32(kA6xxTpl1NcModeCntl, kA640Tpl1NcModeCntl);
	hwWriteCore32(kA6xxSpNcModeCntl,   kA640SpNcModeCntl);
	hwWriteCore32(kA6xxUcheModeCntl,   kA640UcheModeCntl);

	/* Hang detect, UCHE client PF, GMU busy & power counters */
	hwWriteCore32(kA6xxRbbmInterfaceHangIntCntl, kA640HangIntCntl);
	hwWriteCore32(kA6xxUcheClientPf,             1u);
	hwWriteGmu32(kA6xxGmuAoGpuCxBusyMask,        0xFF000000u);
	hwWriteGmu32(kA6xxGmuCxPowerCounterSelect0,
	    (hwReadGmu32(kA6xxGmuCxPowerCounterSelect0) & ~0xFFu) | 0x20u);
	hwWriteGmu32(kA6xxGmuCxPowerCounterSelect1,
	    (hwReadGmu32(kA6xxGmuCxPowerCounterSelect1) & ~0xFFu) | 0x04u);
	hwWriteGmu32(kA6xxGmuCxPowerCounterEnable,   1u);

	/* 32-entry A640 CP_PROTECT table */
	hwWriteCore32(kA6xxCpProtectCntl, kA640CpProtectCntlDefault);
	uint32_t protCnt = 0u;
	const uint32_t *prot = ioQcomA640ProtectedRegs(&protCnt);
	for (uint32_t i = 0u; i < protCnt; ++i) {
		hwWriteCore32(kA6xxCpProtectRegBase + i, prot[i]);
	}

	/* Clear and unmask RBBM_INT_0 (GIC SPI 300 / INTID 332). */
	hwWriteCore32(kA6xxRbbmIntClearCmd, 0xFFFFFFFFu);
	hwWriteCore32(kA6xxRbbmInt0Mask,    kA6xxIntMaskDefault);
	hwDmaBarrier();
}

IOReturn
IOQcomAdreno640::submitRingWptr(uint32_t wptr, void *ringVa, uint32_t ringBytes)
{
	hwCleanDmaRange(ringVa, ringBytes);
	for (uint32_t tries = 0u; tries < 16u; ++tries) {
		hwWriteCore32(kA6xxCpRbWptr, wptr);
		uint32_t fenceSt = hwReadGmu32(kA6xxGmuAhbFenceStatus);
		if ((fenceSt & kA6xxGmuAhbFenceWriteDropped0) == 0u) {
			return kIOReturnSuccess;
		}
		hwWriteGmu32(kA6xxGmuAoAhbFenceCtrl, 0u);
		hwDelayUs(10u);
	}
	return kIOReturnIOError;
}

IOReturn
IOQcomAdreno640::haltGbifAndResetCore(void)
{
	/* GMU-aware hang reset (adreno_a6xx_gmu.c:1240-1310, adreno.c:1657-1670). */
	hwWriteCore32(kA6xxRbbmInt0Mask, 0u);
	hwWriteGmu32(kA6xxGmuCm3Sysreset, 1u);
	hwDmaBarrier();

	uint32_t gxSt = hwReadGmu32(kA6xxGmuSptpracPwrClkStatus);
	if ((gxSt & (kGmuSptpracGxGdscOff | kGmuSptpracGxClkOff)) == 0u) {
		hwWriteCore32(kA6xxRbbmGbifHalt, 1u);
		(void)pollCoreRegMask(kA6xxRbbmGbifHaltAck, 1u, 1u, 100000u);
		hwWriteCore32(kA6xxGbifHalt, 1u);
		(void)pollCoreRegMask(kA6xxGbifHaltAck, 1u, 1u, 100000u);
		hwWriteCore32(kA6xxGbifHalt, 2u);
		(void)pollCoreRegMask(kA6xxGbifHaltAck, 2u, 2u, 100000u);

		hwWriteCore32(kA6xxRbbmSwResetCmd, 1u);
		(void)hwReadCore32(kA6xxRbbmSwResetCmd);
		hwDelayUs(100u);
		hwWriteCore32(kA6xxRbbmSwResetCmd, 0u);
	}
	return hwPowerOffGxForRecovery();
}

IOReturn
IOQcomAdreno640::rsccPowerOnGpu(void)
{
	/* Verbatim a6xx_rpmh_power_on_gpu() from adreno_a6xx_gmu.c:408-457. */
	if (!fRsccSleepDone) return kIOReturnSuccess;

	hwWriteGmu32(kA6xxGmuRsccControlReq, (1u << 1));
	hwDmaBarrier();

	uint32_t ackSt = 0u, busySt = 0u;
	if (!pollGmuRegMask(kA6xxGmuRsccControlAck, (1u << 1), (1u << 1), 100000u, &ackSt)) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G3 phase=rscc-on-ack result=%d st=0x%x\n",
		    kIOReturnTimeout, ackSt);
		return kIOReturnTimeout;
	}
	if (!pollGmuRegMask(kA6xxRsccSeqBusyDrv0, 0xFFFFFFFFu, 0u, 100000u, &busySt)) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G3 phase=rscc-on-busy result=%d st=0x%x\n",
		    kIOReturnTimeout, busySt);
		return kIOReturnTimeout;
	}
	hwWriteGmu32(kA6xxGmuRsccControlReq, 0u);
	fRsccSleepDone = false;
	hwWriteGmu32(kA6xxGmuCxPowerCounterEnable, 1u);
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdreno640::rsccPowerOffGpu(void)
{
	if (fRsccSleepDone) return kIOReturnSuccess;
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
	fRsccSleepDone = true;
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
		IOReturn g2rc = self->runG1BringupSelfTest(true);
		if (g2rc == kIOReturnSuccess && self->fMode >= 2u && !self->fStopping) {
			(void)self->runG3SelfTestAndPublish();
		}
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
IOQcomAdreno640::runG1BringupSelfTest(bool runG2)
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
	uint32_t zapLoadMemsz = fZap.loadMemsz;
	IOLockUnlock(fLock);

	/* Allocate heap scratch for firmware + HFI command tables (0 >=256B stack!). */
	uint8_t *gmuFwBuf = (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes);
	uint8_t *sqeFwBuf = runG2 ? (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes) : NULL;
	uint8_t *zapMdtBuf = runG2 ? (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes / 2u) : NULL;
	uint8_t *zapB02Buf = runG2 ? (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes / 2u) : NULL;
	IOQcomHfiDcvsTableCmd *perfCmd = (IOQcomHfiDcvsTableCmd *)IOMallocData(sizeof(IOQcomHfiDcvsTableCmd));
	IOQcomHfiBwTableCmd   *bwCmd   = (IOQcomHfiBwTableCmd *)IOMallocData(sizeof(IOQcomHfiBwTableCmd));
	if (!gmuFwBuf || !perfCmd || !bwCmd || (runG2 && (!sqeFwBuf || !zapMdtBuf || !zapB02Buf))) {
		if (gmuFwBuf)  IOFreeData(gmuFwBuf,  kIOQcomGpuMaxFwBytes);
		if (sqeFwBuf)  IOFreeData(sqeFwBuf,  kIOQcomGpuMaxFwBytes);
		if (zapMdtBuf) IOFreeData(zapMdtBuf, kIOQcomGpuMaxFwBytes / 2u);
		if (zapB02Buf) IOFreeData(zapB02Buf, kIOQcomGpuMaxFwBytes / 2u);
		if (perfCmd)   IOFreeData(perfCmd,   sizeof(IOQcomHfiDcvsTableCmd));
		if (bwCmd)     IOFreeData(bwCmd,     sizeof(IOQcomHfiBwTableCmd));
		return kIOReturnNoMemory;
	}

	IOReturn rc = kIOReturnSuccess;
	IOReturn g2Rc = kIOReturnSuccess;
	bool cxOn = false, smmuOn = false, userSmmuOn = false, mmioOn = false;
	bool oobHeld = false, gmuRunning = false, gmuHfiReady = false, gpuIrqOn = false;
	void *persistVa = NULL, *icacheVa = NULL, *dcacheVa = NULL, *hfiVa = NULL, *logVa = NULL;
	void *sqeVa = NULL, *ringVa = NULL, *scratchVa = NULL, *blitVa = NULL;
	uint32_t initRes = 0u, hfiVer = 0u, gmuFwVer = 0u;
	uint32_t gxPwr = 0u, rpmhSt = 0u, rbbmSt = 0u, rbbmSt3 = 0u, rbbmInt0 = 0u;
	uint32_t sleepGx = 0u, smmuGfsr = 0u, smmuCbFsr = 0u, smmuUserCbFsr = 0u;
	uint32_t secvidAfter = 1u, memWrVal = 0u, fenceVal = 0u, blitOkPx = 0u, blitFirstBad = 0u;
	bool recoverOk = false;
	uint32_t recoverMagic = 0u;
	uint32_t ack[16];

	/* 1. Read a640_gmu.bin (+ a630_sqe.fw & a640_zap.* if G2) + build HFI tables before HW touch. */
	uint32_t gmuFwLen = 0u, sqeFwLen = 0u, zapMdtLen = 0u, zapB02Len = 0u;
	rc = hwReadVendorFirmware(kFwPathGmu, gmuFwBuf, kIOQcomGpuMaxFwBytes, &gmuFwLen);
	if (rc == kIOReturnSuccess && runG2) {
		rc = hwReadVendorFirmware(kFwPathSqe, sqeFwBuf, kIOQcomGpuMaxFwBytes, &sqeFwLen);
		if (rc == kIOReturnSuccess && (sqeFwLen <= 4u || (sqeFwLen - 4u) > kG2UserSizeSqeFw)) {
			rc = kIOReturnInvalid;
		}
		if (rc == kIOReturnSuccess) {
			rc = hwReadVendorFirmware(kFwPathZapMdt, zapMdtBuf, kIOQcomGpuMaxFwBytes / 2u, &zapMdtLen);
		}
		if (rc == kIOReturnSuccess) {
			rc = hwReadVendorFirmware(kFwPathZapB02, zapB02Buf, kIOQcomGpuMaxFwBytes / 2u, &zapB02Len);
		}
	}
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

	/* 4. Map GPU Core + GMU + SM8150 V2 PDC CFG/SEQ MMIO. */
	rc = hwMapG1Mmio();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G1 phase=mmio-map result=%d\n", rc);
		goto cleanup;
	}
	mmioOn = true;

	/* 5-10. Cold-boot GMU -> 0xBABEFACE -> HFI v2 handshake -> oob_gpu + START -> GX ON! */
	rc = bootGmuAndPowerGx(gmuFwBuf, gmuFwLen, icacheVa, dcacheVa, hfiVa,
	    perfCmd, (uint32_t)(sizeof(*perfCmd) >> 2),
	    bwCmd, (uint32_t)(sizeof(*bwCmd) >> 2),
	    chipId, &oobHeld, &gmuRunning, &gmuHfiReady,
	    &initRes, &hfiVer, &gmuFwVer, &gxPwr, &rpmhSt);
	if (rc != kIOReturnSuccess) goto cleanup;

	rbbmSt   = hwReadCore32(kA6xxRbbmStatus);
	rbbmSt3  = hwReadCore32(kA6xxRbbmStatus3);
	rbbmInt0 = hwReadCore32(kA6xxRbbmInt0Status);
	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=gx-on result=0 fw=0x%08x hfi=0x%x pwr=0x%x rbbm=0x%x st3=0x%x\n",
	    gmuFwVer, hfiVer, gxPwr, rbbmSt, rbbmSt3);

	/* ---- G2: ZAP (PAS 13) + gfx3d_user CB0 + SQE + PM4 Ring + SPI 300 Fence + 2D Blit + Hang Recovery ---- */
	if (runG2) {
		/* G2.1 Bind gfx3d_user CB0 (SID 0x0/0x401) & load a630_sqe.fw (skip 4-byte version header!). */
		g2Rc = hwSetupUserSmmu(&sqeVa, &ringVa, &scratchVa, &blitVa);
		if (g2Rc != kIOReturnSuccess || !sqeVa || !ringVa || !scratchVa || !blitVa) {
			if (g2Rc == kIOReturnSuccess) g2Rc = kIOReturnNoMemory;
			SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=cb0-setup result=%d\n", g2Rc);
			goto g2_done;
		}
		userSmmuOn = true;
		memset(sqeVa, 0, kG2UserSizeSqeFw);
		memcpy(sqeVa, sqeFwBuf + 4u, sqeFwLen - 4u);
		hwCleanDmaRange(sqeVa, kG2UserSizeSqeFw);
		memset(scratchVa, 0, kG2UserSizeScratch);
		hwCleanDmaRange(scratchVa, kG2UserSizeScratch);
		memset(blitVa, 0, kG2UserSizeBlitDst);
		hwCleanDmaRange(blitVa, kG2UserSizeBlitDst);

		/* G2.2 Load & authenticate a640_zap via IOQcomSCM (PAS 13 -> LG G8X 0x99915000). */
		g2Rc = hwLoadZapShader(zapMdtBuf, zapMdtLen, zapB02Buf, zapB02Len,
		    zapLoadMemsz ? zapLoadMemsz : zapB02Len);
		if (g2Rc != kIOReturnSuccess) {
			SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=zap-load result=%d\n", g2Rc);
			goto g2_done;
		}

		/* G2.3 Register direct GIC SPI 300 (INTID 332), init A640 core regs, start SQE & PM4 Ring! */
		if (fIrqLock) {
			IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fIrqLock);
			fIrqCount = 0u;
			fLastIrqStatus = 0u;
			fLastCpIntStatus = 0u;
			fLastCpHwFault = 0u;
			IOSimpleLockUnlockEnableInterrupt(fIrqLock, saved);
		}
		g2Rc = hwRegisterGpuIrq();
		if (g2Rc != kIOReturnSuccess) {
			SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=spi300-reg result=%d\n", g2Rc);
			goto g2_done;
		}
		gpuIrqOn = true;

		initA640CoreRegs();

		IOQcomPm4Ring ring;
		ring.init((uint32_t *)ringVa, kA640CpRbDwords);
		hwCleanDmaRange(ringVa, kG2UserSizeRing);

		const uint64_t rptrIova    = (uint64_t)kG2UserVaScratch + kG2ScratchIdxRptr * 4u;
		const uint64_t memWrIova   = (uint64_t)kG2UserVaScratch + kG2ScratchIdxMemWrite * 4u;
		const uint64_t ccuTsIova   = (uint64_t)kG2UserVaScratch + kG2ScratchIdxCcuTs * 4u;
		const uint64_t fenceTsIova = (uint64_t)kG2UserVaScratch + kG2ScratchIdxFenceTs * 4u;
		volatile uint32_t *scratchWords = (volatile uint32_t *)scratchVa;

		hwWriteCore32(kA6xxCpRbRptrAddrLo,    (uint32_t)(rptrIova & 0xFFFFFFFFULL));
		hwWriteCore32(kA6xxCpRbRptrAddrHi,    (uint32_t)(rptrIova >> 32));
		hwWriteCore32(kA6xxCpRbCntl,          kA640CpRbCntlDefault);
		hwWriteCore32(kA6xxCpRbBase,          (uint32_t)(kG2UserVaRing & 0xFFFFFFFFULL));
		hwWriteCore32(kA6xxCpRbBaseHi,        0u);
		hwWriteCore32(kA6xxCpSqeInstrBaseLo,  (uint32_t)(kG2UserVaSqeFw & 0xFFFFFFFFULL));
		hwWriteCore32(kA6xxCpSqeInstrBaseHi,  0u);
		hwDmaBarrier();
		hwWriteCore32(kA6xxCpSqeCntl,         1u); /* Release SQE halt! */

		/* G2.4 Fence 1: CP_ME_INIT + CP_SET_SECURE_MODE(0) + CP_MEM_WRITE(0x600DC0DE) + SPI 300 IRQ! */
		ring.emitCpMeInit();
		ring.emitSetSecureMode(false);
		ring.emitWaitForIdle();
		ring.emitMemWrite32(memWrIova, kG2MemWriteMagic1);
		ring.emitWaitMemWrites();
		ring.emitEventWriteTs(kPm4EventCacheFlushTs, true, fenceTsIova, 1u);
		ring.emitWhereAmI(rptrIova);

		g2Rc = submitRingWptr(ring.wptr, ringVa, kG2UserSizeRing);
		if (g2Rc == kIOReturnSuccess) {
			g2Rc = hwWaitFenceIrq(&scratchWords[kG2ScratchIdxFenceTs], 1u, 500u);
		}
		hwInvalidateDmaRange(scratchVa, kG2UserSizeScratch);
		secvidAfter = hwReadCore32(kA6xxRbbmSecvidTrustCntl);
		memWrVal    = scratchWords[kG2ScratchIdxMemWrite];
		fenceVal    = scratchWords[kG2ScratchIdxFenceTs];
		if (g2Rc != kIOReturnSuccess || secvidAfter != 0u ||
		    memWrVal != kG2MemWriteMagic1 || fenceVal != 1u || fIrqCount == 0u) {
			if (g2Rc == kIOReturnSuccess) g2Rc = kIOReturnIOError;
			SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=cp-fence1 result=%d trust=%u mw=0x%08x f=%u irq=%u st=0x%x cpi=0x%x\n",
			    g2Rc, secvidAfter, memWrVal, fenceVal, fIrqCount, fLastIrqStatus, fLastCpIntStatus);
			goto g2_done;
		}
		SWEET_LOG_INFO("SWEET GPU: planID=G2 phase=cp-fence1 result=0 trust=%u mw=0x%08x f=%u irq=%u st=0x%x\n",
		    secvidAfter, memWrVal, fenceVal, fIrqCount, fLastIrqStatus);

		/* G2.5 Fence 2: Real Hardware 2D CP_BLIT Solid Fill (64x64 BGRA8888 = 0x78123456)! */
		ring.emitBlit2dSolidFillBgra8(kG2UserVaBlitDst,
		    kG2BlitWidth, kG2BlitHeight, kG2BlitPitchBytes,
		    kG2BlitColorR, kG2BlitColorG, kG2BlitColorB, kG2BlitColorA,
		    ccuTsIova, fenceTsIova, 2u);
		ring.emitWhereAmI(rptrIova);

		g2Rc = submitRingWptr(ring.wptr, ringVa, kG2UserSizeRing);
		if (g2Rc == kIOReturnSuccess) {
			g2Rc = hwWaitFenceIrq(&scratchWords[kG2ScratchIdxFenceTs], 2u, 500u);
		}
		hwInvalidateDmaRange(scratchVa, kG2UserSizeScratch);
		hwInvalidateDmaRange(blitVa, kG2UserSizeBlitDst);
		fenceVal = scratchWords[kG2ScratchIdxFenceTs];
		const uint32_t *px = (const uint32_t *)blitVa;
		const uint32_t totalPx = kG2BlitWidth * kG2BlitHeight;
		blitOkPx = 0u;
		blitFirstBad = 0u;
		for (uint32_t p = 0u; p < totalPx; ++p) {
			if (px[p] == kG2BlitExpectedPixel) {
				blitOkPx++;
			} else if (blitFirstBad == 0u) {
				blitFirstBad = px[p];
			}
		}
		if (g2Rc != kIOReturnSuccess || fenceVal != 2u || blitOkPx != totalPx) {
			if (g2Rc == kIOReturnSuccess) g2Rc = kIOReturnIOError;
			SWEET_LOG_ERROR("SWEET GPU: planID=G2 phase=blit-2d result=%d f=%u px=%u/%u bad=0x%08x irq=%u\n",
			    g2Rc, fenceVal, blitOkPx, totalPx, blitFirstBad, fIrqCount);
			goto g2_done;
		}
		SWEET_LOG_INFO("SWEET GPU: planID=G2 phase=blit-2d result=0 f=%u px=%u/%u sample=0x%08x irq=%u\n",
		    fenceVal, blitOkPx, totalPx, px[0], fIrqCount);

		/* G2.6 Hang Recovery Self-Test (verbatim kgsl_gmu.c gmu_suspend -> gmu_start):
		 *   1. Mask RBBM/GMU IRQs, release oob_gpu, CM3_SYSRESET=1 + GBIF halt + SW_RESET + GX collapse.
		 *   2. Unmap MMIO, teardown CB0 -> CB1, bypass skip-disable to collapse gpu_cx_gdsc (0x106c).
		 *   3. Cold power-on CX -> re-bind CB1 -> remap MMIO -> boot GMU (reload RSCC, keep AOSS PDC) ->
		 *      re-bind CB0 -> reload SQE -> CP_ME_INIT + CP_SET_SECURE_MODE(0) (no ZAP reload) -> Fence 3! */
		hwWriteCore32(kA6xxRbbmInt0Mask, 0u);
		hwWriteGmu32(kA6xxGmuGmu2HostIntrMask,    0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuAoHostInterruptMask, 0xFFFFFFFFu);
		if (oobHeld) {
			(void)setOobGpu(false, hfiVer);
			oobHeld = false;
		}
		g2Rc = haltGbifAndResetCore();
		gmuRunning = false;
		gmuHfiReady = false;
		if (g2Rc == kIOReturnSuccess) {
			uint32_t preGfsr = 0u, preCb1Fsr = 0u, preCb0Fsr = 0u;
			hwUnmapG1Mmio();
			mmioOn = false;
			hwTeardownUserSmmu(&preCb0Fsr);
			userSmmuOn = false;
			hwTeardownGmuSmmu(&preGfsr, &preCb1Fsr);
			smmuOn = false;
			smmuGfsr      |= preGfsr;
			smmuCbFsr     |= (preCb1Fsr & 0xC00001FEu);
			smmuUserCbFsr |= (preCb0Fsr & 0xC00001FEu);

			g2Rc = hwPowerOffCxForRecovery();
			fRsccSleepDone = false;
			cxOn = false;
		}
		if (g2Rc == kIOReturnSuccess) {
			g2Rc = hwPowerCx(true);
			if (g2Rc == kIOReturnSuccess) cxOn = true;
		}
		if (g2Rc == kIOReturnSuccess) {
			g2Rc = hwSetupGmuSmmu(&persistVa, &icacheVa, &dcacheVa, &hfiVa, &logVa);
			if (g2Rc == kIOReturnSuccess) smmuOn = true;
		}
		if (g2Rc == kIOReturnSuccess) {
			g2Rc = hwMapG1Mmio();
			if (g2Rc == kIOReturnSuccess) mmioOn = true;
		}
		if (g2Rc == kIOReturnSuccess) {
			uint32_t recInit = 0u, recHfi = 0u, recFw = 0u, recGx = 0u, recRpmh = 0u;
			g2Rc = bootGmuAndPowerGx(gmuFwBuf, gmuFwLen, icacheVa, dcacheVa, hfiVa,
			    perfCmd, (uint32_t)(sizeof(*perfCmd) >> 2),
			    bwCmd, (uint32_t)(sizeof(*bwCmd) >> 2),
			    chipId, &oobHeld, &gmuRunning, &gmuHfiReady,
			    &recInit, &recHfi, &recFw, &recGx, &recRpmh);
		}
		if (g2Rc == kIOReturnSuccess) {
			g2Rc = hwSetupUserSmmu(&sqeVa, &ringVa, &scratchVa, &blitVa);
			if (g2Rc == kIOReturnSuccess) userSmmuOn = true;
		}
		if (g2Rc == kIOReturnSuccess) {
			memset(sqeVa, 0, kG2UserSizeSqeFw);
			memcpy(sqeVa, sqeFwBuf + 4u, sqeFwLen - 4u);
			hwCleanDmaRange(sqeVa, kG2UserSizeSqeFw);
			memset(scratchVa, 0, kG2UserSizeScratch);
			hwCleanDmaRange(scratchVa, kG2UserSizeScratch);
			scratchWords = (volatile uint32_t *)scratchVa;

			initA640CoreRegs();
			ring.init((uint32_t *)ringVa, kA640CpRbDwords);
			hwCleanDmaRange(ringVa, kG2UserSizeRing);

			hwWriteCore32(kA6xxCpRbRptrAddrLo,    (uint32_t)(rptrIova & 0xFFFFFFFFULL));
			hwWriteCore32(kA6xxCpRbRptrAddrHi,    (uint32_t)(rptrIova >> 32));
			hwWriteCore32(kA6xxCpRbCntl,          kA640CpRbCntlDefault);
			hwWriteCore32(kA6xxCpRbBase,          (uint32_t)(kG2UserVaRing & 0xFFFFFFFFULL));
			hwWriteCore32(kA6xxCpRbBaseHi,        0u);
			hwWriteCore32(kA6xxCpSqeInstrBaseLo,  (uint32_t)(kG2UserVaSqeFw & 0xFFFFFFFFULL));
			hwWriteCore32(kA6xxCpSqeInstrBaseHi,  0u);
			hwDmaBarrier();
			hwWriteCore32(kA6xxCpSqeCntl,         1u);

			ring.emitCpMeInit();
			ring.emitSetSecureMode(false);
			ring.emitWaitForIdle();
			ring.emitMemWrite32(memWrIova, kG2MemWriteMagicRecover);
			ring.emitWaitMemWrites();
			ring.emitEventWriteTs(kPm4EventCacheFlushTs, true, fenceTsIova, 3u);
			ring.emitWhereAmI(rptrIova);

			g2Rc = submitRingWptr(ring.wptr, ringVa, kG2UserSizeRing);
			if (g2Rc == kIOReturnSuccess) {
				g2Rc = hwWaitFenceIrq(&scratchWords[kG2ScratchIdxFenceTs], 3u, 500u);
			}
			hwInvalidateDmaRange(scratchVa, kG2UserSizeScratch);
			recoverMagic = scratchWords[kG2ScratchIdxMemWrite];
			fenceVal     = scratchWords[kG2ScratchIdxFenceTs];
			recoverOk    = (g2Rc == kIOReturnSuccess) && (recoverMagic == kG2MemWriteMagicRecover) && (fenceVal == 3u);
		}
		SWEET_LOG_INFO("SWEET GPU: planID=G2 phase=hang-recover result=%d magic=0x%08x f=%u irq=%u\n",
		    recoverOk ? 0 : (int)(g2Rc == kIOReturnSuccess ? kIOReturnIOError : g2Rc),
		    recoverMagic, fenceVal, fIrqCount);
		if (!recoverOk && g2Rc == kIOReturnSuccess) g2Rc = kIOReturnIOError;
	}

g2_done:
cleanup:
	/* 12. Clean symmetric teardown (SPI 300 -> HFI_PREPARE_SLUMBER -> RSCC -> CB0 -> CB1 -> GPUCC). */
	if (mmioOn) {
		hwWriteCore32(kA6xxRbbmInt0Mask, 0u);
		hwWriteCore32(kA6xxRbbmIntClearCmd, 0xFFFFFFFFu);
	}
	if (gpuIrqOn) {
		hwUnregisterGpuIrq();
		gpuIrqOn = false;
	}
	if (oobHeld) {
		(void)setOobGpu(false, hfiVer);
		oobHeld = false;
	}
	if (gmuRunning && mmioOn) {
		if (gmuHfiReady && hfiVa) {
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
		gmuHfiReady = false;
	}
	if (mmioOn) {
		hwUnmapG1Mmio();
		mmioOn = false;
	}
	if (userSmmuOn) {
		uint32_t finalCb0Fsr = 0u;
		hwTeardownUserSmmu(&finalCb0Fsr);
		smmuUserCbFsr = (smmuUserCbFsr & 0xC00001FEu) | finalCb0Fsr;
		userSmmuOn = false;
	}
	if (smmuOn) {
		uint32_t finalGfsr = 0u, finalCb1Fsr = 0u;
		hwTeardownGmuSmmu(&finalGfsr, &finalCb1Fsr);
		smmuGfsr  |= finalGfsr;
		smmuCbFsr  = (smmuCbFsr & 0xC00001FEu) | finalCb1Fsr;
		smmuOn = false;
	}
	if (cxOn) {
		(void)hwPowerCx(false);
		cxOn = false;
	}

	IOFreeData(gmuFwBuf, kIOQcomGpuMaxFwBytes);
	if (sqeFwBuf)  IOFreeData(sqeFwBuf,  kIOQcomGpuMaxFwBytes);
	if (zapMdtBuf) IOFreeData(zapMdtBuf, kIOQcomGpuMaxFwBytes / 2u);
	if (zapB02Buf) IOFreeData(zapB02Buf, kIOQcomGpuMaxFwBytes / 2u);
	IOFreeData(perfCmd, sizeof(IOQcomHfiDcvsTableCmd));
	IOFreeData(bwCmd, sizeof(IOQcomHfiBwTableCmd));

	/* QSMMU-500 sets CB_FSR bit 10 (0x400 = FORMAT) on clean AArch64 CBs;
	 * mask against ARM SMMU FSR_FAULT (0xC00001FE: MULTI|SS|UUT|ASF|TLBLKF|TLBMCF|EF|PF|TF|AFF). */
	bool g1Passed = (rc == kIOReturnSuccess) && (smmuGfsr == 0u) && ((smmuCbFsr & 0xC00001FEu) == 0u);
	bool g2Passed = runG2 && g1Passed && (g2Rc == kIOReturnSuccess) && ((smmuUserCbFsr & 0xC00001FEu) == 0u);

	IOLockLock(fLock);
	fG1Done            = true;
	fG1Ok              = g1Passed;
	fGmuInitResult     = initRes;
	fHfiVersion        = hfiVer;
	fGmuFwVersion      = gmuFwVer;
	fGxPwrClkStatus    = gxPwr;
	fRpmhPowerState    = rpmhSt;
	fRbbmStatus        = rbbmSt;
	fRbbmStatus3       = rbbmSt3;
	fRbbmInt0          = rbbmInt0;
	fSleepGxPwrClk     = sleepGx;
	fSmmuGfsr          = smmuGfsr;
	fSmmuCbFsr         = smmuCbFsr;
	if (runG2) {
		fG2Done            = true;
		fG2Ok              = g2Passed;
		fSecvidTrustAfter  = secvidAfter;
		fG2IrqCount        = fIrqCount;
		fG2LastIrqStatus   = fLastIrqStatus;
		fG2MemWriteReadback= memWrVal;
		fG2FenceReadback   = fenceVal;
		fG2BlitPixelsOk    = blitOkPx;
		fG2BlitFirstBad    = blitFirstBad;
		fG2RecoverOk       = recoverOk;
		fG2RecoverMagic    = recoverMagic;
		fSmmuUserCbFsr     = smmuUserCbFsr;
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET GPU: planID=G1 phase=g1-ready result=%d chip=0x%08x fw=0x%08x fsr=0x%x/0x%x slp=0x%x\n",
	    g1Passed ? 0 : (int)(rc == kIOReturnSuccess ? kIOReturnIOError : rc),
	    chipId, gmuFwVer, smmuGfsr, smmuCbFsr, sleepGx);
	if (runG2) {
		SWEET_LOG_INFO("SWEET GPU: planID=G2 phase=g2-ready result=%d zap=%u trust=%u px=%u rec=%u cb0=0x%x irq=%u\n",
		    g2Passed ? 0 : (int)(g2Rc != kIOReturnSuccess ? g2Rc : kIOReturnIOError),
		    fZapLoaded ? 1u : 0u, secvidAfter, blitOkPx, recoverOk ? 1u : 0u, smmuUserCbFsr, fIrqCount);
	}
	bool overall = runG2 ? g2Passed : g1Passed;
	IOReturn errRc = (rc != kIOReturnSuccess) ? rc : ((runG2 && g2Rc != kIOReturnSuccess) ? g2Rc : kIOReturnIOError);
	return overall ? kIOReturnSuccess : errRc;
}

/* ============================================================================
 * G3: Refcounted Runtime, Scatter-Gather CB0 SMMU Mapping, Async IB1 Submit,
 *     SPI 300 IRQ Fence Wait, Hang Recovery & HakiosGPU/IOAcceleratorES
 * ============================================================================ */

bool
IOQcomAdreno640::surfaceWaitTrampoline(void *ctx, uint32_t fence, uint32_t timeoutMs)
{
	IOQcomAdreno640 *self = (IOQcomAdreno640 *)ctx;
	if (!self || fence == 0u) return true;
	return self->waitFence(fence, timeoutMs) == kIOReturnSuccess;
}

void
IOQcomAdreno640::hwUnprogramUserSmmuKeepDomain(uint32_t *userCbFsrOut)
{
	if (userCbFsrOut) *userCbFsrOut = 0u;
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGpuSmmu || (!fUserSmmuActive && !fUserDomain.isInitialized())) return;
	if (userCbFsrOut && fUserCbToken != 0ULL) {
		IOQcomSmmuCbFaultStatus cf;
		memset(&cf, 0, sizeof(cf));
		if (fGpuSmmu->queryContextFault(fUserCb, &cf) == kIOReturnSuccess) {
			*userCbFsrOut = cf.fsr;
		}
	}
	if (fUserSmrToken != 0ULL) {
		(void)fGpuSmmu->unprogramSmr(fUserSmr, fUserSmrToken);
		(void)fGpuSmmu->releaseSmr(fUserSmr, fUserSmrToken);
		fUserSmrToken = 0ULL;
	}
	if (fUserCbToken != 0ULL) {
		(void)fGpuSmmu->unprogramContextBank(fUserCb, fUserCbToken);
		(void)fGpuSmmu->releaseContextBank(fUserCb, fUserCbToken);
		fUserCbToken = 0ULL;
	}
	fUserSmmuActive = false;
#endif
}

IOReturn
IOQcomAdreno640::hwReprogramUserSmmu(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fGpuSmmu || !fUserDomain.isInitialized()) return kIOReturnNotReady;
	if (fUserSmmuActive) return kIOReturnSuccess;

	fUserCb = kIOQcomGpuCbGfx3dUser;
	IOReturn rc = fGpuSmmu->allocateSpecificContextBank(fUserCb, "gfx3d_user", &fUserCbToken);
	if (rc != kIOReturnSuccess) {
		rc = fGpuSmmu->allocateContextBank("gfx3d_user", &fUserCb, &fUserCbToken);
	}
	if (rc != kIOReturnSuccess) return rc;

	IOQcomIommuContextRegs regs;
	memset(&regs, 0, sizeof(regs));
	rc = fUserDomain.buildContextRegs(&regs);
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->programContextBank(fUserCb, fUserCbToken, regs);
	}
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->allocateSmr(fSidUser, fMaskUser, fUserCb, fUserCbToken,
		    "gfx3d_user", &fUserSmr, &fUserSmrToken);
	}
	if (rc == kIOReturnSuccess) {
		rc = fGpuSmmu->programSmr(fUserSmr, fUserSmrToken);
	}
	if (rc != kIOReturnSuccess) {
		fUserSmmuActive = true;
		hwUnprogramUserSmmuKeepDomain(NULL);
		return rc;
	}
	fUserSmmuActive = true;
	return kIOReturnSuccess;
#else
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomAdreno640::ensureRuntimeFirmwareLocked(void)
{
	if (fRtGmuFwBuf && fRtSqeFwBuf && fRtPerfCmd && fRtBwCmd) {
		return kIOReturnSuccess;
	}
	if (!fRtGmuFwBuf)  fRtGmuFwBuf  = (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes);
	if (!fRtSqeFwBuf)  fRtSqeFwBuf  = (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes);
	if (!fRtZapMdtBuf) fRtZapMdtBuf = (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes / 2u);
	if (!fRtZapB02Buf) fRtZapB02Buf = (uint8_t *)IOMallocData(kIOQcomGpuMaxFwBytes / 2u);
	if (!fRtPerfCmd)   fRtPerfCmd   = IOMallocData(sizeof(IOQcomHfiDcvsTableCmd));
	if (!fRtBwCmd)     fRtBwCmd     = IOMallocData(sizeof(IOQcomHfiBwTableCmd));
	if (!fRtGmuFwBuf || !fRtSqeFwBuf || !fRtZapMdtBuf || !fRtZapB02Buf || !fRtPerfCmd || !fRtBwCmd) {
		return kIOReturnNoMemory;
	}

	IOLockLock(fLock);
	uint32_t speedBin = fSpeedBin;
	IOQcomAdrenoArcInfo arcGfx = fArcGfx;
	IOQcomAdrenoArcInfo arcCx  = fArcCx;
	IOQcomAdrenoArcInfo arcMx  = fArcMx;
	IOQcomAdrenoBcmInfo ddrBcms[3]  = { fBcm[0], fBcm[1], fBcm[2] };
	IOQcomAdrenoBcmInfo cnocBcms[3] = { fCnocBcm[0], fCnocBcm[1], fCnocBcm[2] };
	IOLockUnlock(fLock);

	IOReturn rc = hwReadVendorFirmware(kFwPathGmu, fRtGmuFwBuf, kIOQcomGpuMaxFwBytes, &fRtGmuFwLen);
	if (rc == kIOReturnSuccess) {
		rc = hwReadVendorFirmware(kFwPathSqe, fRtSqeFwBuf, kIOQcomGpuMaxFwBytes, &fRtSqeFwLen);
		if (rc == kIOReturnSuccess && (fRtSqeFwLen <= 4u || (fRtSqeFwLen - 4u) > kG2UserSizeSqeFw)) {
			rc = kIOReturnInvalid;
		}
	}
	if (rc == kIOReturnSuccess && !fZapLoaded) {
		rc = hwReadVendorFirmware(kFwPathZapMdt, fRtZapMdtBuf, kIOQcomGpuMaxFwBytes / 2u, &fRtZapMdtLen);
		if (rc == kIOReturnSuccess) {
			rc = hwReadVendorFirmware(kFwPathZapB02, fRtZapB02Buf, kIOQcomGpuMaxFwBytes / 2u, &fRtZapB02Len);
		}
	}
	if (rc == kIOReturnSuccess &&
	    !ioQcomGmuBuildPerfTable(arcGfx, arcCx, arcMx, speedBin, (IOQcomHfiDcvsTableCmd *)fRtPerfCmd)) {
		rc = kIOReturnBadArgument;
	}
	if (rc == kIOReturnSuccess &&
	    !ioQcomGmuBuildBwTable(ddrBcms, cnocBcms, (IOQcomHfiBwTableCmd *)fRtBwCmd)) {
		rc = kIOReturnBadArgument;
	}
	return rc;
}

IOReturn
IOQcomAdreno640::bringUpRuntimeHardwareLocked(bool isRecovery, bool isSlumberWake)
{
	IOReturn rc = ensureRuntimeFirmwareLocked();
	if (rc != kIOReturnSuccess) return rc;

	void *persistVa = NULL, *logVa = NULL, *blitVa = NULL;
	uint32_t initRes = 0u, gmuFwVer = 0u, gxPwr = 0u, rpmhSt = 0u;

	rc = hwPowerCx(true);
	if (rc != kIOReturnSuccess) return rc;
	fRtCxOn = true;

	rc = hwSetupGmuSmmu(&persistVa, &fRtIcacheVa, &fRtDcacheVa, &fRtHfiVa, &logVa);
	if (rc != kIOReturnSuccess || !fRtIcacheVa || !fRtDcacheVa || !fRtHfiVa) {
		if (rc == kIOReturnSuccess) rc = kIOReturnNoMemory;
		tearDownRuntimeHardwareLocked(isRecovery, false);
		return rc;
	}
	fRtSmmuOn = true;

	rc = hwMapG1Mmio();
	if (rc != kIOReturnSuccess) {
		tearDownRuntimeHardwareLocked(isRecovery, false);
		return rc;
	}
	fRtMmioOn = true;

	rc = bootGmuAndPowerGx(fRtGmuFwBuf, fRtGmuFwLen, fRtIcacheVa, fRtDcacheVa, fRtHfiVa,
	    fRtPerfCmd, (uint32_t)(sizeof(IOQcomHfiDcvsTableCmd) >> 2),
	    fRtBwCmd, (uint32_t)(sizeof(IOQcomHfiBwTableCmd) >> 2),
	    fChipId, &fRtOobHeld, &fRtGmuRunning, &fRtGmuHfiReady,
	    &initRes, &fRtHfiVer, &gmuFwVer, &gxPwr, &rpmhSt);
	if (rc != kIOReturnSuccess) {
		tearDownRuntimeHardwareLocked(isRecovery, false);
		return rc;
	}

	if (fMapLock) IOLockLock(fMapLock);
	if (isRecovery) {
		rc = hwReprogramUserSmmu();
	} else {
		rc = hwSetupUserSmmu(&fRtSqeVa, &fRtRingVa, &fRtScratchVa, &blitVa);
	}
	if (fMapLock) IOLockUnlock(fMapLock);
	if (rc != kIOReturnSuccess || !fRtSqeVa || !fRtRingVa || !fRtScratchVa) {
		if (rc == kIOReturnSuccess) rc = kIOReturnNoMemory;
		tearDownRuntimeHardwareLocked(isRecovery, false);
		return rc;
	}
	fRtUserSmmuOn = true;

	if (!isRecovery) {
		memset(fRtSqeVa, 0, kG2UserSizeSqeFw);
		memcpy(fRtSqeVa, fRtSqeFwBuf + 4u, fRtSqeFwLen - 4u);
		hwCleanDmaRange(fRtSqeVa, kG2UserSizeSqeFw);
		memset(fRtScratchVa, 0, kG2UserSizeScratch);
		hwCleanDmaRange(fRtScratchVa, kG2UserSizeScratch);
	}

	if (!fZapLoaded) {
		uint32_t zapMem = fZap.loadMemsz ? fZap.loadMemsz : fRtZapB02Len;
		rc = hwLoadZapShader(fRtZapMdtBuf, fRtZapMdtLen, fRtZapB02Buf, fRtZapB02Len, zapMem);
		if (rc != kIOReturnSuccess) {
			tearDownRuntimeHardwareLocked(isRecovery, false);
			return rc;
		}
	}

	if (!fRtGpuIrqOn) {
		rc = hwRegisterGpuIrq();
		if (rc != kIOReturnSuccess) {
			tearDownRuntimeHardwareLocked(isRecovery, false);
			return rc;
		}
		fRtGpuIrqOn = true;
	}

	initA640CoreRegs();

	IOQcomPm4Ring ring;
	ring.init((uint32_t *)fRtRingVa, kA640CpRbDwords);
	hwCleanDmaRange(fRtRingVa, kG2UserSizeRing);

	const uint64_t rptrIova    = (uint64_t)kG2UserVaScratch + kG2ScratchIdxRptr * 4u;
	const uint64_t fenceTsIova = (uint64_t)kG2UserVaScratch + kG2ScratchIdxFenceTs * 4u;
	volatile uint32_t *scr     = (volatile uint32_t *)fRtScratchVa;
	scr[kG2ScratchIdxRptr]     = 0u;
	hwCleanDmaRange(fRtScratchVa, kG2UserSizeScratch);

	hwWriteCore32(kA6xxCpRbRptrAddrLo,    (uint32_t)(rptrIova & 0xFFFFFFFFULL));
	hwWriteCore32(kA6xxCpRbRptrAddrHi,    (uint32_t)(rptrIova >> 32));
	hwWriteCore32(kA6xxCpRbCntl,          kA640CpRbCntlDefault);
	hwWriteCore32(kA6xxCpRbBase,          (uint32_t)(kG2UserVaRing & 0xFFFFFFFFULL));
	hwWriteCore32(kA6xxCpRbBaseHi,        0u);
	hwWriteCore32(kA6xxCpSqeInstrBaseLo,  (uint32_t)(kG2UserVaSqeFw & 0xFFFFFFFFULL));
	hwWriteCore32(kA6xxCpSqeInstrBaseHi,  0u);
	hwDmaBarrier();
	hwWriteCore32(kA6xxCpSqeCntl,         1u);

	/*
	 * For hang recovery (isRecovery && !isSlumberWake), reuse the stuck fence
	 * (which HW never wrote). For fresh boot OR clean slumber wake (where
	 * scratch already holds fRtLastSubmittedFence), allocate a fresh initFence
	 * so hwWaitFenceIrq genuinely waits for post-wake CP_ME_INIT + SET_SECURE_MODE.
	 */
	uint32_t initFence = (isRecovery && !isSlumberWake)
	    ? __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE)
	    : fRtNextFence++;
	if (fRtNextFence == 0u) fRtNextFence = 1u;
	if (initFence == 0u) {
		initFence = fRtNextFence++;
		if (fRtNextFence == 0u) fRtNextFence = 1u;
	}

	ring.emitCpMeInit();
	ring.emitSetSecureMode(false);
	ring.emitWaitForIdle();
	ring.emitEventWriteTs(kPm4EventCacheFlushTs, true, fenceTsIova, initFence);
	ring.emitWhereAmI(rptrIova);

	fRtRingWptr = ring.wptr;
	if (!isRecovery || isSlumberWake) {
		__atomic_store_n(&fRtLastSubmittedFence, initFence, __ATOMIC_RELEASE);
	}
	rc = submitRingWptr(fRtRingWptr, fRtRingVa, kG2UserSizeRing);
	if (rc == kIOReturnSuccess) {
		rc = hwWaitFenceIrq(&scr[kG2ScratchIdxFenceTs], initFence, 500u);
	}
	if (rc != kIOReturnSuccess || hwReadCore32(kA6xxRbbmSecvidTrustCntl) != 0u) {
		if (rc == kIOReturnSuccess) rc = kIOReturnIOError;
		tearDownRuntimeHardwareLocked(isRecovery, false);
		return rc;
	}

	__atomic_store_n(&fRtCompletedFloor, initFence, __ATOMIC_RELEASE);
	fRuntimeOnline = true;
	if (fMapLock) IOLockLock(fMapLock);
	fMapDomainReady = true;
	if (fMapLock) IOLockUnlock(fMapLock);
	ioQcomAdrenoDvfsInit(&fDvfs, fSpeedBin, nowMs());
	armDvfsTimerLocked(kGmuDvfsTickMs);
	return kIOReturnSuccess;
}

void
IOQcomAdreno640::tearDownRuntimeHardwareLocked(bool preserveUserDomain, bool cleanSlumber)
{
	uint32_t ack[16];
	fRuntimeOnline = false;
	cancelDvfsTimerLocked();

	if (fRtMmioOn) {
		hwWriteCore32(kA6xxRbbmInt0Mask, 0u);
		hwWriteCore32(kA6xxRbbmIntClearCmd, 0xFFFFFFFFu);
	}
	if (fRtGpuIrqOn && !preserveUserDomain) {
		hwUnregisterGpuIrq();
		fRtGpuIrqOn = false;
	}
	if (fRtOobHeld) {
		(void)setOobGpu(false, fRtHfiVer);
		fRtOobHeld = false;
	}
	const bool doCleanGmuSleep = (!preserveUserDomain || cleanSlumber);
	if (fRtGmuRunning && fRtMmioOn) {
		if (fRtGmuHfiReady && fRtHfiVa && doCleanGmuSleep) {
			hwWriteGmu32(kA6xxGmuCxPowerCounterEnable, 0u);
			IOQcomHfiPrepSlumberCmd sl;
			sl.hdr  = ioQcomHfiMakeHdr(kH2fMsgPrepSlumber, (uint32_t)sizeof(sl), kHfiMsgTypeCmd, 0u);
			sl.bw   = kGmuDefaultBwIdxBin0;
			sl.freq = kGmuDefaultFreqIdxBin0;
			(void)sendHfiSync(fRtHfiVa, (uint32_t *)&sl, (uint32_t)(sizeof(sl) >> 2), ack);
			hwWriteGmu32(kA6xxGmuAoAhbFenceCtrl, 0u);
			(void)pollGmuRegMask(kA6xxGmuAoGpuCxBusyStatus, kGmuCxBusyIgnAhb, 0u, 100000u);
		}
		hwWriteGmu32(kA6xxGmuGmu2HostIntrMask,    0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuAoHostInterruptMask, 0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuGmu2HostIntrClr,     0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuAoHostInterruptClr,  0xFFFFFFFFu);
		if (doCleanGmuSleep) {
			(void)rsccPowerOffGpu();
		}
		fRtGmuRunning  = false;
		fRtGmuHfiReady = false;
	}
	if (fRtMmioOn) {
		hwUnmapG1Mmio();
		fRtMmioOn = false;
	}
	if (fRtUserSmmuOn) {
		if (fMapLock) IOLockLock(fMapLock);
		if (preserveUserDomain) {
			hwUnprogramUserSmmuKeepDomain(NULL);
		} else {
			fMapDomainReady = false;
			hwTeardownUserSmmu(NULL);
			fRtSqeVa     = NULL;
			fRtRingVa    = NULL;
			fRtScratchVa = NULL;
		}
		if (fMapLock) IOLockUnlock(fMapLock);
		fRtUserSmmuOn = false;
	} else if (!preserveUserDomain) {
		if (fMapLock) IOLockLock(fMapLock);
		fMapDomainReady = false;
		if (fMapLock) IOLockUnlock(fMapLock);
	}
	if (fRtSmmuOn) {
		hwTeardownGmuSmmu(NULL, NULL);
		fRtHfiVa    = NULL;
		fRtIcacheVa = NULL;
		fRtDcacheVa = NULL;
		fRtSmmuOn   = false;
	}
	if (fRtCxOn) {
		if (preserveUserDomain && !cleanSlumber) {
			(void)hwPowerOffCxForRecovery();
			fRsccSleepDone = false;
		} else {
			(void)hwPowerCx(false);
		}
		fRtCxOn = false;
	}
}

IOReturn
IOQcomAdreno640::recoverFromHangLocked(void)
{
	__atomic_fetch_add(&fRtFaultCount, 1ULL, __ATOMIC_RELAXED);
	uint32_t stuckFence = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
	SWEET_LOG_WARN("SWEET GPU: planID=G3 phase=hang-recover-start faults=%llu fence=%u\n",
	    (unsigned long long)__atomic_load_n(&fRtFaultCount, __ATOMIC_RELAXED), stuckFence);

	if (fRtMmioOn) {
		hwWriteCore32(kA6xxRbbmInt0Mask, 0u);
		hwWriteGmu32(kA6xxGmuGmu2HostIntrMask,    0xFFFFFFFFu);
		hwWriteGmu32(kA6xxGmuAoHostInterruptMask, 0xFFFFFFFFu);
	}
	if (fRtOobHeld) {
		(void)setOobGpu(false, fRtHfiVer);
		fRtOobHeld = false;
	}
	(void)haltGbifAndResetCore();
	fRtGmuRunning  = false;
	fRtGmuHfiReady = false;

	tearDownRuntimeHardwareLocked(true, false);
	IOReturn rc = bringUpRuntimeHardwareLocked(true, false);

	/* Always advance floor & wake waiters so no client blocks forever even if recovery fails. */
	__atomic_store_n(&fRtCompletedFloor, stuckFence, __ATOMIC_RELEASE);
#if !defined(SWEET_GPU_HOST_TEST)
	thread_wakeup((event_t)&fFenceWaitChan);
#endif
	SWEET_LOG_INFO("SWEET GPU: planID=G3 phase=hang-recover-done result=%d faults=%llu fence=%u\n",
	    rc, (unsigned long long)__atomic_load_n(&fRtFaultCount, __ATOMIC_RELAXED), stuckFence);
	return rc;
}

/* ============================================================================
 * G6: Display Sleep GMU Slumber + Load-Aware OPP DVFS (257-585 MHz)
 * ============================================================================ */

uint64_t
IOQcomAdreno640::nowMs(void) const
{
#if !defined(SWEET_GPU_HOST_TEST)
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
#else
	return fHostNowMs;
#endif
}

void
IOQcomAdreno640::armDvfsTimerLocked(uint32_t delayMs)
{
	if (!fDvfsCall || fStopping) return;
#if !defined(SWEET_GPU_HOST_TEST)
	uint64_t dl = 0ULL;
	clock_interval_to_deadline(delayMs, kMillisecondScale, &dl);
	retain();
	if (thread_call_enter_delayed(fDvfsCall, dl)) {
		release(); /* Already pending; deadline updated */
	}
#else
	(void)delayMs;
#endif
	fDvfsTimerArmed = true;
}

void
IOQcomAdreno640::cancelDvfsTimerLocked(void)
{
	fDvfsTimerArmed = false;
	if (fDvfsCall) {
		if (thread_call_cancel(fDvfsCall)) {
			release();
		}
	}
}

IOReturn
IOQcomAdreno640::setDvfsLevelLocked(uint32_t freqIdx, uint32_t bwIdx)
{
	if (!fRuntimeOnline || !fRtGmuHfiReady || !fRtHfiVa || !fRtMmioOn) {
		return kIOReturnNotReady;
	}
	IOQcomHfiGxBwPerfVoteCmd vcmd;
	uint32_t ack[16];
	vcmd.hdr     = ioQcomHfiMakeHdr(kH2fMsgGxBwPerfVote, (uint32_t)sizeof(vcmd), kHfiMsgTypeCmd, 0u);
	vcmd.ackType = kHfiDcvsAckBlock;
	vcmd.freq    = freqIdx;
	vcmd.bw      = bwIdx;
	IOReturn rc = sendHfiSync(fRtHfiVa, (uint32_t *)&vcmd, (uint32_t)(sizeof(vcmd) >> 2), ack);
	if (rc == kIOReturnSuccess) {
		uint64_t t = nowMs();
		if (fDvfs.transitions <= 8u || (t >= fDvfsLastLogMs + 5000ULL)) {
			fDvfsLastLogMs = t;
			IOQcomAdrenoDvfsLevel lvl = ioQcomAdrenoDvfsLevelForTier(fDvfs.currentTier, fDvfs.maxFreqIdx);
			SWEET_LOG_INFO("SWEET GPU DVFS: planID=G6 opp=%u mhz=%u bw=%u tx=%llu up=%llu dn=%llu\n",
			    freqIdx, lvl.freqMhz, bwIdx,
			    (unsigned long long)fDvfs.transitions,
			    (unsigned long long)fDvfs.rampUps,
			    (unsigned long long)fDvfs.stepDowns);
		}
	}
	return rc;
}

void
IOQcomAdreno640::dvfsOnSubmitLocked(void)
{
	uint32_t newFreq = 0u, newBw = 0u;
	uint64_t t = nowMs();
	if (ioQcomAdrenoDvfsOnSubmit(&fDvfs, t, &newFreq, &newBw)) {
		(void)setDvfsLevelLocked(newFreq, newBw);
	}
	if (fDvfs.currentTier > kGmuDvfsTierLow && !fDvfsTimerArmed) {
		armDvfsTimerLocked(kGmuDvfsTickMs);
	}
}

void
IOQcomAdreno640::dvfsWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomAdreno640 *self = (IOQcomAdreno640 *)p0;
	if (!self) return;
	self->handleDvfsTick();
	self->release();
}

void
IOQcomAdreno640::handleDvfsTick(void)
{
	if (!fRuntimeLock) return;
	IOLockLock(fRuntimeLock);
	fDvfsTimerArmed = false;
	if (!fRuntimeOnline || fRtSlumber || fStopping) {
		IOLockUnlock(fRuntimeLock);
		return;
	}
	uint32_t lastF = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
	bool busy = (lastF != 0u && !isFenceDone(lastF));
	uint32_t newFreq = 0u, newBw = 0u;
	if (ioQcomAdrenoDvfsOnTick(&fDvfs, nowMs(), busy, &newFreq, &newBw)) {
		(void)setDvfsLevelLocked(newFreq, newBw);
	}
	if (fDvfs.currentTier > kGmuDvfsTierLow) {
		uint32_t nextMs = (fDvfs.currentTier == kGmuDvfsTierMid)
		    ? (kGmuDvfsDownToLowMs - kGmuDvfsDownToMidMs)
		    : kGmuDvfsTickMs;
		armDvfsTimerLocked(nextMs);
	} else if (__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE)) {
		/* Background submit woke GPU while display is still asleep; re-enter slumber once idle. */
		(void)enterSlumberLocked();
	}
	IOLockUnlock(fRuntimeLock);
}

IOReturn
IOQcomAdreno640::enterSlumberLocked(void)
{
	if (!fRuntimeOnline || fRtSlumber || fStopping) return kIOReturnSuccess;

	uint32_t lastF = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
	if (lastF != 0u && !isFenceDone(lastF)) {
		IOLockUnlock(fRuntimeLock);
		(void)waitFence(lastF, 500u);
		IOLockLock(fRuntimeLock);
		if (!__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) ||
		    !fRuntimeOnline || fRtSlumber || fStopping) {
			return kIOReturnSuccess;
		}
		lastF = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
		if (lastF != 0u && !isFenceDone(lastF)) {
			SWEET_LOG_WARN("SWEET GPU PM: planID=G6 phase=slumber-busy fence=%u\n", lastF);
			return kIOReturnBusy;
		}
	}

	if (lastF != 0u) {
		__atomic_store_n(&fRtCompletedFloor, lastF, __ATOMIC_RELEASE);
	}
	tearDownRuntimeHardwareLocked(true /* preserveUserDomain */, true /* cleanSlumber */);
	fRtSlumber = true;
	fSlumberCount++;
	SWEET_LOG_INFO("SWEET GPU PM: planID=G6 phase=slumber result=0 count=%llu fence=%u\n",
	    (unsigned long long)fSlumberCount, lastF);
	return kIOReturnSuccess;
}

IOReturn
IOQcomAdreno640::exitSlumberLocked(void)
{
	if (!fRtSlumber) return kIOReturnSuccess;
	if (fRuntimeUsers == 0u || fStopping) {
		fRtSlumber = false;
		return kIOReturnSuccess;
	}
	IOReturn rc = bringUpRuntimeHardwareLocked(true /* preserveUserDomain */, true /* isSlumberWake */);
	if (rc == kIOReturnSuccess) {
		fRtSlumber = false;
		fWakeCount++;
		uint32_t curF = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
		SWEET_LOG_INFO("SWEET GPU PM: planID=G6 phase=wake result=0 count=%llu fence=%u\n",
		    (unsigned long long)fWakeCount, curF);
	} else {
		SWEET_LOG_ERROR("SWEET GPU PM: planID=G6 phase=wake result=%d count=%llu\n",
		    rc, (unsigned long long)fWakeCount);
	}
	return rc;
}

IOReturn
IOQcomAdreno640::enterSlumber(void)
{
	if (!fRuntimeLock) return kIOReturnNotReady;
	__atomic_store_n(&fDisplaySleeping, true, __ATOMIC_RELEASE);
	IOLockLock(fRuntimeLock);
	IOReturn rc = enterSlumberLocked();
	IOLockUnlock(fRuntimeLock);
	return rc;
}

IOReturn
IOQcomAdreno640::exitSlumber(void)
{
	if (!fRuntimeLock) return kIOReturnNotReady;
	__atomic_store_n(&fDisplaySleeping, false, __ATOMIC_RELEASE);
	IOLockLock(fRuntimeLock);
	IOReturn rc = exitSlumberLocked();
	IOLockUnlock(fRuntimeLock);
	return rc;
}

void
IOQcomAdreno640::pmWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomAdreno640 *self = (IOQcomAdreno640 *)p0;
	if (!self) return;
	self->pmWork();
	self->release();
}

void
IOQcomAdreno640::pmWork(void)
{
	if (!fRuntimeLock) return;
	for (uint32_t pass = 0u; pass < 4u; ++pass) {
		bool wantSleep = __atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE);
		IOLockLock(fRuntimeLock);
		if (fStopping) {
			IOLockUnlock(fRuntimeLock);
			return;
		}
		if (wantSleep) {
			if (fRuntimeOnline && !fRtSlumber) {
				(void)enterSlumberLocked();
			}
		} else {
			if (fRtSlumber && !fRuntimeOnline && fRuntimeUsers > 0u) {
				(void)exitSlumberLocked();
			}
		}
		IOLockUnlock(fRuntimeLock);
		if (__atomic_load_n(&fDisplaySleeping, __ATOMIC_ACQUIRE) == wantSleep) {
			break;
		}
	}
}

void
IOQcomAdreno640::onDisplaySleep(bool sleeping)
{
	__atomic_store_n(&fDisplaySleeping, sleeping, __ATOMIC_RELEASE);
	if (!fPmCall || fStopping) return;
	retain();
	if (thread_call_enter(fPmCall)) {
		release(); /* Already queued */
	}
}

extern "C" void
sweet_gpu_on_display_sleep(bool sleeping)
{
	IOQcomAdreno640 *ctrl = IOQcomAdreno640::copyController();
	if (!ctrl) return;
	ctrl->onDisplaySleep(sleeping);
	ctrl->release();
}

IOReturn
IOQcomAdreno640::acquireRuntime(void)
{
	if (!fRuntimeLock) return kIOReturnNotReady;
	IOLockLock(fRuntimeLock);
	if (fStopping) {
		IOLockUnlock(fRuntimeLock);
		return kIOReturnNotReady;
	}
	if (fRuntimeUsers > 0u && (fRuntimeOnline || fRtSlumber)) {
		fRuntimeUsers++;
		IOLockUnlock(fRuntimeLock);
		return kIOReturnSuccess;
	}
	if (fVaAlloc) {
		if (fMapLock) IOLockLock(fMapLock);
		fVaAlloc->reset(kQcomGpuUserVaBase, kQcomGpuUserVaSize);
		if (fMapLock) IOLockUnlock(fMapLock);
	}
	IOReturn rc = bringUpRuntimeHardwareLocked(false, false);
	if (rc == kIOReturnSuccess) {
		fRuntimeUsers = 1u;
	}
	IOLockUnlock(fRuntimeLock);
	return rc;
}

void
IOQcomAdreno640::releaseRuntime(void)
{
	if (!fRuntimeLock) return;
	IOLockLock(fRuntimeLock);
	if (fRuntimeUsers == 0u) {
		IOLockUnlock(fRuntimeLock);
		return;
	}
	fRuntimeUsers--;
	if (fRuntimeUsers > 0u) {
		IOLockUnlock(fRuntimeLock);
		return;
	}
	uint32_t lastF = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
	IOLockUnlock(fRuntimeLock);

	if (lastF != 0u && !isFenceDone(lastF)) {
		(void)waitFence(lastF, kQcomGpuHangTimeoutMs);
	}

	IOLockLock(fRuntimeLock);
	if (fRuntimeUsers == 0u && (fRuntimeOnline || fRtSlumber)) {
		if (fRuntimeOnline) {
			tearDownRuntimeHardwareLocked(false, false);
		} else if (fRtSlumber) {
			cancelDvfsTimerLocked();
			if (fRtGpuIrqOn) {
				hwUnregisterGpuIrq();
				fRtGpuIrqOn = false;
			}
			if (fMapLock) IOLockLock(fMapLock);
			fMapDomainReady = false;
			hwTeardownUserSmmu(NULL);
			if (fMapLock) IOLockUnlock(fMapLock);
			fRtSqeVa     = NULL;
			fRtRingVa    = NULL;
			fRtScratchVa = NULL;
			fRtSlumber   = false;
		}
		if (fVaAlloc) {
			if (fMapLock) IOLockLock(fMapLock);
			fVaAlloc->reset(kQcomGpuUserVaBase, kQcomGpuUserVaSize);
			if (fMapLock) IOLockUnlock(fMapLock);
		}
	}
	IOLockUnlock(fRuntimeLock);
}

IOReturn
IOQcomAdreno640::mapUserMemory(IOMemoryDescriptor *desc, uint64_t descOffset,
    uint64_t logicalSize, uint64_t mapSize, uint32_t iommuFlags, uint64_t *iovaOut)
{
	if (!iovaOut || logicalSize == 0ULL || mapSize < logicalSize ||
	    (logicalSize & (kQcomGpuVaPageSize - 1ULL)) != 0ULL ||
	    (mapSize & (kQcomGpuVaPageSize - 1ULL)) != 0ULL) {
		return kIOReturnBadArgument;
	}
	*iovaOut = 0ULL;
	if (!fMapLock || !fVaAlloc) return kIOReturnNotReady;

	IOLockLock(fMapLock);
	if (!fMapDomainReady) {
		IOLockUnlock(fMapLock);
		return kIOReturnNotReady;
	}
	uint64_t iova = 0ULL;
	if (!fVaAlloc->alloc(mapSize, &iova)) {
		IOLockUnlock(fMapLock);
		return kIOReturnNoSpace;
	}

#if !defined(SWEET_GPU_HOST_TEST)
	if (!desc || !fGpuSmmu || !fUserDomain.isInitialized()) {
		(void)fVaAlloc->free(iova, mapSize);
		IOLockUnlock(fMapLock);
		return kIOReturnBadArgument;
	}

	uint64_t mapped = 0ULL;
	uint64_t lastPagePa = 0ULL;
	IOReturn rc = kIOReturnSuccess;
	while (mapped < logicalSize) {
		IOByteCount segLen = 0;
		addr64_t pa = desc->getPhysicalSegment((IOByteCount)(descOffset + mapped),
		    &segLen, kIOMemoryMapperNone);
		if (pa == 0ULL || segLen < kQcomGpuVaPageSize ||
		    (pa & (kQcomGpuVaPageSize - 1ULL)) != 0ULL) {
			rc = kIOReturnVMError;
			break;
		}
		uint64_t runLen = (uint64_t)segLen & ~(kQcomGpuVaPageSize - 1ULL);
		if (runLen > logicalSize - mapped) {
			runLen = logicalSize - mapped;
		}
		rc = fUserDomain.map(iova + mapped, (uint64_t)pa, runLen, iommuFlags);
		if (rc != kIOReturnSuccess) break;
		lastPagePa = (uint64_t)pa + runLen - kQcomGpuVaPageSize;
		mapped += runLen;
	}
	/* Optional tail padding (e.g. 4 rows + 1 page on IOSurfaces) mapped RO to last valid page. */
	if (rc == kIOReturnSuccess && mapSize > logicalSize) {
		if (lastPagePa == 0ULL) {
			rc = kIOReturnVMError;
		} else {
			while (mapped < mapSize) {
				rc = fUserDomain.map(iova + mapped, lastPagePa, kQcomGpuVaPageSize,
				    kIOQcomIommuProtRead);
				if (rc != kIOReturnSuccess) break;
				mapped += kQcomGpuVaPageSize;
			}
		}
	}
	if (rc != kIOReturnSuccess) {
		if (mapped > 0ULL) {
			(void)fUserDomain.unmap(iova, mapped);
		}
		(void)fVaAlloc->free(iova, mapSize);
		IOLockUnlock(fMapLock);
		return rc;
	}
	if (fUserSmmuActive && fUserCbToken != 0ULL) {
		(void)fGpuSmmu->tlbSyncContextBank(fUserCb, fUserCbToken);
	}
#else
	(void)desc; (void)descOffset; (void)iommuFlags;
#endif

	*iovaOut = iova;
	IOLockUnlock(fMapLock);
	return kIOReturnSuccess;
}

void
IOQcomAdreno640::unmapUserMemory(uint64_t iova, uint64_t mapSize)
{
	if (!fMapLock || !fVaAlloc || iova == 0ULL || mapSize == 0ULL) return;
	IOLockLock(fMapLock);
#if !defined(SWEET_GPU_HOST_TEST)
	if (fUserDomain.isInitialized()) {
		(void)fUserDomain.unmap(iova, mapSize);
		if (fGpuSmmu && fUserSmmuActive && fUserCbToken != 0ULL) {
			(void)fGpuSmmu->tlbSyncContextBank(fUserCb, fUserCbToken);
		}
	}
#endif
	(void)fVaAlloc->free(iova, mapSize);
	IOLockUnlock(fMapLock);
}

IOReturn
IOQcomAdreno640::submitIb1(const uint64_t *ibAddrs, const uint32_t *ibDwords,
    uint32_t count, uint32_t *fenceOut)
{
	if (!ibAddrs || !ibDwords || !fenceOut || count == 0u || count > kQcomGpuMaxSubmitCmds) {
		return kIOReturnBadArgument;
	}
	*fenceOut = 0u;
	if (!fRuntimeLock) return kIOReturnNotReady;

	const uint32_t needed = count * 4u + 9u;
	IOLockLock(fRuntimeLock);
	if (fRtSlumber && !fRuntimeOnline) {
		IOReturn wrc = exitSlumberLocked();
		if (wrc != kIOReturnSuccess) {
			IOLockUnlock(fRuntimeLock);
			return wrc;
		}
	}
	for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
		if (!fRuntimeOnline || !fRtRingVa || !fRtScratchVa) {
			IOLockUnlock(fRuntimeLock);
			return kIOReturnNotReady;
		}
		hwInvalidateDmaRange(fRtScratchVa, kG2UserSizeScratch);
		uint32_t rptr = ((const volatile uint32_t *)fRtScratchVa)[kG2ScratchIdxRptr] & kA640CpRbMask;
		uint32_t freeDw = (rptr - fRtRingWptr - 1u) & kA640CpRbMask;
		if (freeDw >= needed) break;
		if (attempt == 1u) {
			IOLockUnlock(fRuntimeLock);
			return kIOReturnTimeout;
		}
		uint32_t waitF = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
		IOLockUnlock(fRuntimeLock);
		(void)waitFence(waitF, 500u);
		IOLockLock(fRuntimeLock);
	}

	uint32_t fence = fRtNextFence++;
	if (fRtNextFence == 0u) fRtNextFence = 1u;

	const uint64_t rptrIova    = (uint64_t)kG2UserVaScratch + kG2ScratchIdxRptr * 4u;
	const uint64_t fenceTsIova = (uint64_t)kG2UserVaScratch + kG2ScratchIdxFenceTs * 4u;

	IOQcomPm4Ring ring;
	ring.words          = (uint32_t *)fRtRingVa;
	ring.capacityDwords = kA640CpRbDwords;
	ring.wptr           = fRtRingWptr;

	for (uint32_t i = 0u; i < count; ++i) {
		ring.emitIndirectBuffer(ibAddrs[i], ibDwords[i]);
	}
	ring.emitWaitMemWrites();
	ring.emitEventWriteTs(kPm4EventCacheFlushTs, true, fenceTsIova, fence);
	ring.emitWhereAmI(rptrIova);

	fRtRingWptr = ring.wptr;
	dvfsOnSubmitLocked();
	__atomic_store_n(&fRtLastSubmittedFence, fence, __ATOMIC_RELEASE);
	IOReturn rc = submitRingWptr(fRtRingWptr, fRtRingVa, kG2UserSizeRing);
	IOLockUnlock(fRuntimeLock);

	if (rc != kIOReturnSuccess) return rc;
	*fenceOut = fence;
	return kIOReturnSuccess;
}

uint32_t
IOQcomAdreno640::completedFence(void)
{
	uint32_t floorF = __atomic_load_n(&fRtCompletedFloor, __ATOMIC_ACQUIRE);
	void *scrVa = fRtScratchVa;
	if (!scrVa || !fRuntimeOnline) return floorF;
	hwInvalidateDmaRange(scrVa, kG2UserSizeScratch);
	uint32_t hwF = ((const volatile uint32_t *)scrVa)[kG2ScratchIdxFenceTs];
	return ioQcomGpuFenceReached(hwF, floorF) ? hwF : floorF;
}

uint32_t
IOQcomAdreno640::lastSubmittedFence(void)
{
	return __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
}

uint64_t
IOQcomAdreno640::faultCount(void)
{
	return __atomic_load_n(&fRtFaultCount, __ATOMIC_RELAXED);
}

bool
IOQcomAdreno640::isFenceDone(uint32_t fence)
{
	if (fence == 0u) return true;
	return ioQcomGpuFenceReached(completedFence(), fence);
}

IOReturn
IOQcomAdreno640::waitFence(uint32_t fence, uint32_t timeoutMs)
{
	if (fence == 0u) return kIOReturnSuccess;
	uint32_t last = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
	if (last == 0u || (int32_t)(fence - last) > 0) {
		return kIOReturnBadArgument;
	}
	if (isFenceDone(fence)) return kIOReturnSuccess;

	if (timeoutMs > kQcomGpuMaxWaitMs) timeoutMs = kQcomGpuMaxWaitMs;
#if !defined(SWEET_GPU_HOST_TEST)
	uint64_t timeoutAbs = 0ULL, stepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	for (;;) {
		if (isFenceDone(fence)) return kIOReturnSuccess;
		uint64_t now = mach_absolute_time();
		if (now >= deadline) break;
		uint64_t nextDl = now + stepAbs;
		if (nextDl > deadline) nextDl = deadline;
		assert_wait_deadline((event_t)&fFenceWaitChan, THREAD_UNINT, nextDl);
		if (isFenceDone(fence)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			return kIOReturnSuccess;
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
#endif
	if (isFenceDone(fence)) return kIOReturnSuccess;
	if (timeoutMs >= kQcomGpuHangTimeoutMs && fRuntimeLock) {
		IOLockLock(fRuntimeLock);
		if (fRuntimeOnline && !isFenceDone(fence)) {
			(void)recoverFromHangLocked();
		}
		IOLockUnlock(fRuntimeLock);
	}
	return isFenceDone(fence) ? kIOReturnSuccess : kIOReturnTimeout;
}

IOReturn
IOQcomAdreno640::waitFenceDeadlineNs(uint32_t fence, uint64_t deadlineContinuousNs)
{
	if (fence == 0u) return kIOReturnSuccess;
	uint32_t last = __atomic_load_n(&fRtLastSubmittedFence, __ATOMIC_ACQUIRE);
	if (last == 0u || (int32_t)(fence - last) > 0) {
		return kIOReturnBadArgument;
	}
	if (isFenceDone(fence)) return kIOReturnSuccess;

	uint64_t nowNs = 0ULL;
#if !defined(SWEET_GPU_HOST_TEST)
	absolutetime_to_nanoseconds(mach_continuous_time(), &nowNs);
#endif
	if (deadlineContinuousNs <= nowNs) {
		return kIOReturnTimeout;
	}
	uint64_t deltaMs = (deadlineContinuousNs - nowNs + 999999ULL) / 1000000ULL;
	if (deltaMs > kQcomGpuMaxWaitMs) deltaMs = kQcomGpuMaxWaitMs;
	return waitFence(fence, (uint32_t)deltaMs);
}

IOReturn
IOQcomAdreno640::getParam(uint32_t param, uint64_t *valueOut)
{
	if (!valueOut) return kIOReturnBadArgument;
	*valueOut = 0ULL;
	switch (param) {
	case kMsmParamGpuId:
		*valueOut = 0ULL;
		return kIOReturnSuccess;
	case kMsmParamGmemSize:
		*valueOut = fGmemSize ? (uint64_t)fGmemSize : (uint64_t)kIOQcomGpuGmemSize;
		return kIOReturnSuccess;
	case kMsmParamChipId:
		*valueOut = (uint64_t)(fChipId ? fChipId : kIOQcomGpuChipIdA640V2) |
		            ((uint64_t)fSpeedBin << 32);
		return kIOReturnSuccess;
	case kMsmParamMaxFreq:
		*valueOut = (uint64_t)(fMaxFreqMhz ? fMaxFreqMhz : 585u) * 1000000ULL;
		return kIOReturnSuccess;
	case kMsmParamTimestamp:
#if !defined(SWEET_GPU_HOST_TEST)
		*valueOut = mach_absolute_time();
#else
		*valueOut = 1000ULL;
#endif
		return kIOReturnSuccess;
	case kMsmParamGmemBase:
		*valueOut = (uint64_t)kA640UcheGmemBase;
		return kIOReturnSuccess;
	case kMsmParamPriorities:
		*valueOut = 1ULL;
		return kIOReturnSuccess;
	case kMsmParamPpPgtable:
		*valueOut = 0ULL;
		return kIOReturnSuccess;
	case kMsmParamFaults:
		*valueOut = faultCount();
		return kIOReturnSuccess;
	case kMsmParamSuspends:
		*valueOut = fSlumberCount;
		return kIOReturnSuccess;
	case kMsmParamHighestBankBit:
		*valueOut = 15ULL; /* SM8150 highest-bank-bit = 15 */
		return kIOReturnSuccess;
	case kMsmParamRaytracing:
		*valueOut = 0ULL;
		return kIOReturnSuccess;
	case kMsmParamUbwcSwizzle:
		*valueOut = 6ULL; /* UBWC 3.0 levels 2 & 3 */
		return kIOReturnSuccess;
	case kMsmParamMacrotileMode:
		*valueOut = 1ULL; /* 8-channel macrotile */
		return kIOReturnSuccess;
	case kMsmParamVaStart:
	case kMsmParamVaSize:
	default:
		return kIOReturnBadArgument;
	}
}

void
IOQcomAdreno640::publishG3Services(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (!fSurfaceHookRegistered) {
		sweet_surface_register_gpu_wait(&IOQcomAdreno640::surfaceWaitTrampoline, this);
		fSurfaceHookRegistered = true;
	}
	if (!fHakiosGpuSvc) {
		HakiosGPU *svc = OSTypeAlloc(HakiosGPU);
		if (svc && svc->initWithGpu(this) && svc->attach(this)) {
			svc->registerService();
			fHakiosGpuSvc = svc;
		} else if (svc) {
			svc->release();
		}
	}
	if (!fAccelSvc) {
		IOAcceleratorES *acc = OSTypeAlloc(IOAcceleratorES);
		if (acc && acc->initForAdreno(fMode >= 3u) && acc->attach(this)) {
			acc->registerService();
			fAccelSvc = acc;
		} else if (acc) {
			acc->release();
		}
	}
#endif
}

void
IOQcomAdreno640::unpublishG3Services(void)
{
#if !defined(SWEET_GPU_HOST_TEST)
	if (fHakiosGpuSvc) {
		fHakiosGpuSvc->terminate();
		fHakiosGpuSvc->release();
		fHakiosGpuSvc = NULL;
	}
	if (fAccelSvc) {
		fAccelSvc->terminate();
		fAccelSvc->release();
		fAccelSvc = NULL;
	}
#endif
}

IOReturn
IOQcomAdreno640::runG3SelfTestAndPublish(void)
{
	/* Verify G3 refcounted runtime, dynamic CB0 scatter-gather mapping, IB1 2D CP_BLIT,
	 * SweetSurface::waitDrawn() zero-copy sync, dynamic unmap + TLBI, and service publication,
	 * then drop self-test runtime ref so idle GPU enters clean slumber (PSCI-2b zero regression). */
	IOReturn rc = acquireRuntime();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET GPU: planID=G3 phase=rt-acquire result=%d\n", rc);
		return rc;
	}

	uint32_t okPx = 0u, drawnAfter = 1u;
	uint64_t vaUsedAfter = 1ULL;
	bool ib1Ok = false;

#if !defined(SWEET_GPU_HOST_TEST)
	if (!fSurfaceHookRegistered) {
		sweet_surface_register_gpu_wait(&IOQcomAdreno640::surfaceWaitTrampoline, this);
		fSurfaceHookRegistered = true;
	}

	const uint32_t kG3BlitMagic = 0x78563412u; /* BGRA: R=0x56, G=0x34, B=0x12, A=0x78 */
	const uint64_t ibSize   = kQcomGpuVaPageSize;
	const uint64_t dstSize  = kG2UserSizeBlitDst;
	const uint64_t dstMapSz = dstSize + kQcomGpuVaPageSize; /* Exercise tail-padding path */

	IOBufferMemoryDescriptor *ibDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared | kIOMapWriteCombineCache,
	    (vm_size_t)ibSize, (vm_size_t)kQcomGpuVaPageSize);
	IOBufferMemoryDescriptor *dstDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared | kIOMapWriteCombineCache,
	    (vm_size_t)dstSize, (vm_size_t)kQcomGpuVaPageSize);
	uint64_t ibIova = 0ULL, dstIova = 0ULL;

	if (!ibDesc || !dstDesc) {
		rc = kIOReturnNoMemory;
	}
	if (rc == kIOReturnSuccess) {
		memset(ibDesc->getBytesNoCopy(), 0, (size_t)ibSize);
		memset(dstDesc->getBytesNoCopy(), 0, (size_t)dstSize);
		hwCleanDmaRange(dstDesc->getBytesNoCopy(), (size_t)dstSize);
		uint32_t prot = kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuProtExec;
		rc = mapUserMemory(ibDesc, 0ULL, ibSize, ibSize, prot, &ibIova);
		if (rc == kIOReturnSuccess) {
			rc = mapUserMemory(dstDesc, 0ULL, dstSize, dstMapSz, prot, &dstIova);
		}
	}
	if (rc == kIOReturnSuccess) {
		IOQcomPm4Ring ib;
		ib.init((uint32_t *)ibDesc->getBytesNoCopy(), (uint32_t)(ibSize >> 2));
		const uint64_t ccuTsIova = (uint64_t)kG2UserVaScratch + kG2ScratchIdxCcuTs * 4u;
		ib.emitBlit2dSolidFillBgra8Ib(dstIova,
		    kG2BlitWidth, kG2BlitHeight, kG2BlitPitchBytes,
		    0x56u, 0x34u, 0x12u, 0x78u, ccuTsIova);
		uint32_t ibDwords = ib.wptr;
		hwCleanDmaRange(ibDesc->getBytesNoCopy(), (size_t)ibSize);

		uint32_t fence = 0u;
		rc = submitIb1(&ibIova, &ibDwords, 1u, &fence);
		if (rc == kIOReturnSuccess && fence != 0u) {
			/* Exercise SweetSurface::waitDrawn() zero-copy sync contract end-to-end! */
			SweetSurface *testSurf = OSTypeAlloc(SweetSurface);
			if (testSurf && testSurf->init()) {
				testSurf->scanoutPoolSlot = -1;
				__atomic_store_n(&testSurf->drawn, fence, __ATOMIC_RELEASE);
				bool waited = testSurf->waitDrawn(500u);
				drawnAfter = __atomic_load_n(&testSurf->drawn, __ATOMIC_ACQUIRE);
				testSurf->release();
				if (!waited || drawnAfter != 0u) rc = kIOReturnTimeout;
			} else {
				if (testSurf) testSurf->release();
				rc = waitFence(fence, 500u);
				drawnAfter = 0u;
			}
		}
		if (rc == kIOReturnSuccess) {
			hwInvalidateDmaRange(dstDesc->getBytesNoCopy(), (size_t)dstSize);
			const uint32_t *px = (const uint32_t *)dstDesc->getBytesNoCopy();
			const uint32_t totalPx = kG2BlitWidth * kG2BlitHeight;
			for (uint32_t p = 0u; p < totalPx; ++p) {
				if (px[p] == kG3BlitMagic) okPx++;
			}
			ib1Ok = (okPx == totalPx);
			if (!ib1Ok) rc = kIOReturnIOError;
		}
	}

	if (dstIova != 0ULL) unmapUserMemory(dstIova, dstMapSz);
	if (ibIova  != 0ULL) unmapUserMemory(ibIova,  ibSize);
	if (dstDesc) dstDesc->release();
	if (ibDesc)  ibDesc->release();
	if (fMapLock) IOLockLock(fMapLock);
	vaUsedAfter = fVaAlloc ? fVaAlloc->usedBytes() : 0ULL;
	if (fMapLock) IOLockUnlock(fMapLock);
#else
	ib1Ok = true;
	okPx  = kG2BlitWidth * kG2BlitHeight;
	drawnAfter = 0u;
	vaUsedAfter = 0ULL;
#endif

	releaseRuntime();

	bool passed = (rc == kIOReturnSuccess) && ib1Ok && (drawnAfter == 0u) && (vaUsedAfter == 0ULL);
	if (passed) {
		publishG3Services();
	}

	fG3Done = true;
	fG3Ok   = passed;
	SWEET_LOG_INFO("SWEET GPU: planID=G3 phase=g3-ready result=%d ib1=%u px=%u/4096 drawn=%u va=%llu svc=%u/%u metal=%u\n",
	    passed ? 0 : (int)(rc != kIOReturnSuccess ? rc : kIOReturnIOError),
	    ib1Ok ? 1u : 0u, okPx, drawnAfter, (unsigned long long)vaUsedAfter,
	    fHakiosGpuSvc ? 1u : 0u, fAccelSvc ? 1u : 0u, (fMode >= 3u) ? 1u : 0u);
	return passed ? kIOReturnSuccess : (rc != kIOReturnSuccess ? rc : kIOReturnIOError);
}

bool
IOQcomAdreno640::start(IOService *provider)
{
	uint32_t mode = 3u; /* Default (G5): G0-G4 + HakiosGPU & IOAcceleratorES MetalPluginName=HakiosMetal */
	(void)PE_parse_boot_argn("sweetgpu", &mode, sizeof(mode));
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET GPU: planID=G0 phase=disabled sweetgpu=0 writes=0\n");
		return false;
	}
	if (mode > 3u) mode = 2u;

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

	fLock        = IOLockAlloc();
	fRuntimeLock = IOLockAlloc();
	fMapLock     = IOLockAlloc();
	fIrqLock     = IOSimpleLockAlloc();
	fVaAlloc     = (IOQcomGpuVaAllocator *)IOMallocData(sizeof(IOQcomGpuVaAllocator));
	if (!fLock || !fRuntimeLock || !fMapLock || !fIrqLock || !fVaAlloc) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		fProvider     = NULL;
		return false;
	}
	fVaAlloc->reset(kQcomGpuUserVaBase, kQcomGpuUserVaSize);

	fReconCall = thread_call_allocate(&IOQcomAdreno640::reconWorkTrampoline, this);
	fPmCall    = thread_call_allocate(&IOQcomAdreno640::pmWorkTrampoline, this);
	fDvfsCall  = thread_call_allocate(&IOQcomAdreno640::dvfsWorkTrampoline, this);
	if (!fReconCall || !fPmCall || !fDvfsCall) {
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
	out->smmuGfsr           = fSmmuGfsr;
	out->smmuCbFsr          = fSmmuCbFsr;
	out->g2Done             = fG2Done;
	out->g2Ok               = fG2Ok;
	out->zapLoaded          = fZapLoaded;
	out->secvidTrustAfter   = fSecvidTrustAfter;
	out->g2IrqCount         = fG2IrqCount;
	out->g2LastIrqStatus    = fG2LastIrqStatus;
	out->g2MemWriteReadback = fG2MemWriteReadback;
	out->g2FenceReadback    = fG2FenceReadback;
	out->g2BlitPixelsOk     = fG2BlitPixelsOk;
	out->g2BlitFirstBad     = fG2BlitFirstBad;
	out->g2RecoverOk        = fG2RecoverOk;
	out->g2RecoverMagic     = fG2RecoverMagic;
	out->smmuUserCbFsr      = fSmmuUserCbFsr;
	out->writes             = fWrites;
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
	if (fPmCall) {
		if (thread_call_cancel(fPmCall)) {
			release();
		}
	}
	if (fDvfsCall) {
		if (thread_call_cancel(fDvfsCall)) {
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
	unpublishG3Services();
#if !defined(SWEET_GPU_HOST_TEST)
	if (fSurfaceHookRegistered) {
		sweet_surface_register_gpu_wait(NULL, NULL);
		fSurfaceHookRegistered = false;
	}
	if (fUfsCbRegistered) {
		sweet_ufs_ctrl_unregister_ready_callback(&IOQcomAdreno640::ufsReadyTrampoline, this);
		fUfsCbRegistered = false;
	}
#endif
	if (fRuntimeLock) {
		IOLockLock(fRuntimeLock);
		if (fRuntimeOnline) {
			tearDownRuntimeHardwareLocked(false, false);
		} else if (fRtSlumber) {
			cancelDvfsTimerLocked();
			if (fRtGpuIrqOn) {
				hwUnregisterGpuIrq();
				fRtGpuIrqOn = false;
			}
			if (fMapLock) IOLockLock(fMapLock);
			fMapDomainReady = false;
			hwTeardownUserSmmu(NULL);
			if (fMapLock) IOLockUnlock(fMapLock);
			fRtSqeVa     = NULL;
			fRtRingVa    = NULL;
			fRtScratchVa = NULL;
			fRtSlumber   = false;
		}
		fRuntimeUsers = 0u;
		IOLockUnlock(fRuntimeLock);
	}
	hwUnregisterGpuIrq();
	hwUnmapG1Mmio();
#if !defined(SWEET_GPU_HOST_TEST)
	hwTeardownUserSmmu(NULL);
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
	if (fRtGmuFwBuf)  { IOFreeData(fRtGmuFwBuf,  kIOQcomGpuMaxFwBytes); fRtGmuFwBuf = NULL; }
	if (fRtSqeFwBuf)  { IOFreeData(fRtSqeFwBuf,  kIOQcomGpuMaxFwBytes); fRtSqeFwBuf = NULL; }
	if (fRtZapMdtBuf) { IOFreeData(fRtZapMdtBuf, kIOQcomGpuMaxFwBytes / 2u); fRtZapMdtBuf = NULL; }
	if (fRtZapB02Buf) { IOFreeData(fRtZapB02Buf, kIOQcomGpuMaxFwBytes / 2u); fRtZapB02Buf = NULL; }
	if (fRtPerfCmd)   { IOFreeData(fRtPerfCmd,   sizeof(IOQcomHfiDcvsTableCmd)); fRtPerfCmd = NULL; }
	if (fRtBwCmd)     { IOFreeData(fRtBwCmd,     sizeof(IOQcomHfiBwTableCmd)); fRtBwCmd = NULL; }
	if (fVaAlloc)     { IOFreeData(fVaAlloc,     sizeof(IOQcomGpuVaAllocator)); fVaAlloc = NULL; }
	if (fReconCall) {
		thread_call_free(fReconCall);
		fReconCall = NULL;
	}
	if (fPmCall) {
		thread_call_free(fPmCall);
		fPmCall = NULL;
	}
	if (fDvfsCall) {
		thread_call_free(fDvfsCall);
		fDvfsCall = NULL;
	}
	if (fIrqLock) {
		IOSimpleLockFree(fIrqLock);
		fIrqLock = NULL;
	}
	if (fMapLock) {
		IOLockFree(fMapLock);
		fMapLock = NULL;
	}
	if (fRuntimeLock) {
		IOLockFree(fRuntimeLock);
		fRuntimeLock = NULL;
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
