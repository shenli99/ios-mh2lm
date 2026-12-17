/*
 * IOQcomBasebandPdp.h - Pure-logic WDS PDP context lifecycle tracker & WDA QMAP v1
 * sanitizer for SM8150 B4 cellular data plane (pdp_ip0..3 <-> QMAP mux 1..4).
 *
 * Tracks per-client WDS bind/family/start/stop/status messages so IPv4 (bit 0) and
 * IPv6 (bit 1) contexts on the same mux operate independently without tearing each
 * other down. Also sanitizes CommCenter WDA_SET_DATA_FORMAT (0x1a:0x0020) so endpoint
 * {3, 4} -> {4, 1}, aggregation stays basic QMAP v1 (5), and DL aggregate <= 16 KiB.
 *
 * Zero IOKit/XNU dependencies; zero >= 256 B stack arrays; 100% host ASan/UBSan testable.
 */
#ifndef IOQCOM_BASEBAND_PDP_H
#define IOQCOM_BASEBAND_PDP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "IOQcomBasebandData.h"

enum : uint32_t {
	kIOQcomBbPdpMaxIfaces       = 4u,      /* pdp_ip0..3 -> QMAP mux 1..4 */
	kIOQcomBbPdpFamilyIpv4Bit   = 1u << 0,
	kIOQcomBbPdpFamilyIpv6Bit   = 1u << 1,
	kIOQcomBbPdpWdsRuntimeSet   = 0x002du,
	kIOQcomBbPdpWdsSetIpFamily  = 0x004du,
	kIOQcomBbWdaProtoRawIp      = 2u,
	kIOQcomBbWdaAggrQmapV1      = 5u,
	kIOQcomBbWdaMaxDlAggBytes   = 16384u,
	kIOQcomBbWdaMaxDlAggPkts    = 32u,
};

struct IOQcomBbPdpClient {
	uint32_t ownerTag;      /* 1 + cid + (channel << 8), detects recycled QMUX client slots */
	uint16_t bindTxn;
	uint16_t familyTxn;
	uint16_t startTxn;
	uint16_t stopTxn;
	uint8_t  bindPending;
	uint8_t  familyPending;
	uint8_t  startPending;
	uint8_t  stopPending;
	uint8_t  mux;           /* 1..4 once WDS 0x00a2 succeeds */
	uint8_t  nextMux;
	uint8_t  family;        /* 4 or 6 */
	uint8_t  nextFamily;
	uint8_t  active;        /* 1 while WDS packet service is CONNECTED */
	uint8_t  settings;      /* bit 0 = IPv4 runtime, bit 1 = IPv6 runtime */
	uint32_t handle;        /* packet data handle from WDS 0x0020 response */
};

static inline uint32_t
ioQcomBbPdpFamilyBit(uint32_t ipVersion)
{
	return (ipVersion == 4u) ? kIOQcomBbPdpFamilyIpv4Bit
	     : (ipVersion == 6u) ? kIOQcomBbPdpFamilyIpv6Bit
	     : 0u;
}

static inline bool
ioQcomBbPdpMuxOk(uint32_t mux)
{
	return (mux >= 1u && mux <= kIOQcomBbPdpMaxIfaces);
}

static inline uint32_t
ioQcomBbPdpFindU8(const uint8_t *sdu, uint32_t n, uint32_t tlvType)
{
	uint32_t len = 0u;
	const uint8_t *v = ioQcomDataFindTlv(sdu, n, tlvType, &len);
	return (v && len == 1u) ? (uint32_t)v[0] : 0u;
}

static inline uint32_t
ioQcomBbPdpFindU32(const uint8_t *sdu, uint32_t n, uint32_t tlvType, bool *foundOut = nullptr)
{
	uint32_t len = 0u;
	const uint8_t *v = ioQcomDataFindTlv(sdu, n, tlvType, &len);
	if (!v || len != 4u) {
		if (foundOut) *foundOut = false;
		return 0u;
	}
	if (foundOut) *foundOut = true;
	return ioQcomDataRd32(v);
}

static inline void
ioQcomBbPdpClientReset(IOQcomBbPdpClient *c, uint32_t ownerTag = 0u)
{
	if (!c) return;
	memset(c, 0, sizeof(*c));
	c->ownerTag = ownerTag;
}

/*
 * Observe one WDS (service 0x01) request/response/indication SDU for a client slot.
 * Returns true if client state changed or a tracked WDS control message was processed.
 */
static inline bool
ioQcomBbPdpObserveWds(IOQcomBbPdpClient *c, const uint8_t *sdu, uint32_t n)
{
	if (!c || !ioQcomDataSduValid(sdu, n)) return false;
	const uint8_t  ctl = sdu[0];
	const uint16_t txn = ioQcomQmuxRd16(sdu + 1);
	const uint16_t msg = ioQcomQmuxRd16(sdu + 3);

	if (ctl == kIOQcomQmuxTypeRequest) {
		if (msg == kIOQcomWdsBindMuxDataPort) {
			c->bindTxn     = txn;
			c->nextMux     = (uint8_t)ioQcomBbPdpFindU8(sdu, n, 0x11u);
			c->bindPending = 1u;
			return true;
		}
		if (msg == kIOQcomBbPdpWdsSetIpFamily) {
			c->familyTxn     = txn;
			c->nextFamily    = (uint8_t)ioQcomBbPdpFindU8(sdu, n, 0x01u);
			c->familyPending = 1u;
			return true;
		}
		if (msg == kIOQcomWdsStartNetwork) {
			c->startTxn     = txn;
			c->startPending = 1u;
			const uint32_t fam = ioQcomBbPdpFindU8(sdu, n, 0x19u);
			if (ioQcomBbPdpFamilyBit(fam) != 0u) {
				c->family = (uint8_t)fam;
			}
			return true;
		}
		if (msg == kIOQcomWdsStopNetwork) {
			c->stopTxn     = txn;
			c->stopPending = 1u;
			return true;
		}
		return false;
	}

	if (ctl == kIOQcomQmuxTypeResponse) {
		const uint32_t err = ioQcomDataRespError(sdu, n);
		if (msg == kIOQcomWdsBindMuxDataPort && c->bindPending && txn == c->bindTxn) {
			c->bindPending = 0u;
			if (err == 0u) {
				c->mux      = c->nextMux;
				c->active   = 0u;
				c->settings = 0u;
				c->handle   = 0u;
			}
			return true;
		}
		if (msg == kIOQcomBbPdpWdsSetIpFamily && c->familyPending && txn == c->familyTxn) {
			c->familyPending = 0u;
			if (err == 0u) c->family = c->nextFamily;
			return true;
		}
		if (msg == kIOQcomWdsStartNetwork && c->startPending && txn == c->startTxn) {
			c->startPending = 0u;
			if (err == 0u) {
				bool hasHandle = false;
				const uint32_t hdl = ioQcomBbPdpFindU32(sdu, n, 0x01u, &hasHandle);
				if (hasHandle && hdl != 0xffffffffu) {
					c->handle = hdl;
					c->active = 1u;
					/* Default to IPv4 if CommCenter never issued 0x004d or TLV 0x19. */
					if (ioQcomBbPdpFamilyBit(c->family) == 0u) c->family = 4u;
				}
			}
			return true;
		}
		if (msg == kIOQcomWdsStopNetwork && c->stopPending && txn == c->stopTxn) {
			c->stopPending = 0u;
			if (err == 0u) {
				c->active   = 0u;
				c->settings = 0u;
				c->handle   = 0u;
			}
			return true;
		}
		if (msg == kIOQcomBbPdpWdsRuntimeSet && err == 0u) {
			uint32_t len = 0u;
			uint8_t s = 0u;
			if (ioQcomDataFindTlv(sdu, n, 0x1eu, &len) && len == 4u) s |= kIOQcomBbPdpFamilyIpv4Bit;
			if (ioQcomDataFindTlv(sdu, n, 0x25u, &len) && len == 17u) s |= kIOQcomBbPdpFamilyIpv6Bit;
			c->settings = s;
			return true;
		}
		if (msg == kIOQcomWdsPacketSvcStatus && err == 0u) {
			c->active = (ioQcomBbPdpFindU8(sdu, n, 0x01u) == 2u) ? 1u : 0u;
			if (!c->active) c->settings = 0u;
			return true;
		}
		return false;
	}

	if (ctl == kIOQcomQmuxTypeIndication && msg == kIOQcomWdsPacketSvcStatus) {
		uint32_t len = 0u;
		const uint8_t *v = ioQcomDataFindTlv(sdu, n, 0x01u, &len);
		if (!v || len < 2u) return false;
		c->active = (v[0] == 2u) ? 1u : 0u;
		if (!c->active) {
			c->settings = 0u;
			c->handle   = 0u;
		} else if (ioQcomBbPdpFamilyBit(c->family) == 0u) {
			c->family = 4u;
		}
		return true;
	}

	return false;
}

static inline uint32_t
ioQcomBbPdpActiveFamilies(const IOQcomBbPdpClient *clients, uint32_t count, uint32_t mux)
{
	if (!clients || !ioQcomBbPdpMuxOk(mux)) return 0u;
	uint32_t mask = 0u;
	for (uint32_t i = 0u; i < count; ++i) {
		if (clients[i].mux == mux && clients[i].active) {
			mask |= ioQcomBbPdpFamilyBit(clients[i].family);
		}
	}
	return mask;
}

/*
 * Sanitize outbound WDA_SET_DATA_FORMAT (0x1a:0x0020) from CommCenter for SM8150 IPA v4.1:
 *   - Rewrite TLV 0x17 endpoint to {EMBEDDED=4, iface=1} (or insert if absent)
 *   - Force TLV 0x11 link_prot = Raw IP (2)
 *   - Clamp TLV 0x12 (UL aggr) & TLV 0x13 (DL aggr) to QMAP v1 (5) so CommCenter cannot
 *     switch MPSS to QMAPv5 / checksum offload incompatible with our IPA v4.1 EP config
 *   - Clamp TLV 0x15 (DL max datagrams) <= 32 and TLV 0x16 (DL max size) <= 16384 B
 * Returns encoded SDU length (> 0) into out, or 0 if not WDA_SET_DATA_FORMAT or invalid.
 */
static inline uint32_t
ioQcomBbSanitizeWdaSetDataFormat(uint32_t service, const uint8_t *sdu, uint32_t n,
    uint8_t *out, uint32_t room)
{
	if (service != kIOQcomQmuxSvcWda || !sdu || !out || !ioQcomDataSduValid(sdu, n) ||
	    sdu[0] != kIOQcomQmuxTypeRequest || ioQcomQmuxRd16(sdu + 3) != kIOQcomWdaSetDataFormat) {
		return 0u;
	}
	const uint32_t end = kIOQcomQmuxSduHdrLen + (uint32_t)ioQcomQmuxRd16(sdu + 5);
	if (room < end + 16u) return 0u;

	memcpy(out, sdu, kIOQcomQmuxSduHdrLen);
	uint32_t w = kIOQcomQmuxSduHdrLen;
	bool sawEp = false;
	for (uint32_t at = kIOQcomQmuxSduHdrLen; at < end;) {
		const uint8_t  t = sdu[at];
		const uint32_t l = ioQcomQmuxRd16(sdu + at + 1);
		const uint8_t *v = sdu + at + 3;
		if (t == 0x17u && l == 8u) {
			sawEp = true;
			w += ioQcomDataPutEndpointTlv(out + w, room - w, 0x17u,
			    kIOQcomEpEmbedded, kIOQcomEpEmbeddedIface);
		} else if (t == 0x11u && l == 4u) {
			uint8_t rawIp[4];
			ioQcomDataWr32(rawIp, kIOQcomBbWdaProtoRawIp);
			w += ioQcomDataPutTlv(out + w, room - w, t, rawIp, 4u);
		} else if ((t == 0x12u || t == 0x13u) && l == 4u) {
			uint8_t qmap[4];
			ioQcomDataWr32(qmap, kIOQcomBbWdaAggrQmapV1);
			w += ioQcomDataPutTlv(out + w, room - w, t, qmap, 4u);
		} else if (t == 0x15u && l == 4u) {
			uint32_t pkts = ioQcomDataRd32(v);
			if (pkts == 0u || pkts > kIOQcomBbWdaMaxDlAggPkts) pkts = kIOQcomBbWdaMaxDlAggPkts;
			uint8_t b[4];
			ioQcomDataWr32(b, pkts);
			w += ioQcomDataPutTlv(out + w, room - w, t, b, 4u);
		} else if (t == 0x16u && l == 4u) {
			uint32_t sz = ioQcomDataRd32(v);
			if (sz == 0u || sz > kIOQcomBbWdaMaxDlAggBytes) sz = kIOQcomBbWdaMaxDlAggBytes;
			uint8_t b[4];
			ioQcomDataWr32(b, sz);
			w += ioQcomDataPutTlv(out + w, room - w, t, b, 4u);
		} else {
			w += ioQcomDataPutTlv(out + w, room - w, t, v, l);
		}
		at += 3u + l;
	}
	if (!sawEp) {
		uint32_t added = ioQcomDataPutEndpointTlv(out + w, room - w, 0x17u,
		    kIOQcomEpEmbedded, kIOQcomEpEmbeddedIface);
		if (added == 0u) return 0u;
		w += added;
	}
	ioQcomQmuxWr16(out + 5, w - kIOQcomQmuxSduHdrLen);
	return w;
}

/*
 * Check a WDA_SET_DATA_FORMAT response (0x1a:0x0020): returns true when link is
 * Raw IP (2), UL/DL aggregation is QMAP v1 (5), and DL max size fits 1..16384 B.
 */
static inline bool
ioQcomBbWdaRespIsQmapV1(const uint8_t *sdu, uint32_t n, uint32_t *dlMaxSizeOut = nullptr)
{
	if (!ioQcomDataSduValid(sdu, n) || sdu[0] != kIOQcomQmuxTypeResponse ||
	    ioQcomQmuxRd16(sdu + 3) != kIOQcomWdaSetDataFormat ||
	    ioQcomDataRespError(sdu, n) != 0u) {
		return false;
	}
	bool hasLlp = false, hasUl = false, hasDl = false, hasSz = false;
	const uint32_t llp = ioQcomBbPdpFindU32(sdu, n, 0x11u, &hasLlp);
	const uint32_t ul  = ioQcomBbPdpFindU32(sdu, n, 0x12u, &hasUl);
	const uint32_t dl  = ioQcomBbPdpFindU32(sdu, n, 0x13u, &hasDl);
	const uint32_t sz  = ioQcomBbPdpFindU32(sdu, n, 0x16u, &hasSz);
	if (dlMaxSizeOut) *dlMaxSizeOut = hasSz ? sz : 0u;
	return hasLlp && llp == kIOQcomBbWdaProtoRawIp &&
	       hasUl && ul == kIOQcomBbWdaAggrQmapV1 &&
	       hasDl && dl == kIOQcomBbWdaAggrQmapV1 &&
	       (!hasSz || (sz > 0u && sz <= kIOQcomBbWdaMaxDlAggBytes));
}

#endif /* IOQCOM_BASEBAND_PDP_H */
