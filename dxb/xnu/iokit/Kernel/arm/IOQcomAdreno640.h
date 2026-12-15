/*
 * Qualcomm SM8150 V2 Adreno 640 Native GPU Driver (IOQcomAdreno640) — G0 Recon + G1 GMU/GX Bring-Up.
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
 *       * 1: G0 recon + G1 GMU cold-boot self-test (default): powers CX via IOQcomGpuCC,
 *            activates gpu-smmu + gmu_kernel CB1, loads RSCC + V2 PDC ucode + a640_gmu.bin,
 *            boots CM3 (0xBABEFACE), runs HFI v2 handshake, powers GX on, verifies RBBM_STATUS
 *            with 0 SMMU faults, and cleanly tears down via HFI_PREPARE_SLUMBER + RSCC sleep.
 *       * 2/3: reserved for G2-G5 stay-resident runtime & Metal plugin publication.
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
#if !defined(SWEET_GPU_HOST_TEST)
#include "IOQcomSMMU.h"
#include "IOQcomIommuDomain.h"
#endif

class IOMemoryDescriptor;
class IOMemoryMap;
class IOQcomGpuCC;
class IOQcomGpuVaAllocator;
template <typename T>
struct IOQcomSingletonSlot;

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

	/* SM8150 GPU SMMU Stream IDs & Context Bank reservation. */
	kIOQcomGpuSidUser              = 0x0000u,
	kIOQcomGpuMaskUser             = 0x0401u,
	kIOQcomGpuSidGmuKernel         = 0x0005u,
	kIOQcomGpuMaskGmuKernel        = 0x0400u,
	kIOQcomGpuCbGfx3dUser          = 0u, /* CB0 for gfx3d_user (SID 0x0/0x401) */
	kIOQcomGpuCbGmuKernel          = 1u, /* CB1 for gmu_kernel (SID 0x5/0x400) */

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
	kIOQcomGpuCnocBcmCount         = 3u, /* SH2, SN15, SN3 */
	kIOQcomGmuDmaBufCount          = 5u, /* persist, dcache, icache, hfi, log */
	kIOQcomUserDmaBufCount         = 4u, /* sqe_fw, ring, scratch, blit_dst */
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

struct IOQcomAdrenoDvfsLevel {
	uint32_t freqIdx;
	uint32_t bwIdx;
	uint32_t freqMhz;
};

struct IOQcomAdrenoDvfsState {
	uint32_t maxFreqIdx;
	uint32_t currentTier;
	uint32_t currentFreqIdx;
	uint32_t currentBwIdx;
	uint64_t lastSubmitMs;
	uint64_t windowStartMs;
	uint32_t submitsInWindow;
	uint64_t transitions;
	uint64_t rampUps;
	uint64_t stepDowns;
};

struct IOQcomAdrenoSnapshot {
	bool     ready;
	bool     reconDone;
	bool     reconOk;
	bool     g1Done;
	bool     g1Ok;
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
	IOQcomAdrenoBcmInfo bcm[kIOQcomGpuBcmCount];          /* 0:SH0, 1:MC0, 2:ACV, 3:CN0 */
	IOQcomAdrenoBcmInfo cnocBcm[kIOQcomGpuCnocBcmCount]; /* 0:SH2, 1:SN15, 2:SN3 */
	bool     sqeOk;
	IOQcomAdrenoSqeInfo sqe;
	bool     gmuFwOk;
	IOQcomAdrenoGmuFwInfo gmuFw;
	bool     zapOk;
	IOQcomAdrenoZapInfo zap;
	/* G1 GMU + GX bring-up observations */
	uint32_t gmuInitResult;
	uint32_t hfiVersion;
	uint32_t gmuFwVersion;
	uint32_t gxPwrClkStatus;
	uint32_t rpmhPowerState;
	uint32_t rbbmStatus;
	uint32_t rbbmStatus3;
	uint32_t rbbmInt0;
	uint32_t sleepGxPwrClk;
	uint32_t smmuGfsr;
	uint32_t smmuCbFsr;
	/* G2 ZAP + SQE + PM4 Ring + SPI 300 Fence + 2D Blit + Hang Recovery */
	bool     g2Done;
	bool     g2Ok;
	bool     zapLoaded;
	uint32_t secvidTrustAfter;
	uint32_t g2IrqCount;
	uint32_t g2LastIrqStatus;
	uint32_t g2MemWriteReadback;
	uint32_t g2FenceReadback;
	uint32_t g2BlitPixelsOk;
	uint32_t g2BlitFirstBad;
	bool     g2RecoverOk;
	uint32_t g2RecoverMagic;
	uint32_t smmuUserCbFsr;
	uint32_t writes; /* 0 in G0; >0 after G1/G2 */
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
	virtual bool     hwQueryCnocBcms(IOQcomAdrenoBcmInfo cnocOut[kIOQcomGpuCnocBcmCount]);
	virtual IOReturn hwReadVendorFirmware(const char *absPath,
	    uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut);

	/* G1 GMU/GX virtual hardware hooks (host-testable). */
	virtual IOReturn hwPowerCx(bool enable);
	virtual IOReturn hwSetupGmuSmmu(void **persistVa, void **icacheVa,
	    void **dcacheVa, void **hfiVa, void **logVa);
	virtual void     hwTeardownGmuSmmu(uint32_t *gfsrOut, uint32_t *cbFsrOut);
	virtual IOReturn hwMapG1Mmio(void);
	virtual void     hwUnmapG1Mmio(void);
	virtual uint32_t hwReadCore32(uint32_t dwordOff) const;
	virtual void     hwWriteCore32(uint32_t dwordOff, uint32_t val);
	virtual uint32_t hwReadGmu32(uint32_t gmuDwordOff) const;
	virtual void     hwWriteGmu32(uint32_t gmuDwordOff, uint32_t val);
	virtual uint32_t hwReadPdcCfg32(uint32_t dwordOff) const;
	virtual void     hwWritePdcCfg32(uint32_t dwordOff, uint32_t val);
	virtual void     hwWritePdcSeq32(uint32_t dwordOff, uint32_t val);
	virtual void     hwDelayUs(uint32_t us);
	virtual void     hwDmaBarrier(void);

	/* G2 ZAP + CB0 + GIC SPI 300 + Hang Recovery virtual hooks (host-testable). */
	virtual IOReturn hwSetupUserSmmu(void **sqeVa, void **ringVa,
	    void **scratchVa, void **blitVa);
	virtual void     hwTeardownUserSmmu(uint32_t *userCbFsrOut);
	virtual IOReturn hwLoadZapShader(const uint8_t *mdtBuf, uint32_t mdtLen,
	    const uint8_t *b02Buf, uint32_t b02Len, uint32_t loadMemsz);
	virtual IOReturn hwRegisterGpuIrq(void);
	virtual void     hwUnregisterGpuIrq(void);
	virtual IOReturn hwWaitFenceIrq(const volatile uint32_t *fenceWord,
	    uint32_t targetFence, uint32_t timeoutMs);
	virtual void     hwCleanDmaRange(const void *va, size_t len);
	virtual void     hwInvalidateDmaRange(const void *va, size_t len);
	virtual IOReturn hwPowerOffGxForRecovery(void);
	virtual IOReturn hwPowerOffCxForRecovery(void);

	/* G3: Refcounted Runtime, Dynamic CB0 Mapping, Async IB1 Submit & Hang Recovery. */
	virtual IOReturn acquireRuntime(void);
	virtual void     releaseRuntime(void);
	virtual IOReturn mapUserMemory(IOMemoryDescriptor *desc, uint64_t descOffset,
	    uint64_t logicalSize, uint64_t mapSize, uint32_t iommuFlags, uint64_t *iovaOut);
	virtual void     unmapUserMemory(uint64_t iova, uint64_t mapSize);
	virtual IOReturn submitIb1(const uint64_t *ibAddrs, const uint32_t *ibDwords,
	    uint32_t count, uint32_t *fenceOut);
	virtual IOReturn waitFence(uint32_t fence, uint32_t timeoutMs);
	virtual IOReturn waitFenceDeadlineNs(uint32_t fence, uint64_t deadlineContinuousNs);
	virtual bool     isFenceDone(uint32_t fence);
	virtual uint32_t completedFence(void);
	virtual uint32_t lastSubmittedFence(void);
	virtual uint64_t faultCount(void);
	virtual IOReturn getParam(uint32_t param, uint64_t *valueOut);

	/* G6: Display sleep GMU slumber + load-aware OPP DVFS. */
	void     onDisplaySleep(bool sleeping);
	IOReturn enterSlumber(void);
	IOReturn exitSlumber(void);
	void     handleDvfsTick(void);
	bool     isInSlumber(void) const { return fRtSlumber; }
	uint64_t slumberCount(void) const { return fSlumberCount; }
	uint64_t wakeCount(void) const { return fWakeCount; }
	uint32_t currentDvfsFreqIdx(void) const { return fDvfs.currentFreqIdx; }
	uint32_t currentDvfsBwIdx(void) const { return fDvfs.currentBwIdx; }
#if defined(SWEET_GPU_HOST_TEST)
	void     setHostNowMs(uint64_t ms) { fHostNowMs = ms; }
#endif

	/* Exposed so host tests can execute G0 recon & G1/G2/G3 bring-up synchronously. */
	void     runG0ReconWork(void);
	IOReturn runG1BringupSelfTest(bool runG2 = false);
	IOReturn runG3SelfTestAndPublish(void);
	void     handleGpuPrimaryInterrupt(void);

protected:
	static void ufsReadyTrampoline(void *ctx);
	static void reconWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void pmWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void dvfsWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void gpuInterruptAction(OSObject *target, void *refCon, IOService *nub, int source);
	static bool surfaceWaitTrampoline(void *ctx, uint32_t fence, uint32_t timeoutMs);

	IOReturn ensureRuntimeFirmwareLocked(void);
	IOReturn bringUpRuntimeHardwareLocked(bool isRecovery, bool isSlumberWake = false);
	void     tearDownRuntimeHardwareLocked(bool preserveUserDomain, bool cleanSlumber = false);
	IOReturn recoverFromHangLocked(void);
	IOReturn enterSlumberLocked(void);
	IOReturn exitSlumberLocked(void);
	void     pmWork(void);
	uint64_t nowMs(void) const;
	IOReturn setDvfsLevelLocked(uint32_t freqIdx, uint32_t bwIdx);
	void     armDvfsTimerLocked(uint32_t delayMs);
	void     cancelDvfsTimerLocked(void);
	void     dvfsOnSubmitLocked(void);
	IOReturn hwReprogramUserSmmu(void);
	void     hwUnprogramUserSmmuKeepDomain(uint32_t *userCbFsrOut);
	void     publishG3Services(void);
	void     unpublishG3Services(void);

	bool     parseAdtProperties(IOService *provider);
	void     loadRsccUcode(void);
	void     loadPdcUcode(void);
	bool     loadGmuFirmwareBlocks(const uint8_t *fwBuf, uint32_t fwLen,
	    uint8_t *icacheVa, uint8_t *dcacheVa);
	bool     pollGmuRegMask(uint32_t gmuDwordOff, uint32_t mask, uint32_t expected,
	    uint32_t timeoutUs, uint32_t *lastValOut = NULL);
	bool     pollCoreRegMask(uint32_t coreDwordOff, uint32_t mask, uint32_t expected,
	    uint32_t timeoutUs, uint32_t *lastValOut = NULL);
	IOReturn sendHfiSync(void *hfiVa, uint32_t *cmdWords, uint32_t dwords,
	    uint32_t ackOut[16], uint32_t *ackDwordsOut = NULL);
	IOReturn setOobGpu(bool enable, uint32_t hfiVer);
	IOReturn rsccPowerOnGpu(void);
	IOReturn rsccPowerOffGpu(void);
	IOReturn bootGmuAndPowerGx(const uint8_t *gmuFwBuf, uint32_t gmuFwLen,
	    void *icacheVa, void *dcacheVa, void *hfiVa,
	    const void *perfCmd, uint32_t perfDwords,
	    const void *bwCmd, uint32_t bwDwords,
	    uint32_t chipId, bool *oobHeldOut, bool *gmuRunningOut, bool *gmuHfiReadyOut,
	    uint32_t *initResOut, uint32_t *hfiVerOut, uint32_t *gmuFwVerOut,
	    uint32_t *gxPwrOut, uint32_t *rpmhStOut);
	void     initA640CoreRegs(void);
	IOReturn submitRingWptr(uint32_t wptr, void *ringVa, uint32_t ringBytes);
	IOReturn haltGbifAndResetCore(void);
	void     releaseResources(void);

	IOLock       *fLock;
	IOLock       *fRuntimeLock;
	/* Protects fMapDomainReady, fVaAlloc, fUserDomain, fUserSmmuActive, fUserCbToken.
	 * Strict lock order whenever both are held: fRuntimeLock -> fMapLock. */
	IOLock       *fMapLock;
	IOSimpleLock *fIrqLock;
	IOService    *fProvider;
	IOService    *fHakiosGpuSvc;
	IOService    *fAccelSvc;
	thread_call_t fReconCall;
	thread_call_t fPmCall;
	thread_call_t fDvfsCall;
	volatile bool fDisplaySleeping;
	bool          fRtSlumber;
	uint64_t      fSlumberCount;
	uint64_t      fWakeCount;
	IOQcomAdrenoDvfsState fDvfs;
	bool          fDvfsTimerArmed;
	uint64_t      fDvfsLastLogMs;
	uint64_t      fHostNowMs;
	uint32_t      fFenceWaitChan;
	bool          fGpuIrqRegistered;
	volatile bool fGpuIrqActive;
	uint32_t      fIrqCount;
	uint32_t      fLastIrqStatus;
	uint32_t      fLastCpIntStatus;
	uint32_t      fLastCpHwFault;
	bool          fZapLoaded;

	/* G3 Refcounted Persistent Runtime State (protected by fRuntimeLock). */
	uint32_t              fRuntimeUsers;
	bool                  fRuntimeOnline;
	bool                  fMapDomainReady;
	bool                  fRtCxOn;
	bool                  fRtSmmuOn;
	bool                  fRtUserSmmuOn;
	bool                  fRtMmioOn;
	bool                  fRtOobHeld;
	bool                  fRtGmuRunning;
	bool                  fRtGmuHfiReady;
	bool                  fRtGpuIrqOn;
	uint32_t              fRtHfiVer;
	uint32_t              fRtNextFence;
	volatile uint32_t     fRtLastSubmittedFence;
	volatile uint32_t     fRtCompletedFloor;
	volatile uint64_t     fRtFaultCount;
	uint32_t              fRtRingWptr;
	void                 *fRtHfiVa;
	void                 *fRtIcacheVa;
	void                 *fRtDcacheVa;
	void                 *fRtSqeVa;
	void                 *fRtRingVa;
	void                 *fRtScratchVa;
	uint8_t              *fRtGmuFwBuf;
	uint32_t              fRtGmuFwLen;
	uint8_t              *fRtSqeFwBuf;
	uint32_t              fRtSqeFwLen;
	uint8_t              *fRtZapMdtBuf;
	uint32_t              fRtZapMdtLen;
	uint8_t              *fRtZapB02Buf;
	uint32_t              fRtZapB02Len;
	void                 *fRtPerfCmd;
	void                 *fRtBwCmd;
	IOQcomGpuVaAllocator *fVaAlloc;
	bool                  fG3Done;
	bool                  fG3Ok;
	bool                  fSurfaceHookRegistered;

	/* G1 mapped MMIO windows (only active while CX is ON). */
	IOMemoryMap  *fCoreMap;
	IOMemoryMap  *fGmuMap;
	IOMemoryMap  *fPdcCfgMap;
	IOMemoryMap  *fPdcSeqMap;
	vm_offset_t   fCoreVirt;
	vm_offset_t   fGmuVirt;
	vm_offset_t   fPdcCfgVirt;
	vm_offset_t   fPdcSeqVirt;
	bool          fG1Mapped;
	bool          fPdcLoaded;
	bool          fRsccSleepDone;
	uint32_t      fHfiSeqNum;

#if !defined(SWEET_GPU_HOST_TEST)
	IOQcomGpuCC       *fGpuCc;
	IOQcomSMMU        *fGpuSmmu;
	IOQcomIommuDomain  fGmuDomain;
	bool               fGmuSmmuActive;
	uint32_t           fGmuCb;
	uint64_t           fGmuCbToken;
	uint32_t           fGmuSmr;
	uint64_t           fGmuSmrToken;
	IOQcomSmmuDmaBuffer fGmuDma[kIOQcomGmuDmaBufCount];
	IOQcomIommuDomain  fUserDomain;
	bool               fUserSmmuActive;
	uint32_t           fUserCb;
	uint64_t           fUserCbToken;
	uint32_t           fUserSmr;
	uint64_t           fUserSmrToken;
	IOQcomSmmuDmaBuffer fUserDma[kIOQcomUserDmaBufCount];
#endif

	uint32_t fMode;
	bool     fReady;
	bool     fStopping;
	bool     fSuperStarted;
	bool     fUfsCbRegistered;
	bool     fReconScheduled;
	bool     fReconDone;
	bool     fReconOk;
	bool     fG1Done;
	bool     fG1Ok;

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
	IOQcomAdrenoBcmInfo fCnocBcm[kIOQcomGpuCnocBcmCount];
	bool     fSqeOk;
	IOQcomAdrenoSqeInfo fSqe;
	bool     fGmuFwOk;
	IOQcomAdrenoGmuFwInfo fGmuFw;
	bool     fZapOk;
	IOQcomAdrenoZapInfo fZap;

	/* G1 GMU + GX bring-up observations. */
	uint32_t fGmuInitResult;
	uint32_t fHfiVersion;
	uint32_t fGmuFwVersion;
	uint32_t fGxPwrClkStatus;
	uint32_t fRpmhPowerState;
	uint32_t fRbbmStatus;
	uint32_t fRbbmStatus3;
	uint32_t fRbbmInt0;
	uint32_t fSleepGxPwrClk;
	uint32_t fSmmuGfsr;
	uint32_t fSmmuCbFsr;
	bool     fG2Done;
	bool     fG2Ok;
	uint32_t fSecvidTrustAfter;
	uint32_t fG2IrqCount;
	uint32_t fG2LastIrqStatus;
	uint32_t fG2MemWriteReadback;
	uint32_t fG2FenceReadback;
	uint32_t fG2BlitPixelsOk;
	uint32_t fG2BlitFirstBad;
	bool     fG2RecoverOk;
	uint32_t fG2RecoverMagic;
	uint32_t fSmmuUserCbFsr;
	uint32_t fWrites;

	static IOQcomSingletonSlot<IOQcomAdreno640> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#ifdef __cplusplus
extern "C" {
#endif
void sweet_gpu_on_display_sleep(bool sleeping);
#ifdef __cplusplus
}
#endif

#endif /* IOQCOM_ADRENO640_H */
