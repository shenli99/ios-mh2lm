/*
 * IOQcomBasebandQmux.h - Pure-logic QMUX <-> QRTR bridge, QMI CTL (0x00) synthesis,
 * QRTR port pooling, strict (srcNode, srcPort) validation, and NAS multiplexer (<= 2 ports).
 *
 * Zero IOKit/XNU dependencies; zero >= 256 B stack arrays.
 */
#ifndef IOQCOM_BASEBAND_QMUX_H
#define IOQCOM_BASEBAND_QMUX_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum : uint32_t {
	kIOQcomQmuxIfType        = 0x01u,
	kIOQcomQmuxHdrLen        = 6u,
	kIOQcomQmuxFlagService   = 0x80u,
	kIOQcomQmuxCtlHdrLen     = 6u,
	kIOQcomQmuxSduHdrLen     = 7u,

	kIOQcomQmuxCtlResponse   = 0x01u,
	kIOQcomQmuxCtlIndication = 0x02u,
	kIOQcomQmuxTypeRequest    = 0x00u,
	kIOQcomQmuxTypeResponse   = 0x02u,
	kIOQcomQmuxTypeIndication = 0x04u,

	kIOQcomCtlGetVersionInfo   = 0x0021u,
	kIOQcomCtlGetClientId      = 0x0022u,
	kIOQcomCtlReleaseClientId  = 0x0023u,
	kIOQcomCtlRevokeClientId   = 0x0024u,
	kIOQcomCtlSync             = 0x0027u,

	/* Standard QMI errors. */
	kIOQcomQmuxErrNone               = 0u,
	kIOQcomQmuxErrMalformed          = 1u,
	kIOQcomQmuxErrInternal           = 3u,
	kIOQcomQmuxErrClientIdsExhausted = 5u,
	kIOQcomQmuxErrInvalidClientId    = 7u,
	kIOQcomQmuxErrMissingArg         = 17u,
	kIOQcomQmuxErrNoEffect           = 26u,
	kIOQcomQmuxErrInvalidService     = 31u,
	kIOQcomQmuxErrInvalidQmiCmd      = 71u,
	kIOQcomQmuxErrNotSupported       = 94u,

	kIOQcomQmuxChannels   = 2u,   /* qmux1 (0), qmux2 (1) */
	kIOQcomQmuxInternal   = 2u,
	kIOQcomQmuxMaxServers = 64u,
	kIOQcomQmuxMaxClients = 128u,
	kIOQcomQmuxPortBase   = 0x4100u,
	kIOQcomNasMuxPortBase = 0x4210u, /* 2 upstream NAS ports: sub 0 & sub 1 (<= 3!) */
	kIOQcomNasMuxSubs     = 2u,
	kIOQcomNasMuxPendMax  = 64u,

	/* Local/Apple private services. */
	kIOQcomQmuxSvcWds    = 0x01u,
	kIOQcomQmuxSvcNas    = 0x03u,
	kIOQcomQmuxSvcWms    = 0x05u,
	kIOQcomQmuxSvcVoice  = 0x09u,
	kIOQcomQmuxSvcImsRtp = 0x28u,
	kIOQcomQmuxSvcRfs    = 0x2cu,
	kIOQcomQmuxSvcAudio  = 0xe1u,
	kIOQcomQmuxSvcBsp    = 0xe2u,
};

struct IOQcomQmuxServer {
	uint32_t service;
	uint32_t version;
	uint32_t instance;
	uint32_t node;
	uint32_t port;
	uint8_t  present;
};

struct IOQcomQmuxClient {
	uint8_t used;
	uint8_t channel;
	uint8_t service;
	uint8_t cid;
	uint8_t privateService;
	uint8_t pooled;
};

struct IOQcomNasMuxPending {
	uint8_t  used;
	uint8_t  channel;
	uint8_t  cid;
	uint8_t  sub;
	uint16_t muxTxn;
	uint16_t origTxn;
	uint16_t msgId;
	uint32_t sentMs;
};

struct IOQcomQmuxBridge {
	IOQcomQmuxServer server[kIOQcomQmuxMaxServers];
	IOQcomQmuxClient client[kIOQcomQmuxMaxClients];
	uint8_t  lastCid[kIOQcomQmuxChannels + 1u][256];
	uint32_t ctlOther;
	uint32_t dropped;
	uint32_t nextSlot;
	uint8_t  imsRtpEnabled; /* B6: expose IMSRTP (0x28) as local private service when != 0 */

	/* NAS multiplexer state (all host NAS clients -> 2 upstream QRTR ports). */
	uint8_t  nasSub[kIOQcomQmuxMaxClients];
	uint8_t  nasIndOn[kIOQcomNasMuxSubs][0x80];
	uint8_t  nasMuxBound[kIOQcomNasMuxSubs];
	uint16_t nasMuxNextTxn;
	IOQcomNasMuxPending nasPend[kIOQcomNasMuxPendMax];

	/* Scratch buffer for GET_VERSION_INFO response (keeps stack < 64 B). */
	uint8_t  verListScratch[1u + 5u * 48u];
};

enum IOQcomQmuxResultKind : uint32_t {
	kIOQcomQmuxDrop = 0u,
	kIOQcomQmuxToHost,
	kIOQcomQmuxToModem,
	kIOQcomQmuxPrivate,
};

struct IOQcomQmuxResult {
	IOQcomQmuxResultKind kind;
	uint32_t len;
	uint32_t node;
	uint32_t port;
	uint32_t localPort;
	uint8_t  channel;
	uint8_t  service;
	uint8_t  cid;
};

static inline uint16_t
ioQcomQmuxRd16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline void
ioQcomQmuxWr16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
ioQcomQmuxInit(IOQcomQmuxBridge *b)
{
	if (b) memset(b, 0, sizeof(*b));
}

static inline bool
ioQcomQmuxIsPrivateService(uint32_t service)
{
	/* Apple private services (AUDIO 0xe1..SFT 0xea) + Apple AP RFS (0x2c). */
	return (service >= 0xe1u && service <= 0xeau) || (service == kIOQcomQmuxSvcRfs);
}

static inline bool
ioQcomQmuxIsPrivateForBridge(const IOQcomQmuxBridge *b, uint32_t service)
{
	return ioQcomQmuxIsPrivateService(service) ||
	    (b != nullptr && b->imsRtpEnabled != 0u && service == kIOQcomQmuxSvcImsRtp);
}

static inline bool
ioQcomQmuxServerNew(IOQcomQmuxBridge *b, uint32_t service, uint32_t versionInstance,
    uint32_t node, uint32_t port)
{
	if (!b || service == 0u || service > 0xffu) return false;
	IOQcomQmuxServer *freeSlot = nullptr;
	for (uint32_t i = 0u; i < kIOQcomQmuxMaxServers; ++i) {
		IOQcomQmuxServer *s = &b->server[i];
		if (s->present && s->service == service && s->node == node && s->port == port) {
			s->version  = versionInstance & 0xffu;
			s->instance = versionInstance >> 8;
			return true;
		}
		if (!s->present && !freeSlot) freeSlot = s;
	}
	if (!freeSlot) return false;
	freeSlot->service  = service;
	freeSlot->version  = versionInstance & 0xffu;
	freeSlot->instance = versionInstance >> 8;
	freeSlot->node     = node;
	freeSlot->port     = port;
	freeSlot->present  = 1u;
	return true;
}

static inline void
ioQcomQmuxServerDel(IOQcomQmuxBridge *b, uint32_t service, uint32_t node, uint32_t port)
{
	if (!b) return;
	for (uint32_t i = 0u; i < kIOQcomQmuxMaxServers; ++i) {
		IOQcomQmuxServer *s = &b->server[i];
		if (s->present && s->service == service && s->node == node && s->port == port) {
			s->present = 0u;
		}
	}
}

static inline void
ioQcomQmuxClearNodeServers(IOQcomQmuxBridge *b, uint32_t node)
{
	if (!b) return;
	for (uint32_t i = 0u; i < kIOQcomQmuxMaxServers; ++i) {
		if (b->server[i].present && b->server[i].node == node) {
			b->server[i].present = 0u;
		}
	}
}

static inline const IOQcomQmuxServer *
ioQcomQmuxServerFind(const IOQcomQmuxBridge *b, uint32_t service)
{
	if (!b) return nullptr;
	const IOQcomQmuxServer *best = nullptr;
	for (uint32_t i = 0u; i < kIOQcomQmuxMaxServers; ++i) {
		const IOQcomQmuxServer *s = &b->server[i];
		if (s->present && s->service == service &&
		    (!best || s->instance < best->instance)) {
			best = s;
		}
	}
	return best;
}

static inline int32_t
ioQcomQmuxClientFind(const IOQcomQmuxBridge *b, uint32_t channel, uint32_t service, uint32_t cid)
{
	if (!b) return -1;
	for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
		const IOQcomQmuxClient *c = &b->client[i];
		if (c->used && c->channel == channel && c->service == service && c->cid == cid) {
			return (int32_t)i;
		}
	}
	return -1;
}

static inline int32_t
ioQcomQmuxClientAlloc(IOQcomQmuxBridge *b, uint32_t channel, uint32_t service)
{
	if (!b || channel > kIOQcomQmuxInternal || service == 0u || service > 0xffu) return -1;
	int32_t slot = -1;
	const bool isPriv = ioQcomQmuxIsPrivateForBridge(b, service);

	/* Reuse a pooled QRTR port of the same service first to avoid exhausting modem clients. */
	if (!isPriv && channel != kIOQcomQmuxInternal) {
		for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
			if (b->client[i].pooled && b->client[i].service == service) {
				slot = (int32_t)i;
				break;
			}
		}
	}
	for (uint32_t k = 0u; k < kIOQcomQmuxMaxClients && slot < 0; ++k) {
		const uint32_t i = (b->nextSlot + k) % kIOQcomQmuxMaxClients;
		if (!b->client[i].used && !b->client[i].pooled) {
			slot = (int32_t)i;
		}
	}
	if (slot < 0) return -1;
	const bool fresh = (b->client[slot].pooled == 0u);

	uint32_t cid = b->lastCid[channel][service];
	for (uint32_t tries = 0u; tries < 254u; ++tries) {
		cid = (cid % 254u) + 1u;
		if (ioQcomQmuxClientFind(b, channel, service, cid) < 0) {
			b->lastCid[channel][service] = (uint8_t)cid;
			b->client[slot].used           = 1u;
			b->client[slot].channel        = (uint8_t)channel;
			b->client[slot].service        = (uint8_t)service;
			b->client[slot].cid            = (uint8_t)cid;
			b->client[slot].privateService = isPriv ? 1u : 0u;
			b->client[slot].pooled         = 0u;
			b->nasSub[slot]                = 0u;
			if (fresh) {
				b->nextSlot = ((uint32_t)slot + 1u) % kIOQcomQmuxMaxClients;
			}
			return slot;
		}
	}
	return -1;
}

static inline void
ioQcomQmuxClientFree(IOQcomQmuxBridge *b, uint32_t slot)
{
	if (!b || slot >= kIOQcomQmuxMaxClients) return;
	IOQcomQmuxClient *c = &b->client[slot];
	/* Pool non-private, non-NAS ports so MPSS never runs out of client slots on reset. */
	c->pooled = (!c->privateService && c->service != kIOQcomQmuxSvcNas) ? 1u : 0u;
	c->used = 0u;
	b->nasSub[slot] = 0u;
}

static inline uint32_t
ioQcomQmuxResetHostClients(IOQcomQmuxBridge *b)
{
	if (!b) return 0u;
	uint32_t freed = 0u;
	for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
		if (b->client[i].used && b->client[i].channel < kIOQcomQmuxChannels) {
			ioQcomQmuxClientFree(b, i);
			freed++;
		}
	}
	memset(b->nasIndOn, 0, sizeof(b->nasIndOn));
	memset(b->nasPend, 0, sizeof(b->nasPend));
	return freed;
}

static inline uint32_t
ioQcomQmuxWriteHeader(uint8_t *out, uint32_t sduLen, uint32_t service, uint32_t cid)
{
	out[0] = (uint8_t)kIOQcomQmuxIfType;
	ioQcomQmuxWr16(out + 1, kIOQcomQmuxHdrLen - 1u + sduLen);
	out[3] = (uint8_t)kIOQcomQmuxFlagService;
	out[4] = (uint8_t)service;
	out[5] = (uint8_t)cid;
	return kIOQcomQmuxHdrLen;
}

static inline uint32_t
ioQcomQmuxWriteResultTlv(uint8_t *p, uint32_t error)
{
	p[0] = 0x02u;
	ioQcomQmuxWr16(p + 1, 4u);
	ioQcomQmuxWr16(p + 3, error ? 1u : 0u);
	ioQcomQmuxWr16(p + 5, error);
	return 7u;
}

static inline uint32_t
ioQcomQmuxBuildCtlAnswer(uint8_t *out, uint32_t room, uint32_t txn, uint32_t msgId,
    uint32_t error, const uint8_t *tlv1, uint32_t tlv1Len)
{
	const uint32_t tlvs = 7u + (tlv1 ? (3u + tlv1Len) : 0u);
	const uint32_t total = kIOQcomQmuxHdrLen + kIOQcomQmuxCtlHdrLen + tlvs;
	if (!out || total > room) return 0u;
	ioQcomQmuxWriteHeader(out, kIOQcomQmuxCtlHdrLen + tlvs, 0u, 0u);
	uint8_t *s = out + kIOQcomQmuxHdrLen;
	s[0] = (uint8_t)kIOQcomQmuxCtlResponse;
	s[1] = (uint8_t)txn;
	ioQcomQmuxWr16(s + 2, msgId);
	ioQcomQmuxWr16(s + 4, tlvs);
	uint8_t *t = s + kIOQcomQmuxCtlHdrLen;
	t += ioQcomQmuxWriteResultTlv(t, error);
	if (tlv1) {
		t[0] = 0x01u;
		ioQcomQmuxWr16(t + 1, tlv1Len);
		memcpy(t + 3, tlv1, tlv1Len);
	}
	return total;
}

static inline const uint8_t *
ioQcomQmuxFindTlv(const uint8_t *p, uint32_t n, uint32_t type, uint32_t *lenOut)
{
	while (n >= 3u) {
		const uint32_t l = ioQcomQmuxRd16(p + 1);
		if (3u + l > n) return nullptr;
		if (p[0] == type) {
			if (lenOut) *lenOut = l;
			return p + 3;
		}
		p += 3u + l;
		n -= 3u + l;
	}
	return nullptr;
}

static inline IOQcomQmuxResult
ioQcomQmuxHandleCtl(IOQcomQmuxBridge *b, uint32_t channel, const uint8_t *s, uint32_t n,
    uint8_t *out, uint32_t room)
{
	IOQcomQmuxResult r = {};
	r.kind = kIOQcomQmuxToHost;
	r.channel = (uint8_t)channel;
	if (n < kIOQcomQmuxCtlHdrLen) {
		b->dropped++;
		r.kind = kIOQcomQmuxDrop;
		return r;
	}
	const uint32_t txn  = s[1];
	const uint32_t id   = ioQcomQmuxRd16(s + 2);
	const uint32_t tlen = ioQcomQmuxRd16(s + 4);
	if (s[0] != 0u || kIOQcomQmuxCtlHdrLen + tlen > n) {
		b->dropped++;
		r.kind = kIOQcomQmuxDrop;
		return r;
	}
	const uint8_t *tlvs = s + kIOQcomQmuxCtlHdrLen;
	uint32_t vlen = 0u;

	switch (id) {
	case kIOQcomCtlGetClientId: {
		const uint8_t *v = ioQcomQmuxFindTlv(tlvs, tlen, 0x01u, &vlen);
		if (!v || vlen < 1u) {
			r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, kIOQcomQmuxErrMissingArg, nullptr, 0u);
			break;
		}
		const uint32_t svc = v[0];
		if (svc == 0u || (!ioQcomQmuxIsPrivateForBridge(b, svc) && !ioQcomQmuxServerFind(b, svc))) {
			r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, kIOQcomQmuxErrInvalidService, nullptr, 0u);
			break;
		}
		const int32_t slot = ioQcomQmuxClientAlloc(b, channel, svc);
		if (slot < 0) {
			r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, kIOQcomQmuxErrClientIdsExhausted, nullptr, 0u);
			break;
		}
		const uint8_t info[2] = { (uint8_t)svc, b->client[slot].cid };
		r.service = (uint8_t)svc;
		r.cid = info[1];
		r.localPort = kIOQcomQmuxPortBase + (uint32_t)slot;
		r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, 0u, info, 2u);
		break;
	}
	case kIOQcomCtlReleaseClientId: {
		const uint8_t *v = ioQcomQmuxFindTlv(tlvs, tlen, 0x01u, &vlen);
		if (!v || vlen < 2u) {
			r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, kIOQcomQmuxErrMissingArg, nullptr, 0u);
			break;
		}
		const int32_t slot = ioQcomQmuxClientFind(b, channel, v[0], v[1]);
		if (slot < 0) {
			r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, kIOQcomQmuxErrInvalidClientId, nullptr, 0u);
			break;
		}
		ioQcomQmuxClientFree(b, (uint32_t)slot);
		r.service = v[0];
		r.cid = v[1];
		r.localPort = kIOQcomQmuxPortBase + (uint32_t)slot;
		r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, 0u, v, 2u);
		break;
	}
	case kIOQcomCtlSync:
		/* CTL_SYNC releases clients on this channel and returns ONLY a response (NEVER an indication!). */
		for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
			if (b->client[i].used && b->client[i].channel == channel) {
				ioQcomQmuxClientFree(b, i);
			}
		}
		r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, 0u, nullptr, 0u);
		break;
	case kIOQcomCtlGetVersionInfo: {
		uint8_t *list = b->verListScratch;
		uint32_t count = 0u;
		for (uint32_t i = 0u; i < kIOQcomQmuxMaxServers && count < 44u; ++i) {
			const IOQcomQmuxServer *sv = &b->server[i];
			if (!sv->present || ioQcomQmuxServerFind(b, sv->service) != sv) continue;
			uint8_t *e = list + 1u + 5u * count++;
			e[0] = (uint8_t)sv->service;
			ioQcomQmuxWr16(e + 1, sv->version);
			ioQcomQmuxWr16(e + 3, 0u);
		}
		/* Expose local BSP (0xe2) & RFS (0x2c) so version-gated clients see them. */
		if (count < 46u && !ioQcomQmuxServerFind(b, kIOQcomQmuxSvcBsp)) {
			uint8_t *e = list + 1u + 5u * count++;
			e[0] = (uint8_t)kIOQcomQmuxSvcBsp;
			ioQcomQmuxWr16(e + 1, 1u);
			ioQcomQmuxWr16(e + 3, 0u);
		}
		if (count < 47u && !ioQcomQmuxServerFind(b, kIOQcomQmuxSvcRfs)) {
			uint8_t *e = list + 1u + 5u * count++;
			e[0] = (uint8_t)kIOQcomQmuxSvcRfs;
			ioQcomQmuxWr16(e + 1, 1u);
			ioQcomQmuxWr16(e + 3, 0u);
		}
		if (b->imsRtpEnabled != 0u && count < 48u && !ioQcomQmuxServerFind(b, kIOQcomQmuxSvcImsRtp)) {
			uint8_t *e = list + 1u + 5u * count++;
			e[0] = (uint8_t)kIOQcomQmuxSvcImsRtp;
			ioQcomQmuxWr16(e + 1, 1u);
			ioQcomQmuxWr16(e + 3, 0u);
		}
		list[0] = (uint8_t)count;
		r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, 0u, list, 1u + 5u * count);
		break;
	}
	default:
		b->ctlOther++;
		r.len = ioQcomQmuxBuildCtlAnswer(out, room, txn, id, 0u, nullptr, 0u);
		break;
	}

	if (r.len == 0u) {
		b->dropped++;
		r.kind = kIOQcomQmuxDrop;
	}
	return r;
}

static inline IOQcomQmuxResult
ioQcomQmuxFromHost(IOQcomQmuxBridge *b, uint32_t channel, const uint8_t *f, uint32_t n,
    uint8_t *out, uint32_t room)
{
	IOQcomQmuxResult r = {};
	r.kind = kIOQcomQmuxDrop;
	r.channel = (uint8_t)channel;
	if (!b || !f || channel >= kIOQcomQmuxChannels ||
	    n < kIOQcomQmuxHdrLen + kIOQcomQmuxCtlHdrLen ||
	    f[0] != kIOQcomQmuxIfType ||
	    (uint32_t)ioQcomQmuxRd16(f + 1) + 1u != n ||
	    f[3] != 0u) {
		if (b) b->dropped++;
		return r;
	}
	const uint32_t service = f[4];
	const uint32_t cid = f[5];
	if (service == 0u) {
		return ioQcomQmuxHandleCtl(b, channel, f + kIOQcomQmuxHdrLen, n - kIOQcomQmuxHdrLen, out, room);
	}
	const int32_t slot = ioQcomQmuxClientFind(b, channel, service, cid);
	const uint8_t *sdu = f + kIOQcomQmuxHdrLen;
	if (slot < 0 || n < kIOQcomQmuxHdrLen + kIOQcomQmuxSduHdrLen ||
	    kIOQcomQmuxSduHdrLen + (uint32_t)ioQcomQmuxRd16(sdu + 5) > n - kIOQcomQmuxHdrLen ||
	    sdu[0] != kIOQcomQmuxTypeRequest) {
		b->dropped++;
		return r;
	}
	r.service   = (uint8_t)service;
	r.cid       = (uint8_t)cid;
	r.localPort = kIOQcomQmuxPortBase + (uint32_t)slot;
	r.len       = n - kIOQcomQmuxHdrLen;
	if (b->client[slot].privateService) {
		r.kind = kIOQcomQmuxPrivate;
		return r;
	}
	const IOQcomQmuxServer *srv = ioQcomQmuxServerFind(b, service);
	if (!srv) {
		b->dropped++;
		return r;
	}
	r.kind = kIOQcomQmuxToModem;
	r.node = srv->node;
	r.port = srv->port;
	return r;
}

/*
 * Modem QRTR packet -> QMUX frame for ABM.
 * Strictly checks BOTH (srcNode == srv->node) AND (srcPort == srv->port) so a
 * recycled QRTR port can NEVER leak stale packets from another service (ABM SIGTRAP!).
 */
static inline IOQcomQmuxResult
ioQcomQmuxFromModem(IOQcomQmuxBridge *b, uint32_t localPort, uint32_t srcNode, uint32_t srcPort,
    const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room)
{
	IOQcomQmuxResult r = {};
	r.kind = kIOQcomQmuxDrop;
	r.node = srcNode;
	r.port = srcPort;
	r.localPort = localPort;
	if (!b || !sdu || !out || localPort < kIOQcomQmuxPortBase) {
		if (b) b->dropped++;
		return r;
	}
	const uint32_t slot = localPort - kIOQcomQmuxPortBase;
	if (slot >= kIOQcomQmuxMaxClients || !b->client[slot].used || b->client[slot].privateService ||
	    n < kIOQcomQmuxSduHdrLen || kIOQcomQmuxSduHdrLen + (uint32_t)ioQcomQmuxRd16(sdu + 5) > n ||
	    kIOQcomQmuxHdrLen + n > room) {
		b->dropped++;
		return r;
	}
	const IOQcomQmuxClient *c = &b->client[slot];
	const IOQcomQmuxServer *srv = ioQcomQmuxServerFind(b, c->service);
	if (!srv || srv->node != srcNode || srv->port != srcPort) {
		b->dropped++;
		return r;
	}
	ioQcomQmuxWriteHeader(out, n, c->service, c->cid);
	memcpy(out + kIOQcomQmuxHdrLen, sdu, n);
	r.kind    = kIOQcomQmuxToHost;
	r.len     = kIOQcomQmuxHdrLen + n;
	r.channel = c->channel;
	r.service = c->service;
	r.cid     = c->cid;
	return r;
}

static inline uint32_t
ioQcomQmuxBuildServiceMsg(uint32_t qmiType, uint32_t txn, uint32_t msgId, uint32_t service,
    uint32_t cid, uint32_t error, const uint8_t *tlvs, uint32_t tlvLen, uint8_t *out, uint32_t room)
{
	const uint32_t body = ((qmiType == kIOQcomQmuxTypeResponse) ? 7u : 0u) + tlvLen;
	const uint32_t total = kIOQcomQmuxHdrLen + kIOQcomQmuxSduHdrLen + body;
	if (!out || room < total || body > 0xffffu - kIOQcomQmuxHdrLen - kIOQcomQmuxSduHdrLen) {
		return 0u;
	}
	ioQcomQmuxWriteHeader(out, kIOQcomQmuxSduHdrLen + body, service, cid);
	uint8_t *s = out + kIOQcomQmuxHdrLen;
	uint8_t *t = s + kIOQcomQmuxSduHdrLen;
	s[0] = (uint8_t)qmiType;
	ioQcomQmuxWr16(s + 1, txn);
	ioQcomQmuxWr16(s + 3, msgId);
	ioQcomQmuxWr16(s + 5, body);
	if (qmiType == kIOQcomQmuxTypeResponse) {
		t += ioQcomQmuxWriteResultTlv(t, error);
	}
	if (tlvs && tlvLen > 0u) {
		memcpy(t, tlvs, tlvLen);
	}
	return total;
}

static inline uint32_t
ioQcomQmuxAnswerRequest(const uint8_t *reqSdu, uint32_t service, uint32_t cid, uint32_t error,
    const uint8_t *tlvs, uint32_t tlvLen, uint8_t *out, uint32_t room)
{
	return ioQcomQmuxBuildServiceMsg(kIOQcomQmuxTypeResponse,
	    ioQcomQmuxRd16(reqSdu + 1), ioQcomQmuxRd16(reqSdu + 3),
	    service, cid, error, tlvs, tlvLen, out, room);
}

static inline uint32_t
ioQcomQmuxBuildIndication(uint32_t msgId, uint32_t service, uint32_t cid,
    const uint8_t *tlvs, uint32_t tlvLen, uint8_t *out, uint32_t room)
{
	return ioQcomQmuxBuildServiceMsg(kIOQcomQmuxTypeIndication,
	    0u, msgId, service, cid, 0u, tlvs, tlvLen, out, room);
}

/*
 * Strip Apple vendor TLVs (>= 0x80) from outbound NAS (0x03) and WDS (0x01) QMI SDUs
 * so Qualcomm MPSS does not reject NAS_INDICATION_REGISTER (0x0003) with QMI_ERR_MISSING_ARG (17)
 * or reject WDS profile/attach requests with unknown Apple TLV tags.
 * Returns the cleaned SDU byte length (0 only on malformed input/overflow).
 */
static inline bool
ioQcomBbIsAppleVendorTlv(uint32_t service, uint16_t msgId, uint8_t tlvType)
{
	if (tlvType < 0x80u) return false;
	if (service == kIOQcomQmuxSvcNas) {
		/* On NAS_INDICATION_REGISTER (0x0003), any >=0x80 TLV is an Apple extension that
		 * causes MPSS to reject with QMI_ERR_MISSING_ARG (17). On other NAS messages, strip
		 * only the known Apple >=0x80 vendor TLV whitelist so standard QMI extensions pass. */
		if (msgId == 0x0003u) return true;
		switch (tlvType) {
		case 0xa0u: case 0xa1u: case 0xa2u: case 0xa3u:
		case 0xa4u: case 0xa6u: case 0xafu: case 0xb0u:
		case 0xb2u: case 0xc0u: case 0xd1u: case 0xe0u:
			return true;
		default:
			return false;
		}
	}
	if (service == kIOQcomQmuxSvcWds) {
		switch (tlvType) {
		case 0x90u: case 0x91u: case 0x9bu: case 0x9cu:
		case 0xa1u: case 0xa2u: case 0xaau: case 0xaeu:
		case 0xafu: case 0xbdu: case 0xc1u: case 0xc2u:
		case 0xd0u: case 0xd1u: case 0xddu:
			return true;
		default:
			return false;
		}
	}
	return false;
}

static inline uint32_t
ioQcomBbStripAppleTlvs(uint32_t service, const uint8_t *sdu, uint32_t n,
    uint8_t *outBuf, uint32_t outCap, uint32_t *strippedCountOut = nullptr)
{
	if (strippedCountOut) *strippedCountOut = 0u;
	if (!sdu || !outBuf || n < kIOQcomQmuxSduHdrLen || n > outCap) return 0u;
	const uint16_t msgId = ioQcomQmuxRd16(sdu + 3u);
	const uint16_t inTlvLen = ioQcomQmuxRd16(sdu + 5u);
	if (kIOQcomQmuxSduHdrLen + (uint32_t)inTlvLen > n) {
		memcpy(outBuf, sdu, n);
		return n;
	}
	memcpy(outBuf, sdu, kIOQcomQmuxSduHdrLen);
	uint32_t w = kIOQcomQmuxSduHdrLen;
	uint32_t off = kIOQcomQmuxSduHdrLen;
	const uint32_t end = kIOQcomQmuxSduHdrLen + (uint32_t)inTlvLen;
	uint32_t stripped = 0u;
	while (off + 3u <= end) {
		const uint8_t t = sdu[off];
		const uint16_t l = ioQcomQmuxRd16(sdu + off + 1u);
		if (off + 3u + (uint32_t)l > end) {
			/* Malformed TLV stream: fall back to verbatim copy. */
			memcpy(outBuf, sdu, n);
			if (strippedCountOut) *strippedCountOut = 0u;
			return n;
		}
		if (ioQcomBbIsAppleVendorTlv(service, msgId, t)) {
			stripped++;
		} else {
			if (w + 3u + (uint32_t)l > outCap) return 0u;
			memcpy(outBuf + w, sdu + off, 3u + (uint32_t)l);
			w += 3u + (uint32_t)l;
		}
		off += 3u + (uint32_t)l;
	}
	ioQcomQmuxWr16(outBuf + 5u, w - kIOQcomQmuxSduHdrLen);
	if (strippedCountOut) *strippedCountOut = stripped;
	return w;
}

/*
 * Prepare an outbound NAS request from host client `clientSlot` for multiplexed TX.
 * Strips Apple >=0x80 vendor TLVs, returns the cleaned SDU length in *outLenOut,
 * and returns the upstream QRTR local port (kIOQcomNasMuxPortBase + sub) or 0 on drop/local reply.
 * Sets *localSuccessOut = true when BIND_SUBSCRIPTION (0x0045) is already cached or when
 * NAS_INDICATION_REGISTER (0x0003) contains only stripped Apple vendor TLVs.
 */
static inline uint32_t
ioQcomNasMuxPrepareTx(IOQcomQmuxBridge *b, uint32_t clientSlot, uint32_t channel, uint32_t cid,
    const uint8_t *sdu, uint32_t n, uint32_t nowMs, uint8_t *outBuf, uint32_t outCap,
    bool *localSuccessOut, uint32_t *outLenOut = nullptr, uint32_t *strippedCountOut = nullptr)
{
	if (localSuccessOut) *localSuccessOut = false;
	if (outLenOut) *outLenOut = 0u;
	if (strippedCountOut) *strippedCountOut = 0u;
	if (!b || !sdu || !outBuf || n < kIOQcomQmuxSduHdrLen || n > outCap ||
	    clientSlot >= kIOQcomQmuxMaxClients) {
		return 0u;
	}
	const uint16_t msgId = ioQcomQmuxRd16(sdu + 3);
	const uint16_t origTxn = ioQcomQmuxRd16(sdu + 1);

	/* NAS_BIND_SUBSCRIPTION (0x0045): record slot's subscription and cache upstream bind. */
	if (msgId == 0x0045u) {
		uint32_t vlen = 0u;
		const uint8_t *v = ioQcomQmuxFindTlv(sdu + kIOQcomQmuxSduHdrLen,
		    ioQcomQmuxRd16(sdu + 5), 0x01u, &vlen);
		const uint8_t sub = (v && vlen >= 1u && v[0] == 1u) ? 1u : 0u;
		b->nasSub[clientSlot] = sub;
		if (b->nasMuxBound[sub]) {
			if (localSuccessOut) *localSuccessOut = true;
			return 0u;
		}
		b->nasMuxBound[sub] = 1u;
	}

	const uint8_t sub = (b->nasSub[clientSlot] < kIOQcomNasMuxSubs) ? b->nasSub[clientSlot] : 0u;
	uint32_t stripped = 0u;
	const uint32_t cleanLen = ioQcomBbStripAppleTlvs(kIOQcomQmuxSvcNas, sdu, n, outBuf, outCap, &stripped);
	if (cleanLen < kIOQcomQmuxSduHdrLen) return 0u;
	if (strippedCountOut) *strippedCountOut = stripped;

	/* NAS_INDICATION_REGISTER (0x0003): if emptied by Apple TLV strip -> local SUCCESS;
	 * otherwise keep monotonic OR-union of standard 1-byte indication flags (< 0x80). */
	if (msgId == 0x0003u) {
		const uint16_t ctlen = ioQcomQmuxRd16(outBuf + 5u);
		if (ctlen == 0u && stripped > 0u) {
			if (localSuccessOut) *localSuccessOut = true;
			return 0u;
		}
		uint32_t off = kIOQcomQmuxSduHdrLen;
		const uint32_t end = kIOQcomQmuxSduHdrLen + (uint32_t)ctlen;
		while (off + 3u <= end && off + 3u <= cleanLen) {
			const uint8_t t = outBuf[off];
			const uint16_t l = ioQcomQmuxRd16(outBuf + off + 1u);
			if (off + 3u + l > end || off + 3u + l > cleanLen) break;
			if (l == 1u && t >= 0x10u && t < 0x80u) {
				if (outBuf[off + 3u] != 0u) b->nasIndOn[sub][t] = 1u;
				else if (b->nasIndOn[sub][t] != 0u) outBuf[off + 3u] = 1u;
			}
			off += 3u + l;
		}
	}

	uint32_t pi = kIOQcomNasMuxPendMax;
	uint32_t oldest = 0u;
	for (uint32_t i = 0u; i < kIOQcomNasMuxPendMax; ++i) {
		if (!b->nasPend[i].used) { pi = i; break; }
		if (b->nasPend[i].sentMs < b->nasPend[oldest].sentMs) oldest = i;
	}
	if (pi == kIOQcomNasMuxPendMax) pi = oldest;

	if (++b->nasMuxNextTxn == 0u) b->nasMuxNextTxn = 1u;
	const uint16_t mtxn = b->nasMuxNextTxn;
	ioQcomQmuxWr16(outBuf + 1, mtxn);

	b->nasPend[pi].used    = 1u;
	b->nasPend[pi].channel = (uint8_t)channel;
	b->nasPend[pi].cid     = (uint8_t)cid;
	b->nasPend[pi].sub     = sub;
	b->nasPend[pi].muxTxn  = mtxn;
	b->nasPend[pi].origTxn = origTxn;
	b->nasPend[pi].msgId   = msgId;
	b->nasPend[pi].sentMs  = nowMs;
	if (outLenOut) *outLenOut = cleanLen;
	return kIOQcomNasMuxPortBase + (uint32_t)sub;
}

/*
 * Match an incoming NAS RESPONSE from upstream mux port `kIOQcomNasMuxPortBase + sub`.
 * Returns true if matched and fills `outChannel`, `outCid`, and restores `origTxn` in `sduBuf`.
 */
static inline bool
ioQcomNasMuxMatchResponse(IOQcomQmuxBridge *b, uint8_t sub, uint8_t *sduBuf, uint32_t n,
    uint8_t *outChannel, uint8_t *outCid)
{
	if (!b || !sduBuf || n < kIOQcomQmuxSduHdrLen || sduBuf[0] != kIOQcomQmuxTypeResponse) {
		return false;
	}
	const uint16_t mtxn = ioQcomQmuxRd16(sduBuf + 1);
	for (uint32_t i = 0u; i < kIOQcomNasMuxPendMax; ++i) {
		IOQcomNasMuxPending &p = b->nasPend[i];
		if (!p.used || p.sub != sub || p.muxTxn != mtxn) continue;
		ioQcomQmuxWr16(sduBuf + 1, p.origTxn);
		if (outChannel) *outChannel = p.channel;
		if (outCid)     *outCid     = p.cid;
		p.used = 0u;
		return true;
	}
	return false;
}

#endif /* IOQCOM_BASEBAND_QMUX_H */
