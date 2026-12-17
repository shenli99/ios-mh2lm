/*
 * Qualcomm SM8150 QRTR (Qualcomm IPC Router) Multi-Edge IOService (H5).
 */
#include "IOQcomQRTR.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static inline uint32_t
qrtrAlign4(uint32_t n)
{
	return (n + 3u) & ~3u;
}

static bool
qrtrReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}


} /* namespace */

OSDefineMetaClassAndStructors(IOQcomQRTR, IOService);
IOQcomSingletonSlot<IOQcomQRTR> IOQcomQRTR::sSlot = { NULL, NULL };
static_assert(sizeof(IOQcomQRTR) <= (16u * 1024u), "IOQcomQRTR exceeds XNU 16 KiB OSObject limit");

IOQcomQRTR *
IOQcomQRTR::copyController(void)
{
	return sSlot.copy();
}

IONotifier *
IOQcomQRTR::watchController(IOQcomQrtrReadyCallback cb, void *ctx)
{
	return ioQcomWatchService<IOQcomQRTR>("IOQcomQRTR", cb, ctx);
}

IOQcomQRTR *
IOQcomQRTR::waitForController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomQRTR>("IOQcomQRTR", sSlot, timeoutNs);
}

bool
IOQcomQRTR::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fProvider = NULL;
	fGlink = NULL;
	fGlinkNotifier = NULL;
	fBindCall = NULL;
	fMode = 1u;
	fLocalNode = kIOQcomQrtrLocalNode;
	fNextEphPort = kIOQcomQrtrMinEphPort;
	fNextWatchId = 1u;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fBindScheduled = false;
	fReadyLogged = false;
	memset(fEdges, 0, sizeof(fEdges));
	fPorts = NULL;
	fServices = NULL;
	fWatchers = NULL;
	fRxPackets = 0ULL;
	fTxPackets = 0ULL;
	fCtrlPackets = 0ULL;
	fRxErrors = 0ULL;
	return true;
}

void
IOQcomQRTR::bindWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomQRTR *self = (IOQcomQRTR *)p0;
	if (self) self->runBindWork();
}

void
IOQcomQRTR::glinkRxCallback(void *ctx, uint32_t edgeIdx,
    const char *channelName, const void *data, uint32_t len)
{
	(void)channelName;
	IOQcomQRTR *self = (IOQcomQRTR *)ctx;
	if (self) self->handleEdgePacket(edgeIdx, data, len);
}

void
IOQcomQRTR::glinkStateCallback(void *ctx, uint32_t edgeIdx,
    const char *channelName, bool open)
{
	(void)channelName;
	IOQcomQRTR *self = (IOQcomQRTR *)ctx;
	if (self) self->handleEdgeState(edgeIdx, open);
}

IOReturn
IOQcomQRTR::sendEdgeRaw(uint32_t edgeIdx, const void *data, uint32_t len)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !data || len == 0u) return kIOReturnBadArgument;
	IOQcomGLINK *gl = NULL;
	if (fLock) {
		IOLockLock(fLock);
		if (fGlink) {
			gl = fGlink;
			gl->retain();
		}
		IOLockUnlock(fLock);
	}
	if (!gl) gl = IOQcomGLINK::copyController();
	if (!gl) return kIOReturnNotReady;
	IOReturn rc = gl->send(edgeIdx, "IPCRTR", data, len);
	gl->release();
	return rc;
}

IOReturn
IOQcomQRTR::sendWirePacketOnEdge(uint32_t edgeIdx, uint32_t type,
    uint32_t srcNode, uint32_t srcPort, uint32_t dstNode, uint32_t dstPort,
    const void *payload, uint32_t payloadLen)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || payloadLen > kIOQcomQrtrMaxPayload) {
		return kIOReturnBadArgument;
	}
	uint32_t padded = qrtrAlign4(payloadLen);
	uint32_t totalLen = (uint32_t)sizeof(IOQcomQrtrHdrV1) + padded;

	uint8_t stackBuf[512];
	uint8_t *buf = stackBuf;
	bool heapAlloc = false;
	if (totalLen > (uint32_t)sizeof(stackBuf)) {
		buf = (uint8_t *)IOMallocData(totalLen);
		if (!buf) return kIOReturnNoMemory;
		heapAlloc = true;
	}

	IOQcomQrtrHdrV1 hdr;
	hdr.version   = kIOQcomQrtrProtoVer1;
	hdr.type      = type;
	hdr.srcNode   = srcNode;
	hdr.srcPort   = srcPort;
	hdr.confirmRx = 0u;
	hdr.size      = payloadLen;
	hdr.dstNode   = dstNode;
	hdr.dstPort   = dstPort;

	memcpy(buf, &hdr, sizeof(hdr));
	if (payloadLen > 0u && payload) {
		memcpy(buf + sizeof(hdr), payload, payloadLen);
	}
	if (padded > payloadLen) {
		memset(buf + sizeof(hdr) + payloadLen, 0, padded - payloadLen);
	}

	IOReturn rc = sendEdgeRaw(edgeIdx, buf, totalLen);
	if (heapAlloc) {
		IOFreeData(buf, totalLen);
	}
	if (rc == kIOReturnSuccess && fLock) {
		IOLockLock(fLock);
		fTxPackets++;
		IOLockUnlock(fLock);
	}
	return rc;
}

void
IOQcomQRTR::broadcastLocalServicesToEdge(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !fLock) return;

	struct LocalSvcCopy {
		uint32_t service;
		uint32_t instance;
		uint32_t node;
		uint32_t port;
	};
	LocalSvcCopy copies[32];
	uint32_t count = 0u;
	uint32_t dstNode = kIOQcomQrtrNodeBcast;
	uint32_t localNode = fLocalNode;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fEdges[edgeIdx].channelOpen || !fServices) {
		IOLockUnlock(fLock);
		return;
	}
	if (fEdges[edgeIdx].peerKnown) {
		dstNode = fEdges[edgeIdx].peerNode;
	}
	for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices && count < 32u; ++i) {
		if (fServices[i].used && fServices[i].isLocal) {
			copies[count].service  = fServices[i].service;
			copies[count].instance = fServices[i].instance;
			copies[count].node     = fServices[i].node;
			copies[count].port     = fServices[i].port;
			count++;
		}
	}
	IOLockUnlock(fLock);

	for (uint32_t i = 0u; i < count; ++i) {
		IOQcomQrtrCtrlPkt ctrl;
		memset(&ctrl, 0, sizeof(ctrl));
		ctrl.cmd               = kIOQcomQrtrTypeNewServer;
		ctrl.u.server.service  = copies[i].service;
		ctrl.u.server.instance = copies[i].instance;
		ctrl.u.server.node     = copies[i].node;
		ctrl.u.server.port     = copies[i].port;
		(void)sendWirePacketOnEdge(edgeIdx, kIOQcomQrtrTypeNewServer,
		    localNode, kIOQcomQrtrPortCtrl, dstNode, kIOQcomQrtrPortCtrl,
		    &ctrl, (uint32_t)sizeof(ctrl));
	}
}

void
IOQcomQRTR::notifyWatchers(bool arrived, uint32_t service, uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (!fLock) return;
	struct MatchCb {
		IOQcomQrtrServerCallback cb;
		void                    *ctx;
	};
	MatchCb matches[kIOQcomQrtrMaxWatchers];
	uint32_t count = 0u;

	IOLockLock(fLock);
	if (fWatchers && !fStopping) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxWatchers; ++i) {
			WatcherEntry &w = fWatchers[i];
			if (!w.used || !w.cb) continue;
			if (w.service != 0u && w.service != service) continue;
			if (w.instanceMask != 0u && ((instance & w.instanceMask) != (w.instanceMatch & w.instanceMask))) {
				continue;
			}
			matches[count].cb  = w.cb;
			matches[count].ctx = w.ctx;
			count++;
		}
	}
	IOLockUnlock(fLock);

	for (uint32_t i = 0u; i < count; ++i) {
		matches[i].cb(matches[i].ctx, arrived, service, instance, node, port);
	}
}

void
IOQcomQRTR::removeNodeServices(uint32_t node)
{
	if (!fLock) return;
	struct RemovedSvc {
		uint32_t service;
		uint32_t instance;
		uint32_t node;
		uint32_t port;
	};
	RemovedSvc *removed = IONewZero(RemovedSvc, kIOQcomQrtrMaxServices);
	uint32_t count = 0u;

	IOLockLock(fLock);
	if (fServices) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
			if (fServices[i].used && !fServices[i].isLocal && fServices[i].node == node) {
				if (removed && count < kIOQcomQrtrMaxServices) {
					removed[count].service  = fServices[i].service;
					removed[count].instance = fServices[i].instance;
					removed[count].node     = fServices[i].node;
					removed[count].port     = fServices[i].port;
					count++;
				}
				fServices[i].used = false;
			}
		}
	}
	IOLockUnlock(fLock);

	if (removed) {
		for (uint32_t i = 0u; i < count; ++i) {
			notifyWatchers(false, removed[i].service, removed[i].instance,
			    removed[i].node, removed[i].port);
		}
		IODelete(removed, RemovedSvc, kIOQcomQrtrMaxServices);
	}
}

void
IOQcomQRTR::handleEdgeState(uint32_t edgeIdx, bool open)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !fLock) return;

	bool sendHello = false;
	bool hadPeer = false;
	uint32_t oldPeerNode = 0u;
	uint32_t localNode = fLocalNode;

	IOLockLock(fLock);
	if (fStopping) {
		IOLockUnlock(fLock);
		return;
	}
	EdgeBinding &eb = fEdges[edgeIdx];
	eb.channelOpen = open;
	if (open) {
		if (!eb.helloSent) {
			eb.helloSent = true;
			sendHello = true;
		}
	} else {
		hadPeer = eb.peerKnown;
		oldPeerNode = eb.peerNode;
		eb.peerKnown = false;
		eb.peerNode = 0u;
		eb.helloSent = false;
	}
	IOLockUnlock(fLock);

	if (open) {
		if (sendHello) {
			IOQcomQrtrCtrlPkt hello;
			memset(&hello, 0, sizeof(hello));
			hello.cmd = kIOQcomQrtrTypeHello;
			IOReturn rc = sendWirePacketOnEdge(edgeIdx, kIOQcomQrtrTypeHello,
			    localNode, kIOQcomQrtrPortCtrl, kIOQcomQrtrNodeBcast, kIOQcomQrtrPortCtrl,
			    &hello, (uint32_t)sizeof(hello));
			if (rc != kIOReturnSuccess) {
				IOLockLock(fLock);
				fEdges[edgeIdx].helloSent = false;
				IOLockUnlock(fLock);
			}
		}
		broadcastLocalServicesToEdge(edgeIdx);
	} else if (hadPeer) {
		removeNodeServices(oldPeerNode);
	}
}

void
IOQcomQRTR::handleControlPacket(uint32_t edgeIdx, uint32_t type,
    uint32_t srcNode, uint32_t srcPort, const void *payload, uint32_t payloadLen)
{
	(void)srcPort;
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !fLock) return;

	IOQcomQrtrCtrlPkt ctrl;
	memset(&ctrl, 0, sizeof(ctrl));
	if (payload && payloadLen >= sizeof(uint32_t)) {
		uint32_t copyLen = (payloadLen < (uint32_t)sizeof(ctrl)) ? payloadLen : (uint32_t)sizeof(ctrl);
		memcpy(&ctrl, payload, copyLen);
	}

	uint32_t cmd = (payloadLen >= sizeof(uint32_t) && ctrl.cmd != 0u) ? ctrl.cmd : type;

	switch (cmd) {
	case kIOQcomQrtrTypeHello: {
		bool needReplyHello = false;
		uint32_t localNode = fLocalNode;
		IOLockLock(fLock);
		fCtrlPackets++;
		EdgeBinding &eb = fEdges[edgeIdx];
		eb.channelOpen = true;
		eb.peerKnown = true;
		eb.peerNode = srcNode; /* Explicitly valid even when srcNode == 0 (MPSS)! */
		if (!eb.helloSent) {
			eb.helloSent = true;
			needReplyHello = true;
		}
		IOLockUnlock(fLock);

		if (needReplyHello) {
			IOQcomQrtrCtrlPkt hello;
			memset(&hello, 0, sizeof(hello));
			hello.cmd = kIOQcomQrtrTypeHello;
			IOReturn rc = sendWirePacketOnEdge(edgeIdx, kIOQcomQrtrTypeHello,
			    localNode, kIOQcomQrtrPortCtrl, srcNode, kIOQcomQrtrPortCtrl,
			    &hello, (uint32_t)sizeof(hello));
			if (rc != kIOReturnSuccess) {
				IOLockLock(fLock);
				fEdges[edgeIdx].helloSent = false;
				IOLockUnlock(fLock);
			}
		}
		broadcastLocalServicesToEdge(edgeIdx);
		break;
	}
	case kIOQcomQrtrTypeBye: {
		bool hadPeer = false;
		uint32_t goneNode = srcNode;
		IOLockLock(fLock);
		fCtrlPackets++;
		EdgeBinding &eb = fEdges[edgeIdx];
		if (eb.peerKnown) {
			hadPeer = true;
			goneNode = eb.peerNode;
		}
		eb.peerKnown = false;
		eb.peerNode = 0u;
		eb.helloSent = false;
		IOLockUnlock(fLock);

		removeNodeServices(hadPeer ? goneNode : srcNode);
		break;
	}
	case kIOQcomQrtrTypeNewServer: {
		if (payloadLen < (uint32_t)sizeof(IOQcomQrtrCtrlPkt)) {
			IOLockLock(fLock);
			fRxErrors++;
			IOLockUnlock(fLock);
			return;
		}
		uint32_t svc  = ctrl.u.server.service;
		uint32_t inst = ctrl.u.server.instance;
		uint32_t node = ctrl.u.server.node;
		uint32_t port = ctrl.u.server.port;
		bool changed = false;

		IOLockLock(fLock);
		fCtrlPackets++;
		EdgeBinding &eb = fEdges[edgeIdx];
		eb.channelOpen = true;
		if (!eb.peerKnown) {
			eb.peerKnown = true;
			eb.peerNode = node; /* Explicitly valid even for MPSS node 0! */
		}
		if (fServices) {
			int32_t freeSlot = -1;
			bool exists = false;
			for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
				if (fServices[i].used) {
					if (fServices[i].service == svc && fServices[i].instance == inst &&
					    fServices[i].node == node && fServices[i].port == port) {
						exists = true;
						break;
					}
				} else if (freeSlot < 0) {
					freeSlot = (int32_t)i;
				}
			}
			if (!exists && freeSlot >= 0) {
				ServiceEntry &se = fServices[(uint32_t)freeSlot];
				se.used     = true;
				se.isLocal  = false;
				se.service  = svc;
				se.instance = inst;
				se.node     = node;
				se.port     = port;
				se.edgeIdx  = edgeIdx;
				changed = true;
			}
		}
		IOLockUnlock(fLock);

		if (changed) {
			notifyWatchers(true, svc, inst, node, port);
		}
		break;
	}
	case kIOQcomQrtrTypeDelServer: {
		if (payloadLen < (uint32_t)sizeof(IOQcomQrtrCtrlPkt)) {
			IOLockLock(fLock);
			fRxErrors++;
			IOLockUnlock(fLock);
			return;
		}
		uint32_t svc  = ctrl.u.server.service;
		uint32_t inst = ctrl.u.server.instance;
		uint32_t node = ctrl.u.server.node;
		uint32_t port = ctrl.u.server.port;
		bool removed = false;

		IOLockLock(fLock);
		fCtrlPackets++;
		if (fServices) {
			for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
				if (fServices[i].used && !fServices[i].isLocal &&
				    fServices[i].service == svc && fServices[i].instance == inst &&
				    fServices[i].node == node && fServices[i].port == port) {
					fServices[i].used = false;
					removed = true;
					break;
				}
			}
		}
		IOLockUnlock(fLock);

		if (removed) {
			notifyWatchers(false, svc, inst, node, port);
		}
		break;
	}
	case kIOQcomQrtrTypeDelProc: {
		if (payloadLen >= 12u) {
			IOLockLock(fLock);
			fCtrlPackets++;
			IOLockUnlock(fLock);
			removeNodeServices(ctrl.u.proc.node);
		}
		break;
	}
	case kIOQcomQrtrTypeResumeTx:
	case kIOQcomQrtrTypeDelClient:
	case kIOQcomQrtrTypePing:
	case kIOQcomQrtrTypeNewLookup:
	case kIOQcomQrtrTypeDelLookup:
	case kIOQcomQrtrTypeExit: {
		IOLockLock(fLock);
		fCtrlPackets++;
		IOLockUnlock(fLock);
		break;
	}
	default: {
		IOLockLock(fLock);
		fRxErrors++;
		IOLockUnlock(fLock);
		break;
	}
	}
}

void
IOQcomQRTR::handleEdgePacket(uint32_t edgeIdx, const void *data, uint32_t len)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !data || len < sizeof(IOQcomQrtrHdrV2) || (len & 3u) != 0u) {
		if (fLock) {
			IOLockLock(fLock);
			fRxErrors++;
			IOLockUnlock(fLock);
		}
		return;
	}
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	const uint8_t *bytes = (const uint8_t *)data;
	uint8_t ver = bytes[0];

	uint32_t type = 0u, srcNode = 0u, srcPort = 0u, dstNode = 0u, dstPort = 0u, size = 0u, hdrLen = 0u;
	bool confirmRx = false;

	if (ver == (uint8_t)kIOQcomQrtrProtoVer1) {
		if (len < (uint32_t)sizeof(IOQcomQrtrHdrV1)) {
			IOLockLock(fLock);
			fRxErrors++;
			IOLockUnlock(fLock);
			return;
		}
		IOQcomQrtrHdrV1 v1;
		memcpy(&v1, bytes, sizeof(v1));
		hdrLen    = (uint32_t)sizeof(v1);
		type      = v1.type;
		srcNode   = v1.srcNode;
		srcPort   = v1.srcPort;
		confirmRx = (v1.confirmRx != 0u);
		size      = v1.size;
		dstNode   = v1.dstNode;
		dstPort   = v1.dstPort;
	} else if (ver == (uint8_t)kIOQcomQrtrProtoVer2) {
		IOQcomQrtrHdrV2 v2;
		memcpy(&v2, bytes, sizeof(v2));
		hdrLen    = (uint32_t)sizeof(v2) + (uint32_t)v2.optlen;
		type      = v2.type;
		confirmRx = ((v2.flags & kIOQcomQrtrFlagConfirmRx) != 0u);
		srcNode   = v2.srcNode;
		srcPort   = v2.srcPort;
		dstNode   = v2.dstNode;
		dstPort   = v2.dstPort;
		if (srcPort == (uint16_t)kIOQcomQrtrPortCtrl) srcPort = kIOQcomQrtrPortCtrl;
		if (dstPort == (uint16_t)kIOQcomQrtrPortCtrl) dstPort = kIOQcomQrtrPortCtrl;
		size      = v2.size;
	} else {
		IOLockLock(fLock);
		fRxErrors++;
		IOLockUnlock(fLock);
		return;
	}

	if (dstPort == kIOQcomQrtrPortCtrlLegacy) {
		dstPort = kIOQcomQrtrPortCtrl;
	}
	if (hdrLen > len || size > (len - hdrLen) || (hdrLen + qrtrAlign4(size)) != len) {
		IOLockLock(fLock);
		fRxErrors++;
		IOLockUnlock(fLock);
		return;
	}

	const uint8_t *payload = bytes + hdrLen;

	IOLockLock(fLock);
	fRxPackets++;
	if (type != kIOQcomQrtrTypeBye && !fEdges[edgeIdx].peerKnown && srcNode != kIOQcomQrtrNodeBcast) {
		fEdges[edgeIdx].peerKnown = true;
		fEdges[edgeIdx].peerNode = srcNode; /* Explicitly allows MPSS srcNode == 0! */
	}
	IOLockUnlock(fLock);

	if (dstPort == kIOQcomQrtrPortCtrl || type != kIOQcomQrtrTypeData) {
		handleControlPacket(edgeIdx, type, srcNode, srcPort, payload, size);
		return;
	}

	/* Auto-ack flow control when remote sets confirm_rx on a DATA packet. */
	if (confirmRx) {
		IOQcomQrtrCtrlPkt resume;
		memset(&resume, 0, sizeof(resume));
		resume.cmd           = kIOQcomQrtrTypeResumeTx;
		resume.u.client.node = dstNode;
		resume.u.client.port = dstPort;
		(void)sendWirePacketOnEdge(edgeIdx, kIOQcomQrtrTypeResumeTx,
		    fLocalNode, kIOQcomQrtrPortCtrl, srcNode, kIOQcomQrtrPortCtrl,
		    &resume, (uint32_t)sizeof(resume));
	}

	/* Dispatch DATA payload to matching local port outside fLock. */
	IOQcomQrtrRxCallback cb = NULL;
	void *cbCtx = NULL;
	IOLockLock(fLock);
	if (fPorts && !fStopping) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxPorts; ++i) {
			if (fPorts[i].used && fPorts[i].port == dstPort) {
				cb = fPorts[i].onRx;
				cbCtx = fPorts[i].ctx;
				break;
			}
		}
	}
	IOLockUnlock(fLock);

	if (cb) {
		cb(cbCtx, srcNode, srcPort, payload, size);
	}
}

/* ---- Public Local Port, Routing & Service Directory APIs ---- */

IOReturn
IOQcomQRTR::openPort(IOQcomQrtrRxCallback onRx, void *ctx, uint32_t *portOut, uint32_t requestedPort)
{
	if (!portOut || !fLock) return kIOReturnBadArgument;
	if (requestedPort == kIOQcomQrtrPortCtrl) return kIOReturnBadArgument;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fPorts) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}

	int32_t freeSlot = -1;
	for (uint32_t i = 0u; i < kIOQcomQrtrMaxPorts; ++i) {
		if (!fPorts[i].used && freeSlot < 0) freeSlot = (int32_t)i;
		if (requestedPort != 0u && fPorts[i].used && fPorts[i].port == requestedPort) {
			IOLockUnlock(fLock);
			return kIOReturnBusy;
		}
	}
	if (freeSlot < 0) {
		IOLockUnlock(fLock);
		return kIOReturnNoSpace;
	}

	uint32_t port = requestedPort;
	if (port == 0u) {
		bool found = false;
		for (uint32_t tries = 0u; tries < (kIOQcomQrtrMaxEphPort - kIOQcomQrtrMinEphPort + 1u); ++tries) {
			uint32_t cand = fNextEphPort++;
			if (fNextEphPort > kIOQcomQrtrMaxEphPort) fNextEphPort = kIOQcomQrtrMinEphPort;
			bool inUse = false;
			for (uint32_t i = 0u; i < kIOQcomQrtrMaxPorts; ++i) {
				if (fPorts[i].used && fPorts[i].port == cand) { inUse = true; break; }
			}
			if (!inUse) { port = cand; found = true; break; }
		}
		if (!found) {
			IOLockUnlock(fLock);
			return kIOReturnNoSpace;
		}
	}

	PortEntry &pe = fPorts[(uint32_t)freeSlot];
	pe.used = true;
	pe.port = port;
	pe.onRx = onRx;
	pe.ctx  = ctx;
	*portOut = port;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomQRTR::closePort(uint32_t port)
{
	if (!fLock || port == 0u) return kIOReturnBadArgument;

	struct LocalSvcCopy { uint32_t service, instance, node, port; };
	LocalSvcCopy withdrawn[16];
	uint32_t wcount = 0u;
	bool openEdges[kIOQcomGlinkEdgeCount] = { false, false, false, false };
	uint32_t edgeNodes[kIOQcomGlinkEdgeCount] = { 0u, 0u, 0u, 0u };
	bool foundPort = false;

	IOLockLock(fLock);
	if (fPorts) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxPorts; ++i) {
			if (fPorts[i].used && fPorts[i].port == port) {
				fPorts[i].used = false;
				fPorts[i].onRx = NULL;
				fPorts[i].ctx  = NULL;
				foundPort = true;
				break;
			}
		}
	}
	if (foundPort && fServices) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
			if (fServices[i].used && fServices[i].isLocal && fServices[i].port == port) {
				if (wcount < 16u) {
					withdrawn[wcount] = { fServices[i].service, fServices[i].instance,
					                      fServices[i].node, fServices[i].port };
					wcount++;
				}
				fServices[i].used = false;
			}
		}
		for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
			openEdges[e] = fEdges[e].channelOpen;
			edgeNodes[e] = fEdges[e].peerKnown ? fEdges[e].peerNode : kIOQcomQrtrNodeBcast;
		}
	}
	IOLockUnlock(fLock);

	if (!foundPort) return kIOReturnNotFound;

	for (uint32_t i = 0u; i < wcount; ++i) {
		IOQcomQrtrCtrlPkt ctrl;
		memset(&ctrl, 0, sizeof(ctrl));
		ctrl.cmd               = kIOQcomQrtrTypeDelServer;
		ctrl.u.server.service  = withdrawn[i].service;
		ctrl.u.server.instance = withdrawn[i].instance;
		ctrl.u.server.node     = withdrawn[i].node;
		ctrl.u.server.port     = withdrawn[i].port;
		for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
			if (openEdges[e]) {
				(void)sendWirePacketOnEdge(e, kIOQcomQrtrTypeDelServer,
				    fLocalNode, kIOQcomQrtrPortCtrl, edgeNodes[e], kIOQcomQrtrPortCtrl,
				    &ctrl, (uint32_t)sizeof(ctrl));
			}
		}
		notifyWatchers(false, withdrawn[i].service, withdrawn[i].instance,
		    withdrawn[i].node, withdrawn[i].port);
	}
	if (port != kIOQcomQrtrPortCtrl && port != kIOQcomQrtrPortCtrlLegacy) {
		IOQcomQrtrCtrlPkt cdel;
		memset(&cdel, 0, sizeof(cdel));
		cdel.cmd           = kIOQcomQrtrTypeDelClient;
		cdel.u.client.node = fLocalNode;
		cdel.u.client.port = port;
		for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
			if (openEdges[e]) {
				(void)sendWirePacketOnEdge(e, kIOQcomQrtrTypeDelClient,
				    fLocalNode, kIOQcomQrtrPortCtrl, edgeNodes[e], kIOQcomQrtrPortCtrl,
				    &cdel, (uint32_t)sizeof(cdel));
			}
		}
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomQRTR::send(uint32_t fromPort, uint32_t dstNode, uint32_t dstPort,
    const void *data, uint32_t len)
{
	if (!data || len == 0u || len > kIOQcomQrtrMaxPayload || !fLock) {
		return kIOReturnBadArgument;
	}

	/* Local node loopback delivery (enables local QMI client <-> server testing & IPC). */
	if (dstNode == fLocalNode) {
		IOQcomQrtrRxCallback cb = NULL;
		void *cbCtx = NULL;
		IOLockLock(fLock);
		if (!fReady || fStopping || !fPorts) {
			IOLockUnlock(fLock);
			return kIOReturnNotReady;
		}
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxPorts; ++i) {
			if (fPorts[i].used && fPorts[i].port == dstPort) {
				cb = fPorts[i].onRx;
				cbCtx = fPorts[i].ctx;
				fTxPackets++;
				fRxPackets++;
				break;
			}
		}
		IOLockUnlock(fLock);
		if (!cb) return kIOReturnNotFound;
		cb(cbCtx, fLocalNode, fromPort, data, len);
		return kIOReturnSuccess;
	}

	/* Route to the edge whose peerKnown == true && peerNode == dstNode (handles MPSS node 0!). */
	int32_t targetEdge = -1;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
		if (fEdges[e].channelOpen && fEdges[e].peerKnown && fEdges[e].peerNode == dstNode) {
			targetEdge = (int32_t)e;
			break;
		}
	}
	IOLockUnlock(fLock);

	if (targetEdge < 0) return kIOReturnNotFound;

	return sendWirePacketOnEdge((uint32_t)targetEdge, kIOQcomQrtrTypeData,
	    fLocalNode, fromPort, dstNode, dstPort, data, len);
}

IOReturn
IOQcomQRTR::publishLocalService(uint32_t service, uint32_t instance, uint32_t localPort)
{
	if (!fLock || localPort == 0u) return kIOReturnBadArgument;

	bool openEdges[kIOQcomGlinkEdgeCount] = { false, false, false, false };
	uint32_t edgeNodes[kIOQcomGlinkEdgeCount] = { 0u, 0u, 0u, 0u };
	uint32_t localNode = fLocalNode;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fServices) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	int32_t freeSlot = -1;
	for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
		if (fServices[i].used) {
			if (fServices[i].isLocal && fServices[i].service == service &&
			    fServices[i].instance == instance && fServices[i].port == localPort) {
				IOLockUnlock(fLock);
				return kIOReturnSuccess;
			}
		} else if (freeSlot < 0) {
			freeSlot = (int32_t)i;
		}
	}
	if (freeSlot < 0) {
		IOLockUnlock(fLock);
		return kIOReturnNoSpace;
	}
	ServiceEntry &se = fServices[(uint32_t)freeSlot];
	se.used     = true;
	se.isLocal  = true;
	se.service  = service;
	se.instance = instance;
	se.node     = localNode;
	se.port     = localPort;
	se.edgeIdx  = kIOQcomGlinkEdgeCount;
	for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
		openEdges[e] = fEdges[e].channelOpen;
		edgeNodes[e] = fEdges[e].peerKnown ? fEdges[e].peerNode : kIOQcomQrtrNodeBcast;
	}
	IOLockUnlock(fLock);

	IOQcomQrtrCtrlPkt ctrl;
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.cmd               = kIOQcomQrtrTypeNewServer;
	ctrl.u.server.service  = service;
	ctrl.u.server.instance = instance;
	ctrl.u.server.node     = localNode;
	ctrl.u.server.port     = localPort;
	for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
		if (openEdges[e]) {
			(void)sendWirePacketOnEdge(e, kIOQcomQrtrTypeNewServer,
			    localNode, kIOQcomQrtrPortCtrl, edgeNodes[e], kIOQcomQrtrPortCtrl,
			    &ctrl, (uint32_t)sizeof(ctrl));
		}
	}
	notifyWatchers(true, service, instance, localNode, localPort);
	return kIOReturnSuccess;
}

IOReturn
IOQcomQRTR::unpublishLocalService(uint32_t service, uint32_t instance, uint32_t localPort)
{
	if (!fLock || localPort == 0u) return kIOReturnBadArgument;

	bool openEdges[kIOQcomGlinkEdgeCount] = { false, false, false, false };
	uint32_t edgeNodes[kIOQcomGlinkEdgeCount] = { 0u, 0u, 0u, 0u };
	bool found = false;
	uint32_t localNode = fLocalNode;

	IOLockLock(fLock);
	if (fServices) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
			if (fServices[i].used && fServices[i].isLocal &&
			    fServices[i].service == service && fServices[i].instance == instance &&
			    fServices[i].port == localPort) {
				fServices[i].used = false;
				found = true;
				break;
			}
		}
		for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
			openEdges[e] = fEdges[e].channelOpen;
			edgeNodes[e] = fEdges[e].peerKnown ? fEdges[e].peerNode : kIOQcomQrtrNodeBcast;
		}
	}
	IOLockUnlock(fLock);

	if (!found) return kIOReturnNotFound;

	IOQcomQrtrCtrlPkt ctrl;
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.cmd               = kIOQcomQrtrTypeDelServer;
	ctrl.u.server.service  = service;
	ctrl.u.server.instance = instance;
	ctrl.u.server.node     = localNode;
	ctrl.u.server.port     = localPort;
	for (uint32_t e = 0u; e < kIOQcomGlinkEdgeCount; ++e) {
		if (openEdges[e]) {
			(void)sendWirePacketOnEdge(e, kIOQcomQrtrTypeDelServer,
			    localNode, kIOQcomQrtrPortCtrl, edgeNodes[e], kIOQcomQrtrPortCtrl,
			    &ctrl, (uint32_t)sizeof(ctrl));
		}
	}
	notifyWatchers(false, service, instance, localNode, localPort);
	return kIOReturnSuccess;
}

IOReturn
IOQcomQRTR::addServiceWatcher(uint32_t service, uint32_t instanceMask, uint32_t instanceMatch,
    IOQcomQrtrServerCallback cb, void *ctx, uint32_t *watchIdOut)
{
	if (!cb || !fLock) return kIOReturnBadArgument;

	struct ReplayEntry { uint32_t service, instance, node, port; };
	ReplayEntry *replays = IONewZero(ReplayEntry, kIOQcomQrtrMaxServices);
	uint32_t rcount = 0u;

	IOLockLock(fLock);
	if (!fReady || fStopping || !fWatchers) {
		IOLockUnlock(fLock);
		if (replays) IODelete(replays, ReplayEntry, kIOQcomQrtrMaxServices);
		return kIOReturnNotReady;
	}
	int32_t freeSlot = -1;
	for (uint32_t i = 0u; i < kIOQcomQrtrMaxWatchers; ++i) {
		if (!fWatchers[i].used) { freeSlot = (int32_t)i; break; }
	}
	if (freeSlot < 0) {
		IOLockUnlock(fLock);
		if (replays) IODelete(replays, ReplayEntry, kIOQcomQrtrMaxServices);
		return kIOReturnNoSpace;
	}
	WatcherEntry &w = fWatchers[(uint32_t)freeSlot];
	w.used          = true;
	w.id            = fNextWatchId++;
	w.service       = service;
	w.instanceMask  = instanceMask;
	w.instanceMatch = instanceMatch;
	w.cb            = cb;
	w.ctx           = ctx;
	if (watchIdOut) *watchIdOut = w.id;

	if (fServices && replays) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices && rcount < kIOQcomQrtrMaxServices; ++i) {
			ServiceEntry &se = fServices[i];
			if (!se.used) continue;
			if (service != 0u && se.service != service) continue;
			if (instanceMask != 0u && ((se.instance & instanceMask) != (instanceMatch & instanceMask))) {
				continue;
			}
			replays[rcount++] = { se.service, se.instance, se.node, se.port };
		}
	}
	IOLockUnlock(fLock);

	if (replays) {
		for (uint32_t i = 0u; i < rcount; ++i) {
			cb(ctx, true, replays[i].service, replays[i].instance, replays[i].node, replays[i].port);
		}
		IODelete(replays, ReplayEntry, kIOQcomQrtrMaxServices);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomQRTR::removeServiceWatcher(uint32_t watchId)
{
	if (!fLock || watchId == 0u) return kIOReturnBadArgument;
	IOLockLock(fLock);
	bool found = false;
	if (fWatchers) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxWatchers; ++i) {
			if (fWatchers[i].used && fWatchers[i].id == watchId) {
				fWatchers[i].used = false;
				fWatchers[i].cb   = NULL;
				fWatchers[i].ctx  = NULL;
				found = true;
				break;
			}
		}
	}
	IOLockUnlock(fLock);
	return found ? kIOReturnSuccess : kIOReturnNotFound;
}

IOReturn
IOQcomQRTR::findService(uint32_t service, uint32_t instanceMask, uint32_t instanceMatch,
    uint32_t *nodeOut, uint32_t *portOut, uint32_t *instanceOut)
{
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	if (!fReady || fStopping || !fServices) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
		ServiceEntry &se = fServices[i];
		if (!se.used || se.service != service) continue;
		if (instanceMask != 0u && ((se.instance & instanceMask) != (instanceMatch & instanceMask))) {
			continue;
		}
		if (nodeOut) *nodeOut = se.node;
		if (portOut) *portOut = se.port;
		if (instanceOut) *instanceOut = se.instance;
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);
	return kIOReturnNotFound;
}

IOReturn
IOQcomQRTR::copyEdgeServices(uint32_t edgeIdx, IOQcomQrtrServiceInfo *out,
    uint32_t maxOut, uint32_t *countOut, uint32_t *peerNodeOut)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !countOut || !fLock) return kIOReturnBadArgument;
	*countOut = 0u;
	if (peerNodeOut) *peerNodeOut = 0xffffffffu;

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	if (peerNodeOut && fEdges[edgeIdx].peerKnown) {
		*peerNodeOut = fEdges[edgeIdx].peerNode;
	}
	uint32_t total = 0u;
	if (fServices) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
			const ServiceEntry &se = fServices[i];
			if (!se.used || se.isLocal || se.edgeIdx != edgeIdx) continue;
			if (out && total < maxOut) {
				out[total].service  = se.service;
				out[total].instance = se.instance;
				out[total].node     = se.node;
				out[total].port     = se.port;
				out[total].edgeIdx  = se.edgeIdx;
				out[total].isLocal  = false;
			}
			total++;
		}
	}
	IOLockUnlock(fLock);
	*countOut = total;
	return kIOReturnSuccess;
}

/* ---- IOService Lifecycle & Async GLINK Binding ---- */

bool
IOQcomQRTR::glinkMatchedHandler(void *ctx, IOQcomGLINK *gl)
{
	IOQcomQRTR *self = (IOQcomQRTR *)ctx;
	if (!self || !gl || !self->fLock) return true;

	IOLockLock(self->fLock);
	if (self->fStopping) {
		IOLockUnlock(self->fLock);
		return false;
	}
	if (!self->fGlink) {
		gl->retain();
		self->fGlink = gl;
	}
	IOLockUnlock(self->fLock);

	self->tryScheduleBindWork();
	return false;
}

void
IOQcomQRTR::tryScheduleBindWork(void)
{
	if (!fLock || !fBindCall) return;
	bool shouldSchedule = false;
	IOLockLock(fLock);
	if (!fStopping && !fBindScheduled && fGlink != NULL) {
		fBindScheduled = true;
		shouldSchedule = true;
	}
	IOLockUnlock(fLock);
	if (shouldSchedule) {
		thread_call_enter(fBindCall);
	}
}

void
IOQcomQRTR::runBindWork(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	IOQcomGLINK *gl = NULL;
	IOLockLock(fLock);
	if (!fStopping && fGlink) {
		gl = fGlink;
		gl->retain();
	}
	IOLockUnlock(fLock);
	if (!gl) return;

	IOQcomGlinkClientOps ops;
	ops.ctx     = this;
	ops.onRx    = &IOQcomQRTR::glinkRxCallback;
	ops.onState = &IOQcomQRTR::glinkStateCallback;

	uint32_t boundMask = 0u;
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) break;
		if (gl->registerChannelClient(i, "IPCRTR", &ops,
		    kIOQcomGlinkDefaultRxIntents, kIOQcomGlinkDefaultRxIntentSz) == kIOReturnSuccess) {
			boundMask |= (1u << i);
		}
	}
	gl->release();

	bool logNow = false;
	IOLockLock(fLock);
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		if ((boundMask & (1u << i)) != 0u) {
			fEdges[i].clientRegistered = true;
		}
	}
	if (!fReadyLogged && !fStopping) {
		fReadyLogged = true;
		logNow = true;
	}
	IOLockUnlock(fLock);

	if (logNow) {
		SWEET_LOG_INFO(
		    "SWEET QRTR: planID=H5 phase=ready result=0 local-node=%u edges=%u bound=%#x chan=IPCRTR rings=0\n",
		    fLocalNode, kIOQcomGlinkEdgeCount, boundMask);
	}
}

bool
IOQcomQRTR::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!qrtrReadU32Prop(provider, "sweet,qrtr-abi", &abi) || abi != kIOQcomQrtrAbiVersion) {
		SWEET_LOG_ERROR("SWEET QRTR: planID=H5 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t mode = 1u;
	(void)PE_parse_boot_argn("sweetqrtr", &mode, sizeof(mode));
	fMode = mode;
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET QRTR: planID=H5 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	uint32_t nodeProp = kIOQcomQrtrLocalNode;
	if (qrtrReadU32Prop(provider, "sweet,qrtr-local-node", &nodeProp)) {
		fLocalNode = nodeProp;
	}

	fLock      = IOLockAlloc();
	fBindCall  = thread_call_allocate(&IOQcomQRTR::bindWorkTrampoline, (thread_call_param_t)this);
	fPorts     = IONewZero(PortEntry, kIOQcomQrtrMaxPorts);
	fServices  = IONewZero(ServiceEntry, kIOQcomQrtrMaxServices);
	fWatchers  = IONewZero(WatcherEntry, kIOQcomQrtrMaxWatchers);
	if (!fLock || !fBindCall || !fPorts || !fServices || !fWatchers) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (sSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET QRTR: planID=H5 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	provider->retain();
	fProvider = provider;

	IOLockLock(fLock);
	fReady = true;
	fGlink = IOQcomGLINK::copyController();
	bool needGlink = (fGlink == NULL);
	IOLockUnlock(fLock);

	if (!sSlot.publish(this)) {
		shutdown();
		SWEET_LOG_WARN("SWEET QRTR: planID=H5 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (needGlink) {
		fGlinkNotifier = IOQcomGLINK::watchController(
		    &IOQcomQRTR::glinkMatchedHandler, this);
	}

	tryScheduleBindWork();

	setProperty("SweetQrtrABI", (unsigned long long)kIOQcomQrtrAbiVersion, 32);
	setProperty("SweetQrtrLocalNode", (unsigned long long)fLocalNode, 32);
	registerService();
	return true;
}

IOReturn
IOQcomQRTR::copySnapshot(IOQcomQrtrSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	out->ready     = fReady && !fStopping;
	out->localNode = fLocalNode;
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		if (fEdges[i].clientRegistered) out->edgesBoundMask |= (1u << i);
		if (fEdges[i].channelOpen)      out->edgesOpenMask  |= (1u << i);
		if (fEdges[i].peerKnown)        out->edgesKnownMask |= (1u << i);
	}
	if (fPorts) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxPorts; ++i) {
			if (fPorts[i].used) out->activePorts++;
		}
	}
	if (fServices) {
		for (uint32_t i = 0u; i < kIOQcomQrtrMaxServices; ++i) {
			if (fServices[i].used) {
				out->knownServices++;
				if (fServices[i].isLocal) out->localServices++;
			}
		}
	}
	out->rxPackets   = fRxPackets;
	out->txPackets   = fTxPackets;
	out->ctrlPackets = fCtrlPackets;
	out->rxErrors    = fRxErrors;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomQRTR::shutdown(void)
{
	sSlot.unpublish(this);
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	if (fLock) {
		IOLockLock(fLock);
		fReady = false;
		IOLockUnlock(fLock);
	}
	if (fGlinkNotifier) {
		fGlinkNotifier->remove();
		fGlinkNotifier = NULL;
	}
	if (fBindCall) {
		thread_call_cancel_wait(fBindCall);
	}
}

void
IOQcomQRTR::releaseResources(void)
{
	if (fGlinkNotifier) { fGlinkNotifier->remove(); fGlinkNotifier = NULL; }
	if (fBindCall) {
		thread_call_cancel_wait(fBindCall);
		thread_call_free(fBindCall);
		fBindCall = NULL;
	}
	if (fLock) {
		IOLockLock(fLock);
		if (fPorts)    IODelete(fPorts, PortEntry, kIOQcomQrtrMaxPorts);
		if (fServices) IODelete(fServices, ServiceEntry, kIOQcomQrtrMaxServices);
		if (fWatchers) IODelete(fWatchers, WatcherEntry, kIOQcomQrtrMaxWatchers);
		IOLockUnlock(fLock);
		IOLockFree(fLock);
		fLock = NULL;
	} else {
		if (fPorts)    IODelete(fPorts, PortEntry, kIOQcomQrtrMaxPorts);
		if (fServices) IODelete(fServices, ServiceEntry, kIOQcomQrtrMaxServices);
		if (fWatchers) IODelete(fWatchers, WatcherEntry, kIOQcomQrtrMaxWatchers);
	}
	if (fGlink)    { fGlink->release(); fGlink = NULL; }
	if (fProvider) { fProvider->release(); fProvider = NULL; }
}

bool
IOQcomQRTR::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomQRTR::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomQRTR::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
