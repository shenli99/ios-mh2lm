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
	kDw7800SinePeriod       = 53u,   /* 8000 / 53 = 150.94 Hz (mh2lm LRA resonance) */
	kDw7800MaxAmplitude     = 127u,
	kDw7800DefaultAmplitude = 94u,   /* stock ro.vendor.lge.vib_magnitude_index[5] */
	kDw7800MaxBurstMs       = 60000u,
	kDw7800MaxPulseTestMs   = 500u,
	kDw7800MaxPatternSegs   = 32u,
	kDw7800RampSamples      = 24u,   /* 3 ms soft attack/brake envelope */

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
	/* V1 runtime haptics telemetry */
	uint32_t pulsesStarted;
	uint32_t samplesSent;
	uint32_t i2cWrites;
	uint32_t writeErrors;
	uint32_t maxFifoSeen;
	uint32_t safetyStops;
	bool     hwInitialized;
	bool     busHeld;
	bool     playing;
};

struct IOQcomDw7800Segment {
	bool     active;
	uint32_t durationMs;
};

struct IOQcomDw7800Pattern {
	IOQcomDw7800Segment segs[kDw7800MaxPatternSegs];
	uint32_t            segCount;
	uint32_t            curSeg;
	uint32_t            segSamplesDone;
	uint32_t            segSamplesTotal;
	uint32_t            totalSamplesDone;
	uint32_t            maxTotalSamples;
	uint8_t             amplitude;
	bool                repeat;
	bool                active;
};

/*
 * 53-sample full sine period at 8 kHz (150.94 Hz, peak +-127) matching the
 * stock LG G8X DW7800 LRA resonance (ImmVibeSPI.c moisture_data_buf).
 */
static const int8_t kDw7800Sine53[kDw7800SinePeriod] = {
	   0,   15,   30,   44,   58,   71,   83,   94,  103,  111,
	 118,  123,  126,  127,  126,  124,  120,  114,  107,   98,
	  88,   77,   65,   51,   37,   22,    7,   -7,  -22,  -37,
	 -51,  -65,  -77,  -88,  -98, -107, -114, -120, -124, -126,
	-127, -126, -123, -118, -111, -103,  -94,  -83,  -71,  -58,
	 -44,  -30,  -15
};

static inline uint32_t
ioQcomDw7800ClampBurstMs(uint32_t requestedMs)
{
	if (requestedMs > kDw7800MaxBurstMs) return kDw7800MaxBurstMs;
	return requestedMs;
}

static inline uint8_t
ioQcomDw7800ClampAmplitude(uint32_t requested)
{
	if (requested > kDw7800MaxAmplitude) return (uint8_t)kDw7800MaxAmplitude;
	return (uint8_t)requested;
}

static inline uint32_t
ioQcomDw7800MsToSamples(uint32_t ms)
{
	uint32_t clamped = ioQcomDw7800ClampBurstMs(ms);
	return clamped * (kDw7800SampleRateHz / 1000u);
}

static inline void
ioQcomDw7800PatternReset(IOQcomDw7800Pattern *p)
{
	if (!p) return;
	p->segCount = 0u;
	p->curSeg = 0u;
	p->segSamplesDone = 0u;
	p->segSamplesTotal = 0u;
	p->totalSamplesDone = 0u;
	p->maxTotalSamples = ioQcomDw7800MsToSamples(kDw7800MaxBurstMs);
	p->amplitude = (uint8_t)kDw7800DefaultAmplitude;
	p->repeat = false;
	p->active = false;
}

static inline bool
ioQcomDw7800PatternInitPulse(IOQcomDw7800Pattern *p, uint32_t durationMs, uint8_t amplitude)
{
	if (!p || durationMs == 0u) return false;
	ioQcomDw7800PatternReset(p);
	uint32_t clampedMs = ioQcomDw7800ClampBurstMs(durationMs);
	p->segs[0].active = true;
	p->segs[0].durationMs = clampedMs;
	p->segCount = 1u;
	p->curSeg = 0u;
	p->segSamplesDone = 0u;
	p->segSamplesTotal = ioQcomDw7800MsToSamples(clampedMs);
	p->amplitude = ioQcomDw7800ClampAmplitude(amplitude);
	p->repeat = false;
	p->active = (p->segSamplesTotal > 0u);
	return p->active;
}

/*
 * Synthesize signed 8-bit 150 Hz LRA PCM samples for an active segment, with
 * 3 ms linear attack and release envelope so the LRA starts/stops crisply.
 */
static inline int8_t
ioQcomDw7800SynthSample(uint32_t sampleIdx, uint32_t segTotal, uint8_t amplitude)
{
	if (amplitude == 0u || segTotal == 0u || sampleIdx >= segTotal) return 0;
	int32_t raw = (int32_t)kDw7800Sine53[sampleIdx % kDw7800SinePeriod];
	int32_t scaled = (raw * (int32_t)amplitude) / (int32_t)kDw7800MaxAmplitude;

	uint32_t ramp = kDw7800RampSamples;
	if (ramp * 2u > segTotal) ramp = segTotal / 2u;
	if (ramp > 0u) {
		if (sampleIdx < ramp) {
			scaled = (scaled * (int32_t)(sampleIdx + 1u)) / (int32_t)ramp;
		} else if (sampleIdx + ramp >= segTotal) {
			uint32_t rem = segTotal - 1u - sampleIdx;
			scaled = (scaled * (int32_t)rem) / (int32_t)ramp;
		}
	}
	if (scaled > (int32_t)kDw7800MaxAmplitude) scaled = (int32_t)kDw7800MaxAmplitude;
	if (scaled < -(int32_t)kDw7800MaxAmplitude) scaled = -(int32_t)kDw7800MaxAmplitude;
	return (int8_t)scaled;
}

/*
 * Pull up to maxSamples bytes from an active IOQcomDw7800Pattern into outBuf.
 * Enforces hard kDw7800MaxBurstMs ceiling even when repeat=true.
 * Returns number of bytes produced (0 means pattern finished or safety-stopped).
 */
static inline uint32_t
ioQcomDw7800PatternFill(IOQcomDw7800Pattern *p, uint8_t *outBuf, uint32_t maxSamples,
    bool *safetyCappedOut)
{
	if (safetyCappedOut) *safetyCappedOut = false;
	if (!p || !outBuf || maxSamples == 0u || !p->active || p->segCount == 0u) return 0u;

	uint32_t produced = 0u;
	while (produced < maxSamples && p->active) {
		if (p->totalSamplesDone >= p->maxTotalSamples) {
			p->active = false;
			if (safetyCappedOut) *safetyCappedOut = true;
			break;
		}
		if (p->curSeg >= p->segCount) {
			if (p->repeat) {
				p->curSeg = 0u;
				p->segSamplesDone = 0u;
				p->segSamplesTotal = ioQcomDw7800MsToSamples(p->segs[0].durationMs);
			} else {
				p->active = false;
				break;
			}
		}
		if (p->segSamplesDone >= p->segSamplesTotal) {
			p->curSeg++;
			if (p->curSeg >= p->segCount) {
				if (p->repeat) {
					p->curSeg = 0u;
				} else {
					p->active = false;
					break;
				}
			}
			p->segSamplesDone = 0u;
			p->segSamplesTotal = ioQcomDw7800MsToSamples(p->segs[p->curSeg].durationMs);
			if (p->segSamplesTotal == 0u) {
				/* Skip zero-duration segments safely (guard against all-zero infinite loop). */
				bool anyNonZero = false;
				for (uint32_t k = 0u; k < p->segCount; ++k) {
					if (p->segs[k].durationMs > 0u) { anyNonZero = true; break; }
				}
				if (!anyNonZero) { p->active = false; break; }
				continue;
			}
		}

		int8_t s = p->segs[p->curSeg].active
		    ? ioQcomDw7800SynthSample(p->segSamplesDone, p->segSamplesTotal, p->amplitude)
		    : 0;
		outBuf[produced++] = (uint8_t)s;
		p->segSamplesDone++;
		p->totalSamplesDone++;
	}
	return produced;
}

/*
 * 48 kHz mono S16LE -> 8 kHz S8 (6:1 boxcar decimation + saturation) for
 * D22AP closed-loop "Actuator" audio-driven haptics (V2 foundation).
 */
static inline uint32_t
ioQcomDw7800Decimate48kTo8k(const int16_t *pcm48k, uint32_t frames48k,
    uint8_t *out8k, uint32_t maxOut)
{
	if (!pcm48k || !out8k || frames48k < 6u || maxOut == 0u) return 0u;
	uint32_t outFrames = frames48k / 6u;
	if (outFrames > maxOut) outFrames = maxOut;
	for (uint32_t i = 0u; i < outFrames; ++i) {
		int32_t acc = 0;
		const int16_t *src = pcm48k + i * 6u;
		for (uint32_t k = 0u; k < 6u; ++k) acc += (int32_t)src[k];
		int32_t avg = acc / 6;
		int32_t s8 = avg >> 8;
		if (s8 > (int32_t)kDw7800MaxAmplitude) s8 = (int32_t)kDw7800MaxAmplitude;
		if (s8 < -(int32_t)kDw7800MaxAmplitude) s8 = -(int32_t)kDw7800MaxAmplitude;
		out8k[i] = (uint8_t)(int8_t)s8;
	}
	return outFrames;
}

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
	    "se=%u/%u/fd=%#x g36=%u/%u/%u csL=%d/%#x csR=%d/%#x rest=%u/%u try=%u "
	    "v1=%u/%u/%u/%u/fm=%u/h=%u/p=%u",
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
	    (unsigned)s->probeAttempts,
	    (unsigned)s->pulsesStarted,
	    (unsigned)s->samplesSent,
	    (unsigned)s->i2cWrites,
	    (unsigned)s->writeErrors,
	    (unsigned)s->maxFifoSeen,
	    s->busHeld ? 1u : 0u,
	    s->playing ? 1u : 0u);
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
