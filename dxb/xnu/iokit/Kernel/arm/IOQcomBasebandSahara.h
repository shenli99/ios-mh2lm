/*
 * IOQcomBasebandSahara.h - Pure-logic Fake BHI registers & Sahara device end
 * for iOS 16 iPhone10,3 (Mav17) BBUpdater / libETLSAH.
 *
 * SM8150 MPSS already runs its own QTEE-authenticated firmware (IOQcomPIL PAS 4);
 * this state machine serves Mav17 ChipId (0x0003b0e1), unfused default PK hash,
 * and consumes BBUpdater's SBL1 (image 0x15) transfer cleanly without touching HW.
 */
#ifndef IOQCOM_BASEBAND_SAHARA_H
#define IOQCOM_BASEBAND_SAHARA_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum : uint32_t {
	kIOQcomSaharaHello        = 0x01u,
	kIOQcomSaharaHelloResp    = 0x02u,
	kIOQcomSaharaReadData     = 0x03u,
	kIOQcomSaharaEndImageTx   = 0x04u,
	kIOQcomSaharaDone         = 0x05u,
	kIOQcomSaharaDoneResp     = 0x06u,
	kIOQcomSaharaReset        = 0x07u,
	kIOQcomSaharaResetResp    = 0x08u,
	kIOQcomSaharaCommandReady = 0x0bu,
	kIOQcomSaharaSwitchMode   = 0x0cu,
	kIOQcomSaharaExecute      = 0x0du,
	kIOQcomSaharaExecuteResp  = 0x0eu,
	kIOQcomSaharaExecuteData  = 0x0fu,

	kIOQcomSaharaModeImagePending = 0u,
	kIOQcomSaharaModeComplete     = 1u,
	kIOQcomSaharaModeCommand      = 3u,

	kIOQcomSaharaExecSerial = 1u,
	kIOQcomSaharaExecHwId   = 2u,

	/* Mav17 (iPhone10,3) ChipId and non-identifying synthetic serial. */
	kIOQcomBbMav17ChipId = 0x0003b0e1u,
	kIOQcomBbSynthSerial = 0x0c0ac42bu,

	kIOQcomSaharaVersion        = 2u,
	kIOQcomSaharaVersionCompat  = 1u,
	kIOQcomSaharaMaxCmd         = 0x400u,
	kIOQcomSaharaElfProbeBytes  = 64u,
	kIOQcomSaharaMaxPhdrs       = 64u,
	kIOQcomSaharaMaxImages      = 8u,
	kIOQcomSaharaPacketMax      = 48u,
	kIOQcomSaharaImageSbl1      = 0x15u,
};

/*
 * Unfused default PK hash (BBULoader::create). Any other hash marks the modem
 * as fused and makes BBUpdater abort with kBBUReturnUnPersonalizedImageError.
 */
static const uint8_t kIOQcomBbDefaultPkHash[32] = {
	0xcc, 0x31, 0x53, 0xa8, 0x02, 0x93, 0x93, 0x9b,
	0x90, 0xd0, 0x2d, 0x3b, 0xf8, 0xb2, 0x3e, 0x02,
	0x92, 0xe4, 0x52, 0xfe, 0xf6, 0x62, 0xc7, 0x49,
	0x98, 0x42, 0x1a, 0xda, 0xd4, 0x2a, 0x38, 0x0f,
};

enum IOQcomSaharaState : uint32_t {
	kIOQcomSaharaIdle = 0u,
	kIOQcomSaharaWaitHelloResp,
	kIOQcomSaharaWaitElf,
	kIOQcomSaharaWaitPhdrs,
	kIOQcomSaharaWaitSegment,
	kIOQcomSaharaWaitDone,
	kIOQcomSaharaFinished,
	kIOQcomSaharaFailed,
	kIOQcomSaharaCommand,
};

struct IOQcomSaharaOut {
	uint32_t count;
	uint32_t len[2];
	uint8_t  data[2][kIOQcomSaharaPacketMax];
};

struct IOQcomSaharaDevice {
	IOQcomSaharaState state;
	uint32_t images[kIOQcomSaharaMaxImages];
	uint32_t imageCount;
	uint32_t imageIndex;
	uint32_t chunk;
	uint32_t hostMode;
	uint32_t hostStatus;
	uint32_t lastCommand;
	uint32_t lastExecute;
	uint32_t executes;
	uint32_t elf64;
	uint32_t phoff;
	uint32_t phnum;
	uint32_t phentsize;
	uint32_t segOffset[kIOQcomSaharaMaxPhdrs];
	uint32_t segSize[kIOQcomSaharaMaxPhdrs];
	uint32_t segments;
	uint32_t segment;
	uint32_t readOffset;
	uint32_t readRemaining;
	uint32_t expect;
	uint32_t have;
	uint8_t  keep[kIOQcomSaharaMaxPhdrs * 56u];
	uint64_t bytes;
	uint32_t requests;
};

static inline void
ioQcomSaharaPut32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t
ioQcomSaharaGet32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
ioQcomSaharaGet64(const uint8_t *p)
{
	return (uint64_t)ioQcomSaharaGet32(p) |
	       ((uint64_t)ioQcomSaharaGet32(p + 4) << 32);
}

/* Fake BHI register read (AppleBasebandPCIInterface method 5). */
static inline void
ioQcomBbReadBhiRegister(uint32_t reg, uint8_t *out, uint32_t size)
{
	if (!out || size == 0u) return;
	memset(out, 0, size);
	if (reg == 0u && size >= 4u) {
		ioQcomSaharaPut32(out, kIOQcomBbSynthSerial);
	} else if (reg == 3u && size >= 8u) {
		ioQcomSaharaPut32(out + 4, kIOQcomBbMav17ChipId);
	} else if (reg == 4u) {
		uint32_t n = (size < sizeof(kIOQcomBbDefaultPkHash))
		    ? size : (uint32_t)sizeof(kIOQcomBbDefaultPkHash);
		memcpy(out, kIOQcomBbDefaultPkHash, n);
	}
}

static inline uint8_t *
ioQcomSaharaPushPkt(IOQcomSaharaOut *o, uint32_t cmd, uint32_t length)
{
	uint8_t *p = o->data[o->count];
	memset(p, 0, kIOQcomSaharaPacketMax);
	ioQcomSaharaPut32(p + 0, cmd);
	ioQcomSaharaPut32(p + 4, length);
	o->len[o->count++] = length;
	return p;
}

static inline void
ioQcomSaharaEmitHello(IOQcomSaharaOut *o, uint32_t mode)
{
	uint8_t *p = ioQcomSaharaPushPkt(o, kIOQcomSaharaHello, 0x30u);
	ioQcomSaharaPut32(p + 8,  kIOQcomSaharaVersion);
	ioQcomSaharaPut32(p + 12, kIOQcomSaharaVersionCompat);
	ioQcomSaharaPut32(p + 16, kIOQcomSaharaMaxCmd);
	ioQcomSaharaPut32(p + 20, mode);
}

static inline uint32_t
ioQcomSaharaExecLen(uint32_t cmd)
{
	if (cmd == kIOQcomSaharaExecHwId) return 8u;
	if (cmd == kIOQcomSaharaExecSerial) return 4u;
	return 0u;
}

static inline void
ioQcomSaharaEmitRead(IOQcomSaharaDevice *d, IOQcomSaharaOut *o, uint32_t off, uint32_t len)
{
	uint8_t *p = ioQcomSaharaPushPkt(o, kIOQcomSaharaReadData, 0x14u);
	ioQcomSaharaPut32(p + 8,  d->images[d->imageIndex]);
	ioQcomSaharaPut32(p + 12, off);
	ioQcomSaharaPut32(p + 16, len);
	d->expect = len;
	d->have = 0u;
	d->requests++;
}

static inline void
ioQcomSaharaInit(IOQcomSaharaDevice *d, const uint32_t *images, uint32_t count, uint32_t chunk)
{
	if (!d) return;
	memset(d, 0, sizeof(*d));
	if (count > kIOQcomSaharaMaxImages) count = kIOQcomSaharaMaxImages;
	for (uint32_t i = 0u; i < count; ++i) {
		d->images[i] = images ? images[i] : kIOQcomSaharaImageSbl1;
	}
	d->imageCount = count;
	d->chunk = chunk ? chunk : 0x10000u;
}

static inline void
ioQcomSaharaStart(IOQcomSaharaDevice *d, IOQcomSaharaOut *o)
{
	if (!d || !o) return;
	o->count = 0u;
	d->imageIndex = 0u;
	d->state = (d->imageCount > 0u) ? kIOQcomSaharaWaitHelloResp : kIOQcomSaharaFailed;
	if (d->imageCount > 0u) {
		ioQcomSaharaEmitHello(o, kIOQcomSaharaModeImagePending);
	}
}

static inline void
ioQcomSaharaNextReq(IOQcomSaharaDevice *d, IOQcomSaharaOut *o)
{
	while (d->readRemaining == 0u && d->segment < d->segments) {
		d->readOffset = d->segOffset[d->segment];
		d->readRemaining = d->segSize[d->segment];
		d->segment++;
	}
	if (d->readRemaining > 0u) {
		const uint32_t n = (d->readRemaining < d->chunk) ? d->readRemaining : d->chunk;
		ioQcomSaharaEmitRead(d, o, d->readOffset, n);
		d->readOffset += n;
		d->readRemaining -= n;
		d->state = kIOQcomSaharaWaitSegment;
		return;
	}
	uint8_t *p = ioQcomSaharaPushPkt(o, kIOQcomSaharaEndImageTx, 0x10u);
	ioQcomSaharaPut32(p + 8,  d->images[d->imageIndex]);
	ioQcomSaharaPut32(p + 12, 0u);
	d->state = kIOQcomSaharaWaitDone;
}

static inline void
ioQcomSaharaParseElf(IOQcomSaharaDevice *d, IOQcomSaharaOut *o)
{
	const uint8_t *h = d->keep;
	d->segments = 0u;
	d->segment = 0u;
	d->readRemaining = 0u;
	if (h[0] != 0x7fu || h[1] != 'E' || h[2] != 'L' || h[3] != 'F' ||
	    (h[4] != 1u && h[4] != 2u)) {
		ioQcomSaharaNextReq(d, o);
		return;
	}
	d->elf64 = (h[4] == 2u) ? 1u : 0u;
	d->phoff = d->elf64 ? (uint32_t)ioQcomSaharaGet64(h + 0x20) : ioQcomSaharaGet32(h + 0x1c);
	d->phentsize = d->elf64
	    ? (uint32_t)(h[0x36] | ((uint32_t)h[0x37] << 8))
	    : (uint32_t)(h[0x2a] | ((uint32_t)h[0x2b] << 8));
	d->phnum = d->elf64
	    ? (uint32_t)(h[0x38] | ((uint32_t)h[0x39] << 8))
	    : (uint32_t)(h[0x2c] | ((uint32_t)h[0x2d] << 8));
	if (d->phnum == 0u || d->phnum > kIOQcomSaharaMaxPhdrs ||
	    d->phentsize != (d->elf64 ? 56u : 32u)) {
		ioQcomSaharaNextReq(d, o);
		return;
	}
	ioQcomSaharaEmitRead(d, o, d->phoff, d->phnum * d->phentsize);
	d->state = kIOQcomSaharaWaitPhdrs;
}

static inline void
ioQcomSaharaParsePhdrs(IOQcomSaharaDevice *d, IOQcomSaharaOut *o)
{
	for (uint32_t i = 0u; i < d->phnum; ++i) {
		const uint8_t *e = d->keep + i * d->phentsize;
		const uint32_t off = d->elf64 ? (uint32_t)ioQcomSaharaGet64(e + 8) : ioQcomSaharaGet32(e + 4);
		const uint32_t sz  = d->elf64 ? (uint32_t)ioQcomSaharaGet64(e + 32) : ioQcomSaharaGet32(e + 16);
		if (sz == 0u) continue;
		d->segOffset[d->segments] = off;
		d->segSize[d->segments++] = sz;
	}
	ioQcomSaharaNextReq(d, o);
}

static inline uint32_t
ioQcomSaharaReceive(IOQcomSaharaDevice *d, const uint8_t *in, uint32_t n, IOQcomSaharaOut *o)
{
	if (!d || !o) return n;
	o->count = 0u;
	if (!in || n == 0u) return 0u;

	if (d->state == kIOQcomSaharaWaitElf ||
	    d->state == kIOQcomSaharaWaitPhdrs ||
	    d->state == kIOQcomSaharaWaitSegment) {
		const uint32_t rem = d->expect - d->have;
		const uint32_t take = (n < rem) ? n : rem;
		if (d->state != kIOQcomSaharaWaitSegment &&
		    d->have + take <= (uint32_t)sizeof(d->keep)) {
			memcpy(d->keep + d->have, in, take);
		}
		d->have += take;
		d->bytes += take;
		if (d->have == d->expect) {
			if (d->state == kIOQcomSaharaWaitElf) {
				ioQcomSaharaParseElf(d, o);
			} else if (d->state == kIOQcomSaharaWaitPhdrs) {
				ioQcomSaharaParsePhdrs(d, o);
			} else {
				ioQcomSaharaNextReq(d, o);
			}
		}
		return take;
	}

	if (n < 8u) {
		d->state = kIOQcomSaharaFailed;
		return n;
	}
	const uint32_t cmd = ioQcomSaharaGet32(in + 0);
	const uint32_t len = ioQcomSaharaGet32(in + 4);
	d->lastCommand = cmd;
	if (len < 8u || len > n) {
		d->state = kIOQcomSaharaFailed;
		return n;
	}
	if (cmd == kIOQcomSaharaReset) {
		ioQcomSaharaPushPkt(o, kIOQcomSaharaResetResp, 8u);
		d->state = kIOQcomSaharaIdle;
		return len;
	}
	if (d->state == kIOQcomSaharaWaitHelloResp &&
	    cmd == kIOQcomSaharaHelloResp && len >= 0x18u) {
		d->hostStatus = ioQcomSaharaGet32(in + 16);
		d->hostMode = ioQcomSaharaGet32(in + 20);
		if (d->hostStatus != 0u) {
			d->state = kIOQcomSaharaFailed;
			return len;
		}
		if (d->hostMode == kIOQcomSaharaModeCommand) {
			ioQcomSaharaPushPkt(o, kIOQcomSaharaCommandReady, 8u);
			d->state = kIOQcomSaharaCommand;
			return len;
		}
		if (d->hostMode != kIOQcomSaharaModeImagePending &&
		    d->hostMode != kIOQcomSaharaModeComplete) {
			d->state = kIOQcomSaharaFailed;
			return len;
		}
		ioQcomSaharaEmitRead(d, o, 0u, kIOQcomSaharaElfProbeBytes);
		d->state = kIOQcomSaharaWaitElf;
		return len;
	}
	if (d->state == kIOQcomSaharaCommand && len >= 0x0cu) {
		const uint32_t arg = ioQcomSaharaGet32(in + 8);
		if (cmd == kIOQcomSaharaExecute) {
			uint8_t *p = ioQcomSaharaPushPkt(o, kIOQcomSaharaExecuteResp, 0x10u);
			ioQcomSaharaPut32(p + 8,  arg);
			ioQcomSaharaPut32(p + 12, ioQcomSaharaExecLen(arg));
			d->lastExecute = arg;
			d->executes++;
			return len;
		}
		if (cmd == kIOQcomSaharaExecuteData) {
			const uint32_t dataLen = ioQcomSaharaExecLen(arg);
			if (dataLen > 0u) {
				uint8_t *p = o->data[o->count];
				memset(p, 0, kIOQcomSaharaPacketMax);
				if (arg == kIOQcomSaharaExecHwId) {
					ioQcomSaharaPut32(p + 4, kIOQcomBbMav17ChipId);
				} else {
					ioQcomSaharaPut32(p + 0, kIOQcomBbSynthSerial);
				}
				o->len[o->count++] = dataLen;
			}
			return len;
		}
		if (cmd == kIOQcomSaharaSwitchMode) {
			ioQcomSaharaEmitHello(o, arg);
			d->state = kIOQcomSaharaWaitHelloResp;
			return len;
		}
	}
	if (d->state == kIOQcomSaharaWaitDone && cmd == kIOQcomSaharaDone) {
		const bool isLast = (d->imageIndex + 1u >= d->imageCount);
		uint8_t *p = ioQcomSaharaPushPkt(o, kIOQcomSaharaDoneResp, 0x0cu);
		ioQcomSaharaPut32(p + 8, isLast ? 1u : 0u);
		if (isLast) {
			d->state = kIOQcomSaharaFinished;
		} else {
			d->imageIndex++;
			ioQcomSaharaEmitHello(o, kIOQcomSaharaModeImagePending);
			d->state = kIOQcomSaharaWaitHelloResp;
		}
		return len;
	}
	d->state = kIOQcomSaharaFailed;
	return len;
}

#endif /* IOQCOM_BASEBAND_SAHARA_H */
