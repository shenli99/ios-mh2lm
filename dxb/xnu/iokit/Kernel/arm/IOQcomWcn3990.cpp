/*
 * Qualcomm SM8150 WCN3990 Native SNOC Wi-Fi Driver (IOQcomWcn3990) — W3b/W4a Runtime.
 */
#include "IOQcomWcn3990.h"
#include "IOQcomWpaCrypto.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <string.h>
#if defined(SWEET_ICNSS_HOST_TEST)
#include <stdlib.h>
#else
#include <kern/locks.h>
#include <pexpert/pexpert.h>
#include "../../../bsd/dev/sweet_wifi_bridge.h"
extern "C" void read_random(void *buffer, unsigned int numBytes);
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

/* W5.5a: RAII heap scratch guard so cold control-plane paths never place >=256B buffers on stack. */
struct WcnHeapBuf {
	uint8_t *ptr;
	size_t   len;

	explicit WcnHeapBuf(size_t n) : ptr(NULL), len(n)
	{
		if (n > 0u) {
#if defined(SWEET_ICNSS_HOST_TEST)
			ptr = (uint8_t *)malloc(n);
#else
			ptr = (uint8_t *)IOMalloc(n);
#endif
		}
	}
	~WcnHeapBuf(void)
	{
		if (ptr) {
#if defined(SWEET_ICNSS_HOST_TEST)
			free(ptr);
#else
			IOFree(ptr, len);
#endif
			ptr = NULL;
		}
	}
	WcnHeapBuf(const WcnHeapBuf &) = delete;
	WcnHeapBuf &operator=(const WcnHeapBuf &) = delete;
};

static const uint16_t kDefaultScanFreqsMhz[kWcnScanChanCount] = {
	/* 2.4 GHz channels 1..13 */
	2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u,
	2447u, 2452u, 2457u, 2462u, 2467u, 2472u,
	/* 5 GHz channels 36,40,44,48,52,56,60,64,149,153,157,161,165 */
	5180u, 5200u, 5220u, 5240u, 5260u, 5280u, 5300u, 5320u,
	5745u, 5765u, 5785u, 5805u, 5825u,
};

static inline uint64_t
wcnLe64(const uint8_t *p)
{
	return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
	       ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
	       ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
	       ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static inline uint16_t
wcnBe16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void
wcnPutBe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)((v >> 8) & 0xffu);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline uint32_t
wcnRoundUp4(uint32_t n)
{
	return (n + 3u) & ~3u;
}

static inline uint16_t
wcnLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
wcnLe32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
wcnPutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
wcnPutLe32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void
wcnPutLe64(uint8_t *p, uint64_t v)
{
	wcnPutLe32(p + 0u, (uint32_t)(v & 0xffffffffULL));
	wcnPutLe32(p + 4u, (uint32_t)(v >> 32));
}

static inline void
wcnPutTlvHdr(uint8_t *p, uint16_t tag, uint16_t len)
{
	/* WMI-TLV wire order (wmi-tlv.h:1578): __le16 len; __le16 tag; */
	wcnPutLe16(p + 0u, len);
	wcnPutLe16(p + 2u, tag);
}

static inline uint32_t
wcnCeBase(uint32_t ceId)
{
	return kIOQcomWcn3990Ce0Base + ceId * kIOQcomWcn3990CeStride;
}

static inline void
wcnDmaWriteBarrier(void)
{
#if defined(__aarch64__) && !defined(SWEET_ICNSS_HOST_TEST)
	__asm__ volatile("dsb st" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void
wcnDmaReadBarrier(void)
{
#if defined(__aarch64__) && !defined(SWEET_ICNSS_HOST_TEST)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

static inline uint64_t
wcnNowMs(void)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	uint64_t abstime = 0ULL, ns = 0ULL;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns / 1000000ULL;
#else
	return 0ULL;
#endif
}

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

private:
	IOQcomWcn3990 *fActive;
	bool           fOwned;
#if !defined(SWEET_ICNSS_HOST_TEST)
	uint32_t       fRefs;
	uint32_t       fDrainChan;
#endif
};

static WcnActiveRegistry gWcnRegistry;

struct WcnActiveRef {
	IOQcomWcn3990 *drv;
	WcnActiveRef(void) : drv(gWcnRegistry.acquire()) {}
	~WcnActiveRef(void) { if (drv) gWcnRegistry.release(drv); }
	IOQcomWcn3990 *operator->(void) const { return drv; }
	explicit operator bool(void) const { return drv != NULL; }
	WcnActiveRef(const WcnActiveRef &) = delete;
	WcnActiveRef &operator=(const WcnActiveRef &) = delete;
};

} /* namespace */

/* ---- Standalone Pure Codecs & 802.11 Beacon/ProbeResp Parser (host-testable) ---- */

uint8_t
ioQcomWcnFreqToChannel(uint16_t freqMhz)
{
	if (freqMhz == 2484u) return 14u;
	if (freqMhz >= 2412u && freqMhz <= 2472u && ((freqMhz - 2412u) % 5u) == 0u) {
		return (uint8_t)(1u + (freqMhz - 2412u) / 5u);
	}
	if (freqMhz >= 5180u && freqMhz <= 5885u && ((freqMhz - 5000u) % 5u) == 0u) {
		return (uint8_t)((freqMhz - 5000u) / 5u);
	}
	return 0u;
}

uint16_t
ioQcomWcnChannelToFreq(uint32_t chanOrFreq)
{
	if (chanOrFreq >= 2412u && chanOrFreq <= 5925u) {
		return (uint16_t)chanOrFreq;
	}
	if (chanOrFreq >= 1u && chanOrFreq <= 13u) {
		return (uint16_t)(2407u + chanOrFreq * 5u);
	}
	if (chanOrFreq == 14u) {
		return 2484u;
	}
	if (chanOrFreq >= 36u && chanOrFreq <= 177u) {
		return (uint16_t)(5000u + chanOrFreq * 5u);
	}
	return 0u;
}

const char *
ioQcomWcnSecurityName(uint8_t sec)
{
	switch (sec) {
	case kWcnSecOpen:    return "OPEN";
	case kWcnSecWep:     return "WEP";
	case kWcnSecWpa:     return "WPA";
	case kWcnSecWpa2:    return "WPA2";
	case kWcnSecWpa3Sae: return "WPA3";
	case kWcnSecWpa23:   return "WPA2/3";
	default:             return "?";
	}
}

bool
ioQcomWcnParseBeaconOrProbe(const uint8_t *frame, uint32_t frameLen,
    uint16_t freqMhz, int16_t rssiDbm, WcnScanBss *out)
{
	if (!frame || !out || frameLen < 36u) return false;
	/* 802.11 MAC header (24 B) + fixed Beacon/ProbeResp body (12 B):
	 *   FC[0]: type = bits[3:2] (0=mgmt), subtype = bits[7:4] (8=Beacon, 5=ProbeResp). */
	uint8_t fc0 = frame[0];
	uint8_t ftype = (uint8_t)((fc0 >> 2) & 0x3u);
	uint8_t fsub  = (uint8_t)((fc0 >> 4) & 0xfu);
	if (ftype != 0u || (fsub != 8u && fsub != 5u)) return false;

	memset(out, 0, sizeof(*out));
	memcpy(out->bssid, frame + 16u, 6u);
	out->freqMhz        = freqMhz;
	out->channel        = ioQcomWcnFreqToChannel(freqMhz);
	out->rssiDbm        = rssiDbm;
	out->beaconInterval = wcnLe16(frame + 32u);
	uint16_t capab      = wcnLe16(frame + 34u);
	out->capInfo        = capab;
	out->fromProbeResp  = (fsub == 5u);
	uint32_t rawIeLen   = frameLen - 36u;
	if (rawIeLen > sizeof(out->ies)) rawIeLen = (uint32_t)sizeof(out->ies);
	if (rawIeLen > 0u) {
		memcpy(out->ies, frame + 36u, rawIeLen);
		out->ieLen = (uint16_t)rawIeLen;
	}
	bool privacy = (capab & 0x0010u) != 0u;
	bool hasRsn = false, hasWpa = false, hasPsk = false, hasSae = false;

	uint32_t pos = 36u;
	while (pos + 2u <= frameLen) {
		uint8_t ieId  = frame[pos + 0u];
		uint8_t ieLen = frame[pos + 1u];
		pos += 2u;
		if (pos + (uint32_t)ieLen > frameLen) break;
		const uint8_t *val = frame + pos;

		if (ieId == 0u) { /* SSID */
			uint32_t n = (ieLen > 32u) ? 32u : (uint32_t)ieLen;
			out->ssidLen = (uint8_t)n;
			if (n > 0u) memcpy(out->ssidRaw, val, n);
			for (uint32_t i = 0u; i < n; ++i) {
				uint8_t c = val[i];
				out->ssid[i] = (c >= 0x20u && c <= 0x7eu && c != '"') ? (char)c : '?';
			}
			out->ssid[n] = '\0';
		} else if (ieId == 3u && ieLen == 1u && val[0] >= 1u && val[0] <= 14u) {
			/* Prefer Beacon DS Parameter Set IE for 2.4 GHz to avoid adjacent-channel bleed. */
			if (out->channel == 0u || out->freqMhz < 5000u) {
				out->channel = val[0];
				out->freqMhz = ioQcomWcnChannelToFreq(val[0]);
			}
		} else if (ieId == 48u && ieLen >= 8u) { /* RSN IE (0x30) */
			hasRsn = true;
			uint32_t totalRsn = 2u + (uint32_t)ieLen;
			if (totalRsn <= sizeof(out->rsnIe)) {
				memcpy(out->rsnIe, frame + pos - 2u, totalRsn);
				out->rsnIeLen = (uint8_t)totalRsn;
			}
			/* version(2) + group(4) + pairwise_cnt(2) + pairwise(4*p) + akm_cnt(2) + akm(4*a) + caps(2) */
			uint32_t rpos = 6u;
			if (rpos + 2u <= ieLen) {
				uint16_t pcnt = wcnLe16(val + rpos);
				rpos += 2u + (uint32_t)pcnt * 4u;
				if (rpos + 2u <= ieLen) {
					uint16_t acnt = wcnLe16(val + rpos);
					rpos += 2u;
					for (uint16_t a = 0u; a < acnt && rpos + 4u <= ieLen; ++a, rpos += 4u) {
						if (val[rpos] == 0x00u && val[rpos + 1u] == 0x0fu && val[rpos + 2u] == 0xacu) {
							uint8_t suite = val[rpos + 3u];
							if (suite == 8u) hasSae = true;
							else if (suite == 6u) { hasPsk = true; out->hasSha256Akm = true; }
							else if (suite == 2u || suite == 1u) hasPsk = true;
						}
					}
					if (rpos + 2u <= ieLen) {
						uint16_t rsnCaps = wcnLe16(val + rpos);
						out->hasPmfRequired = (rsnCaps & (1u << 6)) != 0u;
						out->hasPmfCapable  = (rsnCaps & (1u << 7)) != 0u;
					}
				}
			}
		} else if (ieId == 221u && ieLen >= 4u) { /* Vendor Specific: MSFT WPA1 OUI */
			if (val[0] == 0x00u && val[1] == 0x50u && val[2] == 0xf2u && val[3] == 0x01u) {
				hasWpa = true;
			}
		}
		pos += (uint32_t)ieLen;
	}

	if (hasRsn) {
		if (hasSae && hasPsk) out->security = kWcnSecWpa23;
		else if (hasSae)      out->security = kWcnSecWpa3Sae;
		else                  out->security = kWcnSecWpa2;
	} else if (hasWpa) {
		out->security = kWcnSecWpa;
	} else if (privacy) {
		out->security = kWcnSecWep;
	} else {
		out->security = kWcnSecOpen;
	}
	return true;
}

bool
ioQcomWcnDecodeWmiSvcReady(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiSvcReadyInfo *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	bool gotEv = false;
	bool gotSvcBitmap = false;

	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		if (out->tlvCount < 6u) {
			out->tlvTags[out->tlvCount] = tag;
			out->tlvLens[out->tlvCount] = len;
			out->tlvCount++;
		}
		const uint8_t *val = tlvBuf + pos;

		if (tag == kWcnWmiTagSvcReadyEv && len >= 80u) {
			out->fwBuildVers = wcnLe32(val + 0u);
			out->abiVer0     = wcnLe32(val + 4u);
			out->abiVer1     = wcnLe32(val + 8u);
			out->phyCapab    = wcnLe32(val + 28u);
			out->numRfChains = wcnLe32(val + 36u);
			out->htCap       = wcnLe32(val + 40u);
			out->vhtCap      = wcnLe32(val + 44u);
			out->minTxPower  = wcnLe32(val + 52u);
			out->maxTxPower  = wcnLe32(val + 56u);
			out->numMemReqs  = wcnLe32(val + 72u);
			gotEv = true;
		} else if (tag == kWcnWmiTagHalRegCaps && len >= 4u) {
			out->eepromRd = wcnLe32(val + 0u);
		} else if (tag == kWcnWmiTagArrayU32 && !gotSvcBitmap && len >= 12u) {
			/* First ARRAY_UINT32 is wmi_service_bitmap (32 * u32, 4 bits per word per
			 * WMI_SERVICE_IS_ENABLED: svc_bmap[id/4] & BIT(id%4)); a second ARRAY_UINT32
			 * (wlan_dbs_hw_mode_list on WCN3990) MUST NOT overwrite it! */
			uint32_t words = (uint32_t)len / 4u;
			if (words > 32u) words = 32u;
			for (uint32_t wi = 0u; wi < words; ++wi) {
				out->svcBitmap[wi] = wcnLe32(val + wi * 4u);
			}
			out->svcBitmapWords = words;
			/* WMI_TLV_SERVICE_RX_FULL_REORDER = id 65 -> word 16, bit 1 (4-bit/word);
			 * MGMT_TX_HTT = id 75 (word 18, bit 3), MGMT_TX_WMI = id 76 (word 19, bit 0),
			 * PEER_ASSOC_CONF = id 79 (word 19, bit 3). */
			if (words > 16u) {
				out->hasRxFullReorder = ((out->svcBitmap[16] & (1u << 1)) != 0u);
				if (words > 18u) out->hasMgmtTxHtt     = ((out->svcBitmap[18] & (1u << 3)) != 0u);
				if (words > 19u) {
					out->hasMgmtTxWmi     = ((out->svcBitmap[19] & (1u << 0)) != 0u);
					out->hasPeerAssocConf = ((out->svcBitmap[19] & (1u << 3)) != 0u);
				}
			} else {
				out->hasRxFullReorder = ((out->svcBitmap[2] & (1u << 1)) != 0u);
			}
			gotSvcBitmap = true;
		} else if (tag == kWcnWmiTagArrayStruct) {
			uint32_t mpos = 0u;
			uint32_t cnt = 0u;
			while (mpos + 4u <= (uint32_t)len && cnt < 8u) {
				uint16_t mlen = wcnLe16(val + mpos + 0u);
				uint16_t mtag = wcnLe16(val + mpos + 2u);
				mpos += 4u;
				if (mpos + (uint32_t)mlen > (uint32_t)len) break;
				if (mtag == kWcnWmiTagHostMemReq && mlen >= 16u) {
					out->memReqs[cnt].reqId       = wcnLe32(val + mpos + 0u);
					out->memReqs[cnt].unitSize    = wcnLe32(val + mpos + 4u);
					out->memReqs[cnt].numUnitInfo = wcnLe32(val + mpos + 8u);
					out->memReqs[cnt].numUnits    = wcnLe32(val + mpos + 12u);
					cnt++;
				}
				mpos += (uint32_t)mlen;
			}
			out->numMemReqs = cnt;
		}
		pos += (uint32_t)len;
	}
	return gotEv;
}

bool
ioQcomWcnDecodeWmiReady(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiReadyInfo *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		if (tag == kWcnWmiTagReadyEv && len >= 36u) {
			memcpy(out->mac, tlvBuf + pos + 24u, 6u);
			out->status = wcnLe32(tlvBuf + pos + 32u);
			return true;
		}
		pos += (uint32_t)len;
	}
	return false;
}

bool
ioQcomWcnDecodeWmiScanEvent(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *evTypeOut, uint32_t *reasonOut, uint32_t *freqOut)
{
	if (!tlvBuf || tlvLen < 4u || !evTypeOut) return false;
	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		if (tag == kWcnWmiTagScanEv && len >= 24u) {
			*evTypeOut = wcnLe32(tlvBuf + pos + 0u);
			if (reasonOut) *reasonOut = wcnLe32(tlvBuf + pos + 4u);
			if (freqOut)   *freqOut   = wcnLe32(tlvBuf + pos + 8u);
			return true;
		}
		pos += (uint32_t)len;
	}
	return false;
}

bool
ioQcomWcnDecodeWmiMgmtRx(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiMgmtRxMeta *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	bool gotHdr = false;
	const uint8_t *framePtr = NULL;
	uint32_t arrayLen = 0u;

	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		const uint8_t *val = tlvBuf + pos;
		if (tag == kWcnWmiTagMgmtRxHdr && len >= 24u) {
			out->channelMhz = wcnLe32(val + 0u);
			out->snr        = wcnLe32(val + 4u);
			out->rate       = wcnLe32(val + 8u);
			out->phyMode    = wcnLe32(val + 12u);
			out->bufLen     = wcnLe32(val + 16u);
			out->status     = wcnLe32(val + 20u);
			gotHdr = true;
		} else if (tag == kWcnWmiTagArrayByte) {
			framePtr = val;
			arrayLen = (uint32_t)len;
		}
		pos += (uint32_t)len;
	}
	if (!gotHdr || !framePtr || out->bufLen == 0u || out->bufLen > arrayLen) {
		return false;
	}
	out->frame = framePtr;
	return true;
}

bool
ioQcomWcnDecodeWmiPdevStats(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiPdevStats *out)
{
	if (!tlvBuf || tlvLen < 4u || !out) return false;
	memset(out, 0, sizeof(*out));
	uint32_t numPdev = 0u, numMib = 0u;
	const uint8_t *data = NULL;
	uint32_t dataLen = 0u;

	uint32_t pos = 0u;
	while (pos + 4u <= tlvLen) {
		uint16_t len = wcnLe16(tlvBuf + pos + 0u);
		uint16_t tag = wcnLe16(tlvBuf + pos + 2u);
		pos += 4u;
		if (pos + (uint32_t)len > tlvLen) return false;
		const uint8_t *val = tlvBuf + pos;
		if (tag == kWcnWmiTagStatsEv && len >= 24u) {
			numPdev = wcnLe32(val + 4u);
			if (len >= 28u) {
				numMib = wcnLe32(val + 24u);
			}
		} else if (tag == kWcnWmiTagArrayByte) {
			data = val;
			dataLen = (uint32_t)len;
		}
		pos += (uint32_t)len;
	}
	/* wmi_pdev_stats_v2 (AR900B/WCN3990) = base(28 B) + tx_v2(140 B) + rx_v2(60 B) + mem(8 B) + peer(4 B) = 240 B;
	 * legacy wmi_pdev_stats_v1 = base(28 B) + tx_v1(92 B) + rx_v1(56 B) + peer(4 B) = 180 B. */
	if (numPdev == 0u || !data || dataLen < 176u) return false;
	out->numPdev = numPdev;
	out->numMib  = numMib;
	out->dataLen = dataLen;
	const bool isV2 = (dataLen >= 228u);
	const uint32_t stride = isV2 ? 240u : 180u;
	uint32_t count = 0u;
	for (uint32_t i = 0u; i < numPdev; ++i) {
		uint32_t off = i * stride;
		uint32_t minNeed = isV2 ? 228u : 176u;
		if (off + minNeed > dataLen) break;
		const uint8_t *elem = data + off;
		int32_t nf = (int32_t)wcnLe32(elem + 0u);
		if (nf != 0 || count == 0u) out->chanNf = nf;
		out->phyErrCnt += wcnLe32(elem + 20u);
		const uint8_t *tx = elem + 28u;
		const uint8_t *rx = elem + (isV2 ? 168u : 120u);
		out->txLocalEnqued += wcnLe32(tx + 20u);
		out->txHwQueued    += wcnLe32(tx + 28u);
		out->txHwReaped    += wcnLe32(tx + 32u);
		if (isV2) {
			out->txSeqPosted += wcnLe32(tx + 100u);
			out->txSeqDone   += wcnLe32(tx + 108u);
		}
		out->rxStatusRcvd  += wcnLe32(rx +  4u);
		out->rxHttMpdus    += wcnLe32(rx + 28u);
		out->rxLocMpdus    += wcnLe32(rx + 36u);
		out->rxPhyErrs     += wcnLe32(rx + 44u);
		out->rxPhyErrDrop  += wcnLe32(rx + 48u);
		out->rxMpduErrs    += wcnLe32(rx + 52u);
		if (isV2) {
			out->rxOvflErrs += wcnLe32(rx + 56u);
		}
		count++;
	}
	if (numMib > 0u) {
		uint32_t mibOff = numPdev * stride;
		if (mibOff + 28u <= dataLen) {
			const uint8_t *mb = data + mibOff;
			out->mibRxFrag   = wcnLe32(mb + 12u);
			out->mibRxFcsErr = wcnLe32(mb + 20u);
			out->mibTxFrm    = wcnLe32(mb + 24u);
		}
	}
	return (count > 0u);
}

bool
ioQcomWcnEncodeWmiInit(const WcnWmiHostMemChunk *chunks, uint32_t chunkCount,
    bool rxFullReorder, uint8_t *buf, uint32_t cap, uint32_t *lenOut, uint32_t chainMask)
{
	if (!buf || !lenOut || chunkCount > kWcnMaxHostMemChunks ||
	    (chunkCount > 0u && !chunks)) {
		return false;
	}
	if (chainMask == 0u || chainMask > 0x7u) chainMask = 0x3u;
	const uint32_t kInitCmdLen = 28u;
	const uint32_t kResCfgLen  = 176u; /* 44 * __le32 (verified wmi-tlv.h) */
	const uint32_t chunksLen   = chunkCount * (4u + 12u);
	const uint32_t total       = (4u + kInitCmdLen) + (4u + kResCfgLen) + (4u + chunksLen);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	/* TLV 1: WMI_TLV_TAG_STRUCT_INIT_CMD (28 B) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagInitCmd, (uint16_t)kInitCmdLen);
	pos += 4u;
	wcnPutLe32(buf + pos +  0u, kWcnWmiAbiVer0);
	wcnPutLe32(buf + pos +  4u, kWcnWmiAbiVer1);
	wcnPutLe32(buf + pos +  8u, kWcnWmiAbiNs0);
	wcnPutLe32(buf + pos + 12u, kWcnWmiAbiNs1);
	wcnPutLe32(buf + pos + 16u, kWcnWmiAbiNs2);
	wcnPutLe32(buf + pos + 20u, kWcnWmiAbiNs3);
	wcnPutLe32(buf + pos + 24u, chunkCount);
	pos += kInitCmdLen;

	/* TLV 2: WMI_TLV_TAG_STRUCT_RESOURCE_CONFIG (176 B, matches wmi-tlv.c:1542-1595) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagResourceCfg, (uint16_t)kResCfgLen);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +   0u, kWcnTargetNumVdevs);           /* num_vdevs = 4 */
	wcnPutLe32(c +   4u, kWcnTargetNumPeers);           /* num_peers = 14 */
	wcnPutLe32(c +   8u, rxFullReorder ? kWcnTargetNumVdevs : 0u); /* num_offload_peers */
	wcnPutLe32(c +  12u, rxFullReorder ? kWcnTargetNumVdevs : 0u); /* num_offload_reorder_bufs */
	wcnPutLe32(c +  16u, 2u);                           /* num_peer_keys */
	wcnPutLe32(c +  20u, kWcnTargetNumTids);            /* num_tids = 66 */
	wcnPutLe32(c +  24u, kWcnTargetAstSkidLimit);       /* ast_skid_limit = 6 */
	wcnPutLe32(c +  28u, 0x7u);                         /* tx_chain_mask (ath10k wmi-tlv.c:1558) */
	wcnPutLe32(c +  32u, 0x7u);                         /* rx_chain_mask (ath10k wmi-tlv.c:1559) */
	(void)chainMask;
	wcnPutLe32(c +  36u, 0x64u);                        /* rx_timeout_pri[0] */
	wcnPutLe32(c +  40u, 0x64u);                        /* rx_timeout_pri[1] */
	wcnPutLe32(c +  44u, 0x64u);                        /* rx_timeout_pri[2] */
	wcnPutLe32(c +  48u, 0x28u);                        /* rx_timeout_pri[3] */
	wcnPutLe32(c +  52u, kWcnRxDecapEthernet);          /* rx_decap_mode = ETHERNET (2) */
	wcnPutLe32(c +  56u, 4u);                           /* scan_max_pending_reqs */
	wcnPutLe32(c +  60u, kWcnTargetNumVdevs);           /* bmiss_offload_max_vdev */
	wcnPutLe32(c +  64u, kWcnTargetNumVdevs);           /* roam_offload_max_vdev */
	wcnPutLe32(c +  68u, 8u);                           /* roam_offload_max_ap_profiles */
	wcnPutLe32(c +  84u, 0x400u);                       /* tx_dbg_log_size */
	wcnPutLe32(c +  88u, kWcnTargetNumWdsEntries);      /* num_wds_entries = 2 */
	wcnPutLe32(c + 108u, 2u);                           /* gtk_offload_max_vdev */
	wcnPutLe32(c + 112u, kWcnTargetNumMsduDesc);        /* num_msdu_desc = 1056 */
	wcnPutLe32(c + 116u, 2u);                           /* max_frag_entries */
	wcnPutLe32(c + 120u, 1u);                           /* num_tdls_vdevs */
	wcnPutLe32(c + 124u, 0x20u);                        /* num_tdls_conn_table_entries */
	wcnPutLe32(c + 128u, 3u);                           /* beacon_tx_offload_max_vdev */
	wcnPutLe32(c + 132u, 5u);                           /* num_multicast_filter_entries */
	wcnPutLe32(c + 136u, 22u);                          /* num_wow_filters (TARGET_TLV_NUM_WOW_PATTERNS) */
	wcnPutLe32(c + 140u, 6u);                           /* num_keep_alive_pattern */
	wcnPutLe32(c + 148u, 1u);                           /* max_tdls_concurrent_sleep_sta */
	wcnPutLe32(c + 152u, 1u);                           /* max_tdls_concurrent_buffer_sta */
	pos += kResCfgLen;

	/* TLV 3: WMI_TLV_TAG_ARRAY_STRUCT of host_memory_chunk */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayStruct, (uint16_t)chunksLen);
	pos += 4u;
	for (uint32_t i = 0u; i < chunkCount; ++i) {
		wcnPutTlvHdr(buf + pos, kWcnWmiTagHostMemChunk, 12u);
		pos += 4u;
		wcnPutLe32(buf + pos + 0u, chunks[i].reqId);
		wcnPutLe32(buf + pos + 4u, chunks[i].iova);
		wcnPutLe32(buf + pos + 8u, chunks[i].size);
		pos += 12u;
	}

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiPdevSetParam(uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 16u) return false;
	memset(buf, 0, 16u);
	wcnPutTlvHdr(buf + 0u, kWcnWmiTagPdevSetParamCmd, 12u);
	wcnPutLe32(buf +  4u, 0u); /* pdev_id */
	wcnPutLe32(buf +  8u, paramId);
	wcnPutLe32(buf + 12u, paramValue);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiPdevSetRegdomain(uint32_t regd, uint32_t ctl2g, uint32_t ctl5g,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 28u) return false;
	memset(buf, 0, 28u);
	wcnPutTlvHdr(buf + 0u, kWcnWmiTagPdevSetRdCmd, 24u);
	wcnPutLe32(buf +  4u, 0u);    /* pdev_id */
	wcnPutLe32(buf +  8u, regd);  /* regd */
	wcnPutLe32(buf + 12u, regd);  /* regd_2ghz */
	wcnPutLe32(buf + 16u, regd);  /* regd_5ghz */
	wcnPutLe32(buf + 20u, ctl2g); /* conform_limit_2ghz */
	wcnPutLe32(buf + 24u, ctl5g); /* conform_limit_5ghz */
	*lenOut = 28u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevCreate(uint32_t vdevId, const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!mac || !buf || !lenOut) return false;
	const uint32_t kCmdLen = 20u; /* 3*u32 + wmi_mac_addr(8 B) */
	if (4u + kCmdLen > cap) return false;
	memset(buf, 0, 4u + kCmdLen);
	wcnPutTlvHdr(buf, kWcnWmiTagVdevCreateCmd, (uint16_t)kCmdLen);
	wcnPutLe32(buf +  4u, vdevId);
	wcnPutLe32(buf +  8u, kWcnWmiVdevTypeSta);
	wcnPutLe32(buf + 12u, 0u); /* WMI_TLV_VDEV_SUBTYPE_NONE */
	memcpy(buf + 16u, mac, 6u);
	*lenOut = 4u + kCmdLen;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevDelete(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 8u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevDeleteCmd, 4u);
	wcnPutLe32(buf + 4u, vdevId);
	*lenOut = 8u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevSetParam(uint32_t vdevId, uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 16u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevSetParamCmd, 12u);
	wcnPutLe32(buf +  4u, vdevId);
	wcnPutLe32(buf +  8u, paramId);
	wcnPutLe32(buf + 12u, paramValue);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiStaPsParam(uint32_t vdevId, uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 16u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagStaPsParamCmd, 12u);
	wcnPutLe32(buf +  4u, vdevId);
	wcnPutLe32(buf +  8u, paramId);
	wcnPutLe32(buf + 12u, paramValue);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiScanChanList(const uint16_t *freqsMhz, uint32_t count,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!freqsMhz || count == 0u || count > 64u || !buf || !lenOut) return false;
	const uint32_t chanElemLen = 4u + 24u; /* wmi_tlv(4) + wmi_channel(24) */
	const uint32_t arrLen      = count * chanElemLen;
	const uint32_t total       = (4u + 4u) + (4u + arrLen);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagScanChanListCmd, 4u);
	pos += 4u;
	wcnPutLe32(buf + pos, count);
	pos += 4u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayStruct, (uint16_t)arrLen);
	pos += 4u;
	for (uint32_t i = 0u; i < count; ++i) {
		uint32_t mhz = (uint32_t)freqsMhz[i];
		bool is5g = (mhz >= 5000u);
		/* Match ath10k_update_channel_list(): MODE_11A=0 / MODE_11G=1 +
		 * HT40_PLUS(1<<6) | ADHOC_ALLOWED(1<<8) | ALLOW_HT(1<<11) | ALLOW_VHT(1<<12). */
		uint32_t flags = (is5g ? 0u : 1u) | (1u << 6) | (1u << 8) | (1u << 11) | (1u << 12);
		wcnPutTlvHdr(buf + pos, kWcnWmiTagChannel, 24u);
		pos += 4u;
		wcnPutLe32(buf + pos +  0u, mhz);
		wcnPutLe32(buf + pos +  4u, mhz);
		wcnPutLe32(buf + pos +  8u, 0u);
		wcnPutLe32(buf + pos + 12u, flags);
		/* reginfo0: min_power=0, max_power=40 (20dBm), reg_power=40, reg_classid=0 */
		buf[pos + 16u] = 0u;
		buf[pos + 17u] = 40u;
		buf[pos + 18u] = 40u;
		buf[pos + 19u] = 0u;
		/* reginfo1: antenna_max=0, max_tx_power=40 */
		buf[pos + 20u] = 0u;
		buf[pos + 21u] = 40u;
		pos += 24u;
	}

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiStartScan(uint32_t vdevId, uint32_t scanId,
    const uint16_t *freqsMhz, uint32_t count, const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut, bool passive,
    const uint8_t *ssid, uint32_t ssidLen, bool connected)
{
	(void)mac;
	if (!freqsMhz || count == 0u || count > 64u || !buf || !lenOut) return false;
	if (ssidLen > 32u || (ssidLen > 0u && !ssid)) return false;
	const bool hasDirected   = (ssid != NULL && ssidLen > 0u);
	if (hasDirected) passive = false; /* Directed hidden-SSID scan must send active Probe Req. */
	const uint32_t kCmdLen   = 100u; /* common(60) + 6*u32(24) + mac(8) + mask(8) */
	const uint32_t chanLen   = count * 4u;
	/* Active directed scan sends [directed SSID, wildcard empty SSID] so both hidden & visible APs reply. */
	const uint32_t numSsids  = passive ? 0u : (hasDirected ? 2u : 1u);
	const uint32_t ssidBytes = numSsids * 36u;
	const uint32_t bssidLen  = 8u;   /* 1 broadcast BSSID ff:ff:ff:ff:ff:ff */
	const uint32_t total     = (4u + kCmdLen) + (4u + chanLen) + (4u + ssidBytes) +
	                           (4u + bssidLen) + 4u;
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagStartScanCmd, (uint16_t)kCmdLen);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, kWcnWmiScanReqPrefix | (scanId & 0xfffu)); /* scan_id */
	wcnPutLe32(c +  4u, kWcnWmiScanReqPrefix | 1u);                /* scan_req_id */
	wcnPutLe32(c +  8u, vdevId);                                   /* vdev_id */
	wcnPutLe32(c + 12u, 1u);                                       /* WMI_SCAN_PRIORITY_LOW */
	/* Exact ath10k_wmi_start_scan_init() notify_scan_events = 0x11f */
	wcnPutLe32(c + 16u, kWcnWmiScanEvStarted | kWcnWmiScanEvCompleted |
	                    kWcnWmiScanEvBssChan | kWcnWmiScanEvForeignChan |
	                    kWcnWmiScanEvDequeued | kWcnWmiScanEvForeignExit);
	/* Conservative off-channel dwell/rest when STA is associated to keep wlan_pd healthy. */
	wcnPutLe32(c + 20u, connected ? 30u : 50u);                    /* dwell_time_active */
	wcnPutLe32(c + 24u, connected ? 110u : 150u);                  /* dwell_time_passive */
	wcnPutLe32(c + 28u, connected ? 100u : 50u);                   /* min_rest_time */
	wcnPutLe32(c + 32u, 500u);                                     /* max_rest_time */
	wcnPutLe32(c + 36u, 0u);                                       /* repeat_probe_time */
	wcnPutLe32(c + 40u, 0u);                                       /* probe_spacing_time */
	wcnPutLe32(c + 44u, 0u);                                       /* idle_time */
	wcnPutLe32(c + 48u, 20000u);                                   /* max_scan_time */
	wcnPutLe32(c + 52u, 5u);                                       /* probe_delay */
	/* Active scan adds BCAST_PROBE_REQ | CCK | OFDM rates (matching qcacld-3.0);
	 * passive diagnostic fallback also enables PROMISCOUS | CAPTURE_PHY_ERROR.
	 * WMI-TLV inverts WMI_SCAN_FILTER_PROBE_REQ (ath10k wmi-tlv.c:1652). */
	uint32_t ctrlFlags = kWcnWmiScanCtrlChanStat |
	    (passive ? (kWcnWmiScanCtrlPassive | kWcnWmiScanCtrlPromisc | kWcnWmiScanCtrlCapPhyErr)
	             : (kWcnWmiScanCtrlAddBcast | kWcnWmiScanCtrlAddCck | kWcnWmiScanCtrlAddOfdm));
	wcnPutLe32(c + 56u, ctrlFlags ^ kWcnWmiScanCtrlFilterProbe);
	wcnPutLe32(c + 60u, 0u);                                       /* burst_duration_ms */
	wcnPutLe32(c + 64u, count);                                    /* num_channels */
	wcnPutLe32(c + 68u, 1u);                                       /* num_bssids */
	wcnPutLe32(c + 72u, numSsids);                                 /* num_ssids */
	wcnPutLe32(c + 76u, 0u);                                       /* ie_len */
	wcnPutLe32(c + 80u, connected ? 2u : 3u);                      /* num_probes */
	/* Leave mac_addr (c+84) & mac_mask (c+92) zeroed unless RANDOM_ADDR is set (matches ath10k). */
	pos += kCmdLen;

	/* TLV 2: channels (ARRAY_UINT32) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayU32, (uint16_t)chanLen);
	pos += 4u;
	for (uint32_t i = 0u; i < count; ++i) {
		wcnPutLe32(buf + pos, (uint32_t)freqsMhz[i]);
		pos += 4u;
	}

	/* TLV 3: ssids (ARRAY_FIXED_STRUCT: each wmi_ssid is le32 ssid_len + u8 ssid[32] = 36B) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayFixedStruct, (uint16_t)ssidBytes);
	pos += 4u;
	if (hasDirected) {
		wcnPutLe32(buf + pos, ssidLen);
		memcpy(buf + pos + 4u, ssid, ssidLen);
		/* Second entry (pos + 36) remains zeroed = wildcard broadcast SSID. */
	}
	pos += ssidBytes;

	/* TLV 4: bssids (ARRAY_FIXED_STRUCT, 1 broadcast BSSID) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayFixedStruct, (uint16_t)bssidLen);
	pos += 4u;
	memset(buf + pos, 0xff, 6u);
	pos += bssidLen;

	/* TLV 5: ie (ARRAY_BYTE, len=0) */
	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, 0u);
	pos += 4u;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiStopScan(uint32_t vdevId, uint32_t scanId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 20u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagStopScanCmd, 16u);
	wcnPutLe32(buf +  4u, 1u); /* WMI_SCAN_STOP_ONE */
	wcnPutLe32(buf +  8u, vdevId);
	wcnPutLe32(buf + 12u, kWcnWmiScanReqPrefix | (scanId & 0xfffu));
	wcnPutLe32(buf + 16u, kWcnWmiScanReqPrefix | 1u);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiRequestStats(uint32_t statsMask, uint32_t vdevId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 24u || statsMask == 0u) return false;
	memset(buf, 0, 24u);
	wcnPutTlvHdr(buf, kWcnWmiTagRequestStatsCmd, 20u); /* sizeof(struct wmi_request_stats_cmd) */
	wcnPutLe32(buf + 4u, statsMask);
	wcnPutLe32(buf + 8u, vdevId);
	*lenOut = 24u;
	return true;
}

bool
ioQcomWcnEncodeHttVerReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 4u) return false;
	memset(buf, 0, 4u);
	buf[0] = (uint8_t)kWcnHttMsgVerReq;
	*lenOut = 4u;
	return true;
}

bool
ioQcomWcnEncodeHttFragDescBankCfg64(uint64_t fragBaseIova, uint16_t maxTxIdx,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	/* Matches struct htt_cmd_hdr(1) + htt_frag_desc_bank_cfg64(63) = 64 B (ath10k/htt.h & fw-api). */
	if (!buf || !lenOut || cap < 64u || fragBaseIova == 0ULL) return false;
	memset(buf, 0, 64u);
	buf[0] = (uint8_t)kWcnHttMsgFragDescBankCfg;
	buf[1] = 0u; /* info: pdev_id=0, swap=0, q_state_valid=0 */
	buf[2] = 1u; /* num_banks = 1 */
	buf[3] = (uint8_t)kWcnHttFragDescSize64; /* sizeof(htt_msdu_ext_desc_64) = 72 */
	wcnPutLe64(buf +  4u, fragBaseIova);     /* bank_base_addrs[0] */
	wcnPutLe16(buf + 36u, 0u);               /* bank_id[0].bank_min_id */
	wcnPutLe16(buf + 38u, maxTxIdx);         /* bank_id[0].bank_max_id */
	*lenOut = 64u;
	return true;
}

bool
ioQcomWcnEncodeHttRxRingCfg64(uint64_t idxShadowIova, uint64_t ringBaseIova,
    uint16_t ringLen, uint16_t initFillIdx, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	/* Matches HTT_RX_RING_CFG_BYTES(1) = 4 + 44 = 48 B (ath10k/htt.h & fw-api/fw/htt.h). */
	if (!buf || !lenOut || cap < 48u || idxShadowIova == 0ULL || ringBaseIova == 0ULL || ringLen == 0u) {
		return false;
	}
	memset(buf, 0, 48u);
	buf[0] = (uint8_t)kWcnHttMsgRxRingCfg;
	buf[1] = 1u; /* num_rings = 1 */
	wcnPutLe64(buf +  4u, idxShadowIova);
	wcnPutLe64(buf + 12u, ringBaseIova);
	wcnPutLe16(buf + 20u, ringLen);
	wcnPutLe16(buf + 22u, (uint16_t)kWcnHttRxBufSize);
	wcnPutLe16(buf + 24u, (uint16_t)kWcnHttRxFlagsScan);
	wcnPutLe16(buf + 26u, initFillIdx);
	/* Exact 4-byte word offsets of struct htt_rx_desc (verified against LG SM8150 ath10k/rx_desc.h). */
	wcnPutLe16(buf + 28u, 74u); /* mac80211_hdr_offset (rx_hdr_status @ 296) */
	wcnPutLe16(buf + 30u, 90u); /* msdu_payload_offset (msdu_payload @ 360) */
	wcnPutLe16(buf + 32u, 27u); /* ppdu_start_offset   (ppdu_start @ 108) */
	wcnPutLe16(buf + 34u, 37u); /* ppdu_end_offset     (ppdu_end @ 148) */
	wcnPutLe16(buf + 36u,  4u); /* mpdu_start_offset   (mpdu_start @ 16) */
	wcnPutLe16(buf + 38u, 26u); /* mpdu_end_offset     (mpdu_end @ 104) */
	wcnPutLe16(buf + 40u,  7u); /* msdu_start_offset   (msdu_start @ 28) */
	wcnPutLe16(buf + 42u, 12u); /* msdu_end_offset     (msdu_end @ 48) */
	wcnPutLe16(buf + 44u,  1u); /* rx_attention_offset (attention @ 4) */
	wcnPutLe16(buf + 46u,  2u); /* frag_info_offset    (frag_info @ 8) */
	*lenOut = 48u;
	return true;
}

bool
ioQcomWcnEncodeHttAggrCfg(uint8_t maxAmpdu, uint8_t maxAmsdu,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 4u || maxAmpdu == 0u || maxAmpdu > 64u ||
	    maxAmsdu == 0u || maxAmsdu > 31u) {
		return false;
	}
	buf[0] = (uint8_t)kWcnHttMsgAggrCfg;
	buf[1] = maxAmpdu;
	buf[2] = maxAmsdu;
	buf[3] = 0u;
	*lenOut = 4u;
	return true;
}

/* ---- W4a Pure WMI-TLV STA Codecs, 802.11 Mgmt Codecs & 64-bit HTT Codecs ---- */

bool
ioQcomWcnEncodeWmiVdevStart(uint32_t vdevId, uint16_t freqMhz, uint16_t bcnInterval,
    uint8_t dtimPeriod, const uint8_t *ssid, uint32_t ssidLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || freqMhz < 2412u || ssidLen > 32u || (ssidLen > 0u && !ssid)) {
		return false;
	}
	/* TLV1: wmi_tlv_vdev_start_cmd (72 B) + TLV2: wmi_channel (24 B) + TLV3: empty ARRAY_STRUCT (0 B). */
	const uint32_t total = (4u + 72u) + (4u + 24u) + 4u;
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagVdevStartCmd, 72u);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, vdevId);
	wcnPutLe32(c +  4u, 0u); /* requestor_id */
	wcnPutLe32(c +  8u, bcnInterval ? (uint32_t)bcnInterval : 100u);
	wcnPutLe32(c + 12u, dtimPeriod ? (uint32_t)dtimPeriod : 1u);
	wcnPutLe32(c + 16u, 0u); /* flags */
	wcnPutLe32(c + 20u, ssidLen);
	if (ssidLen > 0u) memcpy(c + 24u, ssid, ssidLen);
	/* bcn_tx_rate(56), bcn_tx_power(60), num_noa_descr(64), disable_hw_ack(68) = 0 */
	pos += 72u;

	bool is5g = (freqMhz >= 5000u);
	/* MODE_11A=0 / MODE_11G=1 | ALLOW_HT(1<<11) | ALLOW_VHT(1<<12) */
	uint32_t chFlags = (is5g ? 0u : 1u) | (1u << 11) | (1u << 12);
	wcnPutTlvHdr(buf + pos, kWcnWmiTagChannel, 24u);
	pos += 4u;
	wcnPutLe32(buf + pos +  0u, (uint32_t)freqMhz);
	wcnPutLe32(buf + pos +  4u, (uint32_t)freqMhz);
	wcnPutLe32(buf + pos +  8u, 0u);
	wcnPutLe32(buf + pos + 12u, chFlags);
	buf[pos + 17u] = 40u; /* max_power (20 dBm) */
	buf[pos + 18u] = 40u; /* reg_power */
	buf[pos + 21u] = 40u; /* max_tx_power */
	pos += 24u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayStruct, 0u);
	pos += 4u;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevUp(uint32_t vdevId, uint32_t assocId, const uint8_t bssid[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!bssid || !buf || !lenOut || cap < 20u) return false;
	memset(buf, 0, 20u);
	wcnPutTlvHdr(buf, kWcnWmiTagVdevUpCmd, 16u);
	wcnPutLe32(buf + 4u, vdevId);
	wcnPutLe32(buf + 8u, assocId);
	memcpy(buf + 12u, bssid, 6u);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevDown(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 8u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevDownCmd, 4u);
	wcnPutLe32(buf + 4u, vdevId);
	*lenOut = 8u;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevStop(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || cap < 8u) return false;
	wcnPutTlvHdr(buf, kWcnWmiTagVdevStopCmd, 4u);
	wcnPutLe32(buf + 4u, vdevId);
	*lenOut = 8u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerCreate(uint32_t vdevId, const uint8_t peerMac[6], uint32_t peerType,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 20u) return false;
	memset(buf, 0, 20u);
	wcnPutTlvHdr(buf, kWcnWmiTagPeerCreateCmd, 16u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	wcnPutLe32(buf + 16u, peerType);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerDelete(uint32_t vdevId, const uint8_t peerMac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 16u) return false;
	memset(buf, 0, 16u);
	wcnPutTlvHdr(buf, kWcnWmiTagPeerDeleteCmd, 12u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	*lenOut = 16u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerFlushTids(uint32_t vdevId, const uint8_t peerMac[6], uint32_t tidBitmap,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 20u) return false;
	memset(buf, 0, 20u);
	/* Matches struct wmi_peer_flush_tids_cmd: vdev_id(u32), peer_macaddr(8B), peer_tid_bitmap(u32). */
	wcnPutTlvHdr(buf, kWcnWmiTagPeerFlushTidsCmd, 16u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	wcnPutLe32(buf + 16u, tidBitmap);
	*lenOut = 20u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerSetParam(uint32_t vdevId, const uint8_t peerMac[6],
    uint32_t paramId, uint32_t paramValue, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || cap < 24u) return false;
	memset(buf, 0, 24u);
	wcnPutTlvHdr(buf, kWcnWmiTagPeerSetParamCmd, 20u);
	wcnPutLe32(buf + 4u, vdevId);
	memcpy(buf + 8u, peerMac, 6u);
	wcnPutLe32(buf + 16u, paramId);
	wcnPutLe32(buf + 20u, paramValue);
	*lenOut = 24u;
	return true;
}

bool
ioQcomWcnEncodeWmiPeerAssoc(const WcnWmiPeerAssocParams &p,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || p.numLegacyRates > 16u || p.numHtRates > 16u) return false;
	uint32_t legPad = wcnRoundUp4(p.numLegacyRates);
	uint32_t htPad  = wcnRoundUp4(p.numHtRates);
	/* TLV1: wmi_tlv_peer_assoc_cmd (76 B) + TLV2: legacy rates + TLV3: HT rates + TLV4: wmi_vht_rate_set (16 B). */
	uint32_t total  = (4u + 76u) + (4u + legPad) + (4u + htPad) + (4u + 16u);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagPeerAssocCmd, 76u);
	pos += 4u;
	uint8_t *c = buf + pos;
	memcpy(c + 0u, p.bssid, 6u);
	wcnPutLe32(c +  8u, p.vdevId);
	wcnPutLe32(c + 12u, 1u); /* new_assoc */
	wcnPutLe32(c + 16u, p.assocId);
	wcnPutLe32(c + 20u, p.flags);
	wcnPutLe32(c + 24u, p.caps);
	wcnPutLe32(c + 28u, p.listenIntval ? p.listenIntval : 10u);
	wcnPutLe32(c + 32u, p.htCaps);
	wcnPutLe32(c + 36u, 65535u); /* max_mpdu */
	wcnPutLe32(c + 40u, 0u);     /* mpdu_density */
	wcnPutLe32(c + 44u, 0u);     /* rate_caps */
	wcnPutLe32(c + 48u, p.nss ? p.nss : 1u);
	wcnPutLe32(c + 52u, p.vhtCaps);
	wcnPutLe32(c + 56u, p.phyMode);
	/* ht_info[2] at +60, +64 = 0 */
	wcnPutLe32(c + 68u, p.numLegacyRates);
	wcnPutLe32(c + 72u, p.numHtRates);
	pos += 76u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)legPad);
	pos += 4u;
	if (p.numLegacyRates > 0u) memcpy(buf + pos, p.legacyRates, p.numLegacyRates);
	pos += legPad;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)htPad);
	pos += 4u;
	if (p.numHtRates > 0u) memcpy(buf + pos, p.htRates, p.numHtRates);
	pos += htPad;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagVhtRateSet, 16u);
	pos += 4u;
	wcnPutLe32(buf + pos +  0u, 0u);
	wcnPutLe32(buf + pos +  4u, p.vhtRxMcsMap);
	wcnPutLe32(buf + pos +  8u, 0u);
	wcnPutLe32(buf + pos + 12u, p.vhtTxMcsMap);
	pos += 16u;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiVdevInstallKey(uint32_t vdevId, const uint8_t peerMac[6],
    uint32_t keyIdx, uint32_t keyFlags, uint32_t cipher,
    const uint8_t *keyData, uint32_t keyLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!peerMac || !buf || !lenOut || keyLen > 64u || (keyLen > 0u && !keyData)) {
		return false;
	}
	/* struct wmi_vdev_install_key_cmd (92 B) + ARRAY_BYTE TLV of roundup(keyLen, 4). */
	uint32_t keyPad = wcnRoundUp4(keyLen);
	uint32_t total  = (4u + 92u) + (4u + keyPad);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagVdevInstallKeyCmd, 92u);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, vdevId);
	memcpy(c + 4u, peerMac, 6u);
	wcnPutLe32(c + 12u, keyIdx);
	wcnPutLe32(c + 16u, keyFlags);
	wcnPutLe32(c + 20u, cipher);
	/* rsc(24..31), global_rsc(32..39), tsc(40..47), wpi_rsc(48..63), wpi_tsc(64..79) = 0 */
	wcnPutLe32(c + 80u, keyLen);
	wcnPutLe32(c + 84u, 0u); /* key_txmic_len */
	wcnPutLe32(c + 88u, 0u); /* key_rxmic_len */
	pos += 92u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)keyPad);
	pos += 4u;
	if (keyLen > 0u) memcpy(buf + pos, keyData, keyLen);
	pos += keyPad;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnEncodeWmiMgmtTxSend(uint32_t vdevId, uint32_t descId, uint16_t chanFreqMhz,
    uint64_t framePaddr, const uint8_t *frame, uint32_t frameLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!frame || frameLen < 24u || frameLen > 1536u || !buf || !lenOut) return false;
	uint32_t copyLen = (frameLen < 64u) ? frameLen : 64u;
	uint32_t bufLen  = wcnRoundUp4(copyLen);
	/* TLV1: wmi_tlv_mgmt_tx_cmd (28 B) + TLV2: ARRAY_BYTE (bufLen). */
	uint32_t total = (4u + 28u) + (4u + bufLen);
	if (total > cap) return false;
	memset(buf, 0, total);

	uint32_t pos = 0u;
	wcnPutTlvHdr(buf + pos, kWcnWmiTagMgmtTxCmd, 28u);
	pos += 4u;
	uint8_t *c = buf + pos;
	wcnPutLe32(c +  0u, vdevId);
	wcnPutLe32(c +  4u, descId);
	wcnPutLe32(c +  8u, (uint32_t)chanFreqMhz);
	wcnPutLe64(c + 12u, framePaddr);
	wcnPutLe32(c + 20u, frameLen);
	wcnPutLe32(c + 24u, bufLen);
	pos += 28u;

	wcnPutTlvHdr(buf + pos, kWcnWmiTagArrayByte, (uint16_t)bufLen);
	pos += 4u;
	memcpy(buf + pos, frame, copyLen);
	pos += bufLen;

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnDecodeWmiVdevStartResp(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *vdevIdOut, uint32_t *statusOut)
{
	if (!tlvBuf || tlvLen < 20u || !vdevIdOut || !statusOut) return false;
	uint16_t len = wcnLe16(tlvBuf + 0u);
	uint16_t tag = wcnLe16(tlvBuf + 2u);
	if (tag != kWcnWmiTagVdevStartRespEv || len < 16u || 4u + (uint32_t)len > tlvLen) {
		return false;
	}
	*vdevIdOut = wcnLe32(tlvBuf + 4u);
	*statusOut = wcnLe32(tlvBuf + 16u);
	return true;
}

bool
ioQcomWcnDecodeWmiPeerKickout(const uint8_t *tlvBuf, uint32_t tlvLen, uint8_t peerMacOut[6])
{
	if (!tlvBuf || tlvLen < 12u || !peerMacOut) return false;
	uint16_t len = wcnLe16(tlvBuf + 0u);
	uint16_t tag = wcnLe16(tlvBuf + 2u);
	if (tag != kWcnWmiTagPeerKickoutEv || len < 8u || 4u + (uint32_t)len > tlvLen) {
		return false;
	}
	memcpy(peerMacOut, tlvBuf + 4u, 6u);
	return true;
}

bool
ioQcomWcnDecodeWmiMgmtTxCompl(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *descIdOut, uint32_t *statusOut)
{
	if (!tlvBuf || tlvLen < 16u || !descIdOut || !statusOut) return false;
	uint16_t len = wcnLe16(tlvBuf + 0u);
	uint16_t tag = wcnLe16(tlvBuf + 2u);
	if (tag != kWcnWmiTagMgmtTxComplEv || len < 12u || 4u + (uint32_t)len > tlvLen) {
		return false;
	}
	*descIdOut = wcnLe32(tlvBuf + 4u);
	*statusOut = wcnLe32(tlvBuf + 12u);
	return true;
}

bool
ioQcomWcnBuildAuthReq(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    uint8_t *out, uint32_t cap, uint32_t *lenOut)
{
	if (!da || !sa || !out || !lenOut || cap < 30u) return false;
	memset(out, 0, 30u);
	/* 802.11 Authentication frame (subtype 11 = 0xb0): Open System, seq 1, status 0. */
	out[0] = 0xb0u;
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	wcnPutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	wcnPutLe16(out + 24u, 0u); /* Open System */
	wcnPutLe16(out + 26u, 1u); /* Auth seq 1 */
	wcnPutLe16(out + 28u, 0u); /* Status 0 */
	*lenOut = 30u;
	return true;
}

bool
ioQcomWcnParseAuthResp(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], uint16_t *authSeqOut, uint16_t *statusOut)
{
	if (!frame || frameLen < 30u || !authSeqOut || !statusOut) return false;
	uint8_t fc0 = frame[0];
	if (((fc0 >> 2) & 0x3u) != 0u || ((fc0 >> 4) & 0xfu) != 11u) return false;
	if (expectBssid && memcmp(frame + 16u, expectBssid, 6u) != 0) return false;
	*authSeqOut = wcnLe16(frame + 26u);
	*statusOut  = wcnLe16(frame + 28u);
	return true;
}

bool
ioQcomWcnBuildAssocReq(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    const uint8_t *ssid, uint32_t ssidLen, bool is5g,
    const uint8_t *rsnIe, uint32_t rsnIeLen,
    uint8_t *out, uint32_t cap, uint32_t *lenOut)
{
	if (!da || !sa || !out || !lenOut || ssidLen > 32u || (ssidLen > 0u && !ssid) ||
	    (rsnIeLen > 0u && !rsnIe) || rsnIeLen > 64u) {
		return false;
	}
	uint32_t pos = 0u;
	if (cap < 128u + rsnIeLen) return false;
	memset(out, 0, 28u);
	/* 802.11 Association Request (subtype 0 = 0x00). */
	out[0] = 0x00u;
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	wcnPutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	/* Capability: ESS(0x0001) | ShortPreamble(0x0020) | ShortSlot(0x0400) | optional Privacy(0x0010). */
	uint16_t caps = 0x0421u | (rsnIeLen > 0u ? 0x0010u : 0x0000u);
	wcnPutLe16(out + 24u, caps);
	wcnPutLe16(out + 26u, 10u); /* Listen interval */
	pos = 28u;

	/* IE 0: SSID */
	out[pos++] = 0u;
	out[pos++] = (uint8_t)ssidLen;
	if (ssidLen > 0u) {
		memcpy(out + pos, ssid, ssidLen);
		pos += ssidLen;
	}

	/* IE 1 (+ IE 50 on 2.4G): Supported / Extended Rates */
	if (is5g) {
		static const uint8_t kRates5g[8] = { 0x8cu, 0x12u, 0x98u, 0x24u, 0xb0u, 0x48u, 0x60u, 0x6cu };
		out[pos++] = 1u;
		out[pos++] = 8u;
		memcpy(out + pos, kRates5g, 8u);
		pos += 8u;
	} else {
		static const uint8_t kRates2g[8] = { 0x82u, 0x84u, 0x8bu, 0x96u, 0x24u, 0x30u, 0x48u, 0x6cu };
		static const uint8_t kExt2g[4]   = { 0x0cu, 0x12u, 0x18u, 0x60u };
		out[pos++] = 1u;
		out[pos++] = 8u;
		memcpy(out + pos, kRates2g, 8u);
		pos += 8u;
		out[pos++] = 50u;
		out[pos++] = 4u;
		memcpy(out + pos, kExt2g, 4u);
		pos += 4u;
	}

	/* IE 48: RSN IE (if WPA2/3) */
	if (rsnIeLen > 0u) {
		memcpy(out + pos, rsnIe, rsnIeLen);
		pos += rsnIeLen;
	}

	/* IE 45: HT Capabilities (26 bytes: 20/40 MHz, SGI-20, 2x2 MCS 0..15) */
	out[pos++] = 45u;
	out[pos++] = 26u;
	memset(out + pos, 0, 26u);
	wcnPutLe16(out + pos + 0u, 0x016eu); /* HT cap info: LDPC|40MHz|SMPS-off|SGI20|SGI40|RX-STBC1 */
	out[pos + 2u] = 0x1bu;               /* A-MPDU params: max 64K, 8us */
	out[pos + 3u] = 0xffu;               /* MCS 0..7 */
	out[pos + 4u] = 0xffu;               /* MCS 8..15 */
	pos += 26u;

	/* IE 221: WMM Info Element (7 bytes) */
	static const uint8_t kWmmIe[9] = {
		221u, 7u, 0x00u, 0x50u, 0xf2u, 0x02u, 0x00u, 0x01u, 0x00u
	};
	memcpy(out + pos, kWmmIe, sizeof(kWmmIe));
	pos += (uint32_t)sizeof(kWmmIe);

	*lenOut = pos;
	return true;
}

bool
ioQcomWcnParseAssocResp(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], uint16_t *statusOut, uint16_t *aidOut)
{
	if (!frame || frameLen < 30u || !statusOut || !aidOut) return false;
	uint8_t fc0 = frame[0];
	uint8_t sub = (uint8_t)((fc0 >> 4) & 0xfu);
	if (((fc0 >> 2) & 0x3u) != 0u || (sub != 1u && sub != 3u)) return false;
	if (expectBssid && memcmp(frame + 16u, expectBssid, 6u) != 0) return false;
	*statusOut = wcnLe16(frame + 26u);
	*aidOut    = (uint16_t)(wcnLe16(frame + 28u) & 0x3fffu);
	return true;
}

bool
ioQcomWcnBuildDeauthFrame(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    uint16_t reasonCode, uint8_t *out, uint32_t cap, uint32_t *lenOut)
{
	if (!da || !sa || !out || !lenOut || cap < 26u) return false;
	memset(out, 0, 26u);
	out[0] = 0xc0u; /* Deauthentication (subtype 12) */
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	wcnPutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	wcnPutLe16(out + 24u, reasonCode);
	*lenOut = 26u;
	return true;
}

bool
ioQcomWcnEncodeHttTxFrm64(uint8_t vdevId, uint8_t pktType, uint8_t extTid,
    bool noEncrypt, uint16_t msduId, uint64_t fragDescOrBufPaddr, uint16_t peerId,
    uint16_t offchanFreq, const uint8_t *frame, uint32_t frameLen,
    uint8_t *outHttPayload, uint32_t cap, uint32_t *lenOut)
{
	if (!frame || frameLen == 0u || frameLen > 1600u || !outHttPayload || !lenOut) {
		return false;
	}
	uint32_t prefRaw = (frameLen < kWcnHttTxPrefetchMax) ? frameLen : kWcnHttTxPrefetchMax;
	uint32_t prefLen = wcnRoundUp4(prefRaw);
	/* 1B htt_cmd_hdr + 19B htt_data_tx_desc_64 + prefLen prefetch bytes. */
	uint32_t total = 20u + prefLen;
	if (total > cap) return false;
	memset(outHttPayload, 0, total);

	uint8_t flags0 = (uint8_t)((pktType & 0x7u) << 5);
	if (pktType != kWcnHttTxPktTypeEth) flags0 |= kWcnHttTxFlags0MacHdr;
	if (noEncrypt) flags0 |= kWcnHttTxFlags0NoEncrypt;
	if (pktType == kWcnHttTxPktTypeMgmt) flags0 |= kWcnHttTxFlags0NoAggr;

	uint16_t flags1 = (uint16_t)((vdevId & 0x3fu) |
	    (((uint16_t)(extTid & 0x1fu)) << 6) | kWcnHttTxFlags1Postponed);

	outHttPayload[0] = (uint8_t)kWcnHttMsgTxFrm;
	outHttPayload[1] = flags0;
	wcnPutLe16(outHttPayload +  2u, flags1);
	wcnPutLe16(outHttPayload +  4u, (uint16_t)frameLen);
	wcnPutLe16(outHttPayload +  6u, msduId);
	wcnPutLe64(outHttPayload +  8u, fragDescOrBufPaddr);
	if (offchanFreq != 0u) {
		wcnPutLe16(outHttPayload + 16u, peerId);
		wcnPutLe16(outHttPayload + 18u, offchanFreq);
	} else {
		wcnPutLe32(outHttPayload + 16u, 0xffffffffu);
	}
	memcpy(outHttPayload + 20u, frame, prefRaw);
	*lenOut = total;
	return true;
}

bool
ioQcomWcnDecodeHttTxCompl(const uint8_t *httPayload, uint32_t len,
    uint8_t *statusOut, uint16_t *msduIdsOut, uint32_t maxIds, uint32_t *countOut)
{
	if (!httPayload || len < 4u || httPayload[0] != kWcnHttT2hTxCompl ||
	    !statusOut || !msduIdsOut || !countOut) {
		return false;
	}
	*statusOut = (uint8_t)(httPayload[1] & 0x07u);
	uint32_t n = (uint32_t)httPayload[2];
	if (4u + n * 2u > len) {
		n = (len - 4u) / 2u;
	}
	if (n > maxIds) n = maxIds;
	for (uint32_t i = 0u; i < n; ++i) {
		msduIdsOut[i] = wcnLe16(httPayload + 4u + i * 2u);
	}
	*countOut = n;
	return true;
}

bool
ioQcomWcnDecodeHttPeerMap(const uint8_t *httPayload, uint32_t len,
    uint8_t *vdevIdOut, uint16_t *peerIdOut, uint8_t macOut[6])
{
	if (!httPayload || len < 10u || httPayload[0] != kWcnHttT2hPeerMap ||
	    !vdevIdOut || !peerIdOut || !macOut) {
		return false;
	}
	*vdevIdOut = httPayload[1];
	*peerIdOut = wcnLe16(httPayload + 2u);
	memcpy(macOut, httPayload + 4u, 6u);
	return true;
}

bool
ioQcomWcnDecodeHttPeerUnmap(const uint8_t *httPayload, uint32_t len, uint16_t *peerIdOut)
{
	if (!httPayload || len < 4u || httPayload[0] != kWcnHttT2hPeerUnmap || !peerIdOut) {
		return false;
	}
	*peerIdOut = wcnLe16(httPayload + 2u);
	return true;
}

bool
ioQcomWcnDecodeHttSecInd(const uint8_t *httPayload, uint32_t len,
    uint8_t *secTypeOut, bool *isUnicastOut, uint16_t *peerIdOut)
{
	if (!httPayload || len < 4u || httPayload[0] != kWcnHttT2hSecInd ||
	    !secTypeOut || !isUnicastOut || !peerIdOut) {
		return false;
	}
	*secTypeOut   = (uint8_t)(httPayload[1] & 0x7fu);
	*isUnicastOut = (httPayload[1] & 0x80u) != 0u;
	*peerIdOut    = wcnLe16(httPayload + 2u);
	return true;
}

bool
ioQcomWcnConvertRxToEthernet(const uint8_t *msduPayload, uint32_t msduLen, uint8_t decapFmt,
    uint8_t *outEth, uint32_t outCap, uint32_t *outLen)
{
	if (!msduPayload || !outEth || !outLen || msduLen < 14u) return false;
	if (decapFmt == kWcnHttRxDecapEth2) {
		if (msduLen > outCap) return false;
		memcpy(outEth, msduPayload, msduLen);
		*outLen = msduLen;
		return true;
	}
	if (decapFmt == kWcnHttRxDecap8023Snap) {
		/* 802.3 header (14B: dst[6], src[6], len[2]) + LLC/SNAP (8B: aa aa 03 00 00 00 ethType[2]). */
		if (msduLen < 22u) return false;
		if (msduPayload[14] != 0xaau || msduPayload[15] != 0xaau || msduPayload[16] != 0x03u) {
			return false;
		}
		uint32_t payLen = msduLen - 22u;
		if (14u + payLen > outCap) return false;
		memcpy(outEth + 0u, msduPayload + 0u, 12u);
		outEth[12] = msduPayload[20];
		outEth[13] = msduPayload[21];
		if (payLen > 0u) memcpy(outEth + 14u, msduPayload + 22u, payLen);
		*outLen = 14u + payLen;
		return true;
	}
	/* RAW or NATIVE_WIFI: 802.11 data header + optional QoS + optional CCMP IV + LLC/SNAP. */
	if (msduLen < 32u) return false;
	uint8_t fc0 = msduPayload[0];
	uint8_t fc1 = msduPayload[1];
	if (((fc0 >> 2) & 0x3u) != 2u) return false; /* Must be Data frame */
	uint32_t hdrLen = 24u;
	if ((fc1 & 0x03u) == 0x03u) hdrLen += 6u; /* 4-addr */
	if ((fc0 & 0x80u) != 0u) hdrLen += 2u;    /* QoS */
	if (hdrLen + 8u > msduLen) return false;
	/* Skip 8-byte CCMP IV if Protected bit set and LLC/SNAP is not already at hdrLen. */
	if ((fc1 & 0x40u) != 0u &&
	    !(msduPayload[hdrLen] == 0xaau && msduPayload[hdrLen + 1u] == 0xaau && msduPayload[hdrLen + 2u] == 0x03u)) {
		hdrLen += 8u;
	}
	if (hdrLen + 8u > msduLen) return false;
	if (msduPayload[hdrLen] != 0xaau || msduPayload[hdrLen + 1u] != 0xaau || msduPayload[hdrLen + 2u] != 0x03u) {
		return false;
	}
	const uint8_t *dst = msduPayload + 4u;  /* Addr1 */
	const uint8_t *src = ((fc1 & 0x02u) != 0u) ? (msduPayload + 16u) : (msduPayload + 10u); /* FromDS ? Addr3 : Addr2 */
	uint32_t payLen = msduLen - (hdrLen + 8u);
	if (14u + payLen > outCap) return false;
	memcpy(outEth + 0u, dst, 6u);
	memcpy(outEth + 6u, src, 6u);
	outEth[12] = msduPayload[hdrLen + 6u];
	outEth[13] = msduPayload[hdrLen + 7u];
	if (payLen > 0u) memcpy(outEth + 14u, msduPayload + hdrLen + 8u, payLen);
	*outLen = 14u + payLen;
	return true;
}

/* ---- IOQcomWcn3990 Driver Implementation ---- */

IOQcomWcn3990::IOQcomWcn3990(void)
    : fIcnss(NULL),
      fStateLock(IOLockAlloc()),
      fBssLock(IOLockAlloc()),
      fTxLock(IOLockAlloc()),
      fWaitLock(IOSimpleLockAlloc()),
      fCeCtrlWorkCall(thread_call_allocate(&IOQcomWcn3990::ceCtrlWorkTrampoline, (thread_call_param_t)this)),
      fCeDataWorkCall(thread_call_allocate(&IOQcomWcn3990::ceDataWorkTrampoline, (thread_call_param_t)this)),
      fCeCtrlPendingMask(0u),
      fCeDataPendingMask(0u),
      fStopping(false),
      fStopped(false),
      fDataRxZeroCopy(0u),
      fHostChunkCount(0u),
      fHttRxWriteIdx(0u),
      fHttTxInFlightMask(0ULL),
      fHttTxIdle(true),
      fMgmtTxNextSlot(0u),
      fMgmtSeqNum(1u),
      fScanNextId(1u),
      fRuntimeActive(false),
      fCeReady(false),
      fHtcReady(false),
      fHtcCredits(0u),
      fHtcCreditSize(0u),
      fConnRespValid(false),
      fConnRespSvc(0u),
      fConnRespStatus(0u),
      fConnRespEid(0u),
      fWmiEid(0u),
      fHttEid(0u),
      fHttVerReady(false),
      fHttVerMajor(0u),
      fHttVerMinor(0u),
      fHttRxCfgSent(false),
      fHttT2hCount(0u),
      fHttLastT2hType(0u),
      fWmiCredits(0u),
      fWmiHasCredits(false),
      fWmiSvcReady(false),
      fWmiReady(false),
      fVdevCreated(false),
      fScanInProgress(false),
      fScanStarted(false),
      fScanCompleted(false),
      fScanHwDone(false),
      fScanAborted(false),
      fActiveScanId(0u),
      fLastScanDoneMs(0ULL),
      fScanReason(0u),
      fW3bReady(false),
      fCeIrqs(0u),
      fCeRxFrames(0u),
      fCeTxFrames(0u),
      fMgmtRxCount(0u),
      fWmiEvMgmtRaw(0u),
      fMgmtDecodeFail(0u),
      fMgmtParseFail(0u),
      fWmiEvScanCnt(0u),
      fWmiEvChanInfoCnt(0u),
      fChanInfoErr(0u),
      fChanInfoLastNf(0),
      fChanInfoMaxCyc(0u),
      fChanInfoMaxClr(0u),
      fChanInfoSumRxFrm(0u),
      fChanInfoSumTxFrm(0u),
      fChan2gNf(0),
      fChan2gMaxClr(0u),
      fChan2gSumRxFrm(0u),
      fChan2gSumTxFrm(0u),
      fChan5gNf(0),
      fChan5gMaxClr(0u),
      fChan5gSumRxFrm(0u),
      fChan5gSumTxFrm(0u),
      fChanMacClkMhz(0u),
      fWmiEvOtherCnt(0u),
      fWmiLastOtherEvId(0u),
      fWmiOtherEvUnique(0u),
      fPostScanWrapIs(0u),
      fPostScanRawIsMask(0u),
      fCe4PostSrri(0u),
      fCe4PostWrIdx(0u),
      fHttPostIdx(0u),
      fHttPostNonZero(0u),
      fWmiEvPhyErrCnt(0u),
      fSvcExtSeen(false),
      fSvcExtConcCfg(0u),
      fSvcExtFwCfg(0u),
      fSvcExtVerExt(0u),
      fRegCcStatus(0u),
      fRegCcAlpha2(0u),
      fRegCcN2g(0u),
      fRegCcN5g(0u),
      fRegCcSeen(false),
      fPassiveScanTried(false),
      fPdevStatsReady(false),
      fBssCount(0u),
      fStaState(kWcnStaInit),
      fVdevStarted(false),
      fVdevStartRespOk(false),
      fVdevStartRespSeen(false),
      fVdevStoppedSeen(false),
      fPeerCreated(false),
      fPeerMapSeen(false),
      fPeerUnmapSeen(false),
      fMgmtTxComplSeen(false),
      fApPeerId(0xffffu),
      fAuthRespSeen(false),
      fAuthRespStatus(0xffffu),
      fAssocRespSeen(false),
      fAssocRespStatus(0xffffu),
      fAssocAid(0u),
      fSecIndSeen(false),
      fSecIndCount(0u),
      fJoinFreqMhz(0u),
      fJoinSecured(false),
      fJoinUseSha256(false),
      fJoinRsnIeLen(0u),
      fJoinPtkReady(false),
      fJoinGtkLen(0u),
      fJoinGtkIdx(0u),
      fJoinGtkReady(false),
      fJoinM4Sent(false),
      fJoinM4MsduId(0xffffu),
      fJoinM4TxDone(false),
      fJoinVdevUp(false),
      fPendingM1Len(0u),
      fJoinM1Rx(0u),
      fJoinM1Deferred(0u),
      fJoinM2Tx(0u),
      fJoinM3Rx(0u),
      fJoinM3MicFail(0u),
      fJoinM1KeyVer(0u),
      fJoinKeyDescVer(kWpaKeyInfoVerHmacSha1),
      fKeysInstalled(false),
      fDataTxSubmitted(0u),
      fDataTxCompleted(0u),
      fDataTxErrors(0u),
      fDataRxDelivered(0u),
      fDataRxDropped(0u),
      fEapolRxCount(0u),
      fEapolTxCount(0u),
      fRxDataCb(NULL),
      fRxDataCtx(NULL),
      fLinkCb(NULL),
      fLinkCtx(NULL)
{
	memset(&fRriDma, 0, sizeof(fRriDma));
	memset(fPipes, 0, sizeof(fPipes));
	memset(fCeRxByPipe, 0, sizeof(fCeRxByPipe));
	memset(&fHttRxRingDma, 0, sizeof(fHttRxRingDma));
	memset(&fHttRxIdxDma, 0, sizeof(fHttRxIdxDma));
	memset(fHttRxBufChunks, 0, sizeof(fHttRxBufChunks));
	memset(&fHttFragDescDma, 0, sizeof(fHttFragDescDma));
	memset(&fHttTxBufDma, 0, sizeof(fHttTxBufDma));
	memset(&fMgmtTxBufDma, 0, sizeof(fMgmtTxBufDma));
	memset(fHostChunksDma, 0, sizeof(fHostChunksDma));
	memset(fHostChunks, 0, sizeof(fHostChunks));
	memset(fWlanMac, 0, sizeof(fWlanMac));
	memset(fHtcSeq, 0, sizeof(fHtcSeq));
	memset(&fSvcInfo, 0, sizeof(fSvcInfo));
	memset(&fReadyInfo, 0, sizeof(fReadyInfo));
	memset(fChanChainNf, 0, sizeof(fChanChainNf));
	memset(fWmiOtherEvIds, 0, sizeof(fWmiOtherEvIds));
	memset(&fPdevStats, 0, sizeof(fPdevStats));
	memset(fBssList, 0, sizeof(fBssList));
	memset(&fJoinedBss, 0, sizeof(fJoinedBss));
	memset(fJoinBssid, 0, sizeof(fJoinBssid));
	memset(fJoinPmk, 0, sizeof(fJoinPmk));
	memset(fJoinRsnIe, 0, sizeof(fJoinRsnIe));
	memset(fJoinSnonce, 0, sizeof(fJoinSnonce));
	memset(fJoinPtk, 0, sizeof(fJoinPtk));
	memset(fJoinGtk, 0, sizeof(fJoinGtk));
	memset(fCeCtrlRxScratch, 0, sizeof(fCeCtrlRxScratch));
	memset(fCeDataRxScratch, 0, sizeof(fCeDataRxScratch));
	memset(fHttRxEthScratch, 0, sizeof(fHttRxEthScratch));
	memset(fEapolPlainScratch, 0, sizeof(fEapolPlainScratch));
	memset(&fCtrlBssScratch, 0, sizeof(fCtrlBssScratch));
	memset(fWaitEpochs, 0, sizeof(fWaitEpochs));
	memset(fWaitChans, 0, sizeof(fWaitChans));
}

IOQcomWcn3990::~IOQcomWcn3990(void)
{
	stop();
	if (fCeCtrlWorkCall) { thread_call_free(fCeCtrlWorkCall); fCeCtrlWorkCall = NULL; }
	if (fCeDataWorkCall) { thread_call_free(fCeDataWorkCall); fCeDataWorkCall = NULL; }
	if (fWaitLock)       { IOSimpleLockFree(fWaitLock);       fWaitLock       = NULL; }
	if (fTxLock)         { IOLockFree(fTxLock);               fTxLock         = NULL; }
	if (fBssLock)        { IOLockFree(fBssLock);              fBssLock        = NULL; }
	if (fStateLock)      { IOLockFree(fStateLock);            fStateLock      = NULL; }
}

void
IOQcomWcn3990::resolveWaitTarget(const bool *flag, WcnWaitDomain *domOut, IOLock **lockOut) const
{
	WcnWaitDomain dom = kWcnWaitCtrl;
	IOLock *lk = fStateLock;
	if (flag == &fWmiHasCredits || flag == &fHttTxIdle) {
		dom = kWcnWaitTx;
		lk  = fTxLock;
	} else if (flag == &fScanCompleted || flag == &fScanHwDone) {
		dom = kWcnWaitScan;
		lk  = fStateLock;
	} else if (flag == &fPeerMapSeen || flag == &fPeerUnmapSeen ||
	           flag == &fVdevStartRespSeen || flag == &fVdevStoppedSeen ||
	           flag == &fAuthRespSeen || flag == &fAssocRespSeen ||
	           flag == &fJoinM4Sent || flag == &fJoinM4TxDone ||
	           flag == &fSecIndSeen || flag == &fMgmtTxComplSeen) {
		dom = kWcnWaitJoin;
		lk  = fStateLock;
	}
	if (domOut) *domOut = dom;
	if (lockOut) *lockOut = lk;
}

void
IOQcomWcn3990::wakeWaiters(WcnWaitDomain domain)
{
	if (!fWaitLock || (uint32_t)domain >= kWcnWaitCount) return;
	uint32_t idx = (uint32_t)domain;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
	fWaitEpochs[idx]++;
	IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	thread_wakeup((event_t)&fWaitChans[idx]);
}

void
IOQcomWcn3990::wakeAllWaiters(void)
{
	for (uint32_t i = 0u; i < kWcnWaitCount; ++i) {
		wakeWaiters((WcnWaitDomain)i);
	}
}

bool
IOQcomWcn3990::waitFlag(const bool *flag, uint32_t timeoutMs)
{
	if (!flag || !fStateLock || !fTxLock || !fWaitLock) return false;
	WcnWaitDomain dom = kWcnWaitCtrl;
	IOLock *domLock = fStateLock;
	resolveWaitTarget(flag, &dom, &domLock);
	uint32_t idx = (uint32_t)dom;

	uint64_t deadline = 0ULL, stepAbs = 0ULL;
	clock_interval_to_deadline(timeoutMs, NSEC_PER_MSEC, &deadline);
	clock_interval_to_deadline(100u, NSEC_PER_MSEC, &stepAbs);
	uint64_t now0 = mach_absolute_time();
	stepAbs = (stepAbs > now0) ? (stepAbs - now0) : 1ULL;

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		uint32_t seen = fWaitEpochs[idx];
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);

		IOLockLock(domLock);
		bool hit = *flag;
		IOLockUnlock(domLock);
		bool stopping = __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
		if (hit) return true;
		if (stopping) return false;

		uint64_t now = mach_absolute_time();
		if (now >= deadline) return false;

		saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		if (fWaitEpochs[idx] == seen) {
			uint64_t rem  = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&fWaitChans[idx], THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
		}
	}
}

void
IOQcomWcn3990::onAfterRxPosted(void)
{
}

void
IOQcomWcn3990::onAfterSendCe(uint32_t ceIdx, const uint8_t *pkt, uint32_t len, uint8_t transferId)
{
	(void)ceIdx; (void)pkt; (void)len; (void)transferId;
}

bool
IOQcomWcn3990::getPipeDmaInfo(uint32_t ceId, IOQcomIcnssDmaBuf *ringOut, IOQcomIcnssDmaBuf *bufOut,
    uint32_t *nentriesOut, uint32_t *swIdxOut, uint32_t *wrIdxOut)
{
	if (ceId >= kWcnCePipeMax || !fPipes[ceId].initialized) return false;
	if (ringOut)     *ringOut     = fPipes[ceId].ringDma;
	if (bufOut)      *bufOut      = fPipes[ceId].bufDma;
	if (nentriesOut) *nentriesOut = fPipes[ceId].nentries;
	if (swIdxOut)    *swIdxOut    = fPipes[ceId].swIdx;
	if (wrIdxOut)    *wrIdxOut    = fPipes[ceId].wrIdx;
	return true;
}

void
IOQcomWcn3990::ceIrqTrampoline(void *ctx, uint32_t ceIdx)
{
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)ctx;
	if (self) self->onCeIrqIsr(ceIdx);
}

void
IOQcomWcn3990::ceCtrlWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)p0;
	if (self) self->drainCePipesMask(&self->fCeCtrlPendingMask);
}

void
IOQcomWcn3990::ceDataWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)p0;
	if (self) self->drainCePipesMask(&self->fCeDataPendingMask);
}

void
IOQcomWcn3990::onCeIrqIsr(uint32_t ceIdx)
{
	if (ceIdx >= kWcnCePipeMax || !fPipes[ceIdx].initialized || !fIcnss) return;
	/* Level-high GICv3 CE IRQ: mask immediately in ISR, dispatch control (CE0/2/3)
	 * and data (CE1/4) onto separate thread_call workers so scans never stall data RX! */
	(void)fIcnss->disableCeIrq(ceIdx);
	__atomic_fetch_add(&fCeIrqs, 1u, __ATOMIC_RELAXED);
	uint32_t bit = (1u << ceIdx);
	if ((kWcnCeDataPipeMask & bit) != 0u) {
		__atomic_fetch_or(&fCeDataPendingMask, bit, __ATOMIC_ACQ_REL);
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fCeDataWorkCall) {
			thread_call_enter(fCeDataWorkCall);
		}
	} else {
		__atomic_fetch_or(&fCeCtrlPendingMask, bit, __ATOMIC_ACQ_REL);
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fCeCtrlWorkCall) {
			thread_call_enter(fCeCtrlWorkCall);
		}
	}
}

void
IOQcomWcn3990::drainCePipesMask(uint32_t *pendingMask)
{
	if (!pendingMask) return;
	for (;;) {
		uint32_t mask = __atomic_exchange_n(pendingMask, 0u, __ATOMIC_ACQ_REL);
		if (mask == 0u) break;
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if ((mask & (1u << i)) == 0u) continue;
			if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
				serviceCePipe(i);
			}
		}
	}
}

void
IOQcomWcn3990::drainCePipes(void)
{
	for (;;) {
		bool hadCtrl = (__atomic_load_n(&fCeCtrlPendingMask, __ATOMIC_ACQUIRE) != 0u);
		bool hadData = (__atomic_load_n(&fCeDataPendingMask, __ATOMIC_ACQUIRE) != 0u);
		if (!hadCtrl && !hadData) break;
		if (hadCtrl) drainCePipesMask(&fCeCtrlPendingMask);
		if (hadData) drainCePipesMask(&fCeDataPendingMask);
	}
}

IOReturn
IOQcomWcn3990::initTxPipe(uint32_t ceId, uint32_t nentries, uint32_t bufSize)
{
	CePipe &p = fPipes[ceId];
	p.ceId     = ceId;
	p.nentries = nentries;
	p.mask     = nentries - 1u;
	p.bufSize  = bufSize;
	p.isRx     = false;

	IOReturn rc = fIcnss->allocDma(4096u, &p.ringDma);
	if (rc != kIOReturnSuccess) return rc;
	rc = fIcnss->allocDma((size_t)nentries * bufSize, &p.bufDma);
	if (rc != kIOReturnSuccess) {
		fIcnss->freeDma(&p.ringDma);
		return rc;
	}
	memset(p.ringDma.va, 0, p.ringDma.size);
	memset(p.bufDma.va, 0, p.bufDma.size);
	wcnDmaWriteBarrier();

	uint32_t base = wcnCeBase(ceId);
	uint32_t curSrri = 0u, curWr = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCurSrri, &curSrri);
	(void)fIcnss->readMmio32(base + kWcnCeRegSrWrIdx, &curWr);
	p.swIdx = curSrri & p.mask;
	p.wrIdx = curWr & p.mask;

	(void)fIcnss->writeMmio32(base + kWcnCeRegSrBaseLo, (uint32_t)(p.ringDma.iova & 0xffffffffULL));
	(void)fIcnss->writeMmio32(base + kWcnCeRegSrBaseHi, (uint32_t)((p.ringDma.iova >> 32) & 0x1fu));
	(void)fIcnss->writeMmio32(base + kWcnCeRegSrSize, nentries);

	uint32_t ctrl1 = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCtrl1, &ctrl1);
	ctrl1 = (ctrl1 & ~0x0000ffffu) | (bufSize & 0xffffu);
	ctrl1 &= ~kWcnCeCtrl1SrcSwapBit;
	ctrl1 |= kWcnCeCtrl1UpdBit;
	(void)fIcnss->writeMmio32(base + kWcnCeRegCtrl1, ctrl1);

	(void)fIcnss->writeMmio32(base + kWcnCeRegWmSrcr, nentries & 0xffffu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, kWcnCeHostIsCcMask);

	p.initialized = true;
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::initRxPipe(uint32_t ceId, uint32_t nentries)
{
	CePipe &p = fPipes[ceId];
	p.ceId     = ceId;
	p.nentries = nentries;
	p.mask     = nentries - 1u;
	p.bufSize  = kWcnCeBufSize;
	p.isRx     = true;

	IOReturn rc = fIcnss->allocDma(4096u, &p.ringDma);
	if (rc != kIOReturnSuccess) return rc;
	rc = fIcnss->allocDma((size_t)nentries * kWcnCeBufSize, &p.bufDma);
	if (rc != kIOReturnSuccess) {
		fIcnss->freeDma(&p.ringDma);
		return rc;
	}
	memset(p.ringDma.va, 0, p.ringDma.size);
	memset(p.bufDma.va, 0, p.bufDma.size);

	uint32_t base = wcnCeBase(ceId);
	uint32_t curDrri = 0u, curWr = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCurDrri, &curDrri);
	(void)fIcnss->readMmio32(base + kWcnCeRegDstWrIdx, &curWr);
	p.swIdx = curDrri & p.mask;
	p.wrIdx = curWr & p.mask;

	(void)fIcnss->writeMmio32(base + kWcnCeRegDrBaseLo, (uint32_t)(p.ringDma.iova & 0xffffffffULL));
	uint32_t hiReg = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegDrBaseHi, &hiReg);
	hiReg = (hiReg & ~0x1fu) | (uint32_t)((p.ringDma.iova >> 32) & 0x1fu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegDrBaseHi, hiReg);
	(void)fIcnss->writeMmio32(base + kWcnCeRegDrSize, nentries);

	uint32_t ctrl1 = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCtrl1, &ctrl1);
	ctrl1 &= ~kWcnCeCtrl1DstSwapBit;
	ctrl1 |= kWcnCeCtrl1UpdBit;
	(void)fIcnss->writeMmio32(base + kWcnCeRegCtrl1, ctrl1);

	(void)fIcnss->writeMmio32(base + kWcnCeRegWmDstr, nentries & 0xffffu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, kWcnCeHostIsCcMask);

	p.initialized = true;
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::postInitialRxBuffers(uint32_t ceId)
{
	if (!fIcnss || ceId >= kWcnCePipeMax) return;
	CePipe &p = fPipes[ceId];
	if (!p.initialized || !p.isRx) return;
	uint32_t base = wcnCeBase(ceId);

	/* Post (nentries - 1) RX buffers so write_index stays strictly 1 behind sw_index. */
	Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
	for (uint32_t k = 0u; k < p.nentries - 1u; ++k) {
		uint32_t idx = p.wrIdx;
		uint64_t bufIova = p.bufDma.iova + (uint64_t)idx * kWcnCeBufSize;
		ring[idx].addr         = bufIova & 0x00000007ffffffffULL;
		ring[idx].nbytes       = 0u;
		ring[idx].flags        = 0u;
		ring[idx].toeplitzHash = 0u;
		p.wrIdx = (p.wrIdx + 1u) & p.mask;
	}
	wcnDmaWriteBarrier();
	(void)fIcnss->writeMmio32(base + kWcnCeRegDstWrIdx, p.wrIdx);
}

IOReturn
IOQcomWcn3990::initCopyEngines(void)
{
	/* Allocate DDR RRI page (4 KiB) & program CE_RRI_LOW/HIGH + CTRL1 UPD bit across all 12 CEs. */
	IOReturn rc = fIcnss->allocDma(4096u, &fRriDma);
	if (rc != kIOReturnSuccess) return rc;
	memset(fRriDma.va, 0, fRriDma.size);
	wcnDmaWriteBarrier();

	(void)fIcnss->writeMmio32(kIOQcomWcn3990CeRriLowOff, (uint32_t)(fRriDma.iova & 0xffffffffULL));
	(void)fIcnss->writeMmio32(kIOQcomWcn3990CeRriHighOff, (uint32_t)((fRriDma.iova >> 32) & 0x1fu));
	for (uint32_t i = 0u; i < kIOQcomIcnssCeIrqCount; ++i) {
		uint32_t c1 = 0u;
		(void)fIcnss->readMmio32(wcnCeBase(i) + kWcnCeRegCtrl1, &c1);
		(void)fIcnss->writeMmio32(wcnCeBase(i) + kWcnCeRegCtrl1, c1 | kWcnCeCtrl1UpdBit);
	}

	if ((rc = initTxPipe(0u, kWcnCe0Entries, kWcnCeBufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(1u, kWcnCe1Entries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(2u, kWcnCe2Entries)) != kIOReturnSuccess) goto fail;
	if ((rc = initTxPipe(3u, kWcnCe3Entries, kWcnCeBufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initTxPipe(4u, kWcnCe4Entries, kWcnCe4BufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(8u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(9u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(10u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(11u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;

	/* Attach & enable GICv3 level-high IRQs for all initialized CEs BEFORE posting RX buffers (matches ath10k_snoc_hif_start). */
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (!fPipes[i].initialized) continue;
		rc = fIcnss->attachCeIrq(i, &IOQcomWcn3990::ceIrqTrampoline, this);
		if (rc != kIOReturnSuccess) goto fail;
		rc = fIcnss->enableCeIrq(i);
		if (rc != kIOReturnSuccess) goto fail;
	}

	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (fPipes[i].initialized && fPipes[i].isRx) {
			postInitialRxBuffers(i);
		}
	}
	fCeReady = true;
	onAfterRxPosted();
	return kIOReturnSuccess;

fail:
	teardownCopyEngines(true);
	return rc;
}

void
IOQcomWcn3990::teardownCopyEngines(bool hwAlive)
{
	if (!fIcnss) return;
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (!fPipes[i].initialized) continue;
		(void)fIcnss->disableCeIrq(i);
		(void)fIcnss->detachCeIrq(i);
		if (hwAlive) {
			uint32_t base = wcnCeBase(i);
			(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, 0u);
			(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs,
			    kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
		}
		fIcnss->freeDma(&fPipes[i].bufDma);
		fIcnss->freeDma(&fPipes[i].ringDma);
		fPipes[i].initialized = false;
	}
	if (fRriDma.size != 0u) {
		fIcnss->freeDma(&fRriDma);
	}
	fCeReady = false;
}

IOReturn
IOQcomWcn3990::ceSendScatter(uint32_t ceId, uint8_t transferId,
    const void *seg0, uint32_t len0,
    const void *seg1, uint32_t len1,
    const void *seg2, uint32_t len2)
{
	uint32_t total = len0 + len1 + len2;
	if (!fIcnss || ceId >= kWcnCePipeMax || total == 0u) {
		return kIOReturnBadArgument;
	}
	if ((len0 > 0u && !seg0) || (len1 > 0u && !seg1) || (len2 > 0u && !seg2)) {
		return kIOReturnBadArgument;
	}
	CePipe &p = fPipes[ceId];
	if (!p.initialized || p.isRx) return kIOReturnNotReady;
	if (total > p.bufSize) return kIOReturnBadArgument;

	IOLockLock(fTxLock);
	uint32_t curSrri = 0u;
	(void)fIcnss->readMmio32(wcnCeBase(ceId) + kWcnCeRegCurSrri, &curSrri);
	p.swIdx = curSrri & p.mask;
	uint32_t nextWr = (p.wrIdx + 1u) & p.mask;
	if (nextWr == p.swIdx) {
		IOLockUnlock(fTxLock);
		return kIOReturnNoResources;
	}

	uint32_t slot = p.wrIdx;
	uint8_t *dstBuf = (uint8_t *)p.bufDma.va + (size_t)slot * p.bufSize;
	uint32_t off = 0u;
	if (len0 > 0u) { memcpy(dstBuf + off, seg0, len0); off += len0; }
	if (len1 > 0u) { memcpy(dstBuf + off, seg1, len1); off += len1; }
	if (len2 > 0u) { memcpy(dstBuf + off, seg2, len2); off += len2; }

	Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
	uint64_t bufIova = p.bufDma.iova + (uint64_t)slot * p.bufSize;
	ring[slot].addr         = bufIova & 0x00000007ffffffffULL;
	ring[slot].nbytes       = (uint16_t)total;
	ring[slot].flags        = (uint16_t)(((uint32_t)transferId << kWcnCeDescMetaShift) & kWcnCeDescMetaMask);
	ring[slot].toeplitzHash = 0u;

	wcnDmaWriteBarrier();
	p.wrIdx = nextWr;
	(void)fIcnss->writeMmio32(wcnCeBase(ceId) + kWcnCeRegSrWrIdx, p.wrIdx);
	fCeTxFrames++;
	IOLockUnlock(fTxLock);

	onAfterSendCe(ceId, dstBuf, total, transferId);
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::ceSendPacket(uint32_t ceId, uint8_t transferId, const void *data, uint32_t len)
{
	return ceSendScatter(ceId, transferId, data, len, NULL, 0u, NULL, 0u);
}

void
IOQcomWcn3990::serviceCePipe(uint32_t ceId)
{
	if (!fIcnss || ceId >= kWcnCePipeMax || !fPipes[ceId].initialized) return;
	uint32_t base = wcnCeBase(ceId);

	/* 1. Clear copy-complete status before draining. */
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask);

	CePipe &p = fPipes[ceId];
	if (p.isRx) {
		uint8_t *pktCopy = ((kWcnCeDataPipeMask & (1u << ceId)) != 0u)
		    ? fCeDataRxScratch : fCeCtrlRxScratch;
		for (uint32_t budget = 0u; budget < p.nentries; ++budget) {
			Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
			wcnDmaReadBarrier();
			uint32_t idx = p.swIdx;
			uint16_t nbytes = ring[idx].nbytes;
			if (nbytes == 0u) break;
			if (nbytes > kWcnCeBufSize) nbytes = kWcnCeBufSize;

			const uint8_t *src = (const uint8_t *)p.bufDma.va + (size_t)idx * kWcnCeBufSize;
			memcpy(pktCopy, src, nbytes);
			ring[idx].nbytes = 0u;
			p.swIdx = (p.swIdx + 1u) & p.mask;
			__atomic_fetch_add(&fCeRxFrames, 1u, __ATOMIC_RELAXED);
			fCeRxByPipe[ceId]++;

			/* Repost freed slot immediately at write_index. */
			uint32_t widx = p.wrIdx;
			uint64_t bufIova = p.bufDma.iova + (uint64_t)widx * kWcnCeBufSize;
			ring[widx].addr         = bufIova & 0x00000007ffffffffULL;
			ring[widx].nbytes       = 0u;
			ring[widx].flags        = 0u;
			ring[widx].toeplitzHash = 0u;
			wcnDmaWriteBarrier();
			p.wrIdx = (p.wrIdx + 1u) & p.mask;
			(void)fIcnss->writeMmio32(base + kWcnCeRegDstWrIdx, p.wrIdx);

			handleRxPacket(ceId, pktCopy, (uint32_t)nbytes);
		}
	} else {
		uint32_t srri = 0u;
		(void)fIcnss->readMmio32(base + kWcnCeRegCurSrri, &srri);
		IOLockLock(fTxLock);
		p.swIdx = srri & p.mask;
		IOLockUnlock(fTxLock);
	}

	/* 2. Clear watermark interrupts and re-enable GICv3 level-high line. */
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsWmMask);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		(void)fIcnss->enableCeIrq(ceId);
	}
}

void
IOQcomWcn3990::processHtcTrailer(const uint8_t *trailer, uint32_t len)
{
	if (!trailer || len < 4u) return;
	uint32_t off = 0u;
	bool woke = false;
	while (off + 4u <= len) {
		uint8_t recId  = trailer[off + 0u];
		uint8_t recLen = trailer[off + 1u];
		off += 4u;
		if ((uint32_t)recLen > (len - off)) break;
		if (recId == 1u && recLen >= 4u) { /* ATH10K_HTC_RECORD_CREDITS */
			uint32_t n = (uint32_t)recLen / 4u;
			IOLockLock(fTxLock);
			for (uint32_t i = 0u; i < n; ++i) {
				uint8_t repEid  = trailer[off + i * 4u + 0u];
				uint8_t repCred = trailer[off + i * 4u + 1u];
				if (fWmiEid != 0u && repEid == fWmiEid && repCred > 0u) {
					fWmiCredits += (uint32_t)repCred;
					fWmiHasCredits = (fWmiCredits > 0u);
					woke = true;
				}
			}
			IOLockUnlock(fTxLock);
		}
		off += (uint32_t)recLen;
	}
	if (woke) wakeWaiters(kWcnWaitTx);
}

void
IOQcomWcn3990::handleRxPacket(uint32_t ceId, const uint8_t *data, uint32_t len)
{
	(void)ceId;
	if (!data || len < kWcnHtcHdrSize) return;
	uint8_t  eid        = data[0];
	uint8_t  flags      = data[1];
	uint16_t payLen     = wcnLe16(data + 2u);
	uint8_t  trailerLen = data[4];

	if ((uint32_t)payLen > (len - kWcnHtcHdrSize)) return;
	const uint8_t *payload = data + kWcnHtcHdrSize;
	uint32_t bodyLen = (uint32_t)payLen;
	if ((flags & kWcnHtcFlagTrailerPresent) != 0u) {
		if ((uint32_t)trailerLen > bodyLen) return;
		bodyLen -= (uint32_t)trailerLen;
		if (trailerLen > 0u) {
			processHtcTrailer(payload + bodyLen, (uint32_t)trailerLen);
		}
	}
	if (bodyLen == 0u) return;

	if (eid == 0u) {
		handleHtcControlRx(payload, bodyLen);
	} else if (fWmiEid != 0u && eid == fWmiEid) {
		handleWmiEventRx(payload, bodyLen);
	} else if (fHttEid != 0u && eid == fHttEid) {
		handleHttRx(payload, bodyLen);
	}
}

void
IOQcomWcn3990::emitLinkEvent(WcnLinkEventType ev, int32_t statusOrReason)
{
	WcnLinkEventFn cb = NULL;
	void *ctx = NULL;
	if (fStateLock) {
		IOLockLock(fStateLock);
		cb  = fLinkCb;
		ctx = fLinkCtx;
		IOLockUnlock(fStateLock);
	}
	if (cb) cb(ctx, ev, statusOrReason);
}

bool
IOQcomWcn3990::lookupHttRxBuf(uint64_t paddr, uint8_t **vaOut)
{
	if (!vaOut) return false;
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		const IOQcomIcnssDmaBuf &dm = fHttRxBufChunks[c];
		if (!dm.va || dm.size == 0u) continue;
		if (paddr >= dm.iova && paddr < dm.iova + dm.size) {
			uint64_t off = paddr - dm.iova;
			if ((off % kWcnCeBufSize) != 0u) return false;
			*vaOut = (uint8_t *)dm.va + off;
			return true;
		}
	}
	return false;
}

void
IOQcomWcn3990::replenishHttRxSlot(uint64_t paddr, uint8_t *slotVa)
{
	if (!fHttRxRingDma.va || !fHttRxIdxDma.va || !slotVa) return;
	/* Clear attention.flags before handing buffer back to WCN3990 MAC RXDMA. */
	wcnPutLe32(slotVa + kWcnHttRxAttnOff, 0u);
	wcnPutLe32(slotVa + 0u, 0u);
	uint32_t idx = fHttRxWriteIdx & (kWcnHttRxRingEntries - 1u);
	uint64_t *paddrs = (uint64_t *)fHttRxRingDma.va;
	paddrs[idx] = paddr;
	fHttRxWriteIdx = (idx + 1u) & (kWcnHttRxRingEntries - 1u);
	wcnDmaWriteBarrier();
	wcnPutLe32((uint8_t *)fHttRxIdxDma.va, fHttRxWriteIdx);
	wcnDmaWriteBarrier();
}

void
IOQcomWcn3990::handleEapolRx(const uint8_t *ethFrame, uint32_t ethLen, bool isReplay)
{
	if (!ethFrame || ethLen < 14u + kWpaEapolKeyFixedLen) return;
	if (!isReplay) {
		__atomic_fetch_add(&fEapolRxCount, 1u, __ATOMIC_RELAXED);
	}

	const uint8_t *eapol = ethFrame + 14u;
	uint32_t eapolLen = ethLen - 14u;
	WcnEapolKeyMsg msg;
	if (!ioQcomWpaParseEapolKey(eapol, eapolLen, &msg)) return;

	bool isPairwise = (msg.keyInfo & kWpaKeyInfoPairwise) != 0u;
	bool isAck      = (msg.keyInfo & kWpaKeyInfoAck) != 0u;
	bool isMic      = (msg.keyInfo & kWpaKeyInfoMic) != 0u;
	bool isInstall  = (msg.keyInfo & kWpaKeyInfoInstall) != 0u;
	bool isSecure   = (msg.keyInfo & kWpaKeyInfoSecure) != 0u;
	bool isEncKd    = (msg.keyInfo & kWpaKeyInfoEncKeyData) != 0u;
	uint16_t kVer   = (uint16_t)(msg.keyInfo & kWpaKeyInfoVerMask);

	if (isPairwise && isAck && !isMic) {
		/* EAPOL-Key M1: derive PTK and transmit signed M2 (unencrypted).
		 * If M1 arrives before WMI_PEER_ASSOC + WMI_VDEV_UP finish, defer it cleanly
		 * so M2 is never sent into a non-UP VDEV and silently dropped by firmware! */
		uint8_t ptk[48], bssid[6], mac[6], rsnIe[32], snonce[32];
		uint32_t rsnLen = 0u;
		bool useSha256 = false;
		bool deferred = false;
		uint8_t pmk[32];
		IOLockLock(fStateLock);
		if (!isReplay) {
			fJoinM1Rx++;
		}
		fJoinM1KeyVer = kVer;
		bool validState = fJoinSecured &&
		    (fStaState == kWcnStaAssoc || fStaState == kWcnStaHandshake || fStaState == kWcnStaRun);
		if (validState && !fJoinVdevUp) {
			if (ethLen <= sizeof(fPendingM1Buf)) {
				memcpy(fPendingM1Buf, ethFrame, ethLen);
				fPendingM1Len = ethLen;
				fJoinM1Deferred++;
			}
			deferred = true;
		} else {
			memcpy(pmk, fJoinPmk, 32u);
			memcpy(bssid, fJoinBssid, 6u);
			memcpy(mac, fWlanMac, 6u);
			memcpy(snonce, fJoinSnonce, 32u);
			rsnLen = fJoinRsnIeLen;
			if (rsnLen > sizeof(rsnIe)) rsnLen = (uint32_t)sizeof(rsnIe);
			if (rsnLen > 0u) memcpy(rsnIe, fJoinRsnIe, rsnLen);
			useSha256 = fJoinUseSha256 || (kVer == kWpaKeyInfoVerAesCmac);
		}
		IOLockUnlock(fStateLock);
		if (deferred || !validState || rsnLen == 0u) return;

		if (!ioQcomWpaDerivePtk(pmk, bssid, mac, msg.nonce, snonce, useSha256, ptk)) return;

		uint8_t m2Frame[192];
		memcpy(m2Frame + 0u, bssid, 6u);
		memcpy(m2Frame + 6u, mac, 6u);
		wcnPutBe16(m2Frame + 12u, kWpaEtherTypeEapol);
		uint32_t m2PayLen = 0u;
		if (!ioQcomWpaBuildEapolM2(msg.replayCounter, snonce, rsnIe, rsnLen,
		    ptk, kVer, m2Frame + 14u, (uint32_t)sizeof(m2Frame) - 14u, &m2PayLen)) {
			return;
		}
		IOLockLock(fStateLock);
		memcpy(fJoinPtk, ptk, 48u);
		fJoinPtkReady   = true;
		fJoinKeyDescVer = kVer;
		IOLockUnlock(fStateLock);

		if (sendEthernetFrame(m2Frame, 14u + m2PayLen, true) == kIOReturnSuccess) {
			__atomic_fetch_add(&fEapolTxCount, 1u, __ATOMIC_RELAXED);
			IOLockLock(fStateLock);
			fJoinM2Tx++;
			IOLockUnlock(fStateLock);
		}
	} else if (isPairwise && isAck && isMic && isInstall) {
		/* EAPOL-Key M3: verify MIC, unwrap GTK KDE if encrypted, transmit signed M4. */
		uint8_t ptk[48], bssid[6], mac[6];
		bool ptkReady = false;
		IOLockLock(fStateLock);
		fJoinM3Rx++;
		ptkReady = fJoinPtkReady;
		memcpy(ptk, fJoinPtk, 48u);
		memcpy(bssid, fJoinBssid, 6u);
		memcpy(mac, fWlanMac, 6u);
		IOLockUnlock(fStateLock);
		if (!ptkReady) return;
		if (!ioQcomWpaVerifyEapolMic(eapol, eapolLen, ptk, kVer)) {
			IOLockLock(fStateLock);
			fJoinM3MicFail++;
			IOLockUnlock(fStateLock);
			return;
		}

		uint8_t gtk[32];
		uint32_t gtkLen = 0u;
		uint8_t gtkIdx = 0u;
		bool gotGtk = false;
		if (msg.keyData && msg.keyDataLen > 0u) {
			if (isEncKd) {
				uint32_t plainLen = 0u;
				if (ioQcomWpaAesKeyUnwrap(ptk + 16u, msg.keyData, msg.keyDataLen,
				    fEapolPlainScratch, (uint32_t)sizeof(fEapolPlainScratch), &plainLen)) {
					gotGtk = ioQcomWpaExtractGtkKde(fEapolPlainScratch, plainLen,
					    gtk, (uint32_t)sizeof(gtk), &gtkLen, &gtkIdx);
				}
			} else {
				gotGtk = ioQcomWpaExtractGtkKde(msg.keyData, msg.keyDataLen,
				    gtk, (uint32_t)sizeof(gtk), &gtkLen, &gtkIdx);
			}
		}

		uint8_t m4Frame[160];
		memcpy(m4Frame + 0u, bssid, 6u);
		memcpy(m4Frame + 6u, mac, 6u);
		wcnPutBe16(m4Frame + 12u, kWpaEtherTypeEapol);
		uint32_t m4PayLen = 0u;
		if (!ioQcomWpaBuildEapolM4(msg.replayCounter, ptk, kVer,
		    m4Frame + 14u, (uint32_t)sizeof(m4Frame) - 14u, &m4PayLen)) {
			return;
		}
		bool noEnc = !fKeysInstalled;
		uint16_t m4MsduId = 0xffffu;
		IOLockLock(fStateLock);
		fJoinM4TxDone = false;
		__atomic_store_n(&fJoinM4MsduId, (uint16_t)0xffffu, __ATOMIC_RELEASE);
		IOLockUnlock(fStateLock);
		if (sendEthernetFrame(m4Frame, 14u + m4PayLen, noEnc, &m4MsduId) == kIOReturnSuccess) {
			__atomic_fetch_add(&fEapolTxCount, 1u, __ATOMIC_RELAXED);
			IOLockLock(fStateLock);
			if (gotGtk) {
				memcpy(fJoinGtk, gtk, gtkLen);
				fJoinGtkLen   = gtkLen;
				fJoinGtkIdx   = gtkIdx;
				fJoinGtkReady = true;
			}
			__atomic_store_n(&fJoinM4MsduId, m4MsduId, __ATOMIC_RELEASE);
			/* Strict lock order fStateLock -> fTxLock: check if M4 TX already completed. */
			IOLockLock(fTxLock);
			bool m4Cleared = (m4MsduId < kWcnHttTxSlots &&
			    (fHttTxInFlightMask & (1ULL << m4MsduId)) == 0ULL);
			IOLockUnlock(fTxLock);
			if (m4Cleared) {
				fJoinM4TxDone = true;
			}
			fJoinM4Sent = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (!isPairwise && isAck && isMic && isSecure && isEncKd) {
		/* Group Key Message 1 (GTK rekey): verify MIC, unwrap GTK, send Group M2. */
		uint8_t ptk[48], bssid[6], mac[6];
		bool ptkReady = false;
		IOLockLock(fStateLock);
		ptkReady = fJoinPtkReady && fKeysInstalled;
		memcpy(ptk, fJoinPtk, 48u);
		memcpy(bssid, fJoinBssid, 6u);
		memcpy(mac, fWlanMac, 6u);
		IOLockUnlock(fStateLock);
		if (!ptkReady || !ioQcomWpaVerifyEapolMic(eapol, eapolLen, ptk, kVer)) return;
		uint8_t gtk[32];
		uint32_t plainLen = 0u, gtkLen = 0u;
		uint8_t gtkIdx = 0u;
		if (msg.keyData && msg.keyDataLen >= 24u &&
		    ioQcomWpaAesKeyUnwrap(ptk + 16u, msg.keyData, msg.keyDataLen,
		        fEapolPlainScratch, (uint32_t)sizeof(fEapolPlainScratch), &plainLen) &&
		    ioQcomWpaExtractGtkKde(fEapolPlainScratch, plainLen, gtk, (uint32_t)sizeof(gtk), &gtkLen, &gtkIdx)) {
			uint8_t keyTlv[192];
			uint32_t keyTlvLen = 0u;
			if (ioQcomWcnEncodeWmiVdevInstallKey(0u, bssid, gtkIdx, kWcnWmiKeyFlagGroup,
			    kWcnWmiCipherAesCcm, gtk, gtkLen, keyTlv, (uint32_t)sizeof(keyTlv), &keyTlvLen)) {
				(void)wmiSendCmd(kWcnWmiCmdVdevInstallKey, keyTlv, keyTlvLen);
			}
			uint8_t g2Frame[160];
			memcpy(g2Frame + 0u, bssid, 6u);
			memcpy(g2Frame + 6u, mac, 6u);
			wcnPutBe16(g2Frame + 12u, kWpaEtherTypeEapol);
			uint32_t g2Len = 0u;
			if (ioQcomWpaBuildEapolM4(msg.replayCounter, ptk, kVer,
			    g2Frame + 14u, (uint32_t)sizeof(g2Frame) - 14u, &g2Len)) {
				/* Clear Pairwise bit for Group Key M2 and recompute MIC? Build M4 has pairwise bit,
				 * so clear pairwise bit for Group M2 explicitly using kVer. */
				g2Frame[14u + 6u] &= (uint8_t)(~kWpaKeyInfoPairwise);
				memset(g2Frame + 14u + 81u, 0, 16u);
				if (kVer == kWpaKeyInfoVerHmacSha1) {
					uint8_t d[20];
					ioQcomWpaHmacSha1(ptk, 16u, g2Frame + 14u, g2Len, d);
					memcpy(g2Frame + 14u + 81u, d, 16u);
				} else if (kVer == kWpaKeyInfoVerAesCmac) {
					uint8_t d[16];
					if (ioQcomWpaAesCmac128(ptk, g2Frame + 14u, g2Len, d)) {
						memcpy(g2Frame + 14u + 81u, d, 16u);
					}
				}
				if (sendEthernetFrame(g2Frame, 14u + g2Len, false) == kIOReturnSuccess) {
					__atomic_fetch_add(&fEapolTxCount, 1u, __ATOMIC_RELAXED);
				}
			}
		}
	}
}

void
IOQcomWcn3990::handleHttRxInOrdPaddr(const uint8_t *payload, uint32_t len)
{
	/* htt_rx_in_ord_ind header: [0]=0x12, [1]=info, [2..3]=peer_id, [4]=vdev_id,
	 * [5]=rsvd, [6..7]=msdu_count, [8..]=msdu_count * 12B htt_rx_in_ord_msdu_desc_ext. */
	if (!payload || len < 8u) return;
	uint16_t msduCount = wcnLe16(payload + 6u);
	uint32_t avail = (len - 8u) / 12u;
	if ((uint32_t)msduCount > avail) msduCount = (uint16_t)avail;

	wcnDmaReadBarrier();
	for (uint16_t i = 0u; i < msduCount; ++i) {
		const uint8_t *desc = payload + 8u + (uint32_t)i * 12u;
		uint64_t paddr   = wcnLe64(desc + 0u);
		uint16_t msduLen = wcnLe16(desc + 8u);

		uint8_t *slotVa = NULL;
		if (!lookupHttRxBuf(paddr, &slotVa)) {
			__atomic_fetch_add(&fDataRxDropped, 1u, __ATOMIC_RELAXED);
			continue;
		}
		uint32_t attn = wcnLe32(slotVa + kWcnHttRxAttnOff);
		bool ok = ((attn & kWcnHttRxAttnMsduDone) != 0u) &&
		          ((attn & (kWcnHttRxAttnFcsErr | kWcnHttRxAttnDecryptErr | kWcnHttRxAttnTkipMicErr)) == 0u) &&
		          (msduLen >= 14u) &&
		          ((uint32_t)kWcnHttRxDescSize + (uint32_t)msduLen <= kWcnCeBufSize);
		const uint8_t *ethPtr = NULL;
		uint32_t ethLen = 0u;
		bool zeroCopySlot = false;
		if (ok) {
			uint32_t msduInfo1 = wcnLe32(slotVa + kWcnHttRxMsduStartInfo1Off);
			uint8_t decapFmt   = (uint8_t)((msduInfo1 >> 8) & 0x3u);
			if (decapFmt == kWcnHttRxDecapEth2 && msduLen <= (uint16_t)sizeof(fHttRxEthScratch)) {
				/* W5.5a zero-copy fast path: HW RXDMA already decapped to Ethernet II.
				 * Keep DMA slot owned by host until handleEapolRx / mbuf copy completes. */
				ethPtr       = slotVa + kWcnHttRxDescSize;
				ethLen       = (uint32_t)msduLen;
				zeroCopySlot = true;
				__atomic_fetch_add(&fDataRxZeroCopy, 1u, __ATOMIC_RELAXED);
			} else {
				ok = ioQcomWcnConvertRxToEthernet(slotVa + kWcnHttRxDescSize, msduLen,
				    decapFmt, fHttRxEthScratch, (uint32_t)sizeof(fHttRxEthScratch), &ethLen);
				ethPtr = fHttRxEthScratch;
			}
		}
		if (!zeroCopySlot) {
			/* Slow path or invalid frame: replenish DMA slot immediately. */
			replenishHttRxSlot(paddr, slotVa);
		}

		if (!ok || !ethPtr || ethLen < 14u) {
			if (zeroCopySlot) replenishHttRxSlot(paddr, slotVa);
			__atomic_fetch_add(&fDataRxDropped, 1u, __ATOMIC_RELAXED);
			continue;
		}
		uint16_t ethType = wcnBe16(ethPtr + 12u);
		if (ethType == kWpaEtherTypeEapol) {
			handleEapolRx(ethPtr, ethLen);
			if (zeroCopySlot) replenishHttRxSlot(paddr, slotVa);
			continue;
		}
		__atomic_fetch_add(&fDataRxDelivered, 1u, __ATOMIC_RELAXED);
		WcnRxDataFn cb = NULL;
		void *ctx = NULL;
		IOLockLock(fStateLock);
		cb  = fRxDataCb;
		ctx = fRxDataCtx;
		IOLockUnlock(fStateLock);
		if (cb) cb(ctx, ethPtr, ethLen);
		if (zeroCopySlot) replenishHttRxSlot(paddr, slotVa);
	}
}

void
IOQcomWcn3990::handleHttRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 1u) return;
	/* CE4 has CE_ATTR_DIS_INTR: poll TX completions on every HTT RX (matches ath10k snoc.c:626). */
	if (fPipes[4].initialized) serviceCePipe(4u);

	uint8_t msgType = payload[0];
	__atomic_fetch_add(&fHttT2hCount, 1u, __ATOMIC_RELAXED);
	__atomic_store_n(&fHttLastT2hType, msgType, __ATOMIC_RELAXED);
	if (msgType == kWcnHttT2hVerConf && len >= 3u) {
		IOLockLock(fStateLock);
		fHttVerMinor = payload[1];
		fHttVerMajor = payload[2];
		fHttVerReady = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitCtrl);
	} else if (msgType == kWcnHttT2hPeerMap) {
		uint8_t vdevId = 0u;
		uint16_t peerId = 0u;
		uint8_t mac[6];
		if (ioQcomWcnDecodeHttPeerMap(payload, len, &vdevId, &peerId, mac)) {
			IOLockLock(fStateLock);
			if (memcmp(mac, fJoinBssid, 6u) == 0 || !fPeerMapSeen) {
				fApPeerId    = peerId;
				fPeerMapSeen = true;
			}
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (msgType == kWcnHttT2hPeerUnmap) {
		uint16_t peerId = 0u;
		if (ioQcomWcnDecodeHttPeerUnmap(payload, len, &peerId)) {
			IOLockLock(fStateLock);
			if (peerId == fApPeerId) {
				fApPeerId      = 0xffffu;
				fPeerUnmapSeen = true;
			}
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (msgType == kWcnHttT2hTxCompl) {
		uint8_t status = 0u;
		uint16_t ids[64];
		uint32_t cnt = 0u;
		if (ioQcomWcnDecodeHttTxCompl(payload, len, &status, ids, 64u, &cnt)) {
			bool wakeTx = false;
			bool m4Hit = false;
			uint16_t m4Id = __atomic_load_n(&fJoinM4MsduId, __ATOMIC_ACQUIRE);
			IOLockLock(fTxLock);
			for (uint32_t i = 0u; i < cnt; ++i) {
				if (ids[i] < kWcnHttTxSlots) {
					fHttTxInFlightMask &= ~(1ULL << ids[i]);
				}
				if (m4Id != 0xffffu && ids[i] == m4Id) {
					m4Hit = true;
				}
				fDataTxCompleted++;
				if (status != 0u) fDataTxErrors++;
			}
			if (fHttTxInFlightMask == 0ULL && !fHttTxIdle) {
				fHttTxIdle = true;
				wakeTx = true;
			}
			IOLockUnlock(fTxLock);
			if (wakeTx) wakeWaiters(kWcnWaitTx);
			if (m4Hit) {
				IOLockLock(fStateLock);
				fJoinM4TxDone = true;
				IOLockUnlock(fStateLock);
				wakeWaiters(kWcnWaitJoin);
			}
		}
	} else if (msgType == kWcnHttT2hSecInd) {
		uint8_t secType = 0u;
		bool isUnicast = false;
		uint16_t peerId = 0u;
		if (ioQcomWcnDecodeHttSecInd(payload, len, &secType, &isUnicast, &peerId)) {
			IOLockLock(fStateLock);
			fSecIndCount++;
			fSecIndSeen = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (msgType == kWcnHttT2hRxInOrdPaddr) {
		handleHttRxInOrdPaddr(payload, len);
	}
}

void
IOQcomWcn3990::handleHtcControlRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 2u) return;
	uint16_t msgId = wcnLe16(payload);
	if (msgId == kWcnHtcMsgReady && len >= 8u) {
		uint16_t credits   = wcnLe16(payload + 2u);
		uint16_t creditSz  = wcnLe16(payload + 4u);
		IOLockLock(fStateLock);
		fHtcCredits    = credits;
		fHtcCreditSize = creditSz;
		fHtcReady      = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitCtrl);
	} else if (msgId == kWcnHtcMsgConnectSvcResp && len >= 8u) {
		uint16_t svcId  = wcnLe16(payload + 2u);
		uint8_t  status = payload[4];
		uint8_t  eid    = payload[5];
		IOLockLock(fStateLock);
		fConnRespSvc    = svcId;
		fConnRespStatus = status;
		fConnRespEid    = eid;
		fConnRespValid  = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitCtrl);
	}
}

void
IOQcomWcn3990::recordScanBss(const WcnScanBss &bss)
{
	uint64_t nowMs = wcnNowMs();
	IOLockLock(fBssLock);
	for (uint32_t i = 0u; i < fBssCount; ++i) {
		if (memcmp(fBssList[i].bssid, bss.bssid, 6u) == 0) {
			fBssList[i].seenCount++;
			fBssList[i].lastSeenMs = nowMs;
			if (bss.rssiDbm > fBssList[i].rssiDbm) fBssList[i].rssiDbm = bss.rssiDbm;
			if (bss.fromProbeResp) fBssList[i].fromProbeResp = true;
			if (bss.ssidLen == 0u) fBssList[i].hiddenBeacon = true;
			bool revealed = false;
			if (fBssList[i].ssidLen == 0u && bss.ssidLen > 0u) {
				fBssList[i].ssidLen = bss.ssidLen;
				memcpy(fBssList[i].ssid, bss.ssid, sizeof(fBssList[i].ssid));
				memcpy(fBssList[i].ssidRaw, bss.ssidRaw, bss.ssidLen);
				/* Also adopt Probe Response IEs (which contain the revealed SSID IE!). */
				if (bss.ieLen > 0u) {
					fBssList[i].ieLen = bss.ieLen;
					memcpy(fBssList[i].ies, bss.ies, bss.ieLen);
				}
				if (bss.security != kWcnSecOpen) fBssList[i].security = bss.security;
				revealed = true;
			} else if ((bss.ssidLen > 0u || fBssList[i].ssidLen == 0u) && bss.ieLen > fBssList[i].ieLen) {
				fBssList[i].ieLen = bss.ieLen;
				memcpy(fBssList[i].ies, bss.ies, bss.ieLen);
			}
			IOLockUnlock(fBssLock);
			if (revealed) {
				SWEET_LOG_INFO(
				    "SWEET WIFI: planID=W3b phase=scan-bss-reveal idx=%u ch=%u(%uMHz) rssi=%ddBm sec=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=\"%s\"\n",
				    i, (unsigned)bss.channel, (unsigned)bss.freqMhz, (int)bss.rssiDbm,
				    ioQcomWcnSecurityName(bss.security),
				    bss.bssid[0], bss.bssid[1], bss.bssid[2],
				    bss.bssid[3], bss.bssid[4], bss.bssid[5], bss.ssid);
			}
			return;
		}
	}
	if (fBssCount < kWcnMaxScanBss) {
		fBssList[fBssCount] = bss;
		fBssList[fBssCount].hiddenBeacon = (bss.ssidLen == 0u);
		fBssList[fBssCount].seenCount  = 1u;
		fBssList[fBssCount].lastSeenMs = nowMs;
		uint32_t idx = fBssCount++;
		IOLockUnlock(fBssLock);
		if (idx < 24u) {
			SWEET_LOG_INFO(
			    "SWEET WIFI: planID=W3b phase=scan-bss idx=%u ch=%u(%uMHz) rssi=%ddBm sec=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=\"%s\"\n",
			    idx, (unsigned)bss.channel, (unsigned)bss.freqMhz, (int)bss.rssiDbm,
			    ioQcomWcnSecurityName(bss.security),
			    bss.bssid[0], bss.bssid[1], bss.bssid[2],
			    bss.bssid[3], bss.bssid[4], bss.bssid[5],
			    bss.ssidLen ? bss.ssid : "<hidden>");
		}
		return;
	}
	IOLockUnlock(fBssLock);
}

void
IOQcomWcn3990::pruneStaleScanBss(const uint16_t *scannedFreqs, uint32_t scannedCount, bool passive, uint64_t nowMs)
{
	if (!fBssLock || !fStateLock) return;
	uint8_t joinedBssid[6];
	bool hasJoined = false;
	IOLockLock(fStateLock);
	hasJoined = (fStaState == kWcnStaRun);
	if (hasJoined) memcpy(joinedBssid, fJoinBssid, 6u);
	IOLockUnlock(fStateLock);

	uint32_t evicted = 0u, remain = 0u;
	IOLockLock(fBssLock);
	uint32_t dst = 0u;
	for (uint32_t i = 0u; i < fBssCount; ++i) {
		const WcnScanBss &b = fBssList[i];
		bool isJoined = (hasJoined && memcmp(b.bssid, joinedBssid, 6u) == 0);
		uint64_t ageMs = (nowMs >= b.lastSeenMs) ? (nowMs - b.lastSeenMs) : 0ULL;
		bool onScannedChan = false;
		if (!passive && scannedFreqs && scannedCount > 0u) {
			for (uint32_t c = 0u; c < scannedCount; ++c) {
				if (scannedFreqs[c] == b.freqMhz) {
					onScannedChan = true;
					break;
				}
			}
		}
		bool stale = !isJoined && ((onScannedChan && ageMs > 15000ULL) || ageMs > 45000ULL);
		if (stale) {
			evicted++;
		} else {
			if (dst != i) fBssList[dst] = fBssList[i];
			dst++;
		}
	}
	fBssCount = dst;
	remain    = dst;
	IOLockUnlock(fBssLock);
	if (evicted > 0u) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=scan-prune evicted=%u remain=%u\n", evicted, remain);
	}
}

void
IOQcomWcn3990::handleWmiEventRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 4u) return;
	uint32_t evId = wcnLe32(payload) & 0x00ffffffu;
	const uint8_t *tlv = payload + 4u;
	uint32_t tlvLen = len - 4u;

	if (evId == kWcnWmiEvServiceReady) {
		WcnWmiSvcReadyInfo info;
		if (ioQcomWcnDecodeWmiSvcReady(tlv, tlvLen, &info)) {
			IOLockLock(fStateLock);
			fSvcInfo     = info;
			fWmiSvcReady = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitCtrl);
		}
	} else if (evId == kWcnWmiEvReady) {
		WcnWmiReadyInfo info;
		if (ioQcomWcnDecodeWmiReady(tlv, tlvLen, &info)) {
			IOLockLock(fStateLock);
			fReadyInfo = info;
			fWmiReady  = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitCtrl);
		}
	} else if (evId == kWcnWmiEvMgmtRx) {
		__atomic_fetch_add(&fWmiEvMgmtRaw, 1u, __ATOMIC_RELAXED);
		WcnWmiMgmtRxMeta meta;
		if (ioQcomWcnDecodeWmiMgmtRx(tlv, tlvLen, &meta)) {
			__atomic_fetch_add(&fMgmtRxCount, 1u, __ATOMIC_RELAXED);
			int16_t rssiDbm = (int16_t)((int32_t)meta.snr - 95);
			uint16_t freqMhz = ioQcomWcnChannelToFreq(meta.channelMhz);
			uint8_t ftype = (meta.bufLen >= 2u) ? (uint8_t)((meta.frame[0] >> 2) & 0x3u) : 0xffu;
			uint8_t fsub  = (meta.bufLen >= 2u) ? (uint8_t)((meta.frame[0] >> 4) & 0xfu) : 0xffu;
			if (ftype == 0u && (fsub == 8u || fsub == 5u)) {
				if (ioQcomWcnParseBeaconOrProbe(meta.frame, meta.bufLen,
				    freqMhz, rssiDbm, &fCtrlBssScratch)) {
					recordScanBss(fCtrlBssScratch);
				} else {
					__atomic_fetch_add(&fMgmtParseFail, 1u, __ATOMIC_RELAXED);
				}
			} else if (ftype == 0u && fsub == 11u) {
				uint16_t authSeq = 0u, st = 0xffffu;
				uint8_t bssid[6];
				IOLockLock(fStateLock);
				memcpy(bssid, fJoinBssid, 6u);
				IOLockUnlock(fStateLock);
				if (ioQcomWcnParseAuthResp(meta.frame, meta.bufLen, bssid, &authSeq, &st) &&
				    authSeq == 2u) {
					IOLockLock(fStateLock);
					fAuthRespStatus = st;
					fAuthRespSeen   = true;
					IOLockUnlock(fStateLock);
					wakeWaiters(kWcnWaitJoin);
				}
			} else if (ftype == 0u && (fsub == 1u || fsub == 3u)) {
				uint16_t st = 0xffffu, aid = 0u;
				uint8_t bssid[6];
				IOLockLock(fStateLock);
				memcpy(bssid, fJoinBssid, 6u);
				IOLockUnlock(fStateLock);
				if (ioQcomWcnParseAssocResp(meta.frame, meta.bufLen, bssid, &st, &aid)) {
					IOLockLock(fStateLock);
					fAssocRespStatus = st;
					fAssocAid        = aid;
					fAssocRespSeen   = true;
					IOLockUnlock(fStateLock);
					wakeWaiters(kWcnWaitJoin);
				}
			} else if (ftype == 0u && (fsub == 10u || fsub == 12u) && meta.bufLen >= 26u) {
				bool matched = false;
				uint16_t reason = wcnLe16(meta.frame + 24u);
				IOLockLock(fStateLock);
				if (fStaState >= kWcnStaAuth && memcmp(meta.frame + 16u, fJoinBssid, 6u) == 0) {
					fStaState = kWcnStaInit;
					matched = true;
				}
				IOLockUnlock(fStateLock);
				if (matched) {
					SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=ap-deauth sub=%u reason=%u\n",
					    (unsigned)fsub, (unsigned)reason);
					emitLinkEvent(kWcnLinkEvLinkDown, (int32_t)reason);
					wakeWaiters(kWcnWaitJoin);
				}
			} else {
				__atomic_fetch_add(&fMgmtParseFail, 1u, __ATOMIC_RELAXED);
			}
		} else {
			__atomic_fetch_add(&fMgmtDecodeFail, 1u, __ATOMIC_RELAXED);
		}
	} else if (evId == kWcnWmiEvVdevStartResp) {
		uint32_t vid = 0u, st = 0xffffffffu;
		if (ioQcomWcnDecodeWmiVdevStartResp(tlv, tlvLen, &vid, &st)) {
			IOLockLock(fStateLock);
			fVdevStartRespOk   = (st == 0u);
			fVdevStartRespSeen = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (evId == kWcnWmiEvVdevStopped) {
		IOLockLock(fStateLock);
		fVdevStoppedSeen = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitJoin);
	} else if (evId == kWcnWmiEvPeerStaKickout) {
		uint8_t kmac[6];
		if (ioQcomWcnDecodeWmiPeerKickout(tlv, tlvLen, kmac)) {
			bool matched = false;
			IOLockLock(fStateLock);
			if (fStaState >= kWcnStaAssoc && memcmp(kmac, fJoinBssid, 6u) == 0) {
				fStaState = kWcnStaInit;
				matched = true;
			}
			IOLockUnlock(fStateLock);
			if (matched) {
				SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=peer-kickout\n");
				emitLinkEvent(kWcnLinkEvLinkDown, 4);
				wakeWaiters(kWcnWaitJoin);
			}
		}
	} else if (evId == kWcnWmiEvMgmtTxCompl) {
		uint32_t descId = 0u, st = 0u;
		(void)ioQcomWcnDecodeWmiMgmtTxCompl(tlv, tlvLen, &descId, &st);
		IOLockLock(fStateLock);
		fMgmtTxComplSeen = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitJoin);
	} else if (evId == kWcnWmiEvScan) {
		__atomic_fetch_add(&fWmiEvScanCnt, 1u, __ATOMIC_RELAXED);
		uint32_t evType = 0u, reason = 0u, freq = 0u;
		if (ioQcomWcnDecodeWmiScanEvent(tlv, tlvLen, &evType, &reason, &freq)) {
			bool wake = false;
			IOLockLock(fStateLock);
			if ((evType & kWcnWmiScanEvStarted) != 0u) {
				fScanStarted = true;
			}
			if ((evType & (kWcnWmiScanEvCompleted | kWcnWmiScanEvStartFailed)) != 0u) {
				fScanReason    = reason;
				fScanCompleted = true;
				fScanHwDone    = true;
				wake = true;
			}
			IOLockUnlock(fStateLock);
			if (wake) wakeWaiters(kWcnWaitScan);
		}
	} else if (evId == kWcnWmiEvChanInfo) {
		__atomic_fetch_add(&fWmiEvChanInfoCnt, 1u, __ATOMIC_RELAXED);
		uint32_t pos = 0u;
		while (pos + 4u <= tlvLen) {
			uint16_t clen = wcnLe16(tlv + pos + 0u);
			uint16_t ctag = wcnLe16(tlv + pos + 2u);
			pos += 4u;
			if (pos + (uint32_t)clen > tlvLen) break;
			if (ctag == kWcnWmiTagChanInfoEv && clen >= 24u) {
				const uint8_t *cv = tlv + pos;
				uint32_t cerr  = wcnLe32(cv +  0u);
				uint32_t cfreq = wcnLe32(cv +  4u);
				int32_t  cnf   = (int32_t)wcnLe32(cv + 12u);
				uint32_t cclr  = wcnLe32(cv + 16u);
				uint32_t ccyc  = wcnLe32(cv + 20u);
				uint32_t crxf  = (clen >= 36u) ? wcnLe32(cv + 32u) : 0u;
				uint32_t ctxf  = (clen >= 48u) ? wcnLe32(cv + 44u) : 0u;
				uint32_t cclk  = (clen >= 52u) ? wcnLe32(cv + 48u) : 0u;
				int32_t  cnf0  = (clen >= 60u) ? (int32_t)wcnLe32(cv + 56u) : 0;
				int32_t  cnf1  = (clen >= 64u) ? (int32_t)wcnLe32(cv + 60u) : 0;
				IOLockLock(fStateLock);
				if (cerr != 0u) fChanInfoErr = cerr;
				if (cnf != 0) fChanInfoLastNf = cnf;
				if (cnf0 != 0) fChanChainNf[0] = cnf0;
				if (cnf1 != 0) fChanChainNf[1] = cnf1;
				if (ccyc > fChanInfoMaxCyc) fChanInfoMaxCyc = ccyc;
				if (cclr > fChanInfoMaxClr) fChanInfoMaxClr = cclr;
				if (cclk != 0u) fChanMacClkMhz = cclk;
				/* rx_frame_count is cumulative in wmi_chan_info_event_fixed_param (wmi_unified.h:21636). */
				if (crxf > fChanInfoSumRxFrm) fChanInfoSumRxFrm = crxf;
				fChanInfoSumTxFrm += ctxf;
				if (cfreq >= 2400u && cfreq < 5000u) {
					if (cnf != 0) fChan2gNf = cnf;
					if (cclr > fChan2gMaxClr) fChan2gMaxClr = cclr;
					if (crxf > fChan2gSumRxFrm) fChan2gSumRxFrm = crxf;
					fChan2gSumTxFrm += ctxf;
				} else if (cfreq >= 5000u) {
					if (cnf != 0) fChan5gNf = cnf;
					if (cclr > fChan5gMaxClr) fChan5gMaxClr = cclr;
					if (crxf > fChan5gSumRxFrm) fChan5gSumRxFrm = crxf;
					fChan5gSumTxFrm += ctxf;
				}
				IOLockUnlock(fStateLock);
				break;
			}
			pos += (uint32_t)clen;
		}
	} else if (evId == kWcnWmiEvUpdateStats) {
		WcnWmiPdevStats ps;
		if (ioQcomWcnDecodeWmiPdevStats(tlv, tlvLen, &ps)) {
			IOLockLock(fStateLock);
			fPdevStats      = ps;
			fPdevStatsReady = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitCtrl);
		}
	} else if (evId == kWcnWmiEvRegChanListCc) {
		if (tlvLen >= 60u) {
			uint16_t rlen = wcnLe16(tlv + 0u);
			if ((uint32_t)rlen >= 56u && 4u + (uint32_t)rlen <= tlvLen) {
				const uint8_t *rv = tlv + 4u;
				IOLockLock(fStateLock);
				fRegCcStatus = wcnLe32(rv +  0u);
				fRegCcAlpha2 = wcnLe32(rv +  8u);
				fRegCcN2g    = wcnLe32(rv + 48u);
				fRegCcN5g    = wcnLe32(rv + 52u);
				fRegCcSeen   = true;
				IOLockUnlock(fStateLock);
			}
		}
	} else if (evId == kWcnWmiEvPhyErr) {
		__atomic_fetch_add(&fWmiEvPhyErrCnt, 1u, __ATOMIC_RELAXED);
	} else if (evId == kWcnWmiEvSvcReadyExt) {
		if (tlvLen >= 12u) {
			uint16_t elen = wcnLe16(tlv + 0u);
			if ((uint32_t)elen >= 8u && 4u + (uint32_t)elen <= tlvLen) {
				const uint8_t *ev = tlv + 4u;
				IOLockLock(fStateLock);
				fSvcExtConcCfg = wcnLe32(ev + 0u);
				fSvcExtFwCfg   = wcnLe32(ev + 4u);
				/* wmi_ppe_threshold is 36 B at +8 -> mpdu_density @ +48, max_bssid @ +52, fw_build_vers_ext @ +56. */
				fSvcExtVerExt  = (elen >= 60u) ? wcnLe32(ev + 56u) : 0u;
				fSvcExtSeen    = true;
				IOLockUnlock(fStateLock);
			}
		}
	} else {
		__atomic_fetch_add(&fWmiEvOtherCnt, 1u, __ATOMIC_RELAXED);
		__atomic_store_n(&fWmiLastOtherEvId, evId, __ATOMIC_RELAXED);
		IOLockLock(fStateLock);
		bool seen = false;
		for (uint32_t i = 0u; i < fWmiOtherEvUnique; ++i) {
			if (fWmiOtherEvIds[i] == evId) { seen = true; break; }
		}
		if (!seen && fWmiOtherEvUnique < 4u) {
			fWmiOtherEvIds[fWmiOtherEvUnique++] = evId;
		}
		IOLockUnlock(fStateLock);
	}
}

IOReturn
IOQcomWcn3990::htcSend2(uint8_t eid, uint32_t ceId,
    const void *seg0, uint32_t len0, const void *seg1, uint32_t len1)
{
	uint32_t payLen = len0 + len1;
	if (payLen == 0u || kWcnHtcHdrSize + payLen > kWcnCeBufSize) {
		return kIOReturnBadArgument;
	}
	uint8_t hdr[kWcnHtcHdrSize];
	memset(hdr, 0, sizeof(hdr));
	hdr[0] = eid;
	/* Match ath10k_htc_prepare_tx_skb: credit-flow-controlled WMI endpoint MUST set
	 * ATH10K_HTC_FLAG_NEED_CREDIT_UPDATE (0x01) so FW returns credits for commands
	 * that do not emit a WMI event (e.g. WMI_PDEV_SET_PARAM). */
	hdr[1] = (eid == fWmiEid && fHtcCredits > 0u) ? kWcnHtcFlagNeedCreditUpdate : 0u;
	wcnPutLe16(hdr + 2u, (uint16_t)payLen);
	hdr[4] = 0u;
	hdr[5] = __atomic_fetch_add(&fHtcSeq[eid & 7u], 1u, __ATOMIC_RELAXED);
	return ceSendScatter(ceId, eid, hdr, kWcnHtcHdrSize, seg0, len0, seg1, len1);
}

IOReturn
IOQcomWcn3990::htcSend(uint8_t eid, uint32_t ceId, const void *payload, uint32_t len)
{
	return htcSend2(eid, ceId, payload, len, NULL, 0u);
}

IOReturn
IOQcomWcn3990::wmiSendCmd(uint32_t cmdId, const void *tlv, uint32_t tlvLen)
{
	if (fWmiEid == 0u || !tlv || tlvLen == 0u || 4u + tlvLen + kWcnHtcHdrSize > kWcnCeBufSize) {
		return kIOReturnBadArgument;
	}
	if (fHtcCredits > 0u) {
		for (;;) {
			IOLockLock(fTxLock);
			if (fWmiCredits > 0u) {
				fWmiCredits--;
				fWmiHasCredits = (fWmiCredits > 0u);
				IOLockUnlock(fTxLock);
				break;
			}
			fWmiHasCredits = false;
			IOLockUnlock(fTxLock);
			if (!waitFlag(&fWmiHasCredits, 3000u)) {
				return kIOReturnTimeout;
			}
		}
	}
	uint8_t wmiHdr[4];
	wcnPutLe32(wmiHdr, cmdId & 0x00ffffffu);
	/* WMI_CONTROL UL maps to CE3 (target_service_to_ce_map_wlan). */
	return htcSend2(fWmiEid, 3u, wmiHdr, 4u, tlv, tlvLen);
}

void
IOQcomWcn3990::freeHttResources(void)
{
	if (!fIcnss) return;
	if (fMgmtTxBufDma.size   != 0u) fIcnss->freeDma(&fMgmtTxBufDma);
	if (fHttTxBufDma.size    != 0u) fIcnss->freeDma(&fHttTxBufDma);
	if (fHttFragDescDma.size != 0u) fIcnss->freeDma(&fHttFragDescDma);
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		if (fHttRxBufChunks[c].size != 0u) fIcnss->freeDma(&fHttRxBufChunks[c]);
	}
	if (fHttRxIdxDma.size    != 0u) fIcnss->freeDma(&fHttRxIdxDma);
	if (fHttRxRingDma.size   != 0u) fIcnss->freeDma(&fHttRxRingDma);
	fHttTxInFlightMask = 0ULL;
	fHttTxIdle = true;
	fHttRxWriteIdx = 0u;
}

IOReturn
IOQcomWcn3990::setupHtt(void)
{
	if (!fIcnss || fHttEid == 0u) return kIOReturnNotReady;

	/* 1. Allocate 64-bit HTT RX ring (2048 entries = 16 KiB, matching ath10k WCN3990
	 *    HTT_RX_RING_SIZE_MAX / HTT_RX_RING_FILL_LEVEL_DUAL_MAC = 2047), shadow alloc_idx,
	 *    16 x 256 KiB RX buffer chunks (4 MiB total, <=256 KiB contiguous each),
	 *    20 KiB continuous 64-bit frag_desc bank, 128 KiB HTT TX pool (64 x 2 KiB),
	 *    and 32 KiB MGMT TX pool (16 x 2 KiB). */
	IOReturn rc = fIcnss->allocDma((size_t)kWcnHttRxRingEntries * sizeof(uint64_t), &fHttRxRingDma);
	if (rc != kIOReturnSuccess) goto fail;
	rc = fIcnss->allocDma(4096u, &fHttRxIdxDma);
	if (rc != kIOReturnSuccess) goto fail;
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		rc = fIcnss->allocDma((size_t)kWcnHttRxBufsPerChunk * kWcnCeBufSize, &fHttRxBufChunks[c]);
		if (rc != kIOReturnSuccess) goto fail;
		memset(fHttRxBufChunks[c].va, 0, fHttRxBufChunks[c].size);
	}
	rc = fIcnss->allocDma(20480u, &fHttFragDescDma);
	if (rc != kIOReturnSuccess) goto fail;
	rc = fIcnss->allocDma((size_t)kWcnHttTxSlots * kWcnCeBufSize, &fHttTxBufDma);
	if (rc != kIOReturnSuccess) goto fail;
	rc = fIcnss->allocDma((size_t)kWcnMgmtTxSlots * kWcnCeBufSize, &fMgmtTxBufDma);
	if (rc != kIOReturnSuccess) goto fail;

	memset(fHttRxRingDma.va, 0, fHttRxRingDma.size);
	memset(fHttRxIdxDma.va, 0, fHttRxIdxDma.size);
	memset(fHttFragDescDma.va, 0, fHttFragDescDma.size);
	memset(fHttTxBufDma.va, 0, fHttTxBufDma.size);
	memset(fMgmtTxBufDma.va, 0, fMgmtTxBufDma.size);

	{
		uint64_t *paddrs = (uint64_t *)fHttRxRingDma.va;
		for (uint32_t i = 0u; i < kWcnHttRxFillLevel; ++i) {
			uint32_t chunk = i / kWcnHttRxBufsPerChunk;
			uint32_t slot  = i % kWcnHttRxBufsPerChunk;
			paddrs[i] = fHttRxBufChunks[chunk].iova + (uint64_t)slot * kWcnCeBufSize;
		}
		fHttRxWriteIdx = kWcnHttRxFillLevel;
		wcnPutLe32((uint8_t *)fHttRxIdxDma.va, fHttRxWriteIdx);
		wcnDmaWriteBarrier();
	}

	/* 2. HTT_H2T_MSG_TYPE_VERSION_REQ on CE4 (UL) -> wait HTT_T2H_MSG_TYPE_VERSION_CONF on CE1 (DL). */
	{
		uint8_t msg[64];
		uint32_t mlen = 0u;
		if (!ioQcomWcnEncodeHttVerReq(msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}
		bool gotVer = waitFlag(&fHttVerReady, 3000u);
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htt-ver result=%d ver=%u.%u\n",
		    gotVer ? kIOReturnSuccess : kIOReturnTimeout,
		    (unsigned)fHttVerMajor, (unsigned)fHttVerMinor);
		if (!gotVer) {
			rc = kIOReturnTimeout;
			goto fail;
		}

		/* 3. HTT_H2T_MSG_TYPE_FRAG_DESC_BANK_CFG (64-bit, continuous_frag_desc=true on WCN3990). */
		if (!ioQcomWcnEncodeHttFragDescBankCfg64(fHttFragDescDma.iova,
		    (uint16_t)(kWcnHttFragDescCount - 1u), msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		/* 4. HTT_H2T_MSG_TYPE_RX_RING_CFG (64-bit, enables WCN3990 MAC RXDMA). */
		if (!ioQcomWcnEncodeHttRxRingCfg64(fHttRxIdxDma.iova, fHttRxRingDma.iova,
		    (uint16_t)kWcnHttRxRingEntries, (uint16_t)kWcnHttRxFillLevel,
		    msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		/* 5. HTT_H2T_MSG_TYPE_AGGR_CFG (ampdu=64, amsdu=3). */
		if (!ioQcomWcnEncodeHttAggrCfg(64u, 3u, msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		IOLockLock(fStateLock);
		fHttRxCfgSent = true;
		IOLockUnlock(fStateLock);
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htt-rx-cfg result=0 ring-iova=%#llx entries=%u\n",
		    (unsigned long long)fHttRxRingDma.iova, kWcnHttRxRingEntries);
	}
	return kIOReturnSuccess;

fail:
	SWEET_LOG_ERROR("SWEET WIFI: planID=W3b phase=htt-rx-cfg result=%d ring-iova=%#llx entries=%u\n",
	    rc, (unsigned long long)fHttRxRingDma.iova, kWcnHttRxRingEntries);
	return rc;
}

IOReturn
IOQcomWcn3990::allocHostMemChunks(const WcnWmiSvcReadyInfo &svc)
{
	freeHostMemChunks();
	for (uint32_t i = 0u; i < svc.numMemReqs && i < 8u; ++i) {
		const WcnWmiHostMemReq &req = svc.memReqs[i];
		uint32_t units = req.numUnits;
		if ((req.numUnitInfo & 0x4u) != 0u || (req.numUnitInfo & 0x1u) != 0u) {
			units = kWcnTargetNumPeers + 1u;
		} else if ((req.numUnitInfo & 0x2u) != 0u) {
			units = kWcnTargetNumVdevs + 1u;
		}
		if (units == 0u || req.unitSize == 0u) continue;
		uint64_t total = (uint64_t)units * (uint64_t)req.unitSize;
		if (total > 2u * 1024u * 1024u) {
			freeHostMemChunks();
			return kIOReturnNoMemory;
		}
		while (units > 0u) {
			if (fHostChunkCount >= kWcnMaxHostMemChunks) {
				freeHostMemChunks();
				return kIOReturnNoSpace;
			}
			uint32_t maxUnits = kWcnMaxHostMemChunkBytes / req.unitSize;
			if (maxUnits == 0u) maxUnits = 1u;
			uint32_t take = (units < maxUnits) ? units : maxUnits;
			uint32_t byteLen = take * req.unitSize;
			size_t allocLen = ((size_t)byteLen + 4095u) & ~((size_t)4095u);
			IOQcomIcnssDmaBuf &dm = fHostChunksDma[fHostChunkCount];
			IOReturn rc = fIcnss->allocDma(allocLen, &dm);
			if (rc != kIOReturnSuccess) {
				freeHostMemChunks();
				return rc;
			}
			memset(dm.va, 0, dm.size);
			wcnDmaWriteBarrier();
			fHostChunks[fHostChunkCount].reqId = req.reqId;
			fHostChunks[fHostChunkCount].iova  = (uint32_t)(dm.iova & 0xffffffffULL);
			fHostChunks[fHostChunkCount].size  = byteLen;
			fHostChunkCount++;
			units -= take;
		}
	}
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::freeHostMemChunks(void)
{
	if (!fIcnss) {
		fHostChunkCount = 0u;
		return;
	}
	for (uint32_t i = 0u; i < fHostChunkCount; ++i) {
		fIcnss->freeDma(&fHostChunksDma[i]);
	}
	memset(fHostChunks, 0, sizeof(fHostChunks));
	fHostChunkCount = 0u;
}

IOReturn
IOQcomWcn3990::sendHttTxFrame(const uint8_t *frame, uint32_t len, uint8_t pktType,
    uint8_t extTid, bool noEncrypt, uint16_t offchanFreq, uint16_t *msduIdOut)
{
	if (!frame || len == 0u || len > 1600u || !fHttTxBufDma.va || !fHttFragDescDma.va ||
	    fHttEid == 0u || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	if (fPipes[4].initialized) serviceCePipe(4u);

	uint32_t slot = kWcnHttTxSlots;
	IOLockLock(fTxLock);
	for (uint32_t i = 0u; i < kWcnHttTxSlots; ++i) {
		if ((fHttTxInFlightMask & (1ULL << i)) == 0ULL) {
			fHttTxInFlightMask |= (1ULL << i);
			fHttTxIdle = false;
			slot = i;
			break;
		}
	}
	IOLockUnlock(fTxLock);
	if (slot >= kWcnHttTxSlots) return kIOReturnNoSpace;
	if (msduIdOut) *msduIdOut = (uint16_t)slot;

	uint8_t *bufVa = (uint8_t *)fHttTxBufDma.va + (size_t)slot * kWcnCeBufSize;
	uint64_t bufIova = fHttTxBufDma.iova + (uint64_t)slot * kWcnCeBufSize;
	memcpy(bufVa, frame, len);

	uint64_t fragOrBufPaddr = bufIova;
	if (pktType != kWcnHttTxPktTypeMgmt) {
		uint8_t *ext = (uint8_t *)fHttFragDescDma.va + (size_t)slot * kWcnHttFragDescSize64;
		memset(ext, 0, kWcnHttFragDescSize64);
		/* struct htt_msdu_ext_desc_64: frags[0] starts at byte 24 (tword_addr: paddr_lo, paddr_hi, len_16). */
		wcnPutLe32(ext + 24u, (uint32_t)(bufIova & 0xffffffffULL));
		wcnPutLe16(ext + 28u, (uint16_t)((bufIova >> 32) & 0xffffULL));
		wcnPutLe16(ext + 30u, (uint16_t)len);
		fragOrBufPaddr = fHttFragDescDma.iova + (uint64_t)slot * kWcnHttFragDescSize64;
	}
	wcnDmaWriteBarrier();

	uint8_t httPayload[128];
	uint32_t httLen = 0u;
	if (!ioQcomWcnEncodeHttTxFrm64(0u, pktType, extTid, noEncrypt, (uint16_t)slot,
	    fragOrBufPaddr, 0xffffu, offchanFreq, frame, len,
	    httPayload, (uint32_t)sizeof(httPayload), &httLen)) {
		IOLockLock(fTxLock);
		fHttTxInFlightMask &= ~(1ULL << slot);
		if (fHttTxInFlightMask == 0ULL) fHttTxIdle = true;
		IOLockUnlock(fTxLock);
		return kIOReturnBadArgument;
	}
	IOReturn rc = htcSend(fHttEid, 4u, httPayload, httLen);
	if (rc != kIOReturnSuccess) {
		IOLockLock(fTxLock);
		fHttTxInFlightMask &= ~(1ULL << slot);
		if (fHttTxInFlightMask == 0ULL) fHttTxIdle = true;
		IOLockUnlock(fTxLock);
		return rc;
	}
	__atomic_fetch_add(&fDataTxSubmitted, 1u, __ATOMIC_RELAXED);
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::sendEthernetFrame(const uint8_t *ethFrame, uint32_t len, bool noEncrypt, uint16_t *msduIdOut)
{
	if (!ethFrame || len < 14u || len > 1522u) return kIOReturnBadArgument;
	if (!noEncrypt) {
		IOLockLock(fStateLock);
		bool canTx = (fStaState == kWcnStaRun);
		IOLockUnlock(fStateLock);
		if (!canTx) return kIOReturnNotReady;
	}
	/* Match ath10k_htt_tx_get_tid: QoS Best-Effort TID 0 for normal data on QoS peer,
	 * NON_QOS for unencrypted EAPOL handshake frames. */
	uint8_t tid = noEncrypt ? kWcnHttTxExtTidNonQos : 0u;
	return sendHttTxFrame(ethFrame, len, kWcnHttTxPktTypeEth, tid, noEncrypt, 0u, msduIdOut);
}

IOReturn
IOQcomWcn3990::sendMgmtFrame(const uint8_t *frame, uint32_t len, uint16_t freqMhz)
{
	if (!frame || len < 24u || len > 1536u || !fMgmtTxBufDma.va ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	if (fSvcInfo.hasMgmtTxWmi) {
		uint32_t descId = __atomic_fetch_add(&fMgmtTxNextSlot, 1u, __ATOMIC_RELAXED);
		uint32_t slot = descId % kWcnMgmtTxSlots;
		uint8_t *va = (uint8_t *)fMgmtTxBufDma.va + (size_t)slot * kWcnCeBufSize;
		uint64_t iova = fMgmtTxBufDma.iova + (uint64_t)slot * kWcnCeBufSize;
		memcpy(va, frame, len);
		wcnDmaWriteBarrier();

		uint8_t tlv[128];
		uint32_t tlvLen = 0u;
		if (!ioQcomWcnEncodeWmiMgmtTxSend(0u, descId, freqMhz, iova, frame, len,
		    tlv, (uint32_t)sizeof(tlv), &tlvLen)) {
			return kIOReturnBadArgument;
		}
		return wmiSendCmd(kWcnWmiCmdMgmtTxSend, tlv, tlvLen);
	}
	return sendHttTxFrame(frame, len, kWcnHttTxPktTypeMgmt, kWcnHttTxExtTidMgmt, true, freqMhz);
}

IOReturn
IOQcomWcn3990::bringupCore(IOQcomICNSS *icnss)
{
	if (!icnss || !fStateLock || !fBssLock || !fTxLock || !fWaitLock ||
	    !fCeCtrlWorkCall || !fCeDataWorkCall) {
		return kIOReturnBadArgument;
	}
	fIcnss = icnss;
	__atomic_store_n(&fStopping, false, __ATOMIC_RELEASE);
	__atomic_store_n(&fStopped, false, __ATOMIC_RELEASE);

	uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	(void)icnss->copyWlanMac(mac);
	memcpy(fWlanMac, mac, 6u);

	/* 1. Initialize WCN3990 Copy Engines (RRI + CE0..CE4, CE8..CE11 + GICv3 IRQs). */
	IOReturn rc = initCopyEngines();
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=ce-init result=%d rri-iova=%#llx pipes=%u\n",
	    rc, (unsigned long long)fRriDma.iova, kWcnCeActivePipeCount);
	if (rc != kIOReturnSuccess) return rc;

	/* 2. Wait event-driven for HTC_MSG_READY_ID (1) on CE2. */
	bool gotHtc = waitFlag(&fHtcReady, 4000u);
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htc-ready result=%d credits=%u credit-sz=%u irqs=%u\n",
	    gotHtc ? kIOReturnSuccess : kIOReturnTimeout,
	    (unsigned)fHtcCredits, (unsigned)fHtcCreditSize,
	    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED));
	if (!gotHtc) {
		stop();
		return kIOReturnTimeout;
	}

	/* 3. Connect HTT_DATA (0x0300) and WMI_CONTROL (0x0100) services over HTC EP0 (CE0). */
	auto connectSvc = [&](uint16_t svcId, uint8_t *eidOut) -> IOReturn {
		IOLockLock(fStateLock);
		fConnRespValid  = false;
		fConnRespSvc    = 0u;
		fConnRespStatus = 0xffu;
		fConnRespEid    = 0u;
		IOLockUnlock(fStateLock);

		uint16_t connFlags = (svcId == kWcnHtcSvcWmiControl)
		    ? (uint16_t)(((uint32_t)(fHtcCredits & 0xffu)) << 8)
		    : 0x0008u; /* ATH10K_HTC_CONN_FLAGS_DISABLE_CREDIT_FLOW_CTRL */
		uint8_t msg[8];
		memset(msg, 0, sizeof(msg));
		wcnPutLe16(msg + 0u, kWcnHtcMsgConnectSvc);
		wcnPutLe16(msg + 2u, svcId);
		wcnPutLe16(msg + 4u, connFlags);
		IOReturn src = htcSend(0u, 0u, msg, sizeof(msg));
		if (src != kIOReturnSuccess) return src;
		if (!waitFlag(&fConnRespValid, 3000u)) return kIOReturnTimeout;
		if (fConnRespSvc != svcId || fConnRespStatus != 0u || fConnRespEid == 0u) {
			return kIOReturnError;
		}
		if (eidOut) *eidOut = fConnRespEid;
		return kIOReturnSuccess;
	};

	uint8_t httEid = 0u, wmiEid = 0u;
	IOReturn httRc = connectSvc(kWcnHtcSvcHttData, &httEid);
	fHttEid = (httRc == kIOReturnSuccess) ? httEid : 0u;
	IOReturn wmiConnRc = connectSvc(kWcnHtcSvcWmiControl, &wmiEid);
	fWmiEid = (wmiConnRc == kIOReturnSuccess) ? wmiEid : 0u;
	IOLockLock(fTxLock);
	fWmiCredits    = (wmiConnRc == kIOReturnSuccess) ? (uint32_t)fHtcCredits : 0u;
	fWmiHasCredits = (fWmiCredits > 0u);
	IOLockUnlock(fTxLock);
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htc-connect result=%d wmi-eid=%u htt-eid=%u\n",
	    wmiConnRc, (unsigned)fWmiEid, (unsigned)fHttEid);
	if (wmiConnRc != kIOReturnSuccess) {
		stop();
		return wmiConnRc;
	}

	/* 4. Send HTC_MSG_SETUP_COMPLETE_EX_ID (5) on CE0. */
	uint8_t setupMsg[12];
	memset(setupMsg, 0, sizeof(setupMsg));
	wcnPutLe16(setupMsg + 0u, kWcnHtcMsgSetupCompleteEx);
	rc = htcSend(0u, 0u, setupMsg, sizeof(setupMsg));
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	/* 5. Wait for WMI_TLV_SERVICE_READY_EVENTID (0x0001). */
	bool gotSvc = waitFlag(&fWmiSvcReady, 5000u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=wmi-svc-ready result=%d fw=%#x chains=%u mem-reqs=%u reorder=%u mgmt=%u/%u svc=%#x/%#x/%#x\n",
	    gotSvc ? kIOReturnSuccess : kIOReturnTimeout,
	    fSvcInfo.fwBuildVers, fSvcInfo.numRfChains, fSvcInfo.numMemReqs,
	    fSvcInfo.hasRxFullReorder ? 1u : 0u,
	    fSvcInfo.hasMgmtTxWmi ? 1u : 0u, fSvcInfo.hasMgmtTxHtt ? 1u : 0u,
	    fSvcInfo.svcBitmap[0], fSvcInfo.svcBitmap[1], fSvcInfo.svcBitmap[2]);
	if (!gotSvc) {
		stop();
		return kIOReturnTimeout;
	}

	/* 6. Allocate firmware host_memory_chunks (32-bit Stage-1 IOVA) & send WMI_TLV_INIT_CMDID. */
	rc = allocHostMemChunks(fSvcInfo);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET WIFI: planID=W3b phase=wmi-mem-alloc result=%d\n", rc);
		stop();
		return rc;
	}
	uint32_t chainMask = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 3u)
	    ? ((1u << fSvcInfo.numRfChains) - 1u) : 0x3u;
	WcnHeapBuf tlvBuf(1024u);
	if (!tlvBuf.ptr) {
		stop();
		return kIOReturnNoMemory;
	}
	uint32_t initLen = 0u;
	if (!ioQcomWcnEncodeWmiInit(fHostChunks, fHostChunkCount, fSvcInfo.hasRxFullReorder,
	    tlvBuf.ptr, 512u, &initLen, chainMask)) {
		stop();
		return kIOReturnBadArgument;
	}
	rc = wmiSendCmd(kWcnWmiCmdInit, tlvBuf.ptr, initLen);
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	bool gotReady = waitFlag(&fWmiReady, 5000u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=wmi-ready result=%d status=%u chunks=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    gotReady ? kIOReturnSuccess : kIOReturnTimeout,
	    fReadyInfo.status, fHostChunkCount,
	    fReadyInfo.mac[0], fReadyInfo.mac[1], fReadyInfo.mac[2],
	    fReadyInfo.mac[3], fReadyInfo.mac[4], fReadyInfo.mac[5]);
	if (!gotReady || fReadyInfo.status != 0u) {
		stop();
		return gotReady ? kIOReturnError : kIOReturnTimeout;
	}

	/* 6a. Initialize 64-bit HTT (VERSION_REQ -> FRAG_DESC_BANK_CFG -> RX_RING_CFG -> AGGR_CFG). */
	rc = setupHtt();
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	/* 6b. Configure PDEV RF chains, PMF/BW/ANI/TXPWR + ath10k_regd_update. */
	auto sendPdevParam = [&](uint32_t pid, uint32_t pval) -> IOReturn {
		uint8_t pt[16];
		uint32_t pl = 0u;
		if (!ioQcomWcnEncodeWmiPdevSetParam(pid, pval, pt, (uint32_t)sizeof(pt), &pl)) {
			return kIOReturnBadArgument;
		}
		return wmiSendCmd(kWcnWmiCmdPdevSetParam, pt, pl);
	};
	uint32_t pdevOk = 0u;
	if (sendPdevParam(kWcnWmiPdevParamPmfQos, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamDynamicBw, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxChainMask, chainMask) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamRxChainMask, chainMask) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamArpAcOvr, 0u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamAniEnable, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamBurstEnable, 0u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxPower2g, 40u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxPower5g, 40u) == kIOReturnSuccess) pdevOk++;

	uint32_t chanLen = 0u;
	if (!ioQcomWcnEncodeWmiScanChanList(kDefaultScanFreqsMhz, kWcnScanChanCount,
	    tlvBuf.ptr, (uint32_t)tlvBuf.len, &chanLen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdScanChanList, tlvBuf.ptr, chanLen)) != kIOReturnSuccess) {
		stop();
		return (rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument;
	}
	{
		uint32_t rd = (fSvcInfo.eepromRd != 0u && (fSvcInfo.eepromRd & 0x8000u) == 0u)
		    ? (fSvcInfo.eepromRd & 0xfffu) : 0x0060u;
		uint32_t ctl = (rd == 0x0060u) ? 0xffu : 0x10u;
		uint8_t rdTlv[28];
		uint32_t rdLen = 0u;
		if (ioQcomWcnEncodeWmiPdevSetRegdomain(rd, ctl, ctl, rdTlv, (uint32_t)sizeof(rdTlv), &rdLen) &&
		    wmiSendCmd(kWcnWmiCmdPdevSetRegdomain, rdTlv, rdLen) == kIOReturnSuccess) {
			pdevOk++;
		}
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=pdev-cfg result=%d chains=%#x rd=%#x ctl=%#x ee=%#x ok=%u/10\n",
		    (pdevOk == 10u) ? kIOReturnSuccess : kIOReturnTimeout, chainMask, rd, ctl, fSvcInfo.eepromRd, pdevOk);
	}

	/* 7. Create STA VDEV 0 + ath10k_add_interface params (TX_ENCAP/NSS/STA_PS/RTS). */
	uint8_t vdevTlv[32];
	uint32_t vdevLen = 0u;
	if (!ioQcomWcnEncodeWmiVdevCreate(0u, mac, vdevTlv, (uint32_t)sizeof(vdevTlv), &vdevLen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdVdevCreate, vdevTlv, vdevLen)) != kIOReturnSuccess) {
		stop();
		return (rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument;
	}
	fVdevCreated = true;
	{
		uint8_t vp[16];
		uint32_t vpl = 0u;
		uint32_t nss = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 2u) ? fSvcInfo.numRfChains : 2u;
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamTxEncapType, kWcnRxDecapEthernet, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamNss, nss, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 0u /* RX_WAKE_POLICY */, 0u /* WAKE */, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 1u /* TX_WAKE_THRESHOLD */, 2u, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 2u /* PSPOLL_COUNT */, 0u, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamRtsThresh, 0x92bu, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
	}
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::cancelScan(void)
{
	if (!fStateLock) return;
	bool woke = false;
	IOLockLock(fStateLock);
	if (fScanInProgress && !fScanAborted) {
		fScanAborted   = true;
		fScanCompleted = true;
		woke = true;
	}
	IOLockUnlock(fStateLock);
	if (woke) wakeWaiters(kWcnWaitScan);
}

IOReturn
IOQcomWcn3990::triggerScan(const uint16_t *freqsMhz, uint32_t count,
    const uint8_t *ssid, uint32_t ssidLen, bool passive)
{
	if (!fVdevCreated || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
	if (ssidLen > 32u) ssidLen = 32u;
	bool hasDirected = (ssid != NULL && ssidLen > 0u);
	const uint16_t *useFreqs = (freqsMhz && count > 0u) ? freqsMhz : kDefaultScanFreqsMhz;
	uint32_t useCount = (freqsMhz && count > 0u) ? count : kWcnScanChanCount;
	if (useCount > 64u) useCount = 64u;

	uint64_t nowMs = wcnNowMs();
	IOLockLock(fStateLock);
	bool connected = (fStaState == kWcnStaRun);
	IOLockUnlock(fStateLock);

	if (connected && !hasDirected) {
		/* Prevent wifid from hammering firmware with rapid back-to-back off-channel scans while connected! */
		IOLockLock(fBssLock);
		bool throttle = (fBssCount > 0u &&
		    fLastScanDoneMs > 0ULL && nowMs >= fLastScanDoneMs && (nowMs - fLastScanDoneMs) < 4000ULL);
		IOLockUnlock(fBssLock);
		if (throttle) {
			emitLinkEvent(kWcnLinkEvScanDone, 0);
			return kIOReturnSuccess;
		}
	}

	uint32_t scanId = __atomic_fetch_add(&fScanNextId, 1u, __ATOMIC_RELAXED);
	IOLockLock(fStateLock);
	connected       = (fStaState == kWcnStaRun);
	fScanInProgress = true;
	fScanStarted    = false;
	fScanCompleted  = false;
	fScanHwDone     = false;
	fScanAborted    = false;
	fActiveScanId   = scanId;
	fScanReason     = 0u;
	if (fStaState == kWcnStaInit) fStaState = kWcnStaScan;
	IOLockUnlock(fStateLock);

	WcnHeapBuf scanTlv(1024u);
	uint32_t scanLen = 0u;
	IOReturn rc = scanTlv.ptr ? kIOReturnBadArgument : kIOReturnNoMemory;
	if (!scanTlv.ptr ||
	    !ioQcomWcnEncodeWmiStartScan(0u, scanId, useFreqs, useCount, fWlanMac,
	    scanTlv.ptr, (uint32_t)scanTlv.len, &scanLen, passive, ssid, ssidLen, connected) ||
	    (rc = wmiSendCmd(kWcnWmiCmdStartScan, scanTlv.ptr, scanLen)) != kIOReturnSuccess) {
		IOLockLock(fStateLock);
		fScanInProgress = false;
		if (fStaState == kWcnStaScan) fStaState = kWcnStaInit;
		IOLockUnlock(fStateLock);
		return rc;
	}
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=scan-start result=0 chans=%u directed=%u conn=%u\n",
	    useCount, hasDirected ? 1u : 0u, connected ? 1u : 0u);

	bool scanDone = waitFlag(&fScanCompleted, 9000u);
	bool aborted = false;
	bool hwDone = false;
	IOLockLock(fStateLock);
	aborted = fScanAborted;
	hwDone  = fScanHwDone;
	IOLockUnlock(fStateLock);

	if (!hwDone && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		uint8_t stopTlv[24];
		uint32_t stopLen = 0u;
		if (ioQcomWcnEncodeWmiStopScan(0u, scanId, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen) &&
		    wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen) == kIOReturnSuccess) {
			/* Wait briefly event-driven for WMI_SCAN_EVENT_COMPLETED so next WMI cmd starts clean. */
			(void)waitFlag(&fScanHwDone, 500u);
		}
	}
	IOLockLock(fStateLock);
	fScanInProgress = false;
	if (fStaState == kWcnStaScan) fStaState = kWcnStaInit;
	IOLockUnlock(fStateLock);

	uint64_t doneMs = wcnNowMs();
	IOLockLock(fBssLock);
	fLastScanDoneMs = doneMs;
	IOLockUnlock(fBssLock);

	if (scanDone && !aborted) {
		pruneStaleScanBss(useFreqs, useCount, passive, doneMs);
	}

	IOLockLock(fBssLock);
	uint32_t bssCount = fBssCount;
	IOLockUnlock(fBssLock);
	IOLockLock(fStateLock);
	fW3bReady = (scanDone && !aborted) || (bssCount > 0u);
	IOLockUnlock(fStateLock);

	emitLinkEvent(kWcnLinkEvScanDone, aborted ? kIOReturnAborted : (scanDone ? 0 : kIOReturnTimeout));
	if (aborted) return kIOReturnAborted;
	return (scanDone || bssCount > 0u) ? kIOReturnSuccess : kIOReturnTimeout;
}

IOReturn
IOQcomWcn3990::leaveNetwork(void)
{
	if (!fVdevCreated) return kIOReturnSuccess;
	uint8_t bssid[6];
	bool hadPeer = false, hadVdevStart = false;
	uint16_t freq = 0u;
	IOLockLock(fStateLock);
	hadPeer          = fPeerCreated;
	hadVdevStart     = fVdevStarted;
	memcpy(bssid, fJoinBssid, 6u);
	freq             = fJoinFreqMhz;
	/* Immediately gate off BSD data TX before tearing down VDEV/peer! */
	fStaState        = kWcnStaInit;
	fMgmtTxComplSeen = false;
	fVdevStoppedSeen = false;
	fPeerUnmapSeen   = false;
	IOLockUnlock(fStateLock);

	bool deauthDone = false, flushed = false, unmapped = false, vstopped = false;
	uint64_t txRem = 0ULL;
	if (hadPeer || hadVdevStart) {
		/* 1. Drain any in-flight HTT data TX slots event-driven before VDEV/peer teardown. */
		(void)waitFlag(&fHttTxIdle, 300u);
		IOLockLock(fTxLock);
		txRem = fHttTxInFlightMask;
		IOLockUnlock(fTxLock);
	}
	if (hadPeer && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		/* 2. Transmit Deauth and wait event-driven for WMI_MGMT_TX_COMPLETION_EVENT. */
		uint8_t deauth[32];
		uint32_t dlen = 0u;
		if (ioQcomWcnBuildDeauthFrame(bssid, fWlanMac, fMgmtSeqNum++, 3u /* DEAUTH_LEAVING */,
		    deauth, (uint32_t)sizeof(deauth), &dlen) &&
		    sendMgmtFrame(deauth, dlen, freq) == kIOReturnSuccess) {
			deauthDone = waitFlag(&fMgmtTxComplSeen, 300u);
		}
	}
	if (hadVdevStart) {
		/* 3. ath10k_bss_disassoc: bring VDEV down BEFORE peer delete & VDEV stop. */
		uint8_t tlv[16];
		uint32_t tlen = 0u;
		if (ioQcomWcnEncodeWmiVdevDown(0u, tlv, (uint32_t)sizeof(tlv), &tlen)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevDown, tlv, tlen);
		}
	}
	if (hadPeer) {
		/* 4. Flush all 17 TIDs then delete AP peer BEFORE WMI_VDEV_STOP (exact ath10k order!). */
		uint8_t ftlv[24];
		uint32_t ftlen = 0u;
		if (ioQcomWcnEncodeWmiPeerFlushTids(0u, bssid, 0x1ffffu,
		    ftlv, (uint32_t)sizeof(ftlv), &ftlen) &&
		    wmiSendCmd(kWcnWmiCmdPeerFlushTids, ftlv, ftlen) == kIOReturnSuccess) {
			flushed = true;
		}
		uint8_t tlv[24];
		uint32_t tlen = 0u;
		if (ioQcomWcnEncodeWmiPeerDelete(0u, bssid, tlv, (uint32_t)sizeof(tlv), &tlen) &&
		    wmiSendCmd(kWcnWmiCmdPeerDelete, tlv, tlen) == kIOReturnSuccess) {
			unmapped = waitFlag(&fPeerUnmapSeen, 1500u);
		}
	}
	if (hadVdevStart) {
		/* 5. ath10k_mac_op_unassign_vif_chanctx: stop VDEV AFTER peer is unmapped! */
		uint8_t tlv[16];
		uint32_t tlen = 0u;
		if (ioQcomWcnEncodeWmiVdevStop(0u, tlv, (uint32_t)sizeof(tlv), &tlen) &&
		    wmiSendCmd(kWcnWmiCmdVdevStop, tlv, tlen) == kIOReturnSuccess) {
			vstopped = waitFlag(&fVdevStoppedSeen, 1500u);
		}
	}

	IOLockLock(fStateLock);
	fStaState      = kWcnStaInit;
	fVdevStarted   = false;
	fPeerCreated   = false;
	fPeerMapSeen   = false;
	fApPeerId      = 0xffffu;
	fJoinSecured   = false;
	fJoinPtkReady  = false;
	fJoinGtkReady  = false;
	fJoinM4Sent    = false;
	__atomic_store_n(&fJoinM4MsduId, (uint16_t)0xffffu, __ATOMIC_RELEASE);
	fJoinVdevUp    = false;
	fPendingM1Len  = 0u;
	fKeysInstalled = false;
	memset(&fJoinedBss, 0, sizeof(fJoinedBss));
	memset(fJoinBssid, 0, sizeof(fJoinBssid));
	memset(fJoinPmk, 0, sizeof(fJoinPmk));
	memset(fJoinPtk, 0, sizeof(fJoinPtk));
	memset(fJoinGtk, 0, sizeof(fJoinGtk));
	IOLockUnlock(fStateLock);

	if (hadPeer || hadVdevStart) {
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W4a phase=sta-leave deauth=%u flush=%u unmap=%u vstop=%u txq=0x%llx\n",
		    deauthDone ? 1u : 0u, flushed ? 1u : 0u, unmapped ? 1u : 0u,
		    vstopped ? 1u : 0u, (unsigned long long)txRem);
		emitLinkEvent(kWcnLinkEvLinkDown, 0);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::joinNetwork(const WcnJoinConfig &cfg)
{
	if (!fVdevCreated || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=not-ready\n",
		    kIOReturnNotReady);
		emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (!cfg.hasBssid && cfg.ssidLen == 0u) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=bad-arg\n",
		    kIOReturnBadArgument);
		emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}

	/* Cleanly leave any prior association first. */
	(void)leaveNetwork();

	/* Resolve target BSS from scan cache (heap scratch keeps joinNetwork stack tiny). */
	struct WcnJoinScratch {
		WcnScanBss target;
		uint8_t    tlv[256];
		uint8_t    assocReq[256];
		uint8_t    pendM1[256];
	};
	WcnHeapBuf jbuf(sizeof(WcnJoinScratch));
	if (!jbuf.ptr) {
		emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnNoMemory);
		return kIOReturnNoMemory;
	}
	WcnJoinScratch *js = (WcnJoinScratch *)jbuf.ptr;
	WcnScanBss &target = js->target;
	bool found = false;
	memset(&target, 0, sizeof(target));
	IOLockLock(fBssLock);
	for (uint32_t i = 0u; i < fBssCount; ++i) {
		const WcnScanBss &b = fBssList[i];
		if (cfg.hasBssid && memcmp(b.bssid, cfg.bssid, 6u) == 0) {
			target = b;
			found = true;
			break;
		}
		if (!cfg.hasBssid && b.ssidLen == cfg.ssidLen &&
		    memcmp(b.ssidRaw, cfg.ssid, cfg.ssidLen) == 0) {
			if (!found || b.rssiDbm > target.rssiDbm) {
				target = b;
				found = true;
			}
		}
	}
	IOLockUnlock(fBssLock);

	if (!found && cfg.ssidLen > 0u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		/* Hidden-SSID on-demand directed probe before failing join! */
		(void)triggerScan(kDefaultScanFreqsMhz, kWcnScanChanCount, cfg.ssid, cfg.ssidLen, false);
		IOLockLock(fBssLock);
		for (uint32_t i = 0u; i < fBssCount; ++i) {
			const WcnScanBss &b = fBssList[i];
			if (cfg.hasBssid && memcmp(b.bssid, cfg.bssid, 6u) == 0) {
				target = b;
				found = true;
				break;
			}
			if (!cfg.hasBssid && b.ssidLen == cfg.ssidLen &&
			    memcmp(b.ssidRaw, cfg.ssid, cfg.ssidLen) == 0) {
				if (!found || b.rssiDbm > target.rssiDbm) {
					target = b;
					found = true;
				}
			}
		}
		IOLockUnlock(fBssLock);
	}

	if (found && target.ssidLen == 0u && cfg.ssidLen > 0u) {
		/* Hidden BSS matched by BSSID: adopt caller's SSID so PBKDF2 & AssocReq succeed! */
		uint8_t sl = (cfg.ssidLen <= 32u) ? cfg.ssidLen : 32u;
		target.ssidLen = sl;
		memcpy(target.ssidRaw, cfg.ssid, sl);
		memcpy(target.ssid, cfg.ssid, sl);
		target.ssid[sl] = '\0';
	}

	if (!found) {
		if (!cfg.hasBssid || cfg.freqMhz < 2412u) {
			SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=not-found slen=%u\n",
			    kIOReturnNotFound, (unsigned)cfg.ssidLen);
			emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnNotFound);
			return kIOReturnNotFound;
		}
		memcpy(target.bssid, cfg.bssid, 6u);
		target.freqMhz        = cfg.freqMhz;
		target.channel        = ioQcomWcnFreqToChannel(cfg.freqMhz);
		target.security       = cfg.security;
		target.ssidLen        = cfg.ssidLen;
		target.beaconInterval = 100u;
		if (cfg.ssidLen > 0u) {
			memcpy(target.ssidRaw, cfg.ssid, cfg.ssidLen);
			memcpy(target.ssid, cfg.ssid, cfg.ssidLen);
			target.ssid[cfg.ssidLen] = '\0';
		}
	}

	bool secured = (target.security == kWcnSecWpa2 || target.security == kWcnSecWpa23 ||
	    cfg.hasPmk || cfg.passphraseLen > 0u);
	uint8_t pmk[32];
	memset(pmk, 0, sizeof(pmk));
	uint8_t rsnIe[32];
	uint32_t rsnIeLen = 0u;
	bool useSha256 = cfg.useSha256Akm || target.hasSha256Akm;
	if (secured) {
		if (cfg.hasPmk) {
			memcpy(pmk, cfg.pmk, 32u);
		} else {
			if (!ioQcomWpaPbkdf2Sha1(cfg.passphrase, cfg.passphraseLen,
			    target.ssidRaw, target.ssidLen, pmk)) {
				SWEET_LOG_INFO(
				    "SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=pbkdf2 pass=%u slen=%u\n",
				    kIOReturnBadArgument, (unsigned)cfg.passphraseLen, (unsigned)target.ssidLen);
				emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnBadArgument);
				return kIOReturnBadArgument;
			}
		}
		if (!ioQcomWpaBuildRsnIe(useSha256, target.hasPmfCapable, rsnIe, (uint32_t)sizeof(rsnIe), &rsnIeLen)) {
			SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=rsn\n",
			    kIOReturnBadArgument);
			emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnBadArgument);
			return kIOReturnBadArgument;
		}
	}

	uint8_t snonce[32];
#if !defined(SWEET_ICNSS_HOST_TEST)
	read_random(snonce, (unsigned int)sizeof(snonce));
#else
	for (uint32_t i = 0u; i < 32u; ++i) snonce[i] = (uint8_t)(0x41u + i);
#endif

	IOLockLock(fStateLock);
	fStaState          = kWcnStaAuth;
	fJoinedBss         = target;
	memcpy(fJoinBssid, target.bssid, 6u);
	fJoinFreqMhz       = target.freqMhz;
	fJoinSecured       = secured;
	fJoinUseSha256     = useSha256;
	memcpy(fJoinPmk, pmk, 32u);
	fJoinRsnIeLen      = rsnIeLen;
	if (rsnIeLen > 0u) memcpy(fJoinRsnIe, rsnIe, rsnIeLen);
	memcpy(fJoinSnonce, snonce, 32u);
	fVdevStartRespSeen = false;
	fVdevStartRespOk   = false;
	fPeerMapSeen       = false;
	fAuthRespSeen      = false;
	fAuthRespStatus    = 0xffffu;
	fAssocRespSeen     = false;
	fAssocRespStatus   = 0xffffu;
	fAssocAid          = 0u;
	fJoinPtkReady      = false;
	fJoinGtkReady      = false;
	fJoinM4Sent        = false;
	__atomic_store_n(&fJoinM4MsduId, (uint16_t)0xffffu, __ATOMIC_RELEASE);
	fJoinVdevUp        = false;
	fPendingM1Len      = 0u;
	fJoinM1Rx          = 0u;
	fJoinM1Deferred    = 0u;
	fJoinM2Tx          = 0u;
	fJoinM3Rx          = 0u;
	fJoinM3MicFail     = 0u;
	fJoinM1KeyVer      = 0u;
	fKeysInstalled     = false;
	fSecIndSeen        = false;
	IOLockUnlock(fStateLock);
	uint32_t rxDropBefore = __atomic_load_n(&fDataRxDropped, __ATOMIC_RELAXED);

	uint8_t *tlv = js->tlv;
	uint32_t tlvCap = (uint32_t)sizeof(js->tlv);
	uint32_t tlen = 0u;
	IOReturn rc = kIOReturnError;

	/* 1. WMI_PEER_CREATE for AP BSSID -> wait HTT PEER_MAP. */
	if (!ioQcomWcnEncodeWmiPeerCreate(0u, target.bssid, 0u, tlv, tlvCap, &tlen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdPeerCreate, tlv, tlen)) != kIOReturnSuccess) {
		goto fail;
	}
	fPeerCreated = true;
	if (!waitFlag(&fPeerMapSeen, 2000u)) { rc = kIOReturnTimeout; goto fail; }

	/* 2. WMI_VDEV_START_REQUEST on target channel -> wait WMI_VDEV_START_RESP. */
	if (!ioQcomWcnEncodeWmiVdevStart(0u, target.freqMhz, target.beaconInterval, 1u,
	    target.ssidRaw, target.ssidLen, tlv, tlvCap, &tlen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdVdevStartRequest, tlv, tlen)) != kIOReturnSuccess) {
		goto fail;
	}
	if (!waitFlag(&fVdevStartRespSeen, 2000u) || !fVdevStartRespOk) {
		rc = fVdevStartRespSeen ? kIOReturnError : kIOReturnTimeout;
		goto fail;
	}
	fVdevStarted = true;

	/* 3. 802.11 Open System Authentication Req -> wait Auth Resp (seq 2, status 0). */
	{
		uint8_t authReq[64];
		uint32_t alen = 0u;
		if (!ioQcomWcnBuildAuthReq(target.bssid, fWlanMac, fMgmtSeqNum++,
		    authReq, (uint32_t)sizeof(authReq), &alen) ||
		    (rc = sendMgmtFrame(authReq, alen, target.freqMhz)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!waitFlag(&fAuthRespSeen, 2000u) || fAuthRespStatus != 0u) {
			rc = fAuthRespSeen ? kIOReturnNotPermitted : kIOReturnTimeout;
			goto fail;
		}
	}

	/* 4. 802.11 Association Request -> wait Assoc Resp (status 0, AID). */
	IOLockLock(fStateLock);
	fStaState = kWcnStaAssoc;
	IOLockUnlock(fStateLock);
	{
		uint32_t alen = 0u;
		bool is5g = (target.freqMhz >= 5000u);
		if (!ioQcomWcnBuildAssocReq(target.bssid, fWlanMac, fMgmtSeqNum++,
		    target.ssidRaw, target.ssidLen, is5g,
		    secured ? rsnIe : NULL, secured ? rsnIeLen : 0u,
		    js->assocReq, (uint32_t)sizeof(js->assocReq), &alen) ||
		    (rc = sendMgmtFrame(js->assocReq, alen, target.freqMhz)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!waitFlag(&fAssocRespSeen, 2000u) || fAssocRespStatus != 0u) {
			rc = fAssocRespSeen ? kIOReturnNotPermitted : kIOReturnTimeout;
			goto fail;
		}
	}

	/* 5. WMI_PEER_ASSOC + WMI_VDEV_UP + WMI_PEER_DUMMY_VAR=1 (ath10k mac.c:2845-2931).
	 *    Transition to HANDSHAKE before VDEV_UP so an immediate AP EAPOL M1 is never dropped! */
	if (secured) {
		IOLockLock(fStateLock);
		fStaState = kWcnStaHandshake;
		IOLockUnlock(fStateLock);
	}
	{
		WcnWmiPeerAssocParams pa;
		memset(&pa, 0, sizeof(pa));
		memcpy(pa.bssid, target.bssid, 6u);
		pa.vdevId       = 0u;
		pa.assocId      = fAssocAid ? fAssocAid : 1u;
		pa.flags        = kWcnWmiPeerFlagAuth | kWcnWmiPeerFlagQos | kWcnWmiPeerFlagHt |
		                  (secured ? (kWcnWmiPeerFlagNeedPtk4Way | kWcnWmiPeerFlagNeedGtk2Way) : 0u);
		pa.caps         = target.capInfo ? target.capInfo : 0x0421u;
		pa.listenIntval = 10u;
		pa.htCaps       = 0x016eu;
		pa.nss          = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 2u) ? fSvcInfo.numRfChains : 2u;
		bool is5g       = (target.freqMhz >= 5000u);
		pa.phyMode      = is5g ? 5u /* 11NA_HT20 */ : 4u /* 11NG_HT20 */;
		if (is5g) {
			static const uint8_t kLeg5g[8] = { 12, 18, 24, 36, 48, 72, 96, 108 };
			memcpy(pa.legacyRates, kLeg5g, 8u);
			pa.numLegacyRates = 8u;
		} else {
			static const uint8_t kLeg2g[12] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
			memcpy(pa.legacyRates, kLeg2g, 12u);
			pa.numLegacyRates = 12u;
		}
		uint32_t mcsCnt = (pa.nss >= 2u) ? 16u : 8u;
		for (uint32_t i = 0u; i < mcsCnt; ++i) pa.htRates[i] = (uint8_t)i;
		pa.numHtRates = mcsCnt;

		if (!ioQcomWcnEncodeWmiPeerAssoc(pa, tlv, tlvCap, &tlen) ||
		    (rc = wmiSendCmd(kWcnWmiCmdPeerAssoc, tlv, tlen)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!ioQcomWcnEncodeWmiVdevUp(0u, pa.assocId, target.bssid, tlv, tlvCap, &tlen) ||
		    (rc = wmiSendCmd(kWcnWmiCmdVdevUp, tlv, tlen)) != kIOReturnSuccess) {
			goto fail;
		}
		if (ioQcomWcnEncodeWmiPeerSetParam(0u, target.bssid, kWcnWmiPeerParamDummyVar, 1u,
		    tlv, tlvCap, &tlen)) {
			(void)wmiSendCmd(kWcnWmiCmdPeerSetParam, tlv, tlen);
		}
		/* VDEV is now UP and peer is associated: replay any EAPOL M1 captured early. */
		uint32_t pendM1Len = 0u;
		IOLockLock(fStateLock);
		fJoinVdevUp = true;
		if (fPendingM1Len > 0u && fPendingM1Len <= sizeof(js->pendM1)) {
			pendM1Len = fPendingM1Len;
			memcpy(js->pendM1, fPendingM1Buf, pendM1Len);
			fPendingM1Len = 0u;
		}
		IOLockUnlock(fStateLock);
		if (pendM1Len > 0u) {
			handleEapolRx(js->pendM1, pendM1Len, true);
		}
	}

	/* 6. If WPA2-PSK: wait for EAPOL 4-way handshake (M1->M2->M3->M4) and event-driven
	 *    HTT_T2H_TX_COMPL_IND confirmation of M4 TX (zero blind sleep!) before PTK+GTK install. */
	if (secured) {
		if (!waitFlag(&fJoinM4Sent, 5000u)) {
			rc = kIOReturnTimeout;
			goto fail;
		}
		(void)waitFlag(&fJoinM4TxDone, 500u);
		uint8_t tk[16], gtk[32];
		uint32_t gtkLen = 0u;
		uint8_t gtkIdx = 0u;
		bool hasGtk = false;
		IOLockLock(fStateLock);
		memcpy(tk, fJoinPtk + 32u, 16u);
		hasGtk = fJoinGtkReady;
		gtkLen = fJoinGtkLen;
		gtkIdx = fJoinGtkIdx;
		if (hasGtk && gtkLen <= sizeof(gtk)) memcpy(gtk, fJoinGtk, gtkLen);
		fSecIndSeen = false;
		IOLockUnlock(fStateLock);

		if (!ioQcomWcnEncodeWmiVdevInstallKey(0u, target.bssid, 0u, kWcnWmiKeyFlagPairwise,
		    kWcnWmiCipherAesCcm, tk, 16u, tlv, tlvCap, &tlen) ||
		    (rc = wmiSendCmd(kWcnWmiCmdVdevInstallKey, tlv, tlen)) != kIOReturnSuccess) {
			goto fail;
		}
		(void)waitFlag(&fSecIndSeen, 1000u);

		if (hasGtk && gtkLen > 0u) {
			IOLockLock(fStateLock);
			fSecIndSeen = false;
			IOLockUnlock(fStateLock);
			/* STA GTK uses peer_macaddr = AP BSSID (ath10k mac.c:5826). */
			if (ioQcomWcnEncodeWmiVdevInstallKey(0u, target.bssid, gtkIdx, kWcnWmiKeyFlagGroup,
			    kWcnWmiCipherAesCcm, gtk, gtkLen, tlv, tlvCap, &tlen) &&
			    wmiSendCmd(kWcnWmiCmdVdevInstallKey, tlv, tlen) == kIOReturnSuccess) {
				(void)waitFlag(&fSecIndSeen, 1000u);
			}
		}
		IOLockLock(fStateLock);
		fKeysInstalled = true;
		IOLockUnlock(fStateLock);
	}

	if (ioQcomWcnEncodeWmiPeerSetParam(0u, target.bssid, kWcnWmiPeerParamAuthorize, 1u,
	    tlv, tlvCap, &tlen)) {
		(void)wmiSendCmd(kWcnWmiCmdPeerSetParam, tlv, tlen);
	}

	IOLockLock(fStateLock);
	fStaState = kWcnStaRun;
	IOLockUnlock(fStateLock);

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4a phase=sta-join result=0 ch=%u(%uMHz) aid=%u peer=%u sec=%s keys=%u m1=%u(%u) m2=%u m3=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    (unsigned)target.channel, (unsigned)target.freqMhz, (unsigned)fAssocAid,
	    (unsigned)fApPeerId, ioQcomWcnSecurityName(target.security),
	    fKeysInstalled ? 1u : 0u,
	    (unsigned)fJoinM1Rx, (unsigned)fJoinM1Deferred, (unsigned)fJoinM2Tx, (unsigned)fJoinM3Rx,
	    target.bssid[0], target.bssid[1], target.bssid[2],
	    target.bssid[3], target.bssid[4], target.bssid[5]);
	emitLinkEvent(kWcnLinkEvAssocDone, 0);
	emitLinkEvent(kWcnLinkEvLinkUp, 0);
	return kIOReturnSuccess;

fail:
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4a phase=sta-join result=%d state=%u auth=%u assoc=%u m1=%u(%u) m2=%u m3=%u micf=%u kv=%u m4=%u rxdrop=%u\n",
	    rc, (unsigned)fStaState, (unsigned)fAuthRespStatus,
	    (unsigned)fAssocRespStatus, (unsigned)fJoinM1Rx, (unsigned)fJoinM1Deferred,
	    (unsigned)fJoinM2Tx, (unsigned)fJoinM3Rx, (unsigned)fJoinM3MicFail,
	    (unsigned)fJoinM1KeyVer, fJoinM4Sent ? 1u : 0u,
	    (unsigned)(__atomic_load_n(&fDataRxDropped, __ATOMIC_RELAXED) - rxDropBefore));
	(void)leaveNetwork();
	emitLinkEvent(kWcnLinkEvAssocDone, rc);
	return rc;
}

#if !defined(SWEET_ICNSS_HOST_TEST)
static void
wcnBridgeRxData(void *ctx, const uint8_t *eth, uint32_t len)
{
	(void)ctx;
	sweet_wifi_net_input(eth, len);
}

static void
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

IOReturn
IOQcomWcn3990::startRuntime(IOQcomICNSS *icnss, bool isRecovery)
{
	IOReturn rc = bringupCore(icnss);
	if (rc != kIOReturnSuccess) return rc;

	IOLockLock(fStateLock);
	fRuntimeActive = true;
	IOLockUnlock(fStateLock);

	/* Run initial 2.4G/5G scan while keeping WCN3990 alive in MISSION mode. */
	IOReturn scanRc = triggerScan(kDefaultScanFreqsMhz, kWcnScanChanCount);
	IOLockLock(fBssLock);
	uint32_t bssCount = fBssCount;
	IOLockUnlock(fBssLock);

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-scan-done result=%d completed=%u reason=%u aps=%u mgmt-rx=%u ce-irqs=%u rx=%u tx=%u pas=0\n",
	    scanRc, fScanCompleted ? 1u : 0u, fScanReason, bssCount,
	    __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED),
	    fCeRxFrames, fCeTxFrames);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-rf-bands 2g=%d/%u/%u/%u 5g=%d/%u/%u/%u clk=%u ce=%u,%u,%u,%u,%u,%u\n",
	    fChan2gNf, fChan2gMaxClr, fChan2gSumRxFrm, fChan2gSumTxFrm,
	    fChan5gNf, fChan5gMaxClr, fChan5gSumRxFrm, fChan5gSumTxFrm,
	    fChanMacClkMhz,
	    fCeRxByPipe[1], fCeRxByPipe[2], fCeRxByPipe[8],
	    fCeRxByPipe[9], fCeRxByPipe[10], fCeRxByPipe[11]);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4a phase=w4a-ready result=0 live=1 rec=%u aps=%u tx-slots=%u rx-ring=%u mgmt-wmi=%u\n",
	    isRecovery ? 1u : 0u, bssCount, kWcnHttTxSlots, kWcnHttRxRingEntries, fSvcInfo.hasMgmtTxWmi ? 1u : 0u);

#if !defined(SWEET_ICNSS_HOST_TEST)
	/* W4b+W5: Register BSD en0 + IO80211Controller/IONetworkInterface + Apple80211 station!
	 * en0 is already attached early before configd so notify wifid that radio & initial scan are ready. */
	setRxDataCallback(wcnBridgeRxData, NULL);
	setLinkCallback(wcnBridgeLinkEvent, NULL);
	(void)sweet_wifi_net_attach(fWlanMac);
	emitLinkEvent(kWcnLinkEvPowerChanged, 1);
	if (!isRecovery && bssCount > 0u) {
		emitLinkEvent(kWcnLinkEvScanDone, 0);
	}

	/* Optional boot-arg test join: sweetwifi_join=<SSID> [sweetwifi_psk=<PASSPHRASE>]. */
	char joinSsid[36];
	memset(joinSsid, 0, sizeof(joinSsid));
	if (PE_parse_boot_argn("sweetwifi_join", joinSsid, sizeof(joinSsid) - 1u) && joinSsid[0] != '\0') {
		WcnJoinConfig jcfg;
		memset(&jcfg, 0, sizeof(jcfg));
		size_t slen = strlen(joinSsid);
		if (slen > 32u) slen = 32u;
		memcpy(jcfg.ssid, joinSsid, slen);
		jcfg.ssidLen = (uint8_t)slen;
		char joinPsk[68];
		memset(joinPsk, 0, sizeof(joinPsk));
		if (PE_parse_boot_argn("sweetwifi_psk", joinPsk, sizeof(joinPsk) - 1u) && joinPsk[0] != '\0') {
			size_t plen = strlen(joinPsk);
			if (plen > 63u) plen = 63u;
			memcpy(jcfg.passphrase, joinPsk, plen);
			jcfg.passphraseLen = (uint8_t)plen;
			jcfg.security = kWcnSecWpa2;
		}
		(void)joinNetwork(jcfg);
	}
#endif
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::runBringupAndScan(IOQcomICNSS *icnss)
{
	IOReturn rc = bringupCore(icnss);
	if (rc != kIOReturnSuccess) return rc;

	WcnHeapBuf scanTlv(512u);
	uint32_t scanLen = 0u;
	if (!scanTlv.ptr ||
	    !ioQcomWcnEncodeWmiStartScan(0u, 1u, kDefaultScanFreqsMhz, kWcnScanChanCount, fWlanMac,
	    scanTlv.ptr, (uint32_t)scanTlv.len, &scanLen, false) ||
	    (rc = wmiSendCmd(kWcnWmiCmdStartScan, scanTlv.ptr, scanLen)) != kIOReturnSuccess) {
		stop();
		return !scanTlv.ptr ? kIOReturnNoMemory : ((rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument);
	}
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=scan-start result=0 chans=%u (13x2.4G+13x5G)\n",
	    kWcnScanChanCount);

	bool scanDone = waitFlag(&fScanCompleted, 8000u);
	if (!scanDone) {
		uint8_t stopTlv[24];
		uint32_t stopLen = 0u;
		if (ioQcomWcnEncodeWmiStopScan(0u, 1u, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen)) {
			(void)wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen);
		}
	} else {
		IOLockLock(fBssLock);
		uint32_t activeBss = fBssCount;
		IOLockUnlock(fBssLock);
		if (activeBss == 0u) {
			static const uint16_t kPassiveFreqs[5] = { 2412u, 2437u, 2462u, 5180u, 5745u };
			IOLockLock(fStateLock);
			fScanCompleted = false;
			fPassiveScanTried = true;
			IOLockUnlock(fStateLock);
			uint32_t plen = 0u;
			if (ioQcomWcnEncodeWmiStartScan(0u, 2u, kPassiveFreqs, 5u, fWlanMac,
			    scanTlv.ptr, (uint32_t)scanTlv.len, &plen, true) &&
			    wmiSendCmd(kWcnWmiCmdStartScan, scanTlv.ptr, plen) == kIOReturnSuccess) {
				if (!waitFlag(&fScanCompleted, 3000u)) {
					uint8_t stopTlv[24];
					uint32_t stopLen = 0u;
					if (ioQcomWcnEncodeWmiStopScan(0u, 2u, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen)) {
						(void)wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen);
					}
				}
			}
		}
	}

	/* Request firmware PDEV TX/RX stats right after scan for ground-truth MAC visibility. */
	{
		uint8_t stTlv[24];
		uint32_t stLen = 0u;
		IOLockLock(fStateLock);
		fPdevStatsReady = false;
		IOLockUnlock(fStateLock);
		if (ioQcomWcnEncodeWmiRequestStats(kWcnWmiStatPdev | kWcnWmiStatMib, 0u, stTlv, (uint32_t)sizeof(stTlv), &stLen) &&
		    wmiSendCmd(kWcnWmiCmdRequestStats, stTlv, stLen) == kIOReturnSuccess) {
			(void)waitFlag(&fPdevStatsReady, 500u);
		}
	}

	if (fVdevCreated) {
		uint8_t delTlv[16];
		uint32_t delLen = 0u;
		if (ioQcomWcnEncodeWmiVdevDelete(0u, delTlv, (uint32_t)sizeof(delTlv), &delLen)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevDelete, delTlv, delLen);
		}
		fVdevCreated = false;
	}

	/* Sample CE wrapper interrupt summary, CE4 SRRI/WR_IDX & raw HOST_IS BEFORE WLAN_MODE=OFF. */
	(void)fIcnss->readMmio32(kIOQcomWcn3990CeWrapIntrSumOff, &fPostScanWrapIs);
	(void)fIcnss->readMmio32(wcnCeBase(4u) + kWcnCeRegCurSrri, &fCe4PostSrri);
	(void)fIcnss->readMmio32(wcnCeBase(4u) + kWcnCeRegSrWrIdx, &fCe4PostWrIdx);
	uint32_t rawIsMask = 0u;
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		uint32_t his = 0u;
		if (fIcnss->readMmio32(wcnCeBase(i) + kWcnCeRegHostIs, &his) == kIOReturnSuccess && his != 0u) {
			rawIsMask |= (1u << i);
		}
	}
	fPostScanRawIsMask = rawIsMask;

	/* Inspect HTT RX ring shadow idx & buffer attention flags BEFORE WLAN_MODE=OFF. */
	if (fHttRxIdxDma.va) {
		wcnDmaReadBarrier();
		fHttPostIdx = wcnLe32((const uint8_t *)fHttRxIdxDma.va);
		uint32_t nz = 0u;
		for (uint32_t i = 0u; i < kWcnHttRxFillLevel; ++i) {
			uint32_t chunk = i / kWcnHttRxBufsPerChunk;
			uint32_t slotIdx = i % kWcnHttRxBufsPerChunk;
			if (!fHttRxBufChunks[chunk].va) continue;
			const uint8_t *slot = (const uint8_t *)fHttRxBufChunks[chunk].va + (size_t)slotIdx * kWcnCeBufSize;
			if (wcnLe32(slot + 4u) != 0u || wcnLe32(slot + 0u) != 0u ||
			    wcnLe32(slot + 16u) != 0u || wcnLe32(slot + 296u) != 0u) {
				nz++;
			}
		}
		fHttPostNonZero = nz;
	}

	uint32_t bssCount = 0u;
	IOLockLock(fBssLock);
	bssCount = fBssCount;
	IOLockUnlock(fBssLock);
	IOLockLock(fStateLock);
	fW3bReady = scanDone || (bssCount > 0u);
	IOLockUnlock(fStateLock);

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-scan-done result=%d completed=%u reason=%u aps=%u mgmt-rx=%u ce-irqs=%u rx=%u tx=%u pas=%u\n",
	    fW3bReady ? kIOReturnSuccess : kIOReturnTimeout,
	    scanDone ? 1u : 0u, fScanReason, bssCount,
	    __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED),
	    fCeRxFrames, fCeTxFrames, fPassiveScanTried ? 1u : 0u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-wmi-stats mgmt-raw=%u dec=%u prs=%u scan=%u ci=%u oth=%u ids=%#x,%#x,%#x,%#x\n",
	    __atomic_load_n(&fWmiEvMgmtRaw, __ATOMIC_RELAXED),
	    __atomic_load_n(&fMgmtDecodeFail, __ATOMIC_RELAXED),
	    __atomic_load_n(&fMgmtParseFail, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvScanCnt, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvChanInfoCnt, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvOtherCnt, __ATOMIC_RELAXED),
	    fWmiOtherEvIds[0], fWmiOtherEvIds[1], fWmiOtherEvIds[2], fWmiOtherEvIds[3]);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-rf-stats err=%u nf=%d cyc=%u clr=%u rx-frm=%u tx-frm=%u htt=%u/%#x wrap=%#x raw=%#x\n",
	    fChanInfoErr, fChanInfoLastNf, fChanInfoMaxCyc, fChanInfoMaxClr,
	    fChanInfoSumRxFrm, fChanInfoSumTxFrm,
	    __atomic_load_n(&fHttT2hCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&fHttLastT2hType, __ATOMIC_RELAXED),
	    fPostScanWrapIs, fPostScanRawIsMask);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-rf-bands 2g=%d/%u/%u/%u 5g=%d/%u/%u/%u clk=%u ce=%u,%u,%u,%u,%u,%u\n",
	    fChan2gNf, fChan2gMaxClr, fChan2gSumRxFrm, fChan2gSumTxFrm,
	    fChan5gNf, fChan5gMaxClr, fChan5gSumRxFrm, fChan5gSumTxFrm,
	    fChanMacClkMhz,
	    fCeRxByPipe[1], fCeRxByPipe[2], fCeRxByPipe[8],
	    fCeRxByPipe[9], fCeRxByPipe[10], fCeRxByPipe[11]);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-pdev-stats got=%u tx=%u/%u/%u rx=%u/%u/%u/%u/%u/%u\n",
	    fPdevStatsReady ? 1u : 0u,
	    fPdevStats.txLocalEnqued, fPdevStats.txHwQueued, fPdevStats.txHwReaped,
	    fPdevStats.rxStatusRcvd, fPdevStats.rxHttMpdus, fPdevStats.rxLocMpdus,
	    fPdevStats.rxPhyErrs, fPdevStats.rxPhyErrDrop, fPdevStats.rxMpduErrs);
	{
		char cc0 = fRegCcSeen ? (char)(fRegCcAlpha2 & 0xffu) : '-';
		char cc1 = fRegCcSeen ? (char)((fRegCcAlpha2 >> 8) & 0xffu) : '-';
		if (cc0 < 0x20 || cc0 > 0x7e) cc0 = '?';
		if (cc1 < 0x20 || cc1 > 0x7e) cc1 = '?';
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-xray pd=%u/%u nf=%d phy=%u seq=%u/%u ovfl=%u htt-idx=%u/%u reg=%u/%c%c/%u,%u ch-nf=%d,%d\n",
		    fPdevStats.numPdev, fPdevStats.dataLen, (int)fPdevStats.chanNf, fPdevStats.phyErrCnt,
		    fPdevStats.txSeqPosted, fPdevStats.txSeqDone, fPdevStats.rxOvflErrs,
		    fHttPostIdx, fHttPostNonZero,
		    fRegCcStatus, cc0, cc1, fRegCcN2g, fRegCcN5g,
		    (int)fChanChainNf[0], (int)fChanChainNf[1]);
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-xray2 ce4=%u/%u ext=%u:%#x/%#x/%#x mib=%u:%u/%u/%u phyev=%u\n",
		    fCe4PostSrri, fCe4PostWrIdx,
		    fSvcExtSeen ? 1u : 0u, fSvcExtConcCfg, fSvcExtFwCfg, fSvcExtVerExt,
		    fPdevStats.numMib, fPdevStats.mibRxFrag, fPdevStats.mibRxFcsErr, fPdevStats.mibTxFrm,
		    __atomic_load_n(&fWmiEvPhyErrCnt, __ATOMIC_RELAXED));
	}

	IOReturn finalRc = fW3bReady ? kIOReturnSuccess : kIOReturnTimeout;
	stop();
	return finalRc;
}

void
IOQcomWcn3990::abortForRecovery(void)
{
	bool wasStopping = __atomic_exchange_n(&fStopping, true, __ATOMIC_ACQ_REL);
	fRuntimeActive = false;
	if (fStateLock) {
		IOLockLock(fStateLock);
		bool wasJoined = (fStaState >= kWcnStaAssoc);
		fStaState      = kWcnStaInit;
		fScanAborted   = true;
		fScanCompleted = true;
		IOLockUnlock(fStateLock);
		wakeAllWaiters();
		if (!wasStopping && wasJoined) {
			emitLinkEvent(kWcnLinkEvLinkDown, 4);
		}
	} else {
		wakeAllWaiters();
	}
}

void
IOQcomWcn3990::stop(bool forRecovery)
{
	if (__atomic_exchange_n(&fStopped, true, __ATOMIC_ACQ_REL)) return;
	if (forRecovery) {
		abortForRecovery();
	} else {
#if !defined(SWEET_ICNSS_HOST_TEST)
		if (fRuntimeActive) {
			sweet_wifi_net_detach();
		}
#endif
		/* Best-effort STA leave & VDEV delete while CE/WMI are still alive. */
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fIcnss && fVdevCreated) {
			if (fPeerCreated || fVdevStarted) {
				(void)leaveNetwork();
			}
			uint8_t delTlv[16];
			uint32_t delLen = 0u;
			if (ioQcomWcnEncodeWmiVdevDelete(0u, delTlv, (uint32_t)sizeof(delTlv), &delLen)) {
				(void)wmiSendCmd(kWcnWmiCmdVdevDelete, delTlv, delLen);
			}
			fVdevCreated = false;
		}
		__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
		fRuntimeActive = false;
		wakeAllWaiters();
	}
	/* 1. Mask & detach GIC CE0..CE3 IRQs and drain pending thread_call. */
	if (fIcnss) {
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if (!fPipes[i].initialized) continue;
			(void)fIcnss->disableCeIrq(i);
			(void)fIcnss->detachCeIrq(i);
		}
	}
	if (fCeCtrlWorkCall) {
		thread_call_cancel_wait(fCeCtrlWorkCall);
	}
	if (fCeDataWorkCall) {
		thread_call_cancel_wait(fCeDataWorkCall);
	}
	if (fIcnss && !forRecovery) {
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if (fPipes[i].initialized) {
				uint32_t base = wcnCeBase(i);
				(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, 0u);
				(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs,
				    kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
			}
		}
		/* 2. Tell WLFW WLAN_MODE=OFF BEFORE freeing DMA buffers (matches
		 *    ath10k_snoc_hif_power_down; prevents wlan_pd DMA fault!).
		 *    After WLAN_MODE=OFF, SNOC clocks are gated: ZERO MMIO to 0x18800000! */
		(void)fIcnss->disableWlanForTeardown();
	}
	/* 3. Free all Stage-1 DMA buffers with ZERO MMIO accesses (hwAlive=false). */
	teardownCopyEngines(false);
	freeHttResources();
	freeHostMemChunks();
	fIcnss = NULL;
}

void
IOQcomWcn3990::copySnapshot(Wcn3990Snapshot *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!fStateLock || !fBssLock || !fTxLock) return;
	IOLockLock(fStateLock);
	out->ceReady       = fCeReady;
	out->htcReady      = fHtcReady;
	out->htcCredits    = fHtcCredits;
	out->htcCreditSize = fHtcCreditSize;
	out->wmiEid        = fWmiEid;
	out->httEid        = fHttEid;
	out->httVerReady   = fHttVerReady;
	out->httVerMajor   = fHttVerMajor;
	out->httVerMinor   = fHttVerMinor;
	out->httRxCfgSent  = fHttRxCfgSent;
	out->httT2hCount   = __atomic_load_n(&fHttT2hCount, __ATOMIC_RELAXED);
	out->wmiSvcReady   = fWmiSvcReady;
	out->fwBuildVers   = fSvcInfo.fwBuildVers;
	out->numRfChains   = fSvcInfo.numRfChains;
	out->hostMemChunks = fHostChunkCount;
	out->wmiReady      = fWmiReady;
	memcpy(out->wmiMac, fReadyInfo.mac, 6u);
	out->vdevCreated   = fVdevCreated;
	out->scanStarted   = fScanStarted;
	out->scanCompleted = fScanCompleted;
	out->scanReason    = fScanReason;
	out->ceIrqs        = __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED);
	out->ceRxFrames    = __atomic_load_n(&fCeRxFrames, __ATOMIC_RELAXED);
	out->mgmtRxCount   = __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED);
	out->w3bReady      = fW3bReady;
	out->runtimeActive = fRuntimeActive;
	out->staState      = (uint8_t)fStaState;
	out->dataTxSubmitted = __atomic_load_n(&fDataTxSubmitted, __ATOMIC_RELAXED);
	out->dataRxDelivered = __atomic_load_n(&fDataRxDelivered, __ATOMIC_RELAXED);
	out->eapolRxCount    = __atomic_load_n(&fEapolRxCount, __ATOMIC_RELAXED);
	out->eapolTxCount    = __atomic_load_n(&fEapolTxCount, __ATOMIC_RELAXED);
	IOLockUnlock(fStateLock);

	IOLockLock(fBssLock);
	out->bssCount = fBssCount;
	IOLockUnlock(fBssLock);

	IOLockLock(fTxLock);
	out->ceTxFrames      = fCeTxFrames;
	out->dataTxCompleted = fDataTxCompleted;
	IOLockUnlock(fTxLock);
}

void
IOQcomWcn3990::setRxDataCallback(WcnRxDataFn fn, void *ctx)
{
	if (!fStateLock) return;
	IOLockLock(fStateLock);
	fRxDataCb  = fn;
	fRxDataCtx = ctx;
	IOLockUnlock(fStateLock);
}

void
IOQcomWcn3990::setLinkCallback(WcnLinkEventFn fn, void *ctx)
{
	if (!fStateLock) return;
	IOLockLock(fStateLock);
	fLinkCb  = fn;
	fLinkCtx = ctx;
	IOLockUnlock(fStateLock);
}

WcnStaState
IOQcomWcn3990::getStaState(void)
{
	if (!fStateLock) return kWcnStaInit;
	IOLockLock(fStateLock);
	WcnStaState s = fStaState;
	IOLockUnlock(fStateLock);
	return s;
}

bool
IOQcomWcn3990::copyJoinedBss(WcnScanBss *out)
{
	if (!out || !fStateLock) return false;
	IOLockLock(fStateLock);
	bool ok = (fStaState >= kWcnStaAssoc);
	if (ok) *out = fJoinedBss;
	IOLockUnlock(fStateLock);
	return ok;
}

void
IOQcomWcn3990::copyWlanMac(uint8_t out[6])
{
	if (!out) return;
	memcpy(out, fWlanMac, 6u);
}

uint32_t
IOQcomWcn3990::copyScanResults(WcnScanBss *out, uint32_t maxCount)
{
	if (!out || maxCount == 0u || !fBssLock) return 0u;
	IOLockLock(fBssLock);
	uint32_t n = (fBssCount < maxCount) ? fBssCount : maxCount;
	if (n > 0u) memcpy(out, fBssList, (size_t)n * sizeof(WcnScanBss));
	IOLockUnlock(fBssLock);
	return n;
}

void
IOQcomWcn3990::clearScanCache(void)
{
	if (!fBssLock) return;
	IOLockLock(fBssLock);
	fBssCount = 0u;
	memset(fBssList, 0, sizeof(fBssList));
	IOLockUnlock(fBssLock);
}

bool
IOQcomWcn3990::copyScanBssAt(uint32_t index, WcnScanBss *out, uint32_t *ageMsOut)
{
	if (!out || !fBssLock) return false;
	uint64_t nowMs = wcnNowMs();
	IOLockLock(fBssLock);
	if (index >= fBssCount) {
		IOLockUnlock(fBssLock);
		return false;
	}
	*out = fBssList[index];
	if (ageMsOut) {
		uint64_t age = (nowMs >= out->lastSeenMs) ? (nowMs - out->lastSeenMs) : 0ULL;
		*ageMsOut = (age > 0xffffffffULL) ? 0xffffffffu : (uint32_t)age;
	}
	IOLockUnlock(fBssLock);
	return true;
}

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
#endif /* !SWEET_ICNSS_HOST_TEST */

IOReturn
sweet_wcn3990_run_scan(IOQcomICNSS *icnss)
{
	if (!icnss) return kIOReturnBadArgument;
	IOQcomWcn3990 *drv = new IOQcomWcn3990();
	if (!drv) return kIOReturnNoMemory;
	gWcnRegistry.publishForced(drv, false);
	IOReturn rc = drv->runBringupAndScan(icnss);
	(void)gWcnRegistry.detachAndDrain(drv, false, false, NULL);
	delete drv;
	return rc;
}

IOReturn
sweet_wcn3990_start_runtime(IOQcomICNSS *icnss, bool isRecovery)
{
	if (!icnss) return kIOReturnBadArgument;
	if (gWcnRegistry.peek() != NULL) return kIOReturnSuccess;
	IOQcomWcn3990 *drv = new IOQcomWcn3990();
	if (!drv) return kIOReturnNoMemory;
	if (!gWcnRegistry.publishIfEmpty(drv, true)) {
		delete drv;
		return kIOReturnSuccess;
	}
	IOReturn rc = drv->startRuntime(icnss, isRecovery);
	if (rc != kIOReturnSuccess) {
		(void)gWcnRegistry.detachAndDrain(drv, false, true, NULL);
		delete drv;
	}
	return rc;
}

IOQcomWcn3990 *
sweet_wcn3990_get_active(void)
{
	return gWcnRegistry.peek();
}

void
sweet_wcn3990_on_pdr_down(void)
{
	WcnActiveRef drv;
	if (drv) drv->abortForRecovery();
}

void
sweet_wcn3990_stop_for_recovery(void)
{
	bool owned = false;
	IOQcomWcn3990 *drv = gWcnRegistry.detachAndDrain(NULL, true, true, &owned);
	if (!drv || !owned) return;
	drv->stop(true);
	delete drv;
}

void
sweet_wcn3990_stop(void)
{
	bool owned = false;
	IOQcomWcn3990 *drv = gWcnRegistry.detachAndDrain(NULL, false, true, &owned);
	if (!drv) return;
	drv->stop(false);
	if (owned) delete drv;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
