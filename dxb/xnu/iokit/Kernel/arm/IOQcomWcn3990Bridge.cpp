/*
 * Qualcomm SM8150 WCN3990 Active Registry & BSD/Apple80211 Bridge (IOQcomWcn3990Bridge) — W5.5c.
 */
#include "IOQcomWcn3990Internal.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

namespace {

#if !defined(SWEET_ICNSS_HOST_TEST)
static LCK_GRP_DECLARE(gWcnRefLckGrp, "sweet-wcn-ref");
static LCK_MTX_DECLARE(gWcnRefLock, &gWcnRefLckGrp);
#endif

/*
 * W5.5b: Unified singleton lifecycle & refcount drain registry for IOQcomWcn3990.
 * Consolidates all runtime publish, C-bridge refcount acquire/release, PDR recovery
 * abort, and teardown drain into one audited owner (ready for W6 IOPMrootDomain & PDR).
 */
class WcnActiveRegistry {
public:
	WcnActiveRegistry(void) : fActive(NULL), fOwned(false)
#if !defined(SWEET_ICNSS_HOST_TEST)
	    , fRefs(0u), fDrainChan(0u)
#endif
	{}

	IOQcomWcn3990 *acquire(void)
	{
#if !defined(SWEET_ICNSS_HOST_TEST)
		lck_mtx_lock(&gWcnRefLock);
		IOQcomWcn3990 *drv = fActive;
		if (drv) fRefs++;
		lck_mtx_unlock(&gWcnRefLock);
		return drv;
#else
		return __atomic_load_n(&fActive, __ATOMIC_ACQUIRE);
#endif
	}

	void release(IOQcomWcn3990 *drv)
	{
		if (!drv) return;
#if !defined(SWEET_ICNSS_HOST_TEST)
		lck_mtx_lock(&gWcnRefLock);
		if (fRefs > 0u) fRefs--;
		bool zero = (fRefs == 0u);
		lck_mtx_unlock(&gWcnRefLock);
		if (zero) thread_wakeup((event_t)&fDrainChan);
#endif
	}

	IOQcomWcn3990 *peek(void) const
	{
		return __atomic_load_n(&fActive, __ATOMIC_ACQUIRE);
	}

	bool publishIfEmpty(IOQcomWcn3990 *drv, bool owned)
	{
		if (!drv) return false;
#if !defined(SWEET_ICNSS_HOST_TEST)
		lck_mtx_lock(&gWcnRefLock);
		if (fActive != NULL) {
			lck_mtx_unlock(&gWcnRefLock);
			return false;
		}
		fActive = drv;
		fOwned  = owned;
		lck_mtx_unlock(&gWcnRefLock);
		return true;
#else
		if (__atomic_load_n(&fActive, __ATOMIC_ACQUIRE) != NULL) return false;
		__atomic_store_n(&fOwned, owned, __ATOMIC_RELEASE);
		__atomic_store_n(&fActive, drv, __ATOMIC_RELEASE);
		return true;
#endif
	}

	void publishForced(IOQcomWcn3990 *drv, bool owned)
	{
#if !defined(SWEET_ICNSS_HOST_TEST)
		lck_mtx_lock(&gWcnRefLock);
		fActive = drv;
		fOwned  = owned;
		lck_mtx_unlock(&gWcnRefLock);
#else
		__atomic_store_n(&fOwned, owned, __ATOMIC_RELEASE);
		__atomic_store_n(&fActive, drv, __ATOMIC_RELEASE);
#endif
	}

	/* Atomically detach active instance, optionally abort it before draining all
	 * in-flight C-bridge callers to 0, and return the detached instance + ownership. */
	IOQcomWcn3990 *detachAndDrain(IOQcomWcn3990 *expected, bool requireOwned,
	    bool abortBeforeDrain, bool *wasOwnedOut)
	{
		if (wasOwnedOut) *wasOwnedOut = false;
#if !defined(SWEET_ICNSS_HOST_TEST)
		IOQcomWcn3990 *drv = NULL;
		bool owned = false;
		lck_mtx_lock(&gWcnRefLock);
		if (fActive != NULL &&
		    (expected == NULL || fActive == expected) &&
		    (!requireOwned || fOwned)) {
			drv     = fActive;
			owned   = fOwned;
			fActive = NULL;
			fOwned  = false;
		}
		lck_mtx_unlock(&gWcnRefLock);
		if (!drv) return NULL;
		if (abortBeforeDrain) drv->abortForRecovery();
		lck_mtx_lock(&gWcnRefLock);
		while (fRefs > 0u) {
			lck_mtx_sleep(&gWcnRefLock, LCK_SLEEP_DEFAULT, (event_t)&fDrainChan, THREAD_UNINT);
		}
		lck_mtx_unlock(&gWcnRefLock);
		if (wasOwnedOut) *wasOwnedOut = owned;
		return drv;
#else
		IOQcomWcn3990 *drv = __atomic_load_n(&fActive, __ATOMIC_ACQUIRE);
		bool owned = __atomic_load_n(&fOwned, __ATOMIC_ACQUIRE);
		if (!drv || (expected && drv != expected) || (requireOwned && !owned)) {
			return NULL;
		}
		__atomic_store_n(&fActive, (IOQcomWcn3990 *)NULL, __ATOMIC_RELEASE);
		__atomic_store_n(&fOwned, false, __ATOMIC_RELEASE);
		if (abortBeforeDrain) drv->abortForRecovery();
		if (wasOwnedOut) *wasOwnedOut = owned;
		return drv;
#endif
	}

	static WcnActiveRegistry &shared(void) { return sInstance; }

private:
	static WcnActiveRegistry sInstance;
	IOQcomWcn3990 *fActive;
	bool           fOwned;
#if !defined(SWEET_ICNSS_HOST_TEST)
	uint32_t       fRefs;
	uint32_t       fDrainChan;
#endif
};

WcnActiveRegistry WcnActiveRegistry::sInstance;

struct WcnActiveRef {
	IOQcomWcn3990 *drv;
	WcnActiveRef(void) : drv(WcnActiveRegistry::shared().acquire()) {}
	~WcnActiveRef(void) { if (drv) WcnActiveRegistry::shared().release(drv); }
	IOQcomWcn3990 *operator->(void) const { return drv; }
	explicit operator bool(void) const { return drv != NULL; }
	WcnActiveRef(const WcnActiveRef &) = delete;
	WcnActiveRef &operator=(const WcnActiveRef &) = delete;
};

} // namespace

#if !defined(SWEET_ICNSS_HOST_TEST)
void
wcnBridgeRxData(void *ctx, const uint8_t *eth, uint32_t len)
{
	(void)ctx;
	sweet_wifi_net_input(eth, len);
}

void
wcnBridgeLinkEvent(void *ctx, WcnLinkEventType ev, int32_t st)
{
	(void)ctx;
	if (ev == kWcnLinkEvLinkUp) {
		sweet_wifi_net_set_link(true);
	} else if (ev == kWcnLinkEvLinkDown) {
		sweet_wifi_net_set_link(false);
	}
	int32_t mapped = st;
	if (ev == kWcnLinkEvAssocDone) {
		IOReturn rc = (IOReturn)st;
		mapped = (rc == kIOReturnSuccess) ? 0
		       : (rc == kIOReturnTimeout) ? 60      /* ETIMEDOUT */
		       : (rc == kIOReturnNotPermitted) ? 80 /* EAUTH */
		       : 5;                                 /* EIO */
	}
	sweet_apple80211_on_driver_event((uint8_t)ev, mapped);
}
#endif

#if !defined(SWEET_ICNSS_HOST_TEST)
static void
wcnFillBridgeBss(const WcnScanBss &src, uint32_t ageMs, SweetWifiBss *dst)
{
	memset(dst, 0, sizeof(*dst));
	memcpy(dst->bssid, src.bssid, 6u);
	dst->freqMhz        = src.freqMhz;
	dst->rssiDbm        = src.rssiDbm;
	dst->channel        = src.channel;
	dst->security       = src.security;
	dst->ssidLen        = src.ssidLen;
	dst->flags          = (src.fromProbeResp ? (uint8_t)kSweetWifiBssFlagProbeResp : 0u) |
	                      (src.hiddenBeacon ? (uint8_t)kSweetWifiBssFlagHiddenBeacon : 0u);
	if (src.ssidLen > 0u) memcpy(dst->ssidRaw, src.ssidRaw, src.ssidLen);
	dst->beaconInterval = src.beaconInterval ? src.beaconInterval : 100u;
	dst->capInfo        = src.capInfo;
	dst->rateMbps       = src.negotiatedRateMbps;
	dst->bwMhz          = src.negotiatedBwMhz ? src.negotiatedBwMhz : 20u;
	dst->ageMs          = ageMs;
	dst->ieLen          = src.ieLen;
	if (src.ieLen > 0u) memcpy(dst->ies, src.ies, src.ieLen);
}

extern "C" bool
sweet_wcn3990_is_ready(void)
{
	WcnActiveRef drv;
	if (!drv) return false;
	Wcn3990Snapshot snap;
	drv->copySnapshot(&snap);
	return snap.runtimeActive;
}

extern "C" uint8_t
sweet_wcn3990_get_state(void)
{
	WcnActiveRef drv;
	if (!drv) return (uint8_t)kWcnStaInit;
	return (uint8_t)drv->getStaState();
}

extern "C" uint32_t
sweet_wcn3990_get_channels(SweetWifiChan *out, uint32_t maxCount)
{
	if (!out || maxCount == 0u) return 0u;
	uint32_t n = (kWcnScanChanCount < maxCount) ? kWcnScanChanCount : maxCount;
	for (uint32_t i = 0u; i < n; ++i) {
		uint16_t f = kDefaultScanFreqsMhz[i];
		out[i].freqMhz = f;
		/* 5 GHz UNII-2A (5260..5320 = ch 52..64) are DFS/passive. */
		bool isDfs = (f >= 5260u && f <= 5320u);
		out[i].flags = isDfs ? (uint16_t)(kSweetWifiChanFlagPassive | kSweetWifiChanFlagRadar) : 0u;
	}
	return n;
}

extern "C" bool
sweet_wcn3990_copy_bss(uint32_t index, SweetWifiBss *out)
{
	if (!out) return false;
	WcnActiveRef drv;
	if (!drv) return false;
	WcnHeapBuf bssBuf(sizeof(WcnScanBss));
	if (!bssBuf.ptr) return false;
	WcnScanBss *bss = (WcnScanBss *)bssBuf.ptr;
	uint32_t ageMs = 0u;
	if (!drv->copyScanBssAt(index, bss, &ageMs)) return false;
	wcnFillBridgeBss(*bss, ageMs, out);
	return true;
}

extern "C" bool
sweet_wcn3990_copy_joined(SweetWifiBss *out)
{
	if (!out) return false;
	WcnActiveRef drv;
	if (!drv) return false;
	WcnHeapBuf bssBuf(sizeof(WcnScanBss));
	if (!bssBuf.ptr) return false;
	WcnScanBss *bss = (WcnScanBss *)bssBuf.ptr;
	if (!drv->copyJoinedBss(bss)) return false;
	uint64_t nowMs = wcnNowMs();
	uint32_t ageMs = (nowMs >= bss->lastSeenMs) ? (uint32_t)(nowMs - bss->lastSeenMs) : 0u;
	wcnFillBridgeBss(*bss, ageMs, out);
	return true;
}

extern "C" void
sweet_wcn3990_clear_scan_cache(void)
{
	WcnActiveRef drv;
	if (drv) drv->clearScanCache();
}

extern "C" int
sweet_wcn3990_tx_eth(const uint8_t *ethFrame, uint32_t len)
{
	WcnActiveRef drv;
	if (!drv) return -1;
	return (drv->sendEthernetFrame(ethFrame, len, false) == kIOReturnSuccess) ? 0 : -1;
}

extern "C" int
sweet_wcn3990_do_scan(const uint16_t *freqsMhz, uint32_t count,
    const uint8_t *ssid, uint32_t ssidLen, bool passive)
{
	WcnActiveRef drv;
	if (!drv) return -1;
	return (drv->triggerScan(freqsMhz, count, ssid, ssidLen, passive) == kIOReturnSuccess) ? 0 : -1;
}

extern "C" void
sweet_wcn3990_cancel_scan(void)
{
	WcnActiveRef drv;
	if (drv) drv->cancelScan();
}

extern "C" int
sweet_wcn3990_do_join(const SweetWifiJoinReq *req)
{
	if (!req) return -1;
	WcnActiveRef drv;
	if (!drv) return -1;
	WcnJoinConfig cfg;
	memset(&cfg, 0, sizeof(cfg));
	memcpy(cfg.bssid, req->bssid, 6u);
	cfg.hasBssid      = req->hasBssid;
	memcpy(cfg.ssid, req->ssid, sizeof(cfg.ssid));
	cfg.ssidLen       = req->ssidLen;
	cfg.freqMhz       = req->freqMhz;
	cfg.security      = req->security;
	memcpy(cfg.passphrase, req->passphrase, sizeof(cfg.passphrase));
	cfg.passphraseLen = req->passphraseLen;
	memcpy(cfg.pmk, req->pmk, 32u);
	cfg.hasPmk        = req->hasPmk;
	cfg.useSha256Akm  = req->useSha256Akm;
	IOReturn rc = drv->joinNetwork(cfg);
	if (rc == kIOReturnSuccess) return 0;
	if (rc == kIOReturnTimeout) return 60;      /* ETIMEDOUT */
	if (rc == kIOReturnNotPermitted) return 80; /* EAUTH */
	return 5;                                   /* EIO */
}

extern "C" int
sweet_wcn3990_do_leave(void)
{
	WcnActiveRef drv;
	if (!drv) return 0;
	return (drv->leaveNetwork() == kIOReturnSuccess) ? 0 : -1;
}

extern "C" int
sweet_wcn3990_power_state(void)
{
	if (WcnActiveRegistry::shared().peek() != NULL) {
		return 1; /* ready */
	}
	IOQcomICNSS *icnss = IOQcomICNSS::copyController();
	if (!icnss) return 0; /* booting: ICNSS not yet registered */
	uint32_t st = icnss->getLifecycleState();
	icnss->release();
	return (int)st;
}

extern "C" bool
sweet_wcn3990_can_power_on(void)
{
	return sweet_wcn3990_power_state() == 1;
}

extern "C" int
sweet_wcn3990_set_radio_power(bool enable)
{
	static uint32_t sRadioPwrFailStreak = 0u;
	if (!enable) {
		sRadioPwrFailStreak = 0u;
		/* Cancel any in-flight scan first, then detach WITHOUT abortForRecovery() so
		 * drv->stop(false, true) keeps fStopping==false and runs the full ath10k_core_stop
		 * graceful WMI teardown (leaveNetwork -> VDEV_DELETE -> PDEV_SUSPEND -> WLAN_MODE=OFF)! */
		sweet_wcn3990_cancel_scan();
		bool owned = false;
		IOQcomWcn3990 *drv = WcnActiveRegistry::shared().detachAndDrain(NULL, false, false, &owned);
		if (drv) {
			drv->stop(false, true);
			if (owned) delete drv;
		}
		SWEET_LOG_INFO("SWEET WIFI: planID=W7b phase=radio-power enable=0 result=0\n");
		return 0;
	}

	if (WcnActiveRegistry::shared().peek() != NULL) {
		sRadioPwrFailStreak = 0u;
		return 0;
	}
	IOQcomICNSS *icnss = IOQcomICNSS::copyController();
	if (!icnss) {
		uint32_t streak = ++sRadioPwrFailStreak;
		if (streak <= 3u || (streak % 100u) == 0u) {
			SWEET_LOG_WARN("SWEET WIFI: planID=W7b phase=radio-power enable=1 result=%d detail=no-icnss streak=%u\n",
			    kIOReturnNotReady, streak);
		}
		return -1;
	}
	IOReturn rc = icnss->enableWlanForResume();
	if (rc == kIOReturnSuccess) {
		rc = sweet_wcn3990_start_runtime(icnss, true, true);
		if (rc != kIOReturnSuccess) {
			(void)icnss->disableWlanForTeardown();
		}
	}
	icnss->release();
	if (rc == kIOReturnSuccess) {
		sRadioPwrFailStreak = 0u;
		SWEET_LOG_INFO("SWEET WIFI: planID=W7b phase=radio-power enable=1 result=0\n");
		return 0;
	}
	uint32_t streak = ++sRadioPwrFailStreak;
	if (streak <= 3u || (streak % 100u) == 0u) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W7b phase=radio-power enable=1 result=%d streak=%u\n", rc, streak);
	}
	return -1;
}
#endif /* !SWEET_ICNSS_HOST_TEST */

IOReturn
sweet_wcn3990_run_scan(IOQcomICNSS *icnss)
{
	if (!icnss) return kIOReturnBadArgument;
	IOQcomWcn3990 *drv = new IOQcomWcn3990();
	if (!drv) return kIOReturnNoMemory;
	WcnActiveRegistry::shared().publishForced(drv, false);
	IOReturn rc = drv->runBringupAndScan(icnss);
	(void)WcnActiveRegistry::shared().detachAndDrain(drv, false, false, NULL);
	delete drv;
	return rc;
}

IOReturn
sweet_wcn3990_start_runtime(IOQcomICNSS *icnss, bool isRecovery, bool skipInitialScan)
{
	if (!icnss) return kIOReturnBadArgument;
	if (WcnActiveRegistry::shared().peek() != NULL) return kIOReturnSuccess;
	IOQcomWcn3990 *drv = new IOQcomWcn3990();
	if (!drv) return kIOReturnNoMemory;
	if (!WcnActiveRegistry::shared().publishIfEmpty(drv, true)) {
		delete drv;
		return kIOReturnSuccess;
	}
	IOReturn rc = drv->startRuntime(icnss, isRecovery, skipInitialScan);
	if (rc != kIOReturnSuccess) {
		(void)WcnActiveRegistry::shared().detachAndDrain(drv, false, true, NULL);
		delete drv;
	}
	return rc;
}

IOQcomWcn3990 *
sweet_wcn3990_get_active(void)
{
	return WcnActiveRegistry::shared().peek();
}

void
sweet_wcn3990_on_pdr_down(void)
{
	WcnActiveRef drv;
	if (drv) drv->abortForRecovery();
}

void
sweet_wcn3990_set_power_save(bool enable)
{
	WcnActiveRef drv;
	if (drv) (void)drv->setPowerSave(enable);
}

void
sweet_wcn3990_stop_for_recovery(void)
{
	bool owned = false;
	IOQcomWcn3990 *drv = WcnActiveRegistry::shared().detachAndDrain(NULL, true, true, &owned);
	if (!drv || !owned) return;
	drv->stop(true);
	delete drv;
}

void
sweet_wcn3990_stop(void)
{
	{
		WcnActiveRef active;
		if (active) active->cancelScan();
	}
	bool owned = false;
	IOQcomWcn3990 *drv = WcnActiveRegistry::shared().detachAndDrain(NULL, false, false, &owned);
	if (!drv) return;
	drv->stop(false);
	if (owned) delete drv;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
