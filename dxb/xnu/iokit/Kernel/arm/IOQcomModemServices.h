/*
 * Qualcomm SM8150 MPSS Host Companion Services (P3):
 *   1) PD-Mapper (QMI SERVREG_LOC, service 64 / 0x40, instance 0x101):
 *        Parses real LG G8X *.jsn files from LUN 4 modem_a/image/ (with verified
 *        SM8150 static fallback) and serves paginated QMI domain lookups (0x0021).
 *   2) RMTFS (QMI service 14 / 0x0e, instance 1):
 *        Loads LG G8X LUN 5 EFS partitions (modemst1, modemst2, fsg, fsc) strictly
 *        READ-ONLY into private RAM snapshots (zero LUN 5 disk writes ever!),
 *        allocates a 3 MiB <4 GiB WCOMB DMA buffer with 16 KiB guard pages before
 *        and after, grants HLOS|MSS_MSA access via IOQcomSCM::assignMem(), and
 *        serves atomic-validated OPEN/CLOSE/RW_IOVEC/ALLOC_BUFF/GET_DEV_ERROR/FORCE_SYNC.
 *   3) TFTP (QRTR service 4096 / 0x1000, instance 1):
 *        Serves read-only firmware/mcfg files directly from LUN 4 modem_a/image/
 *        plus two 64 KiB RAM-only scratch files (readwrite/server_check.txt,
 *        readwrite/mcfg.tmp) over RFC 1350 + Qualcomm options (blksize/wsize/
 *        timeoutms/tsize/rsize/seek).
 */
#ifndef IOQCOM_MODEM_SERVICES_H
#define IOQCOM_MODEM_SERVICES_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <libkern/c++/OSObject.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOLocks.h>
#include "IOQcomQRTR.h"
#include "IOQcomQMI.h"

class IOQcomPIL;

enum : uint32_t {
	/* QRTR / QMI service & instance numbers (verified on SM8150). */
	kIOQcomP3RmtfsService         = 14u,     /* 0x0e */
	kIOQcomP3RmtfsInstance        = 1u,
	kIOQcomP3PdMapperService      = 64u,     /* 0x40 SERVREG_LOC */
	kIOQcomP3PdMapperInstance     = 0x101u,  /* version=1, instance=1 */
	kIOQcomP3TftpService          = 4096u,   /* 0x1000 */
	kIOQcomP3TftpInstance         = 1u,      /* MPSS instance */

	/* QMI message IDs. */
	kIOQcomRmtfsMsgOpen           = 0x0001u,
	kIOQcomRmtfsMsgClose          = 0x0002u,
	kIOQcomRmtfsMsgRwIovec        = 0x0003u,
	kIOQcomRmtfsMsgAllocBuff      = 0x0004u,
	kIOQcomRmtfsMsgGetDevError    = 0x0005u,
	kIOQcomRmtfsMsgForceSync      = 0x0006u,

	kIOQcomPdMsgGetDomainList     = 0x0021u,
	kIOQcomPdMsgPfr               = 0x0022u,

	/* Memory & table bounds (heap-allocated to keep sizeof <= 4 KiB). */
	kIOQcomRmtfsDmaBytes          = 0x300000u,         /* 3 MiB shared DMA window */
	kIOQcomRmtfsGuardBytes        = 0x4000u,           /* 16 KiB guard page before & after */
	kIOQcomRmtfsMaxPartBytes      = (8u * 1024u * 1024u),
	kIOQcomRmtfsFileCount         = 4u,                /* fs1, fs2, fsg, fsc */
	kIOQcomRmtfsSectorBytes       = 512u,

	kIOQcomPdMaxEntries           = 128u,
	kIOQcomPdMaxNameLen           = 64u,
	kIOQcomPdMaxJsnBytes          = 65536u,

	kIOQcomTftpMaxSessions        = 8u,
	kIOQcomTftpScratchCount       = 8u,
	kIOQcomTftpMaxScratchPath     = 64u,
	kIOQcomTftpScratchCapacity    = (1024u * 1024u),   /* 1 MiB RAM-only scratch per file */
	kIOQcomTftpMaxReadFileBytes   = (16u * 1024u * 1024u),
	kIOQcomTftpMaxBlockSize       = 7680u,             /* Fits comfortably in 16 KiB QRTR MTU */
	kIOQcomTftpMaxWindow          = 10u,
	kIOQcomTftpSessionTimeoutUs   = 10000000u,         /* 10 s stale transfer expiry (< 30s MPSS dog!) */
	kIOQcomTftpEvictIdleUs        = 4000000u,          /* Evict idle RRQ >= 4s if all slots busy */
	kIOQcomTftpMaxRejectLogs      = 16u,               /* W0: rate-limited rejected path logs */
	kIOQcomTftpMaxOptIgnoreLogs   = 8u,                /* B0: rate-limited ignored opt logs */
};

struct IOQcomP3Snapshot {
	bool     started;
	bool     pdMapperUp;
	bool     rmtfsUp;
	bool     rmtfsGranted;
	bool     tftpUp;
	bool     pdFromJsn;
	uint32_t pdJsnFiles;
	uint32_t pdEntries;
	uint32_t pdPort;
	uint32_t pdLookups;
	uint32_t rmtfsPort;
	uint64_t rmtfsPhys;
	uint32_t rmtfsDmaSize;
	uint32_t rmtfsFilesLoadedMask;
	uint32_t rmtfsTotalEfsBytes;
	uint32_t rmtfsReads;
	uint32_t rmtfsWrites;
	uint32_t rmtfsErrors;
	uint32_t tftpPort;
	uint32_t tftpReads;
	uint32_t tftpWrites;
	uint32_t tftpErrors;
	bool     tftpWlanMdspFound;
};

class IOQcomModemServices : public OSObject
{
	OSDeclareDefaultStructors(IOQcomModemServices)

public:
	bool init(void) override;
	void free(void) override;

	/* Start all 3 P3 host services (PD-Mapper, RMTFS, TFTP) over IOQcomQRTR. */
	IOReturn startServices(IOQcomPIL *pil, IOQcomQRTR *qrtrOverride = NULL);

	/* Stop all 3 services, close TFTP sessions, revoke RMTFS assignMem, free RAM. */
	void stopServices(void);

	IOReturn copySnapshot(IOQcomP3Snapshot *out);

	/* Exposed for direct unit/fuzz testing as well as live QRTR callbacks. */
	void handlePdMapperRequest(uint32_t srcNode, uint32_t srcPort,
	    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	void handleRmtfsRequest(uint32_t srcNode, uint32_t srcPort,
	    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	void handleTftpRequest(uint32_t srcNode, uint32_t srcPort,
	    const void *data, uint32_t len);
	void handleTftpSessionPacket(uint32_t slotIdx, uint32_t srcNode, uint32_t srcPort,
	    const void *data, uint32_t len);

	/* Reclaim orphaned TFTP transfer slots & RMTFS open flags on MPSS SSR (preserves RAM EFS!). */
	uint32_t onModemSsrReset(uint32_t peerNode = 0u);

	/* Standalone Qualcomm servreg .jsn parser (returns entries added). */
	uint32_t parseServregJson(const char *json, uint32_t jsonLen);

	/* Virtual platform hooks (overridden in host ASan/UBSan & mutation tests). */
	virtual IOReturn allocRmtfsDma(uint32_t payloadBytes, uint32_t guardBytes,
	    uint64_t *physOut, void **vaOut, void **handleOut);
	virtual void     freeRmtfsDma(void *handle);
	virtual IOReturn scmAssignRmtfs(uint64_t physAddr, uint32_t sizeBytes, bool grantToMss);
	virtual IOReturn findEfsPartition(const char *partName, uint32_t *sizeBytesOut);
	virtual IOReturn readEfsPartition(const char *partName, uint64_t off,
	    void *dst, uint32_t len, uint32_t *actualOut);
	virtual IOReturn statModemFile(const char *relPath, uint32_t *sizeOut);
	virtual IOReturn readModemFile(const char *relPath, void *dst, uint32_t dstCap,
	    uint32_t *actualOut);
	virtual IOReturn readModemFileRange(const char *relPath, uint64_t offset, void *dst,
	    uint32_t len, uint32_t *actualOut);
	virtual IOReturn forEachModemDirFile(const char *dirPath,
	    void (*cb)(void *ctx, const char *name, uint32_t size), void *ctx);
	virtual uint64_t nowUs(void) const;
	virtual void     memoryBarrier(void) const;

protected:
	struct PdEntry {
		char     service[kIOQcomPdMaxNameLen + 1u];
		char     domain[kIOQcomPdMaxNameLen + 1u];
		uint32_t instanceId;
		uint8_t  svcDataValid;
		uint32_t svcData;
	};

	struct RmtfsFileSlot {
		uint8_t *data;
		uint32_t size;
		bool     open;
	};

	struct TftpScratchFile {
		char        path[kIOQcomTftpMaxScratchPath];
		uint8_t    *data;
		uint32_t    cap;
		uint32_t    size;
		bool        used;
		bool        exists;
		bool        writing;
	};

	struct TftpSession {
		bool              active;
		bool              writing;
		bool              lastSent;
		uint32_t          localPort;
		uint32_t          peerNode;
		uint32_t          peerPort;
		uint32_t          blockSize;
		uint32_t          window;
		uint32_t          acked;
		uint32_t          sent;
		uint64_t          offset;
		uint64_t          size;
		uint64_t          deadlineUs;
		uint8_t          *buf;
		uint32_t          bufCap;
		TftpScratchFile  *scratch;
	};

	struct TftpSlotTag {
		IOQcomModemServices *self;
		uint32_t             slotIdx;
	};

	static void pdMapperTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	static void rmtfsTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	static void tftpListenTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    const void *data, uint32_t len);
	static void tftpSessionTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    const void *data, uint32_t len);

	struct TftpDetachedSession {
		uint32_t port;
		uint8_t *buf;
		uint32_t cap;
	};

	struct TftpStagedWindow {
		uint32_t localPort;
		uint32_t peerNode;
		uint32_t peerPort;
		uint32_t blkSz;
		uint32_t baseBlock;
		uint32_t pktCount;
		uint8_t *slice;
		uint32_t sliceCap;
		uint32_t pktLens[kIOQcomTftpMaxWindow];
	};

	bool     addPdEntry(const char *service, const char *domain, uint32_t instanceId,
	    uint8_t svcDataValid, uint32_t svcData);
	void     populateStaticPdEntries(void);
	IOReturn startPdMapper(void);
	IOReturn startRmtfs(void);
	IOReturn startTftp(void);
	void     detachTftpSessionLocked(uint32_t slotIdx, TftpDetachedSession *out);
	void     finishDetachedSession(const TftpDetachedSession &d);
	void     expireTftpSessionsLocked(uint64_t now, TftpDetachedSession *out, uint32_t *outCount);
	void     sendTftpError(uint32_t fromPort, uint32_t node, uint32_t port, uint8_t code);
	void     logTftpReject(uint32_t srcNode, uint8_t op, uint8_t errCode,
	    const char *reason, const char *path);
	void     stageTftpWindowLocked(TftpSession *s, TftpStagedWindow *winOut);
	void     sendStagedTftpWindow(TftpStagedWindow *win);

	IOLock            *fLock;
	IOQcomPIL         *fPil;
	IOQcomQRTR        *fQrtr;
	bool               fStarted;
	bool               fStopping;

	/* PD-Mapper state. */
	IOQcomQmiServer    fPdServer;
	bool               fPdUp;
	bool               fPdFromJsn;
	uint32_t           fPdJsnFiles;
	PdEntry           *fPdEntries;
	uint32_t           fPdEntryCount;
	uint32_t           fPdLookups;

	/* RMTFS state. */
	IOQcomQmiServer    fRmtfsServer;
	bool               fRmtfsUp;
	bool               fRmtfsGranted;
	void              *fRmtfsDmaHandle;
	uint64_t           fRmtfsPhys;
	uint8_t           *fRmtfsVa;
	uint32_t           fRmtfsDmaSize;
	RmtfsFileSlot      fRmtfsFiles[kIOQcomRmtfsFileCount];
	uint32_t           fRmtfsLoadedMask;
	uint32_t           fRmtfsTotalEfsBytes;
	uint32_t           fRmtfsReads;
	uint32_t           fRmtfsWrites;
	uint32_t           fRmtfsErrors;

	/* TFTP state. */
	bool               fTftpUp;
	uint32_t           fTftpListenPort;
	bool               fTftpWlanMdspFound;
	uint32_t           fTftpReads;
	uint32_t           fTftpWrites;
	uint32_t           fTftpErrors;
	uint32_t           fTftpRejectLogged;
	uint32_t           fTftpOptIgnoredLogged;
	uint32_t           fTftpRrqLogged;
	TftpScratchFile    fTftpScratch[kIOQcomTftpScratchCount];
	TftpSession        fTftpSessions[kIOQcomTftpMaxSessions];
	TftpSlotTag        fTftpTags[kIOQcomTftpMaxSessions];
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_MODEM_SERVICES_H */
