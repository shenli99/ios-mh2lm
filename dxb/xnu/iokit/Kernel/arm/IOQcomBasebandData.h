/*
 * IOQcomBasebandData.h - Pure-logic Apple BSP (0xe2), RFS (0x2c), local QMI shims
 * (PDC 0x27, UIM 0x6e, NAS/WDS 0x555b, WDS 0x28 profile 255), UIM EF_ICCID/EF_IMSI
 * snooper, and SM8150 Embedded IPA {4, 1} endpoint rewrite.
 *
 * Zero IOKit/XNU dependencies; zero >= 256 B stack arrays.
 */
#ifndef IOQCOM_BASEBAND_DATA_H
#define IOQCOM_BASEBAND_DATA_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "IOQcomBasebandQmux.h"
#include "IOQcomBasebandSahara.h"

enum : uint32_t {
	kIOQcomQmuxSvcWds = 0x01u,
	kIOQcomQmuxSvcDms = 0x02u,
	kIOQcomQmuxSvcQos = 0x04u,
	kIOQcomQmuxSvcUim = 0x0bu,
	kIOQcomQmuxSvcWda = 0x1au,
	kIOQcomQmuxSvcPdc = 0x24u,
	kIOQcomQmuxSvcDpm = 0x2fu,

	kIOQcomWdsStartNetwork        = 0x0020u,
	kIOQcomWdsStopNetwork         = 0x0021u,
	kIOQcomWdsPacketSvcStatus     = 0x0022u,
	kIOQcomWdsModifyProfile       = 0x0028u,
	kIOQcomWdsBindMuxDataPort     = 0x00a2u,
	kIOQcomQosBindDataPort        = 0x002bu,
	kIOQcomWdaSetDataFormat       = 0x0020u,
	kIOQcomWdaGetDataFormat       = 0x0021u,
	kIOQcomQmuxUimReadTransparent = 0x0020u,
	kIOQcomUimMapProvSession      = 0x006eu,
	kIOQcomPdcActivateConfig      = 0x0027u,
	kIOQcomVendorReporting        = 0x555bu,

	/* SM8150 integrated IPA embedded endpoint {type=4 (EMBEDDED), iface=1}. */
	kIOQcomEpEmbedded           = 4u,
	kIOQcomEpEmbeddedIface      = 1u,

	/* Apple BSP (0xe2) message IDs & activation constants. */
	kIOQcomBspSendFile          = 0xa000u,
	kIOQcomBspFileStatusInd     = 0xa001u,
	kIOQcomBspChipInfo          = 0xb001u,
	kIOQcomBspActivationReg     = 0xb00cu,
	kIOQcomBspSetConfig         = 0xe00du,

	kIOQcomBspStateActivated    = 0u,
	kIOQcomBspProvisionedLegacy = 2u,
	kIOQcomBspCardProvisioned   = 3u,
	kIOQcomBspSlotAccepted      = 1u,
	kIOQcomBspActModeDisabled   = 1u, /* iOS 16 data gate prerequisite! */
	kIOQcomBbIccidBytes         = 10u,
	kIOQcomBbImsiBytes          = 8u,

	/* Apple RFS (0x2c) message IDs (9s watchdog guard). */
	kIOQcomRfsSync              = 0x0020u,
	kIOQcomRfsEnableInds        = 0x0800u,
	kIOQcomRfsNothingToSync     = 0x1fu,

	kIOQcomEfIccid              = 0x2fe2u,
	kIOQcomEfImsi               = 0x6f07u,
};

static inline uint32_t
ioQcomDataRd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
ioQcomDataWr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t
ioQcomDataPutTlv(uint8_t *p, uint32_t room, uint32_t type, const uint8_t *val, uint32_t len)
{
	if (!p || room < 3u + len) return 0u;
	p[0] = (uint8_t)type;
	ioQcomQmuxWr16(p + 1, len);
	if (val && len > 0u) memcpy(p + 3, val, len);
	return 3u + len;
}

static inline uint32_t
ioQcomDataPutEndpointTlv(uint8_t *p, uint32_t room, uint32_t type, uint32_t epType, uint32_t epIface)
{
	uint8_t b[8];
	ioQcomDataWr32(b + 0, epType);
	ioQcomDataWr32(b + 4, epIface);
	return ioQcomDataPutTlv(p, room, type, b, 8u);
}

static inline bool
ioQcomDataSduValid(const uint8_t *sdu, uint32_t n)
{
	if (!sdu || n < kIOQcomQmuxSduHdrLen) return false;
	const uint32_t end = kIOQcomQmuxSduHdrLen + (uint32_t)ioQcomQmuxRd16(sdu + 5);
	if (end > n) return false;
	for (uint32_t at = kIOQcomQmuxSduHdrLen; at < end;) {
		if (end - at < 3u) return false;
		const uint32_t l = ioQcomQmuxRd16(sdu + at + 1);
		if (3u + l > end - at) return false;
		at += 3u + l;
	}
	return true;
}

static inline const uint8_t *
ioQcomDataFindTlv(const uint8_t *sdu, uint32_t n, uint32_t type, uint32_t *lenOut)
{
	if (!ioQcomDataSduValid(sdu, n)) return nullptr;
	const uint32_t end = kIOQcomQmuxSduHdrLen + (uint32_t)ioQcomQmuxRd16(sdu + 5);
	for (uint32_t at = kIOQcomQmuxSduHdrLen; at < end;) {
		const uint32_t l = ioQcomQmuxRd16(sdu + at + 1);
		if (sdu[at] == type) {
			if (lenOut) *lenOut = l;
			return sdu + at + 3;
		}
		at += 3u + l;
	}
	return nullptr;
}

static inline uint32_t
ioQcomDataRespError(const uint8_t *sdu, uint32_t n)
{
	uint32_t len = 0u;
	const uint8_t *r = ioQcomDataFindTlv(sdu, n, 0x02u, &len);
	if (!r || len < 4u) return 0xffffu;
	return ioQcomQmuxRd16(r) ? ioQcomQmuxRd16(r + 2) : 0u;
}

/*
 * Build BSP 0xb00c ActivationState indication TLVs:
 *   0x01=0 (kActivated), 0x4f=2 (kProvisioned), 0x50=3 (slot1 kProvisioned),
 *   0x56=1 & 0x57=1 (slots accepted), 0x15=1 (ActivationMode=kDisabled),
 *   plus optional 0x42 ICCID (10B BCD reading order) and 0x43 IMSI (8B BCD reading order).
 */
static inline uint32_t
ioQcomBspBuildActivationTlvs(uint8_t *tlvs, uint32_t room,
    const uint8_t *iccid1, const uint8_t *imsi1)
{
	const uint8_t state   = (uint8_t)kIOQcomBspStateActivated;
	const uint8_t prov    = (uint8_t)kIOQcomBspProvisionedLegacy;
	const uint8_t cprov   = (uint8_t)kIOQcomBspCardProvisioned;
	const uint8_t acc     = (uint8_t)kIOQcomBspSlotAccepted;
	const uint8_t actMode = (uint8_t)kIOQcomBspActModeDisabled;
	const uint32_t need = 24u + (iccid1 ? (3u + kIOQcomBbIccidBytes) : 0u) +
	    ((iccid1 && imsi1) ? (3u + kIOQcomBbImsiBytes) : 0u);
	if (!tlvs || room < need) return 0u;

	uint32_t w = 0u;
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x01u, &state,   1u);
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x4fu, &prov,    1u);
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x50u, &cprov,   1u);
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x56u, &acc,     1u);
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x57u, &acc,     1u);
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x15u, &actMode, 1u);
	if (iccid1) {
		w += ioQcomDataPutTlv(tlvs + w, room - w, 0x42u, iccid1, kIOQcomBbIccidBytes);
	}
	if (iccid1 && imsi1) {
		w += ioQcomDataPutTlv(tlvs + w, room - w, 0x43u, imsi1, kIOQcomBbImsiBytes);
	}
	return w;
}

static inline uint32_t
ioQcomBspBuildChipInfoTlvs(uint32_t chipId, uint32_t serial, uint8_t *tlvs, uint32_t room)
{
	uint8_t v[8];
	ioQcomDataWr32(v + 0, chipId);
	ioQcomDataWr32(v + 4, serial);
	return ioQcomDataPutTlv(tlvs, room, 0x01u, v, 8u);
}

struct IOQcomBspFileSeg {
	uint16_t type;
	uint16_t segment;
	uint16_t count;
	uint32_t bytes;
};

static inline bool
ioQcomBspParseFileSeg(const uint8_t *sdu, uint32_t n, IOQcomBspFileSeg *out)
{
	if (!out || !ioQcomDataSduValid(sdu, n) || sdu[0] != kIOQcomQmuxTypeRequest ||
	    ioQcomQmuxRd16(sdu + 3) != kIOQcomBspSendFile) {
		return false;
	}
	uint32_t len = 0u;
	const uint8_t *v = ioQcomDataFindTlv(sdu, n, 0x01u, &len);
	if (!v || len < 6u) return false;
	out->type    = ioQcomQmuxRd16(v + 0);
	out->segment = ioQcomQmuxRd16(v + 2);
	out->count   = ioQcomQmuxRd16(v + 4);
	out->bytes   = len - 6u;
	return (out->count > 0u && out->segment < out->count);
}

static inline uint32_t
ioQcomBspBuildFileSegAnswerTlvs(const IOQcomBspFileSeg *seg, uint8_t *tlvs, uint32_t room)
{
	if (!seg) return 0u;
	uint8_t next[2];
	ioQcomQmuxWr16(next, (uint32_t)seg->segment + 1u);
	return ioQcomDataPutTlv(tlvs, room, 0x40u, next, 2u);
}

static inline uint32_t
ioQcomBspBuildFileDoneIndTlvs(const IOQcomBspFileSeg *seg, uint8_t *tlvs, uint32_t room)
{
	if (!seg || !tlvs || room < 9u) return 0u;
	const uint8_t st[2] = { (uint8_t)seg->type, 0u };
	const uint8_t sub = 1u;
	uint32_t w = ioQcomDataPutTlv(tlvs, room, 0x01u, st, 2u);
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x10u, &sub, 1u);
	return w;
}

/* Apple RFS (0x2c) 0x0020 Sync -> QMI_ERR_NO_EFFECT + TLV 0x11 = u32(0x1f). */
static inline uint32_t
ioQcomRfsBuildNothingToSyncTlvs(uint8_t *tlvs, uint32_t room)
{
	uint8_t v[4];
	ioQcomDataWr32(v, kIOQcomRfsNothingToSync);
	return ioQcomDataPutTlv(tlvs, room, 0x11u, v, 4u);
}

/* PDC 0x0027 ActivateConfig refresh indication: TLV 0x01=u16(0) + optional echoed TLV 0x10 token. */
static inline uint32_t
ioQcomPdcBuildRefreshIndTlvs(const uint8_t *reqSdu, uint32_t reqLen, uint8_t *tlvs, uint32_t room)
{
	uint8_t errZero[2] = { 0u, 0u };
	uint32_t w = ioQcomDataPutTlv(tlvs, room, 0x01u, errZero, 2u);
	if (w == 0u) return 0u;
	uint32_t tokLen = 0u;
	const uint8_t *tok = ioQcomDataFindTlv(reqSdu, reqLen, 0x10u, &tokLen);
	if (tok && tokLen > 0u && room - w >= 3u + tokLen) {
		w += ioQcomDataPutTlv(tlvs + w, room - w, 0x10u, tok, tokLen);
	}
	return w;
}

/* Detect WDS ModifyProfileSettings (0x0028) targeting profile index 255 (TLV 0x01: {type, 255}). */
static inline bool
ioQcomWdsIsProfile255Modify(uint32_t service, const uint8_t *sdu, uint32_t n)
{
	if (service != kIOQcomQmuxSvcWds || !ioQcomDataSduValid(sdu, n) ||
	    sdu[0] != kIOQcomQmuxTypeRequest || ioQcomQmuxRd16(sdu + 3) != kIOQcomWdsModifyProfile) {
		return false;
	}
	uint32_t len = 0u;
	const uint8_t *v = ioQcomDataFindTlv(sdu, n, 0x01u, &len);
	return (v != nullptr && len >= 2u && v[1] == 255u);
}

/* Detect Apple vendor reporting (0x555b on NAS/WDS). */
static inline bool
ioQcomBbIsVendorReporting(uint32_t service, const uint8_t *sdu, uint32_t n)
{
	return (service == kIOQcomQmuxSvcNas || service == kIOQcomQmuxSvcWds) &&
	       ioQcomDataSduValid(sdu, n) && sdu[0] == kIOQcomQmuxTypeRequest &&
	       ioQcomQmuxRd16(sdu + 3) == kIOQcomVendorReporting;
}

/* EF_ICCID: swap low/high nibbles into BCD reading order (10 bytes). */
static inline bool
ioQcomBbIccidFromEf(const uint8_t *ef, uint32_t n, uint8_t out[kIOQcomBbIccidBytes])
{
	if (!ef || !out || n != kIOQcomBbIccidBytes) return false;
	for (uint32_t i = 0u; i < kIOQcomBbIccidBytes; ++i) {
		out[i] = (uint8_t)((ef[i] << 4) | (ef[i] >> 4));
	}
	return true;
}

/* EF_IMSI: skip length byte and parity nibble (low nibble of byte 1), pack BCD reading order (8B). */
static inline bool
ioQcomBbImsiFromEf(const uint8_t *ef, uint32_t n, uint8_t out[kIOQcomBbImsiBytes])
{
	if (!ef || !out || n < 2u || ef[0] == 0u || ef[0] > 8u || n < 1u + (uint32_t)ef[0]) {
		return false;
	}
	uint8_t digits[16];
	uint32_t count = 0u;
	for (uint32_t i = 1u; i <= (uint32_t)ef[0]; ++i) {
		const uint8_t lo = ef[i] & 0x0fu;
		const uint8_t hi = (uint8_t)(ef[i] >> 4);
		if (i > 1u) {
			if (lo > 9u) break;
			if (count < 16u) digits[count++] = lo;
		}
		if (hi > 9u) break;
		if (count < 16u) digits[count++] = hi;
	}
	if (count < 6u || count > 15u) return false;
	for (uint32_t i = 0u; i < kIOQcomBbImsiBytes; ++i) {
		const uint8_t a = (2u * i < count) ? digits[2u * i] : 0x0fu;
		const uint8_t b = (2u * i + 1u < count) ? digits[2u * i + 1u] : 0x0fu;
		out[i] = (uint8_t)((a << 4) | b);
	}
	return true;
}

static inline uint32_t
ioQcomUimSniffReadFileId(const uint8_t *reqSdu, uint32_t n)
{
	if (!ioQcomDataSduValid(reqSdu, n) || reqSdu[0] != kIOQcomQmuxTypeRequest ||
	    ioQcomQmuxRd16(reqSdu + 3) != kIOQcomQmuxUimReadTransparent) {
		return 0u;
	}
	uint32_t len = 0u;
	const uint8_t *f = ioQcomDataFindTlv(reqSdu, n, 0x02u, &len);
	return (f && len >= 3u) ? (uint32_t)ioQcomQmuxRd16(f) : 0u;
}

static inline uint32_t
ioQcomUimSniffReadContent(const uint8_t *rspSdu, uint32_t n, uint8_t *out, uint32_t room)
{
	if (!out || !ioQcomDataSduValid(rspSdu, n) || rspSdu[0] != kIOQcomQmuxTypeResponse ||
	    ioQcomQmuxRd16(rspSdu + 3) != kIOQcomQmuxUimReadTransparent ||
	    ioQcomDataRespError(rspSdu, n) != 0u) {
		return 0u;
	}
	uint32_t len = 0u;
	const uint8_t *r = ioQcomDataFindTlv(rspSdu, n, 0x11u, &len);
	if (!r || len < 2u || (uint32_t)ioQcomQmuxRd16(r) != len - 2u || len - 2u > room) {
		return 0u;
	}
	memcpy(out, r + 2, len - 2u);
	return len - 2u;
}

struct IOQcomEndpointFixResult {
	uint32_t len;
	uint32_t beforeType;
	uint32_t beforeIface;
	bool     inserted;
};

/*
 * Rewrite WDS 0x00a2 / QOS 0x002b / WDA 0x0020 / WDA 0x0021 endpoint TLV to
 * SM8150 integrated IPA {EMBEDDED=4, iface=1} (inserting TLV 0x10 when missing
 * beside mux_id TLV 0x11 on WDS/QOS bind). Returns len==0 if unchanged.
 */
static inline IOQcomEndpointFixResult
ioQcomBbRewriteEndpoint(uint32_t service, const uint8_t *sdu, uint32_t n,
    uint8_t *out, uint32_t room, uint32_t epType = kIOQcomEpEmbedded,
    uint32_t epIface = kIOQcomEpEmbeddedIface)
{
	IOQcomEndpointFixResult res = {};
	if (!sdu || !out || !ioQcomDataSduValid(sdu, n) || sdu[0] != kIOQcomQmuxTypeRequest) {
		return res;
	}
	const uint16_t msg = ioQcomQmuxRd16(sdu + 3);
	uint32_t tlvType = 0u;
	bool allowInsert = false;
	if (service == kIOQcomQmuxSvcWds && msg == kIOQcomWdsBindMuxDataPort) {
		tlvType = 0x10u; allowInsert = true;
	} else if (service == kIOQcomQmuxSvcQos && msg == kIOQcomQosBindDataPort) {
		tlvType = 0x10u; allowInsert = true;
	} else if (service == kIOQcomQmuxSvcWda && msg == kIOQcomWdaSetDataFormat) {
		tlvType = 0x17u;
	} else if (service == kIOQcomQmuxSvcWda && msg == kIOQcomWdaGetDataFormat) {
		tlvType = 0x10u;
	} else {
		return res;
	}

	uint32_t len = 0u;
	const uint8_t *ep = ioQcomDataFindTlv(sdu, n, tlvType, &len);
	if (ep && len == 8u) {
		res.beforeType  = ioQcomDataRd32(ep + 0);
		res.beforeIface = ioQcomDataRd32(ep + 4);
		if (res.beforeType == epType && res.beforeIface == epIface) return res;
	} else if (ep || !allowInsert || !ioQcomDataFindTlv(sdu, n, 0x11u, &len)) {
		return res;
	}

	const uint32_t end = kIOQcomQmuxSduHdrLen + (uint32_t)ioQcomQmuxRd16(sdu + 5);
	if (room < end + 11u) return res;
	memcpy(out, sdu, kIOQcomQmuxSduHdrLen);
	uint32_t w = kIOQcomQmuxSduHdrLen;
	for (uint32_t at = kIOQcomQmuxSduHdrLen; at < end;) {
		const uint32_t l = ioQcomQmuxRd16(sdu + at + 1);
		if (sdu[at] == tlvType) {
			w += ioQcomDataPutEndpointTlv(out + w, room - w, tlvType, epType, epIface);
		} else {
			w += ioQcomDataPutTlv(out + w, room - w, sdu[at], sdu + at + 3, l);
		}
		at += 3u + l;
	}
	if (!ep) {
		w += ioQcomDataPutEndpointTlv(out + w, room - w, tlvType, epType, epIface);
		res.inserted = true;
	}
	ioQcomQmuxWr16(out + 5, w - kIOQcomQmuxSduHdrLen);
	res.len = w;
	return res;
}

#endif /* IOQCOM_BASEBAND_DATA_H */
