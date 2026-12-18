/*
 * IOQcomBasebandIms.h - Pure-logic B6 VoLTE / IMS QMI shims & WDS 0x5561 DAD synthesizer.
 *
 * Host-testable with ASan/UBSan and mutation testing (zero kernel-only dependencies).
 * Implements the exact AP-side iOS 16 CommCenter ("Bambi" / SipStack) QMI bridge pieces:
 *   1. NAS 0x004D / 0x004E LTE VoPS (TLV 0x21) 0 -> 1 override on LTE camp (TLV 0x14/0x19)
 *   2. WDS 0x0020 StartNetworkInterface APN "ims" IPv4v6(3) -> IPv6(6) rewrite
 *   3. AUDIO (0xe1) msg 0x0033 ARI Call Event (event 0..8, call_type kVoIP=2) ok reply
 *   4. IMSRTP (0x28) service + session lifecycle responses & matching indications
 *      (strictly NO indication for link monitors 0x002A/0x002B!)
 *   5. WDS 0x5561 ("DAD complete") global IPv6 candidate extraction from WDS 0x002D
 *      (TLV 0x25/0x27/0x28 + TLV 0x2E P-CSCF IMS discriminator) + 17B deduplication
 */
#ifndef IOQCOM_BASEBAND_IMS_H
#define IOQCOM_BASEBAND_IMS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "IOQcomBasebandData.h"
#include "IOQcomBasebandQmux.h"

enum : uint32_t {
	kIOQcomImsSvcAudio              = 0xe1u,
	kIOQcomImsSvcRtp                = 0x28u,

	kIOQcomImsDmsGetVoiceNumber     = 0x0024u,
	kIOQcomImsDmsGetSerialNumbers   = 0x0025u,
	kIOQcomImsDmsImeiLen            = 15u,
	kIOQcomImsQmiErrNotProvisioned  = 0x0010u,

	kIOQcomImsNasGetSysInfo         = 0x004du,
	kIOQcomImsNasSysInfoInd         = 0x004eu,
	kIOQcomImsNasGetImsPref         = 0x0073u,
	kIOQcomImsNasImsPrefInd         = 0x0074u,

	kIOQcomImsWdsStartNetwork       = 0x0020u,
	kIOQcomImsWdsStopNetwork        = 0x0021u,
	kIOQcomImsWdsPktSvcStatus       = 0x0022u,
	kIOQcomImsWdsGetRuntimeSettings = 0x002du,
	kIOQcomImsWdsDadCompleteInd     = 0x5561u,

	kIOQcomImsAudioCallEvent        = 0x0033u,
	kIOQcomImsAudioMaxEvent         = 8u,
	kIOQcomImsAudioTypeVoip         = 2u,

	kIOQcomImsRtpInitialize         = 0x0020u,
	kIOQcomImsRtpUninitialize       = 0x0021u,
	kIOQcomImsRtpSessionInit        = 0x0022u,
	kIOQcomImsRtpSessionUninit      = 0x0023u,
	kIOQcomImsRtpSessionConfig      = 0x0024u,
	kIOQcomImsRtpSessionStart       = 0x0025u,
	kIOQcomImsRtpSessionStop        = 0x0026u,
	kIOQcomImsRtpConfigRtcpReports  = 0x0029u,
	kIOQcomImsRtpConfigRtpLinkMon   = 0x002au,
	kIOQcomImsRtpConfigRtcpLinkMon  = 0x002bu,
	kIOQcomImsRtpRegisterServices   = 0x0030u,
	kIOQcomImsRtpUninitializeAll    = 0x003du,

	kIOQcomImsDadMaxCandidates      = 7u,
	kIOQcomImsDadMaxIfAddrs         = 2u,
	kIOQcomImsDadDelayMs            = 1000u,
	kIOQcomImsDadRetryMax           = 5u,
	kIOQcomImsTripDelayMs           = 5u,
};

/*
 * 1) LTE VoPS override on modem -> host NAS 0x004D (resp) / 0x004E (ind):
 * When camped on LTE (TLV 0x14 or 0x19 present) and TLV 0x21 (LTE Voice Support, 1B) is 0,
 * rewrite TLV 0x21 in-place to 1 so CommCenter includes VoLTE voice in Bambi's IMS mask.
 * Returns true if a byte was flipped (0 -> 1).
 */
static inline bool
ioQcomBbImsRewriteNasVops(uint8_t *sdu, uint32_t sduLen)
{
	if (!sdu || !ioQcomDataSduValid(sdu, sduLen)) return false;
	const uint8_t ctl = sdu[0];
	const uint16_t msg = ioQcomQmuxRd16(sdu + 3);
	if (!((ctl == kIOQcomQmuxTypeIndication && msg == kIOQcomImsNasSysInfoInd) ||
	      (ctl == kIOQcomQmuxTypeResponse && msg == kIOQcomImsNasGetSysInfo))) {
		return false;
	}
	uint32_t dummy = 0u;
	if (!ioQcomDataFindTlv(sdu, sduLen, 0x14u, &dummy) &&
	    !ioQcomDataFindTlv(sdu, sduLen, 0x19u, &dummy)) {
		return false;
	}
	uint32_t vlen = 0u;
	const uint8_t *v = ioQcomDataFindTlv(sdu, sduLen, 0x21u, &vlen);
	if (!v || vlen != 1u || v[0] == 1u) return false;
	const uint32_t off = (uint32_t)(v - sdu);
	sdu[off] = 1u;
	return true;
}

/*
 * 1b) Enable SMS-over-IMS bit (0x02) on NAS 0x0074 (IMS_PREF_IND, TLV 0x01) /
 *     NAS 0x0073 (GET_IMS_PREF resp, TLV 0x10):
 * Each TLV is 9 bytes: [0] data_mode (non-zero, e.g. LTE), [1..8] uint64_t LE service_mask
 * (bit 0 = Voice/VoLTE, bit 1 = SMS-over-IP). When the modem already advertises Voice (0x01)
 * without SMS (0x02), CommCenter registers only "voice" and rejects incoming SIP MESSAGE
 * with 488 ("not registered for SMS") while failing MO SMS on VoLTE-only carriers (460-11).
 * Flipping bit 1 in-place (0x01 -> 0x03) only when Voice is already enabled lets CommCenter
 * register both voice + +g.3gpp.smsip with zero length change.
 */
static inline bool
ioQcomBbImsEnableSmsInNasPref(uint8_t *sdu, uint32_t sduLen, uint8_t *modeOut = nullptr)
{
	if (!sdu || !ioQcomDataSduValid(sdu, sduLen)) return false;
	const uint8_t ctl = sdu[0];
	const uint16_t msg = ioQcomQmuxRd16(sdu + 3);
	uint8_t tlvId = 0u;
	if (ctl == kIOQcomQmuxTypeIndication && msg == kIOQcomImsNasImsPrefInd) {
		tlvId = 0x01u;
	} else if (ctl == kIOQcomQmuxTypeResponse && msg == kIOQcomImsNasGetImsPref) {
		uint32_t rlen = 0u;
		const uint8_t *res = ioQcomDataFindTlv(sdu, sduLen, 0x02u, &rlen);
		if (!res || rlen != 4u || ioQcomQmuxRd16(res) != 0u) return false;
		tlvId = 0x10u;
	} else {
		return false;
	}
	uint32_t plen = 0u;
	const uint8_t *p = ioQcomDataFindTlv(sdu, sduLen, tlvId, &plen);
	if (!p || plen != 9u) return false;
	if (p[0] == 0u) return false;
	/* Only add SMS bit when modem already enabled VoLTE Voice (bit 0) and SMS (bit 1) is 0. */
	if ((p[1] & 0x01u) == 0u || (p[1] & 0x02u) != 0u) return false;
	const uint32_t off = (uint32_t)(p - sdu);
	sdu[off + 1u] = (uint8_t)(sdu[off + 1u] | 0x02u);
	if (modeOut) *modeOut = p[0];
	return true;
}

static inline bool
ioQcomBbImsIsApnIms(const uint8_t *sdu, uint32_t sduLen)
{
	uint32_t alen = 0u;
	const uint8_t *apn = ioQcomDataFindTlv(sdu, sduLen, 0x14u, &alen);
	if (!apn || alen != 3u) return false;
	return (apn[0] == 'i' || apn[0] == 'I') &&
	       (apn[1] == 'm' || apn[1] == 'M') &&
	       (apn[2] == 's' || apn[2] == 'S');
}

/*
 * 2) Outbound WDS 0x0020 StartNetworkInterface for APN "ims":
 * Rewrite IP family preference TLV 0x19 from IPv4v6 (3) to IPv6-only (6) so the IPv4
 * leg does not fail with 3GPP #51 and stall CommCenter's IMS bearer setup.
 * Returns true if TLV 0x19 was rewritten in-place.
 */
static inline bool
ioQcomBbImsPrepareWdsStart(uint8_t *sdu, uint32_t sduLen)
{
	if (!sdu || !ioQcomDataSduValid(sdu, sduLen)) return false;
	if (sdu[0] != kIOQcomQmuxTypeRequest ||
	    ioQcomQmuxRd16(sdu + 3) != kIOQcomImsWdsStartNetwork) {
		return false;
	}
	if (!ioQcomBbImsIsApnIms(sdu, sduLen)) return false;
	uint32_t flen = 0u;
	const uint8_t *fam = ioQcomDataFindTlv(sdu, sduLen, 0x19u, &flen);
	if (!fam || flen != 1u || fam[0] != 3u) return false;
	const uint32_t off = (uint32_t)(fam - sdu);
	sdu[off] = 6u;
	return true;
}

/*
 * 3) AUDIO (0xe1) msg 0x0033 ARI Call Event:
 * TLV 0x01 = { event (0..8), call_type (2=kVoIP, 9=kEmergency), session_id }.
 * Returns true iff the request should be answered with QMI_RESULT_SUCCESS (kVoIP only).
 */
static inline bool
ioQcomBbImsHandleAudio(const uint8_t *sdu, uint32_t sduLen,
    uint8_t *eventOut, uint8_t *sessionOut)
{
	if (!sdu || !ioQcomDataSduValid(sdu, sduLen)) return false;
	if (sdu[0] != kIOQcomQmuxTypeRequest ||
	    ioQcomQmuxRd16(sdu + 3) != kIOQcomImsAudioCallEvent) {
		return false;
	}
	uint32_t len = 0u;
	const uint8_t *v = ioQcomDataFindTlv(sdu, sduLen, 0x01u, &len);
	if (!v || len != 3u) return false;
	const uint8_t ev = v[0], callType = v[1], sess = v[2];
	if (ev > kIOQcomImsAudioMaxEvent || callType != kIOQcomImsAudioTypeVoip) {
		return false;
	}
	if (eventOut) *eventOut = ev;
	if (sessionOut) *sessionOut = sess;
	return true;
}

/*
 * 4) IMSRTP (0x28) service + session lifecycle responder:
 * Populates *qmiErrOut (0 = SUCCESS, 0x005e = NOT_SUPPORTED) and optional matching
 * indication TLVs in indTlvs (*sendIndOut = true when an indication must follow the response).
 * CRITICAL: 0x002A/0x002B link monitors MUST return response-only (*sendIndOut = false)!
 */
static inline void
ioQcomBbImsHandleRtp(const uint8_t *sdu, uint32_t sduLen,
    uint8_t *lastSessionInOut, uint16_t *qmiErrOut,
    uint8_t *indTlvs, uint32_t indCap, uint32_t *indLenOut, bool *sendIndOut)
{
	if (qmiErrOut) *qmiErrOut = kIOQcomQmuxErrNotSupported;
	if (indLenOut) *indLenOut = 0u;
	if (sendIndOut) *sendIndOut = false;
	if (!sdu || !ioQcomDataSduValid(sdu, sduLen)) return;

	const uint16_t msg = ioQcomQmuxRd16(sdu + 3);
	const bool isSession = (msg >= kIOQcomImsRtpSessionInit && msg <= kIOQcomImsRtpSessionStop);
	const bool isLink = (msg >= 0x0027u && msg <= 0x002fu);
	const bool ok = (msg == kIOQcomImsRtpInitialize ||
	                 msg == kIOQcomImsRtpUninitialize ||
	                 msg == kIOQcomImsRtpRegisterServices ||
	                 msg == kIOQcomImsRtpUninitializeAll ||
	                 isSession || isLink);
	if (qmiErrOut) *qmiErrOut = ok ? 0u : kIOQcomQmuxErrNotSupported;
	if (!ok || !indTlvs || !indLenOut || !sendIndOut) return;

	if (msg == kIOQcomImsRtpUninitializeAll) {
		/* Echo TLV 0x01 app_id (default 0xff) + TLV 0x02 u32 status=0 + TLV 0x10 u8 dropped=0. */
		uint8_t app = 0xffu;
		uint32_t len = 0u;
		const uint8_t *v = ioQcomDataFindTlv(sdu, sduLen, 0x01u, &len);
		if (v && len >= 1u) app = v[0];
		uint32_t w = 0u;
		uint8_t st[4] = { 0u, 0u, 0u, 0u };
		uint8_t dropped = 0u;
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x01u, &app, 1u);
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x02u, st, 4u);
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x10u, &dropped, 1u);
		*indLenOut = w;
		*sendIndOut = (w == 15u);
		return;
	}

	const bool needsInd = isSession || (msg == kIOQcomImsRtpConfigRtcpReports);
	if (!needsInd) return;

	uint32_t w = 0u;
	uint8_t st[4] = { 0u, 0u, 0u, 0u };
	w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x01u, st, 4u); /* status = IMSRTP_SUCCESS */

	uint32_t len = 0u;
	const uint8_t *v = nullptr;
	if (msg == kIOQcomImsRtpSessionInit) {
		uint8_t app = 0xffu;
		if ((v = ioQcomDataFindTlv(sdu, sduLen, 0x01u, &len)) && len == 1u) app = v[0];
		uint8_t sid = 1u;
		if (lastSessionInOut) {
			sid = (uint8_t)((*lastSessionInOut % 254u) + 1u);
			*lastSessionInOut = sid;
		}
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x02u, &app, 1u);
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x10u, &sid, 1u);
		if ((v = ioQcomDataFindTlv(sdu, sduLen, 0x18u, &len)) && len == 4u) {
			w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x11u, v, 4u); /* cookie */
		}
		*indLenOut = w;
		*sendIndOut = (w > 0u);
		return;
	}

	/* Session uninit / configure / start / stop / RTCP reports */
	if ((v = ioQcomDataFindTlv(sdu, sduLen, 0x01u, &len)) && len == 1u) {
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x02u, v, 1u);
	} else if (lastSessionInOut && *lastSessionInOut != 0u) {
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x02u, lastSessionInOut, 1u);
	}
	uint8_t appIn = 0x11u, appOut = 0x11u;
	if (msg == kIOQcomImsRtpSessionUninit) {
		appIn = 0x10u; appOut = 0x10u;
	} else if (msg == kIOQcomImsRtpSessionConfig) {
		appIn = 0x40u; appOut = 0x12u;
	} else if (msg == kIOQcomImsRtpConfigRtcpReports) {
		appIn = 0x12u; appOut = 0x10u;
	}
	if ((v = ioQcomDataFindTlv(sdu, sduLen, appIn, &len)) && len == 1u) {
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, appOut, v, 1u);
	}
	if (msg == kIOQcomImsRtpSessionConfig &&
	    (v = ioQcomDataFindTlv(sdu, sduLen, 0x23u, &len)) && len == 4u) {
		w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x11u, v, 4u); /* cookie */
	}
	*indLenOut = w;
	*sendIndOut = (w > 0u);
}

/*
 * 5) WDS 0x5561 ("DAD complete") global IPv6 candidate collector.
 */
static inline bool
ioQcomBbV6IsGlobal(const uint8_t addr[16])
{
	if (!addr) return false;
	bool allZero = true;
	for (uint32_t i = 0u; i < 16u; ++i) {
		if (addr[i] != 0u) { allZero = false; break; }
	}
	if (allZero) return false;
	/* Reject loopback ::1 */
	bool isLoop = (addr[15] == 1u);
	for (uint32_t i = 0u; i < 15u && isLoop; ++i) {
		if (addr[i] != 0u) isLoop = false;
	}
	if (isLoop) return false;
	/* Reject multicast ff00::/8 and link-local fe80::/10 */
	if (addr[0] == 0xffu) return false;
	if (addr[0] == 0xfeu && (addr[1] & 0xc0u) == 0x80u) return false;
	return true;
}

struct IOQcomBbDadState {
	uint8_t  cand[kIOQcomImsDadMaxCandidates][17];
	uint8_t  candCount;
	uint8_t  sent[kIOQcomImsDadMaxCandidates][17];
	uint8_t  sentCount;
	uint8_t  imsKind; /* 0 = no TLV 0x2e (fallback), 1 = internet (len<=1), 2 = IMS (len>1) */
	uint8_t  retries;
	bool     armed;
	bool     firstSent;
	uint32_t nextFireMs;
};

static inline void
ioQcomBbDadReset(IOQcomBbDadState *d)
{
	if (d) memset(d, 0, sizeof(*d));
}

static inline bool
ioQcomBbDadAddCand(IOQcomBbDadState *d, const uint8_t addr[16], uint8_t prefix)
{
	if (!d || !ioQcomBbV6IsGlobal(addr) || d->candCount >= kIOQcomImsDadMaxCandidates) return false;
	for (uint32_t i = 0u; i < d->candCount; ++i) {
		if (memcmp(d->cand[i], addr, 16u) == 0 && d->cand[i][16] == prefix) return false;
	}
	memcpy(d->cand[d->candCount], addr, 16u);
	d->cand[d->candCount][16] = prefix;
	d->candCount++;
	return true;
}

static inline bool
ioQcomBbDadWasSent(const IOQcomBbDadState *d, const uint8_t cand17[17])
{
	if (!d || !cand17) return false;
	for (uint32_t i = 0u; i < d->sentCount; ++i) {
		if (memcmp(d->sent[i], cand17, 17u) == 0) return true;
	}
	return false;
}

static inline void
ioQcomBbDadMarkSent(IOQcomBbDadState *d, const uint8_t cand17[17])
{
	if (!d || !cand17 || ioQcomBbDadWasSent(d, cand17)) return;
	if (d->sentCount < kIOQcomImsDadMaxCandidates) {
		memcpy(d->sent[d->sentCount++], cand17, 17u);
	}
}

/*
 * Parse a WDS 0x002D (GET_RUNTIME_SETTINGS) response for global IPv6 candidates
 * (TLV 0x25 = 16+1 prefix, TLV 0x27 / 0x28 = 16 or 17) and TLV 0x2E P-CSCF discriminator.
 * Returns true if this looks like an eligible IPv6 IMS context (imsKind != 1 && candCount > 0).
 */
static inline bool
ioQcomBbDadCapture2d(IOQcomBbDadState *d, const uint8_t *sdu, uint32_t sduLen)
{
	if (!d || !sdu || !ioQcomDataSduValid(sdu, sduLen)) return false;
	if (sdu[0] != kIOQcomQmuxTypeResponse ||
	    ioQcomQmuxRd16(sdu + 3) != kIOQcomImsWdsGetRuntimeSettings) {
		return false;
	}
	uint32_t rlen = 0u;
	const uint8_t *res = ioQcomDataFindTlv(sdu, sduLen, 0x02u, &rlen);
	if (!res || rlen != 4u || ioQcomQmuxRd16(res) != 0u) return false;

	uint32_t l25 = 0u, l27 = 0u, l28 = 0u, l2e = 0u;
	const uint8_t *v25 = ioQcomDataFindTlv(sdu, sduLen, 0x25u, &l25);
	const uint8_t *v27 = ioQcomDataFindTlv(sdu, sduLen, 0x27u, &l27);
	const uint8_t *v28 = ioQcomDataFindTlv(sdu, sduLen, 0x28u, &l28);
	const uint8_t *v2e = ioQcomDataFindTlv(sdu, sduLen, 0x2eu, &l2e);
	const uint8_t defPrefix = (v25 && l25 == 17u) ? v25[16] : 64u;

	d->imsKind = !v2e ? 0u : ((l2e > 1u) ? 2u : 1u);
	if (v25 && l25 == 17u) (void)ioQcomBbDadAddCand(d, v25, v25[16]);
	if (v27 && (l27 == 16u || l27 == 17u)) (void)ioQcomBbDadAddCand(d, v27, (l27 == 17u) ? v27[16] : defPrefix);
	if (v28 && (l28 == 16u || l28 == 17u)) (void)ioQcomBbDadAddCand(d, v28, (l28 == 17u) ? v28[16] : defPrefix);

	return (d->imsKind != 1u) && (d->candCount > 0u);
}

/* Build one QMUX WDS 0x5561 DAD complete indication carrying TLV 0x01 = 17-byte addr||prefix. */
static inline uint32_t
ioQcomBbDadBuildInd(uint8_t cid, uint16_t txn, const uint8_t cand17[17],
    uint8_t *out, uint32_t outCap)
{
	if (!cand17 || !out || outCap < kIOQcomQmuxHdrLen + kIOQcomQmuxSduHdrLen + 20u) return 0u;
	if (txn == 0u) txn = 1u;
	uint8_t tlv[20];
	tlv[0] = 0x01u;
	ioQcomQmuxWr16(tlv + 1, 17u);
	memcpy(tlv + 3, cand17, 17u);
	const uint32_t sduLen = kIOQcomQmuxSduHdrLen + 20u;
	const uint32_t frameLen = kIOQcomQmuxHdrLen + sduLen;
	out[0] = kIOQcomQmuxIfType;
	ioQcomQmuxWr16(out + 1, (uint16_t)(frameLen - 1u));
	out[3] = 0x80u; /* from modem */
	out[4] = kIOQcomQmuxSvcWds;
	out[5] = cid;
	out[6] = kIOQcomQmuxTypeIndication;
	ioQcomQmuxWr16(out + 7, txn);
	ioQcomQmuxWr16(out + 9, kIOQcomImsWdsDadCompleteInd);
	ioQcomQmuxWr16(out + 11, 20u);
	memcpy(out + 13, tlv, 20u);
	return frameLen;
}

/*
 * 6) DMS 0x0025 (GET_DEVICE_SERIAL_NUMBERS) missing-IMEI fallback:
 * On boards whose FTM/EFS IMEI is zeroed/unprovisioned, the modem omits TLV 0x11
 * from DMS 0x0025 responses, causing iOS CommCenter to keep DeviceID[0] in RegMasks
 * and never activate the IMS APN. When the modem already returns TLV 0x11, this is a
 * strict no-op (real IMEIs are always passed through verbatim). Otherwise appends
 * TLV 0x11 in RAM using fallbackImei (15 ASCII digits, e.g. board's FTM all-zero
 * placeholder) with zero disk/EFS writes, updating QMUX and SDU length headers.
 */
static inline uint32_t
ioQcomBbImsPatchDmsDeviceIds(uint8_t *frame, uint32_t frameLen, uint32_t frameCap,
    const char *fallbackImei)
{
	if (!frame || !fallbackImei) return frameLen;
	if (frameLen < kIOQcomQmuxHdrLen + kIOQcomQmuxSduHdrLen) return frameLen;
	if (frame[0] != kIOQcomQmuxIfType || frame[4] != kIOQcomQmuxSvcDms) return frameLen;

	uint8_t *sdu = frame + kIOQcomQmuxHdrLen;
	const uint32_t sduLen = frameLen - kIOQcomQmuxHdrLen;
	if (!ioQcomDataSduValid(sdu, sduLen)) return frameLen;
	if (sdu[0] != kIOQcomQmuxTypeResponse ||
	    ioQcomQmuxRd16(sdu + 3u) != kIOQcomImsDmsGetSerialNumbers) {
		return frameLen;
	}
	uint32_t rlen = 0u;
	const uint8_t *res = ioQcomDataFindTlv(sdu, sduLen, 0x02u, &rlen);
	if (!res || rlen != 4u || ioQcomQmuxRd16(res) != 0u) return frameLen;

	/* Never overwrite or duplicate an existing TLV 0x11 returned by the modem. */
	uint32_t ilen = 0u;
	if (ioQcomDataFindTlv(sdu, sduLen, 0x11u, &ilen) != nullptr) return frameLen;

	for (uint32_t i = 0u; i < kIOQcomImsDmsImeiLen; ++i) {
		if (fallbackImei[i] < '0' || fallbackImei[i] > '9') return frameLen;
	}
	if (fallbackImei[kIOQcomImsDmsImeiLen] != '\0') return frameLen;

	constexpr uint32_t kTlvBytes = 3u + kIOQcomImsDmsImeiLen;
	if (frameLen + kTlvBytes > frameCap || frameLen + kTlvBytes > 0xffffu) return frameLen;

	frame[frameLen] = 0x11u;
	ioQcomQmuxWr16(frame + frameLen + 1u, (uint16_t)kIOQcomImsDmsImeiLen);
	memcpy(frame + frameLen + 3u, fallbackImei, kIOQcomImsDmsImeiLen);

	const uint16_t oldTlvLen = ioQcomQmuxRd16(sdu + 5u);
	ioQcomQmuxWr16(sdu + 5u, (uint16_t)(oldTlvLen + kTlvBytes));
	const uint32_t newFrameLen = frameLen + kTlvBytes;
	ioQcomQmuxWr16(frame + 1u, (uint16_t)(newFrameLen - 1u));
	return newFrameLen;
}

/*
 * 7) DMS 0x0024 (GET_VOICE_NUMBER / CDMA MDN) empty-MDN normalization:
 * On USIM+CSIM cards (e.g. China Telecom 460-11) without a CDMA MDN, SM8150 returns
 * DMS 0x0024 SUCCESS with an empty TLV 0x01 (""), which iOS CommCenter drops without
 * marking QMICDMASettingsHandler ready ("CDMA phone number is present, but is empty;
 * dropping."), stalling PhoneNumberAvailable -> fMdn.has_value() -> SimFiles[0] ->
 * IMS PDN bringup. Conversely, QMI_ERR_NOT_PROVISIONED (0x0010) marks MDN read done
 * with an empty optional<PhoneNumber>, unblocking USIM-derived IMS registration.
 * When the modem returns a non-empty TLV 0x01, this is a strict no-op (pass-through).
 * Returns the updated QMUX frame length (20 on rewrite, frameLen on no-op).
 */
static inline uint32_t
ioQcomBbImsFixDmsVoiceNumber(uint8_t *frame, uint32_t frameLen, bool *rewroteOut = nullptr)
{
	if (rewroteOut) *rewroteOut = false;
	if (!frame || frameLen < kIOQcomQmuxHdrLen + kIOQcomQmuxSduHdrLen) return frameLen;
	if (frame[0] != kIOQcomQmuxIfType || frame[4] != kIOQcomQmuxSvcDms) return frameLen;

	uint8_t *sdu = frame + kIOQcomQmuxHdrLen;
	const uint32_t sduLen = frameLen - kIOQcomQmuxHdrLen;
	if (!ioQcomDataSduValid(sdu, sduLen)) return frameLen;
	if (sdu[0] != kIOQcomQmuxTypeResponse ||
	    ioQcomQmuxRd16(sdu + 3u) != kIOQcomImsDmsGetVoiceNumber) {
		return frameLen;
	}
	uint32_t rlen = 0u;
	const uint8_t *res = ioQcomDataFindTlv(sdu, sduLen, 0x02u, &rlen);
	if (!res || rlen != 4u) return frameLen;
	const uint16_t result = ioQcomQmuxRd16(res);
	const uint16_t err = ioQcomQmuxRd16(res + 2u);

	if (result == 0u) {
		/* Pass through any real non-empty voice number (TLV 0x01). */
		uint32_t vlen = 0u;
		const uint8_t *vn = ioQcomDataFindTlv(sdu, sduLen, 0x01u, &vlen);
		if (vn && vlen > 0u && vn[0] != '\0') return frameLen;
	} else if (err == kIOQcomImsQmiErrNotProvisioned) {
		return frameLen; /* already QMI_ERR_NOT_PROVISIONED */
	} else if (err != 37u) {
		return frameLen; /* leave unrelated errors untouched */
	}

	/* Rewrite payload to canonical 7-byte TLV 0x02 = { FAILURE(1), NOT_PROVISIONED(16) }. */
	constexpr uint32_t kResTlvLen = 7u;
	constexpr uint32_t kNewLen = kIOQcomQmuxHdrLen + kIOQcomQmuxSduHdrLen + kResTlvLen;
	if (kNewLen > frameLen) return frameLen;
	sdu[7] = 0x02u;
	ioQcomQmuxWr16(sdu + 8u, 4u);
	ioQcomQmuxWr16(sdu + 10u, 1u);
	ioQcomQmuxWr16(sdu + 12u, (uint16_t)kIOQcomImsQmiErrNotProvisioned);
	ioQcomQmuxWr16(sdu + 5u, (uint16_t)kResTlvLen);
	ioQcomQmuxWr16(frame + 1u, (uint16_t)(kNewLen - 1u));
	if (rewroteOut) *rewroteOut = true;
	return kNewLen;
}

#endif /* IOQCOM_BASEBAND_IMS_H */
