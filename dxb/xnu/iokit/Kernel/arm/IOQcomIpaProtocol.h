/*
 * Qualcomm SM8150 Bidirectional QMI IPA (0x31), DPM (0x2F), and WDA (0x1A)
 * Pure-Logic Wire Protocol Codec & Server State Machine (B3).
 *
 * Zero IOKit/kernel dependencies: compiles directly under Linux host ASan/UBSan
 * + mutation testing as well as inside XNU IOQcomIPA.
 *
 * Verified against:
 *   - android_kernel_lge_sm8150/drivers/platform/msm/ipa/ipa_v3/ipa_qmi_service.c
 *   - android_kernel_lge_sm8150/drivers/platform/msm/ipa/ipa_v3/ipa_qmi_service_v01.c
 *   - hakios-thyme/drivers/modem/hakios.mpss.c (DPM 0x2F / WDA 0x1A / IPA 0x31)
 */
#ifndef IOQCOM_IPA_PROTOCOL_H
#define IOQCOM_IPA_PROTOCOL_H

#include "IOQcomIpaRegs.h"

enum : uint32_t {
	/* QMI service IDs & QRTR instance words ((ins << 8) | vers). */
	kIOQcomIpaQmiSvcIpa            = 0x31u,  /* 49 */
	kIOQcomIpaQmiA5Inst            = 0x0101u,/* AP Host Server: vers=1, ins=1 */
	kIOQcomIpaQmiQ6Inst            = 0x0201u,/* MPSS Q6 Server: vers=1, ins=2 */
	kIOQcomIpaQmiSvcDpm            = 0x2fu,  /* 47: Data Port Mapper */
	kIOQcomIpaQmiSvcWda            = 0x1au,  /* 26: Wireless Data Admin */

	/* QMI IPA (0x31) message IDs (ipa_qmi_service_v01.h:2687-2716). */
	kIOQcomIpaMsgIndReg            = 0x0020u,
	kIOQcomIpaMsgInitModemDriver   = 0x0021u,
	kIOQcomIpaMsgMasterInitCmpltInd= 0x0022u,
	kIOQcomIpaMsgInstallFilterRule = 0x0023u,
	kIOQcomIpaMsgFilterInstNotif   = 0x0024u,
	kIOQcomIpaMsgConfig            = 0x0027u,
	kIOQcomIpaMsgModemInitCmplt    = 0x0035u,

	/* QMI DPM (0x2F) & WDA (0x1A) message IDs. */
	kIOQcomDpmMsgOpenPort          = 0x0020u,
	kIOQcomDpmMsgClosePort         = 0x0021u,
	kIOQcomWdaMsgSetDataFormat     = 0x0020u,

	/* QMI IPA platform & filter rule wire constants (ipa_qmi_service_v01.c). */
	kIOQcomIpaPlatformMsmAndroid   = 3u,
	kIOQcomIpaMaxFilterRules       = 64u,
	kIOQcomIpaFilterSpecStride     = 172u, /* TLV 0x10: id at byte offset 0 */
	kIOQcomIpaFilterSpecExStride   = 173u, /* TLV 0x15: rule_id at byte offset 168! */
	kIOQcomIpaFilterSpecExRuleIdOff= 168u,

	/* QMI DPM / WDA endpoint & protocol enums. */
	kIOQcomIpaEpTypeEmbedded       = 4u,
	kIOQcomIpaEmbeddedIfaceId      = 1u,
	kIOQcomWdaLinkProtRawIp        = 2u,
	kIOQcomWdaAggrQmapV1           = 5u, /* 4B QMAP header, zero csum/RSC hazard */
	kIOQcomWdaAggrQmapV4           = 8u,
	kIOQcomWdaDefaultDlMaxPkts     = 16u,
	kIOQcomWdaDefaultDlMaxBytes    = 0x3800u, /* 14,336 B (fits 16 KiB page) */
};

/* Minimal zero-alloc LE QMI TLV writer for pure protocol tests + kernel use. */
struct IOQcomIpaTlvBuf {
	uint8_t *buf;
	uint32_t cap;
	uint32_t pos;
	bool     overflow;

	void init(uint8_t *b, uint32_t c)
	{
		buf = b; cap = c; pos = 0u; overflow = false;
	}

	bool putRaw(uint8_t tag, const void *data, uint16_t len)
	{
		if (overflow || !buf || (3u + (uint32_t)len) > (cap - pos)) {
			overflow = true;
			return false;
		}
		buf[pos] = tag;
		ioQcomIpaPutLe16(buf + pos + 1u, len);
		if (len > 0u && data) memcpy(buf + pos + 3u, data, len);
		pos += 3u + (uint32_t)len;
		return true;
	}

	bool putU8(uint8_t tag, uint8_t v)   { return putRaw(tag, &v, 1u); }

	bool putU32(uint8_t tag, uint32_t v)
	{
		uint8_t tmp[4];
		ioQcomIpaPutLe32(tmp, v);
		return putRaw(tag, tmp, 4u);
	}

	bool putU32Pair(uint8_t tag, uint32_t a, uint32_t b)
	{
		uint8_t tmp[8];
		ioQcomIpaPutLe32(tmp + 0, a);
		ioQcomIpaPutLe32(tmp + 4, b);
		return putRaw(tag, tmp, 8u);
	}

	bool putResult(uint16_t result = 0u, uint16_t error = 0u)
	{
		uint8_t tmp[4];
		ioQcomIpaPutLe16(tmp + 0, result);
		ioQcomIpaPutLe16(tmp + 2, error);
		return putRaw(0x02u, tmp, 4u);
	}
};

/* Find a QMI TLV by tag inside a TLV payload buffer (strict bounds checking). */
static inline bool
ioQcomIpaFindTlv(const uint8_t *tlv, uint32_t tlvLen, uint8_t wantedTag,
    const uint8_t **valOut, uint16_t *lenOut)
{
	if (!tlv && tlvLen > 0u) return false;
	uint32_t pos = 0u;
	while (pos + 3u <= tlvLen) {
		uint8_t  tag = tlv[pos];
		uint16_t len = ioQcomIpaGetLe16(tlv + pos + 1u);
		if ((uint32_t)len > (tlvLen - (pos + 3u))) return false;
		if (tag == wantedTag) {
			if (valOut) *valOut = tlv + pos + 3u;
			if (lenOut) *lenOut = len;
			return true;
		}
		pos += 3u + (uint32_t)len;
	}
	return false;
}

/* Parse standard QMI result TLV (0x02, 4 B). Returns true if TLV 0x02 present. */
static inline bool
ioQcomIpaParseResultTlv(const uint8_t *tlv, uint32_t tlvLen,
    uint16_t *resultOut, uint16_t *errorOut)
{
	const uint8_t *v = NULL;
	uint16_t len = 0u;
	if (!ioQcomIpaFindTlv(tlv, tlvLen, 0x02u, &v, &len) || len < 4u) return false;
	if (resultOut) *resultOut = ioQcomIpaGetLe16(v + 0u);
	if (errorOut)  *errorOut  = ioQcomIpaGetLe16(v + 2u);
	return true;
}

/*
 * Encode QMI_IPA_INIT_MODEM_DRIVER_REQ (0x0021) using LG G8X ipa_4_1_mem_part.
 * CRITICAL: Omit TLV 0x18 (is_ssr_bootup) on cold boot so MPSS loads uC FW!
 */
static inline uint32_t
ioQcomIpaEncodeInitModemDriverReq(uint8_t *out, uint32_t outCap,
    uint32_t smemRestrBytes, bool isSsrBootup)
{
	IOQcomIpaTlvBuf w;
	w.init(out, outCap);
	const uint32_t r = smemRestrBytes;

	w.putU32(0x10u, kIOQcomIpaPlatformMsmAndroid);
	w.putU32Pair(0x11u, r + kIOQcomIpaMemModemHdrOff,
	    r + kIOQcomIpaMemModemHdrOff + kIOQcomIpaMemModemHdrSize - 1u);
	w.putU32Pair(0x12u, r + kIOQcomIpaMemV4RtNhashOff, kIOQcomIpaModemRouteHi);
	w.putU32Pair(0x13u, r + kIOQcomIpaMemV6RtNhashOff, kIOQcomIpaModemRouteHi);
	w.putU32(0x14u, r + kIOQcomIpaMemV4FltNhashOff);
	w.putU32(0x15u, r + kIOQcomIpaMemV6FltNhashOff);
	w.putU32Pair(0x16u, r + kIOQcomIpaMemModemOff, kIOQcomIpaMemModemSize);
	w.putU32(0x17u, kIOQcomIpaEpApModemRx);
	if (isSsrBootup) {
		w.putU8(0x18u, 1u);
	}
	w.putU32Pair(0x19u, r + kIOQcomIpaMemModemProcCtxOff,
	    r + kIOQcomIpaMemModemProcCtxOff + kIOQcomIpaMemModemProcCtxSize - 1u);
	/* TLV 0x1A (zip_tbl_info) omitted on SM8150 v4.1 (modem_comp_decomp_size == 0). */
	w.putU32Pair(0x1bu, r + kIOQcomIpaMemV4RtHashOff, kIOQcomIpaModemRouteHi);
	w.putU32Pair(0x1cu, r + kIOQcomIpaMemV6RtHashOff, kIOQcomIpaModemRouteHi);
	w.putU32(0x1du, r + kIOQcomIpaMemV4FltHashOff);
	w.putU32(0x1eu, r + kIOQcomIpaMemV6FltHashOff);
	w.putU32(0x1fu, r + kIOQcomIpaMemStatsQuotaQ6Off);
	w.putU32(0x20u, kIOQcomIpaMemStatsQuotaQ6Size);
	w.putU32(0x21u, r + kIOQcomIpaMemStatsDropOff);
	w.putU32(0x22u, kIOQcomIpaMemStatsDropSize);

	return w.overflow ? 0u : w.pos;
}

/* Encode QMI_IPA_MASTER_DRIVER_INIT_COMPLETE_IND (0x0022). */
static inline uint32_t
ioQcomIpaEncodeInitCompleteInd(uint8_t *out, uint32_t outCap)
{
	IOQcomIpaTlvBuf w;
	w.init(out, outCap);
	w.putResult(0u, 0u);
	return w.overflow ? 0u : w.pos;
}

/* Encode QMI_DPM_OPEN_PORT_REQ (0x2F : 0x0020) for SM8150 Embedded {4, 1, rx=2, tx=11}. */
static inline uint32_t
ioQcomIpaEncodeDpmOpenPortReq(uint8_t *out, uint32_t outCap)
{
	uint8_t portList[17];
	portList[0] = 1u; /* count = 1 hardware data port */
	ioQcomIpaPutLe32(portList + 1u,  kIOQcomIpaEpTypeEmbedded);
	ioQcomIpaPutLe32(portList + 5u,  kIOQcomIpaEmbeddedIfaceId);
	ioQcomIpaPutLe32(portList + 9u,  kIOQcomIpaEpApModemTx); /* modem consumer (RX) pipe = 2 */
	ioQcomIpaPutLe32(portList + 13u, kIOQcomIpaEpApModemRx); /* modem producer (TX) pipe = 11 */

	IOQcomIpaTlvBuf w;
	w.init(out, outCap);
	w.putRaw(0x11u, portList, (uint16_t)sizeof(portList));
	return w.overflow ? 0u : w.pos;
}

/* Encode QMI_WDA_SET_DATA_FORMAT_REQ (0x1A : 0x0020) for SM8150 Raw IP + QMAP. */
static inline uint32_t
ioQcomIpaEncodeWdaSetDataFormatReq(uint8_t *out, uint32_t outCap,
    uint32_t aggrProto = kIOQcomWdaAggrQmapV1,
    uint32_t dlMaxPkts = kIOQcomWdaDefaultDlMaxPkts,
    uint32_t dlMaxBytes = kIOQcomWdaDefaultDlMaxBytes)
{
	IOQcomIpaTlvBuf w;
	w.init(out, outCap);
	w.putU32(0x11u, kIOQcomWdaLinkProtRawIp);
	w.putU32(0x12u, aggrProto);
	w.putU32(0x13u, aggrProto);
	w.putU32(0x15u, dlMaxPkts);
	w.putU32(0x16u, dlMaxBytes);
	w.putU32Pair(0x17u, kIOQcomIpaEpTypeEmbedded, kIOQcomIpaEmbeddedIfaceId);
	return w.overflow ? 0u : w.pos;
}

/* Stateful pure-logic handler for AP QMI IPA Server (0x31 : 0x0101). */
struct IOQcomIpaQmiServerState {
	bool     indWanted;
	bool     driverInitSentOk;
	bool     initCompleteIndSent;
	bool     modemInitComplete;
	uint32_t indClientNode;
	uint32_t indClientPort;
	uint32_t indRegCount;
	uint32_t filterInstallReqs;
	uint32_t filterRulesEchoed;
	uint32_t filterNotifReqs;
	uint32_t configReqs;
	uint32_t modemCmpltReqs;

	void reset(void) { memset(this, 0, sizeof(*this)); }

	bool shouldSendInitCompleteInd(void) const
	{
		return indWanted && driverInitSentOk && !initCompleteIndSent;
	}

	/*
	 * Handle one incoming MPSS -> AP request on QMI IPA Server (0x31:0x0101).
	 * Writes response TLVs to respOut and returns byte length (> 0 on success).
	 */
	uint32_t handleRequest(uint32_t srcNode, uint32_t srcPort, uint16_t msgId,
	    const uint8_t *reqTlv, uint32_t reqLen,
	    uint8_t *respOut, uint32_t respCap, bool *sendInitIndNowOut = NULL)
	{
		if (sendInitIndNowOut) *sendInitIndNowOut = false;
		IOQcomIpaTlvBuf w;
		w.init(respOut, respCap);

		if (msgId == kIOQcomIpaMsgIndReg) {
			indClientNode = srcNode;
			indClientPort = srcPort;
			indWanted = true;
			indRegCount++;
			w.putResult(0u, 0u);
			if (sendInitIndNowOut && shouldSendInitCompleteInd()) {
				*sendInitIndNowOut = true;
			}
			return w.overflow ? 0u : w.pos;
		}

		if (msgId == kIOQcomIpaMsgModemInitCmplt) {
			modemInitComplete = true;
			modemCmpltReqs++;
			w.putResult(0u, 0u);
			return w.overflow ? 0u : w.pos;
		}

		if (msgId == kIOQcomIpaMsgInstallFilterRule) {
			filterInstallReqs++;
			w.putResult(0u, 0u);

			/* Primary SM8150 path: TLV 0x15 (ipa_filter_spec_ex_type_v01, 173 B/rule,
			 * rule_id at exact byte offset 168) -> echo into RESP TLV 0x11. */
			const uint8_t *exVal = NULL;
			uint16_t exLen = 0u;
			if (ioQcomIpaFindTlv(reqTlv, reqLen, 0x15u, &exVal, &exLen) && exLen >= 1u) {
				uint32_t cnt = (uint32_t)exVal[0];
				uint32_t maxByLen = (uint32_t)(exLen - 1u) / kIOQcomIpaFilterSpecExStride;
				if (cnt > maxByLen) cnt = maxByLen;
				if (cnt > kIOQcomIpaMaxFilterRules) cnt = kIOQcomIpaMaxFilterRules;
				if (cnt > 0u) {
					uint32_t tlvBytes = 1u + cnt * 4u;
					if (w.overflow || !w.buf || (3u + tlvBytes) > (w.cap - w.pos)) {
						w.overflow = true;
						return 0u;
					}
					w.buf[w.pos] = 0x11u;
					ioQcomIpaPutLe16(w.buf + w.pos + 1u, (uint16_t)tlvBytes);
					w.buf[w.pos + 3u] = (uint8_t)cnt;
					for (uint32_t i = 0u; i < cnt; ++i) {
						const uint8_t *elem = exVal + 1u + i * kIOQcomIpaFilterSpecExStride;
						uint32_t ruleId = ioQcomIpaGetLe32(elem + kIOQcomIpaFilterSpecExRuleIdOff);
						ioQcomIpaPutLe32(w.buf + w.pos + 4u + i * 4u, ruleId);
					}
					w.pos += 3u + tlvBytes;
					filterRulesEchoed += cnt;
				}
			}

			/* Legacy path: TLV 0x10 (ipa_filter_spec_type_v01, 172 B/rule,
			 * filter_spec_identifier at byte offset 0) -> echo into RESP TLV 0x10. */
			const uint8_t *legVal = NULL;
			uint16_t legLen = 0u;
			if (ioQcomIpaFindTlv(reqTlv, reqLen, 0x10u, &legVal, &legLen) && legLen >= 1u) {
				uint32_t cnt = (uint32_t)legVal[0];
				uint32_t maxByLen = (uint32_t)(legLen - 1u) / kIOQcomIpaFilterSpecStride;
				if (cnt > maxByLen) cnt = maxByLen;
				if (cnt > kIOQcomIpaMaxFilterRules) cnt = kIOQcomIpaMaxFilterRules;
				if (cnt > 0u) {
					uint32_t tlvBytes = 1u + cnt * 8u;
					if (w.overflow || !w.buf || (3u + tlvBytes) > (w.cap - w.pos)) {
						w.overflow = true;
						return 0u;
					}
					w.buf[w.pos] = 0x10u;
					ioQcomIpaPutLe16(w.buf + w.pos + 1u, (uint16_t)tlvBytes);
					w.buf[w.pos + 3u] = (uint8_t)cnt;
					for (uint32_t i = 0u; i < cnt; ++i) {
						const uint8_t *elem = legVal + 1u + i * kIOQcomIpaFilterSpecStride;
						uint32_t specId = ioQcomIpaGetLe32(elem + 0u);
						ioQcomIpaPutLe32(w.buf + w.pos + 4u + i * 8u + 0u, specId);
						ioQcomIpaPutLe32(w.buf + w.pos + 4u + i * 8u + 4u, i + 1u);
					}
					w.pos += 3u + tlvBytes;
					filterRulesEchoed += cnt;
				}
			}
			return w.overflow ? 0u : w.pos;
		}

		if (msgId == kIOQcomIpaMsgFilterInstNotif) {
			filterNotifReqs++;
			w.putResult(0u, 0u);
			return w.overflow ? 0u : w.pos;
		}

		if (msgId == kIOQcomIpaMsgConfig) {
			configReqs++;
			w.putResult(0u, 0u);
			return w.overflow ? 0u : w.pos;
		}

		/* Safe default: acknowledge unknown IPA host notifications with SUCCESS. */
		w.putResult(0u, 0u);
		return w.overflow ? 0u : w.pos;
	}
};

#endif /* IOQCOM_IPA_PROTOCOL_H */
