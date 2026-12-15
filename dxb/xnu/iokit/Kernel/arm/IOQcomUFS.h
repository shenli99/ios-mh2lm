/*
 * Qualcomm SM8150 unified UFS host controller IOService (U1).
 *
 * Replaces the split IOQcomUFSHCI shell + raw-MMIO sweet_ufs.c hardware layer
 * with a single ADT-matched IOService (/arm-io/ufshci, "qcom,sm8150-ufshci"):
 *   - Single MMIO owner for UFSHCI 3.0 registers (0x01d84000 / 0x3000),
 *     strictly 0 MMIO writes at start(); hardware takeover happens in
 *     activateStorage().
 *   - IOBlockStorageDevice-style block I/O interface (doSyncReadWrite,
 *     doAsyncReadWrite, doSynchronizeCache, reportBlockSize/MaxTransfer/SSD/QD)
 *     so a thin IOStorageFamily adapter can be wrapped later with zero rewrite.
 *   - Multi-LUN GPT scanner (LUN 0, LUN 4 firmware, LUN 5 EFS/NV) with
 *     default read-only policy, boot-arg write whitelist (ufsrw=1 +
 *     ufsrwparts=<p1>,<p2>,...), immutable bootloader/golden-EFS hard-RO
 *     blacklist, and last-gate UTRL doorbell write authorization.
 *   - Hardware Auto-Hibernate8 (AHIT 0x18), UniPro local DME_GET link probe,
 *     and U0/U1 performance telemetry.
 */
#ifndef IOQCOM_UFS_H
#define IOQCOM_UFS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sweet_ufs_part_info {
	uint8_t  lun;
	uint8_t  writable;
	uint8_t  hard_ro;
	uint8_t  reserved;
	uint64_t first_block;   /* 4 KiB physical UFS blocks */
	uint64_t block_count;
	char     name[40];
} sweet_ufs_part_info_t;

typedef struct sweet_ufs_stats {
	uint64_t rd_cmds, rd_bytes, rd_us, rd_max_us;
	uint64_t wr_cmds, wr_bytes, wr_us, wr_max_us;
	uint64_t sync_cmds, sync_us, sync_max_us;
	uint64_t log_sync_cmds, log_sync_us;
	uint64_t lock_waits, lock_wait_us, lock_wait_max_us;
	uint64_t write_refusals;
	uint64_t irq_cmds, poll_cmds, irq_hits, irq_spurious, irq_errors;
	uint64_t sg_cmds, bounce_cmds, sg_bytes, slot_waits;
	uint32_t max_inflight;
	uint32_t queue_depth;
	uint32_t desc_wcomb;
	uint32_t irq_active;
	uint32_t direct_sg;
	uint32_t link_tx_lanes;
	uint32_t link_rx_lanes;
	uint32_t link_gear;
	uint32_t link_series;
	uint64_t lat_hist[5];   /* <100us, <500us, <2ms, <10ms, >=10ms */
} sweet_ufs_stats_t;

/* C facade consumed by BSD sweet_ufs.c bridge and future PIL/RMTFS kernel callers. */
int  sweet_ufs_ctrl_is_active(void);
int  sweet_ufs_ctrl_activate_root(sweet_ufs_part_info_t *root_out, int *ssd_attrs_out);
int  sweet_ufs_ctrl_rw_bytes(uint8_t lun, uint64_t part_first_blk, uint64_t part_nblocks,
    uint64_t byte_off, void *buf, uint32_t len, int is_write);
int  sweet_ufs_ctrl_read_blocks(uint8_t lun, uint64_t abs_lba, uint32_t count, void *buf);
int  sweet_ufs_ctrl_write_blocks(uint8_t lun, uint64_t abs_lba, uint32_t count, const void *buf);
int  sweet_ufs_ctrl_sync_cache(uint8_t lun, int from_log_thread);
int  sweet_ufs_ctrl_find_partition(const char *name, int lun_filter, sweet_ufs_part_info_t *out);
int  sweet_ufs_ctrl_read_partition(const char *name, uint64_t byte_off, void *buf,
    uint32_t len, uint32_t *actual_out);
int  sweet_ufs_ctrl_get_stats(sweet_ufs_stats_t *out);
uint32_t sweet_ufs_ctrl_max_transfer_bytes(void);
uint32_t sweet_ufs_ctrl_block_size(void);
uint32_t sweet_ufs_ctrl_command_pool_size(void);
int  sweet_ufs_ctrl_enable_ah8(void);
void sweet_ufs_ctrl_disable_ah8(const char *reason);
int  sweet_ufs_ctrl_register_ready_callback(void (*cb)(void *ctx), void *ctx);
void sweet_ufs_ctrl_unregister_ready_callback(void (*cb)(void *ctx), void *ctx);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <mach/vm_param.h>

enum : uint32_t {
	kIOQcomUfsAbiVersion     = 1u,
	kIOQcomUfsMinRegSize     = 0x3000u,
	kIOQcomUfsBlockSize      = 4096u,
	kIOQcomUfsBounceSize     = (1u << 20),
	kIOQcomUfsPrdtChunk      = (256u << 10),
	kIOQcomUfsPrdtMax        = 128u,        /* 128 PRDT entries/slot => up to 2 MiB of 16 KiB pages */
	kIOQcomUfsMaxSlots       = 32u,
	kIOQcomUfsUcdStride      = 3072u,       /* 512 cmd + 512 resp + 128*16 prdt = 3072 B (1024 B aligned) */
	kIOQcomUfsDescUtrlOff    = 0x0000u,     /* 32 x 32 B = 1 KiB (1 KiB aligned) */
	kIOQcomUfsDescUcdOff     = 0x1000u,     /* 32 x 3072 B = 96 KiB -> ends at 0x19000 */
	kIOQcomUfsDescTotalSize  = 0x20000u,    /* 128 KiB WCOMB descriptor ring (8 x 16 KiB pages) */
	kIOQcomUfsMaxPartitions  = 160u,
	kIOQcomUfsCommandPool    = 32u,         /* U3: full 32-slot parallel UTRL */
	kIOQcomUfsIntId          = 297u,        /* GIC SPI 265 */

	/* UFSHCI 2.1/3.0 registers. */
	kIOQcomUfsRegCap         = 0x00u,
	kIOQcomUfsRegVer         = 0x08u,
	kIOQcomUfsRegHcddid      = 0x10u,
	kIOQcomUfsRegHcpmid      = 0x14u,
	kIOQcomUfsRegAhit        = 0x18u,
	kIOQcomUfsRegIs          = 0x20u,
	kIOQcomUfsRegIe          = 0x24u,
	kIOQcomUfsRegHcs         = 0x30u,
	kIOQcomUfsRegHce         = 0x34u,
	kIOQcomUfsRegUtrlba      = 0x50u,
	kIOQcomUfsRegUtrlbau     = 0x54u,
	kIOQcomUfsRegUtrldbr     = 0x58u,
	kIOQcomUfsRegUtrlclr     = 0x5cu,
	kIOQcomUfsRegUtrlrsr     = 0x60u,
	kIOQcomUfsRegUtmrldbr    = 0x78u,
	kIOQcomUfsRegUicCmd      = 0x90u,
	kIOQcomUfsRegUicArg1     = 0x94u,
	kIOQcomUfsRegUicArg2     = 0x98u,
	kIOQcomUfsRegUicArg3     = 0x9cu,

	/* IS (0x20) / IE (0x24) status & interrupt-enable bits. */
	kIOQcomUfsIsUtrcsBit     = (1u << 0),   /* UTRL Completion Status */
	kIOQcomUfsIsUpmsBit      = (1u << 4),   /* UIC Power Mode Status */
	kIOQcomUfsIsUhesBit      = (1u << 5),   /* UIC Hibernate Enter Status */
	kIOQcomUfsIsUhxsBit      = (1u << 6),   /* UIC Hibernate Exit Status */
	kIOQcomUfsIsUccsBit      = (1u << 10),  /* UIC Command Completion Status */
	kIOQcomUfsIsSbfesBit     = (1u << 11),  /* System Bus Fatal Error */
	kIOQcomUfsIsHcfesBit     = (1u << 12),  /* Host Controller Fatal Error */
	kIOQcomUfsIsUtpesBit     = (1u << 16),  /* UTP Error */
	kIOQcomUfsIsDfesBit      = (1u << 17),  /* Device Fatal Error */
	kIOQcomUfsIsErrMask      = (kIOQcomUfsIsSbfesBit | kIOQcomUfsIsHcfesBit |
	                            kIOQcomUfsIsUtpesBit | kIOQcomUfsIsDfesBit),
	/* Deliberately omit UHES/UHXS from REG_IE so idle Hibern8 never wakes C4 CPUs. */
	kIOQcomUfsIeEnableMask   = (kIOQcomUfsIsUtrcsBit | kIOQcomUfsIsErrMask),

	/* AH8 policy bounds (scale=3 => 1 ms ticks). */
	kIOQcomUfsAhitScale1Ms   = 3u,
	kIOQcomUfsAh8DefaultMs   = 150u,
	kIOQcomUfsAh8MinMs       = 10u,
	kIOQcomUfsAh8MaxMs       = 1000u,
	kIOQcomUfsMinAh8Ver      = 0x210u,

	/* CAP (0x00) bitfields (UFSHCI 2.1/3.0 spec). */
	kIOQcomUfsCapNutrsMask   = 0x1fu,
	kIOQcomUfsCapNutmrsSh    = 16u,
	kIOQcomUfsCapNutmrsMsk   = 0x7u,
	kIOQcomUfsCapAh8Bit      = (1u << 23),  /* AUTOH8: Auto-Hibernate8 Support */
	kIOQcomUfsCap64AsBit     = (1u << 24),
	kIOQcomUfsCapOodBit      = (1u << 25),
	kIOQcomUfsCapUicDmeBit   = (1u << 26),
	kIOQcomUfsCapCryptoBit   = (1u << 28),  /* CS: Crypto Support */

	/* AHIT (0x18) bitfields. */
	kIOQcomUfsAhitValMask    = 0x3ffu,
	kIOQcomUfsAhitScaleSh    = 10u,
	kIOQcomUfsAhitScaleMsk   = 0x7u,

	/* HCS (0x30) bitfields. */
	kIOQcomUfsHcsDpBit       = (1u << 0),
	kIOQcomUfsHcsUtrlRdy     = (1u << 1),
	kIOQcomUfsHcsUtmrlRdy    = (1u << 2),
	kIOQcomUfsHcsUcRdy       = (1u << 3),
	kIOQcomUfsHcsUpmcrsSh    = 8u,
	kIOQcomUfsHcsUpmcrsMsk   = 0x7u,

	/* HCE (0x34) bitfield. */
	kIOQcomUfsHceEnableBit   = (1u << 0),

	/* UIC DME_GET / DME_SET & UniPro PA attributes. */
	kIOQcomUfsUicDmeGet      = 0x01u,
	kIOQcomUfsUicDmeSet      = 0x02u,
	kIOQcomUfsUpmcrsOk       = 0x00u,
	kIOQcomUfsUpmcrsLocal    = 0x01u,
	kIOQcomUfsPaAvailTxLanes = 0x1520u,
	kIOQcomUfsPaAvailRxLanes = 0x1540u,
	kIOQcomUfsPaActTxLanes   = 0x1560u,
	kIOQcomUfsPaConnTxLanes  = 0x1561u,
	kIOQcomUfsPaTxGear       = 0x1568u,
	kIOQcomUfsPaTxTerm       = 0x1569u,
	kIOQcomUfsPaHsSeries     = 0x156au,
	kIOQcomUfsPaPwrMode      = 0x1571u,
	kIOQcomUfsPaActRxLanes   = 0x1580u,
	kIOQcomUfsPaConnRxLanes  = 0x1581u,
	kIOQcomUfsPaRxGear       = 0x1583u,
	kIOQcomUfsPaRxTerm       = 0x1584u,
	kIOQcomUfsPaMaxRxHsGear  = 0x1587u,
	kIOQcomUfsPaPwrModeUd0   = 0x15b0u,
	kIOQcomUfsPaPwrModeUd1   = 0x15b1u,
	kIOQcomUfsPaPwrModeUd2   = 0x15b2u,
	kIOQcomUfsPaTxHsAdapt    = 0x15d4u,
	kIOQcomUfsPaNoAdapt      = 0x03u,
	kIOQcomUfsDmeLocalFc0    = 0xd041u,
	kIOQcomUfsDmeLocalTc0    = 0xd042u,
	kIOQcomUfsDmeLocalAfc0   = 0xd043u,
	kIOQcomUfsDlFc0Def       = 8191u,
	kIOQcomUfsDlTc0Def       = 65535u,
	kIOQcomUfsDlAfc0Def      = 32767u,
};

enum IOQcomUfsPmAttachState : uint32_t {
	kIOQcomUfsPmDetached = 0u,
	kIOQcomUfsPmDeferred = 1u,
	kIOQcomUfsPmAttached = 2u,
	kIOQcomUfsPmStopped  = 3u,
	kIOQcomUfsPmFailed   = 4u,
};

struct IOQcomUfsSnapshot {
	uint64_t basePa;
	uint64_t regSize;
	uint32_t cap;
	uint32_t ver;
	uint32_t hcddid;
	uint32_t hcpmid;
	uint32_t ahit;
	uint32_t isReg;
	uint32_t ieReg;
	uint32_t hcs;
	uint32_t hce;
	uint32_t nutrs;
	uint32_t nutmrs;
	uint32_t ahitTimerVal;
	uint32_t ahitTimerScale;
	uint32_t upmcrs;
	bool     cap64As;
	bool     capAh8;
	bool     capCrypto;
	bool     ahitEnabled;
	bool     hceEnabled;
	bool     devicePresent;
	bool     utrlReady;
	bool     utmrlReady;
	bool     uicCmdReady;
	bool     ah8Configured;
	uint32_t ah8IdleMs;
	uint32_t hibern8Enters;
	uint32_t hibern8Exits;
	uint32_t ahitWriteCount;
	bool     storageActive;
	bool     descWcomb;
	bool     irqEnabled;
	bool     directSgEnabled;
	uint32_t queueDepth;
	uint32_t maxInFlight;
	uint32_t linkTxLanes;
	uint32_t linkRxLanes;
	uint32_t linkGear;
	uint32_t linkSeries;
	uint32_t partitionCount;
	uint32_t writablePartitionCount;
	bool     ready;
};

struct IOQcomUfsPowerPlaneState {
	uint32_t attachState;
	uint32_t powerStates;
	uint32_t currentState;
	uint32_t onCallbacks;
	uint32_t refusedTransitions;
	IOReturn lastRefusal;
	bool     pmInitialized;
	bool     joinedTree;
	bool     registeredDriver;
	bool     registryConnected;
	bool     offSupported;
	char     parentName[32];
};

typedef void (*IOQcomUFSCompletion)(void *context, IOReturn status, uint64_t actualByteCount);

class IONotifier;

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomUFS : public IOService {
	OSDeclareDefaultStructors(IOQcomUFS);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	static IOQcomUFS  *copyController(void);
	static IONotifier *watchController(bool (*cb)(void *ctx, IOQcomUFS *ctrl), void *ctx);
	static IOQcomUFS  *waitForController(uint64_t timeoutNs = 10000000000ULL);
	static int         registerReadyCallback(void (*cb)(void *ctx), void *ctx);
	static void        unregisterReadyCallback(void (*cb)(void *ctx), void *ctx);
	static uint32_t encodeAhitMs(uint32_t idleMs);
	static bool     isHardReadOnlyPartitionName(const char *name);
	static bool     csvListContainsName(const char *csv, const char *name);

	/* Activate DMA/UTRL takeover, UniPro probe, multi-LUN GPT scan & AH8 (idempotent). */
	IOReturn activateStorage(sweet_ufs_part_info_t *rootOut = NULL, bool *ssdAttrsOut = NULL);

	/* IOBlockStorageDevice-style core block interface (ready for future IOStorageFamily wrapper). */
	IOReturn reportBlockSize(uint64_t *blockSizeOut) const;
	IOReturn reportMaxReadTransfer(uint64_t *maxBytesOut) const;
	IOReturn reportMaxWriteTransfer(uint64_t *maxBytesOut) const;
	IOReturn reportIsSolidState(bool *isSsdOut) const;
	IOReturn reportCommandPoolSize(uint32_t *depthOut) const;

	IOReturn doSyncReadWrite(uint8_t lun, uint64_t blockStart, uint32_t blockCount,
	    void *buffer, bool isWrite);
	IOReturn doAsyncReadWrite(uint8_t lun, uint64_t blockStart, uint32_t blockCount,
	    void *buffer, bool isWrite, IOQcomUFSCompletion completion, void *context);
	IOReturn doSynchronizeCache(uint8_t lun, bool fromLogThread = false);

	/* Byte-addressed partition I/O (handles 512-byte logical offsets & RMW edges). */
	IOReturn doReadWritePartitionBytes(uint8_t lun, uint64_t partFirstBlock, uint64_t partBlockCount,
	    uint64_t byteOffset, void *buffer, uint32_t byteLen, bool isWrite);

	/* Multi-LUN GPT partition lookup & safe read-only kernel reader (for PIL/RMTFS). */
	IOReturn findPartition(const char *name, int lunFilter, sweet_ufs_part_info_t *out);
	IOReturn readPartitionBytes(const char *name, uint64_t byteOffset, void *buffer,
	    uint32_t byteLen, uint32_t *actualOut = NULL);

	/* Auto-Hibernate8 control & observability. */
	IOReturn enableAutoHibernate(uint32_t idleMs = kIOQcomUfsAh8DefaultMs);
	IOReturn disableAutoHibernate(const char *reason);
	void     observeInterruptStatus(uint32_t isVal);

	/* Telemetry & snapshots. */
	IOReturn copySnapshot(IOQcomUfsSnapshot *out);
	IOReturn copyStats(sweet_ufs_stats_t *out);
	IOReturn copyPowerPlaneState(IOQcomUfsPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomUfsPowerPlaneState *out);

private:
	IOLock      *fLock;        /* Control-plane only (activate/AH8/shutdown) */
	IOLock      *fBounceLock;  /* Fallback bounce/RMW I/O only (bypassed by direct SG-PRDT) */
	IOLock      *fPmLock;
	IOSimpleLock *fSlotLock;   /* <1 us fast-path lock for 32-slot bitmap + doorbell + IRQ wakeup */
	IOService   *fProvider;
	IOService   *fPmProvider;

	uint64_t     fBasePa;
	uint64_t     fRegSize;
	vm_offset_t  fBase;

	/* Separate 128 KiB WCOMB descriptor pool (32 UTRDs + 32 UCDs) and 1 MiB bounce buffer. */
	IOBufferMemoryDescriptor *fDescMem;
	vm_offset_t  fDescVa;
	uint64_t     fDescPa;
	bool         fDescWcomb;
	bool         fCap64As;

	IOBufferMemoryDescriptor *fBounceMem;
	vm_offset_t  fBounceVa;
	uint64_t     fBouncePa;

	uint8_t      fTag;
	bool         fStorageActive;
	bool         fCacheOpt;
	bool         fWaitSleep;
	bool         fSsdAttrs;
	bool         fDirectSgEnabled;
	uint32_t     fQueueDepth;
	uint32_t     fSlotLimitMask;
	uint32_t     fLinkTxLanes;
	uint32_t     fLinkRxLanes;
	uint32_t     fLinkGear;
	uint32_t     fLinkSeries;

	/* U2/U3: GIC SPI 265 (INTID 297) direct primary IRQ + 32-slot parallel UTRL state. */
	bool         fIrqRegistered;
	bool         fIrqEnabled;
	uint32_t     fSlotAllocMask;
	uint32_t     fInFlightMask;
	uint32_t     fSlotDoneMask;
	uint32_t     fSlotWaiters;
	uint32_t     fMaxInFlight;
	uint32_t     fSlotWaitChan[kIOQcomUfsMaxSlots];
	uint32_t     fSlotFreeWaitChan;

	sweet_ufs_part_info_t fPartitions[kIOQcomUfsMaxPartitions];
	uint32_t     fPartitionCount;
	int          fRootPartIndex;

	sweet_ufs_stats_t fStats;

	bool         fAh8Configured;
	uint32_t     fAh8IdleMs;
	uint32_t     fAh8AhitValue;
	uint32_t     fHibern8Enters;
	uint32_t     fHibern8Exits;
	uint32_t     fAhitWriteCount;

	uint32_t     fPmAttachState;
	uint32_t     fPmCurrentState;
	uint32_t     fPmOnCallbacks;
	uint32_t     fPmRefusedTransitions;
	IOReturn     fPmLastRefusal;

	bool         fReady;
	bool         fStopping;
	bool         fSuperStarted;
	bool         fPmInitialized;
	bool         fPmJoined;
	bool         fPmRegistered;
	bool         fPmStopping;

	uint32_t read32(uint32_t off) const;
	void     write32(uint32_t off, uint32_t val) const;
	void     writeAhitLocked(uint32_t val);

	void     descSync(uint32_t off, uint32_t len) const;
	void     descClean(uint32_t off, uint32_t len) const;
	void     bounceSync(uint32_t off, uint32_t len) const;
	void     bounceClean(uint32_t off, uint32_t len) const;

	static void interruptHandler(OSObject *target, void *refCon, IOService *nub, int source);
	void     handlePrimaryInterrupt(void);
	void     setupInterrupts(bool wantIrq);
	void     teardownInterrupts(void);

	struct UniProLinkInfo {
		uint32_t txGear, rxGear, maxHs, series;
		uint32_t actTx, actRx, connTx, connRx, availTx, availRx, pwrMode;
	};
	IOReturn takeOverHostLocked(void);
	IOReturn dmeGetLocked(uint16_t attr, uint32_t *valOut);
	IOReturn dmeSetLocked(uint16_t attr, uint32_t val);
	IOReturn dmeSetPwrModeLocked(uint32_t pwrMode, uint32_t *upmcrsOut);
	void     probeUniProLinkLocked(UniProLinkInfo *out);
	void     upgradeUniProLanesLocked(UniProLinkInfo *link);
	bool     authorizeWriteRange(uint8_t lun, uint64_t lba, uint32_t count) const;

	/* U3: lock-free / fine-grained 32-slot UTRL + direct Scatter-Gather PRDT engine. */
	struct SgEntry { uint64_t pa; uint32_t len; };
	bool     buildDirectSg(const void *vaddr, uint32_t byteLen,
	    SgEntry *outEntries, uint32_t maxEntries, uint32_t *countOut) const;
	IOReturn allocSlot(uint32_t *slotOut, uint8_t *tagOut);
	void     freeSlot(uint32_t slot);
	IOReturn executeScsiSlot(uint8_t lun, const uint8_t *cdb, unsigned cdbLen,
	    uint32_t len, bool write, bool authorizedWrite,
	    const SgEntry *sg, uint32_t sgCount, void *cacheVa, bool isBounce);
	IOReturn issueReadBlocksBounceLocked(uint8_t lun, uint64_t lba, uint32_t count);
	IOReturn issueWriteBlocksBounceLocked(uint8_t lun, uint64_t lba, uint32_t count);
	IOReturn issueReadBlocksDirect(uint8_t lun, uint64_t lba, uint32_t count, void *buf);
	IOReturn issueWriteBlocksDirect(uint8_t lun, uint64_t lba, uint32_t count, const void *buf);
	IOReturn issueSyncCache(uint8_t lun, bool fromLogThread);
	IOReturn scanLunGptLocked(uint8_t lun, const char *rootName, bool rootRw,
	    const char *rwPartsCsv, uint32_t *addedOut);
	void     recordLockWait(uint64_t waitStartTicks);

	void     fillSnapshotLocked(IOQcomUfsSnapshot *out) const;
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomUfsPowerPlaneState *out) const;
	static void notifyStorageReadyCallbacks(void);

	struct ReadySlot {
		void (*cb)(void *);
		void *ctx;
	};
	static constexpr uint32_t kMaxReadyCbs = 4u;
	static IOQcomSingletonSlot<IOQcomUFS> sSlot;
	static ReadySlot sReadySlots[kMaxReadyCbs];
	static bool sStorageReadyNotified;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_UFS_H */
