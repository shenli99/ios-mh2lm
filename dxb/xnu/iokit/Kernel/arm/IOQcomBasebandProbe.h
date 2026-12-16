/*
 * IOQcomBasebandProbe.h - Pure-logic B0 read-only QMI codec for SM8150 MPSS
 *
 * Strictly read-only, zero-RF baseband/SIM/PDC reconnaissance decoders and
 * request builders (no IOKit/XNU dependencies so host ASan/UBSan + mutation
 * tests compile this header directly).
 *
 * Covers:
 *   - DMS (service  2): GET_DEVICE_SERIAL_NUMBERS (0x0025)
 *   - NAS (service  3): GET_SERVING_SYSTEM        (0x0024)
 *   - UIM (service 11): GET_SLOT_STATUS           (0x0047),
 *                       GET_CARD_STATUS           (0x002f),
 *                       READ_TRANSPARENT          (0x0020) + EF_ICCID / EF_IMSI BCD
 *   - PDC (service 34): GET_SELECTED_CONFIG       (0x0022, SM8150 TLV 0x11 sub_id),
 *                       LIST_CONFIGS              (0x0024) + async IND decoders
 */

#ifndef IOQCOM_BASEBAND_PROBE_H
#define IOQCOM_BASEBAND_PROBE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "IOQcomQMI.h"

static constexpr uint32_t kIOQcomBbSvcDms = 2u;   /* 0x02 DMS */
static constexpr uint32_t kIOQcomBbSvcNas = 3u;   /* 0x03 NAS */
static constexpr uint32_t kIOQcomBbSvcUim = 11u;  /* 0x0b UIM */
static constexpr uint32_t kIOQcomBbSvcPdc = 36u;  /* 0x24 PDC (NOT 34=0x22 COEX!) */

static constexpr uint16_t kIOQcomDmsGetSerialNumbers = 0x0025u;
static constexpr uint16_t kIOQcomNasGetServingSystem = 0x0024u;
static constexpr uint16_t kIOQcomUimReadTransparent  = 0x0020u;
static constexpr uint16_t kIOQcomUimGetCardStatus    = 0x002fu;
static constexpr uint16_t kIOQcomUimGetSlotStatus    = 0x0047u;
static constexpr uint16_t kIOQcomPdcGetSelected      = 0x0022u;
static constexpr uint16_t kIOQcomPdcListConfigs      = 0x0024u;

static constexpr uint32_t kIOQcomPdcConfigTypeHw = 0u;
static constexpr uint32_t kIOQcomPdcConfigTypeSw = 1u;

struct IOQcomBbDmsSerials {
	bool     ok;
	uint16_t qmiErr;
	char     imei[24];
	char     meid[24];
	char     esn[24];
	char     svn[8];
};

struct IOQcomBbUimCardStatus {
	bool     ok;
	uint16_t qmiErr;
	uint16_t primaryGw;      /* (slot << 8) | app, or 0xffff if none */
	uint16_t secondaryGw;
	uint8_t  slotCount;
	uint8_t  presentMask;    /* bit i set if slot i has card_state == 1 (PRESENT) */
	uint8_t  cardState[4];   /* 0=absent, 1=present, 2=error */
	uint8_t  cardError[4];   /* 0=unknown, 1=power_down, 2=poll_err, 3=no_atr, 4=volt_mismatch, 6=removed */
	uint8_t  pinState[4];
	uint8_t  appCount[4];
	bool     hasUsimApp;
	uint8_t  usimSlot;       /* 0-based slot index */
	uint8_t  usimAppType;    /* 1=SIM, 2=USIM, 3=RUIM, 4=CSIM, 5=ISIM */
	uint8_t  usimAppState;   /* 2=detected, 3=pin1_req, 4=puk1_req, 5=perso, 7=ready */
	uint8_t  usimPersoState; /* 0=unknown, 1=in_progress, 2=ready, 3=code_req, 4=puk_req, 5=perm_blocked */
	uint8_t  usimPersoFeat;  /* 0=gw_network, ... */
	uint8_t  usimAid[16];
	uint8_t  usimAidLen;
};

struct IOQcomBbUimSlotStatus {
	bool     ok;
	uint16_t qmiErr;
	uint8_t  physicalSlots;
	uint8_t  physState[4];   /* 0=inactive, 1=active */
	uint8_t  cardState[4];   /* 0=absent, 1=present, 2=error */
	uint8_t  logicalSlot[4]; /* 1-based logical slot */
	uint8_t  iccidRaw[10];
	uint8_t  iccidRawLen;
};

struct IOQcomBbPdcSelected {
	bool     ok;
	uint16_t indErr;
	bool     hasActive;
	bool     hasPending;
	uint8_t  activeId[24];
	uint8_t  activeLen;
	uint8_t  pendingId[24];
	uint8_t  pendingLen;
};

struct IOQcomBbPdcList {
	bool     ok;
	uint16_t indErr;
	uint8_t  moreAvailable;
	uint8_t  count;
	uint8_t  firstId[24];
	uint8_t  firstLen;
};

struct IOQcomBbNasServing {
	bool     ok;
	uint16_t qmiErr;
	uint8_t  regState;   /* 0=not_reg, 1=reg, 2=searching, 3=denied, 4=unknown */
	uint8_t  csAttach;
	uint8_t  psAttach;
	uint8_t  selectedNet;
	uint8_t  radioIf;    /* first radio_if: 0=no_svc, 4=gsm, 5=umts, 8=lte */
};

static inline void
ioQcomBbSanitizeAscii(char *s)
{
	if (!s) return;
	for (size_t i = 0u; s[i] != '\0'; ++i) {
		unsigned char c = (unsigned char)s[i];
		if (c < 0x20u || c > 0x7eu) s[i] = '?';
	}
}

static inline void
ioQcomBbFormatHex(const uint8_t *src, uint32_t len, char *out, uint32_t cap)
{
	static const char kHex[17] = "0123456789abcdef";
	if (!out || cap == 0u) return;
	out[0] = '\0';
	if (!src || len == 0u) return;
	uint32_t pos = 0u;
	for (uint32_t i = 0u; i < len && (pos + 2u) < cap; ++i) {
		out[pos++] = kHex[(src[i] >> 4) & 0x0fu];
		out[pos++] = kHex[src[i] & 0x0fu];
	}
	out[pos] = '\0';
}

/* Format masked identifier (e.g. "898600...1234" or full when <= 8 chars) for safe telemetry. */
static inline void
ioQcomBbMaskId(const char *src, char *out, uint32_t cap)
{
	if (!out || cap == 0u) return;
	out[0] = '\0';
	if (!src || !src[0]) {
		if (cap >= 2u) { out[0] = '-'; out[1] = '\0'; }
		return;
	}
	size_t n = strlen(src);
	if (n <= 10u || cap < 14u) {
		size_t cp = (n < cap - 1u) ? n : (cap - 1u);
		memcpy(out, src, cp);
		out[cp] = '\0';
		return;
	}
	/* Keep first 6 (TAC/IIN/MCC+MNC) and last 4 digits. */
	memcpy(out, src, 6u);
	out[6] = '.';
	out[7] = '.';
	memcpy(out + 8u, src + (n - 4u), 4u);
	out[12] = '\0';
}

/* Decode DMS_GET_DEVICE_SERIAL_NUMBERS (0x0025) response TLVs. */
static inline bool
ioQcomBbDecodeDmsSerials(const uint8_t *tlv, uint32_t len, IOQcomBbDmsSerials *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!tlv || len == 0u) return false;

	IOQcomQmiTlvReader rd(tlv, len);
	uint16_t res = 1u, err = 0u;
	if (!rd.readResult(&res, &err)) return false;
	out->qmiErr = err;
	if (res != 0u) return false;

	(void)rd.readString(0x10u, out->esn,  (uint32_t)sizeof(out->esn));
	(void)rd.readString(0x11u, out->imei, (uint32_t)sizeof(out->imei));
	(void)rd.readString(0x12u, out->meid, (uint32_t)sizeof(out->meid));
	(void)rd.readString(0x13u, out->svn,  (uint32_t)sizeof(out->svn));
	ioQcomBbSanitizeAscii(out->esn);
	ioQcomBbSanitizeAscii(out->imei);
	ioQcomBbSanitizeAscii(out->meid);
	ioQcomBbSanitizeAscii(out->svn);
	out->ok = true;
	return true;
}

/* Decode UIM_GET_CARD_STATUS (0x002f) response TLVs. */
static inline bool
ioQcomBbDecodeUimCardStatus(const uint8_t *tlv, uint32_t len, IOQcomBbUimCardStatus *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	out->primaryGw   = 0xffffu;
	out->secondaryGw = 0xffffu;
	if (!tlv || len == 0u) return false;

	IOQcomQmiTlvReader rd(tlv, len);
	uint16_t res = 1u, err = 0u;
	if (!rd.readResult(&res, &err)) return false;
	out->qmiErr = err;
	if (res != 0u) return false;

	const uint8_t *st = NULL;
	uint16_t stLen = 0u;
	if (!rd.find(0x10u, &st, &stLen) || !st || stLen < 9u) return false;

	out->primaryGw   = (uint16_t)((uint16_t)st[0] | ((uint16_t)st[1] << 8));
	out->secondaryGw = (uint16_t)((uint16_t)st[4] | ((uint16_t)st[5] << 8));
	uint8_t slots = st[8];
	out->slotCount = slots;

	uint32_t at = 9u;
	for (uint8_t s = 0u; s < slots; ++s) {
		if ((uint32_t)stLen - at < 6u) return false;
		uint8_t cState = st[at];
		uint8_t pState = st[at + 1u];
		uint8_t cErr   = st[at + 4u];
		uint8_t apps   = st[at + 5u];
		if (s < 4u) {
			out->cardState[s] = cState;
			out->cardError[s] = cErr;
			out->pinState[s]  = pState;
			out->appCount[s]  = apps;
			if (cState == 1u) out->presentMask |= (uint8_t)(1u << s);
		}
		at += 6u;
		for (uint8_t a = 0u; a < apps; ++a) {
			/* Per QMI UIM app_info_v01:
			 * [0]=app_type, [1]=app_state, [2]=perso_state, [3]=perso_feature,
			 * [4]=perso_retries, [5]=perso_unblock_retries, [6]=aid_len,
			 * [7..7+aid_len-1]=aid, then 7 bytes (upin_replaces, pin1_state/retries/unblock,
			 * pin2_state/retries/unblock). Total = 14 + aid_len bytes. */
			if ((uint32_t)stLen - at < 14u) return false;
			uint8_t aidLen = st[at + 6u];
			if ((uint32_t)aidLen > (uint32_t)stLen - at - 14u) return false;
			uint8_t appType  = st[at];
			uint8_t appState = st[at + 1u];
			uint8_t pSt      = st[at + 2u];
			uint8_t pFeat    = st[at + 3u];
			if (cState == 1u && (!out->hasUsimApp || appType == 2u) &&
			    (appType == 1u || appType == 2u || appType == 3u || appType == 4u)) {
				if (!out->hasUsimApp || (out->usimAppType != 2u && appType == 2u)) {
					out->hasUsimApp     = true;
					out->usimSlot       = s;
					out->usimAppType    = appType;
					out->usimAppState   = appState;
					out->usimPersoState = pSt;
					out->usimPersoFeat  = pFeat;
					uint8_t cp = (aidLen <= 16u) ? aidLen : 16u;
					if (cp > 0u) memcpy(out->usimAid, st + at + 7u, cp);
					out->usimAidLen = cp;
				}
			}
			at += 14u + (uint32_t)aidLen;
		}
	}

	out->ok = true;
	return true;
}

/* Decode UIM_GET_SLOT_STATUS (0x0047) response TLVs. */
static inline bool
ioQcomBbDecodeUimSlotStatus(const uint8_t *tlv, uint32_t len, IOQcomBbUimSlotStatus *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!tlv || len == 0u) return false;

	IOQcomQmiTlvReader rd(tlv, len);
	uint16_t res = 1u, err = 0u;
	if (!rd.readResult(&res, &err)) return false;
	out->qmiErr = err;
	if (res != 0u) return false;

	const uint8_t *st = NULL;
	uint16_t stLen = 0u;
	if (!rd.find(0x10u, &st, &stLen) || !st || stLen < 1u) return false;

	uint8_t cnt = st[0];
	out->physicalSlots = cnt;
	uint32_t at = 1u;
	for (uint8_t i = 0u; i < cnt; ++i) {
		/* Per QMI UIM physical_slot_status_type_v01:
		 * [0..3]=physical_card_status(u32), [4..7]=physical_slot_status(u32),
		 * [8]=logical_slot(u8), [9]=iccid_len(u8), [10..]=iccid[iccid_len]. */
		if ((uint32_t)stLen - at < 10u) return false;
		uint32_t cardSt = (uint32_t)st[at] | ((uint32_t)st[at + 1u] << 8) |
		    ((uint32_t)st[at + 2u] << 16) | ((uint32_t)st[at + 3u] << 24);
		uint32_t slotSt = (uint32_t)st[at + 4u] | ((uint32_t)st[at + 5u] << 8) |
		    ((uint32_t)st[at + 6u] << 16) | ((uint32_t)st[at + 7u] << 24);
		uint8_t logical = st[at + 8u];
		uint8_t iccLen  = st[at + 9u];
		if ((uint32_t)iccLen > (uint32_t)stLen - at - 10u) return false;
		if (i < 4u) {
			out->cardState[i]   = (uint8_t)(cardSt & 0xffu);
			out->physState[i]   = (uint8_t)(slotSt & 0xffu);
			out->logicalSlot[i] = logical;
		}
		if (out->iccidRawLen == 0u && iccLen > 0u && iccLen <= 10u) {
			memcpy(out->iccidRaw, st + at + 10u, iccLen);
			out->iccidRawLen = iccLen;
		}
		at += 10u + (uint32_t)iccLen;
	}

	out->ok = true;
	return true;
}

/* Build UIM_READ_TRANSPARENT (0x0020) request TLV payload. */
static inline uint32_t
ioQcomBbBuildUimReadTransparentReq(uint8_t sessionType,
    const uint8_t *aid, uint8_t aidLen,
    uint16_t fileId, const uint8_t *path, uint8_t pathLen,
    uint8_t *dst, uint32_t cap)
{
	if (!dst || cap < 32u || aidLen > 16u || pathLen > 8u) return 0u;
	if (aidLen > 0u && !aid) return 0u;
	if (pathLen > 0u && !path) return 0u;

	IOQcomQmiTlvWriter w(dst, cap);
	uint8_t sess[18];
	sess[0] = sessionType;
	sess[1] = aidLen;
	if (aidLen > 0u) memcpy(sess + 2u, aid, aidLen);
	if (!w.putBytes(0x01u, sess, (uint16_t)(2u + aidLen))) return 0u;

	uint8_t fid[11];
	fid[0] = (uint8_t)(fileId & 0xffu);
	fid[1] = (uint8_t)((fileId >> 8) & 0xffu);
	fid[2] = pathLen;
	if (pathLen > 0u) memcpy(fid + 3u, path, pathLen);
	if (!w.putBytes(0x02u, fid, (uint16_t)(3u + pathLen))) return 0u;

	uint8_t rdParam[4] = { 0u, 0u, 0u, 0u }; /* offset=0, length=0 (whole EF) */
	if (!w.putBytes(0x03u, rdParam, 4u)) return 0u;

	return w.length();
}

/* Decode UIM_READ_TRANSPARENT (0x0020) response TLV 0x11 read content. */
static inline bool
ioQcomBbDecodeUimReadContent(const uint8_t *tlv, uint32_t len,
    uint8_t *out, uint32_t cap, uint32_t *outLen, uint16_t *qmiErrOut)
{
	if (outLen) *outLen = 0u;
	if (qmiErrOut) *qmiErrOut = 0u;
	if (!tlv || len == 0u || !out || cap == 0u) return false;

	IOQcomQmiTlvReader rd(tlv, len);
	uint16_t res = 1u, err = 0u;
	if (!rd.readResult(&res, &err)) return false;
	if (qmiErrOut) *qmiErrOut = err;
	if (res != 0u) return false;

	const uint8_t *val = NULL;
	uint16_t vlen = 0u;
	if (!rd.find(0x11u, &val, &vlen) || !val || vlen < 2u) return false;
	uint16_t dataLen = (uint16_t)((uint16_t)val[0] | ((uint16_t)val[1] << 8));
	if (dataLen == 0u || (uint32_t)dataLen != (uint32_t)(vlen - 2u) || dataLen > cap) return false;
	memcpy(out, val + 2u, dataLen);
	if (outLen) *outLen = dataLen;
	return true;
}

/* Decode EF_ICCID (0x2FE2, swapped BCD nibbles, F-padded) into ASCII digit string. */
static inline bool
ioQcomBbDecodeIccidBcd(const uint8_t *ef, uint32_t efLen, char *out, uint32_t cap)
{
	if (!out || cap < 2u) return false;
	out[0] = '\0';
	if (!ef || efLen < 6u || efLen > 10u) return false;
	uint32_t pos = 0u;
	for (uint32_t i = 0u; i < efLen; ++i) {
		uint8_t lo = ef[i] & 0x0fu;
		uint8_t hi = (ef[i] >> 4) & 0x0fu;
		if (lo <= 9u) {
			if (pos + 1u >= cap) break;
			out[pos++] = (char)('0' + lo);
		} else if (lo != 0x0fu) {
			return false;
		}
		if (hi <= 9u) {
			if (pos + 1u >= cap) break;
			out[pos++] = (char)('0' + hi);
		} else if (hi != 0x0fu) {
			return false;
		}
	}
	out[pos] = '\0';
	return pos >= 12u;
}

/* Decode EF_IMSI (0x6F07: byte 0 = length, byte 1 low nibble = parity -> skip!,
 * then high nibble of byte 1 followed by lo/hi pairs) into ASCII IMSI + 5-digit MCC/MNC. */
static inline bool
ioQcomBbDecodeImsiBcd(const uint8_t *ef, uint32_t efLen,
    char *imsiOut, uint32_t imsiCap, char *mccMncOut, uint32_t mccMncCap)
{
	if (imsiOut && imsiCap > 0u) imsiOut[0] = '\0';
	if (mccMncOut && mccMncCap > 0u) mccMncOut[0] = '\0';
	if (!ef || efLen < 2u || ef[0] == 0u || ef[0] > 8u || efLen < (uint32_t)(1u + ef[0])) return false;

	char digits[20];
	uint32_t count = 0u;
	for (uint32_t i = 1u; i <= ef[0]; ++i) {
		uint8_t lo = ef[i] & 0x0fu;
		uint8_t hi = (ef[i] >> 4) & 0x0fu;
		if (i > 1u) {
			if (lo <= 9u && count < 15u) digits[count++] = (char)('0' + lo);
			else if (lo != 0x0fu) return false;
		}
		if (hi <= 9u && count < 15u) digits[count++] = (char)('0' + hi);
		else if (hi != 0x0fu) return false;
	}
	digits[count] = '\0';
	if (count < 14u) return false;

	if (imsiOut && imsiCap > 0u) {
		uint32_t cp = (count < imsiCap - 1u) ? count : (imsiCap - 1u);
		memcpy(imsiOut, digits, cp);
		imsiOut[cp] = '\0';
	}
	if (mccMncOut && mccMncCap >= 6u) {
		memcpy(mccMncOut, digits, 5u);
		mccMncOut[5] = '\0';
	}
	return true;
}

/* Build PDC_GET_SELECTED_CONFIG (0x0022) request TLV (with SM8150 TLV 0x11 sub_id!). */
static inline uint32_t
ioQcomBbBuildPdcGetSelectedReq(uint32_t configType, uint32_t token, uint32_t subId,
    uint8_t *dst, uint32_t cap)
{
	if (!dst || cap < 24u) return 0u;
	IOQcomQmiTlvWriter w(dst, cap);
	if (!w.putU32(0x01u, configType)) return 0u;
	if (!w.putU32(0x10u, token)) return 0u;
	if (!w.putU32(0x11u, subId)) return 0u;
	return w.length();
}

/* Decode PDC_GET_SELECTED_CONFIG_IND (0x0022) indication TLVs. */
static inline bool
ioQcomBbDecodePdcSelectedInd(const uint8_t *tlv, uint32_t len, IOQcomBbPdcSelected *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!tlv || len == 0u) return false;

	IOQcomQmiTlvReader rd(tlv, len);
	uint16_t indErr = 0u;
	if (!rd.readU16(0x01u, &indErr)) return false;
	out->indErr = indErr;

	const uint8_t *val = NULL;
	uint16_t vlen = 0u;
	if (rd.find(0x11u, &val, &vlen) && val && vlen >= 1u) {
		uint8_t idLen = val[0];
		if (idLen > 0u && (uint32_t)idLen <= (uint32_t)(vlen - 1u)) {
			uint8_t cp = (idLen <= 24u) ? idLen : 24u;
			memcpy(out->activeId, val + 1u, cp);
			out->activeLen = cp;
			out->hasActive = true;
		}
	}
	if (rd.find(0x12u, &val, &vlen) && val && vlen >= 1u) {
		uint8_t idLen = val[0];
		if (idLen > 0u && (uint32_t)idLen <= (uint32_t)(vlen - 1u)) {
			uint8_t cp = (idLen <= 24u) ? idLen : 24u;
			memcpy(out->pendingId, val + 1u, cp);
			out->pendingLen = cp;
			out->hasPending = true;
		}
	}
	out->ok = true;
	return true;
}

/* Build PDC_LIST_CONFIGS (0x0024) request TLV. */
static inline uint32_t
ioQcomBbBuildPdcListReq(uint32_t token, uint32_t listLen, uint32_t configType,
    uint8_t *dst, uint32_t cap)
{
	if (!dst || cap < 24u) return 0u;
	IOQcomQmiTlvWriter w(dst, cap);
	if (!w.putU32(0x10u, token)) return 0u;
	if (!w.putU32(0x11u, listLen)) return 0u;
	if (!w.putU32(0x12u, configType)) return 0u;
	return w.length();
}

/* Decode PDC_LIST_CONFIGS_IND (0x0024) indication TLVs. */
static inline bool
ioQcomBbDecodePdcListInd(const uint8_t *tlv, uint32_t len, IOQcomBbPdcList *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!tlv || len == 0u) return false;

	IOQcomQmiTlvReader rd(tlv, len);
	uint16_t indErr = 0u;
	if (!rd.readU16(0x01u, &indErr)) return false;
	out->indErr = indErr;
	(void)rd.readU8(0x11u, &out->moreAvailable);

	const uint8_t *val = NULL;
	uint16_t vlen = 0u;
	if (rd.find(0x12u, &val, &vlen) && val && vlen >= 1u) {
		uint8_t cnt = val[0];
		uint32_t at = 1u;
		uint8_t parsed = 0u;
		for (uint8_t i = 0u; i < cnt; ++i) {
			/* Each entry: u32 config_type + u8 id_len + id[id_len]. */
			if ((uint32_t)vlen - at < 5u) break;
			uint8_t idLen = val[at + 4u];
			if ((uint32_t)idLen > (uint32_t)vlen - at - 5u) break;
			if (parsed == 0u && idLen > 0u) {
				uint8_t cp = (idLen <= 24u) ? idLen : 24u;
				memcpy(out->firstId, val + at + 5u, cp);
				out->firstLen = cp;
			}
			at += 5u + (uint32_t)idLen;
			parsed++;
		}
		out->count = parsed;
	}
	out->ok = true;
	return true;
}

/* Decode NAS_GET_SERVING_SYSTEM (0x0024) response TLVs. */
static inline bool
ioQcomBbDecodeNasServingSystem(const uint8_t *tlv, uint32_t len, IOQcomBbNasServing *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!tlv || len == 0u) return false;

	IOQcomQmiTlvReader rd(tlv, len);
	uint16_t res = 1u, err = 0u;
	if (!rd.readResult(&res, &err)) return false;
	out->qmiErr = err;
	if (res != 0u) return false;

	const uint8_t *ss = NULL;
	uint16_t ssLen = 0u;
	if (!rd.find(0x01u, &ss, &ssLen) || !ss || ssLen < 5u) return false;

	out->regState    = ss[0];
	out->csAttach    = ss[1];
	out->psAttach    = ss[2];
	out->selectedNet = ss[3];
	uint8_t rifCnt   = ss[4];
	out->radioIf     = (rifCnt > 0u && ssLen >= 6u) ? ss[5] : 0u;
	out->ok = true;
	return true;
}

#endif /* IOQCOM_BASEBAND_PROBE_H */
