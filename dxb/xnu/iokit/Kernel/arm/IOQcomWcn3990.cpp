/*
 * Qualcomm SM8150 WCN3990 Native SNOC Wi-Fi Driver (IOQcomWcn3990) — W3b Bring-Up.
 */
#include "IOQcomWcn3990.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static const uint16_t kDefaultScanFreqsMhz[kWcnScanChanCount] = {
	/* 2.4 GHz channels 1..13 */
	2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u,
	2447u, 2452u, 2457u, 2462u, 2467u, 2472u,
	/* 5 GHz non-DFS channels 36,40,44,48,149,153,157,161,165 */
	5180u, 5200u, 5220u, 5240u, 5745u, 5765u, 5785u, 5805u, 5825u,
};

static inline uint16_t
wcnLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
wcnLe32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
wcnPutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
wcnPutLe32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void
wcnPutLe64(uint8_t *p, uint64_t v)
{
	wcnPutLe32(p + 0u, (uint32_t)(v & 0xffffffffULL));
	wcnPutLe32(p + 4u, (uint32_t)(v >> 32));
}

static inline void
wcnPutTlvHdr(uint8_t *p, uint16_t tag, uint16_t len)
{
	/* WMI-TLV wire order (wmi-tlv.h:1578): __le16 len; __le16 tag; */
	wcnPutLe16(p + 0u, len);
	wcnPutLe16(p + 2u, tag);
}

static inline uint32_t
wcnCeBase(uint32_t ceId)
{
	return kIOQcomWcn3990Ce0Base + ceId * kIOQcomWcn3990CeStride;
}

static inline void
wcnDmaWriteBarrier(void)
{
#if defined(__aarch64__) && !defined(SWEET_ICNSS_HOST_TEST)
	__asm__ volatile("dsb st" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void
wcnDmaReadBarrier(void)
{
#if defined(__aarch64__) && !defined(SWEET_ICNSS_HOST_TEST)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

static IOQcomWcn3990 *gActiveWcn3990 = NULL;

} /* namespace */

/* ---- Standalone Pure Codecs & 802.11 Beacon/ProbeResp Parser (host-testable) ---- */

uint8_t
ioQcomWcnFreqToChannel(uint16_t freqMhz)
{
	if (freqMhz == 2484u) return 14u;
	if (freqMhz >= 2412u && freqMhz <= 2472u && ((freqMhz - 2412u) % 5u) == 0u) {
		return (uint8_t)(1u + (freqMhz - 2412u) / 5u);
	}
	if (freqMhz >= 5180u && freqMhz <= 5885u && ((freqMhz - 5000u) % 5u) == 0u) {
		return (uint8_t)((freqMhz - 5000u) / 5u);
	}
	return 0u;
}

uint16_t
ioQcomWcnChannelToFreq(uint32_t chanOrFreq)
{
	if (chanOrFreq >= 2412u && chanOrFreq <= 5925u) {
		return (uint16_t)chanOrFreq;
	}
	if (chanOrFreq >= 1u && chanOrFreq <= 13u) {
		return (uint16_t)(2407u + chanOrFreq * 5u);
	}
	if (chanOrFreq == 14u) {
		return 2484u;
	}
	if (chanOrFreq >= 36u && chanOrFreq <= 177u) {
		return (uint16_t)(5000u + chanOrFreq * 5u);
	}
	return 0u;
}

const char *
ioQcomWcnSecurityName(uint8_t sec)
{
	switch (sec) {
	case kWcnSecOpen:    return "OPEN";
	case kWcnSecWep:     return "WEP";
	case kWcnSecWpa:     return "WPA";
	case kWcnSecWpa2:    return "WPA2";
	case kWcnSecWpa3Sae: return "WPA3";
	case kWcnSecWpa23:   return "WPA2/3";
	default:             return "?";
	}
}

bool
ioQcomWcnParseBeaconOrProbe(const uint8_t *frame, uint32_t frameLen,
    uint16_t freqMhz, int16_t rssiDbm, WcnScanBss *out)
{
	if (!frame || !out || frameLen < 36u) return false;
	/* 802.11 MAC header (24 B) + fixed Beacon/ProbeResp body (12 B):
	 *   FC[0]: type = bits[3:2] (0=mgmt), subtype = bits[7:4] (8=Beacon, 5=ProbeResp). */
	uint8_t fc0 = frame[0];
	uint8_t ftype = (uint8_t)((fc0 >> 2) & 0x3u);
	uint8_t fsub  = (uint8_t)((fc0 >> 4) & 0xfu);
	if (ftype != 0u || (fsub != 8u && fsub != 5u)) return false;

	memset(out, 0, sizeof(*out));
	memcpy(out->bssid, frame + 16u, 6u);
	out->freqMhz = freqMhz;
	out->channel = ioQcomWcnFreqToChannel(freqMhz);
	out->rssiDbm = rssiDbm;

	uint16_t capab = wcnLe16(frame + 34u);
	bool privacy = (capab & 0x0010u) != 0u;
	bool hasRsn = false, hasWpa = false, hasPsk = false, hasSae = false;

	uint32_t pos = 36u;
	while (pos + 2u <= frameLen) {
		uint8_t ieId  = frame[pos + 0u];
		uint8_t ieLen = frame[pos + 1u];
		pos += 2u;
		if (pos + (uint32_t)ieLen > frameLen) break;
		const uint8_t *val = frame + pos;

		if (ieId == 0u) { /* SSID */
			uint32_t n = (ieLen > 32u) ? 32u : (uint32_t)ieLen;
			out->ssidLen = (uint8_t)n;
			for (uint32_t i = 0u; i < n; ++i) {
				uint8_t c = val[i];
				out->ssid[i] = (c >= 0x20u && c <= 0x7eu && c != '"') ? (char)c : '?';
			}
			out->ssid[n] = '\0';
		} else if (ieId == 3u && ieLen == 1u && out->channel == 0u) { /* DS Parameter Set */
			out->channel = val[0];
		} else if (ieId == 48u && ieLen >= 8u) { /* RSN IE (0x30) */
			hasRsn = true;
			/* version(2) + group(4) + pairwise_cnt(2) + pairwise(4*p) + akm_cnt(2) + akm(4*a) */
			uint32_t rpos = 6u;
			if (rpos + 2u <= ieLen) {
				uint16_t pcnt = wcnLe16(val + rpos);
				rpos += 2u + (uint32_t)pcnt * 4u;
				if (rpos + 2u <= ieLen) {
					uint16_t acnt = wcnLe16(val + rpos);
					rpos += 2u;
					for (uint16_t a = 0u; a < acnt && rpos + 4u <= ieLen; ++a, rpos += 4u) {
						if (val[rpos] == 0x00u && val[rpos + 1u] == 0x0fu && val[rpos + 2u] == 0xacu) {
							uint8_t suite = val[rpos + 3u];
							if (suite == 8u) hasSae = true;
							else if (suite == 2u || suite == 6u || suite == 1u) hasPsk = true;
						}
					}
				}
			}
		} else if (ieId == 221u && ieLen >= 4u) { /* Vendor Specific: MSFT WPA1 OUI */
			if (val[0] == 0x00u && val[1] == 0x50u && val[2] == 0xf2u && val[3] == 0x01u) {
				hasWpa = true;
			}
		}
		pos += (uint32_t)ieLen;
	}

	if (hasRsn) {
		if (hasSae && hasPsk) out->security = kWcnSecWpa23;
		else if (hasSae)      out->security = kWcnSecWpa3Sae;
		else                  out->security = kWcnSecWpa2;
	} else if (hasWpa) {
		out->security = kWcnSecWpa;
	} else if (privacy) {
		out->security = kWcnSecWep;
	} else {
		out->security = kWcnSecOpen;
	}
	return true;
}

bool
ioQcomWcnDecodeWmiSvcReady(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiSvcReadyInfo *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	bool gotEv = false;
	bool gotSvcBitmap = false;

	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		if (out->tlvCount < 6u) {
			out->tlvTags[out->tlvCount] = tag;
			out->tlvLens[out->tlvCount] = len;
			out->tlvCount++;
		}
		const uint8_t *val = tlvBuf + pos;

		if (tag == kWcnWmiTagSvcReadyEv && len >= 80u) {
			out->fwBuildVers = wcnLe32(val + 0u);
			out->abiVer0     = wcnLe32(val + 4u);
			out->abiVer1     = wcnLe32(val + 8u);
			out->phyCapab    = wcnLe32(val + 28u);
			out->numRfChains = wcnLe32(val + 36u);
			out->htCap       = wcnLe32(val + 40u);
			out->vhtCap      = wcnLe32(val + 44u);
			out->minTxPower  = wcnLe32(val + 52u);
			out->maxTxPower  = wcnLe32(val + 56u);
			out->numMemReqs  = wcnLe32(val + 72u);
			gotEv = true;
		} else if (tag == kWcnWmiTagHalRegCaps && len >= 4u) {
			out->eepromRd = wcnLe32(val + 0u);
		} else if (tag == kWcnWmiTagArrayU32 && !gotSvcBitmap && len >= 12u) {
			/* First ARRAY_UINT32 is wmi_service_bitmap (32 * u32, 4 bits per word per
			 * WMI_SERVICE_IS_ENABLED: svc_bmap[id/4] & BIT(id%4)); a second ARRAY_UINT32
			 * (wlan_dbs_hw_mode_list on WCN3990) MUST NOT overwrite it! */
			uint32_t words = (uint32_t)len / 4u;
			if (words > 32u) words = 32u;
			for (uint32_t wi = 0u; wi < words; ++wi) {
				out->svcBitmap[wi] = wcnLe32(val + wi * 4u);
			}
			out->svcBitmapWords = words;
			/* WMI_TLV_SERVICE_RX_FULL_REORDER = id 65 -> word 16, bit 1 (4-bit/word);
			 * short legacy 4-word vectors fall back to packed bit 65 (word 2, bit 1). */
			if (words > 16u) {
				out->hasRxFullReorder = ((out->svcBitmap[16] & (1u << 1)) != 0u);
			} else {
				out->hasRxFullReorder = ((out->svcBitmap[2] & (1u << 1)) != 0u);
			}
			gotSvcBitmap = true;
		} else if (tag == kWcnWmiTagArrayStruct) {
			uint32_t mpos = 0u;
			uint32_t cnt = 0u;
			while (mpos + 4u <= (uint32_t)len && cnt < 8u) {
				uint16_t mlen = wcnLe16(val + mpos + 0u);
				uint16_t mtag = wcnLe16(val + mpos + 2u);
				mpos += 4u;
				if (mpos + (uint32_t)mlen > (uint32_t)len) break;
				if (mtag == kWcnWmiTagHostMemReq && mlen >= 16u) {
					out->memReqs[cnt].reqId       = wcnLe32(val + mpos + 0u);
					out->memReqs[cnt].unitSize    = wcnLe32(val + mpos + 4u);
					out->memReqs[cnt].numUnitInfo = wcnLe32(val + mpos + 8u);
					out->memReqs[cnt].numUnits    = wcnLe32(val + mpos + 12u);
					cnt++;
				}
				mpos += (uint32_t)mlen;
			}
			out->numMemReqs = cnt;
		}
		pos += (uint32_t)len;
	}
	return gotEv;
}

bool
ioQcomWcnDecodeWmiReady(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiReadyInfo *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		if (tag == kWcnWmiTagReadyEv && len >= 36u) {
			memcpy(out->mac, tlvBuf + pos + 24u, 6u);
			out->status = wcnLe32(tlvBuf + pos + 32u);
			return true;
		}
		pos += (uint32_t)len;
	}
	return false;
}

bool
ioQcomWcnDecodeWmiScanEvent(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *evTypeOut, uint32_t *reasonOut, uint32_t *freqOut)
{
	if (!tlvBuf || tlvLen < 4u || !evTypeOut) return false;
	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		if (tag == kWcnWmiTagScanEv && len >= 24u) {
			*evTypeOut = wcnLe32(tlvBuf + pos + 0u);
			if (reasonOut) *reasonOut = wcnLe32(tlvBuf + pos + 4u);
			if (freqOut)   *freqOut   = wcnLe32(tlvBuf + pos + 8u);
			return true;
		}
		pos += (uint32_t)len;
	}
	return false;
}

bool
ioQcomWcnDecodeWmiMgmtRx(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiMgmtRxMeta *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	bool gotHdr = false;
	const uint8_t *framePtr = NULL;
	uint32_t arrayLen = 0u;

	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		const uint8_t *val = tlvBuf + pos;
		if (tag == kWcnWmiTagMgmtRxHdr && len >= 24u) {
			out->channelMhz = wcnLe32(val + 0u);
			out->snr        = wcnLe32(val + 4u);
			out->rate       = wcnLe32(val + 8u);
			out->phyMode    = wcnLe32(val + 12u);
			out->bufLen     = wcnLe32(val + 16u);
			out->status     = wcnLe32(val + 20u);
			gotHdr = true;
		} else if (tag == kWcnWmiTagArrayByte) {
			framePtr = val;
			arrayLen = (uint32_t)len;
		}
		pos += (uint32_t)len;
	}
	if (!gotHdr || !framePtr || out->bufLen == 0u || out->bufLen > arrayLen) {
		return false;
	}
	out->frame = framePtr;
	return true;
}

bool
ioQcomWcnDecodeWmiPdevStats(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiPdevStats *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	uint32_t numPdev = 0u, numMib = 0u;
	const uint8_t *data = NULL;
	uint32_t dataLen = 0u;

	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		const uint8_t *val = tlvBuf + pos;
		if (tag == kWcnWmiTagStatsEv && len >= 24u) {
			numPdev = wcnLe32(val + 4u);
			if (len >= 28u) {
				numMib = wcnLe32(val + 24u);
			}
		} else if (tag == kWcnWmiTagArrayByte) {
			data = val;
			dataLen = (uint32_t)len;
		}
		pos += (uint32_t)len;
	}
	/* wmi_pdev_stats_v2 (AR900B/WCN3990) = base(28 B) + tx_v2(140 B) + rx_v2(60 B) + mem(8 B) + peer(4 B) = 240 B;
	 * legacy wmi_pdev_stats_v1 = base(28 B) + tx_v1(92 B) + rx_v1(56 B) + peer(4 B) = 180 B. */
	if (numPdev == 0u || !data || dataLen < 176u) return false;
	out->numPdev = numPdev;
	out->numMib  = numMib;
	out->dataLen = dataLen;
	const bool isV2 = (dataLen >= 228u);
	const uint32_t stride = isV2 ? 240u : 180u;
	uint32_t count = 0u;
	for (uint32_t i = 0u; i < numPdev; ++i) {
		uint32_t off = i * stride;
		uint32_t minNeed = isV2 ? 228u : 176u;
		if (off + minNeed > dataLen) break;
		const uint8_t *elem = data + off;
		int32_t nf = (int32_t)wcnLe32(elem + 0u);
		if (nf != 0 || count == 0u) out->chanNf = nf;
		out->phyErrCnt += wcnLe32(elem + 20u);
		const uint8_t *tx = elem + 28u;
		const uint8_t *rx = elem + (isV2 ? 168u : 120u);
		out->txLocalEnqued += wcnLe32(tx + 20u);
		out->txHwQueued    += wcnLe32(tx + 28u);
		out->txHwReaped    += wcnLe32(tx + 32u);
		if (isV2) {
			out->txSeqPosted += wcnLe32(tx + 100u);
			out->txSeqDone   += wcnLe32(tx + 108u);
		}
		out->rxStatusRcvd  += wcnLe32(rx +  4u);
		out->rxHttMpdus    += wcnLe32(rx + 28u);
		out->rxLocMpdus    += wcnLe32(rx + 36u);
		out->rxPhyErrs     += wcnLe32(rx + 44u);
		out->rxPhyErrDrop  += wcnLe32(rx + 48u);
		out->rxMpduErrs    += wcnLe32(rx + 52u);
		if (isV2) {
			out->rxOvflErrs += wcnLe32(rx + 56u);
		}
		count++;
	}
	if (numMib > 0u) {
		uint32_t mibOff = numPdev * stride;
		if (mibOff + 28u <= dataLen) {
			const uint8_t *mb = data + mibOff;
			out->mibRxFrag   = wcnLe32(mb + 12u);
			out->mibRxFcsErr = wcnLe32(mb + 20u);
			out->mibTxFrm    = wcnLe32(mb + 24u);
		}
	}
	return (count > 0u);
}

bool
ioQcomWcnEncodeWmiInit(const WcnWmiHostMemChunk *chunks, uint32_t chunkCount,
    bool rxFullReorder, uint8_t *buf, uint32_t cap, uint32_t *lenOut, uint32_t chainMask)
{
	if (!buf || !lenOut || chunkCount > kWcnMaxHostMemChunks ||
	    (chunkCount > 0u && !chunks)) {
		return false;
	}
	if (chainMask == 0u || chainMask > 0x7u) chainMask = 0x3u;
	const uint32_t kInitCmdLen = 28u;
	const uint32_t kResCfgLen  = 176u; /* 44 * __le32 (verified wmi-tlv.h) */
	const uint32_t chunksLen   = chunkCount * (4u + 12u);
	const uint32_t total       = (4u + kInitCmdLen) + (4u + kResCfgLen) + (4u + chunksLen);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	/* TLV 1: WMI_TLV_TAG_STRUCT_INIT_CMD (28 B) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagInitCmd, (uint16_t)kInitCmdLen);
	pos += 4u;
	wcnPutLe32(buf + pos +  0u, kWcnWmiAbiVer0);
	wcnPutLe32(buf + pos +  4u, kWcnWmiAbiVer1);
	wcnPutLe32(buf + pos +  8u, kWcnWmiAbiNs0);
	wcnPutLe32(buf + pos + 12u, kWcnWmiAbiNs1);
	wcnPutLe32(buf + pos + 16u, kWcnWmiAbiNs2);
	wcnPutLe32(buf + pos + 20u, kWcnWmiAbiNs3);
	wcnPutLe32(buf + pos + 24u, chunkCount);
	pos += kInitCmdLen;

	/* TLV 2: WMI_TLV_TAG_STRUCT_RESOURCE_CONFIG (176 B, matches wmi-tlv.c:1542-1595) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagResourceCfg, (uint16_t)kResCfgLen);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +   0u, kWcnTargetNumVdevs);           /* num_vdevs = 4 */
	wcnPutLe32(c +   4u, kWcnTargetNumPeers);           /* num_peers = 14 */
	wcnPutLe32(c +   8u, rxFullReorder ? kWcnTargetNumVdevs : 0u); /* num_offload_peers */
	wcnPutLe32(c +  12u, rxFullReorder ? kWcnTargetNumVdevs : 0u); /* num_offload_reorder_bufs */
	wcnPutLe32(c +  16u, 2u);                           /* num_peer_keys */
	wcnPutLe32(c +  20u, kWcnTargetNumTids);            /* num_tids = 66 */
	wcnPutLe32(c +  24u, kWcnTargetAstSkidLimit);       /* ast_skid_limit = 6 */
	wcnPutLe32(c +  28u, 0x7u);                         /* tx_chain_mask (ath10k wmi-tlv.c:1558) */
	wcnPutLe32(c +  32u, 0x7u);                         /* rx_chain_mask (ath10k wmi-tlv.c:1559) */
	(void)chainMask;
	wcnPutLe32(c +  36u, 0x64u);                        /* rx_timeout_pri[0] */
	wcnPutLe32(c +  40u, 0x64u);                        /* rx_timeout_pri[1] */
	wcnPutLe32(c +  44u, 0x64u);                        /* rx_timeout_pri[2] */
	wcnPutLe32(c +  48u, 0x28u);                        /* rx_timeout_pri[3] */
	wcnPutLe32(c +  52u, kWcnRxDecapEthernet);          /* rx_decap_mode = ETHERNET (2) */
	wcnPutLe32(c +  56u, 4u);                           /* scan_max_pending_reqs */
	wcnPutLe32(c +  60u, kWcnTargetNumVdevs);           /* bmiss_offload_max_vdev */
	wcnPutLe32(c +  64u, kWcnTargetNumVdevs);           /* roam_offload_max_vdev */
	wcnPutLe32(c +  68u, 8u);                           /* roam_offload_max_ap_profiles */
	wcnPutLe32(c +  84u, 0x400u);                       /* tx_dbg_log_size */
	wcnPutLe32(c +  88u, kWcnTargetNumWdsEntries);      /* num_wds_entries = 2 */
	wcnPutLe32(c + 108u, 2u);                           /* gtk_offload_max_vdev */
	wcnPutLe32(c + 112u, kWcnTargetNumMsduDesc);        /* num_msdu_desc = 1056 */
	wcnPutLe32(c + 116u, 2u);                           /* max_frag_entries */
	wcnPutLe32(c + 120u, 1u);                           /* num_tdls_vdevs */
	wcnPutLe32(c + 124u, 0x20u);                        /* num_tdls_conn_table_entries */
	wcnPutLe32(c + 128u, 3u);                           /* beacon_tx_offload_max_vdev */
	wcnPutLe32(c + 132u, 5u);                           /* num_multicast_filter_entries */
	wcnPutLe32(c + 136u, 22u);                          /* num_wow_filters (TARGET_TLV_NUM_WOW_PATTERNS) */
	wcnPutLe32(c + 140u, 6u);                           /* num_keep_alive_pattern */
	wcnPutLe32(c + 148u, 1u);                           /* max_tdls_concurrent_sleep_sta */
	wcnPutLe32(c + 152u, 1u);                           /* max_tdls_concurrent_buffer_sta */
	pos += kResCfgLen;

	/* TLV 3: WMI_TLV_TAG_ARRAY_STRUCT of host_memory_chunk */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayStruct, (uint16_t)chunksLen);
	pos += 4u;
	for (uint32_t i = 0u; i < chunkCount; ++i) {
		wcnPutTlvHdr(buf + pos, kWcnWmiTagHostMemChunk, 12u);
		pos += 4u;
		wcnPutLe32(buf + pos + 0u, chunks[i].reqId);
		wcnPutLe32(buf + pos + 4u, chunks[i].iova);
		wcnPutLe32(buf + pos + 8u, chunks[i].size);
		pos += 12u;
	}

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiPdevSetParam(uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 16u) return false;
	memset(buf, 0, 16u);
	wcnPutTlvHdr(buf + 0u, kWcnWmiTagPdevSetParamCmd, 12u);
	wcnPutLe32(buf +  4u, 0u); /* pdev_id */
	wcnPutLe32(buf +  8u, paramId);
	wcnPutLe32(buf + 12u, paramValue);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiPdevSetRegdomain(uint32_t regd, uint32_t ctl2g, uint32_t ctl5g,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 28u) return false;
	memset(buf, 0, 28u);
	wcnPutTlvHdr(buf + 0u, kWcnWmiTagPdevSetRdCmd, 24u);
	wcnPutLe32(buf +  4u, 0u);    /* pdev_id */
	wcnPutLe32(buf +  8u, regd);  /* regd */
	wcnPutLe32(buf + 12u, regd);  /* regd_2ghz */
	wcnPutLe32(buf + 16u, regd);  /* regd_5ghz */
	wcnPutLe32(buf + 20u, ctl2g); /* conform_limit_2ghz */
	wcnPutLe32(buf + 24u, ctl5g); /* conform_limit_5ghz */
	*lenOut = 28u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevCreate(uint32_t vdevId, const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!mac || !buf || !lenOut) return false;
	const uint32_t kCmdLen = 20u; /* 3*u32 + wmi_mac_addr(8 B) */
	if (4u + kCmdLen > cap) return false;
	memset(buf, 0, 4u + kCmdLen);
	wcnPutTlvHdr(buf, kWcnWmiTagVdevCreateCmd, (uint16_t)kCmdLen);
	wcnPutLe32(buf +  4u, vdevId);
	wcnPutLe32(buf +  8u, kWcnWmiVdevTypeSta);
	wcnPutLe32(buf + 12u, 0u); /* WMI_TLV_VDEV_SUBTYPE_NONE */
	memcpy(buf + 16u, mac, 6u);
	*lenOut = 4u + kCmdLen;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevDelete(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 8u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevDeleteCmd, 4u);
	wcnPutLe32(buf + 4u, vdevId);
	*lenOut = 8u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevSetParam(uint32_t vdevId, uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 16u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevSetParamCmd, 12u);
	wcnPutLe32(buf +  4u, vdevId);
	wcnPutLe32(buf +  8u, paramId);
	wcnPutLe32(buf + 12u, paramValue);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiStaPsParam(uint32_t vdevId, uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 16u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagStaPsParamCmd, 12u);
	wcnPutLe32(buf +  4u, vdevId);
	wcnPutLe32(buf +  8u, paramId);
	wcnPutLe32(buf + 12u, paramValue);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiScanChanList(const uint16_t *freqsMhz, uint32_t count,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!freqsMhz || count == 0u || count > 64u || !buf || !lenOut) return false;
	const uint32_t chanElemLen = 4u + 24u; /* wmi_tlv(4) + wmi_channel(24) */
	const uint32_t arrLen      = count * chanElemLen;
	const uint32_t total       = (4u + 4u) + (4u + arrLen);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagScanChanListCmd, 4u);
	pos += 4u;
	wcnPutLe32(buf + pos, count);
	pos += 4u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayStruct, (uint16_t)arrLen);
	pos += 4u;
	for (uint32_t i = 0u; i < count; ++i) {
		uint32_t mhz = (uint32_t)freqsMhz[i];
		bool is5g = (mhz >= 5000u);
		/* Match ath10k_update_channel_list(): MODE_11A=0 / MODE_11G=1 +
		 * HT40_PLUS(1<<6) | ADHOC_ALLOWED(1<<8) | ALLOW_HT(1<<11) | ALLOW_VHT(1<<12). */
		uint32_t flags = (is5g ? 0u : 1u) | (1u << 6) | (1u << 8) | (1u << 11) | (1u << 12);
		wcnPutTlvHdr(buf + pos, kWcnWmiTagChannel, 24u);
		pos += 4u;
		wcnPutLe32(buf + pos +  0u, mhz);
		wcnPutLe32(buf + pos +  4u, mhz);
		wcnPutLe32(buf + pos +  8u, 0u);
		wcnPutLe32(buf + pos + 12u, flags);
		/* reginfo0: min_power=0, max_power=40 (20dBm), reg_power=40, reg_classid=0 */
		buf[pos + 16u] = 0u;
		buf[pos + 17u] = 40u;
		buf[pos + 18u] = 40u;
		buf[pos + 19u] = 0u;
		/* reginfo1: antenna_max=0, max_tx_power=40 */
		buf[pos + 20u] = 0u;
		buf[pos + 21u] = 40u;
		pos += 24u;
	}

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiStartScan(uint32_t vdevId, uint32_t scanId,
    const uint16_t *freqsMhz, uint32_t count, const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut, bool passive)
{
	(void)mac;
	if (!freqsMhz || count == 0u || count > 64u || !buf || !lenOut) return false;
	const uint32_t kCmdLen   = 100u; /* common(60) + 6*u32(24) + mac(8) + mask(8) */
	const uint32_t chanLen   = count * 4u;
	const uint32_t numSsids  = passive ? 0u : 1u;
	const uint32_t ssidLen   = numSsids * 36u; /* 1 wildcard empty SSID (active) or 0 (passive) */
	const uint32_t bssidLen  = 8u;   /* 1 broadcast BSSID ff:ff:ff:ff:ff:ff */
	const uint32_t total     = (4u + kCmdLen) + (4u + chanLen) + (4u + ssidLen) +
	                           (4u + bssidLen) + 4u;
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagStartScanCmd, (uint16_t)kCmdLen);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, kWcnWmiScanReqPrefix | (scanId & 0xfffu)); /* scan_id */
	wcnPutLe32(c +  4u, kWcnWmiScanReqPrefix | 1u);                /* scan_req_id */
	wcnPutLe32(c +  8u, vdevId);                                   /* vdev_id */
	wcnPutLe32(c + 12u, 1u);                                       /* WMI_SCAN_PRIORITY_LOW */
	/* Exact ath10k_wmi_start_scan_init() notify_scan_events = 0x11f */
	wcnPutLe32(c + 16u, kWcnWmiScanEvStarted | kWcnWmiScanEvCompleted |
	                    kWcnWmiScanEvBssChan | kWcnWmiScanEvForeignChan |
	                    kWcnWmiScanEvDequeued | kWcnWmiScanEvForeignExit);
	wcnPutLe32(c + 20u, 50u);                                      /* dwell_time_active */
	wcnPutLe32(c + 24u, 150u);                                     /* dwell_time_passive */
	wcnPutLe32(c + 28u, 50u);                                      /* min_rest_time */
	wcnPutLe32(c + 32u, 500u);                                     /* max_rest_time */
	wcnPutLe32(c + 36u, 0u);                                       /* repeat_probe_time */
	wcnPutLe32(c + 40u, 0u);                                       /* probe_spacing_time */
	wcnPutLe32(c + 44u, 0u);                                       /* idle_time */
	wcnPutLe32(c + 48u, 20000u);                                   /* max_scan_time */
	wcnPutLe32(c + 52u, 5u);                                       /* probe_delay */
	/* Active scan adds BCAST_PROBE_REQ | CCK | OFDM rates (matching qcacld-3.0);
	 * passive diagnostic fallback also enables PROMISCOUS | CAPTURE_PHY_ERROR.
	 * WMI-TLV inverts WMI_SCAN_FILTER_PROBE_REQ (ath10k wmi-tlv.c:1652). */
	uint32_t ctrlFlags = kWcnWmiScanCtrlChanStat |
	    (passive ? (kWcnWmiScanCtrlPassive | kWcnWmiScanCtrlPromisc | kWcnWmiScanCtrlCapPhyErr)
	             : (kWcnWmiScanCtrlAddBcast | kWcnWmiScanCtrlAddCck | kWcnWmiScanCtrlAddOfdm));
	wcnPutLe32(c + 56u, ctrlFlags ^ kWcnWmiScanCtrlFilterProbe);
	wcnPutLe32(c + 60u, 0u);                                       /* burst_duration_ms */
	wcnPutLe32(c + 64u, count);                                    /* num_channels */
	wcnPutLe32(c + 68u, 1u);                                       /* num_bssids */
	wcnPutLe32(c + 72u, numSsids);                                 /* num_ssids */
	wcnPutLe32(c + 76u, 0u);                                       /* ie_len */
	wcnPutLe32(c + 80u, 3u);                                       /* num_probes */
	/* Leave mac_addr (c+84) & mac_mask (c+92) zeroed unless RANDOM_ADDR is set (matches ath10k). */
	pos += kCmdLen;

	/* TLV 2: channels (ARRAY_UINT32) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayU32, (uint16_t)chanLen);
	pos += 4u;
	for (uint32_t i = 0u; i < count; ++i) {
		wcnPutLe32(buf + pos, (uint32_t)freqsMhz[i]);
		pos += 4u;
	}

	/* TLV 3: ssids (ARRAY_FIXED_STRUCT, 1 wildcard empty SSID) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayFixedStruct, (uint16_t)ssidLen);
	pos += 4u + ssidLen;

	/* TLV 4: bssids (ARRAY_FIXED_STRUCT, 1 broadcast BSSID) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayFixedStruct, (uint16_t)bssidLen);
	pos += 4u;
	memset(buf + pos, 0xff, 6u);
	pos += bssidLen;

	/* TLV 5: ie (ARRAY_BYTE, len=0) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, 0u);
	pos += 4u;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiStopScan(uint32_t vdevId, uint32_t scanId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 20u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagStopScanCmd, 16u);
	wcnPutLe32(buf +  4u, 1u); /* WMI_SCAN_STOP_ONE */
	wcnPutLe32(buf +  8u, vdevId);
	wcnPutLe32(buf + 12u, kWcnWmiScanReqPrefix | (scanId & 0xfffu));
	wcnPutLe32(buf + 16u, kWcnWmiScanReqPrefix | 1u);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiRequestStats(uint32_t statsMask, uint32_t vdevId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 24u || statsMask == 0u) return false;
	memset(buf, 0, 24u);
	wcnPutTlvHdr(buf, kWcnWmiTagRequestStatsCmd, 20u); /* sizeof(struct wmi_request_stats_cmd) */
	wcnPutLe32(buf + 4u, statsMask);
	wcnPutLe32(buf + 8u, vdevId);
	*lenOut = 24u;
	return true;
}

bool
ioQcomWcnEncodeHttVerReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 4u) return false;
	memset(buf, 0, 4u);
	buf[0] = (uint8_t)kWcnHttMsgVerReq;
	*lenOut = 4u;
	return true;
}

bool
ioQcomWcnEncodeHttFragDescBankCfg64(uint64_t fragBaseIova, uint16_t maxTxIdx,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	/* Matches struct htt_cmd_hdr(1) + htt_frag_desc_bank_cfg64(63) = 64 B (ath10k/htt.h & fw-api). */
	if (!buf || !lenOut || cap < 64u || fragBaseIova == 0ULL) return false;
	memset(buf, 0, 64u);
	buf[0] = (uint8_t)kWcnHttMsgFragDescBankCfg;
	buf[1] = 0u; /* info: pdev_id=0, swap=0, q_state_valid=0 */
	buf[2] = 1u; /* num_banks = 1 */
	buf[3] = (uint8_t)kWcnHttFragDescSize64; /* sizeof(htt_msdu_ext_desc_64) = 72 */
	wcnPutLe64(buf +  4u, fragBaseIova);     /* bank_base_addrs[0] */
	wcnPutLe16(buf + 36u, 0u);               /* bank_id[0].bank_min_id */
	wcnPutLe16(buf + 38u, maxTxIdx);         /* bank_id[0].bank_max_id */
	*lenOut = 64u;
	return true;
}

bool
ioQcomWcnEncodeHttRxRingCfg64(uint64_t idxShadowIova, uint64_t ringBaseIova,
    uint16_t ringLen, uint16_t initFillIdx, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	/* Matches HTT_RX_RING_CFG_BYTES(1) = 4 + 44 = 48 B (ath10k/htt.h & fw-api/fw/htt.h). */
	if (!buf || !lenOut || cap < 48u || idxShadowIova == 0ULL || ringBaseIova == 0ULL || ringLen == 0u) {
		return false;
	}
	memset(buf, 0, 48u);
	buf[0] = (uint8_t)kWcnHttMsgRxRingCfg;
	buf[1] = 1u; /* num_rings = 1 */
	wcnPutLe64(buf +  4u, idxShadowIova);
	wcnPutLe64(buf + 12u, ringBaseIova);
	wcnPutLe16(buf + 20u, ringLen);
	wcnPutLe16(buf + 22u, (uint16_t)kWcnHttRxBufSize);
	wcnPutLe16(buf + 24u, (uint16_t)kWcnHttRxFlagsScan);
	wcnPutLe16(buf + 26u, initFillIdx);
	/* Exact 4-byte word offsets of struct htt_rx_desc (verified against LG SM8150 ath10k/rx_desc.h). */
	wcnPutLe16(buf + 28u, 74u); /* mac80211_hdr_offset (rx_hdr_status @ 296) */
	wcnPutLe16(buf + 30u, 90u); /* msdu_payload_offset (msdu_payload @ 360) */
	wcnPutLe16(buf + 32u, 27u); /* ppdu_start_offset   (ppdu_start @ 108) */
	wcnPutLe16(buf + 34u, 37u); /* ppdu_end_offset     (ppdu_end @ 148) */
	wcnPutLe16(buf + 36u,  4u); /* mpdu_start_offset   (mpdu_start @ 16) */
	wcnPutLe16(buf + 38u, 26u); /* mpdu_end_offset     (mpdu_end @ 104) */
	wcnPutLe16(buf + 40u,  7u); /* msdu_start_offset   (msdu_start @ 28) */
	wcnPutLe16(buf + 42u, 12u); /* msdu_end_offset     (msdu_end @ 48) */
	wcnPutLe16(buf + 44u,  1u); /* rx_attention_offset (attention @ 4) */
	wcnPutLe16(buf + 46u,  2u); /* frag_info_offset    (frag_info @ 8) */
	*lenOut = 48u;
	return true;
}

bool
ioQcomWcnEncodeHttAggrCfg(uint8_t maxAmpdu, uint8_t maxAmsdu,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 4u || maxAmpdu == 0u || maxAmpdu > 64u ||
	    maxAmsdu == 0u || maxAmsdu > 31u) {
		return false;
	}
	buf[0] = (uint8_t)kWcnHttMsgAggrCfg;
	buf[1] = maxAmpdu;
	buf[2] = maxAmsdu;
	buf[3] = 0u;
	*lenOut = 4u;
	return true;
}

/* ---- IOQcomWcn3990 Driver Implementation ---- */

IOQcomWcn3990::IOQcomWcn3990(void)
    : fIcnss(NULL),
      fLock(IOLockAlloc()),
      fWaitLock(IOSimpleLockAlloc()),
      fWaitEpoch(0u),
      fWaitChan(0u),
      fCeWorkCall(thread_call_allocate(&IOQcomWcn3990::ceWorkTrampoline, (thread_call_param_t)this)),
      fCePendingMask(0u),
      fStopping(false),
      fHostChunkCount(0u),
      fCeReady(false),
      fHtcReady(false),
      fHtcCredits(0u),
      fHtcCreditSize(0u),
      fConnRespValid(false),
      fConnRespSvc(0u),
      fConnRespStatus(0u),
      fConnRespEid(0u),
      fWmiEid(0u),
      fHttEid(0u),
      fHttVerReady(false),
      fHttVerMajor(0u),
      fHttVerMinor(0u),
      fHttRxCfgSent(false),
      fHttT2hCount(0u),
      fHttLastT2hType(0u),
      fWmiCredits(0u),
      fWmiHasCredits(false),
      fWmiSvcReady(false),
      fWmiReady(false),
      fVdevCreated(false),
      fScanStarted(false),
      fScanCompleted(false),
      fScanReason(0u),
      fW3bReady(false),
      fCeIrqs(0u),
      fCeRxFrames(0u),
      fCeTxFrames(0u),
      fMgmtRxCount(0u),
      fWmiEvMgmtRaw(0u),
      fMgmtDecodeFail(0u),
      fMgmtParseFail(0u),
      fWmiEvScanCnt(0u),
      fWmiEvChanInfoCnt(0u),
      fChanInfoErr(0u),
      fChanInfoLastNf(0),
      fChanInfoMaxCyc(0u),
      fChanInfoMaxClr(0u),
      fChanInfoSumRxFrm(0u),
      fChanInfoSumTxFrm(0u),
      fChan2gNf(0),
      fChan2gMaxClr(0u),
      fChan2gSumRxFrm(0u),
      fChan2gSumTxFrm(0u),
      fChan5gNf(0),
      fChan5gMaxClr(0u),
      fChan5gSumRxFrm(0u),
      fChan5gSumTxFrm(0u),
      fChanMacClkMhz(0u),
      fWmiEvOtherCnt(0u),
      fWmiLastOtherEvId(0u),
      fWmiOtherEvUnique(0u),
      fPostScanWrapIs(0u),
      fPostScanRawIsMask(0u),
      fCe4PostSrri(0u),
      fCe4PostWrIdx(0u),
      fHttPostIdx(0u),
      fHttPostNonZero(0u),
      fWmiEvPhyErrCnt(0u),
      fSvcExtSeen(false),
      fSvcExtConcCfg(0u),
      fSvcExtFwCfg(0u),
      fSvcExtVerExt(0u),
      fRegCcStatus(0u),
      fRegCcAlpha2(0u),
      fRegCcN2g(0u),
      fRegCcN5g(0u),
      fRegCcSeen(false),
      fPassiveScanTried(false),
      fPdevStatsReady(false),
      fBssCount(0u)
{
	memset(&fRriDma, 0, sizeof(fRriDma));
	memset(fPipes, 0, sizeof(fPipes));
	memset(fCeRxByPipe, 0, sizeof(fCeRxByPipe));
	memset(&fHttRxRingDma, 0, sizeof(fHttRxRingDma));
	memset(&fHttRxIdxDma, 0, sizeof(fHttRxIdxDma));
	memset(fHttRxBufChunks, 0, sizeof(fHttRxBufChunks));
	memset(&fHttFragDescDma, 0, sizeof(fHttFragDescDma));
	memset(fHostChunksDma, 0, sizeof(fHostChunksDma));
	memset(fHostChunks, 0, sizeof(fHostChunks));
	memset(fHtcSeq, 0, sizeof(fHtcSeq));
	memset(&fSvcInfo, 0, sizeof(fSvcInfo));
	memset(&fReadyInfo, 0, sizeof(fReadyInfo));
	memset(fChanChainNf, 0, sizeof(fChanChainNf));
	memset(fWmiOtherEvIds, 0, sizeof(fWmiOtherEvIds));
	memset(&fPdevStats, 0, sizeof(fPdevStats));
	memset(fBssList, 0, sizeof(fBssList));
}

IOQcomWcn3990::~IOQcomWcn3990(void)
{
	stop();
	if (fCeWorkCall) { thread_call_free(fCeWorkCall); fCeWorkCall = NULL; }
	if (fWaitLock)   { IOSimpleLockFree(fWaitLock);   fWaitLock   = NULL; }
	if (fLock)       { IOLockFree(fLock);             fLock       = NULL; }
}

void
IOQcomWcn3990::wakeWaiters(void)
{
	if (!fWaitLock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
	fWaitEpoch++;
	IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	thread_wakeup((event_t)&fWaitChan);
}

bool
IOQcomWcn3990::waitFlag(const bool *flag, uint32_t timeoutMs)
{
	if (!flag || !fLock || !fWaitLock) return false;
	uint64_t deadline = 0ULL, stepAbs = 0ULL;
	clock_interval_to_deadline(timeoutMs, NSEC_PER_MSEC, &deadline);
	clock_interval_to_deadline(100u, NSEC_PER_MSEC, &stepAbs);
	uint64_t now0 = mach_absolute_time();
	stepAbs = (stepAbs > now0) ? (stepAbs - now0) : 1ULL;

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		uint32_t seen = fWaitEpoch;
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);

		IOLockLock(fLock);
		bool hit = *flag;
		bool stopping = fStopping;
		IOLockUnlock(fLock);
		if (hit) return true;
		if (stopping) return false;

		uint64_t now = mach_absolute_time();
		if (now >= deadline) return false;

		saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		if (fWaitEpoch == seen) {
			uint64_t rem  = deadline - now;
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

void
IOQcomWcn3990::onAfterRxPosted(void)
{
}

void
IOQcomWcn3990::onAfterSendCe(uint32_t ceIdx, const uint8_t *pkt, uint32_t len, uint8_t transferId)
{
	(void)ceIdx; (void)pkt; (void)len; (void)transferId;
}

bool
IOQcomWcn3990::getPipeDmaInfo(uint32_t ceId, IOQcomIcnssDmaBuf *ringOut, IOQcomIcnssDmaBuf *bufOut,
    uint32_t *nentriesOut, uint32_t *swIdxOut, uint32_t *wrIdxOut)
{
	if (ceId >= kWcnCePipeMax || !fPipes[ceId].initialized) return false;
	if (ringOut)     *ringOut     = fPipes[ceId].ringDma;
	if (bufOut)      *bufOut      = fPipes[ceId].bufDma;
	if (nentriesOut) *nentriesOut = fPipes[ceId].nentries;
	if (swIdxOut)    *swIdxOut    = fPipes[ceId].swIdx;
	if (wrIdxOut)    *wrIdxOut    = fPipes[ceId].wrIdx;
	return true;
}

void
IOQcomWcn3990::ceIrqTrampoline(void *ctx, uint32_t ceIdx)
{
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)ctx;
	if (self) self->onCeIrqIsr(ceIdx);
}

void
IOQcomWcn3990::ceWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)p0;
	if (self) self->drainCePipes();
}

void
IOQcomWcn3990::onCeIrqIsr(uint32_t ceIdx)
{
	if (ceIdx >= kWcnCePipeMax || !fPipes[ceIdx].initialized || !fIcnss) return;
	/* Level-high GICv3 CE IRQ: mask immediately in ISR, drain & unmask on thread_call! */
	(void)fIcnss->disableCeIrq(ceIdx);
	__atomic_fetch_add(&fCeIrqs, 1u, __ATOMIC_RELAXED);
	__atomic_fetch_or(&fCePendingMask, (1u << ceIdx), __ATOMIC_ACQ_REL);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fCeWorkCall) {
		thread_call_enter(fCeWorkCall);
	}
}

void
IOQcomWcn3990::drainCePipes(void)
{
	for (;;) {
		uint32_t mask = __atomic_exchange_n(&fCePendingMask, 0u, __ATOMIC_ACQ_REL);
		if (mask == 0u) break;
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if ((mask & (1u << i)) == 0u) continue;
			if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
				serviceCePipe(i);
			}
		}
	}
}

IOReturn
IOQcomWcn3990::initTxPipe(uint32_t ceId, uint32_t nentries, uint32_t bufSize)
{
	CePipe &p = fPipes[ceId];
	p.ceId     = ceId;
	p.nentries = nentries;
	p.mask     = nentries - 1u;
	p.bufSize  = bufSize;
	p.isRx     = false;

	IOReturn rc = fIcnss->allocDma(4096u, &p.ringDma);
	if (rc != kIOReturnSuccess) return rc;
	rc = fIcnss->allocDma((size_t)nentries * bufSize, &p.bufDma);
	if (rc != kIOReturnSuccess) {
		fIcnss->freeDma(&p.ringDma);
		return rc;
	}
	memset(p.ringDma.va, 0, p.ringDma.size);
	memset(p.bufDma.va, 0, p.bufDma.size);
	wcnDmaWriteBarrier();

	uint32_t base = wcnCeBase(ceId);
	uint32_t curSrri = 0u, curWr = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCurSrri, &curSrri);
	(void)fIcnss->readMmio32(base + kWcnCeRegSrWrIdx, &curWr);
	p.swIdx = curSrri & p.mask;
	p.wrIdx = curWr & p.mask;

	(void)fIcnss->writeMmio32(base + kWcnCeRegSrBaseLo, (uint32_t)(p.ringDma.iova & 0xffffffffULL));
	(void)fIcnss->writeMmio32(base + kWcnCeRegSrBaseHi, (uint32_t)((p.ringDma.iova >> 32) & 0x1fu));
	(void)fIcnss->writeMmio32(base + kWcnCeRegSrSize, nentries);

	uint32_t ctrl1 = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCtrl1, &ctrl1);
	ctrl1 = (ctrl1 & ~0x0000ffffu) | (bufSize & 0xffffu);
	ctrl1 &= ~kWcnCeCtrl1SrcSwapBit;
	ctrl1 |= kWcnCeCtrl1UpdBit;
	(void)fIcnss->writeMmio32(base + kWcnCeRegCtrl1, ctrl1);

	(void)fIcnss->writeMmio32(base + kWcnCeRegWmSrcr, nentries & 0xffffu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, kWcnCeHostIsCcMask);

	p.initialized = true;
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::initRxPipe(uint32_t ceId, uint32_t nentries)
{
	CePipe &p = fPipes[ceId];
	p.ceId     = ceId;
	p.nentries = nentries;
	p.mask     = nentries - 1u;
	p.bufSize  = kWcnCeBufSize;
	p.isRx     = true;

	IOReturn rc = fIcnss->allocDma(4096u, &p.ringDma);
	if (rc != kIOReturnSuccess) return rc;
	rc = fIcnss->allocDma((size_t)nentries * kWcnCeBufSize, &p.bufDma);
	if (rc != kIOReturnSuccess) {
		fIcnss->freeDma(&p.ringDma);
		return rc;
	}
	memset(p.ringDma.va, 0, p.ringDma.size);
	memset(p.bufDma.va, 0, p.bufDma.size);

	uint32_t base = wcnCeBase(ceId);
	uint32_t curDrri = 0u, curWr = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCurDrri, &curDrri);
	(void)fIcnss->readMmio32(base + kWcnCeRegDstWrIdx, &curWr);
	p.swIdx = curDrri & p.mask;
	p.wrIdx = curWr & p.mask;

	(void)fIcnss->writeMmio32(base + kWcnCeRegDrBaseLo, (uint32_t)(p.ringDma.iova & 0xffffffffULL));
	uint32_t hiReg = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegDrBaseHi, &hiReg);
	hiReg = (hiReg & ~0x1fu) | (uint32_t)((p.ringDma.iova >> 32) & 0x1fu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegDrBaseHi, hiReg);
	(void)fIcnss->writeMmio32(base + kWcnCeRegDrSize, nentries);

	uint32_t ctrl1 = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCtrl1, &ctrl1);
	ctrl1 &= ~kWcnCeCtrl1DstSwapBit;
	ctrl1 |= kWcnCeCtrl1UpdBit;
	(void)fIcnss->writeMmio32(base + kWcnCeRegCtrl1, ctrl1);

	(void)fIcnss->writeMmio32(base + kWcnCeRegWmDstr, nentries & 0xffffu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, kWcnCeHostIsCcMask);

	p.initialized = true;
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::postInitialRxBuffers(uint32_t ceId)
{
	if (!fIcnss || ceId >= kWcnCePipeMax) return;
	CePipe &p = fPipes[ceId];
	if (!p.initialized || !p.isRx) return;
	uint32_t base = wcnCeBase(ceId);

	/* Post (nentries - 1) RX buffers so write_index stays strictly 1 behind sw_index. */
	Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
	for (uint32_t k = 0u; k < p.nentries - 1u; ++k) {
		uint32_t idx = p.wrIdx;
		uint64_t bufIova = p.bufDma.iova + (uint64_t)idx * kWcnCeBufSize;
		ring[idx].addr         = bufIova & 0x00000007ffffffffULL;
		ring[idx].nbytes       = 0u;
		ring[idx].flags        = 0u;
		ring[idx].toeplitzHash = 0u;
		p.wrIdx = (p.wrIdx + 1u) & p.mask;
	}
	wcnDmaWriteBarrier();
	(void)fIcnss->writeMmio32(base + kWcnCeRegDstWrIdx, p.wrIdx);
}

IOReturn
IOQcomWcn3990::initCopyEngines(void)
{
	/* Allocate DDR RRI page (4 KiB) & program CE_RRI_LOW/HIGH + CTRL1 UPD bit across all 12 CEs. */
	IOReturn rc = fIcnss->allocDma(4096u, &fRriDma);
	if (rc != kIOReturnSuccess) return rc;
	memset(fRriDma.va, 0, fRriDma.size);
	wcnDmaWriteBarrier();

	(void)fIcnss->writeMmio32(kIOQcomWcn3990CeRriLowOff, (uint32_t)(fRriDma.iova & 0xffffffffULL));
	(void)fIcnss->writeMmio32(kIOQcomWcn3990CeRriHighOff, (uint32_t)((fRriDma.iova >> 32) & 0x1fu));
	for (uint32_t i = 0u; i < kIOQcomIcnssCeIrqCount; ++i) {
		uint32_t c1 = 0u;
		(void)fIcnss->readMmio32(wcnCeBase(i) + kWcnCeRegCtrl1, &c1);
		(void)fIcnss->writeMmio32(wcnCeBase(i) + kWcnCeRegCtrl1, c1 | kWcnCeCtrl1UpdBit);
	}

	if ((rc = initTxPipe(0u, kWcnCe0Entries, kWcnCeBufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(1u, kWcnCe1Entries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(2u, kWcnCe2Entries)) != kIOReturnSuccess) goto fail;
	if ((rc = initTxPipe(3u, kWcnCe3Entries, kWcnCeBufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initTxPipe(4u, kWcnCe4Entries, kWcnCe4BufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(8u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(9u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(10u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(11u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;

	/* Attach & enable GICv3 level-high IRQs for all initialized CEs BEFORE posting RX buffers (matches ath10k_snoc_hif_start). */
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (!fPipes[i].initialized) continue;
		rc = fIcnss->attachCeIrq(i, &IOQcomWcn3990::ceIrqTrampoline, this);
		if (rc != kIOReturnSuccess) goto fail;
		rc = fIcnss->enableCeIrq(i);
		if (rc != kIOReturnSuccess) goto fail;
	}

	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (fPipes[i].initialized && fPipes[i].isRx) {
			postInitialRxBuffers(i);
		}
	}
	fCeReady = true;
	onAfterRxPosted();
	return kIOReturnSuccess;

fail:
	teardownCopyEngines(true);
	return rc;
}

void
IOQcomWcn3990::teardownCopyEngines(bool hwAlive)
{
	if (!fIcnss) return;
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (!fPipes[i].initialized) continue;
		(void)fIcnss->disableCeIrq(i);
		(void)fIcnss->detachCeIrq(i);
		if (hwAlive) {
			uint32_t base = wcnCeBase(i);
			(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, 0u);
			(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs,
			    kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
		}
		fIcnss->freeDma(&fPipes[i].bufDma);
		fIcnss->freeDma(&fPipes[i].ringDma);
		fPipes[i].initialized = false;
	}
	if (fRriDma.size != 0u) {
		fIcnss->freeDma(&fRriDma);
	}
	fCeReady = false;
}

IOReturn
IOQcomWcn3990::ceSendPacket(uint32_t ceId, uint8_t transferId, const void *data, uint32_t len)
{
	if (!fIcnss || ceId >= kWcnCePipeMax || !data || len == 0u) {
		return kIOReturnBadArgument;
	}
	CePipe &p = fPipes[ceId];
	if (!p.initialized || p.isRx) return kIOReturnNotReady;
	if (len > p.bufSize) return kIOReturnBadArgument;

	IOLockLock(fLock);
	uint32_t curSrri = 0u;
	(void)fIcnss->readMmio32(wcnCeBase(ceId) + kWcnCeRegCurSrri, &curSrri);
	p.swIdx = curSrri & p.mask;
	uint32_t nextWr = (p.wrIdx + 1u) & p.mask;
	if (nextWr == p.swIdx) {
		IOLockUnlock(fLock);
		return kIOReturnNoResources;
	}

	uint32_t slot = p.wrIdx;
	uint8_t *dstBuf = (uint8_t *)p.bufDma.va + (size_t)slot * p.bufSize;
	memcpy(dstBuf, data, len);

	Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
	uint64_t bufIova = p.bufDma.iova + (uint64_t)slot * p.bufSize;
	ring[slot].addr         = bufIova & 0x00000007ffffffffULL;
	ring[slot].nbytes       = (uint16_t)len;
	ring[slot].flags        = (uint16_t)(((uint32_t)transferId << kWcnCeDescMetaShift) & kWcnCeDescMetaMask);
	ring[slot].toeplitzHash = 0u;

	wcnDmaWriteBarrier();
	p.wrIdx = nextWr;
	(void)fIcnss->writeMmio32(wcnCeBase(ceId) + kWcnCeRegSrWrIdx, p.wrIdx);
	fCeTxFrames++;
	IOLockUnlock(fLock);

	onAfterSendCe(ceId, (const uint8_t *)data, len, transferId);
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::serviceCePipe(uint32_t ceId)
{
	if (!fIcnss || ceId >= kWcnCePipeMax || !fPipes[ceId].initialized) return;
	uint32_t base = wcnCeBase(ceId);

	/* 1. Clear copy-complete status before draining. */
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask);

	CePipe &p = fPipes[ceId];
	if (p.isRx) {
		uint8_t pktCopy[kWcnCeBufSize];
		for (uint32_t budget = 0u; budget < p.nentries; ++budget) {
			Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
			wcnDmaReadBarrier();
			uint32_t idx = p.swIdx;
			uint16_t nbytes = ring[idx].nbytes;
			if (nbytes == 0u) break;
			if (nbytes > kWcnCeBufSize) nbytes = kWcnCeBufSize;

			const uint8_t *src = (const uint8_t *)p.bufDma.va + (size_t)idx * kWcnCeBufSize;
			memcpy(pktCopy, src, nbytes);
			ring[idx].nbytes = 0u;
			p.swIdx = (p.swIdx + 1u) & p.mask;
			fCeRxFrames++;
			fCeRxByPipe[ceId]++;

			/* Repost freed slot immediately at write_index. */
			uint32_t widx = p.wrIdx;
			uint64_t bufIova = p.bufDma.iova + (uint64_t)widx * kWcnCeBufSize;
			ring[widx].addr         = bufIova & 0x00000007ffffffffULL;
			ring[widx].nbytes       = 0u;
			ring[widx].flags        = 0u;
			ring[widx].toeplitzHash = 0u;
			wcnDmaWriteBarrier();
			p.wrIdx = (p.wrIdx + 1u) & p.mask;
			(void)fIcnss->writeMmio32(base + kWcnCeRegDstWrIdx, p.wrIdx);

			handleRxPacket(ceId, pktCopy, (uint32_t)nbytes);
		}
	} else {
		uint32_t srri = 0u;
		(void)fIcnss->readMmio32(base + kWcnCeRegCurSrri, &srri);
		IOLockLock(fLock);
		p.swIdx = srri & p.mask;
		IOLockUnlock(fLock);
	}

	/* 2. Clear watermark interrupts and re-enable GICv3 level-high line. */
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsWmMask);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		(void)fIcnss->enableCeIrq(ceId);
	}
}

void
IOQcomWcn3990::processHtcTrailer(const uint8_t *trailer, uint32_t len)
{
	if (!trailer || len < 4u) return;
	uint32_t off = 0u;
	bool woke = false;
	while (off + 4u <= len) {
		uint8_t recId  = trailer[off + 0u];
		uint8_t recLen = trailer[off + 1u];
		off += 4u;
		if ((uint32_t)recLen > (len - off)) break;
		if (recId == 1u && recLen >= 4u) { /* ATH10K_HTC_RECORD_CREDITS */
			uint32_t n = (uint32_t)recLen / 4u;
			IOLockLock(fLock);
			for (uint32_t i = 0u; i < n; ++i) {
				uint8_t repEid  = trailer[off + i * 4u + 0u];
				uint8_t repCred = trailer[off + i * 4u + 1u];
				if (fWmiEid != 0u && repEid == fWmiEid && repCred > 0u) {
					fWmiCredits += (uint32_t)repCred;
					fWmiHasCredits = (fWmiCredits > 0u);
					woke = true;
				}
			}
			IOLockUnlock(fLock);
		}
		off += (uint32_t)recLen;
	}
	if (woke) wakeWaiters();
}

void
IOQcomWcn3990::handleRxPacket(uint32_t ceId, const uint8_t *data, uint32_t len)
{
	(void)ceId;
	if (!data || len < kWcnHtcHdrSize) return;
	uint8_t  eid        = data[0];
	uint8_t  flags      = data[1];
	uint16_t payLen     = wcnLe16(data + 2u);
	uint8_t  trailerLen = data[4];

	if ((uint32_t)payLen > (len - kWcnHtcHdrSize)) return;
	const uint8_t *payload = data + kWcnHtcHdrSize;
	uint32_t bodyLen = (uint32_t)payLen;
	if ((flags & kWcnHtcFlagTrailerPresent) != 0u) {
		if ((uint32_t)trailerLen > bodyLen) return;
		bodyLen -= (uint32_t)trailerLen;
		if (trailerLen > 0u) {
			processHtcTrailer(payload + bodyLen, (uint32_t)trailerLen);
		}
	}
	if (bodyLen == 0u) return;

	if (eid == 0u) {
		handleHtcControlRx(payload, bodyLen);
	} else if (fWmiEid != 0u && eid == fWmiEid) {
		handleWmiEventRx(payload, bodyLen);
	} else if (fHttEid != 0u && eid == fHttEid) {
		handleHttRx(payload, bodyLen);
	}
}

void
IOQcomWcn3990::handleHttRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 1u) return;
	uint8_t msgType = payload[0];
	__atomic_fetch_add(&fHttT2hCount, 1u, __ATOMIC_RELAXED);
	__atomic_store_n(&fHttLastT2hType, msgType, __ATOMIC_RELAXED);
	if (msgType == kWcnHttT2hVerConf && len >= 3u) {
		IOLockLock(fLock);
		fHttVerMinor = payload[1];
		fHttVerMajor = payload[2];
		fHttVerReady = true;
		IOLockUnlock(fLock);
		wakeWaiters();
	}
}

void
IOQcomWcn3990::handleHtcControlRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 2u) return;
	uint16_t msgId = wcnLe16(payload);
	if (msgId == kWcnHtcMsgReady && len >= 8u) {
		uint16_t credits   = wcnLe16(payload + 2u);
		uint16_t creditSz  = wcnLe16(payload + 4u);
		IOLockLock(fLock);
		fHtcCredits    = credits;
		fHtcCreditSize = creditSz;
		fHtcReady      = true;
		IOLockUnlock(fLock);
		wakeWaiters();
	} else if (msgId == kWcnHtcMsgConnectSvcResp && len >= 8u) {
		uint16_t svcId  = wcnLe16(payload + 2u);
		uint8_t  status = payload[4];
		uint8_t  eid    = payload[5];
		IOLockLock(fLock);
		fConnRespSvc    = svcId;
		fConnRespStatus = status;
		fConnRespEid    = eid;
		fConnRespValid  = true;
		IOLockUnlock(fLock);
		wakeWaiters();
	}
}

void
IOQcomWcn3990::recordScanBss(const WcnScanBss &bss)
{
	IOLockLock(fLock);
	for (uint32_t i = 0u; i < fBssCount; ++i) {
		if (memcmp(fBssList[i].bssid, bss.bssid, 6u) == 0) {
			fBssList[i].seenCount++;
			if (bss.rssiDbm > fBssList[i].rssiDbm) fBssList[i].rssiDbm = bss.rssiDbm;
			if (fBssList[i].ssidLen == 0u && bss.ssidLen > 0u) {
				fBssList[i].ssidLen = bss.ssidLen;
				memcpy(fBssList[i].ssid, bss.ssid, sizeof(fBssList[i].ssid));
			}
			IOLockUnlock(fLock);
			return;
		}
	}
	if (fBssCount < kWcnMaxScanBss) {
		fBssList[fBssCount] = bss;
		fBssList[fBssCount].seenCount = 1u;
		uint32_t idx = fBssCount++;
		IOLockUnlock(fLock);
		if (idx < 24u) {
			SWEET_LOG_INFO(
			    "SWEET WIFI: planID=W3b phase=scan-bss idx=%u ch=%u(%uMHz) rssi=%ddBm sec=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=\"%s\"\n",
			    idx, (unsigned)bss.channel, (unsigned)bss.freqMhz, (int)bss.rssiDbm,
			    ioQcomWcnSecurityName(bss.security),
			    bss.bssid[0], bss.bssid[1], bss.bssid[2],
			    bss.bssid[3], bss.bssid[4], bss.bssid[5],
			    bss.ssidLen ? bss.ssid : "<hidden>");
		}
		return;
	}
	IOLockUnlock(fLock);
}

void
IOQcomWcn3990::handleWmiEventRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 4u) return;
	uint32_t evId = wcnLe32(payload) & 0x00ffffffu;
	const uint8_t *tlv = payload + 4u;
	uint32_t tlvLen = len - 4u;

	if (evId == kWcnWmiEvServiceReady) {
		WcnWmiSvcReadyInfo info;
		if (ioQcomWcnDecodeWmiSvcReady(tlv, tlvLen, &info)) {
			IOLockLock(fLock);
			fSvcInfo     = info;
			fWmiSvcReady = true;
			IOLockUnlock(fLock);
			wakeWaiters();
		}
	} else if (evId == kWcnWmiEvReady) {
		WcnWmiReadyInfo info;
		if (ioQcomWcnDecodeWmiReady(tlv, tlvLen, &info)) {
			IOLockLock(fLock);
			fReadyInfo = info;
			fWmiReady  = true;
			IOLockUnlock(fLock);
			wakeWaiters();
		}
	} else if (evId == kWcnWmiEvMgmtRx) {
		__atomic_fetch_add(&fWmiEvMgmtRaw, 1u, __ATOMIC_RELAXED);
		WcnWmiMgmtRxMeta meta;
		if (ioQcomWcnDecodeWmiMgmtRx(tlv, tlvLen, &meta)) {
			__atomic_fetch_add(&fMgmtRxCount, 1u, __ATOMIC_RELAXED);
			int16_t rssiDbm = (int16_t)((int32_t)meta.snr - 95);
			uint16_t freqMhz = ioQcomWcnChannelToFreq(meta.channelMhz);
			WcnScanBss bss;
			if (ioQcomWcnParseBeaconOrProbe(meta.frame, meta.bufLen,
			    freqMhz, rssiDbm, &bss)) {
				recordScanBss(bss);
			} else {
				__atomic_fetch_add(&fMgmtParseFail, 1u, __ATOMIC_RELAXED);
			}
		} else {
			__atomic_fetch_add(&fMgmtDecodeFail, 1u, __ATOMIC_RELAXED);
		}
	} else if (evId == kWcnWmiEvScan) {
		__atomic_fetch_add(&fWmiEvScanCnt, 1u, __ATOMIC_RELAXED);
		uint32_t evType = 0u, reason = 0u, freq = 0u;
		if (ioQcomWcnDecodeWmiScanEvent(tlv, tlvLen, &evType, &reason, &freq)) {
			bool wake = false;
			IOLockLock(fLock);
			if ((evType & kWcnWmiScanEvStarted) != 0u) {
				fScanStarted = true;
			}
			if ((evType & (kWcnWmiScanEvCompleted | kWcnWmiScanEvStartFailed)) != 0u) {
				fScanReason    = reason;
				fScanCompleted = true;
				wake = true;
			}
			IOLockUnlock(fLock);
			if (wake) wakeWaiters();
		}
	} else if (evId == kWcnWmiEvChanInfo) {
		__atomic_fetch_add(&fWmiEvChanInfoCnt, 1u, __ATOMIC_RELAXED);
		uint32_t pos = 0u;
		while (pos + 4u <= tlvLen) {
			uint16_t clen = wcnLe16(tlv + pos + 0u);
			uint16_t ctag = wcnLe16(tlv + pos + 2u);
			pos += 4u;
			if (pos + (uint32_t)clen > tlvLen) break;
			if (ctag == kWcnWmiTagChanInfoEv && clen >= 24u) {
				const uint8_t *cv = tlv + pos;
				uint32_t cerr  = wcnLe32(cv +  0u);
				uint32_t cfreq = wcnLe32(cv +  4u);
				int32_t  cnf   = (int32_t)wcnLe32(cv + 12u);
				uint32_t cclr  = wcnLe32(cv + 16u);
				uint32_t ccyc  = wcnLe32(cv + 20u);
				uint32_t crxf  = (clen >= 36u) ? wcnLe32(cv + 32u) : 0u;
				uint32_t ctxf  = (clen >= 48u) ? wcnLe32(cv + 44u) : 0u;
				uint32_t cclk  = (clen >= 52u) ? wcnLe32(cv + 48u) : 0u;
				int32_t  cnf0  = (clen >= 60u) ? (int32_t)wcnLe32(cv + 56u) : 0;
				int32_t  cnf1  = (clen >= 64u) ? (int32_t)wcnLe32(cv + 60u) : 0;
				IOLockLock(fLock);
				if (cerr != 0u) fChanInfoErr = cerr;
				if (cnf != 0) fChanInfoLastNf = cnf;
				if (cnf0 != 0) fChanChainNf[0] = cnf0;
				if (cnf1 != 0) fChanChainNf[1] = cnf1;
				if (ccyc > fChanInfoMaxCyc) fChanInfoMaxCyc = ccyc;
				if (cclr > fChanInfoMaxClr) fChanInfoMaxClr = cclr;
				if (cclk != 0u) fChanMacClkMhz = cclk;
				/* rx_frame_count is cumulative in wmi_chan_info_event_fixed_param (wmi_unified.h:21636). */
				if (crxf > fChanInfoSumRxFrm) fChanInfoSumRxFrm = crxf;
				fChanInfoSumTxFrm += ctxf;
				if (cfreq >= 2400u && cfreq < 5000u) {
					if (cnf != 0) fChan2gNf = cnf;
					if (cclr > fChan2gMaxClr) fChan2gMaxClr = cclr;
					if (crxf > fChan2gSumRxFrm) fChan2gSumRxFrm = crxf;
					fChan2gSumTxFrm += ctxf;
				} else if (cfreq >= 5000u) {
					if (cnf != 0) fChan5gNf = cnf;
					if (cclr > fChan5gMaxClr) fChan5gMaxClr = cclr;
					if (crxf > fChan5gSumRxFrm) fChan5gSumRxFrm = crxf;
					fChan5gSumTxFrm += ctxf;
				}
				IOLockUnlock(fLock);
				break;
			}
			pos += (uint32_t)clen;
		}
	} else if (evId == kWcnWmiEvUpdateStats) {
		WcnWmiPdevStats ps;
		if (ioQcomWcnDecodeWmiPdevStats(tlv, tlvLen, &ps)) {
			IOLockLock(fLock);
			fPdevStats      = ps;
			fPdevStatsReady = true;
			IOLockUnlock(fLock);
			wakeWaiters();
		}
	} else if (evId == kWcnWmiEvRegChanListCc) {
		if (tlvLen >= 60u) {
			uint16_t rlen = wcnLe16(tlv + 0u);
			if ((uint32_t)rlen >= 56u && 4u + (uint32_t)rlen <= tlvLen) {
				const uint8_t *rv = tlv + 4u;
				IOLockLock(fLock);
				fRegCcStatus = wcnLe32(rv +  0u);
				fRegCcAlpha2 = wcnLe32(rv +  8u);
				fRegCcN2g    = wcnLe32(rv + 48u);
				fRegCcN5g    = wcnLe32(rv + 52u);
				fRegCcSeen   = true;
				IOLockUnlock(fLock);
			}
		}
	} else if (evId == kWcnWmiEvPhyErr) {
		__atomic_fetch_add(&fWmiEvPhyErrCnt, 1u, __ATOMIC_RELAXED);
	} else if (evId == kWcnWmiEvSvcReadyExt) {
		if (tlvLen >= 12u) {
			uint16_t elen = wcnLe16(tlv + 0u);
			if ((uint32_t)elen >= 8u && 4u + (uint32_t)elen <= tlvLen) {
				const uint8_t *ev = tlv + 4u;
				IOLockLock(fLock);
				fSvcExtConcCfg = wcnLe32(ev + 0u);
				fSvcExtFwCfg   = wcnLe32(ev + 4u);
				/* wmi_ppe_threshold is 36 B at +8 -> mpdu_density @ +48, max_bssid @ +52, fw_build_vers_ext @ +56. */
				fSvcExtVerExt  = (elen >= 60u) ? wcnLe32(ev + 56u) : 0u;
				fSvcExtSeen    = true;
				IOLockUnlock(fLock);
			}
		}
	} else {
		__atomic_fetch_add(&fWmiEvOtherCnt, 1u, __ATOMIC_RELAXED);
		__atomic_store_n(&fWmiLastOtherEvId, evId, __ATOMIC_RELAXED);
		IOLockLock(fLock);
		bool seen = false;
		for (uint32_t i = 0u; i < fWmiOtherEvUnique; ++i) {
			if (fWmiOtherEvIds[i] == evId) { seen = true; break; }
		}
		if (!seen && fWmiOtherEvUnique < 4u) {
			fWmiOtherEvIds[fWmiOtherEvUnique++] = evId;
		}
		IOLockUnlock(fLock);
	}
}

IOReturn
IOQcomWcn3990::htcSend(uint8_t eid, uint32_t ceId, const void *payload, uint32_t len)
{
	if (!payload || len == 0u || kWcnHtcHdrSize + len > kWcnCeBufSize) {
		return kIOReturnBadArgument;
	}
	uint8_t pkt[kWcnCeBufSize];
	memset(pkt, 0, kWcnHtcHdrSize);
	pkt[0] = eid;
	/* Match ath10k_htc_prepare_tx_skb: credit-flow-controlled WMI endpoint MUST set
	 * ATH10K_HTC_FLAG_NEED_CREDIT_UPDATE (0x01) so FW returns credits for commands
	 * that do not emit a WMI event (e.g. WMI_PDEV_SET_PARAM). */
	pkt[1] = (eid == fWmiEid && fHtcCredits > 0u) ? kWcnHtcFlagNeedCreditUpdate : 0u;
	wcnPutLe16(pkt + 2u, (uint16_t)len);
	pkt[4] = 0u;
	pkt[5] = fHtcSeq[eid & 7u]++;
	memcpy(pkt + kWcnHtcHdrSize, payload, len);
	return ceSendPacket(ceId, eid, pkt, kWcnHtcHdrSize + len);
}

IOReturn
IOQcomWcn3990::wmiSendCmd(uint32_t cmdId, const void *tlv, uint32_t tlvLen)
{
	if (fWmiEid == 0u || !tlv || tlvLen == 0u || 4u + tlvLen + kWcnHtcHdrSize > kWcnCeBufSize) {
		return kIOReturnBadArgument;
	}
	if (fHtcCredits > 0u) {
		for (;;) {
			IOLockLock(fLock);
			if (fWmiCredits > 0u) {
				fWmiCredits--;
				fWmiHasCredits = (fWmiCredits > 0u);
				IOLockUnlock(fLock);
				break;
			}
			fWmiHasCredits = false;
			IOLockUnlock(fLock);
			if (!waitFlag(&fWmiHasCredits, 3000u)) {
				return kIOReturnTimeout;
			}
		}
	}
	uint8_t wmiBuf[kWcnCeBufSize - kWcnHtcHdrSize];
	wcnPutLe32(wmiBuf, cmdId & 0x00ffffffu);
	memcpy(wmiBuf + 4u, tlv, tlvLen);
	/* WMI_CONTROL UL maps to CE3 (target_service_to_ce_map_wlan). */
	return htcSend(fWmiEid, 3u, wmiBuf, 4u + tlvLen);
}

void
IOQcomWcn3990::freeHttResources(void)
{
	if (!fIcnss) return;
	if (fHttFragDescDma.size != 0u) fIcnss->freeDma(&fHttFragDescDma);
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		if (fHttRxBufChunks[c].size != 0u) fIcnss->freeDma(&fHttRxBufChunks[c]);
	}
	if (fHttRxIdxDma.size    != 0u) fIcnss->freeDma(&fHttRxIdxDma);
	if (fHttRxRingDma.size   != 0u) fIcnss->freeDma(&fHttRxRingDma);
}

IOReturn
IOQcomWcn3990::setupHtt(void)
{
	if (!fIcnss || fHttEid == 0u) return kIOReturnNotReady;

	/* 1. Allocate 64-bit HTT RX ring (2048 entries = 16 KiB, matching ath10k WCN3990
	 *    HTT_RX_RING_SIZE_MAX / HTT_RX_RING_FILL_LEVEL_DUAL_MAC = 2047), shadow alloc_idx,
	 *    16 x 256 KiB RX buffer chunks (4 MiB total, <=256 KiB contiguous each), and
	 *    20 KiB continuous 64-bit frag_desc bank (all freed after WLAN_MODE=OFF). */
	IOReturn rc = fIcnss->allocDma((size_t)kWcnHttRxRingEntries * sizeof(uint64_t), &fHttRxRingDma);
	if (rc != kIOReturnSuccess) goto fail;
	rc = fIcnss->allocDma(4096u, &fHttRxIdxDma);
	if (rc != kIOReturnSuccess) goto fail;
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		rc = fIcnss->allocDma((size_t)kWcnHttRxBufsPerChunk * kWcnCeBufSize, &fHttRxBufChunks[c]);
		if (rc != kIOReturnSuccess) goto fail;
		memset(fHttRxBufChunks[c].va, 0, fHttRxBufChunks[c].size);
	}
	rc = fIcnss->allocDma(20480u, &fHttFragDescDma);
	if (rc != kIOReturnSuccess) goto fail;

	memset(fHttRxRingDma.va, 0, fHttRxRingDma.size);
	memset(fHttRxIdxDma.va, 0, fHttRxIdxDma.size);
	memset(fHttFragDescDma.va, 0, fHttFragDescDma.size);

	{
		uint64_t *paddrs = (uint64_t *)fHttRxRingDma.va;
		for (uint32_t i = 0u; i < kWcnHttRxFillLevel; ++i) {
			uint32_t chunk = i / kWcnHttRxBufsPerChunk;
			uint32_t slot  = i % kWcnHttRxBufsPerChunk;
			paddrs[i] = fHttRxBufChunks[chunk].iova + (uint64_t)slot * kWcnCeBufSize;
		}
		wcnPutLe32((uint8_t *)fHttRxIdxDma.va, kWcnHttRxFillLevel);
		wcnDmaWriteBarrier();
	}

	/* 2. HTT_H2T_MSG_TYPE_VERSION_REQ on CE4 (UL) -> wait HTT_T2H_MSG_TYPE_VERSION_CONF on CE1 (DL). */
	{
		uint8_t msg[64];
		uint32_t mlen = 0u;
		if (!ioQcomWcnEncodeHttVerReq(msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}
		bool gotVer = waitFlag(&fHttVerReady, 3000u);
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htt-ver result=%d ver=%u.%u\n",
		    gotVer ? kIOReturnSuccess : kIOReturnTimeout,
		    (unsigned)fHttVerMajor, (unsigned)fHttVerMinor);
		if (!gotVer) {
			rc = kIOReturnTimeout;
			goto fail;
		}

		/* 3. HTT_H2T_MSG_TYPE_FRAG_DESC_BANK_CFG (64-bit, continuous_frag_desc=true on WCN3990). */
		if (!ioQcomWcnEncodeHttFragDescBankCfg64(fHttFragDescDma.iova,
		    (uint16_t)(kWcnHttFragDescCount - 1u), msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		/* 4. HTT_H2T_MSG_TYPE_RX_RING_CFG (64-bit, enables WCN3990 MAC RXDMA). */
		if (!ioQcomWcnEncodeHttRxRingCfg64(fHttRxIdxDma.iova, fHttRxRingDma.iova,
		    (uint16_t)kWcnHttRxRingEntries, (uint16_t)kWcnHttRxFillLevel,
		    msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		/* 5. HTT_H2T_MSG_TYPE_AGGR_CFG (ampdu=64, amsdu=3). */
		if (!ioQcomWcnEncodeHttAggrCfg(64u, 3u, msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		IOLockLock(fLock);
		fHttRxCfgSent = true;
		IOLockUnlock(fLock);
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htt-rx-cfg result=0 ring-iova=%#llx entries=%u\n",
		    (unsigned long long)fHttRxRingDma.iova, kWcnHttRxRingEntries);
	}
	return kIOReturnSuccess;

fail:
	SWEET_LOG_ERROR("SWEET WIFI: planID=W3b phase=htt-rx-cfg result=%d ring-iova=%#llx entries=%u\n",
	    rc, (unsigned long long)fHttRxRingDma.iova, kWcnHttRxRingEntries);
	return rc;
}

IOReturn
IOQcomWcn3990::allocHostMemChunks(const WcnWmiSvcReadyInfo &svc)
{
	freeHostMemChunks();
	for (uint32_t i = 0u; i < svc.numMemReqs && i < 8u; ++i) {
		const WcnWmiHostMemReq &req = svc.memReqs[i];
		uint32_t units = req.numUnits;
		if ((req.numUnitInfo & 0x4u) != 0u || (req.numUnitInfo & 0x1u) != 0u) {
			units = kWcnTargetNumPeers + 1u;
		} else if ((req.numUnitInfo & 0x2u) != 0u) {
			units = kWcnTargetNumVdevs + 1u;
		}
		if (units == 0u || req.unitSize == 0u) continue;
		uint64_t total = (uint64_t)units * (uint64_t)req.unitSize;
		if (total > 2u * 1024u * 1024u) {
			freeHostMemChunks();
			return kIOReturnNoMemory;
		}
		while (units > 0u) {
			if (fHostChunkCount >= kWcnMaxHostMemChunks) {
				freeHostMemChunks();
				return kIOReturnNoSpace;
			}
			uint32_t maxUnits = kWcnMaxHostMemChunkBytes / req.unitSize;
			if (maxUnits == 0u) maxUnits = 1u;
			uint32_t take = (units < maxUnits) ? units : maxUnits;
			uint32_t byteLen = take * req.unitSize;
			size_t allocLen = ((size_t)byteLen + 4095u) & ~((size_t)4095u);
			IOQcomIcnssDmaBuf &dm = fHostChunksDma[fHostChunkCount];
			IOReturn rc = fIcnss->allocDma(allocLen, &dm);
			if (rc != kIOReturnSuccess) {
				freeHostMemChunks();
				return rc;
			}
			memset(dm.va, 0, dm.size);
			wcnDmaWriteBarrier();
			fHostChunks[fHostChunkCount].reqId = req.reqId;
			fHostChunks[fHostChunkCount].iova  = (uint32_t)(dm.iova & 0xffffffffULL);
			fHostChunks[fHostChunkCount].size  = byteLen;
			fHostChunkCount++;
			units -= take;
		}
	}
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::freeHostMemChunks(void)
{
	if (!fIcnss) {
		fHostChunkCount = 0u;
		return;
	}
	for (uint32_t i = 0u; i < fHostChunkCount; ++i) {
		fIcnss->freeDma(&fHostChunksDma[i]);
	}
	memset(fHostChunks, 0, sizeof(fHostChunks));
	fHostChunkCount = 0u;
}

IOReturn
IOQcomWcn3990::runBringupAndScan(IOQcomICNSS *icnss)
{
	if (!icnss || !fLock || !fWaitLock || !fCeWorkCall) return kIOReturnBadArgument;
	fIcnss = icnss;
	__atomic_store_n(&fStopping, false, __ATOMIC_RELEASE);

	uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	(void)icnss->copyWlanMac(mac);

	/* 1. Initialize WCN3990 Copy Engines (RRI + CE0..CE4 + GICv3 IRQs 446..450). */
	IOReturn rc = initCopyEngines();
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=ce-init result=%d rri-iova=%#llx pipes=%u\n",
	    rc, (unsigned long long)fRriDma.iova, kWcnCeActivePipeCount);
	if (rc != kIOReturnSuccess) return rc;

	/* 2. Wait event-driven for HTC_MSG_READY_ID (1) on CE2. */
	bool gotHtc = waitFlag(&fHtcReady, 4000u);
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htc-ready result=%d credits=%u credit-sz=%u irqs=%u\n",
	    gotHtc ? kIOReturnSuccess : kIOReturnTimeout,
	    (unsigned)fHtcCredits, (unsigned)fHtcCreditSize,
	    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED));
	if (!gotHtc) {
		stop();
		return kIOReturnTimeout;
	}

	/* 3. Connect HTT_DATA (0x0300) and WMI_CONTROL (0x0100) services over HTC EP0 (CE0). */
	auto connectSvc = [&](uint16_t svcId, uint8_t *eidOut) -> IOReturn {
		IOLockLock(fLock);
		fConnRespValid  = false;
		fConnRespSvc    = 0u;
		fConnRespStatus = 0xffu;
		fConnRespEid    = 0u;
		IOLockUnlock(fLock);

		uint16_t connFlags = (svcId == kWcnHtcSvcWmiControl)
		    ? (uint16_t)(((uint32_t)(fHtcCredits & 0xffu)) << 8)
		    : 0x0008u; /* ATH10K_HTC_CONN_FLAGS_DISABLE_CREDIT_FLOW_CTRL */
		uint8_t msg[8];
		memset(msg, 0, sizeof(msg));
		wcnPutLe16(msg + 0u, kWcnHtcMsgConnectSvc);
		wcnPutLe16(msg + 2u, svcId);
		wcnPutLe16(msg + 4u, connFlags);
		IOReturn src = htcSend(0u, 0u, msg, sizeof(msg));
		if (src != kIOReturnSuccess) return src;
		if (!waitFlag(&fConnRespValid, 3000u)) return kIOReturnTimeout;
		if (fConnRespSvc != svcId || fConnRespStatus != 0u || fConnRespEid == 0u) {
			return kIOReturnError;
		}
		if (eidOut) *eidOut = fConnRespEid;
		return kIOReturnSuccess;
	};

	uint8_t httEid = 0u, wmiEid = 0u;
	IOReturn httRc = connectSvc(kWcnHtcSvcHttData, &httEid);
	fHttEid = (httRc == kIOReturnSuccess) ? httEid : 0u;
	IOReturn wmiConnRc = connectSvc(kWcnHtcSvcWmiControl, &wmiEid);
	IOLockLock(fLock);
	fWmiEid        = (wmiConnRc == kIOReturnSuccess) ? wmiEid : 0u;
	fWmiCredits    = (wmiConnRc == kIOReturnSuccess) ? (uint32_t)fHtcCredits : 0u;
	fWmiHasCredits = (fWmiCredits > 0u);
	IOLockUnlock(fLock);
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htc-connect result=%d wmi-eid=%u htt-eid=%u\n",
	    wmiConnRc, (unsigned)fWmiEid, (unsigned)fHttEid);
	if (wmiConnRc != kIOReturnSuccess) {
		stop();
		return wmiConnRc;
	}

	/* 4. Send HTC_MSG_SETUP_COMPLETE_EX_ID (5) on CE0. */
	uint8_t setupMsg[12];
	memset(setupMsg, 0, sizeof(setupMsg));
	wcnPutLe16(setupMsg + 0u, kWcnHtcMsgSetupCompleteEx);
	rc = htcSend(0u, 0u, setupMsg, sizeof(setupMsg));
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	/* 5. Wait for WMI_TLV_SERVICE_READY_EVENTID (0x0001). */
	bool gotSvc = waitFlag(&fWmiSvcReady, 5000u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=wmi-svc-ready result=%d fw=%#x chains=%u mem-reqs=%u reorder=%u svc=%#x/%#x/%#x tlvs=%u:%u,%u:%u,%u:%u,%u:%u,%u:%u\n",
	    gotSvc ? kIOReturnSuccess : kIOReturnTimeout,
	    fSvcInfo.fwBuildVers, fSvcInfo.numRfChains, fSvcInfo.numMemReqs,
	    fSvcInfo.hasRxFullReorder ? 1u : 0u,
	    fSvcInfo.svcBitmap[0], fSvcInfo.svcBitmap[1], fSvcInfo.svcBitmap[2],
	    (unsigned)fSvcInfo.tlvTags[0], (unsigned)fSvcInfo.tlvLens[0],
	    (unsigned)fSvcInfo.tlvTags[1], (unsigned)fSvcInfo.tlvLens[1],
	    (unsigned)fSvcInfo.tlvTags[2], (unsigned)fSvcInfo.tlvLens[2],
	    (unsigned)fSvcInfo.tlvTags[3], (unsigned)fSvcInfo.tlvLens[3],
	    (unsigned)fSvcInfo.tlvTags[4], (unsigned)fSvcInfo.tlvLens[4]);
	if (!gotSvc) {
		stop();
		return kIOReturnTimeout;
	}

	/* 6. Allocate firmware host_memory_chunks (32-bit Stage-1 IOVA) & send WMI_TLV_INIT_CMDID. */
	rc = allocHostMemChunks(fSvcInfo);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET WIFI: planID=W3b phase=wmi-mem-alloc result=%d\n", rc);
		stop();
		return rc;
	}
	uint32_t chainMask = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 3u)
	    ? ((1u << fSvcInfo.numRfChains) - 1u) : 0x3u;
	uint8_t initTlv[512];
	uint32_t initLen = 0u;
	if (!ioQcomWcnEncodeWmiInit(fHostChunks, fHostChunkCount, fSvcInfo.hasRxFullReorder,
	    initTlv, (uint32_t)sizeof(initTlv), &initLen, chainMask)) {
		stop();
		return kIOReturnBadArgument;
	}
	rc = wmiSendCmd(kWcnWmiCmdInit, initTlv, initLen);
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	bool gotReady = waitFlag(&fWmiReady, 5000u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=wmi-ready result=%d status=%u chunks=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    gotReady ? kIOReturnSuccess : kIOReturnTimeout,
	    fReadyInfo.status, fHostChunkCount,
	    fReadyInfo.mac[0], fReadyInfo.mac[1], fReadyInfo.mac[2],
	    fReadyInfo.mac[3], fReadyInfo.mac[4], fReadyInfo.mac[5]);
	if (!gotReady || fReadyInfo.status != 0u) {
		stop();
		return gotReady ? kIOReturnError : kIOReturnTimeout;
	}

	/* 6a. Initialize 64-bit HTT (VERSION_REQ -> FRAG_DESC_BANK_CFG -> RX_RING_CFG -> AGGR_CFG)
	 *     on CE4/CE1 so WCN3990 MAC RXDMA is armed before PDEV/VDEV/scan (matches ath10k_core_start). */
	rc = setupHtt();
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	/* 6b. Configure PDEV RF chains, PMF/BW/ANI/TXPWR + ath10k_regd_update (SCAN_CHAN_LIST BEFORE SET_REGDOMAIN). */
	auto sendPdevParam = [&](uint32_t pid, uint32_t pval) -> IOReturn {
		uint8_t pt[16];
		uint32_t pl = 0u;
		if (!ioQcomWcnEncodeWmiPdevSetParam(pid, pval, pt, (uint32_t)sizeof(pt), &pl)) {
			return kIOReturnBadArgument;
		}
		return wmiSendCmd(kWcnWmiCmdPdevSetParam, pt, pl);
	};
	uint32_t pdevOk = 0u;
	if (sendPdevParam(kWcnWmiPdevParamPmfQos, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamDynamicBw, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxChainMask, chainMask) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamRxChainMask, chainMask) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamArpAcOvr, 0u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamAniEnable, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamBurstEnable, 0u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxPower2g, 40u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxPower5g, 40u) == kIOReturnSuccess) pdevOk++;

	uint8_t chanTlv[1024];
	uint32_t chanLen = 0u;
	if (!ioQcomWcnEncodeWmiScanChanList(kDefaultScanFreqsMhz, kWcnScanChanCount,
	    chanTlv, (uint32_t)sizeof(chanTlv), &chanLen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdScanChanList, chanTlv, chanLen)) != kIOReturnSuccess) {
		stop();
		return (rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument;
	}
	{
		/* Use WORLD regdomain pair (0x0060, NO_CTL=0xff) when EEPROM stores a COUNTRY_ERD_FLAG
		 * country code (e.g. 0x819a = KR) or 0, matching ath10k_regd_update() + regd_common.h:282. */
		uint32_t rd = (fSvcInfo.eepromRd != 0u && (fSvcInfo.eepromRd & 0x8000u) == 0u)
		    ? (fSvcInfo.eepromRd & 0xfffu) : 0x0060u;
		uint32_t ctl = (rd == 0x0060u) ? 0xffu : 0x10u;
		uint8_t rdTlv[28];
		uint32_t rdLen = 0u;
		if (ioQcomWcnEncodeWmiPdevSetRegdomain(rd, ctl, ctl, rdTlv, (uint32_t)sizeof(rdTlv), &rdLen) &&
		    wmiSendCmd(kWcnWmiCmdPdevSetRegdomain, rdTlv, rdLen) == kIOReturnSuccess) {
			pdevOk++;
		}
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=pdev-cfg result=%d chains=%#x rd=%#x ctl=%#x ee=%#x ok=%u/10\n",
		    (pdevOk == 10u) ? kIOReturnSuccess : kIOReturnTimeout, chainMask, rd, ctl, fSvcInfo.eepromRd, pdevOk);
	}

	/* 7. Create STA VDEV 0 + ath10k_add_interface params (TX_ENCAP/NSS/STA_PS/RTS) + start live scan! */
	uint8_t vdevTlv[32];
	uint32_t vdevLen = 0u;
	if (!ioQcomWcnEncodeWmiVdevCreate(0u, mac, vdevTlv, (uint32_t)sizeof(vdevTlv), &vdevLen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdVdevCreate, vdevTlv, vdevLen)) != kIOReturnSuccess) {
		stop();
		return (rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument;
	}
	fVdevCreated = true;
	{
		uint8_t vp[16];
		uint32_t vpl = 0u;
		uint32_t nss = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 2u) ? fSvcInfo.numRfChains : 2u;
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamTxEncapType, kWcnRxDecapEthernet, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamNss, nss, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 0u /* RX_WAKE_POLICY */, 0u /* WAKE */, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 1u /* TX_WAKE_THRESHOLD */, 2u, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 2u /* PSPOLL_COUNT */, 0u, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamRtsThresh, 0x92bu, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
	}

	uint8_t scanTlv[512];
	uint32_t scanLen = 0u;
	if (!ioQcomWcnEncodeWmiStartScan(0u, 1u, kDefaultScanFreqsMhz, kWcnScanChanCount, mac,
	    scanTlv, (uint32_t)sizeof(scanTlv), &scanLen, false) ||
	    (rc = wmiSendCmd(kWcnWmiCmdStartScan, scanTlv, scanLen)) != kIOReturnSuccess) {
		stop();
		return (rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument;
	}
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=scan-start result=0 chans=%u (13x2.4G+9x5G)\n",
	    kWcnScanChanCount);

	bool scanDone = waitFlag(&fScanCompleted, 8000u);
	if (!scanDone) {
		uint8_t stopTlv[24];
		uint32_t stopLen = 0u;
		if (ioQcomWcnEncodeWmiStopScan(0u, 1u, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen)) {
			(void)wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen);
		}
	} else {
		IOLockLock(fLock);
		uint32_t activeBss = fBssCount;
		IOLockUnlock(fLock);
		if (activeBss == 0u) {
			/* Fallback A/B: run a quick 5-ch passive scan matching hackios-raphael lx_station_scan! */
			static const uint16_t kPassiveFreqs[5] = { 2412u, 2437u, 2462u, 5180u, 5745u };
			IOLockLock(fLock);
			fScanCompleted = false;
			fPassiveScanTried = true;
			IOLockUnlock(fLock);
			uint32_t plen = 0u;
			if (ioQcomWcnEncodeWmiStartScan(0u, 2u, kPassiveFreqs, 5u, mac,
			    scanTlv, (uint32_t)sizeof(scanTlv), &plen, true) &&
			    wmiSendCmd(kWcnWmiCmdStartScan, scanTlv, plen) == kIOReturnSuccess) {
				if (!waitFlag(&fScanCompleted, 3000u)) {
					uint8_t stopTlv[24];
					uint32_t stopLen = 0u;
					if (ioQcomWcnEncodeWmiStopScan(0u, 2u, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen)) {
						(void)wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen);
					}
				}
			}
		}
	}

	/* Request firmware PDEV TX/RX stats right after scan for ground-truth MAC visibility. */
	{
		uint8_t stTlv[24];
		uint32_t stLen = 0u;
		IOLockLock(fLock);
		fPdevStatsReady = false;
		IOLockUnlock(fLock);
		if (ioQcomWcnEncodeWmiRequestStats(kWcnWmiStatPdev | kWcnWmiStatMib, 0u, stTlv, (uint32_t)sizeof(stTlv), &stLen) &&
		    wmiSendCmd(kWcnWmiCmdRequestStats, stTlv, stLen) == kIOReturnSuccess) {
			(void)waitFlag(&fPdevStatsReady, 500u);
		}
	}

	if (fVdevCreated) {
		uint8_t delTlv[16];
		uint32_t delLen = 0u;
		if (ioQcomWcnEncodeWmiVdevDelete(0u, delTlv, (uint32_t)sizeof(delTlv), &delLen)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevDelete, delTlv, delLen);
		}
		fVdevCreated = false;
	}

	/* Sample CE wrapper interrupt summary, CE4 SRRI/WR_IDX & raw HOST_IS BEFORE WLAN_MODE=OFF. */
	(void)fIcnss->readMmio32(kIOQcomWcn3990CeWrapIntrSumOff, &fPostScanWrapIs);
	(void)fIcnss->readMmio32(wcnCeBase(4u) + kWcnCeRegCurSrri, &fCe4PostSrri);
	(void)fIcnss->readMmio32(wcnCeBase(4u) + kWcnCeRegSrWrIdx, &fCe4PostWrIdx);
	uint32_t rawIsMask = 0u;
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		uint32_t his = 0u;
		if (fIcnss->readMmio32(wcnCeBase(i) + kWcnCeRegHostIs, &his) == kIOReturnSuccess && his != 0u) {
			rawIsMask |= (1u << i);
		}
	}
	fPostScanRawIsMask = rawIsMask;

	/* Inspect HTT RX ring shadow idx & buffer attention flags BEFORE WLAN_MODE=OFF. */
	if (fHttRxIdxDma.va) {
		wcnDmaReadBarrier();
		fHttPostIdx = wcnLe32((const uint8_t *)fHttRxIdxDma.va);
		uint32_t nz = 0u;
		for (uint32_t i = 0u; i < kWcnHttRxFillLevel; ++i) {
			uint32_t chunk = i / kWcnHttRxBufsPerChunk;
			uint32_t slotIdx = i % kWcnHttRxBufsPerChunk;
			if (!fHttRxBufChunks[chunk].va) continue;
			const uint8_t *slot = (const uint8_t *)fHttRxBufChunks[chunk].va + (size_t)slotIdx * kWcnCeBufSize;
			if (wcnLe32(slot + 4u) != 0u || wcnLe32(slot + 0u) != 0u ||
			    wcnLe32(slot + 16u) != 0u || wcnLe32(slot + 296u) != 0u) {
				nz++;
			}
		}
		fHttPostNonZero = nz;
	}

	uint32_t bssCount = 0u;
	IOLockLock(fLock);
	bssCount  = fBssCount;
	fW3bReady = scanDone || (bssCount > 0u);
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-scan-done result=%d completed=%u reason=%u aps=%u mgmt-rx=%u ce-irqs=%u rx=%u tx=%u pas=%u\n",
	    fW3bReady ? kIOReturnSuccess : kIOReturnTimeout,
	    scanDone ? 1u : 0u, fScanReason, bssCount,
	    __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED),
	    fCeRxFrames, fCeTxFrames, fPassiveScanTried ? 1u : 0u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-wmi-stats mgmt-raw=%u dec=%u prs=%u scan=%u ci=%u oth=%u ids=%#x,%#x,%#x,%#x\n",
	    __atomic_load_n(&fWmiEvMgmtRaw, __ATOMIC_RELAXED),
	    __atomic_load_n(&fMgmtDecodeFail, __ATOMIC_RELAXED),
	    __atomic_load_n(&fMgmtParseFail, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvScanCnt, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvChanInfoCnt, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvOtherCnt, __ATOMIC_RELAXED),
	    fWmiOtherEvIds[0], fWmiOtherEvIds[1], fWmiOtherEvIds[2], fWmiOtherEvIds[3]);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-rf-stats err=%u nf=%d cyc=%u clr=%u rx-frm=%u tx-frm=%u htt=%u/%#x wrap=%#x raw=%#x\n",
	    fChanInfoErr, fChanInfoLastNf, fChanInfoMaxCyc, fChanInfoMaxClr,
	    fChanInfoSumRxFrm, fChanInfoSumTxFrm,
	    __atomic_load_n(&fHttT2hCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&fHttLastT2hType, __ATOMIC_RELAXED),
	    fPostScanWrapIs, fPostScanRawIsMask);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-rf-bands 2g=%d/%u/%u/%u 5g=%d/%u/%u/%u clk=%u ce=%u,%u,%u,%u,%u,%u\n",
	    fChan2gNf, fChan2gMaxClr, fChan2gSumRxFrm, fChan2gSumTxFrm,
	    fChan5gNf, fChan5gMaxClr, fChan5gSumRxFrm, fChan5gSumTxFrm,
	    fChanMacClkMhz,
	    fCeRxByPipe[1], fCeRxByPipe[2], fCeRxByPipe[8],
	    fCeRxByPipe[9], fCeRxByPipe[10], fCeRxByPipe[11]);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-pdev-stats got=%u tx=%u/%u/%u rx=%u/%u/%u/%u/%u/%u\n",
	    fPdevStatsReady ? 1u : 0u,
	    fPdevStats.txLocalEnqued, fPdevStats.txHwQueued, fPdevStats.txHwReaped,
	    fPdevStats.rxStatusRcvd, fPdevStats.rxHttMpdus, fPdevStats.rxLocMpdus,
	    fPdevStats.rxPhyErrs, fPdevStats.rxPhyErrDrop, fPdevStats.rxMpduErrs);
	{
		char cc0 = fRegCcSeen ? (char)(fRegCcAlpha2 & 0xffu) : '-';
		char cc1 = fRegCcSeen ? (char)((fRegCcAlpha2 >> 8) & 0xffu) : '-';
		if (cc0 < 0x20 || cc0 > 0x7e) cc0 = '?';
		if (cc1 < 0x20 || cc1 > 0x7e) cc1 = '?';
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-xray pd=%u/%u nf=%d phy=%u seq=%u/%u ovfl=%u htt-idx=%u/%u reg=%u/%c%c/%u,%u ch-nf=%d,%d\n",
		    fPdevStats.numPdev, fPdevStats.dataLen, (int)fPdevStats.chanNf, fPdevStats.phyErrCnt,
		    fPdevStats.txSeqPosted, fPdevStats.txSeqDone, fPdevStats.rxOvflErrs,
		    fHttPostIdx, fHttPostNonZero,
		    fRegCcStatus, cc0, cc1, fRegCcN2g, fRegCcN5g,
		    (int)fChanChainNf[0], (int)fChanChainNf[1]);
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-xray2 ce4=%u/%u ext=%u:%#x/%#x/%#x mib=%u:%u/%u/%u phyev=%u\n",
		    fCe4PostSrri, fCe4PostWrIdx,
		    fSvcExtSeen ? 1u : 0u, fSvcExtConcCfg, fSvcExtFwCfg, fSvcExtVerExt,
		    fPdevStats.numMib, fPdevStats.mibRxFrag, fPdevStats.mibRxFcsErr, fPdevStats.mibTxFrm,
		    __atomic_load_n(&fWmiEvPhyErrCnt, __ATOMIC_RELAXED));
	}

	IOReturn finalRc = fW3bReady ? kIOReturnSuccess : kIOReturnTimeout;
	stop();
	return finalRc;
}

void
IOQcomWcn3990::stop(void)
{
	if (__atomic_exchange_n(&fStopping, true, __ATOMIC_ACQ_REL)) return;
	wakeWaiters();
	/* 1. Mask & detach GIC CE0..CE3 IRQs, drain pending thread_call, and mask
	 *    hardware HOST_IE / clear HOST_IS WHILE WLAN_MODE=MISSION (SNOC clocks ON).
	 *    Do NOT zero SR_SIZE/DR_SIZE while firmware is active! */
	if (fIcnss) {
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if (!fPipes[i].initialized) continue;
			(void)fIcnss->disableCeIrq(i);
			(void)fIcnss->detachCeIrq(i);
		}
	}
	if (fCeWorkCall) {
		thread_call_cancel_wait(fCeWorkCall);
	}
	if (fIcnss) {
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if (fPipes[i].initialized) {
				uint32_t base = wcnCeBase(i);
				(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, 0u);
				(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs,
				    kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
			}
		}
		/* 2. Tell WLFW WLAN_MODE=OFF BEFORE freeing DMA buffers (matches
		 *    ath10k_snoc_hif_power_down; prevents wlan_pd DMA fault!).
		 *    After WLAN_MODE=OFF, SNOC clocks are gated: ZERO MMIO to 0x18800000! */
		(void)fIcnss->disableWlanForTeardown();
	}
	/* 3. Free all Stage-1 DMA buffers with ZERO MMIO accesses (hwAlive=false). */
	teardownCopyEngines(false);
	freeHttResources();
	freeHostMemChunks();
	fIcnss = NULL;
}

void
IOQcomWcn3990::copySnapshot(Wcn3990Snapshot *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!fLock) return;
	IOLockLock(fLock);
	out->ceReady       = fCeReady;
	out->htcReady      = fHtcReady;
	out->htcCredits    = fHtcCredits;
	out->htcCreditSize = fHtcCreditSize;
	out->wmiEid        = fWmiEid;
	out->httEid        = fHttEid;
	out->httVerReady   = fHttVerReady;
	out->httVerMajor   = fHttVerMajor;
	out->httVerMinor   = fHttVerMinor;
	out->httRxCfgSent  = fHttRxCfgSent;
	out->httT2hCount   = __atomic_load_n(&fHttT2hCount, __ATOMIC_RELAXED);
	out->wmiSvcReady   = fWmiSvcReady;
	out->fwBuildVers   = fSvcInfo.fwBuildVers;
	out->numRfChains   = fSvcInfo.numRfChains;
	out->hostMemChunks = fHostChunkCount;
	out->wmiReady      = fWmiReady;
	memcpy(out->wmiMac, fReadyInfo.mac, 6u);
	out->vdevCreated   = fVdevCreated;
	out->scanStarted   = fScanStarted;
	out->scanCompleted = fScanCompleted;
	out->scanReason    = fScanReason;
	out->ceIrqs        = __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED);
	out->ceRxFrames    = fCeRxFrames;
	out->ceTxFrames    = fCeTxFrames;
	out->mgmtRxCount   = __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED);
	out->bssCount      = fBssCount;
	out->w3bReady      = fW3bReady;
	IOLockUnlock(fLock);
}

uint32_t
IOQcomWcn3990::copyScanResults(WcnScanBss *out, uint32_t maxCount)
{
	if (!out || maxCount == 0u || !fLock) return 0u;
	IOLockLock(fLock);
	uint32_t n = (fBssCount < maxCount) ? fBssCount : maxCount;
	if (n > 0u) memcpy(out, fBssList, (size_t)n * sizeof(WcnScanBss));
	IOLockUnlock(fLock);
	return n;
}

IOReturn
sweet_wcn3990_run_scan(IOQcomICNSS *icnss)
{
	if (!icnss) return kIOReturnBadArgument;
	IOQcomWcn3990 *drv = new IOQcomWcn3990();
	if (!drv) return kIOReturnNoMemory;
	__atomic_store_n(&gActiveWcn3990, drv, __ATOMIC_RELEASE);
	IOReturn rc = drv->runBringupAndScan(icnss);
	__atomic_store_n(&gActiveWcn3990, (IOQcomWcn3990 *)NULL, __ATOMIC_RELEASE);
	delete drv;
	return rc;
}

void
sweet_wcn3990_stop(void)
{
	IOQcomWcn3990 *drv = __atomic_load_n(&gActiveWcn3990, __ATOMIC_ACQUIRE);
	if (drv) drv->stop();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
