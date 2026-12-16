/*
 * IOQcomBasebandControl.h - Pure-logic AppleBaseband board control & 18-channel
 * AppleBasebandPCIInterface table for SM8150 MPSS (iPhone10,3 / Mav17 CommCenter).
 *
 * Zero IOKit/XNU dependencies so host ASan/UBSan + mutation tests compile directly.
 */
#ifndef IOQCOM_BASEBAND_CONTROL_H
#define IOQCOM_BASEBAND_CONTROL_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static constexpr int32_t kIOQcomBbCtrlOk          = 0;
static constexpr int32_t kIOQcomBbCtrlBadArg      = (int32_t)0xe00002c2u; /* kIOReturnBadArgument */
static constexpr int32_t kIOQcomBbCtrlUnsupported = (int32_t)0xe00002c7u; /* kIOReturnUnsupported */

static constexpr uint32_t kIOQcomBbCtrlMaxProps   = 16u;
static constexpr uint32_t kIOQcomBbChannelCount   = 18u;

/*
 * AppleBasebandPCIInterface channel table matching iOS 16 libPCITransport / libIOABP.
 * Channel unit IDs are sparse (17, 20) as defined by libPCITransport.
 */
enum : uint32_t {
	kIOQcomBbChPbl = 0u,
	kIOQcomBbChSahara,
	kIOQcomBbChDiag,
	kIOQcomBbChRefs,
	kIOQcomBbChQmux1,
	kIOQcomBbChQmux2,
	kIOQcomBbChRom,
	kIOQcomBbChBoot,
	kIOQcomBbChAri,
	kIOQcomBbChTrace,
	kIOQcomBbChAt,
	kIOQcomBbChDpl,
	kIOQcomBbChMediaCtl,
	kIOQcomBbChVcom,
	kIOQcomBbChGnss,
	kIOQcomBbChQdss,
	kIOQcomBbChVirtualTimeSync,
	kIOQcomBbChBootLogger,
};

struct IOQcomBbChannelDesc {
	uint32_t    unitId;
	const char *protocol;
};

static const IOQcomBbChannelDesc kIOQcomBbChannels[kIOQcomBbChannelCount] = {
	{  0u, "pbl" },
	{  1u, "sahara" },
	{  2u, "diag" },
	{  3u, "refs" },
	{  4u, "qmux1" },
	{  5u, "qmux2" },
	{  6u, "rom" },
	{  7u, "boot" },
	{  8u, "ari" },
	{  9u, "trace" },
	{ 10u, "at" },
	{ 11u, "dpl" },
	{ 12u, "mediactl" },
	{ 13u, "vcom" },
	{ 14u, "gnss" },
	{ 15u, "qdss" },
	{ 17u, "virtual_timesync" },
	{ 20u, "boot_logger" },
};

static inline int32_t
ioQcomBbFindChannelByProtocol(const char *protocol)
{
	if (!protocol) return -1;
	for (uint32_t i = 0u; i < kIOQcomBbChannelCount; ++i) {
		if (strcmp(kIOQcomBbChannels[i].protocol, protocol) == 0) {
			return (int32_t)i;
		}
	}
	return -1;
}

static inline int32_t
ioQcomBbFindChannelByUnit(uint32_t unitId)
{
	for (uint32_t i = 0u; i < kIOQcomBbChannelCount; ++i) {
		if (kIOQcomBbChannels[i].unitId == unitId) {
			return (int32_t)i;
		}
	}
	return -1;
}

/* AppleBaseband UserClient selectors (0..45, libTelephonyBasebandDynamic). */
enum : uint32_t {
	kIOQcomBbSelResetModem       = 0u,
	kIOQcomBbSelPower            = 1u,
	kIOQcomBbSelMux              = 2u,
	kIOQcomBbSelGetReset         = 3u,
	kIOQcomBbSelPowerCycle       = 6u,
	kIOQcomBbSelVbus             = 8u,
	kIOQcomBbSelGetPmuExton      = 11u,
	kIOQcomBbSelSelfIdentify     = 15u,
	kIOQcomBbSelGetDiagReady     = 16u,
	kIOQcomBbSelGetEfsEraseDone  = 17u,
	kIOQcomBbSelGetResetRequest  = 18u,
	kIOQcomBbSelCoredumpGpio     = 19u,
	kIOQcomBbSelTimeSync         = 20u,
	kIOQcomBbSelSetManagerState  = 22u,
	kIOQcomBbSelGetManagerState  = 23u,
	kIOQcomBbSelChargerDesense   = 25u,
	kIOQcomBbSelGetBasebandState = 26u,
	kIOQcomBbSelSetBasebandState = 27u,
	kIOQcomBbSelGetProperty      = 28u,
	kIOQcomBbSelSetProperty      = 29u,
	kIOQcomBbSelClearFreqList    = 32u,
	kIOQcomBbSelRemoveFreqList   = 34u,
	kIOQcomBbSelResetSpmi        = 35u,
	kIOQcomBbSelSpmiRawWrite     = 36u,
	kIOQcomBbSelSpmiRawRead      = 37u,
	kIOQcomBbSelSpmiGetEvents    = 41u,
	kIOQcomBbSelGetCoredumpReady = 42u,
	kIOQcomBbSelSpmiReg0Write    = 45u,
};

/*
 * Manager state starts at 3 (stopped), NEVER 0: iOS 16 CommCenter / ABM
 * BootController checks manager state on attach and enters reset loop if 0.
 */
static constexpr uint64_t kIOQcomBbInitialManagerState = 3ULL;

struct IOQcomBbControlState {
	uint64_t managerState;
	uint64_t basebandState;
	uint64_t propKeys[kIOQcomBbCtrlMaxProps];
	uint64_t propVals[kIOQcomBbCtrlMaxProps];
	uint32_t propCount;
	uint8_t  powered;
	uint8_t  mux;
	uint8_t  vbus;
	uint8_t  coredumpGpio;
	uint8_t  desense;
	uint32_t resets;
	uint32_t calls;
	uint32_t unsupported;
	uint32_t lastUnsupported;
};

static inline void
ioQcomBbCtrlInit(IOQcomBbControlState *s)
{
	if (!s) return;
	memset(s, 0, sizeof(*s));
	s->managerState = kIOQcomBbInitialManagerState;
	s->powered = 1u;
}

static inline bool
ioQcomBbCtrlIsModemRestartTrigger(uint32_t selector, const uint64_t *in, uint32_t nin)
{
	if (selector == kIOQcomBbSelResetModem || selector == kIOQcomBbSelPowerCycle) {
		return true;
	}
	/* Strictly distinguish PowerOnModem(0)=off vs PowerOnModem(1)=on. */
	if (selector == kIOQcomBbSelPower && in && nin >= 1u && in[0] != 0ULL) {
		return true;
	}
	return false;
}

static inline int32_t
ioQcomBbCtrlCall(IOQcomBbControlState *s, uint32_t selector,
    const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout)
{
	if (!s || !nout) return kIOQcomBbCtrlBadArg;
	const uint32_t room = *nout;
	*nout = 0u;
	s->calls++;

	auto need = [&](uint32_t reqIn, uint32_t reqOut) -> bool {
		if (nin < reqIn || room < reqOut) return false;
		if (reqIn > 0u && !in) return false;
		if (reqOut > 0u && !out) return false;
		return true;
	};
	auto emit = [&](uint64_t val) {
		out[(*nout)++] = val;
	};

	switch (selector) {
	case kIOQcomBbSelResetModem:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->resets++;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelPower:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->powered = (in[0] != 0ULL) ? 1u : 0u;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelPowerCycle:
		s->resets++;
		s->powered = 1u;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelSelfIdentify:
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelMux:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->mux = (in[0] != 0ULL) ? 1u : 0u;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelVbus:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->vbus = (in[0] != 0ULL) ? 1u : 0u;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelCoredumpGpio:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->coredumpGpio = (in[0] != 0ULL) ? 1u : 0u;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelChargerDesense:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->desense = (in[0] != 0ULL) ? 1u : 0u;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelClearFreqList:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelGetReset:
		if (!need(0u, 1u)) return kIOQcomBbCtrlBadArg;
		emit(0ULL); /* modem is out of reset */
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelGetPmuExton:
		if (!need(0u, 1u)) return kIOQcomBbCtrlBadArg;
		emit((uint64_t)s->powered);
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelGetDiagReady:
	case kIOQcomBbSelGetEfsEraseDone:
	case kIOQcomBbSelGetResetRequest:
	case kIOQcomBbSelGetCoredumpReady:
		if (!need(0u, 1u)) return kIOQcomBbCtrlBadArg;
		emit(0ULL);
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelSetManagerState:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->managerState = in[0];
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelGetManagerState:
		if (!need(0u, 1u)) return kIOQcomBbCtrlBadArg;
		emit(s->managerState);
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelSetBasebandState:
		if (!need(1u, 0u)) return kIOQcomBbCtrlBadArg;
		s->basebandState = in[0];
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelGetBasebandState:
		if (!need(0u, 1u)) return kIOQcomBbCtrlBadArg;
		emit(s->basebandState);
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelSetProperty:
		if (!need(2u, 0u)) return kIOQcomBbCtrlBadArg;
		for (uint32_t i = 0u; i < s->propCount; ++i) {
			if (s->propKeys[i] == in[0]) {
				s->propVals[i] = in[1];
				return kIOQcomBbCtrlOk;
			}
		}
		if (s->propCount >= kIOQcomBbCtrlMaxProps) return kIOQcomBbCtrlBadArg;
		s->propKeys[s->propCount] = in[0];
		s->propVals[s->propCount++] = in[1];
		return kIOQcomBbCtrlOk;
	case kIOQcomBbSelGetProperty:
		if (!need(1u, 1u)) return kIOQcomBbCtrlBadArg;
		for (uint32_t i = 0u; i < s->propCount; ++i) {
			if (s->propKeys[i] == in[0]) {
				emit(s->propVals[i]);
				return kIOQcomBbCtrlOk;
			}
		}
		emit(0ULL);
		return kIOQcomBbCtrlOk;
	default:
		s->unsupported++;
		s->lastUnsupported = selector;
		return kIOQcomBbCtrlUnsupported;
	}
}

#endif /* IOQCOM_BASEBAND_CONTROL_H */
