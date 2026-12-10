/*
 * Qualcomm QMI (Qualcomm MSM Interface) Wire Codec, Client & Server over IOQcomQRTR (H5).
 */
#include "IOQcomQMI.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <string.h>

namespace {

static inline void
qmiPutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline uint16_t
qmiGetLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline void
qmiPutLe32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t
qmiGetLe32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	    ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) |
	    ((uint32_t)p[3] << 24);
}

static inline void
qmiPutLe64(uint8_t *p, uint64_t v)
{
	qmiPutLe32(p, (uint32_t)(v & 0xffffffffULL));
	qmiPutLe32(p + 4, (uint32_t)(v >> 32));
}

static inline uint64_t
qmiGetLe64(const uint8_t *p)
{
	return (uint64_t)qmiGetLe32(p) | ((uint64_t)qmiGetLe32(p + 4) << 32);
}

} /* namespace */

/* ---- Header Codec ---- */

bool
ioQcomQmiEncodeHeader(uint8_t *dst, uint32_t dstCap, const IOQcomQmiHeader &hdr)
{
	if (!dst || dstCap < kIOQcomQmiHeaderSize) return false;
	dst[0] = hdr.type;
	qmiPutLe16(dst + 1, hdr.txnId);
	qmiPutLe16(dst + 3, hdr.msgId);
	qmiPutLe16(dst + 5, hdr.msgLen);
	return true;
}

bool
ioQcomQmiDecodeHeader(const void *src, uint32_t srcLen, IOQcomQmiHeader *hdrOut)
{
	if (!src || !hdrOut || srcLen < kIOQcomQmiHeaderSize) return false;
	const uint8_t *p = (const uint8_t *)src;
	hdrOut->type   = p[0];
	hdrOut->txnId  = qmiGetLe16(p + 1);
	hdrOut->msgId  = qmiGetLe16(p + 3);
	hdrOut->msgLen = qmiGetLe16(p + 5);
	if ((uint32_t)hdrOut->msgLen > (srcLen - kIOQcomQmiHeaderSize)) {
		return false;
	}
	return true;
}

/* ---- TLV Writer ---- */

IOQcomQmiTlvWriter::IOQcomQmiTlvWriter(uint8_t *buf, uint32_t cap)
    : fBuf(buf), fCap(cap), fPos(0u), fOverflow(buf == NULL)
{
}

bool
IOQcomQmiTlvWriter::putBytes(uint8_t type, const void *data, uint16_t len)
{
	if (fOverflow || !fBuf) { fOverflow = true; return false; }
	if (len > 0u && !data) { fOverflow = true; return false; }
	uint32_t need = kIOQcomQmiTlvHeaderSize + (uint32_t)len;
	if (need > (fCap - fPos)) {
		fOverflow = true;
		return false;
	}
	fBuf[fPos] = type;
	qmiPutLe16(fBuf + fPos + 1u, len);
	if (len > 0u) {
		memcpy(fBuf + fPos + kIOQcomQmiTlvHeaderSize, data, len);
	}
	fPos += need;
	return true;
}

bool
IOQcomQmiTlvWriter::putU8(uint8_t type, uint8_t v)
{
	return putBytes(type, &v, 1u);
}

bool
IOQcomQmiTlvWriter::putU16(uint8_t type, uint16_t v)
{
	uint8_t raw[2];
	qmiPutLe16(raw, v);
	return putBytes(type, raw, 2u);
}

bool
IOQcomQmiTlvWriter::putU32(uint8_t type, uint32_t v)
{
	uint8_t raw[4];
	qmiPutLe32(raw, v);
	return putBytes(type, raw, 4u);
}

bool
IOQcomQmiTlvWriter::putU64(uint8_t type, uint64_t v)
{
	uint8_t raw[8];
	qmiPutLe64(raw, v);
	return putBytes(type, raw, 8u);
}

bool
IOQcomQmiTlvWriter::putString(uint8_t type, const char *s)
{
	if (!s) { fOverflow = true; return false; }
	size_t n = strlen(s);
	if (n > 0xffffu) { fOverflow = true; return false; }
	return putBytes(type, s, (uint16_t)n);
}

bool
IOQcomQmiTlvWriter::putResult(uint16_t result, uint16_t error, uint8_t tlvType)
{
	uint8_t raw[4];
	qmiPutLe16(raw, result);
	qmiPutLe16(raw + 2, error);
	return putBytes(tlvType, raw, 4u);
}

/* ---- TLV Reader ---- */

IOQcomQmiTlvReader::IOQcomQmiTlvReader(const void *buf, uint32_t len)
    : fBuf((const uint8_t *)buf), fLen(buf ? len : 0u), fPos(0u)
{
}

bool
IOQcomQmiTlvReader::next(uint8_t *typeOut, const uint8_t **valOut, uint16_t *lenOut)
{
	if (!fBuf || fPos >= fLen || (fLen - fPos) < kIOQcomQmiTlvHeaderSize) {
		return false;
	}
	uint8_t t = fBuf[fPos];
	uint16_t l = qmiGetLe16(fBuf + fPos + 1u);
	uint32_t rem = fLen - (fPos + kIOQcomQmiTlvHeaderSize);
	if ((uint32_t)l > rem) {
		fPos = fLen;
		return false;
	}
	if (typeOut) *typeOut = t;
	if (valOut)  *valOut  = fBuf + fPos + kIOQcomQmiTlvHeaderSize;
	if (lenOut)  *lenOut  = l;
	fPos += kIOQcomQmiTlvHeaderSize + (uint32_t)l;
	return true;
}

bool
IOQcomQmiTlvReader::find(uint8_t type, const uint8_t **valOut, uint16_t *lenOut) const
{
	IOQcomQmiTlvReader it(fBuf, fLen);
	uint8_t t = 0u;
	const uint8_t *v = NULL;
	uint16_t l = 0u;
	while (it.next(&t, &v, &l)) {
		if (t == type) {
			if (valOut) *valOut = v;
			if (lenOut) *lenOut = l;
			return true;
		}
	}
	return false;
}

bool
IOQcomQmiTlvReader::readU8(uint8_t type, uint8_t *out) const
{
	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (!out || !find(type, &v, &l) || l != 1u) return false;
	*out = v[0];
	return true;
}

bool
IOQcomQmiTlvReader::readU16(uint8_t type, uint16_t *out) const
{
	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (!out || !find(type, &v, &l) || l != 2u) return false;
	*out = qmiGetLe16(v);
	return true;
}

bool
IOQcomQmiTlvReader::readU32(uint8_t type, uint32_t *out) const
{
	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (!out || !find(type, &v, &l) || l != 4u) return false;
	*out = qmiGetLe32(v);
	return true;
}

bool
IOQcomQmiTlvReader::readU64(uint8_t type, uint64_t *out) const
{
	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (!out || !find(type, &v, &l) || l != 8u) return false;
	*out = qmiGetLe64(v);
	return true;
}

bool
IOQcomQmiTlvReader::readString(uint8_t type, char *dst, uint32_t dstCap) const
{
	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (!dst || dstCap == 0u || !find(type, &v, &l)) return false;
	uint32_t copyLen = ((uint32_t)l < (dstCap - 1u)) ? (uint32_t)l : (dstCap - 1u);
	if (copyLen > 0u) memcpy(dst, v, copyLen);
	dst[copyLen] = '\0';
	return true;
}

bool
IOQcomQmiTlvReader::readResult(uint16_t *resultOut, uint16_t *errorOut, uint8_t tlvType) const
{
	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (!find(tlvType, &v, &l) || l != 4u) return false;
	if (resultOut) *resultOut = qmiGetLe16(v);
	if (errorOut)  *errorOut  = qmiGetLe16(v + 2);
	return true;
}

/* ---- QMI Client ---- */

IOQcomQmiClient::IOQcomQmiClient(void)
    : fLock(NULL), fWaitLock(NULL), fQrtr(NULL), fLocalPort(0u),
      fNextTxnId(1u), fWaitChan(0u), fWaitEpoch(0ULL), fOpen(false),
      fOnInd(NULL), fIndCtx(NULL)
{
	memset(fPending, 0, sizeof(fPending));
}

IOQcomQmiClient::~IOQcomQmiClient(void)
{
	close();
}

void
IOQcomQmiClient::qrtrRxTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len)
{
	IOQcomQmiClient *self = (IOQcomQmiClient *)ctx;
	if (self) self->handleRx(srcNode, srcPort, data, len);
}

IOReturn
IOQcomQmiClient::open(IOQcomQRTR *qrtr, IOQcomQmiIndicationCallback onInd, void *indCtx)
{
	if (fOpen) return kIOReturnBusy;

	IOQcomQRTR *router = qrtr;
	if (router) {
		router->retain();
	} else {
		router = IOQcomQRTR::copyController();
	}
	if (!router) return kIOReturnNotReady;

	fLock     = IOLockAlloc();
	fWaitLock = IOSimpleLockAlloc();
	if (!fLock || !fWaitLock) {
		if (fLock) { IOLockFree(fLock); fLock = NULL; }
		if (fWaitLock) { IOSimpleLockFree(fWaitLock); fWaitLock = NULL; }
		router->release();
		return kIOReturnNoMemory;
	}

	fOnInd  = onInd;
	fIndCtx = indCtx;
	uint32_t port = 0u;
	IOReturn rc = router->openPort(&IOQcomQmiClient::qrtrRxTrampoline, this, &port, 0u);
	if (rc != kIOReturnSuccess) {
		IOLockFree(fLock); fLock = NULL;
		IOSimpleLockFree(fWaitLock); fWaitLock = NULL;
		router->release();
		return rc;
	}

	fQrtr      = router;
	fLocalPort = port;
	fNextTxnId = 1u;
	fWaitEpoch = 0ULL;
	memset(fPending, 0, sizeof(fPending));
	fOpen      = true;
	return kIOReturnSuccess;
}

void
IOQcomQmiClient::close(void)
{
	if (!fOpen && !fQrtr && !fLock && !fWaitLock) return;
	fOpen = false;
	if (fQrtr && fLocalPort != 0u) {
		(void)fQrtr->closePort(fLocalPort);
		fLocalPort = 0u;
	}
	if (fWaitLock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		fWaitEpoch++;
		thread_wakeup((event_t)&fWaitChan);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	}
	if (fQrtr) { fQrtr->release(); fQrtr = NULL; }
	if (fLock) { IOLockFree(fLock); fLock = NULL; }
	if (fWaitLock) { IOSimpleLockFree(fWaitLock); fWaitLock = NULL; }
	fOnInd = NULL;
	fIndCtx = NULL;
}

void
IOQcomQmiClient::handleRx(uint32_t srcNode, uint32_t srcPort, const void *data, uint32_t len)
{
	if (!fOpen || !fLock || !fWaitLock) return;
	IOQcomQmiHeader hdr;
	if (!ioQcomQmiDecodeHeader(data, len, &hdr)) return;
	const uint8_t *tlv = (const uint8_t *)data + kIOQcomQmiHeaderSize;

	if (hdr.type == (uint8_t)kIOQcomQmiTypeIndication) {
		IOQcomQmiIndicationCallback cb = fOnInd;
		void *ctx = fIndCtx;
		if (cb) {
			cb(ctx, srcNode, srcPort, hdr.msgId, tlv, hdr.msgLen);
		}
		return;
	}

	if (hdr.type != (uint8_t)kIOQcomQmiTypeResponse) return;

	bool matched = false;
	IOLockLock(fLock);
	for (uint32_t i = 0u; i < kIOQcomQmiMaxPendingTxns; ++i) {
		PendingTxn &pt = fPending[i];
		if (pt.active && !pt.done && pt.txnId == hdr.txnId && pt.msgId == hdr.msgId) {
			pt.respLen = hdr.msgLen;
			if (hdr.msgLen > pt.respCap) {
				pt.overflow = true;
			} else if (hdr.msgLen > 0u && pt.respBuf) {
				memcpy(pt.respBuf, tlv, hdr.msgLen);
			}
			pt.done = true;
			matched = true;
			break;
		}
	}
	IOLockUnlock(fLock);

	if (matched) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		fWaitEpoch++;
		thread_wakeup((event_t)&fWaitChan);
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	}
}

IOReturn
IOQcomQmiClient::sendRequestSync(uint32_t dstNode, uint32_t dstPort, uint16_t msgId,
    const void *reqTlv, uint32_t reqTlvLen,
    void *respTlvOut, uint32_t respTlvCap, uint32_t *respTlvLenOut,
    uint32_t timeoutMs)
{
	if (!fOpen || !fQrtr || !fLock || !fWaitLock) return kIOReturnNotReady;
	if (reqTlvLen > (kIOQcomQmiMaxMsgSize - kIOQcomQmiHeaderSize)) return kIOReturnBadArgument;
	if (reqTlvLen > 0u && !reqTlv) return kIOReturnBadArgument;
	if (timeoutMs == 0u) timeoutMs = kIOQcomQmiDefaultTimeoutMs;

	/* Reserve a pending txn slot BEFORE sending so synchronous loopback replies match cleanly. */
	int32_t slot = -1;
	uint16_t txnId = 0u;
	IOLockLock(fLock);
	for (uint32_t i = 0u; i < kIOQcomQmiMaxPendingTxns; ++i) {
		if (!fPending[i].active) {
			slot = (int32_t)i;
			txnId = fNextTxnId++;
			if (fNextTxnId == 0u) fNextTxnId = 1u;
			fPending[i].active   = true;
			fPending[i].done     = false;
			fPending[i].overflow = false;
			fPending[i].txnId    = txnId;
			fPending[i].msgId    = msgId;
			fPending[i].respBuf  = (uint8_t *)respTlvOut;
			fPending[i].respCap  = respTlvCap;
			fPending[i].respLen  = 0u;
			break;
		}
	}
	IOLockUnlock(fLock);
	if (slot < 0) return kIOReturnBusy;

	uint32_t totalLen = kIOQcomQmiHeaderSize + reqTlvLen;
	uint8_t stackBuf[512];
	uint8_t *msgBuf = stackBuf;
	bool heapAlloc = false;
	if (totalLen > (uint32_t)sizeof(stackBuf)) {
		msgBuf = (uint8_t *)IOMallocData(totalLen);
		if (!msgBuf) {
			IOLockLock(fLock);
			fPending[(uint32_t)slot].active = false;
			IOLockUnlock(fLock);
			return kIOReturnNoMemory;
		}
		heapAlloc = true;
	}

	IOQcomQmiHeader hdr;
	hdr.type   = (uint8_t)kIOQcomQmiTypeRequest;
	hdr.txnId  = txnId;
	hdr.msgId  = msgId;
	hdr.msgLen = (uint16_t)reqTlvLen;
	(void)ioQcomQmiEncodeHeader(msgBuf, totalLen, hdr);
	if (reqTlvLen > 0u) {
		memcpy(msgBuf + kIOQcomQmiHeaderSize, reqTlv, reqTlvLen);
	}

	IOReturn sendRc = fQrtr->send(fLocalPort, dstNode, dstPort, msgBuf, totalLen);
	if (heapAlloc) IOFreeData(msgBuf, totalLen);
	if (sendRc != kIOReturnSuccess) {
		IOLockLock(fLock);
		fPending[(uint32_t)slot].active = false;
		IOLockUnlock(fLock);
		return sendRc;
	}

	uint64_t timeoutAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;
	uint64_t stepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		uint64_t seen = fWaitEpoch;
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);

		IOLockLock(fLock);
		bool done = fPending[(uint32_t)slot].done;
		bool ovf  = fPending[(uint32_t)slot].overflow;
		uint32_t rlen = fPending[(uint32_t)slot].respLen;
		bool closed = !fOpen;
		if (done || closed) {
			fPending[(uint32_t)slot].active = false;
		}
		IOLockUnlock(fLock);

		if (done) {
			if (respTlvLenOut) *respTlvLenOut = rlen;
			return ovf ? kIOReturnNoSpace : kIOReturnSuccess;
		}
		if (closed) return kIOReturnNotReady;

		uint64_t now = mach_absolute_time();
		if (now >= deadline) {
			IOLockLock(fLock);
			fPending[(uint32_t)slot].active = false;
			IOLockUnlock(fLock);
			return kIOReturnTimeout;
		}

		saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		if (fWaitEpoch == seen) {
			uint64_t rem = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&fWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
		}
	}
}

/* ---- QMI Server ---- */

IOQcomQmiServer::IOQcomQmiServer(void)
    : fQrtr(NULL), fService(0u), fInstance(0u), fLocalPort(0u),
      fNextIndTxnId(1u), fStarted(false), fOnReq(NULL), fReqCtx(NULL)
{
}

IOQcomQmiServer::~IOQcomQmiServer(void)
{
	stop();
}

void
IOQcomQmiServer::qrtrRxTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len)
{
	IOQcomQmiServer *self = (IOQcomQmiServer *)ctx;
	if (self) self->handleRx(srcNode, srcPort, data, len);
}

IOReturn
IOQcomQmiServer::start(uint32_t service, uint32_t instance,
    IOQcomQmiRequestCallback onReq, void *reqCtx,
    IOQcomQRTR *qrtr, uint32_t requestedPort)
{
	if (fStarted) return kIOReturnBusy;
	if (!onReq) return kIOReturnBadArgument;

	IOQcomQRTR *router = qrtr;
	if (router) router->retain();
	else router = IOQcomQRTR::copyController();
	if (!router) return kIOReturnNotReady;

	fOnReq  = onReq;
	fReqCtx = reqCtx;
	uint32_t port = 0u;
	IOReturn rc = router->openPort(&IOQcomQmiServer::qrtrRxTrampoline, this, &port, requestedPort);
	if (rc != kIOReturnSuccess) {
		router->release();
		return rc;
	}

	rc = router->publishLocalService(service, instance, port);
	if (rc != kIOReturnSuccess) {
		(void)router->closePort(port);
		router->release();
		return rc;
	}

	fQrtr         = router;
	fService      = service;
	fInstance     = instance;
	fLocalPort    = port;
	fNextIndTxnId = 1u;
	fStarted      = true;
	return kIOReturnSuccess;
}

void
IOQcomQmiServer::stop(void)
{
	if (!fStarted && !fQrtr) return;
	fStarted = false;
	if (fQrtr && fLocalPort != 0u) {
		(void)fQrtr->closePort(fLocalPort);
		fLocalPort = 0u;
	}
	if (fQrtr) { fQrtr->release(); fQrtr = NULL; }
	fOnReq = NULL;
	fReqCtx = NULL;
}

void
IOQcomQmiServer::handleRx(uint32_t srcNode, uint32_t srcPort, const void *data, uint32_t len)
{
	if (!fStarted || !fOnReq) return;
	IOQcomQmiHeader hdr;
	if (!ioQcomQmiDecodeHeader(data, len, &hdr)) return;
	if (hdr.type != (uint8_t)kIOQcomQmiTypeRequest) return;
	const uint8_t *tlv = (const uint8_t *)data + kIOQcomQmiHeaderSize;
	fOnReq(fReqCtx, srcNode, srcPort, hdr.txnId, hdr.msgId, tlv, hdr.msgLen);
}

IOReturn
IOQcomQmiServer::sendFramed(uint32_t dstNode, uint32_t dstPort, uint8_t type,
    uint16_t txnId, uint16_t msgId, const void *tlv, uint32_t tlvLen)
{
	if (!fStarted || !fQrtr) return kIOReturnNotReady;
	if (tlvLen > (kIOQcomQmiMaxMsgSize - kIOQcomQmiHeaderSize)) return kIOReturnBadArgument;
	if (tlvLen > 0u && !tlv) return kIOReturnBadArgument;

	uint32_t totalLen = kIOQcomQmiHeaderSize + tlvLen;
	uint8_t stackBuf[512];
	uint8_t *msgBuf = stackBuf;
	bool heapAlloc = false;
	if (totalLen > (uint32_t)sizeof(stackBuf)) {
		msgBuf = (uint8_t *)IOMallocData(totalLen);
		if (!msgBuf) return kIOReturnNoMemory;
		heapAlloc = true;
	}

	IOQcomQmiHeader hdr;
	hdr.type   = type;
	hdr.txnId  = txnId;
	hdr.msgId  = msgId;
	hdr.msgLen = (uint16_t)tlvLen;
	(void)ioQcomQmiEncodeHeader(msgBuf, totalLen, hdr);
	if (tlvLen > 0u) {
		memcpy(msgBuf + kIOQcomQmiHeaderSize, tlv, tlvLen);
	}

	IOReturn rc = fQrtr->send(fLocalPort, dstNode, dstPort, msgBuf, totalLen);
	if (heapAlloc) IOFreeData(msgBuf, totalLen);
	return rc;
}

IOReturn
IOQcomQmiServer::sendResponse(uint32_t dstNode, uint32_t dstPort, uint16_t txnId,
    uint16_t msgId, const void *respTlv, uint32_t respTlvLen)
{
	return sendFramed(dstNode, dstPort, (uint8_t)kIOQcomQmiTypeResponse,
	    txnId, msgId, respTlv, respTlvLen);
}

IOReturn
IOQcomQmiServer::sendIndication(uint32_t dstNode, uint32_t dstPort,
    uint16_t msgId, const void *indTlv, uint32_t indTlvLen)
{
	uint16_t txn = fNextIndTxnId++;
	if (fNextIndTxnId == 0u) fNextIndTxnId = 1u;
	return sendFramed(dstNode, dstPort, (uint8_t)kIOQcomQmiTypeIndication,
	    txn, msgId, indTlv, indTlvLen);
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
