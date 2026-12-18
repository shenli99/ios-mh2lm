/*
 * Pure-logic register codec, safety clamps, and V0 probe formatting for the
 * Dongwoon Anatech DW7800 PCM-FIFO LRA haptic driver (I2C 0x59) and shared
 * QUPv3_0 SE4 I2C bus Cirrus Logic CS35L41 IDs (0x40/0x41) on LG G8X (mh2lm).
 *
 * Strictly zero IOKit / XNU headers so host ASan+UBSan and mutation tests can
 * include this file directly.
 */
#ifndef IOQCOM_DW7800_CODEC_H
#define IOQCOM_DW7800_CODEC_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

/* Verified DW7800 register map (drivers/tspdrv/dw7800/ImmVibeSPI.c). */
enum : uint8_t {
	kDw7800I2cAddrDefault   = 0x59u,
	kDw7800RegIcInfo        = 0x00u, /* RO: expected 0xF8 */
	kDw7800RegIcVersion     = 0x01u, /* RO */
	kDw7800RegStatus        = 0x02u, /* RO */
	kDw7800RegFifoFullness  = 0x03u, /* RO: bytes in 86-byte FIFO */
	kDw7800RegHapticData    = 0x04u, /* WO: signed 8-bit 8 kHz PCM stream */
	kDw7800RegSwReset       = 0x05u, /* WO: write 0x01 */
	kDw7800RegTimingSet     = 0x06u, /* WO: (htime << 4) | freq = 0x20 */
	kDw7800RegLdoLevel      = 0x07u, /* WO: stock mh2lm = 0x08 (2.8 V) */
	kDw7800RegHwResetDis    = 0x08u, /* WO: write 0x00 to enable output */
	kDw7800RegPacketSize    = 0x09u, /* RO */

	kDw7800ExpectedIcInfo   = 0xf8u,
	kDw7800Timing8kHz10ms   = 0x20u, /* htime=2 (10 ms standby), freq=0 (8 kHz) */
	kDw7800Ldo2p6V          = 0x07u, /* conservative bring-up cap (2.6 V) */
	kDw7800Ldo2p8VMax       = 0x08u, /* stock mh2lm LDO hard cap (2.8 V) */
};

enum : uint32_t {
	kDw7800FifoHardwareCap  = 86u,
	kDw7800FifoTargetBytes  = 80u,
	kDw7800I2cMaxPayload    = 31u,   /* 32 B max I2C write minus 1 B reg addr */
	kDw7800SampleRateHz     = 8000u,
	kDw7800ResonantHz       = 150u,
	kDw7800MaxBurstMs       = 60000u,

	/* Shared QUPv3_0 SE4 I2C Cirrus Logic CS35L41 read-only ID constants */
	kCs35l41I2cAddrLeft     = 0x40u,
	kCs35l41I2cAddrRight    = 0x41u,
	kCs35l41ResetGpio       = 36u,
	kCs35l41RegDevid        = 0x00000000u,
	kCs35l41RegRevid        = 0x00000004u,
	kCs35l41DevidMask       = 0x00ffffffu,
	kCs35l41DevidL41        = 0x00035a40u,
	kCs35l41DevidL41R       = 0x00035a41u,
};

struct IOQcomDw7800ProbeSnapshot {
	bool     probed;
	bool     busOpened;
	bool     dwAck;
	bool     dwIdValid;
	bool     clkRestored;
	bool     pinRestored;
	int32_t  openRc;
	int32_t  dwRc;
	uint32_t wrapVer;
	uint32_t seProto;
	uint32_t seFwVer;
	uint32_t fifoDisable;
	uint32_t smmuCb;
	uint32_t smmuSmr;
	uint32_t smmuSmrSe;
	uint8_t  icInfo;
	uint8_t  icVersion;
	uint8_t  status;
	uint8_t  fifoFullness;
	uint8_t  packetSize;
	uint8_t  gpio36Out;
	uint8_t  gpio36High;
	uint8_t  gpio36Func;
	int32_t  csLeftRc;
	uint32_t csLeftDevid;
	int32_t  csRightRc;
	uint32_t csRightDevid;
	uint32_t probeAttempts;
};

static inline bool
ioQcomDw7800IsValidIcInfo(uint8_t val)
{
	return val == kDw7800ExpectedIcInfo;
}

/* Enforce hard PCB LDO ceiling: never exceed stock mh2lm 2.8 V (0x08). */
static inline uint8_t
ioQcomDw7800ClampLdoLevel(uint8_t requested)
{
	if (requested == 0u) return kDw7800Ldo2p6V;
	if (requested > kDw7800Ldo2p8VMax) return kDw7800Ldo2p8VMax;
	return requested;
}

/* Clamp requested continuous vibration duration to hard safety limit. */
static inline uint32_t
ioQcomDw7800ClampBurstMs(uint32_t requestedMs)
{
	if (requestedMs > kDw7800MaxBurstMs) return kDw7800MaxBurstMs;
	return requestedMs;
}

/*
 * Compute safe I2C FIFO write payload length (<= 31 B) that never pushes
 * DW7800 FIFO fullness past kDw7800FifoTargetBytes (80 < 86 hardware limit).
 */
static inline uint32_t
ioQcomDw7800ComputeFifoChunk(uint8_t fifoFullness, uint32_t remainingSamples)
{
	if (remainingSamples == 0u) return 0u;
	if ((uint32_t)fifoFullness >= kDw7800FifoTargetBytes) return 0u;
	uint32_t room = kDw7800FifoTargetBytes - (uint32_t)fifoFullness;
	uint32_t chunk = remainingSamples;
	if (chunk > room) chunk = room;
	if (chunk > kDw7800I2cMaxPayload) chunk = kDw7800I2cMaxPayload;
	return chunk;
}

static inline void
ioQcomCs35l41EncodeRegAddrBe32(uint32_t reg, uint8_t out[4])
{
	if (!out) return;
	out[0] = (uint8_t)((reg >> 24) & 0xffu);
	out[1] = (uint8_t)((reg >> 16) & 0xffu);
	out[2] = (uint8_t)((reg >> 8) & 0xffu);
	out[3] = (uint8_t)(reg & 0xffu);
}

static inline uint32_t
ioQcomCs35l41DecodeValBe32(const uint8_t in[4])
{
	if (!in) return 0u;
	return ((uint32_t)in[0] << 24) |
	       ((uint32_t)in[1] << 16) |
	       ((uint32_t)in[2] << 8) |
	       (uint32_t)in[3];
}

static inline bool
ioQcomCs35l41IsValidDevid(uint32_t raw)
{
	uint32_t id = raw & kCs35l41DevidMask;
	return (id == kCs35l41DevidL41) || (id == kCs35l41DevidL41R);
}

/* Format bounded (<= 220 B) telemetry summary for SWEET log & debug.sweet_haptics. */
static inline size_t
ioQcomDw7800FormatProbeSummary(const IOQcomDw7800ProbeSnapshot *s, char *buf, size_t bufLen)
{
	if (!s || !buf || bufLen == 0u) return 0u;
	int n = snprintf(buf, bufLen,
	    "probed=%u bus=%u rc=%d dw=%d/%#x(v=%#x,st=%#x,fifo=%u,ok=%u) "
	    "se=%u/%u/fd=%#x g36=%u/%u/%u csL=%d/%#x csR=%d/%#x rest=%u/%u try=%u",
	    s->probed ? 1u : 0u,
	    s->busOpened ? 1u : 0u,
	    (int)s->openRc,
	    (int)s->dwRc,
	    (unsigned)s->icInfo,
	    (unsigned)s->icVersion,
	    (unsigned)s->status,
	    (unsigned)s->fifoFullness,
	    s->dwIdValid ? 1u : 0u,
	    (unsigned)s->seProto,
	    (unsigned)s->seFwVer,
	    (unsigned)s->fifoDisable,
	    (unsigned)s->gpio36Func,
	    (unsigned)s->gpio36Out,
	    (unsigned)s->gpio36High,
	    (int)s->csLeftRc,
	    (unsigned)(s->csLeftDevid & kCs35l41DevidMask),
	    (int)s->csRightRc,
	    (unsigned)(s->csRightDevid & kCs35l41DevidMask),
	    s->clkRestored ? 1u : 0u,
	    s->pinRestored ? 1u : 0u,
	    (unsigned)s->probeAttempts);
	if (n < 0) {
		buf[0] = '\0';
		return 0u;
	}
	if ((size_t)n >= bufLen) {
		buf[bufLen - 1u] = '\0';
		return bufLen - 1u;
	}
	return (size_t)n;
}

#endif /* IOQCOM_DW7800_CODEC_H */
