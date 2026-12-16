/*
 * IOQcomBasebandPending.h - Pure-logic anti-reset-loop guards for iOS 16 CommCenter:
 *   1. 8-second in-flight QMI pending guard (answers unanswered requests with QMI_ERR_INTERNAL
 *      so CommCenter never triggers 25s ATCS_TIMEOUT crash-loop).
 *   2. DMS Set Operating Mode (0x002e) RESET(4)/SHUTTING_DOWN(5) -> LOW_POWER(1) rewrite
 *      so CommCenter never silently reboots SM8150 MPSS (which also hosts WCN3990 Wi-Fi).
 *   3. WDS Start Network (0x0020) 3GPP (type 6) / MobileIP (type 1) failure -> synthesizes
 *      WDS Packet Service Status (0x0022) indication so CommCenter never stalls 360s.
 *
 * Zero IOKit/XNU dependencies; zero >= 256 B stack arrays.
 */
#ifndef IOQCOM_BASEBAND_PENDING_H
#define IOQCOM_BASEBAND_PENDING_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "IOQcomBasebandData.h"

enum : uint32_t {
	kIOQcomBbPendMax        = 128u,
	kIOQcomBbPendTimeoutMs  = 8000u,
	kIOQcomDmsSetOpMode     = 0x002eu,
	kIOQcomDmsModeLowPower  = 1u,
	kIOQcomDmsModeReset     = 4u,
	kIOQcomDmsModeShutdown  = 5u,
};

struct IOQcomBbPendingEntry {
	uint8_t  used;
	uint8_t  channel;
	uint8_t  cid;
	uint8_t  service;
	uint16_t txn;
	uint16_t msgId;
	uint32_t port;
	uint32_t sentMs;
};

struct IOQcomBbPendingTable {
	IOQcomBbPendingEntry entries[kIOQcomBbPendMax];
	uint32_t activeCount;
	uint32_t answered;
	uint32_t expired;
	uint32_t overflow;
};

static inline void
ioQcomBbPendInit(IOQcomBbPendingTable *t)
{
	if (t) memset(t, 0, sizeof(*t));
}

static inline bool
ioQcomBbPendAdd(IOQcomBbPendingTable *t, uint32_t port, uint32_t channel, uint32_t cid,
    uint32_t service, uint32_t txn, uint32_t msgId, uint32_t nowMs)
{
	if (!t) return false;
	for (uint32_t i = 0u; i < kIOQcomBbPendMax; ++i) {
		IOQcomBbPendingEntry *e = &t->entries[i];
		if (e->used) continue;
		e->used    = 1u;
		e->channel = (uint8_t)channel;
		e->cid     = (uint8_t)cid;
		e->service = (uint8_t)service;
		e->txn     = (uint16_t)txn;
		e->msgId   = (uint16_t)msgId;
		e->port    = port;
		e->sentMs  = nowMs;
		t->activeCount++;
		return true;
	}
	t->overflow++;
	return false;
}

static inline bool
ioQcomBbPendAnswer(IOQcomBbPendingTable *t, uint32_t port, uint32_t txn, IOQcomBbPendingEntry *out)
{
	if (!t) return false;
	for (uint32_t i = 0u; i < kIOQcomBbPendMax; ++i) {
		IOQcomBbPendingEntry *e = &t->entries[i];
		if (!e->used || e->port != port || e->txn != (uint16_t)txn) continue;
		if (out) *out = *e;
		e->used = 0u;
		if (t->activeCount > 0u) t->activeCount--;
		t->answered++;
		return true;
	}
	return false;
}

static inline bool
ioQcomBbPendTakeExpired(IOQcomBbPendingTable *t, uint32_t nowMs, IOQcomBbPendingEntry *out)
{
	if (!t) return false;
	for (uint32_t i = 0u; i < kIOQcomBbPendMax; ++i) {
		IOQcomBbPendingEntry *e = &t->entries[i];
		if (!e->used || (uint32_t)(nowMs - e->sentMs) < kIOQcomBbPendTimeoutMs) continue;
		if (out) *out = *e;
		e->used = 0u;
		if (t->activeCount > 0u) t->activeCount--;
		t->expired++;
		return true;
	}
	return false;
}

static inline void
ioQcomBbPendForgetPort(IOQcomBbPendingTable *t, uint32_t port)
{
	if (!t) return;
	for (uint32_t i = 0u; i < kIOQcomBbPendMax; ++i) {
		if (t->entries[i].used && t->entries[i].port == port) {
			t->entries[i].used = 0u;
			if (t->activeCount > 0u) t->activeCount--;
		}
	}
}

/*
 * Rewrite DMS Set Operating Mode (0x002e) TLV 0x01 from RESET(4)/SHUTTING_DOWN(5)
 * to LOW_POWER(1) in place. Returns the original mode if rewritten, else 0.
 */
static inline uint32_t
ioQcomBbRewriteDmsResetMode(uint32_t service, uint8_t *sdu, uint32_t n)
{
	if (service != kIOQcomQmuxSvcDms || !sdu || !ioQcomDataSduValid(sdu, n) ||
	    sdu[0] != kIOQcomQmuxTypeRequest || ioQcomQmuxRd16(sdu + 3) != kIOQcomDmsSetOpMode) {
		return 0u;
	}
	const uint32_t end = kIOQcomQmuxSduHdrLen + (uint32_t)ioQcomQmuxRd16(sdu + 5);
	for (uint32_t at = kIOQcomQmuxSduHdrLen; at + 3u <= end;) {
		const uint32_t len = ioQcomQmuxRd16(sdu + at + 1);
		if (at + 3u + len > end) return 0u;
		if (sdu[at] == 0x01u && len == 1u) {
			const uint32_t mode = sdu[at + 3];
			if (mode != kIOQcomDmsModeReset && mode != kIOQcomDmsModeShutdown) {
				return 0u;
			}
			sdu[at + 3] = (uint8_t)kIOQcomDmsModeLowPower;
			return mode;
		}
		at += 3u + len;
	}
	return 0u;
}

/*
 * When WDS Start Network (0x0020) fails with MobileIP (verbose type 1) or 3GPP
 * (verbose type 6), synthesize WDS Packet Service Status (0x0022) indication TLVs:
 *   0x01: {disconnected=1, reconfig=0}
 *   0x10: optional 2B call-end reason copied from response
 *   0x11: 4B verbose call-end reason copied from response
 *   0x12: optional 1B IP family (4 or 6)
 */
static inline uint32_t
ioQcomBbSynthWdsFailureIndTlvs(uint32_t service, const uint8_t *rsp, uint32_t n,
    uint32_t ipFamily, uint8_t *tlvs, uint32_t room)
{
	if (service != kIOQcomQmuxSvcWds || !rsp || !tlvs || !ioQcomDataSduValid(rsp, n) ||
	    rsp[0] != kIOQcomQmuxTypeResponse || ioQcomQmuxRd16(rsp + 3) != kIOQcomWdsStartNetwork) {
		return 0u;
	}
	if (ioQcomDataRespError(rsp, n) == 0u) return 0u;
	uint32_t rlen = 0u, vlen = 0u;
	const uint8_t *reason  = ioQcomDataFindTlv(rsp, n, 0x10u, &rlen);
	const uint8_t *verbose = ioQcomDataFindTlv(rsp, n, 0x11u, &vlen);
	if (!verbose || vlen != 4u) return 0u;
	const uint32_t vtype = ioQcomQmuxRd16(verbose);
	if (vtype != 1u && vtype != 6u) return 0u;

	const uint32_t need = 5u + ((reason && rlen == 2u) ? 5u : 0u) + 7u +
	    ((ipFamily == 4u || ipFamily == 6u) ? 4u : 0u);
	if (room < need) return 0u;

	uint32_t w = 0u;
	const uint8_t disconn[2] = { 1u, 0u };
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x01u, disconn, 2u);
	if (reason && rlen == 2u) {
		w += ioQcomDataPutTlv(tlvs + w, room - w, 0x10u, reason, 2u);
	}
	w += ioQcomDataPutTlv(tlvs + w, room - w, 0x11u, verbose, 4u);
	if (ipFamily == 4u || ipFamily == 6u) {
		const uint8_t fam = (uint8_t)ipFamily;
		w += ioQcomDataPutTlv(tlvs + w, room - w, 0x12u, &fam, 1u);
	}
	return w;
}

#endif /* IOQCOM_BASEBAND_PENDING_H */
