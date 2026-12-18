/*
 * Qualcomm SM8150 Peripheral Image Loader (IOQcomPIL) — P0 Core + P1 Live ADSP Bring-Up.
 *
 * ADT-matched singleton (/arm-io/qcom-pil, "qcom,sm8150-pil"):
 *   - Strict LG G8X (mh2lm) +18 MiB shifted PIL carve-out table (sm8150-mh2lm_common.dtsi):
 *       0: adsp    (PAS  1, 0x8BE00000,  34 MiB, image/adsp,    SMP2P/GLINK edge 1)
 *       1: modem   (PAS  4, 0x8E000000, 160 MiB, image/modem,   SMP2P/GLINK edge 0)
 *       2: slpi    (PAS 12, 0x98500000,  20 MiB, image/slpi,    SMP2P/GLINK edge 2)
 *       3: cdsp    (PAS 18, 0x99B00000,  20 MiB, image/cdsp,    SMP2P/GLINK edge 3)
 *       4: venus   (PAS  9, 0x98000000,   5 MiB, image/venus,   no edge)
 *       5: ipa_fws (PAS 15, 0x99900000,  64 KiB, image/ipa_fws, no edge)
 *   - Read-only FAT16/FAT32 parser (8.3 + VFAT LFN) reading directly from UFS LUN 4 `modem_a`
 *     via IOQcomUFS (zero writes, zero RAM-disk firmware copies).
 *   - ELF32/ELF64 split-MDT parser & hard carve-out bounds verifier.
 *   - Full PAS lifecycle state machine:
 *     SMP2P reload fence -> single-writer SweetRPMh cx.lvl TURBO proxy vote -> QMP load_state=on
 *     -> SCM pasInitImage (FlushPoC + dsb sy) -> pasMemSetup -> WCOMB segment load -> GLINK
 *     prepareEdge -> pasAuthAndReset -> GLINK startEdgeIfNeeded -> SMP2P READY/HANDOVER/FATAL
 *     (SMEM 423 crash dump on FATAL) -> cx.lvl proxy unvote -> QRTR service discovery -> clean
 *     DSP_STOP -> STOP_ACK -> GLINK reset -> pasShutdown -> QMP load_state=off on reboot/stop.
 *   - Boot-arg `sweetpil`: 0=disabled, 1=P0 read-only dry-run only, 2=P0 + P1 live ADSP (default).
 */
#ifndef IOQCOM_PIL_H
#define IOQCOM_PIL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "IOQcomSCM.h"
#include "IOQcomQMP.h"
#include "IOQcomSMP2P.h"
#include "IOQcomGLINK.h"
#include "IOQcomQRTR.h"

class SweetRPMh;
class IOQcomModemServices;

enum : uint32_t {
	kIOQcomPilAbiVersion          = 1u,
	kIOQcomPilSubsysCount         = 6u,
	kIOQcomPilNoEdge              = 0xffffffffu,

	/* Subsystem indices. */
	kIOQcomPilSubsysAdsp          = 0u,
	kIOQcomPilSubsysModem         = 1u,
	kIOQcomPilSubsysSlpi          = 2u,
	kIOQcomPilSubsysCdsp          = 3u,
	kIOQcomPilSubsysVenus         = 4u,
	kIOQcomPilSubsysIpaFws        = 5u,

	/* Qualcomm MDT ELF program header flags (include/linux/soc/qcom/mdt_loader.h). */
	kIOQcomPilElfPtLoad           = 1u,
	kIOQcomPilMdtTypeMask         = (7u << 24),
	kIOQcomPilMdtTypeHash         = (2u << 24),
	kIOQcomPilMdtRelocatable      = (1u << 27),

	/* Parser & loader safety limits. */
	kIOQcomPilMaxMdtBytes         = (256u * 1024u),
	kIOQcomPilMaxLoadSegs         = 64u,
	kIOQcomPilDefaultReadyMs      = 8000u,
	kIOQcomPilMpssReadyMs         = 15000u,
	kIOQcomPilDefaultStopMs       = 3000u,
	kIOQcomPilProxyCxTurboLevel   = 384u,

	/* SMEM crash reason item IDs (sm8150.dtsi qcom,smem-id). */
	kIOQcomPilSmemCrashModem      = 421u,
	kIOQcomPilSmemMicrodumpModem  = 611u,
	kIOQcomPilSmemCrashAdsp       = 423u,
	kIOQcomPilSmemCrashSlpi       = 424u,
	kIOQcomPilSmemCrashCdsp       = 425u,
};

struct IOQcomPilSubsysConfig {
	const char *name;
	const char *fwStem;        /* e.g. "image/adsp" -> "image/adsp.mdt" + ".bNN" */
	const char *qmpName;       /* AOSS QMP load_state name, or NULL */
	uint32_t    pasId;
	uint64_t    carveBase;     /* Strict LG G8X (+18 MiB) physical base */
	uint64_t    carveSize;     /* Strict LG G8X carve-out size */
	uint32_t    smp2pEdge;     /* 0..3 or kIOQcomPilNoEdge */
	uint32_t    glinkEdge;     /* 0..3 or kIOQcomPilNoEdge */
	uint32_t    proxyCxLevel;  /* Required cx.lvl raw level during boot (384=TURBO) */
	uint32_t    proxyMssLevel; /* Required mss.lvl raw level during boot (384 for MPSS) */
	uint32_t    crashSmemItem; /* SMEM item ID for fatal crash string (423 for ADSP) */
	uint32_t    smemHost;      /* SMEM remote host ID for private partition lookup */
};

struct IOQcomPilElfSeg {
	uint16_t phIndex;
	uint32_t flags;
	uint64_t paddr;
	uint64_t offset;
	uint64_t filesz;
	uint64_t memsz;
	uint64_t relOffset;        /* Byte offset inside carve-out region */
};

struct IOQcomPilElfPlan {
	uint8_t          elfClass;       /* 32 or 64 */
	bool             relocatable;
	bool             isSplit;
	uint16_t         phnum;
	uint32_t         loadSegCount;
	uint64_t         minAddr;
	uint64_t         maxAddr;
	uint64_t         memSpan;
	uint64_t         totalFileBytes;
	IOQcomPilElfSeg  segs[kIOQcomPilMaxLoadSegs];
};

struct IOQcomPilDryRunReport {
	bool     ok;
	bool     filesOk;
	uint8_t  elfClass;
	bool     relocatable;
	bool     isSplit;
	uint32_t mdtBytes;
	uint32_t loadSegCount;
	uint32_t segFilesChecked;
	uint64_t minAddr;
	uint64_t maxAddr;
	uint64_t memSpan;
	uint64_t totalFileBytes;
	IOReturn status;
};

struct IOQcomPilSubsysState {
	bool     booted;
	bool     booting;
	bool     dryRunDone;
	bool     dryRunOk;
	bool     handoverSeen;
	bool     fatalSeen;
	uint32_t bootCount;
	uint32_t shutdownCount;
	uint32_t qrtrServiceCount;
	IOReturn lastError;
};

/* Read-only byte-range callback for FAT16/32 partition access (no write path!). */
typedef IOReturn (*IOQcomPilPartReadFn)(void *ctx, uint64_t byteOff, void *buf, uint32_t len);
typedef void (*IOQcomPilDirEnumFn)(void *ctx, const char *name, uint32_t size);

/* Read-only FAT16/FAT32 volume parser (8.3 + VFAT LFN, case-insensitive). */
class IOQcomFatVolume
{
public:
	IOQcomFatVolume(void);

	IOReturn mount(IOQcomPilPartReadFn readFn, void *readCtx);
	bool     isMounted(void) const { return fMounted; }
	uint8_t  fatBits(void) const { return fFatBits; }
	uint32_t clusterBytes(void) const { return fClusterBytes; }
	uint32_t totalClusters(void) const { return fTotalClusters; }

	IOReturn statFile(const char *path, uint32_t *sizeOut,
	    uint32_t *startClusterOut = NULL, bool *isDirOut = NULL) const;
	IOReturn readFile(const char *path, void *dst, uint32_t dstCap,
	    uint32_t *actualOut = NULL) const;
	IOReturn readFileRange(const char *path, uint64_t offset, void *dst, uint32_t len,
	    uint32_t *actualOut = NULL) const;
	IOReturn countDirFiles(const char *dirPath, uint32_t *countOut) const;
	IOReturn forEachDirFile(const char *dirPath, IOQcomPilDirEnumFn cb, void *ctx) const;

private:
	IOReturn readAt(uint64_t off, void *buf, uint32_t len) const;
	IOReturn nextCluster(uint32_t cluster, uint32_t *nextOut, bool *isEocOut) const;
	uint64_t clusterToByteOffset(uint32_t cluster) const;
	IOReturn lookupInDir(uint32_t dirCluster, bool isFat16Root, const char *component,
	    uint32_t *sizeOut, uint32_t *clusterOut, bool *isDirOut) const;

	IOQcomPilPartReadFn fReadFn;
	void               *fReadCtx;
	bool                fMounted;
	uint8_t             fFatBits;          /* 16 or 32 */
	uint16_t            fBytesPerSector;
	uint8_t             fSectorsPerCluster;
	uint32_t            fClusterBytes;
	uint32_t            fReservedSectors;
	uint8_t             fNumFats;
	uint32_t            fRootEntryCount;
	uint32_t            fFatSizeSectors;
	uint32_t            fRootDirSectors;
	uint32_t            fFirstDataSector;
	uint32_t            fRootCluster;      /* FAT32 only */
	uint32_t            fTotalClusters;
};

/* Standalone ELF32/ELF64 split-MDT parser & hard LG G8X carve-out verifier. */
IOReturn ioQcomPilParseAndValidateMdt(const void *mdtData, uint32_t mdtLen,
    uint64_t carveBase, uint64_t carveSize, IOQcomPilElfPlan *planOut);

/* Standalone QMI DMS_GET_MAC_ADDRESS_RESP (0x005c) TLV decoder (rejects multicast/zero MAC). */
bool ioQcomPilDecodeDmsMacResp(const void *tlvData, uint32_t tlvLen,
    uint8_t macOut[6], uint16_t *qmiErrOut = NULL);

/* Sliding-window SSR rate limiter: allows up to maxInWindow restarts per windowNs (e.g. 4 / 60s). */
enum : uint32_t {
	kIOQcomPilSsrWindowMax = 4u,
};
static constexpr uint64_t kIOQcomPilSsrWindowNs = 60ULL * 1000000000ULL;

bool ioQcomPilAllowSsrWindow(uint64_t *timestampsNs, uint32_t capacity,
    uint64_t nowNs, uint64_t windowNs, uint32_t *recentCountOut = NULL);

class IOQcomQmiClient;

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomPIL : public IOService
{
	OSDeclareDefaultStructors(IOQcomPIL)

public:
	static IOQcomPIL *copyController(void);
	static const IOQcomPilSubsysConfig *subsysConfig(uint32_t subsysIdx);
	void requestPostOnlineBandClamp(uint32_t delayMs = 0u);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;
#if !defined(SWEET_PIL_HOST_TEST)
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
#endif

	/* Read-only dry-run audit of a subsystem's .mdt + all .bNN files in modem_a. */
	IOReturn dryRunSubsystem(uint32_t subsysIdx, IOQcomPilDryRunReport *reportOut = NULL);

	/* Live PAS boot (requires mode >= 2 or explicit call; enforces SMP2P reload fence). */
	IOReturn bootSubsystem(uint32_t subsysIdx,
	    uint32_t readyTimeoutMs = kIOQcomPilDefaultReadyMs,
	    bool allowSsrOverride = false);

	/* B3: Dry-run & authenticate SM8150 ipa_fws (PAS 15 @ LG G8X 0x99900000/64 KiB). */
	IOReturn bootIpaFirmware(void);

	/* Clean PAS shutdown (enforces mandatory SMP2P DSP_STOP -> STOP_ACK fence unless alreadyCrashed). */
	IOReturn shutdownSubsystem(uint32_t subsysIdx,
	    uint32_t stopTimeoutMs = kIOQcomPilDefaultStopMs,
	    bool alreadyCrashed = false);

	IOReturn copySubsysState(uint32_t subsysIdx, IOQcomPilSubsysState *out);

	/* Return factory WLAN MAC queried from MPSS QMI DMS (0x005c), if available. */
	bool copyFactoryWlanMac(uint8_t out[6]);

	/* Read-only modem_a FAT access for P3 host services (PD-Mapper .jsn & TFTP). */
	IOReturn statModemFile(const char *relPath, uint32_t *sizeOut);
	IOReturn readModemFile(const char *relPath, void *dst, uint32_t dstCap,
	    uint32_t *actualOut = NULL);
	IOReturn readModemFileRange(const char *relPath, uint64_t offset, void *dst, uint32_t len,
	    uint32_t *actualOut = NULL);
	IOReturn forEachModemDirFile(const char *dirPath, IOQcomPilDirEnumFn cb, void *ctx);

	/* Trigger UFS-ready dry-run (called via UFS callback or host tests). */
	void notifyUfsReady(void);

	/* Virtual hooks for host unit & mutation tests (strictly no ml_io_map). */
	virtual IOReturn readModemPartition(uint64_t byteOff, void *buf, uint32_t len);
	virtual void    *mapCarveout(uint64_t physBase, uint64_t size, void **handleOut);
	virtual void     unmapCarveout(void *va, uint64_t size, void *handle);
	virtual IOReturn allocMdtDma(uint32_t size, void **vaOut, uint64_t *paOut, void **handleOut);
	virtual void     freeMdtDma(void *handle);
	virtual void     flushDmaRange(void *va, uint32_t size);
	virtual IOReturn setProxyCxFloor(uint32_t subsysIdx, uint32_t minRawLevel);
	virtual IOReturn setProxyMssFloor(uint32_t subsysIdx, uint32_t minRawLevel);
	virtual void     dumpCrashReason(uint32_t subsysIdx);
	virtual bool     waitForBootDeps(uint32_t subsysIdx);
	virtual void     logPostBootDiscovery(uint32_t subsysIdx);
	virtual IOReturn queryModemDms(uint32_t dmsNode, uint32_t dmsPort);
	virtual IOReturn probeModemBasebandB0(uint32_t dmsNode, uint32_t dmsPort, const char *tag = "boot");

	/* Shutdown all currently booted subsystems cleanly (called on reboot/halt). */
	void             shutdownAllBooted(uint32_t stopTimeoutMs = 1500u);

protected:
	static void ufsReadyTrampoline(void *ctx);
	static void dryRunWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void bbProbeDelayedTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void bandClampTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	void        applyCalibratedLteBandClamp(const char *tag);
	static void modemSsrTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void modemSmp2pTrampoline(void *ctx, uint32_t edgeIdx, const char *entryName,
	    uint32_t oldVal, uint32_t newVal);
	static void adspSysmonIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	static void adspGlinkSsrRxTrampoline(void *ctx, uint32_t edgeIdx,
	    const char *channelName, const void *data, uint32_t len);
	static IOReturn fatReadAdapter(void *ctx, uint64_t byteOff, void *buf, uint32_t len);

	IOReturn ensureFatMountedLocked(void);
	void     runDryRunWork(void);
	void     runModemSsrWork(void);
	void     handleModemSmp2p(uint32_t edgeIdx, const char *entryName,
	    uint32_t oldVal, uint32_t newVal);
	void     shutdown(void);
	void     releaseResources(void);
	void     parseAdtCarveouts(IOService *provider);

	IOLock               *fLock;
	IOService            *fProvider;
	SweetRPMh            *fRpmh;
	uint64_t              fRpmhClient;
	IOQcomModemServices  *fModemServices;
	bool                  fP3Enabled;
	thread_call_t         fDryRunCall;
	thread_call_t         fBbProbeCall;
	thread_call_t         fBandClampCall;
	thread_call_t         fModemSsrCall;
	IOQcomQmiClient      *fAdspSysmonCli;
	IOSimpleLock         *fSysmonIndLock;
	uint32_t              fSysmonIndWaitChan;
	uint32_t              fSysmonIndSeq;
	uint32_t              fGlinkSsrAckSeq;
	bool                  fAdspGlinkSsrRegistered;
	uint64_t              fModemSsrWindowNs[kIOQcomPilSsrWindowMax];
	uint32_t              fBbDmsNode;
	uint32_t              fBbDmsPort;
	uint32_t              fBbProbeStep;
	uint32_t              fModemSsrCount;
	bool                  fModemSsrInFlight;
	bool                  fModemSmp2pRegistered;
	void                 *fCachedMdtHandle;
	void                 *fCachedMdtVa;
	uint64_t              fCachedMdtPa;
	uint32_t              fCachedMdtCap;
	IOQcomFatVolume       fFat;

	uint32_t              fMode;          /* 0=disabled, 1=P0 dry-run RO, 2=P1 live ADSP, 3=ADSP+MPSS */
	uint32_t              fBbMode;        /* sweetbb: 0=off, 1=B0 read-only QMI probe (default) */
	bool                  fReady;
	bool                  fStopping;
	bool                  fSuperStarted;
	bool                  fPmInitialized;
	uint32_t              fPmPowerState;
	bool                  fUfsCbRegistered;
	bool                  fDryRunScheduled;
	bool                  fDryRunComplete;
	bool                  fWlanMacValid;
	uint8_t               fWlanMac[6];
	IOQcomPilSubsysConfig fSubsysCfg[kIOQcomPilSubsysCount];
	IOQcomPilSubsysState  fStates[kIOQcomPilSubsysCount];

private:
	static IOQcomSingletonSlot<IOQcomPIL> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#ifdef __cplusplus
extern "C" {
#endif
#if defined(ARM64_BOARD_CONFIG_MH2LM)
void sweet_pil_shutdown_all(void);
#endif
#ifdef __cplusplus
}
#endif

#endif /* IOQCOM_PIL_H */
