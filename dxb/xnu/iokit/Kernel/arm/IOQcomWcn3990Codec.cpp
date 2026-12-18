/*
 * Qualcomm SM8150 WCN3990 Wire Codecs & 802.11 Mgmt/IE Parser (IOQcomWcn3990Codec) — W5.5c.
 */
#include "IOQcomWcn3990Internal.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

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
	out->freqMhz        = freqMhz;
	out->channel        = ioQcomWcnFreqToChannel(freqMhz);
	out->rssiDbm        = rssiDbm;
	out->beaconInterval = wcnLe16(frame + 32u);
	uint16_t capab      = wcnLe16(frame + 34u);
	out->capInfo        = capab;
	out->fromProbeResp  = (fsub == 5u);
	uint32_t rawIeLen   = frameLen - 36u;
	if (rawIeLen > sizeof(out->ies)) rawIeLen = (uint32_t)sizeof(out->ies);
	if (rawIeLen > 0u) {
		memcpy(out->ies, frame + 36u, rawIeLen);
		out->ieLen = (uint16_t)rawIeLen;
	}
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
			if (n > 0u) memcpy(out->ssidRaw, val, n);
			for (uint32_t i = 0u; i < n; ++i) {
				uint8_t c = val[i];
				out->ssid[i] = (c >= 0x20u && c <= 0x7eu && c != '"') ? (char)c : '?';
			}
			out->ssid[n] = '\0';
		} else if (ieId == 3u && ieLen == 1u && val[0] >= 1u && val[0] <= 14u) {
			/* Prefer Beacon DS Parameter Set IE for 2.4 GHz to avoid adjacent-channel bleed. */
			if (out->channel == 0u || out->freqMhz < 5000u) {
				out->channel = val[0];
				out->freqMhz = ioQcomWcnChannelToFreq(val[0]);
			}
		} else if (ieId == 5u && ieLen >= 4u) { /* TIM (Traffic Indication Map) */
			if (val[1u] >= 1u && val[1u] <= 16u) {
				out->dtimPeriod = val[1u];
			}
		} else if (ieId == 45u && ieLen >= 26u) { /* HT Capabilities (802.11n) */
			out->hasHt = true;
			out->htCapInfo = wcnLe16(val + 0u);
			uint8_t nss = 0u;
			if (val[3u] != 0u) nss = 1u;
			if (val[4u] != 0u) nss = 2u;
			out->htMaxNss = nss ? nss : 1u;
		} else if (ieId == 61u && ieLen >= 2u) { /* HT Operation */
			out->htSecOffset  = (uint8_t)(val[1u] & 0x3u);
			out->htStaWidth40 = ((val[1u] & 0x4u) != 0u);
		} else if (ieId == 191u && ieLen >= 12u) { /* VHT Capabilities (802.11ac) */
			out->hasVht      = true;
			out->vhtCapInfo  = wcnLe32(val + 0u);
			out->vhtRxMcsMap = wcnLe16(val + 4u);
			out->vhtTxMcsMap = wcnLe16(val + 8u);
		} else if (ieId == 192u && ieLen >= 3u) { /* VHT Operation */
			out->vhtOpWidth    = val[0u];
			out->vhtCenterSeg0 = val[1u];
		} else if (ieId == 48u && ieLen >= 8u) { /* RSN IE (0x30) */
			hasRsn = true;
			uint32_t totalRsn = 2u + (uint32_t)ieLen;
			if (totalRsn <= sizeof(out->rsnIe)) {
				memcpy(out->rsnIe, frame + pos - 2u, totalRsn);
				out->rsnIeLen = (uint8_t)totalRsn;
			}
			/* version(2) + group(4) + pairwise_cnt(2) + pairwise(4*p) + akm_cnt(2) + akm(4*a) + caps(2) */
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
							else if (suite == 6u) { hasPsk = true; out->hasSha256Akm = true; }
							else if (suite == 2u || suite == 1u) hasPsk = true;
						}
					}
					if (rpos + 2u <= ieLen) {
						uint16_t rsnCaps = wcnLe16(val + rpos);
						out->hasPmfRequired = (rsnCaps & (1u << 6)) != 0u;
						out->hasPmfCapable  = (rsnCaps & (1u << 7)) != 0u;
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
			 * MGMT_TX_HTT = id 75 (word 18, bit 3), MGMT_TX_WMI = id 76 (word 19, bit 0),
			 * PEER_ASSOC_CONF = id 79 (word 19, bit 3). */
			if (words > 16u) {
				out->hasRxFullReorder = ((out->svcBitmap[16] & (1u << 1)) != 0u);
				if (words > 18u) out->hasMgmtTxHtt     = ((out->svcBitmap[18] & (1u << 3)) != 0u);
				if (words > 19u) {
					out->hasMgmtTxWmi     = ((out->svcBitmap[19] & (1u << 0)) != 0u);
					out->hasPeerAssocConf = ((out->svcBitmap[19] & (1u << 3)) != 0u);
				}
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
ioQcomWcnEncodeWmiStaPsMode(uint32_t vdevId, bool enable,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 12u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagStaPsModeCmd, 8u);
	wcnPutLe32(buf + 4u, vdevId);
	wcnPutLe32(buf + 8u, enable ? 1u : 0u);
	*lenOut = 12u;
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
ioQcomWcnEncodeWmiPdevSuspend(uint32_t opt, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 8u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagPdevSuspendCmd, 4u);
	wcnPutLe32(buf + 4u, opt);
	*lenOut = 8u;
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
    uint8_t *buf, uint32_t cap, uint32_t *lenOut, bool passive,
    const uint8_t *ssid, uint32_t ssidLen, bool connected)
{
	(void)mac;
	if (!freqsMhz || count == 0u || count > 64u || !buf || !lenOut) return false;
	if (ssidLen > 32u || (ssidLen > 0u && !ssid)) return false;
	const bool hasDirected   = (ssid != NULL && ssidLen > 0u);
	if (hasDirected) passive = false; /* Directed hidden-SSID scan must send active Probe Req. */
	const uint32_t kCmdLen   = 100u; /* common(60) + 6*u32(24) + mac(8) + mask(8) */
	const uint32_t chanLen   = count * 4u;
	/* Active directed scan sends [directed SSID, wildcard empty SSID] so both hidden & visible APs reply. */
	const uint32_t numSsids  = passive ? 0u : (hasDirected ? 2u : 1u);
	const uint32_t ssidBytes = numSsids * 36u;
	const uint32_t bssidLen  = 8u;   /* 1 broadcast BSSID ff:ff:ff:ff:ff:ff */
	const uint32_t total     = (4u + kCmdLen) + (4u + chanLen) + (4u + ssidBytes) +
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
	/* Conservative off-channel dwell/rest when STA is associated to keep wlan_pd healthy. */
	wcnPutLe32(c + 20u, connected ? 30u : 50u);                    /* dwell_time_active */
	wcnPutLe32(c + 24u, connected ? 110u : 150u);                  /* dwell_time_passive */
	wcnPutLe32(c + 28u, connected ? 100u : 50u);                   /* min_rest_time */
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
	wcnPutLe32(c + 80u, connected ? 2u : 3u);                      /* num_probes */
	/* Leave mac_addr (c+84) & mac_mask (c+92) zeroed unless RANDOM_ADDR is set (matches ath10k). */
	pos += kCmdLen;

	/* TLV 2: channels (ARRAY_UINT32) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayU32, (uint16_t)chanLen);
	pos += 4u;
	for (uint32_t i = 0u; i < count; ++i) {
		wcnPutLe32(buf + pos, (uint32_t)freqsMhz[i]);
		pos += 4u;
	}

	/* TLV 3: ssids (ARRAY_FIXED_STRUCT: each wmi_ssid is le32 ssid_len + u8 ssid[32] = 36B) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayFixedStruct, (uint16_t)ssidBytes);
	pos += 4u;
	if (hasDirected) {
		wcnPutLe32(buf + pos, ssidLen);
		memcpy(buf + pos + 4u, ssid, ssidLen);
		/* Second entry (pos + 36) remains zeroed = wildcard broadcast SSID. */
	}
	pos += ssidBytes;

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

/* ---- W4a Pure WMI-TLV STA Codecs, 802.11 Mgmt Codecs & 64-bit HTT Codecs ---- */

void
ioQcomWcnSelectChannelMode(const WcnScanBss &bss, uint32_t localChains, WcnChanModeSel *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	const bool is5g = (bss.freqMhz >= 5000u);
	const uint8_t myNss = (localChains >= 2u) ? 2u : 1u;
	out->centerFreq1 = bss.freqMhz;
	out->bwMhz       = 20u;
	out->nss         = 1u;
	out->maxMpdu     = 65535u;
	out->phyMode     = is5g ? (uint8_t)kWcnWmiMode11A : (uint8_t)kWcnWmiMode11G;
	out->rateMbps    = 54u;

	const bool allow40 = bss.hasHt && ((bss.htCapInfo & 0x0002u) != 0u) &&
	    bss.htStaWidth40 && (bss.htSecOffset == 1u || bss.htSecOffset == 3u);
	uint16_t ht40Center = bss.freqMhz;
	bool valid40 = false;
	if (allow40) {
		int32_t secFreq = (int32_t)bss.freqMhz + ((bss.htSecOffset == 1u) ? 20 : -20);
		if ((is5g && secFreq >= 5180 && secFreq <= 5825) ||
		    (!is5g && secFreq >= 2412 && secFreq <= 2472)) {
			ht40Center = (uint16_t)((int32_t)bss.freqMhz + ((bss.htSecOffset == 1u) ? 10 : -10));
			valid40 = true;
		}
	}

	if (is5g && bss.hasVht) {
		/* Compute AP max VHT NSS (1 or 2) from vhtRxMcsMap (2 bits/SS, 3 = unsupported). */
		uint8_t apVhtNss = 0u;
		uint8_t maxMcsCode = 0u;
		for (uint8_t ss = 0u; ss < myNss; ++ss) {
			uint8_t code = (uint8_t)((bss.vhtRxMcsMap >> (2u * ss)) & 0x3u);
			if (code != 3u) {
				apVhtNss = (uint8_t)(ss + 1u);
				if (code > maxMcsCode) maxMcsCode = code;
			}
		}
		if (apVhtNss == 0u) apVhtNss = 1u;
		uint8_t nss = (apVhtNss < myNss) ? apVhtNss : myNss;

		/* Clamp VHT MCS maps to local WCN3998 2x2 (0xfffa) or 1x1 (0xfffe). */
		uint16_t myMcsMap = (nss >= 2u) ? 0xfffau : 0xfffeu;
		auto intersectVhtMcs = [](uint16_t apMap, uint16_t locMap) -> uint16_t {
			uint16_t res = 0xffffu;
			for (uint32_t ss = 0u; ss < 8u; ++ss) {
				uint32_t shift = ss * 2u;
				uint16_t a = (uint16_t)((apMap >> shift) & 3u);
				uint16_t l = (uint16_t)((locMap >> shift) & 3u);
				uint16_t m = (a == 3u || l == 3u) ? 3u : ((a < l) ? a : l);
				res = (uint16_t)((res & ~(3u << shift)) | (m << shift));
			}
			return res;
		};

		/* Check 80 MHz VHT operation (vhtOpWidth >= 1 -> downgrade 160/80+80 safely to 80 MHz). */
		bool valid80 = false;
		uint16_t vht80Center = bss.freqMhz;
		if (bss.vhtOpWidth >= 1u && bss.vhtCenterSeg0 >= 36u && bss.vhtCenterSeg0 <= 165u) {
			uint16_t cfreq = (uint16_t)(5000u + (uint16_t)bss.vhtCenterSeg0 * 5u);
			int32_t diff = (int32_t)cfreq - (int32_t)bss.freqMhz;
			if (diff >= -30 && diff <= 30 && (diff == -30 || diff == -10 || diff == 10 || diff == 30)) {
				vht80Center = cfreq;
				valid80 = true;
			}
		}

		out->useHt   = true;
		out->useVht  = true;
		out->nss     = nss;
		out->htCaps  = bss.hasHt ? (uint32_t)(bss.htCapInfo & 0x016fu) : 0x016eu;
		out->vhtCaps = bss.vhtCapInfo;
		uint32_t ampduExp = (bss.vhtCapInfo >> 23) & 0x7u;
		uint32_t vhtMaxMpdu = (1u << (13u + ampduExp)) - 1u;
		out->maxMpdu = (vhtMaxMpdu > 65535u) ? vhtMaxMpdu : 65535u;
		out->vhtRxMcsMap = intersectVhtMcs(bss.vhtRxMcsMap ? bss.vhtRxMcsMap : myMcsMap, myMcsMap);
		out->vhtTxMcsMap = intersectVhtMcs(bss.vhtTxMcsMap ? bss.vhtTxMcsMap : myMcsMap, myMcsMap);
		out->peerFlags   = kWcnWmiPeerFlagHt | kWcnWmiPeerFlagVht;
		if ((bss.vhtCapInfo & (1u << 4)) != 0u) out->peerFlags |= kWcnWmiPeerFlagLdpc;
		if ((bss.vhtCapInfo & (1u << 7)) != 0u || (bss.vhtCapInfo & (3u << 8)) != 0u) {
			out->peerFlags |= kWcnWmiPeerFlagStbc;
		}

		if (valid80) {
			out->bwMhz       = 80u;
			out->centerFreq1 = vht80Center;
			out->phyMode     = (uint8_t)kWcnWmiMode11AcVht80;
			out->ht40Plus    = (bss.htSecOffset == 1u);
			out->peerFlags  |= kWcnWmiPeerFlag40Mhz | kWcnWmiPeerFlag80Mhz;
			bool sgi80 = ((bss.vhtCapInfo & (1u << 5)) != 0u);
			uint16_t base1ss = (maxMcsCode >= 2u) ? (sgi80 ? 433u : 390u)
			                 : (maxMcsCode == 1u) ? (sgi80 ? 390u : 351u)
			                                      : (sgi80 ? 325u : 292u);
			out->rateMbps = (uint16_t)(base1ss * nss);
		} else if (valid40) {
			out->bwMhz       = 40u;
			out->centerFreq1 = ht40Center;
			out->phyMode     = (uint8_t)kWcnWmiMode11AcVht40;
			out->ht40Plus    = (bss.htSecOffset == 1u);
			out->peerFlags  |= kWcnWmiPeerFlag40Mhz;
			bool sgi40 = ((bss.htCapInfo & (1u << 6)) != 0u);
			uint16_t base1ss = (maxMcsCode >= 2u) ? (sgi40 ? 200u : 180u)
			                 : (maxMcsCode == 1u) ? (sgi40 ? 180u : 162u)
			                                      : (sgi40 ? 150u : 135u);
			out->rateMbps = (uint16_t)(base1ss * nss);
		} else {
			out->bwMhz       = 20u;
			out->centerFreq1 = bss.freqMhz;
			out->phyMode     = (uint8_t)kWcnWmiMode11AcVht20;
			bool sgi20 = ((bss.htCapInfo & (1u << 5)) != 0u);
			uint16_t base1ss = (maxMcsCode >= 1u) ? (sgi20 ? 86u : 78u)
			                                      : (sgi20 ? 72u : 65u);
			out->rateMbps = (uint16_t)(base1ss * nss);
		}
		return;
	}

	if (bss.hasHt) {
		uint8_t apHtNss = bss.htMaxNss ? bss.htMaxNss : 1u;
		uint8_t nss = (apHtNss < myNss) ? apHtNss : myNss;
		out->useHt     = true;
		out->nss       = nss;
		out->htCaps    = (uint32_t)(bss.htCapInfo & 0x016fu);
		out->peerFlags = kWcnWmiPeerFlagHt;
		if ((bss.htCapInfo & 0x0001u) != 0u) out->peerFlags |= kWcnWmiPeerFlagLdpc;
		if ((bss.htCapInfo & 0x0380u) != 0u) out->peerFlags |= kWcnWmiPeerFlagStbc;
		if (valid40) {
			out->bwMhz       = 40u;
			out->centerFreq1 = ht40Center;
			out->ht40Plus    = (bss.htSecOffset == 1u);
			out->phyMode     = is5g ? (uint8_t)kWcnWmiMode11NaHt40 : (uint8_t)kWcnWmiMode11NgHt40;
			out->peerFlags  |= kWcnWmiPeerFlag40Mhz;
			bool sgi40 = ((bss.htCapInfo & (1u << 6)) != 0u);
			out->rateMbps = (uint16_t)((sgi40 ? 150u : 135u) * nss);
		} else {
			out->bwMhz       = 20u;
			out->centerFreq1 = bss.freqMhz;
			out->phyMode     = is5g ? (uint8_t)kWcnWmiMode11NaHt20 : (uint8_t)kWcnWmiMode11NgHt20;
			bool sgi20 = ((bss.htCapInfo & (1u << 5)) != 0u);
			out->rateMbps = (uint16_t)((sgi20 ? 72u : 65u) * nss);
		}
	}
}

bool
ioQcomWcnEncodeWmiVdevStart(uint32_t vdevId, uint16_t freqMhz, uint16_t bcnInterval,
    uint8_t dtimPeriod, const uint8_t *ssid, uint32_t ssidLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut,
    uint16_t centerFreq1, uint8_t phyMode, bool ht40Plus, bool pmfEnabled)
{
	if (!buf || !lenOut || freqMhz < 2412u || ssidLen > 32u || (ssidLen > 0u && !ssid)) {
		return false;
	}
	/* TLV1: wmi_tlv_vdev_start_cmd (72 B) + TLV2: wmi_channel (24 B) + TLV3: empty ARRAY_STRUCT (0 B). */
	const uint32_t total = (4u + 72u) + (4u + 24u) + 4u;
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagVdevStartCmd, 72u);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, vdevId);
	wcnPutLe32(c +  4u, 0u); /* requestor_id */
	wcnPutLe32(c +  8u, bcnInterval ? (uint32_t)bcnInterval : 100u);
	wcnPutLe32(c + 12u, dtimPeriod ? (uint32_t)dtimPeriod : 1u);
	wcnPutLe32(c + 16u, pmfEnabled ? (1u << 1) : 0u); /* WMI_VDEV_START_PMF_ENABLED */
	wcnPutLe32(c + 20u, ssidLen);
	if (ssidLen > 0u) memcpy(c + 24u, ssid, ssidLen);
	/* bcn_tx_rate(56), bcn_tx_power(60), num_noa_descr(64), disable_hw_ack(68) = 0 */
	pos += 72u;

	bool is5g = (freqMhz >= 5000u);
	uint32_t mode = (phyMode != 0xffu) ? (uint32_t)(phyMode & 0x3fu)
	                                   : (is5g ? (uint32_t)kWcnWmiMode11A : (uint32_t)kWcnWmiMode11G);
	uint32_t chFlags = mode | kWcnWmiChanFlagAllowHt | (is5g ? kWcnWmiChanFlagAllowVht : 0u);
	if (ht40Plus) chFlags |= kWcnWmiChanFlagHt40Plus;
	uint16_t cf1 = centerFreq1 ? centerFreq1 : freqMhz;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagChannel, 24u);
	pos += 4u;
	wcnPutLe32(buf + pos +  0u, (uint32_t)freqMhz);
	wcnPutLe32(buf + pos +  4u, (uint32_t)cf1);
	wcnPutLe32(buf + pos +  8u, 0u);
	wcnPutLe32(buf + pos + 12u, chFlags);
	buf[pos + 17u] = 40u; /* max_power (20 dBm) */
	buf[pos + 18u] = 40u; /* reg_power */
	buf[pos + 21u] = 40u; /* max_tx_power */
	pos += 24u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayStruct, 0u);
	pos += 4u;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevUp(uint32_t vdevId, uint32_t assocId, const uint8_t bssid[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!bssid || !buf || !lenOut || cap < 20u) return false;
	memset(buf, 0, 20u);
	wcnPutTlvHdr(buf, kWcnWmiTagVdevUpCmd, 16u);
	wcnPutLe32(buf + 4u, vdevId);
	wcnPutLe32(buf + 8u, assocId);
	memcpy(buf + 12u, bssid, 6u);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevDown(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 8u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevDownCmd, 4u);
	wcnPutLe32(buf + 4u, vdevId);
	*lenOut = 8u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevStop(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 8u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevStopCmd, 4u);
	wcnPutLe32(buf + 4u, vdevId);
	*lenOut = 8u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerCreate(uint32_t vdevId, const uint8_t peerMac[6], uint32_t peerType,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 20u) return false;
	memset(buf, 0, 20u);
	wcnPutTlvHdr(buf, kWcnWmiTagPeerCreateCmd, 16u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	wcnPutLe32(buf + 16u, peerType);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerDelete(uint32_t vdevId, const uint8_t peerMac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 16u) return false;
	memset(buf, 0, 16u);
	wcnPutTlvHdr(buf, kWcnWmiTagPeerDeleteCmd, 12u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerFlushTids(uint32_t vdevId, const uint8_t peerMac[6], uint32_t tidBitmap,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 20u) return false;
	memset(buf, 0, 20u);
	/* Matches struct wmi_peer_flush_tids_cmd: vdev_id(u32), peer_macaddr(8B), peer_tid_bitmap(u32). */
	wcnPutTlvHdr(buf, kWcnWmiTagPeerFlushTidsCmd, 16u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	wcnPutLe32(buf + 16u, tidBitmap);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerSetParam(uint32_t vdevId, const uint8_t peerMac[6],
    uint32_t paramId, uint32_t paramValue, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 24u) return false;
	memset(buf, 0, 24u);
	wcnPutTlvHdr(buf, kWcnWmiTagPeerSetParamCmd, 20u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	wcnPutLe32(buf + 16u, paramId);
	wcnPutLe32(buf + 20u, paramValue);
	*lenOut = 24u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerAssoc(const WcnWmiPeerAssocParams &p,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || p.numLegacyRates > 16u || p.numHtRates > 16u) return false;
	uint32_t legPad = wcnRoundUp4(p.numLegacyRates);
	uint32_t htPad  = wcnRoundUp4(p.numHtRates);
	/* TLV1: wmi_tlv_peer_assoc_cmd (76 B) + TLV2: legacy rates + TLV3: HT rates + TLV4: wmi_vht_rate_set (16 B). */
	uint32_t total  = (4u + 76u) + (4u + legPad) + (4u + htPad) + (4u + 16u);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagPeerAssocCmd, 76u);
	pos += 4u;
	uint8_t *c = buf + pos;
	memcpy(c + 0u, p.bssid, 6u);
	wcnPutLe32(c +  8u, p.vdevId);
	wcnPutLe32(c + 12u, 1u); /* new_assoc */
	wcnPutLe32(c + 16u, p.assocId);
	wcnPutLe32(c + 20u, p.flags);
	wcnPutLe32(c + 24u, p.caps);
	wcnPutLe32(c + 28u, p.listenIntval ? p.listenIntval : 10u);
	wcnPutLe32(c + 32u, p.htCaps);
	wcnPutLe32(c + 36u, p.maxMpdu ? p.maxMpdu : 65535u); /* max_mpdu */
	wcnPutLe32(c + 40u, 0u);     /* mpdu_density */
	wcnPutLe32(c + 44u, 0u);     /* rate_caps */
	wcnPutLe32(c + 48u, p.nss ? p.nss : 1u);
	wcnPutLe32(c + 52u, p.vhtCaps);
	wcnPutLe32(c + 56u, p.phyMode);
	/* ht_info[2] at +60, +64 = 0 */
	wcnPutLe32(c + 68u, p.numLegacyRates);
	wcnPutLe32(c + 72u, p.numHtRates);
	pos += 76u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)legPad);
	pos += 4u;
	if (p.numLegacyRates > 0u) memcpy(buf + pos, p.legacyRates, p.numLegacyRates);
	pos += legPad;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)htPad);
	pos += 4u;
	if (p.numHtRates > 0u) memcpy(buf + pos, p.htRates, p.numHtRates);
	pos += htPad;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagVhtRateSet, 16u);
	pos += 4u;
	wcnPutLe32(buf + pos +  0u, p.vhtRxMaxRate);
	wcnPutLe32(buf + pos +  4u, p.vhtRxMcsMap);
	wcnPutLe32(buf + pos +  8u, p.vhtTxMaxRate);
	wcnPutLe32(buf + pos + 12u, p.vhtTxMcsMap);
	pos += 16u;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevInstallKey(uint32_t vdevId, const uint8_t peerMac[6],
    uint32_t keyIdx, uint32_t keyFlags, uint32_t cipher,
    const uint8_t *keyData, uint32_t keyLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || keyLen > 64u || (keyLen > 0u && !keyData)) {
		return false;
	}
	/* struct wmi_vdev_install_key_cmd (92 B) + ARRAY_BYTE TLV of roundup(keyLen, 4). */
	uint32_t keyPad = wcnRoundUp4(keyLen);
	uint32_t total  = (4u + 92u) + (4u + keyPad);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagVdevInstallKeyCmd, 92u);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, vdevId);
	memcpy(c + 4u, peerMac, 6u);
	wcnPutLe32(c + 12u, keyIdx);
	wcnPutLe32(c + 16u, keyFlags);
	wcnPutLe32(c + 20u, cipher);
	/* rsc(24..31), global_rsc(32..39), tsc(40..47), wpi_rsc(48..63), wpi_tsc(64..79) = 0 */
	wcnPutLe32(c + 80u, keyLen);
	wcnPutLe32(c + 84u, 0u); /* key_txmic_len */
	wcnPutLe32(c + 88u, 0u); /* key_rxmic_len */
	pos += 92u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)keyPad);
	pos += 4u;
	if (keyLen > 0u) memcpy(buf + pos, keyData, keyLen);
	pos += keyPad;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiMgmtTxSend(uint32_t vdevId, uint32_t descId, uint16_t chanFreqMhz,
    uint64_t framePaddr, const uint8_t *frame, uint32_t frameLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!frame || frameLen < 24u || frameLen > 1536u || !buf || !lenOut) return false;
	uint32_t copyLen = (frameLen < 64u) ? frameLen : 64u;
	uint32_t bufLen  = wcnRoundUp4(copyLen);
	/* TLV1: wmi_tlv_mgmt_tx_cmd (28 B) + TLV2: ARRAY_BYTE (bufLen). */
	uint32_t total = (4u + 28u) + (4u + bufLen);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagMgmtTxCmd, 28u);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, vdevId);
	wcnPutLe32(c +  4u, descId);
	wcnPutLe32(c +  8u, (uint32_t)chanFreqMhz);
	wcnPutLe64(c + 12u, framePaddr);
	wcnPutLe32(c + 20u, frameLen);
	wcnPutLe32(c + 24u, bufLen);
	pos += 28u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)bufLen);
	pos += 4u;
	memcpy(buf + pos, frame, copyLen);
	pos += bufLen;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnDecodeWmiVdevStartResp(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *vdevIdOut, uint32_t *statusOut)
{
	if (!tlvBuf || tlvLen < 20u || !vdevIdOut || !statusOut) return false;
	uint16_t len = wcnLe16(tlvBuf + 0u);
	uint16_t tag = wcnLe16(tlvBuf + 2u);
	if (tag != kWcnWmiTagVdevStartRespEv || len < 16u || 4u + (uint32_t)len > tlvLen) {
		return false;
	}
	*vdevIdOut = wcnLe32(tlvBuf + 4u);
	*statusOut = wcnLe32(tlvBuf + 16u);
	return true;
}

bool
ioQcomWcnDecodeWmiPeerKickout(const uint8_t *tlvBuf, uint32_t tlvLen, uint8_t peerMacOut[6])
{
	if (!tlvBuf || tlvLen < 12u || !peerMacOut) return false;
	uint16_t len = wcnLe16(tlvBuf + 0u);
	uint16_t tag = wcnLe16(tlvBuf + 2u);
	if (tag != kWcnWmiTagPeerKickoutEv || len < 8u || 4u + (uint32_t)len > tlvLen) {
		return false;
	}
	memcpy(peerMacOut, tlvBuf + 4u, 6u);
	return true;
}

bool
ioQcomWcnDecodeWmiMgmtTxCompl(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *descIdOut, uint32_t *statusOut)
{
	if (!tlvBuf || tlvLen < 16u || !descIdOut || !statusOut) return false;
	uint16_t len = wcnLe16(tlvBuf + 0u);
	uint16_t tag = wcnLe16(tlvBuf + 2u);
	if (tag != kWcnWmiTagMgmtTxComplEv || len < 12u || 4u + (uint32_t)len > tlvLen) {
		return false;
	}
	*descIdOut = wcnLe32(tlvBuf + 4u);
	*statusOut = wcnLe32(tlvBuf + 12u);
	return true;
}

bool
ioQcomWcnBuildAuthReq(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    uint8_t *out, uint32_t cap, uint32_t *lenOut)
{
	if (!da || !sa || !out || !lenOut || cap < 30u) return false;
	memset(out, 0, 30u);
	/* 802.11 Authentication frame (subtype 11 = 0xb0): Open System, seq 1, status 0. */
	out[0] = 0xb0u;
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	wcnPutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	wcnPutLe16(out + 24u, 0u); /* Open System */
	wcnPutLe16(out + 26u, 1u); /* Auth seq 1 */
	wcnPutLe16(out + 28u, 0u); /* Status 0 */
	*lenOut = 30u;
	return true;
}

bool
ioQcomWcnParseAuthResp(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], uint16_t *authSeqOut, uint16_t *statusOut)
{
	if (!frame || frameLen < 30u || !authSeqOut || !statusOut) return false;
	uint8_t fc0 = frame[0];
	if (((fc0 >> 2) & 0x3u) != 0u || ((fc0 >> 4) & 0xfu) != 11u) return false;
	if (expectBssid && memcmp(frame + 16u, expectBssid, 6u) != 0) return false;
	*authSeqOut = wcnLe16(frame + 26u);
	*statusOut  = wcnLe16(frame + 28u);
	return true;
}

bool
ioQcomWcnBuildAssocReq(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    const uint8_t *ssid, uint32_t ssidLen, bool is5g,
    const uint8_t *rsnIe, uint32_t rsnIeLen,
    uint8_t *out, uint32_t cap, uint32_t *lenOut,
    bool allowVht, uint8_t localNss)
{
	if (!da || !sa || !out || !lenOut || ssidLen > 32u || (ssidLen > 0u && !ssid) ||
	    (rsnIeLen > 0u && !rsnIe) || rsnIeLen > 64u) {
		return false;
	}
	uint32_t pos = 0u;
	if (cap < 144u + rsnIeLen) return false;
	memset(out, 0, 28u);
	/* 802.11 Association Request (subtype 0 = 0x00). */
	out[0] = 0x00u;
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	wcnPutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	/* Capability: ESS(0x0001) | ShortPreamble(0x0020) | ShortSlot(0x0400) | optional Privacy(0x0010). */
	uint16_t caps = 0x0421u | (rsnIeLen > 0u ? 0x0010u : 0x0000u);
	wcnPutLe16(out + 24u, caps);
	wcnPutLe16(out + 26u, 10u); /* Listen interval */
	pos = 28u;

	/* IE 0: SSID */
	out[pos++] = 0u;
	out[pos++] = (uint8_t)ssidLen;
	if (ssidLen > 0u) {
		memcpy(out + pos, ssid, ssidLen);
		pos += ssidLen;
	}

	/* IE 1 (+ IE 50 on 2.4G): Supported / Extended Rates */
	if (is5g) {
		static const uint8_t kRates5g[8] = { 0x8cu, 0x12u, 0x98u, 0x24u, 0xb0u, 0x48u, 0x60u, 0x6cu };
		out[pos++] = 1u;
		out[pos++] = 8u;
		memcpy(out + pos, kRates5g, 8u);
		pos += 8u;
	} else {
		static const uint8_t kRates2g[8] = { 0x82u, 0x84u, 0x8bu, 0x96u, 0x24u, 0x30u, 0x48u, 0x6cu };
		static const uint8_t kExt2g[4]   = { 0x0cu, 0x12u, 0x18u, 0x60u };
		out[pos++] = 1u;
		out[pos++] = 8u;
		memcpy(out + pos, kRates2g, 8u);
		pos += 8u;
		out[pos++] = 50u;
		out[pos++] = 4u;
		memcpy(out + pos, kExt2g, 4u);
		pos += 4u;
	}

	/* IE 48: RSN IE (if WPA2/3) */
	if (rsnIeLen > 0u) {
		memcpy(out + pos, rsnIe, rsnIeLen);
		pos += rsnIeLen;
	}

	/* IE 45: HT Capabilities (26 bytes: 20/40 MHz, SGI-20/40, 1x1 or 2x2 MCS) */
	out[pos++] = 45u;
	out[pos++] = 26u;
	memset(out + pos, 0, 26u);
	wcnPutLe16(out + pos + 0u, 0x016eu); /* HT cap info: LDPC|40MHz|SMPS-off|SGI20|SGI40|RX-STBC1 */
	out[pos + 2u] = 0x1bu;               /* A-MPDU params: max 64K, 8us */
	out[pos + 3u] = 0xffu;               /* MCS 0..7 */
	out[pos + 4u] = (localNss >= 2u) ? 0xffu : 0x00u; /* MCS 8..15 */
	pos += 26u;

	/* IE 191: VHT Capabilities (12 bytes: 802.11ac 80 MHz, RXLDPC, SGI-80, STBC, 1x1/2x2 MCS 0..9) */
	if (is5g && allowVht) {
		uint16_t mcsMap = (localNss >= 2u) ? 0xfffau : 0xfffeu;
		out[pos++] = 191u;
		out[pos++] = 12u;
		/* MAX_MPDU_11454(2) | RXLDPC(1<<4) | SGI80(1<<5) | TXSTBC(1<<7) | RXSTBC_1(1<<8) | AMPDU_EXP_7(7<<23) */
		wcnPutLe32(out + pos + 0u, 0x038001b2u);
		wcnPutLe16(out + pos + 4u, mcsMap); /* rx_mcs_map */
		wcnPutLe16(out + pos + 6u, 0u);     /* rx_highest */
		wcnPutLe16(out + pos + 8u, mcsMap); /* tx_mcs_map */
		wcnPutLe16(out + pos + 10u, 0u);    /* tx_highest */
		pos += 12u;
	}

	/* IE 221: WMM Info Element (7 bytes) */
	static const uint8_t kWmmIe[9] = {
		221u, 7u, 0x00u, 0x50u, 0xf2u, 0x02u, 0x00u, 0x01u, 0x00u
	};
	memcpy(out + pos, kWmmIe, sizeof(kWmmIe));
	pos += (uint32_t)sizeof(kWmmIe);

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnParseAssocResp(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], uint16_t *statusOut, uint16_t *aidOut)
{
	if (!frame || frameLen < 30u || !statusOut || !aidOut) return false;
	uint8_t fc0 = frame[0];
	uint8_t sub = (uint8_t)((fc0 >> 4) & 0xfu);
	if (((fc0 >> 2) & 0x3u) != 0u || (sub != 1u && sub != 3u)) return false;
	if (expectBssid && memcmp(frame + 16u, expectBssid, 6u) != 0) return false;
	*statusOut = wcnLe16(frame + 26u);
	*aidOut    = (uint16_t)(wcnLe16(frame + 28u) & 0x3fffu);
	return true;
}

bool
ioQcomWcnBuildDeauthFrame(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    uint16_t reasonCode, uint8_t *out, uint32_t cap, uint32_t *lenOut)
{
	if (!da || !sa || !out || !lenOut || cap < 26u) return false;
	memset(out, 0, 26u);
	out[0] = 0xc0u; /* Deauthentication (subtype 12) */
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	wcnPutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	wcnPutLe16(out + 24u, reasonCode);
	*lenOut = 26u;
	return true;
}

bool
ioQcomWcnEncodeHttTxFrm64(uint8_t vdevId, uint8_t pktType, uint8_t extTid,
    bool noEncrypt, uint16_t msduId, uint64_t fragDescOrBufPaddr, uint16_t peerId,
    uint16_t offchanFreq, const uint8_t *frame, uint32_t frameLen,
    uint8_t *outHttPayload, uint32_t cap, uint32_t *lenOut)
{
	if (!frame || frameLen == 0u || frameLen > 1600u || !outHttPayload || !lenOut) {
		return false;
	}
	uint32_t prefRaw = (frameLen < kWcnHttTxPrefetchMax) ? frameLen : kWcnHttTxPrefetchMax;
	uint32_t prefLen = wcnRoundUp4(prefRaw);
	/* 1B htt_cmd_hdr + 19B htt_data_tx_desc_64 + prefLen prefetch bytes. */
	uint32_t total = 20u + prefLen;
	if (total > cap) return false;
	memset(outHttPayload, 0, total);

	uint8_t flags0 = (uint8_t)((pktType & 0x7u) << 5);
	if (pktType != kWcnHttTxPktTypeEth) flags0 |= kWcnHttTxFlags0MacHdr;
	if (noEncrypt) flags0 |= kWcnHttTxFlags0NoEncrypt;
	if (pktType == kWcnHttTxPktTypeMgmt) flags0 |= kWcnHttTxFlags0NoAggr;

	uint16_t flags1 = (uint16_t)((vdevId & 0x3fu) |
	    (((uint16_t)(extTid & 0x1fu)) << 6) | kWcnHttTxFlags1Postponed);

	outHttPayload[0] = (uint8_t)kWcnHttMsgTxFrm;
	outHttPayload[1] = flags0;
	wcnPutLe16(outHttPayload +  2u, flags1);
	wcnPutLe16(outHttPayload +  4u, (uint16_t)frameLen);
	wcnPutLe16(outHttPayload +  6u, msduId);
	wcnPutLe64(outHttPayload +  8u, fragDescOrBufPaddr);
	if (offchanFreq != 0u) {
		wcnPutLe16(outHttPayload + 16u, peerId);
		wcnPutLe16(outHttPayload + 18u, offchanFreq);
	} else {
		wcnPutLe32(outHttPayload + 16u, 0xffffffffu);
	}
	memcpy(outHttPayload + 20u, frame, prefRaw);
	*lenOut = total;
	return true;
}

bool
ioQcomWcnDecodeHttTxCompl(const uint8_t *httPayload, uint32_t len,
    uint8_t *statusOut, uint16_t *msduIdsOut, uint32_t maxIds, uint32_t *countOut)
{
	if (!httPayload || len < 4u || httPayload[0] != kWcnHttT2hTxCompl ||
	    !statusOut || !msduIdsOut || !countOut) {
		return false;
	}
	*statusOut = (uint8_t)(httPayload[1] & 0x07u);
	uint32_t n = (uint32_t)httPayload[2];
	if (4u + n * 2u > len) {
		n = (len - 4u) / 2u;
	}
	if (n > maxIds) n = maxIds;
	for (uint32_t i = 0u; i < n; ++i) {
		msduIdsOut[i] = wcnLe16(httPayload + 4u + i * 2u);
	}
	*countOut = n;
	return true;
}

bool
ioQcomWcnDecodeHttPeerMap(const uint8_t *httPayload, uint32_t len,
    uint8_t *vdevIdOut, uint16_t *peerIdOut, uint8_t macOut[6])
{
	if (!httPayload || len < 10u || httPayload[0] != kWcnHttT2hPeerMap ||
	    !vdevIdOut || !peerIdOut || !macOut) {
		return false;
	}
	*vdevIdOut = httPayload[1];
	*peerIdOut = wcnLe16(httPayload + 2u);
	memcpy(macOut, httPayload + 4u, 6u);
	return true;
}

bool
ioQcomWcnDecodeHttPeerUnmap(const uint8_t *httPayload, uint32_t len, uint16_t *peerIdOut)
{
	if (!httPayload || len < 4u || httPayload[0] != kWcnHttT2hPeerUnmap || !peerIdOut) {
		return false;
	}
	*peerIdOut = wcnLe16(httPayload + 2u);
	return true;
}

bool
ioQcomWcnDecodeHttSecInd(const uint8_t *httPayload, uint32_t len,
    uint8_t *secTypeOut, bool *isUnicastOut, uint16_t *peerIdOut)
{
	if (!httPayload || len < 4u || httPayload[0] != kWcnHttT2hSecInd ||
	    !secTypeOut || !isUnicastOut || !peerIdOut) {
		return false;
	}
	*secTypeOut   = (uint8_t)(httPayload[1] & 0x7fu);
	*isUnicastOut = (httPayload[1] & 0x80u) != 0u;
	*peerIdOut    = wcnLe16(httPayload + 2u);
	return true;
}

bool
ioQcomWcnConvertRxToEthernet(const uint8_t *msduPayload, uint32_t msduLen, uint8_t decapFmt,
    uint8_t *outEth, uint32_t outCap, uint32_t *outLen)
{
	if (!msduPayload || !outEth || !outLen || msduLen < 14u) return false;
	if (decapFmt == kWcnHttRxDecapEth2) {
		if (msduLen > outCap) return false;
		memcpy(outEth, msduPayload, msduLen);
		*outLen = msduLen;
		return true;
	}
	if (decapFmt == kWcnHttRxDecap8023Snap) {
		/* 802.3 header (14B: dst[6], src[6], len[2]) + LLC/SNAP (8B: aa aa 03 00 00 00 ethType[2]). */
		if (msduLen < 22u) return false;
		if (msduPayload[14] != 0xaau || msduPayload[15] != 0xaau || msduPayload[16] != 0x03u) {
			return false;
		}
		uint32_t payLen = msduLen - 22u;
		if (14u + payLen > outCap) return false;
		memcpy(outEth + 0u, msduPayload + 0u, 12u);
		outEth[12] = msduPayload[20];
		outEth[13] = msduPayload[21];
		if (payLen > 0u) memcpy(outEth + 14u, msduPayload + 22u, payLen);
		*outLen = 14u + payLen;
		return true;
	}
	/* RAW or NATIVE_WIFI: 802.11 data header + optional QoS + optional CCMP IV + LLC/SNAP. */
	if (msduLen < 32u) return false;
	uint8_t fc0 = msduPayload[0];
	uint8_t fc1 = msduPayload[1];
	if (((fc0 >> 2) & 0x3u) != 2u) return false; /* Must be Data frame */
	uint32_t hdrLen = 24u;
	if ((fc1 & 0x03u) == 0x03u) hdrLen += 6u; /* 4-addr */
	if ((fc0 & 0x80u) != 0u) hdrLen += 2u;    /* QoS */
	if (hdrLen + 8u > msduLen) return false;
	/* Skip 8-byte CCMP IV if Protected bit set and LLC/SNAP is not already at hdrLen. */
	if ((fc1 & 0x40u) != 0u &&
	    !(msduPayload[hdrLen] == 0xaau && msduPayload[hdrLen + 1u] == 0xaau && msduPayload[hdrLen + 2u] == 0x03u)) {
		hdrLen += 8u;
	}
	if (hdrLen + 8u > msduLen) return false;
	if (msduPayload[hdrLen] != 0xaau || msduPayload[hdrLen + 1u] != 0xaau || msduPayload[hdrLen + 2u] != 0x03u) {
		return false;
	}
	const uint8_t *dst = msduPayload + 4u;  /* Addr1 */
	const uint8_t *src = ((fc1 & 0x02u) != 0u) ? (msduPayload + 16u) : (msduPayload + 10u); /* FromDS ? Addr3 : Addr2 */
	uint32_t payLen = msduLen - (hdrLen + 8u);
	if (14u + payLen > outCap) return false;
	memcpy(outEth + 0u, dst, 6u);
	memcpy(outEth + 6u, src, 6u);
	outEth[12] = msduPayload[hdrLen + 6u];
	outEth[13] = msduPayload[hdrLen + 7u];
	if (payLen > 0u) memcpy(outEth + 14u, msduPayload + hdrLen + 8u, payLen);
	*outLen = 14u + payLen;
	return true;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
