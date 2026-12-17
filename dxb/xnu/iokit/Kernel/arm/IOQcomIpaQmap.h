/*
 * IOQcomIpaQmap.h - Pure-logic QMAP v1 4-byte Big-Endian framing & aggregated
 * RX demultiplexer for SM8150 IPA v4.1 (B4 cellular data plane).
 *
 * Wire format (Qualcomm QMAP v1, no checksum offload):
 *   byte 0: [7] CD (1=command, 0=IP data), [6] reserved(0), [5:0] pad_len (0..63)
 *   byte 1: mux_id (1..4 -> pdp_ip0..3)
 *   byte 2..3: big-endian pkt_len_with_pad (excludes 4-byte QMAP header)
 *
 * Zero IOKit/XNU dependencies; zero >= 256 B stack arrays; 100% host ASan/UBSan testable.
 */
#ifndef IOQCOM_IPA_QMAP_H
#define IOQCOM_IPA_QMAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum : uint32_t {
	kIOQcomQmapHdrLen         = 4u,
	kIOQcomQmapFlagCmd        = 0x80u,
	kIOQcomQmapPadMask        = 0x3fu,
	kIOQcomQmapMinMuxId       = 1u,
	kIOQcomQmapMaxMuxId       = 4u,
	kIOQcomQmapMaxMtu         = 1500u,
	kIOQcomQmapMaxTxFrame     = 2048u,
	kIOQcomQmapMaxRxAggBytes  = 16384u,
	kIOQcomQmapIpv4MinHdr     = 20u,
	kIOQcomQmapIpv6MinHdr     = 40u,
};

struct IOQcomQmapDemuxStats {
	uint32_t dataPkts;
	uint32_t cmdPkts;
	uint32_t badFrames;
	uint32_t bytesDelivered;
};

typedef void (*IOQcomQmapRxFn)(void *ctx, uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen);

static inline bool
ioQcomQmapMuxValid(uint32_t muxId)
{
	return (muxId >= kIOQcomQmapMinMuxId && muxId <= kIOQcomQmapMaxMuxId);
}

static inline uint32_t
ioQcomQmapIpVersion(const uint8_t *ip, uint32_t len)
{
	if (!ip || len < kIOQcomQmapIpv4MinHdr) return 0u;
	uint32_t ver = (uint32_t)(ip[0] >> 4);
	if (ver == 4u) {
		uint32_t ihl = (uint32_t)(ip[0] & 0x0fu) * 4u;
		uint32_t tot = ((uint32_t)ip[2] << 8) | (uint32_t)ip[3];
		if (ihl < kIOQcomQmapIpv4MinHdr || tot < ihl || tot > len) return 0u;
		return 4u;
	}
	if (ver == 6u) {
		if (len < kIOQcomQmapIpv6MinHdr) return 0u;
		uint32_t pay = ((uint32_t)ip[4] << 8) | (uint32_t)ip[5];
		if (kIOQcomQmapIpv6MinHdr + pay > len) return 0u;
		return 6u;
	}
	return 0u;
}

/*
 * Encode one Raw IPv4/IPv6 packet into a QMAP v1 TX frame (4-byte BE header + payload).
 * Returns total encoded bytes (4 + ipLen) or 0 on invalid arguments/overflow.
 */
static inline uint32_t
ioQcomQmapEncode(uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen,
    uint8_t *out, uint32_t outCap)
{
	if (!out || !ipPkt || !ioQcomQmapMuxValid(muxId)) return 0u;
	if (ipLen == 0u || ipLen > kIOQcomQmapMaxMtu || ipLen > 0xffffu) return 0u;
	if (kIOQcomQmapHdrLen + ipLen > outCap) return 0u;
	if (ioQcomQmapIpVersion(ipPkt, ipLen) == 0u) return 0u;

	out[0] = 0u; /* CD=0, pad=0 */
	out[1] = muxId;
	out[2] = (uint8_t)((ipLen >> 8) & 0xffu);
	out[3] = (uint8_t)(ipLen & 0xffu);
	memcpy(out + kIOQcomQmapHdrLen, ipPkt, ipLen);
	return kIOQcomQmapHdrLen + ipLen;
}

/*
 * Demultiplex an aggregated QMAP v1 RX buffer (up to 16 KiB) from IPA AP_MODEM_RX.
 * Delivers each validated IPv4/IPv6 packet to cb(ctx, muxId, ipPtr, ipLen).
 * Returns count of delivered data packets.
 */
static inline uint32_t
ioQcomQmapDemuxBatch(const uint8_t *buf, uint32_t bufLen,
    IOQcomQmapRxFn cb, void *ctx, IOQcomQmapDemuxStats *statsOut = nullptr)
{
	IOQcomQmapDemuxStats st = {};
	if (!buf || bufLen == 0u || bufLen > kIOQcomQmapMaxRxAggBytes) {
		if (bufLen > kIOQcomQmapMaxRxAggBytes) st.badFrames++;
		if (statsOut) *statsOut = st;
		return 0u;
	}

	uint32_t at = 0u;
	while (at + kIOQcomQmapHdrLen <= bufLen) {
		const uint8_t hdr0  = buf[at];
		const uint8_t muxId = buf[at + 1u];
		const uint32_t pktLenWithPad = ((uint32_t)buf[at + 2u] << 8) | (uint32_t)buf[at + 3u];
		const uint32_t rem = bufLen - at - kIOQcomQmapHdrLen;
		if (pktLenWithPad == 0u || pktLenWithPad > rem) {
			st.badFrames++;
			break;
		}
		if ((hdr0 & kIOQcomQmapFlagCmd) != 0u) {
			st.cmdPkts++;
		} else {
			const uint32_t pad = (uint32_t)(hdr0 & kIOQcomQmapPadMask);
			if (pad >= pktLenWithPad || !ioQcomQmapMuxValid(muxId)) {
				st.badFrames++;
			} else {
				const uint32_t ipLen = pktLenWithPad - pad;
				const uint8_t *ipPtr = buf + at + kIOQcomQmapHdrLen;
				if (ioQcomQmapIpVersion(ipPtr, ipLen) != 0u) {
					st.dataPkts++;
					st.bytesDelivered += ipLen;
					if (cb) cb(ctx, muxId, ipPtr, ipLen);
				} else {
					st.badFrames++;
				}
			}
		}
		at += kIOQcomQmapHdrLen + pktLenWithPad;
	}

	if (at < bufLen && (bufLen - at) < kIOQcomQmapHdrLen) {
		st.badFrames++;
	}
	if (statsOut) *statsOut = st;
	return st.dataPkts;
}

#endif /* IOQCOM_IPA_QMAP_H */
