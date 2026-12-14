/*
 * Qualcomm SM8150 V2 Adreno 640 Native GPU Driver (IOQcomAdreno640) — G0 Zero-Write Recon.
 *
 * ADT-matched singleton (/arm-io/adreno-gpu, "qcom,adreno-640"):
 *   - LG G8X (mh2lm / SM8150 V2) hardware truth:
 *       * Core MMIO:    0x02c00000 / 0x40000 (chipid = 0x06040001, 1 MiB GMEM)
 *       * CX DBGC:      0x02c61000 / 0x800
 *       * GMU CSRs:     0x02c6a000 / 0x30000
 *       * V2 PDC CFG:   0x0b290000 / 0x10000 (overrides SM8150 V1 0x0b280000)
 *       * V2 PDC SEQ:   0x0b490000 / 0x10000 (overrides SM8150 V1 0x0b480000)
 *       * QFPROM page:  0x00784000 / 0x1000  (speed-bin fuse at +0x130 -> 0x00784130)
 *       * GIC SPIs:     GPU core 300 (332), GMU HFI 304 (336), GMU AO 305 (337), level-high (4)
 *       * ZAP memory:   0x99915000 / 0x2000  (LG G8X dtbo_a pil_gpu_mem override, PAS ID 13)
 *       * GPU SMMU:     /arm-io/gpu-smmu (0x02ca0000); gfx3d_user=0x0/0x401, gmu_kernel=0x5/0x400
 *   - Boot-arg `sweetgpu`:
 *       * 0: disabled cleanly (0 writes, start() returns false)
 *       * 1: G0 zero-write recon (default): QFPROM speed-bin, RPMh ARC/BCM cmd-db readback,
 *            platform service readiness (gpu-smmu/QMP/SCM/UFS), and read-only vendor_a:/firmware/
 *            validation of a630_sqe.fw, a640_gmu.bin (all 7 TCM/ICACHE/DCACHE blocks),
 *            a640_zap.mdt + a640_zap.b02 (ELF bounds vs 0x99915000/0x2000).
 *       * 2/3: reserved for G1-G5 runtime bring-up & Metal plugin publication.
 */
#ifndef IOQCOM_ADRENO640_H
#define IOQCOM_ADRENO640_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>

enum : uint32_t {
	kIOQcomGpuAbiVersion           = 1u,
	kIOQcomGpuChipIdA640V2         = 0x06040001u,
	kIOQcomGpuGmemSize             = 0x00100000u, /* 1 MiB GMEM */

	/* Expected LG G8X SM8150 V2 ADT reg[] windows (indices 0..5). */
	kIOQcomGpuRegIdxCore           = 0u,
	kIOQcomGpuRegIdxCxDbgc         = 1u,
	kIOQcomGpuRegIdxGmu            = 2u,
	kIOQcomGpuRegIdxPdcCfg         = 3u,
	kIOQcomGpuRegIdxPdcSeq         = 4u,
	kIOQcomGpuRegIdxQfprom         = 5u,
	kIOQcomGpuRegCount             = 6u,

	kIOQcomGpuCoreBase             = 0x02c00000u,
	kIOQcomGpuCoreSize             = 0x00040000u,
	kIOQcomGpuCxDbgcBase           = 0x02c61000u,
	kIOQcomGpuCxDbgcSize           = 0x00000800u,
	kIOQcomGpuGmuBase              = 0x02c6a000u,
	kIOQcomGpuGmuSize              = 0x00030000u,
	kIOQcomGpuPdcCfgBaseV2         = 0x0b290000u,
	kIOQcomGpuPdcCfgSize           = 0x00010000u,
	kIOQcomGpuPdcSeqBaseV2         = 0x0b490000u,
	kIOQcomGpuPdcSeqSize           = 0x00010000u,
	kIOQcomGpuQfpromPageBase       = 0x00784000u,
	kIOQcomGpuQfpromPageSize       = 0x00001000u,
	kIOQcomGpuQfpromSpeedBinOff    = 0x00000130u, /* 0x00780000 + 0x4130 */

	/* Expected GICv3 SPI INTIDs (level-high, flags=4). */
	kIOQcomGpuIrqCount             = 3u,
	kIOQcomGpuIntidCore            = 332u, /* SPI 300 */
	kIOQcomGpuIntidGmuHfi          = 336u, /* SPI 304 */
	kIOQcomGpuIntidGmuAo           = 337u, /* SPI 305 */
	kIOQcomGpuIrqLevelHigh         = 4u,

	/* LG G8X dtbo_a ZAP reserved memory override & TrustZone PAS ID. */
	kIOQcomGpuZapBase              = 0x99915000u,
	kIOQcomGpuZapSize              = 0x00002000u, /* 8 KiB */
	kIOQcomGpuZapPasId             = 13u,

	/* SM8150 GPU SMMU Stream IDs. */
	kIOQcomGpuSidUser              = 0x0000u,
	kIOQcomGpuMaskUser             = 0x0401u,
	kIOQcomGpuSidGmuKernel         = 0x0005u,
	kIOQcomGpuMaskGmuKernel        = 0x0400u,

	/* SM8150 A640 GMU VMA layout (kgsl_gmu.c). */
	kIOQcomGmuItcmStart            = 0x00000u,
	kIOQcomGmuItcmSize             = 0x04000u, /* 16 KiB */
	kIOQcomGmuIcacheStart          = 0x04000u,
	kIOQcomGmuIcacheSize           = 0x3c000u, /* 240 KiB */
	kIOQcomGmuDtcmStart            = 0x40000u,
	kIOQcomGmuDtcmSize             = 0x04000u, /* 16 KiB */
	kIOQcomGmuDcacheStart          = 0x44000u,
	kIOQcomGmuDcacheSize           = 0x3c000u, /* 240 KiB */

	/* Firmware read ceiling (a630_sqe ~32K, a640_gmu ~37K, zap ~7K). */
	kIOQcomGpuMaxFwBytes           = 65536u,
	kIOQcomGpuArcMaxLevels         = 16u,
	kIOQcomGpuBcmCount             = 4u, /* SH0, MC0, ACV, CN0 */
};

struct IOQcomAdrenoSqeInfo {
	uint32_t sizeBytes;
	uint32_t dwordCount;
	uint32_t header0;
	uint32_t fwVersion;
	uint32_t crc32;
};

struct IOQcomAdrenoGmuFwInfo {
	uint32_t sizeBytes;
	uint32_t blockCount;
	uint32_t itcmBlocks;
	uint32_t itcmBytes;
	uint32_t icacheBlocks;
	uint32_t icacheBytes;
	uint32_t icacheSpan;
	uint32_t dtcmBlocks;
	uint32_t dtcmBytes;
	uint32_t dcacheBlocks;
	uint32_t dcacheBytes;
	uint32_t dcacheSpan;
	uint32_t crc32;
};

struct IOQcomAdrenoZapInfo {
	uint32_t mdtBytes;
	uint32_t b02Bytes;
	uint32_t phnum;
	uint32_t loadPhdrIdx;
	uint32_t loadPaddr;
	uint32_t loadFilesz;
	uint32_t loadMemsz;
	uint32_t mdtCrc32;
	uint32_t b02Crc32;
};

struct IOQcomAdrenoArcInfo {
	bool     valid;
	uint32_t address;
	uint32_t count;
	uint32_t levels[kIOQcomGpuArcMaxLevels];
};

struct IOQcomAdrenoBcmInfo {
	bool     valid;
	uint32_t address;
	uint32_t unit;
	uint32_t width;
	uint32_t vcd;
	uint32_t enableMask;
};

struct IOQcomAdrenoSnapshot {
	bool     ready;
	bool     reconDone;
	bool     reconOk;
	uint32_t mode;
	uint32_t chipId;
	uint32_t gmemSize;
	uint64_t coreBase;
	uint64_t gmuBase;
	uint64_t pdcCfgBase;
	uint64_t pdcSeqBase;
	uint64_t zapBase;
	uint64_t zapSize;
	uint32_t zapPasId;
	uint32_t intids[kIOQcomGpuIrqCount];
	bool     speedBinValid;
	uint32_t speedBinRaw;
	uint32_t speedBin;
	uint32_t maxFreqMhz;
	bool     gpuSmmuPresent;
	bool     gpuSmmuDeferred;
	bool     qmpReady;
	bool     scmReady;
	bool     ufsReady;
	IOQcomAdrenoArcInfo arcGfx;
	IOQcomAdrenoArcInfo arcCx;
	IOQcomAdrenoArcInfo arcMx;
	IOQcomAdrenoBcmInfo bcm[kIOQcomGpuBcmCount]; /* 0:SH0, 1:MC0, 2:ACV, 3:CN0 */
	bool     sqeOk;
	IOQcomAdrenoSqeInfo sqe;
	bool     gmuFwOk;
	IOQcomAdrenoGmuFwInfo gmuFw;
	bool     zapOk;
	IOQcomAdrenoZapInfo zap;
	uint32_t writes; /* Must remain 0 in G0 */
};

/* Pure, host-testable parsers & validators (zero hardware access). */
uint32_t ioQcomAdrenoCrc32(const uint8_t *data, uint32_t len);
void     ioQcomAdrenoDecodeSpeedBin(uint32_t rawQfpromWord, uint32_t *binOut, uint32_t *maxFreqMhzOut);
bool     ioQcomAdrenoParseSqeFw(const uint8_t *buf, uint32_t len, IOQcomAdrenoSqeInfo *out);
bool     ioQcomAdrenoParseGmuFw(const uint8_t *buf, uint32_t len, IOQcomAdrenoGmuFwInfo *out);
bool     ioQcomAdrenoParseZapMdt(const uint8_t *mdtBuf, uint32_t mdtLen,
    const uint8_t *b02Buf, uint32_t b02Len, uint64_t reservedSize, IOQcomAdrenoZapInfo *out);

class IOQcomAdreno640 : public IOService
{
	OSDeclareDefaultStructors(IOQcomAdreno640)

public:
	static IOQcomAdreno640 *copyController(void);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	IOReturn copySnapshot(IOQcomAdrenoSnapshot *out);

	/* Virtual platform hooks for deterministic host ASan/UBSan + mutation tests. */
	virtual bool     hwReadQfpromSpeedBin(uint32_t *rawWordOut);
	virtual bool     hwCheckPlatformDeps(bool *gpuSmmuPresent, bool *gpuSmmuDeferred,
	    bool *qmpReady, bool *scmReady, bool *ufsReady);
	virtual bool     hwQueryRpmhTables(IOQcomAdrenoArcInfo *gfxOut,
	    IOQcomAdrenoArcInfo *cxOut, IOQcomAdrenoArcInfo *mxOut,
	    IOQcomAdrenoBcmInfo bcmOut[kIOQcomGpuBcmCount]);
	virtual IOReturn hwReadVendorFirmware(const char *absPath,
	    uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut);

	/* Exposed so host tests can execute G0 recon synchronously without thread_call. */
	void runG0ReconWork(void);

protected:
	static void reconWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);

	bool parseAdtProperties(IOService *provider);
	void releaseResources(void);

	IOLock       *fLock;
	IOService    *fProvider;
	thread_call_t fReconCall;

	uint32_t fMode;
	bool     fReady;
	bool     fStopping;
	bool     fSuperStarted;
	bool     fReconScheduled;
	bool     fReconDone;
	bool     fReconOk;

	/* Validated ADT hardware description. */
	uint32_t fChipId;
	uint32_t fGmemSize;
	uint64_t fRegBase[kIOQcomGpuRegCount];
	uint64_t fRegSize[kIOQcomGpuRegCount];
	uint32_t fIntids[kIOQcomGpuIrqCount];
	uint64_t fZapBase;
	uint64_t fZapSize;
	uint32_t fZapPasId;
	uint32_t fQfpromSpeedBinOff;
	uint32_t fSidUser;
	uint32_t fMaskUser;
	uint32_t fSidGmu;
	uint32_t fMaskGmu;

	/* G0 zero-write recon observations. */
	bool     fSpeedBinValid;
	uint32_t fSpeedBinRaw;
	uint32_t fSpeedBin;
	uint32_t fMaxFreqMhz;
	bool     fGpuSmmuPresent;
	bool     fGpuSmmuDeferred;
	bool     fQmpReady;
	bool     fScmReady;
	bool     fUfsReady;
	IOQcomAdrenoArcInfo fArcGfx;
	IOQcomAdrenoArcInfo fArcCx;
	IOQcomAdrenoArcInfo fArcMx;
	IOQcomAdrenoBcmInfo fBcm[kIOQcomGpuBcmCount];
	bool     fSqeOk;
	IOQcomAdrenoSqeInfo fSqe;
	bool     fGmuFwOk;
	IOQcomAdrenoGmuFwInfo fGmuFw;
	bool     fZapOk;
	IOQcomAdrenoZapInfo fZap;
	uint32_t fWrites;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_ADRENO640_H */
