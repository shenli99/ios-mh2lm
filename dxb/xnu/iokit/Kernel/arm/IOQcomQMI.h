/*
 * Qualcomm QMI (Qualcomm MSM Interface) Wire Codec, Client & Server over IOQcomQRTR (H5).
 *
 * Wire format (little-endian, matches linux/soc/qcom/qmi.h):
 *   - 7-byte QMI header:
 *       [0]    type    : 0=REQUEST, 2=RESPONSE, 4=INDICATION
 *       [1..2] txnId   : uint16_t LE (monotonic transaction ID, >= 1)
 *       [3..4] msgId   : uint16_t LE
 *       [5..6] msgLen  : uint16_t LE (length of TLV payload following 7-byte header)
 *   - Repeated TLV entries:
 *       [0]    tlvType : uint8_t
 *       [1..2] tlvLen  : uint16_t LE
 *       [3..]  value   : tlvLen bytes
 *   - Standard QMI response TLV (type 0x02, len 4):
 *       [0..1] result  : 0=SUCCESS, 1=FAILURE
 *       [2..3] error   : QMI_ERR_*_V01
 */
#ifndef IOQCOM_QMI_H
#define IOQCOM_QMI_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOReturn.h>
#include <IOKit/IOLocks.h>
#include "IOQcomQRTR.h"

enum : uint32_t {
	kIOQcomQmiHeaderSize          = 7u,
	kIOQcomQmiTlvHeaderSize       = 3u,
	kIOQcomQmiMaxMsgSize          = 8192u,
	kIOQcomQmiDefaultTimeoutMs    = 2000u,
	kIOQcomQmiMaxPendingTxns      = 8u,

	/* QMI message types (linux/soc/qcom/qmi.h). */
	kIOQcomQmiTypeRequest         = 0u,
	kIOQcomQmiTypeResponse        = 2u,
	kIOQcomQmiTypeIndication      = 4u,

	/* Common QMI result TLV type & error codes. */
	kIOQcomQmiTlvResult           = 0x02u,
	kIOQcomQmiResultSuccess       = 0u,
	kIOQcomQmiResultFailure       = 1u,
	kIOQcomQmiErrNone             = 0u,
	kIOQcomQmiErrMalformedMsg     = 1u,
	kIOQcomQmiErrNoMemory         = 2u,
	kIOQcomQmiErrInternal         = 3u,
	kIOQcomQmiErrInvalidId        = 41u,
	kIOQcomQmiErrEncoding         = 58u,
	kIOQcomQmiErrNotSupported     = 94u,

	/* Well-known Qualcomm QMI / QRTR service IDs (used in Track P). */
	kIOQcomQmiSvcDms              = 2u,    /* Device Management Service (MPSS) */
	kIOQcomQmiSvcRmtfs            = 14u,   /* Remote Filesystem (P3, instance 1) */
	kIOQcomQmiSvcSysmon           = 23u,   /* Subsystem Monitor (ADSP/MPSS) */
	kIOQcomQmiSvcPdMapper         = 64u,   /* SERVREG_LOC / PD-Mapper (P3, 0x40, instance 0x101) */
	kIOQcomQmiSvcServregNotif     = 66u,   /* SERVREG_NOTIF / PDR (0x42) */
	kIOQcomQmiSvcWlfw             = 69u,   /* WLAN Firmware (WCN3990) */
	kIOQcomQmiSvcTftp             = 4096u, /* Qualcomm TFTP over QRTR (P3, 0x1000, instance 1) */
};

struct IOQcomQmiHeader {
	uint8_t  type;
	uint16_t txnId;
	uint16_t msgId;
	uint16_t msgLen;
};

/* Byte-level QMI header encode/decode (no packed structs, zero alignment traps). */
bool ioQcomQmiEncodeHeader(uint8_t *dst, uint32_t dstCap, const IOQcomQmiHeader &hdr);
bool ioQcomQmiDecodeHeader(const void *src, uint32_t srcLen, IOQcomQmiHeader *hdrOut);

/* TLV Writer for building QMI message payloads. */
class IOQcomQmiTlvWriter
{
public:
	IOQcomQmiTlvWriter(uint8_t *buf, uint32_t cap);

	bool putBytes(uint8_t type, const void *data, uint16_t len);
	bool putU8(uint8_t type, uint8_t v);
	bool putU16(uint8_t type, uint16_t v);
	bool putU32(uint8_t type, uint32_t v);
	bool putU64(uint8_t type, uint64_t v);
	bool putString(uint8_t type, const char *s);
	bool putResult(uint16_t result = kIOQcomQmiResultSuccess,
	    uint16_t error = kIOQcomQmiErrNone, uint8_t tlvType = kIOQcomQmiTlvResult);

	const uint8_t *data(void) const { return fBuf; }
	uint32_t       length(void) const { return fPos; }
	bool           ok(void) const { return !fOverflow; }

private:
	uint8_t *fBuf;
	uint32_t fCap;
	uint32_t fPos;
	bool     fOverflow;
};

/* TLV Reader for parsing QMI message payloads. */
class IOQcomQmiTlvReader
{
public:
	IOQcomQmiTlvReader(const void *buf, uint32_t len);

	void reset(void) { fPos = 0u; }
	bool next(uint8_t *typeOut, const uint8_t **valOut, uint16_t *lenOut);
	bool find(uint8_t type, const uint8_t **valOut, uint16_t *lenOut) const;

	bool readU8(uint8_t type, uint8_t *out) const;
	bool readU16(uint8_t type, uint16_t *out) const;
	bool readU32(uint8_t type, uint32_t *out) const;
	bool readU64(uint8_t type, uint64_t *out) const;
	bool readString(uint8_t type, char *dst, uint32_t dstCap) const;
	bool readResult(uint16_t *resultOut, uint16_t *errorOut,
	    uint8_t tlvType = kIOQcomQmiTlvResult) const;

private:
	const uint8_t *fBuf;
	uint32_t       fLen;
	uint32_t       fPos;
};

typedef void (*IOQcomQmiIndicationCallback)(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);

/* QMI Client session backed by IOQcomQRTR (sync request/response + async indications). */
class IOQcomQmiClient
{
public:
	IOQcomQmiClient(void);
	~IOQcomQmiClient(void);

	IOReturn open(IOQcomQRTR *qrtr = NULL,
	    IOQcomQmiIndicationCallback onInd = NULL, void *indCtx = NULL);
	void     close(void);

	uint32_t localPort(void) const { return fLocalPort; }

	IOReturn sendRequestSync(uint32_t dstNode, uint32_t dstPort, uint16_t msgId,
	    const void *reqTlv, uint32_t reqTlvLen,
	    void *respTlvOut, uint32_t respTlvCap, uint32_t *respTlvLenOut,
	    uint32_t timeoutMs = kIOQcomQmiDefaultTimeoutMs);

private:
	struct PendingTxn {
		bool     active;
		bool     done;
		bool     overflow;
		uint16_t txnId;
		uint16_t msgId;
		uint8_t *respBuf;
		uint32_t respCap;
		uint32_t respLen;
	};

	static void qrtrRxTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    const void *data, uint32_t len);
	void handleRx(uint32_t srcNode, uint32_t srcPort, const void *data, uint32_t len);

	IOLock                     *fLock;
	IOSimpleLock               *fWaitLock;
	IOQcomQRTR                 *fQrtr;
	uint32_t                    fLocalPort;
	uint16_t                    fNextTxnId;
	uint32_t                    fWaitChan;
	uint64_t                    fWaitEpoch;
	bool                        fOpen;
	IOQcomQmiIndicationCallback fOnInd;
	void                       *fIndCtx;
	PendingTxn                  fPending[kIOQcomQmiMaxPendingTxns];
};

typedef void (*IOQcomQmiRequestCallback)(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);

/* QMI Server session backed by IOQcomQRTR (for Track P RMTFS / PD-Mapper services). */
class IOQcomQmiServer
{
public:
	IOQcomQmiServer(void);
	~IOQcomQmiServer(void);

	IOReturn start(uint32_t service, uint32_t instance,
	    IOQcomQmiRequestCallback onReq, void *reqCtx,
	    IOQcomQRTR *qrtr = NULL, uint32_t requestedPort = 0u);
	void     stop(void);

	uint32_t localPort(void) const { return fLocalPort; }

	IOReturn sendResponse(uint32_t dstNode, uint32_t dstPort, uint16_t txnId,
	    uint16_t msgId, const void *respTlv, uint32_t respTlvLen);

	IOReturn sendIndication(uint32_t dstNode, uint32_t dstPort,
	    uint16_t msgId, const void *indTlv, uint32_t indTlvLen);

private:
	static void qrtrRxTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    const void *data, uint32_t len);
	void     handleRx(uint32_t srcNode, uint32_t srcPort, const void *data, uint32_t len);
	IOReturn sendFramed(uint32_t dstNode, uint32_t dstPort, uint8_t type,
	    uint16_t txnId, uint16_t msgId, const void *tlv, uint32_t tlvLen);

	IOQcomQRTR              *fQrtr;
	uint32_t                 fService;
	uint32_t                 fInstance;
	uint32_t                 fLocalPort;
	uint16_t                 fNextIndTxnId;
	bool                     fStarted;
	IOQcomQmiRequestCallback fOnReq;
	void                    *fReqCtx;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_QMI_H */
