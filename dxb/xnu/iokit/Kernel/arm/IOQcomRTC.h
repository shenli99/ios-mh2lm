/*
 * Standard IOKit PM8150 SPMI RTC driver (IOQcomRTC : public IORTC).
 *
 * Matches ADT /arm-io/pm8150-rtc ("qcom,pm8150-rtc"), reads PM8150 USID 0
 * peripheral 0x60 (qcom,qpnp-rtc) strictly read-only (qcom,qpnp-rtc-write = 0
 * on SM8150), publishes the standard "IORTC" resource so IOKitInitializeTime()
 * wakes immediately instead of blocking 30s, and provides monotonic real-time
 * UTC backing + software setUTCTimeOfDay offset for SweetPlatformExpert.
 */
#ifndef IOQCOM_RTC_H
#define IOQCOM_RTC_H

#include <stdint.h>
#include <stdbool.h>
#include <kern/clock.h>

#ifdef __cplusplus
extern "C" {
#endif

int  sweet_qcom_rtc_is_active(void);
void sweet_qcom_rtc_get_utc(clock_sec_t *secs, clock_nsec_t *nsecs);
void sweet_qcom_rtc_set_utc(clock_sec_t secs, clock_nsec_t nsecs);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/rtc/IORTCController.h>
#include <IOKit/IOLocks.h>

enum : uint32_t {
	kIOQcomRtcAbiVersion     = 1u,
	kIOQcomRtcDefaultSid     = 0u,
	kIOQcomRtcDefaultBase    = 0x6000u,
	kIOQcomRtcOffPerphType   = 0x04u,
	kIOQcomRtcOffPerphSub    = 0x05u,
	kIOQcomRtcOffCtrl        = 0x46u,
	kIOQcomRtcOffRead        = 0x48u,
	kIOQcomRtcSubtypeExpected = 0x01u,
	kIOQcomRtcCtrlEnableBit  = 0x80u,

	/* 2020-01-01 00:00:00 UTC: minimum raw PM8150 counter treated as Unix epoch. */
	kIOQcomRtcMinEpochSecs   = 1577836800u,
	/* 2024-01-01 00:00:00 UTC: monotonic anchor when PM8150 ticks from 0. */
	kIOQcomRtcDefaultAnchor  = 1704067200u,
};

struct IOQcomRtcSnapshot {
	uint32_t sid;
	uint32_t base;
	uint8_t  perphType;
	uint8_t  perphSubtype;
	uint8_t  ctrl;
	bool     hwValid;
	bool     hwEnabled;
	uint32_t lastRawSecs;
	int64_t  offsetSecs;
	uint32_t reads;
	uint32_t sets;
	uint32_t rolloverRetries;
	uint32_t readErrors;
	bool     ready;
};

class IOQcomRTC : public IORTC {
	OSDeclareDefaultStructors(IOQcomRTC);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) APPLE_KEXT_OVERRIDE;
	void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs) APPLE_KEXT_OVERRIDE;
	void setAlarmEnable(IOOptionBits message) APPLE_KEXT_OVERRIDE;

	static IOQcomRTC *copyController(void);
	IOReturn copySnapshot(IOQcomRtcSnapshot *out);

private:
	IOLock   *fLock;
	uint32_t  fSid;
	uint32_t  fBase;
	uint8_t   fPerphType;
	uint8_t   fPerphSubtype;
	uint8_t   fCtrl;
	bool      fHwValid;
	bool      fHwEnabled;
	uint32_t  fLastRawSecs;
	int64_t   fOffsetSecs;
	uint64_t  fFallbackBaseNs;
	uint32_t  fReads;
	uint32_t  fSets;
	uint32_t  fRolloverRetries;
	uint32_t  fReadErrors;
	bool      fReady;
	bool      fStopping;
	bool      fSuperStarted;

	bool readRawSecondsLocked(uint32_t *rawOut);
	int64_t currentFallbackSecsLocked(void) const;
	void shutdown(void);

	static IOSimpleLock *globalLock(void);
	static IOQcomRTC    *sInstance;
	static IOSimpleLock *sGlobalLock;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_RTC_H */
