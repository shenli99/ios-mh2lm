/*
 * Standard IOKit PM8150 SPMI RTC driver (IOQcomRTC : public IORTC).
 *
 * Strictly 0 SPMI writes: PM8150 on SM8150 declares qcom,qpnp-rtc-write = <0>
 * (TZ/RPM enforces write protection). Reads use LineageOS qpnp-rtc.c's exact
 * carry-safe 4-byte sequence on USID 0 peripheral 0x60 (0x6048..0x604b).
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomRTC.h"
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <string.h>
#include "../../../bsd/dev/sweet_spmi.h"
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

OSDefineMetaClassAndStructors(IOQcomRTC, IORTC);

static IOQcomRTC *gQcomRtc;
static IOSimpleLock *gQcomRtcGlobalLock;

static IOSimpleLock *
rtcGlobalLock(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gQcomRtcGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *fresh = IOSimpleLockAlloc();
		if (!fresh) return NULL;
		IOSimpleLock *expected = NULL;
		if (__atomic_compare_exchange_n(&gQcomRtcGlobalLock, &expected, fresh,
		    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			lock = fresh;
		} else {
			IOSimpleLockFree(fresh);
			lock = expected;
		}
	}
	return lock;
}

static uint64_t
rtcNowNs(void)
{
	uint64_t ticks = 0, ns = 0;
	clock_get_uptime(&ticks);
	absolutetime_to_nanoseconds(ticks, &ns);
	return ns;
}

static bool
rtcReadU32Prop(const IORegistryEntry *entry, const char *key, uint32_t *out)
{
	if (!entry || !key || !out) return false;
	OSData *data = OSDynamicCast(OSData, entry->getProperty(key));
	if (!data || data->getLength() != sizeof(uint32_t)) return false;
	memcpy(out, data->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

IOQcomRTC *
IOQcomRTC::copyController(void)
{
	IOSimpleLock *lock = __atomic_load_n(&gQcomRtcGlobalLock, __ATOMIC_ACQUIRE);
	if (!lock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(lock);
	IOQcomRTC *ctrl = gQcomRtc;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(lock, saved);
	return ctrl;
}

bool
IOQcomRTC::init(OSDictionary *dictionary)
{
	if (!IORTC::init(dictionary)) return false;
	fLock = NULL;
	fSid = kIOQcomRtcDefaultSid;
	fBase = kIOQcomRtcDefaultBase;
	fPerphType = 0u;
	fPerphSubtype = 0u;
	fCtrl = 0u;
	fHwValid = false;
	fHwEnabled = false;
	fLastRawSecs = 0u;
	fOffsetSecs = 0;
	fFallbackBaseNs = 0ULL;
	fReads = 0u;
	fSets = 0u;
	fRolloverRetries = 0u;
	fReadErrors = 0u;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	return true;
}

/* LineageOS qpnp_rtc_read_time() carry-safe 32-bit little-endian read:
 * read 4 bytes at 0x6048..0x604b, re-read LSB 0x6048; if LSB wrapped
 * (reg < v[0]), re-read all 4 bytes once. Strictly read-only. */
bool
IOQcomRTC::readRawSecondsLocked(uint32_t *rawOut)
{
	if (!rawOut) return false;
	uint8_t v[4] = {0, 0, 0, 0};
	for (unsigned i = 0; i < 4u; ++i) {
		if (sweet_spmi_read(fSid, fBase + kIOQcomRtcOffRead + i, &v[i]) != 0) {
			fReadErrors++;
			return false;
		}
	}
	uint8_t lsbAgain = 0u;
	if (sweet_spmi_read(fSid, fBase + kIOQcomRtcOffRead, &lsbAgain) != 0) {
		fReadErrors++;
		return false;
	}
	if (lsbAgain < v[0]) {
		fRolloverRetries++;
		for (unsigned i = 0; i < 4u; ++i) {
			if (sweet_spmi_read(fSid, fBase + kIOQcomRtcOffRead + i, &v[i]) != 0) {
				fReadErrors++;
				return false;
			}
		}
	}
	*rawOut = (uint32_t)v[0] | ((uint32_t)v[1] << 8) |
	          ((uint32_t)v[2] << 16) | ((uint32_t)v[3] << 24);
	fLastRawSecs = *rawOut;
	fReads++;
	return true;
}

int64_t
IOQcomRTC::currentFallbackSecsLocked(void) const
{
	uint64_t nowNs = rtcNowNs();
	uint64_t deltaS = (nowNs >= fFallbackBaseNs) ? ((nowNs - fFallbackBaseNs) / 1000000000ULL) : 0ULL;
	int64_t total = (int64_t)fLastRawSecs + (int64_t)deltaS + fOffsetSecs;
	return total > 0 ? total : 0;
}

bool
IOQcomRTC::start(IOService *provider)
{
	if (!provider || !IORTC::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!rtcReadU32Prop(provider, "sweet,rtc-abi", &abi) || abi != kIOQcomRtcAbiVersion) {
		SWEET_LOG_ERROR("SWEET RTC: planID=RTC-1 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IORTC::stop(provider);
		fSuperStarted = false;
		return false;
	}
	uint32_t sid = kIOQcomRtcDefaultSid;
	uint32_t base = kIOQcomRtcDefaultBase;
	(void)rtcReadU32Prop(provider, "sweet,rtc-sid", &sid);
	(void)rtcReadU32Prop(provider, "sweet,rtc-base", &base);
	if (sid != kIOQcomRtcDefaultSid || base != kIOQcomRtcDefaultBase) {
		SWEET_LOG_ERROR("SWEET RTC: planID=RTC-1 phase=start result=%d detail=invalid-addr sid=%u base=%#x\n",
		    kIOReturnBadArgument, sid, base);
		IORTC::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOLockAlloc();
	if (!fLock) {
		IORTC::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = rtcGlobalLock();
	if (!glock) {
		IOLockFree(fLock);
		fLock = NULL;
		IORTC::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gQcomRtc != NULL);
	if (!taken) gQcomRtc = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET RTC: planID=RTC-1 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		IOLockFree(fLock);
		fLock = NULL;
		IORTC::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOLockLock(fLock);
	fSid = sid;
	fBase = base;
	fFallbackBaseNs = rtcNowNs();
	bool spmiOk = (sweet_spmi_init() == 0);
	uint8_t ptype = 0u, psub = 0u, ctrl = 0u;
	uint32_t rawSecs = 0u;
	bool hwOk = spmiOk &&
	    sweet_spmi_read(fSid, fBase + kIOQcomRtcOffPerphType, &ptype) == 0 &&
	    sweet_spmi_read(fSid, fBase + kIOQcomRtcOffPerphSub, &psub) == 0 &&
	    sweet_spmi_read(fSid, fBase + kIOQcomRtcOffCtrl, &ctrl) == 0 &&
	    psub == kIOQcomRtcSubtypeExpected &&
	    readRawSecondsLocked(&rawSecs);

	fPerphType = ptype;
	fPerphSubtype = psub;
	fCtrl = ctrl;
	fHwEnabled = (ctrl & kIOQcomRtcCtrlEnableBit) != 0u;
	fHwValid = hwOk;
	if (hwOk) {
		/* If PM8150 holds a real Unix epoch (>= 2020), use it directly; otherwise
		 * anchor at 2024-01-01 + rawSecs so time advances monotonically across reboots. */
		fOffsetSecs = (rawSecs >= kIOQcomRtcMinEpochSecs) ? 0LL : (int64_t)kIOQcomRtcDefaultAnchor;
	} else {
		fLastRawSecs = 0u;
		fOffsetSecs = (int64_t)kIOQcomRtcDefaultAnchor;
	}
	int64_t initialUtc = (int64_t)fLastRawSecs + fOffsetSecs;
	fReady = true;
	IOLockUnlock(fLock);

	setProperty("SweetRtcABI", (unsigned long long)kIOQcomRtcAbiVersion, 32);
	setProperty("SweetRtcHardwareValid", hwOk);
	setProperty("SweetRtcReadOnly", true);
	setProperty("SweetRtcRawSeconds", (unsigned long long)rawSecs, 32);

	registerService();
	publishResource("IORTC", this);

	SWEET_LOG_INFO(
	    "SWEET RTC: planID=RTC-1 phase=start result=0 sid=%u base=%#x type=%#x sub=%#x ctrl=%#x hw-ok=%u raw-s=%u utc-s=%lld writes=0\n",
	    sid, base, (unsigned)ptype, (unsigned)psub, (unsigned)ctrl,
	    hwOk ? 1u : 0u, rawSecs, (long long)initialUtc);
	return true;
}

void
IOQcomRTC::getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	if (nsecs) *nsecs = 0;
	if (!secs) return;
	*secs = 0;
	if (!fLock) return;

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return;
	}
	uint32_t rawSecs = 0u;
	int64_t utc;
	if (fHwValid && readRawSecondsLocked(&rawSecs)) {
		fFallbackBaseNs = rtcNowNs();
		utc = (int64_t)rawSecs + fOffsetSecs;
	} else {
		utc = currentFallbackSecsLocked();
	}
	IOLockUnlock(fLock);

	*secs = (utc > 0) ? (clock_sec_t)utc : 0;
}

void
IOQcomRTC::setUTCTimeOfDay(clock_sec_t secs, __unused clock_nsec_t nsecs)
{
	if (!fLock) return;
	uint32_t rawSecs = 0u;
	int64_t newOffset = 0;
	uint32_t sets = 0u;

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return;
	}
	if (fHwValid && readRawSecondsLocked(&rawSecs)) {
		fFallbackBaseNs = rtcNowNs();
		fOffsetSecs = (int64_t)secs - (int64_t)rawSecs;
	} else {
		rawSecs = fLastRawSecs;
		fFallbackBaseNs = rtcNowNs();
		fOffsetSecs = (int64_t)secs - (int64_t)fLastRawSecs;
	}
	fSets++;
	newOffset = fOffsetSecs;
	sets = fSets;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET RTC: planID=RTC-1 phase=set raw-s=%u utc-s=%lld offset=%lld sets=%u writes=0\n",
	    rawSecs, (long long)secs, (long long)newOffset, sets);
}

long
IOQcomRTC::getGMTTimeOfDay(void)
{
	clock_sec_t secs = 0;
	clock_nsec_t nsecs = 0;
	getUTCTimeOfDay(&secs, &nsecs);
	return (long)secs;
}

void
IOQcomRTC::setGMTTimeOfDay(long secs)
{
	setUTCTimeOfDay((clock_sec_t)secs, 0);
}

void
IOQcomRTC::setAlarmEnable(__unused IOOptionBits message)
{
	/* Read-only hardware RTC (qcom,qpnp-rtc-alarm-pwrup = 0). */
}

IOReturn
IOQcomRTC::copySnapshot(IOQcomRtcSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	out->sid             = fSid;
	out->base            = fBase;
	out->perphType       = fPerphType;
	out->perphSubtype    = fPerphSubtype;
	out->ctrl            = fCtrl;
	out->hwValid         = fHwValid;
	out->hwEnabled       = fHwEnabled;
	out->lastRawSecs     = fLastRawSecs;
	out->offsetSecs      = fOffsetSecs;
	out->reads           = fReads;
	out->sets            = fSets;
	out->rolloverRetries = fRolloverRetries;
	out->readErrors      = fReadErrors;
	out->ready           = fReady && !fStopping;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomRTC::shutdown(void)
{
	IOSimpleLock *glock = __atomic_load_n(&gQcomRtcGlobalLock, __ATOMIC_ACQUIRE);
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gQcomRtc == this) gQcomRtc = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
	if (fLock) {
		IOLockLock(fLock);
		fStopping = true;
		fReady = false;
		IOLockUnlock(fLock);
	}
}

bool
IOQcomRTC::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IORTC::willTerminate(provider, options);
}

void
IOQcomRTC::stop(IOService *provider)
{
	shutdown();
	if (fSuperStarted) {
		IORTC::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomRTC::free(void)
{
	shutdown();
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IORTC::free();
}

/* ---- C Facades for SweetPlatformExpert ---- */

extern "C" int
sweet_qcom_rtc_is_active(void)
{
	IOQcomRTC *ctrl = IOQcomRTC::copyController();
	if (!ctrl) return 0;
	ctrl->release();
	return 1;
}

extern "C" void
sweet_qcom_rtc_get_utc(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	if (secs) *secs = 0;
	if (nsecs) *nsecs = 0;
	IOQcomRTC *ctrl = IOQcomRTC::copyController();
	if (!ctrl) return;
	ctrl->getUTCTimeOfDay(secs, nsecs);
	ctrl->release();
}

extern "C" void
sweet_qcom_rtc_set_utc(clock_sec_t secs, clock_nsec_t nsecs)
{
	IOQcomRTC *ctrl = IOQcomRTC::copyController();
	if (!ctrl) return;
	ctrl->setUTCTimeOfDay(secs, nsecs);
	ctrl->release();
}

#else

#include <kern/clock.h>
extern "C" int  sweet_qcom_rtc_is_active(void) { return 0; }
extern "C" void sweet_qcom_rtc_get_utc(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	if (secs) *secs = 0;
	if (nsecs) *nsecs = 0;
}
extern "C" void sweet_qcom_rtc_set_utc(clock_sec_t secs, clock_nsec_t nsecs)
{
	(void)secs; (void)nsecs;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
