/*
 * Sweet MH2LM iOS 16.7.16 Apple80211 IOCTL & Event Engine (sweet_apple80211.c) — W5.
 *
 * Implements the exact iOS 16 SIOCGA80211 / SIOCSA80211 ioctl contract, KEV_IEEE80211_CLASS
 * kernel events, and an event-driven "sweet-wifi-sta" worker thread (woken strictly via
 * lck_mtx_sleep + thread_wakeup; ZERO polling, ZERO IOSleep/delay).
 *
 * Pure ABI codecs & parsers are host-testable via -DSWEET_APPLE80211_HOST_TEST=1.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM) || defined(SWEET_APPLE80211_HOST_TEST)

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "sweet_wifi_bridge.h"

#if !defined(SWEET_APPLE80211_HOST_TEST)
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/proc.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include "sweet_log_level.h"
extern kern_return_t thread_terminate(thread_t);
#else
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
typedef uint64_t user_addr_t;
#define USER_ADDR_NULL ((user_addr_t)0)
#endif

/* ---- Exact iOS 16 Apple80211 Wire ABI ---- */

#define SWEET_SIOCSA80211         0x802869c8u /* _IOW('i', 200, struct sweet_a80211_req) */
#define SWEET_SIOCGA80211         0xc02869c9u /* _IOWR('i', 201, struct sweet_a80211_req) */

#define SWEET_A80211_CH_20MHZ     0x0002u
#define SWEET_A80211_CH_2GHZ      0x0008u
#define SWEET_A80211_CH_5GHZ      0x0010u
#define SWEET_A80211_CH_ACTIVE    0x0080u
#define SWEET_A80211_CH_DFS       0x0100u
#define SWEET_A80211_CH_6GHZ      0x2000u

#define SWEET_A80211_CIPHER_PMK        6u
#define SWEET_A80211_CIPHER_PASSPHRASE 10u
#define SWEET_A80211_AUTH_WPA3_SAE     0x1000u

enum {
	kSweetA80211EvPowerChanged = 1,
	kSweetA80211EvSsidChanged  = 2,
	kSweetA80211EvBssidChanged = 3,
	kSweetA80211EvLinkChanged  = 4,
	kSweetA80211EvAssocDone    = 9,
	kSweetA80211EvScanDone     = 10,
	kSweetA80211EvRssiChanged  = 39,
};

struct sweet_a80211_req {
	char        req_if_name[16];
	int32_t     req_type;
	int32_t     req_val;
	uint32_t    req_len;
	user_addr_t req_data __attribute__((aligned(8)));
};

struct sweet_a80211_channel {
	uint32_t version;
	uint32_t channel;
	uint32_t flags;
};

struct sweet_a80211_channels {
	uint32_t                    version;
	uint32_t                    count;
	struct sweet_a80211_channel channels[401];
	uint32_t                    unused;
};

struct sweet_a80211_channels_info {
	uint8_t  unknown_0[12];
	uint16_t count;
	uint8_t  unknown_1[800];
	uint8_t  number[400];
	uint8_t  indoor[400];
	uint8_t  dfs[400];
	uint8_t  passive[400];
	uint8_t  wide_40[400];
	uint8_t  wide_80[400];
	uint8_t  unknown_2[1602];
	uint32_t flags[400];
	uint8_t  unknown_3[3600];
} __attribute__((packed));

struct sweet_a80211_scan_request {
	uint32_t                    version;
	uint32_t                    bss_type;
	uint8_t                     bssid[6];
	uint8_t                     unused_0[2];
	uint32_t                    ssid_length;
	uint8_t                     ssid[32];
	uint32_t                    scan_type; /* 1=active, 2=passive */
	uint32_t                    phy_mode;
	uint16_t                    dwell_ms;
	uint16_t                    unused_1;
	uint32_t                    rest_ms;
	uint32_t                    channel_count;
	struct sweet_a80211_channel channels[400];
	uint64_t                    flags;
	uint32_t                    unused_2;
	uint32_t                    name_count;
	uint8_t                     names[10][56];
	uint32_t                    short_ssid;
	uint32_t                    unused_3;
};

struct sweet_a80211_scan_result {
	uint32_t                    version;
	struct sweet_a80211_channel channel;
	uint16_t                    noise_known;
	int16_t                     noise;
	int16_t                     snr;
	int16_t                     rssi;
	uint16_t                    beacon_interval;
	uint16_t                    capability;
	uint8_t                     bssid[6];
	uint8_t                     rate_count;
	uint8_t                     unused_0;
	uint32_t                    rates[15];
	uint8_t                     ssid_length;
	uint8_t                     ssid[32];
	uint8_t                     unused_1[3];
	uint32_t                    age_ms;
	uint8_t                     flags;
	uint8_t                     unused_2;
	uint16_t                    elements_length;
	uint8_t                     elements[1024];
};

struct sweet_a80211_assoc {
	uint32_t version;
	uint16_t mode;
	uint16_t auth_lower;
	uint16_t auth_upper;
	uint16_t unused_0;
	uint32_t ssid_length;
	uint8_t  ssid[32];
	uint8_t  bssid[6];
	uint8_t  unused_1[2];
	uint32_t key_version;
	uint32_t key_length;
	uint32_t key_cipher;
	uint16_t key_flags;
	uint16_t key_index;
	uint8_t  key[64];
	uint8_t  rest[0x250 - 0x88];
};

struct sweet_a80211_link_changed {
	uint8_t  down;
	uint8_t  unused_0[3];
	int32_t  rssi;
	uint16_t snr;
	uint16_t noise;
	uint8_t  unused_1[4];
	uint8_t  involuntary;
	uint8_t  unused_2[3];
	uint32_t reason;
	uint32_t subreason;
	uint8_t  unused_3[4];
};

struct sweet_a80211_power_changed {
	uint32_t version;
	uint32_t state;
};

struct sweet_a80211_ssid_changed {
	uint32_t version;
	uint32_t ssid_length;
	uint8_t  ssid[32];
};

struct sweet_a80211_bssid_changed {
	uint32_t version;
	uint8_t  bssid[6];
	uint8_t  unused[10];
};

struct sweet_a80211_rssi_bounds {
	uint32_t version;
	int32_t  rssi_min;
	int32_t  rssi_max;
	int32_t  rssi_threshold;
};

_Static_assert(sizeof(struct sweet_a80211_power_changed) == 8, "power_changed ABI");
_Static_assert(sizeof(struct sweet_a80211_ssid_changed) == 40, "ssid_changed ABI");
_Static_assert(sizeof(struct sweet_a80211_bssid_changed) == 20, "bssid_changed ABI");
_Static_assert(sizeof(struct sweet_a80211_rssi_bounds) == 16, "rssi_bounds ABI");

_Static_assert(sizeof(struct sweet_a80211_req) == 40, "apple80211req size");
_Static_assert(sizeof(struct sweet_a80211_assoc) == 592 &&
    offsetof(struct sweet_a80211_assoc, key) == 0x48, "apple80211_assoc ABI");
_Static_assert(sizeof(struct sweet_a80211_link_changed) == 32 &&
    offsetof(struct sweet_a80211_link_changed, reason) == 0x14, "apple80211_link_changed ABI");
_Static_assert(sizeof(struct sweet_a80211_channels) == 4824, "apple80211_channels ABI");
_Static_assert(sizeof(struct sweet_a80211_channels_info) == 10016 &&
    offsetof(struct sweet_a80211_channels_info, number) == 0x32e &&
    offsetof(struct sweet_a80211_channels_info, flags) == 0x12d0, "apple80211_channels_info ABI");
_Static_assert(sizeof(struct sweet_a80211_scan_request) == 5456 &&
    offsetof(struct sweet_a80211_scan_request, channels) == 0x48 &&
    offsetof(struct sweet_a80211_scan_request, flags) == 0x1308 &&
    offsetof(struct sweet_a80211_scan_request, names) == 0x1318, "apple80211_scan_request ABI");
_Static_assert(sizeof(struct sweet_a80211_scan_result) == 1164 &&
    offsetof(struct sweet_a80211_scan_result, ssid_length) == 0x60 &&
    offsetof(struct sweet_a80211_scan_result, age_ms) == 0x84 &&
    offsetof(struct sweet_a80211_scan_result, elements) == 0x8c, "apple80211_scan_result ABI");

/* ---- Pure ABI Helpers (shared with host test suite) ---- */

#if !defined(SWEET_APPLE80211_HOST_TEST)
#define A80211_TESTABLE static
#else
#define A80211_TESTABLE
#endif

A80211_TESTABLE uint32_t
sweet_a80211_channel_number(uint16_t freqMhz)
{
	if (freqMhz == 2484u) return 14u;
	if (freqMhz >= 2412u && freqMhz <= 2472u) return (uint32_t)((freqMhz - 2407u) / 5u);
	if (freqMhz >= 5180u && freqMhz <= 5885u) return (uint32_t)((freqMhz - 5000u) / 5u);
	return 0u;
}

A80211_TESTABLE uint16_t
sweet_a80211_channel_freq(const struct sweet_a80211_channel *ch)
{
	if (!ch || ch->channel == 0u || ch->channel > 196u || (ch->flags & SWEET_A80211_CH_6GHZ) != 0u) {
		return 0u;
	}
	bool is2g = (ch->flags & SWEET_A80211_CH_2GHZ) != 0u ? true
	          : (ch->flags & SWEET_A80211_CH_5GHZ) != 0u ? false
	          : (ch->channel <= 14u);
	if (is2g) {
		if (ch->channel > 14u) return 0u;
		return (ch->channel == 14u) ? 2484u : (uint16_t)(2407u + 5u * ch->channel);
	}
	if (ch->channel < 36u) return 0u;
	return (uint16_t)(5000u + 5u * ch->channel);
}

A80211_TESTABLE void
sweet_a80211_fill_channel(struct sweet_a80211_channel *out, uint16_t freqMhz, uint16_t flags)
{
	out->version = 1u;
	out->channel = sweet_a80211_channel_number(freqMhz);
	out->flags   = SWEET_A80211_CH_20MHZ |
	    ((freqMhz < 4000u) ? SWEET_A80211_CH_2GHZ : SWEET_A80211_CH_5GHZ) |
	    (((flags & kSweetWifiChanFlagPassive) != 0u) ? 0u : SWEET_A80211_CH_ACTIVE) |
	    (((flags & kSweetWifiChanFlagRadar) != 0u) ? SWEET_A80211_CH_DFS : 0u);
}

A80211_TESTABLE void
sweet_a80211_fill_card_caps(uint8_t bits13[13])
{
	memset(bits13, 0, 13u);
	/* iOS 16 IO80211 CARD_CAPABILITIES: 13 raw bytes (no leading version word).
	 * Bits {2,3,6,9,10,14,17,19} = WPA2, AES, AES-CCMP, WME, PM, ShortSlot, ShortPreamble, SGI20;
	 * Bit 75 (byte 9 bit 3) = WPA3-SAE + 802.11w PMF (W7c Dragonfly P-256). */
	static const uint8_t kCaps[] = { 2u, 3u, 6u, 9u, 10u, 14u, 17u, 19u, 75u };
	for (uint32_t i = 0u; i < (uint32_t)sizeof(kCaps); ++i) {
		bits13[kCaps[i] / 8u] |= (uint8_t)(1u << (kCaps[i] % 8u));
	}
}

A80211_TESTABLE void
sweet_a80211_fill_scan_result(const SweetWifiBss *bss, uint16_t callerRoom,
    struct sweet_a80211_scan_result *out)
{
	memset(out, 0, sizeof(*out));
	if (!bss) return;
	uint16_t room = (callerRoom < (uint16_t)sizeof(out->elements)) ? callerRoom : (uint16_t)sizeof(out->elements);
	out->version = 1u;
	sweet_a80211_fill_channel(&out->channel, bss->freqMhz, 0u);
	out->noise_known     = 1u;
	out->noise           = -95;
	out->rssi            = bss->rssiDbm;
	out->snr             = (int16_t)((bss->rssiDbm > -95) ? (bss->rssiDbm + 95) : 0);
	out->beacon_interval = bss->beaconInterval ? bss->beaconInterval : 100u;
	out->capability      = bss->capInfo;
	memcpy(out->bssid, bss->bssid, 6u);
	uint8_t slen = (bss->ssidLen <= 32u) ? bss->ssidLen : 32u;
	out->ssid_length = slen;
	if (slen > 0u) memcpy(out->ssid, bss->ssidRaw, slen);
	out->age_ms = bss->ageMs;
	out->flags  = ((bss->flags & kSweetWifiBssFlagProbeResp) != 0u) ? 0x01u : 0x00u;
	uint16_t ielen = (bss->ieLen <= (uint16_t)sizeof(bss->ies) && bss->ieLen <= room) ? bss->ieLen : 0u;
	out->elements_length = ielen;
	if (ielen > 0u) memcpy(out->elements, bss->ies, ielen);

	/* Extract supported rates (Mbit/s) from IE 1 (Supported Rates) and IE 50 (Extended Rates). */
	for (uint32_t pos = 0u; pos + 2u <= bss->ieLen && pos + 2u + bss->ies[pos + 1u] <= bss->ieLen;
	     pos += 2u + bss->ies[pos + 1u]) {
		uint8_t id = bss->ies[pos];
		uint8_t el = bss->ies[pos + 1u];
		if (id != 1u && id != 50u) continue;
		for (uint8_t i = 0u; i < el && out->rate_count < 15u; ++i) {
			uint32_t mbps = (uint32_t)(bss->ies[pos + 2u + i] & 0x7fu) / 2u;
			if (mbps > 0u && mbps <= 54u) {
				out->rates[out->rate_count++] = mbps;
			}
		}
	}
}

A80211_TESTABLE int
sweet_a80211_parse_assoc_req(const struct sweet_a80211_assoc *asked, SweetWifiJoinReq *out)
{
	if (!asked || !out) return EINVAL;
	memset(out, 0, sizeof(*out));
	if (asked->ssid_length == 0u || asked->ssid_length > 32u) return EINVAL;
	out->ssidLen = (uint8_t)asked->ssid_length;
	memcpy(out->ssid, asked->ssid, out->ssidLen);
	uint8_t bOr = 0u;
	for (uint32_t i = 0u; i < 6u; ++i) bOr |= asked->bssid[i];
	if (bOr != 0u) {
		memcpy(out->bssid, asked->bssid, 6u);
		out->hasBssid = true;
	}
	if (asked->key_length == 0u) {
		out->security = kSweetWifiSecOpen;
		return 0;
	}
	if (asked->key_cipher == SWEET_A80211_CIPHER_PASSPHRASE &&
	    asked->key_length >= 8u && asked->key_length <= 63u) {
		bool isSae = ((asked->auth_upper & SWEET_A80211_AUTH_WPA3_SAE) != 0u);
		out->security      = isSae ? kSweetWifiSecWpa3Sae : kSweetWifiSecWpa2;
		out->useSha256Akm  = isSae;
		out->passphraseLen = (uint8_t)asked->key_length;
		memcpy(out->passphrase, asked->key, asked->key_length);
		return 0;
	}
	if (asked->key_cipher == SWEET_A80211_CIPHER_PMK && asked->key_length == 32u) {
		if ((asked->auth_upper & SWEET_A80211_AUTH_WPA3_SAE) != 0u &&
		    (asked->auth_upper & 0x08u /* WPA2_PSK */) == 0u) {
			return EINVAL;
		}
		out->security = kSweetWifiSecWpa2;
		out->hasPmk   = true;
		memcpy(out->pmk, asked->key, 32u);
		return 0;
	}
	return EINVAL;
}

A80211_TESTABLE int
sweet_a80211_parse_scan_req(const struct sweet_a80211_scan_request *asked,
    uint16_t freqsOut[64], uint32_t *freqCountOut, bool *passiveOut)
{
	if (!asked || !freqsOut || !freqCountOut || !passiveOut) return EINVAL;
	*freqCountOut = 0u;
	*passiveOut   = (asked->scan_type == 2u);
	if (asked->channel_count == 0u || asked->channel_count > 64u) {
		/* >64 or 0 channels means scan all radio channels. */
		return 0;
	}
	uint32_t n = 0u;
	for (uint32_t i = 0u; i < asked->channel_count && i < 400u; ++i) {
		uint16_t f = sweet_a80211_channel_freq(&asked->channels[i]);
		if (f != 0u && n < 64u) {
			freqsOut[n++] = f;
		}
	}
	if (n == 0u) return EINVAL; /* None of requested channels supported (e.g. 6GHz-only) */
	*freqCountOut = n;
	return 0;
}

#define SWEET_A80211_MAX_FILTER_SSIDS 10u

struct sweet_a80211_scan_filter {
	uint32_t ssidCount;
	uint8_t  ssidLens[SWEET_A80211_MAX_FILTER_SSIDS];
	uint8_t  ssids[SWEET_A80211_MAX_FILTER_SSIDS][32];
	bool     hasBssid;
	uint8_t  bssid[6];
};

A80211_TESTABLE void
sweet_a80211_filter_add_ssid(struct sweet_a80211_scan_filter *out, const uint8_t *ssid, uint32_t len)
{
	if (!out || !ssid || len == 0u || len > 32u) return;
	for (uint32_t i = 0u; i < out->ssidCount; ++i) {
		if (out->ssidLens[i] == (uint8_t)len && memcmp(out->ssids[i], ssid, len) == 0) {
			return;
		}
	}
	if (out->ssidCount < SWEET_A80211_MAX_FILTER_SSIDS) {
		uint32_t slot = out->ssidCount++;
		out->ssidLens[slot] = (uint8_t)len;
		memcpy(out->ssids[slot], ssid, len);
	}
}

A80211_TESTABLE void
sweet_a80211_extract_scan_filter(const struct sweet_a80211_scan_request *asked,
    struct sweet_a80211_scan_filter *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!asked) return;
	uint8_t bOr = 0u, bAnd = 0xffu;
	for (uint32_t i = 0u; i < 6u; ++i) {
		bOr  |= asked->bssid[i];
		bAnd &= asked->bssid[i];
	}
	/* Ignore both all-zero and broadcast ff:ff:ff:ff:ff:ff wildcard BSSIDs. */
	if (bOr != 0u && bAnd != 0xffu) {
		out->hasBssid = true;
		memcpy(out->bssid, asked->bssid, 6u);
	}
	if (asked->ssid_length > 0u && asked->ssid_length <= 32u) {
		sweet_a80211_filter_add_ssid(out, asked->ssid, asked->ssid_length);
	}
	/* Also extract iOS multi-SSID scan list names[i][56] ({len, ssid[32]} or {ver=1, len, ssid[32]}). */
	uint32_t ncnt = (asked->name_count <= SWEET_A80211_MAX_FILTER_SSIDS)
	    ? asked->name_count : SWEET_A80211_MAX_FILTER_SSIDS;
	for (uint32_t i = 0u; i < ncnt; ++i) {
		const uint8_t *e = asked->names[i];
		uint32_t w0 = (uint32_t)e[0] | ((uint32_t)e[1] << 8) | ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
		uint32_t w1 = (uint32_t)e[4] | ((uint32_t)e[5] << 8) | ((uint32_t)e[6] << 16) | ((uint32_t)e[7] << 24);
		if (w0 == 1u && w1 > 0u && w1 <= 32u && e[8] != 0u) {
			sweet_a80211_filter_add_ssid(out, e + 8u, w1);
		} else if (w0 > 0u && w0 <= 32u && e[4] != 0u) {
			sweet_a80211_filter_add_ssid(out, e + 4u, w0);
		}
	}
}

A80211_TESTABLE bool
sweet_a80211_bss_matches_filter(const SweetWifiBss *bss, const struct sweet_a80211_scan_filter *filter)
{
	if (!bss) return false;
	if (!filter) return true;
	if (filter->hasBssid && memcmp(bss->bssid, filter->bssid, 6u) != 0) {
		return false;
	}
	if (filter->ssidCount == 0u) {
		if (!filter->hasBssid && (bss->flags & kSweetWifiBssFlagHiddenBeacon) != 0u) {
			return false;
		}
		return true;
	}
	for (uint32_t i = 0u; i < filter->ssidCount; ++i) {
		if (bss->ssidLen == filter->ssidLens[i] &&
		    memcmp(bss->ssidRaw, filter->ssids[i], bss->ssidLen) == 0) {
			return true;
		}
	}
	return false;
}

A80211_TESTABLE uint32_t
sweet_a80211_extract_scan_ssid(const struct sweet_a80211_scan_request *asked, uint8_t ssidOut[32])
{
	if (!asked || !ssidOut) return 0u;
	memset(ssidOut, 0, 32u);
	struct sweet_a80211_scan_filter f;
	sweet_a80211_extract_scan_filter(asked, &f);
	if (f.ssidCount == 0u) return 0u;
	memcpy(ssidOut, f.ssids[0], f.ssidLens[0]);
	return (uint32_t)f.ssidLens[0];
}

A80211_TESTABLE uint32_t
sweet_a80211_map_join_result(int err)
{
	if (err == 0) return 1u;          /* APPLE80211_RESULT_SUCCESS */
	if (err == 80 /* EAUTH */) return 21u; /* Invalid PMK / wrong passphrase */
	if (err == 60 /* ETIMEDOUT */) return 9u; /* Timeout */
	return 2u;                        /* Generic failure */
}

A80211_TESTABLE uint32_t
sweet_a80211_map_sta_state(uint8_t driverState)
{
	/* APPLE80211_S_INIT=0, _SCAN=1, _AUTH=2, _ASSOC=3, _RUN=4 */
	switch (driverState) {
	case 1u: return 1u;
	case 2u: return 2u;
	case 3u: return 3u;
	case 4u: return 3u; /* 4-way handshake -> ASSOC until RUN */
	case 5u: return 4u; /* RUN */
	default: return 0u;
	}
}

/* Pure-logic host-testable power GET/SET readiness evaluation.
 * radioState: 0=booting, 1=ready, 2=unavailable. */
A80211_TESTABLE uint32_t
sweet_a80211_eval_power_get(bool staPowered, bool powerChanging, bool drvReady, int radioState)
{
	if (!staPowered) return 0u;
	return (drvReady || powerChanging || radioState == 1) ? 1u : 0u;
}

A80211_TESTABLE int
sweet_a80211_eval_power_set(bool want, int radioState)
{
	if (want && radioState == 2) return 16 /* EBUSY */;
	return 0;
}

A80211_TESTABLE bool
sweet_a80211_eval_radio_ready(bool userOff)
{
	return !userOff;
}

#if !defined(SWEET_APPLE80211_HOST_TEST)

/* ---- Kernel Runtime: KEV_IEEE80211_CLASS Events & Event-Driven Station Worker ---- */

static void
a80211_zero_mem(volatile uint8_t *p, size_t n)
{
	while (n-- > 0u) *p++ = 0u;
}

static const char kSweetWifiIfName[16] = "en0";

static LCK_GRP_DECLARE(g_a80211_lck_grp, "sweet-apple80211");
static LCK_MTX_DECLARE(g_a80211_lock, &g_a80211_lck_grp);

#define kStaWorkPower (1u << 0)
#define kStaWorkLeave (1u << 1)
#define kStaWorkJoin  (1u << 2)
#define kStaWorkScan       (1u << 3)
#define kStaWorkStop       (1u << 4)
#define kStaWorkScanCached (1u << 5)

#define kA80211CursorSlots 8u
static struct {
	int      pid;
	uint32_t next;
} g_a80211_cursors[kA80211CursorSlots];
static uint32_t g_a80211_cursor_rr   = 0u;
static uint32_t g_a80211_join_result = 0u;
static bool     g_sta_powered        = true;
static bool     g_sta_want_power     = true;
static bool     g_sta_user_off       = false;
static bool     g_sta_power_changing = false;
static bool     g_sta_started        = false;
static uint32_t g_sta_work_mask      = 0u;
static uint32_t g_sta_work_chan      = 0u;
static uint32_t g_sta_ready_chan     = 0u;
static uint16_t g_sta_scan_freqs[64];
static uint32_t g_sta_scan_count     = 0u;
static bool     g_sta_scan_passive   = false;
static bool     g_sta_scan_in_flight = false;
static uint8_t  g_sta_scan_ssid[32];
static uint32_t g_sta_scan_ssid_len  = 0u;
static struct sweet_a80211_scan_filter g_sta_scan_filter;
static struct sweet_a80211_scan_filter g_sta_active_scan_filter;
static struct sweet_a80211_scan_filter g_a80211_read_filter;
static uint8_t  g_last_dir_ssid[32];
static uint32_t g_last_dir_ssid_len  = 0u;
static uint32_t g_last_dir_hit_logs  = 0u;
static SweetWifiJoinReq g_sta_join_req;
static uint32_t g_a80211_get_log_cnt   = 0u;
static uint32_t g_a80211_set_log_cnt   = 0u;
static uint32_t g_a80211_rssi_log_left = 0u;

static uint32_t *
a80211_cursor_locked(int pid)
{
	for (uint32_t i = 0u; i < kA80211CursorSlots; ++i) {
		if (g_a80211_cursors[i].pid == pid) return &g_a80211_cursors[i].next;
	}
	for (uint32_t i = 0u; i < kA80211CursorSlots; ++i) {
		if (g_a80211_cursors[i].pid == 0) {
			g_a80211_cursors[i].pid  = pid;
			g_a80211_cursors[i].next = 0u;
			return &g_a80211_cursors[i].next;
		}
	}
	uint32_t slot = (g_a80211_cursor_rr++) % kA80211CursorSlots;
	g_a80211_cursors[slot].pid  = pid;
	g_a80211_cursors[slot].next = 0u;
	return &g_a80211_cursors[slot].next;
}

static void
a80211_reset_all_cursors_locked(void)
{
	for (uint32_t i = 0u; i < kA80211CursorSlots; ++i) {
		g_a80211_cursors[i].next = 0u;
	}
}

static void
a80211_post_event(uint32_t code, const void *data, uint32_t length)
{
	struct kev_msg msg;
	memset(&msg, 0, sizeof(msg));
	msg.vendor_code  = KEV_VENDOR_APPLE;
	msg.kev_class    = KEV_IEEE80211_CLASS;
	msg.kev_subclass = 1;
	msg.event_code   = code;

	char ifname[16];
	memcpy(ifname, kSweetWifiIfName, sizeof(ifname));
	msg.dv[0].data_length = sizeof(ifname);
	msg.dv[0].data_ptr    = ifname;
	if (data && length > 0u) {
		msg.dv[1].data_length = length;
		msg.dv[1].data_ptr    = __DECONST(void *, data);
	}
	kev_post_msg(&msg);
}

static void
a80211_post_rssi(int16_t rssi)
{
	if (rssi >= 0 || rssi < -127) {
		return;
	}
	/* iOS 16 APPLE80211_M_RSSI_CHANGED (39) LQM payload (0xb4 = 180 bytes):
	 * IO80211 __dispatchlqmChangedEvent feeds wifid -> SpringBoard status bar bars. */
	uint8_t lqm[0xb4];
	memset(lqm, 0, sizeof(lqm));
	int32_t all = (int32_t)rssi;
	int16_t noise = -95;
	int16_t snr = (int16_t)((rssi > noise) ? (rssi - noise) : 0);
	lqm[0x00] = 1u;
	memcpy(lqm + 0x04, &all, sizeof(all));
	lqm[0x08] = 1u;
	lqm[0x09] = (uint8_t)(int8_t)rssi;
	lqm[0x0a] = (uint8_t)(int8_t)rssi;
	lqm[0x0b] = 1u;
	memcpy(lqm + 0x0c, &snr, sizeof(snr));
	lqm[0x0e] = 1u;
	memcpy(lqm + 0x10, &noise, sizeof(noise));
	a80211_post_event(kSweetA80211EvRssiChanged, lqm, (uint32_t)sizeof(lqm));
}

void
sweet_apple80211_on_radio_ready(void)
{
	lck_mtx_lock(&g_a80211_lock);
	bool restore = sweet_a80211_eval_radio_ready(g_sta_user_off);
	if (restore) {
		g_sta_powered    = true;
		g_sta_want_power = true;
	}
	thread_wakeup(&g_sta_ready_chan);
	lck_mtx_unlock(&g_a80211_lock);
	if (restore) {
		struct sweet_a80211_power_changed pc = { 1u, 1u };
		a80211_post_event(kSweetA80211EvPowerChanged, &pc, (uint32_t)sizeof(pc));
	}
	SWEET_LOG_INFO("SWEET WIFI: planID=W7b phase=radio-ready restore=%u\n", restore ? 1u : 0u);
}

void
sweet_apple80211_on_radio_failed(void)
{
	lck_mtx_lock(&g_a80211_lock);
	thread_wakeup(&g_sta_ready_chan);
	lck_mtx_unlock(&g_a80211_lock);
}

void
sweet_apple80211_on_driver_event(uint8_t evType, int32_t statusOrReason)
{
	if (evType == kSweetWifiLinkEvRssiChanged) {
		a80211_post_rssi((int16_t)statusOrReason);
		return;
	}
	SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=a80211-ev ev=%u st=%d\n",
	    (unsigned)evType, (int)statusOrReason);
	if (evType == kSweetWifiLinkEvScanDone) {
		lck_mtx_lock(&g_a80211_lock);
		/* Suppress stale SCAN_DONE only when a newer SCAN_REQ is already queued behind this scan
		 * (e.g. hidden-SSID directed scan preempting a background scan) or radio is powered off. */
		bool superseded = ((g_sta_work_mask & kStaWorkScan) != 0u) || !g_sta_powered;
		if (!superseded) {
			/* Commit the completed scan's directed SSID/BSSID filter so GET 11 (SCAN_RESULT)
			 * returns ONLY matching BSSes on directed scans (iOS WiFiKit "Other Network" requires
			 * [scanResults count] == 1; returning unrelated APs triggers "Network Not Found"). */
			g_a80211_read_filter = g_sta_active_scan_filter;
			a80211_reset_all_cursors_locked();
		}
		lck_mtx_unlock(&g_a80211_lock);
		if (superseded) {
			SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=a80211-scan-suppressed st=%d\n",
			    (int)statusOrReason);
			return;
		}
		a80211_post_event(kSweetA80211EvScanDone, NULL, 0u);
	} else if (evType == kSweetWifiLinkEvAssocDone) {
		lck_mtx_lock(&g_a80211_lock);
		g_a80211_join_result = sweet_a80211_map_join_result((int)statusOrReason);
		lck_mtx_unlock(&g_a80211_lock);
		a80211_post_event(kSweetA80211EvAssocDone, NULL, 0u);
	} else if (evType == kSweetWifiLinkEvLinkUp || evType == kSweetWifiLinkEvLinkDown) {
		struct sweet_a80211_link_changed lc;
		struct sweet_a80211_ssid_changed sc;
		struct sweet_a80211_bssid_changed bc;
		memset(&lc, 0, sizeof(lc));
		memset(&sc, 0, sizeof(sc));
		memset(&bc, 0, sizeof(bc));
		sc.version = 1u;
		bc.version = 1u;
		bool isUp = (evType == kSweetWifiLinkEvLinkUp);
		lc.down        = isUp ? 0u : 1u;
		lc.involuntary = (!isUp && statusOrReason != 0) ? 1u : 0u;
		lc.reason      = (!isUp && statusOrReason != 0) ? (uint32_t)statusOrReason : 0u;
		if (isUp) {
			SweetWifiBss *bss = (SweetWifiBss *)kalloc_data(sizeof(*bss), Z_WAITOK | Z_ZERO);
			if (bss) {
				if (sweet_wcn3990_copy_joined(bss)) {
					lc.rssi  = (int32_t)bss->rssiDbm;
					lc.noise = (uint16_t)(int16_t)-95;
					lc.snr   = (uint16_t)((bss->rssiDbm > -95) ? (bss->rssiDbm + 95) : 0);
					uint32_t sl = (bss->ssidLen <= 32u) ? bss->ssidLen : 32u;
					sc.ssid_length = sl;
					if (sl > 0u) memcpy(sc.ssid, bss->ssidRaw, sl);
					memcpy(bc.bssid, bss->bssid, 6u);
				}
				kfree_data(bss, sizeof(*bss));
			}
			__atomic_store_n(&g_a80211_rssi_log_left, 8u, __ATOMIC_RELAXED);
			SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=a80211-link-up rssi=%d snr=%u slen=%u\n",
			    (int)lc.rssi, (unsigned)lc.snr, (unsigned)sc.ssid_length);
		}
		a80211_post_event(kSweetA80211EvSsidChanged, &sc, (uint32_t)sizeof(sc));
		a80211_post_event(kSweetA80211EvBssidChanged, &bc, (uint32_t)sizeof(bc));
		a80211_post_event(kSweetA80211EvLinkChanged, &lc, (uint32_t)sizeof(lc));
		if (isUp && lc.rssi < 0) {
			a80211_post_rssi((int16_t)lc.rssi);
		}
	} else if (evType == kSweetWifiLinkEvPowerChanged) {
		lck_mtx_lock(&g_a80211_lock);
		bool pwr = g_sta_powered;
		bool skip = (!pwr && statusOrReason != 0);
		lck_mtx_unlock(&g_a80211_lock);
		if (!skip) {
			struct sweet_a80211_power_changed pc = { 1u, pwr ? 1u : 0u };
			a80211_post_event(kSweetA80211EvPowerChanged, &pc, (uint32_t)sizeof(pc));
		}
	}
}

/* Single event-driven station worker thread: sleeps on g_sta_work_chan with ZERO polling/sleep! */
static void
sweet_wifi_sta_worker(void *arg, __unused wait_result_t wr)
{
	(void)arg;
	for (;;) {
		lck_mtx_lock(&g_a80211_lock);
		while (g_sta_work_mask == 0u) {
			lck_mtx_sleep(&g_a80211_lock, LCK_SLEEP_DEFAULT, &g_sta_work_chan, THREAD_UNINT);
		}
		uint32_t work = g_sta_work_mask;
		if ((work & kStaWorkStop) != 0u) {
			g_sta_work_mask = 0u;
			g_sta_started   = false;
			lck_mtx_unlock(&g_a80211_lock);
			thread_terminate(current_thread());
			return;
		}
		if ((work & kStaWorkPower) != 0u) {
			bool want = g_sta_want_power;
			g_sta_work_mask &= ~kStaWorkPower;
			g_sta_power_changing = true;
			if (!want) {
				g_sta_work_mask &= ~(kStaWorkJoin | kStaWorkScan | kStaWorkScanCached);
				memset(&g_a80211_read_filter, 0, sizeof(g_a80211_read_filter));
			}
			g_sta_powered = want;
			if (want && sweet_wcn3990_power_state() == 0) {
				/* Event-driven condvar wait (zero polling) until ICNSS finishes boot or fails. */
				uint64_t dl = 0ULL;
				clock_interval_to_deadline(8000u, NSEC_PER_MSEC, &dl);
				while (sweet_wcn3990_power_state() == 0 && (g_sta_work_mask & kStaWorkStop) == 0u && g_sta_want_power) {
					wait_result_t wr = lck_mtx_sleep_deadline(&g_a80211_lock, LCK_SLEEP_DEFAULT,
					    &g_sta_ready_chan, THREAD_UNINT, dl);
					if (wr == THREAD_TIMED_OUT) break;
				}
				want = g_sta_want_power;
			}
			lck_mtx_unlock(&g_a80211_lock);
			int prc = sweet_wcn3990_set_radio_power(want);
			lck_mtx_lock(&g_a80211_lock);
			g_sta_power_changing = false;
			if (want && prc != 0) {
				g_sta_powered    = false;
				g_sta_want_power = false;
				want             = false;
			}
			lck_mtx_unlock(&g_a80211_lock);
			struct sweet_a80211_power_changed pc = { 1u, want ? 1u : 0u };
			a80211_post_event(kSweetA80211EvPowerChanged, &pc, (uint32_t)sizeof(pc));
			continue;
		}
		if ((work & kStaWorkLeave) != 0u) {
			g_sta_work_mask &= ~kStaWorkLeave;
			lck_mtx_unlock(&g_a80211_lock);
			(void)sweet_wcn3990_do_leave();
			continue;
		}
		if ((work & kStaWorkJoin) != 0u) {
			SweetWifiJoinReq req = g_sta_join_req;
			a80211_zero_mem((volatile uint8_t *)&g_sta_join_req, sizeof(g_sta_join_req));
			g_sta_work_mask &= ~kStaWorkJoin;
			bool powered = g_sta_powered;
			lck_mtx_unlock(&g_a80211_lock);
			if (!powered) {
				lck_mtx_lock(&g_a80211_lock);
				g_a80211_join_result = 2u;
				lck_mtx_unlock(&g_a80211_lock);
				a80211_post_event(kSweetA80211EvAssocDone, NULL, 0u);
			} else if (sweet_wcn3990_do_join(&req) == -1) {
				/* Driver was inactive (e.g. during recovery): never leave wifid hanging for ASSOC_DONE! */
				lck_mtx_lock(&g_a80211_lock);
				g_a80211_join_result = 2u;
				lck_mtx_unlock(&g_a80211_lock);
				a80211_post_event(kSweetA80211EvAssocDone, NULL, 0u);
			}
			a80211_zero_mem((volatile uint8_t *)&req, sizeof(req));
			continue;
		}
		if ((work & kStaWorkScanCached) != 0u) {
			g_sta_work_mask &= ~kStaWorkScanCached;
			a80211_reset_all_cursors_locked();
			bool powered = g_sta_powered;
			lck_mtx_unlock(&g_a80211_lock);
			if (powered) {
				/* iOS 16.7.16 wifid still awaits KEV_IEEE80211_SCAN_COMPLETE even on scan_type==3! */
				a80211_post_event(kSweetA80211EvScanDone, NULL, 0u);
			}
			continue;
		}
		if ((work & kStaWorkScan) != 0u) {
			uint16_t freqs[64];
			uint8_t  scanSsid[32];
			uint32_t cnt = g_sta_scan_count;
			bool passive = g_sta_scan_passive;
			uint32_t ssidLen = g_sta_scan_ssid_len;
			if (cnt > 64u) cnt = 64u;
			if (cnt > 0u) memcpy(freqs, g_sta_scan_freqs, cnt * sizeof(uint16_t));
			if (ssidLen > 32u) ssidLen = 32u;
			if (ssidLen > 0u) memcpy(scanSsid, g_sta_scan_ssid, ssidLen);
			g_sta_active_scan_filter = g_sta_scan_filter;
			g_sta_work_mask &= ~kStaWorkScan;
			bool powered = g_sta_powered;
			if (powered) g_sta_scan_in_flight = true;
			lck_mtx_unlock(&g_a80211_lock);
			if (powered) {
				(void)sweet_wcn3990_do_scan(cnt > 0u ? freqs : NULL, cnt,
				    ssidLen > 0u ? scanSsid : NULL, ssidLen, passive);
				lck_mtx_lock(&g_a80211_lock);
				g_sta_scan_in_flight = false;
				lck_mtx_unlock(&g_a80211_lock);
			} else {
				a80211_post_event(kSweetA80211EvScanDone, NULL, 0u);
			}
			continue;
		}
		lck_mtx_unlock(&g_a80211_lock);
	}
}

void
sweet_apple80211_init(void)
{
	lck_mtx_lock(&g_a80211_lock);
	if (g_sta_started) {
		lck_mtx_unlock(&g_a80211_lock);
		return;
	}
	g_sta_started   = true;
	g_sta_powered   = true;
	g_sta_want_power = true;
	g_sta_work_mask = 0u;
	lck_mtx_unlock(&g_a80211_lock);

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(sweet_wifi_sta_worker, NULL, &th) == KERN_SUCCESS && th != THREAD_NULL) {
		thread_set_thread_name(th, "sweet-wifi-sta");
		thread_deallocate(th);
		SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=a80211-init result=0 worker=sweet-wifi-sta\n");
	} else {
		lck_mtx_lock(&g_a80211_lock);
		g_sta_started = false;
		lck_mtx_unlock(&g_a80211_lock);
		SWEET_LOG_ERROR("SWEET WIFI: planID=W5 phase=a80211-init result=%d\n", ENOMEM);
	}
}

void
sweet_apple80211_shutdown(void)
{
	lck_mtx_lock(&g_a80211_lock);
	if (g_sta_started) {
		g_sta_work_mask |= kStaWorkStop;
		thread_wakeup(&g_sta_work_chan);
	}
	lck_mtx_unlock(&g_a80211_lock);
}

static int
a80211_give(const struct sweet_a80211_req *req, const void *data, size_t len)
{
	if (req->req_data == USER_ADDR_NULL) return 0;
	size_t n = (len < (size_t)req->req_len) ? len : (size_t)req->req_len;
	return copyout(data, req->req_data, n);
}

static int
a80211_give_bss(const struct sweet_a80211_req *req, const SweetWifiBss *bss, uint32_t idx)
{
	struct sweet_a80211_scan_result *res =
	    (struct sweet_a80211_scan_result *)kalloc_data(sizeof(*res), Z_WAITOK | Z_ZERO);
	if (!res) return ENOMEM;

	const uint32_t ieHdrOff = (uint32_t)offsetof(struct sweet_a80211_scan_result, elements);
	uint16_t callerRoom = (uint16_t)sizeof(res->elements);
	uint16_t inIeLen = 0u;
	if (req->req_len < sizeof(*res)) {
		callerRoom = (req->req_len > ieHdrOff) ? (uint16_t)(req->req_len - ieHdrOff) : 0u;
	}
	if (req->req_len >= ieHdrOff && req->req_data != USER_ADDR_NULL &&
	    copyin(req->req_data, res, ieHdrOff) == 0) {
		inIeLen = res->elements_length;
		/* Only clamp when caller explicitly provided a non-zero smaller IE buffer size!
		 * A zero-initialized scan_result struct has elements_length==0 and expects full IEs. */
		if (inIeLen > 0u && inIeLen < callerRoom) {
			callerRoom = inIeLen;
		}
	}
	sweet_a80211_fill_scan_result(bss, callerRoom, res);
	bool logHit = false;
	lck_mtx_lock(&g_a80211_lock);
	if (g_last_dir_ssid_len > 0u && bss->ssidLen == g_last_dir_ssid_len &&
	    memcmp(bss->ssidRaw, g_last_dir_ssid, g_last_dir_ssid_len) == 0 &&
	    g_last_dir_hit_logs < 6u) {
		g_last_dir_hit_logs++;
		logHit = true;
	}
	lck_mtx_unlock(&g_a80211_lock);
	if (logHit) {
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W5 phase=a80211-scan-hit idx=%u reqlen=%u in_ie=%u out_ie=%u cap=%#x ch=%u rssi=%d flags=%#x\n",
		    idx, (unsigned)req->req_len, (unsigned)inIeLen, (unsigned)res->elements_length,
		    (unsigned)res->capability, (unsigned)res->channel.channel, (int)res->rssi,
		    (unsigned)res->flags);
	}
	int err = a80211_give(req, res, sizeof(*res));
	kfree_data(res, sizeof(*res));
	return err;
}

static int
a80211_handle_get(struct sweet_a80211_req *req)
{
	switch (req->req_type) {
	case 43: /* DRIVER_VERSION */
	case 44: { /* HARDWARE_VERSION */
		char ver[256];
		memset(ver, 0, sizeof(ver));
		strlcpy(ver, "mh2lm: native IOQcomWcn3990 WCN3998 SNOC", sizeof(ver));
		return a80211_give(req, ver, sizeof(ver));
	}
	case 12: { /* CARD_CAPABILITIES */
		uint8_t bits[13];
		sweet_a80211_fill_card_caps(bits);
		return a80211_give(req, bits, sizeof(bits));
	}
	case 19: { /* POWER */
		struct { uint32_t version, radios, state[4]; } ans;
		memset(&ans, 0, sizeof(ans));
		ans.version = 1u;
		ans.radios  = 1u;
		lck_mtx_lock(&g_a80211_lock);
		bool stPwr = g_sta_powered;
		bool stChg = g_sta_power_changing;
		lck_mtx_unlock(&g_a80211_lock);
		ans.state[0] = sweet_a80211_eval_power_get(stPwr, stChg,
		    sweet_wcn3990_is_ready(), sweet_wcn3990_power_state());
		return a80211_give(req, &ans, sizeof(ans));
	}
	case 14: /* PHY_MODE */
		req->req_val = 0x10 /* 11N */ | 0x80 /* 11AC */ | 0x04 /* 11G */ | 0x02 /* 11A */;
		return 0;
	case 15: /* OP_MODE */
		req->req_val = 1; /* APPLE80211_M_STA */
		return 0;
	case 51: { /* COUNTRY_CODE */
		char cc[4] = { 'X', '0', 0, 0 };
		return a80211_give(req, cc, sizeof(cc));
	}
	case 13: /* STATE */
		req->req_val = (int32_t)sweet_a80211_map_sta_state(sweet_wcn3990_get_state());
		return 0;
	case 21: /* ASSOCIATE_RESULT */
		lck_mtx_lock(&g_a80211_lock);
		req->req_val = (int32_t)g_a80211_join_result;
		lck_mtx_unlock(&g_a80211_lock);
		return 0;
	case 27:  /* SUPPORTED_CHANNELS */
	case 254: { /* HW_SUPPORTED_CHANNELS */
		SweetWifiChan chs[64];
		uint32_t cnt = sweet_wcn3990_get_channels(chs, 64u);
		if (cnt == 0u) return ENXIO;
		struct sweet_a80211_channels *ans =
		    (struct sweet_a80211_channels *)kalloc_data(sizeof(*ans), Z_WAITOK | Z_ZERO);
		if (!ans) return ENOMEM;
		ans->version = 1u;
		ans->count   = cnt;
		for (uint32_t i = 0u; i < cnt; ++i) {
			sweet_a80211_fill_channel(&ans->channels[i], chs[i].freqMhz, chs[i].flags);
		}
		int err = a80211_give(req, ans, sizeof(*ans));
		kfree_data(ans, sizeof(*ans));
		return err;
	}
	case 207: { /* CHANNELS_INFO */
		SweetWifiChan chs[64];
		uint32_t cnt = sweet_wcn3990_get_channels(chs, 64u);
		if (cnt == 0u) return ENXIO;
		struct sweet_a80211_channels_info *ans =
		    (struct sweet_a80211_channels_info *)kalloc_data(sizeof(*ans), Z_WAITOK | Z_ZERO);
		if (!ans) return ENOMEM;
		ans->count = (uint16_t)cnt;
		for (uint32_t i = 0u; i < cnt; ++i) {
			struct sweet_a80211_channel ch;
			sweet_a80211_fill_channel(&ch, chs[i].freqMhz, chs[i].flags);
			ans->number[i]  = (uint8_t)ch.channel;
			ans->dfs[i]     = ((chs[i].flags & kSweetWifiChanFlagRadar) != 0u) ? 1u : 0u;
			ans->passive[i] = ((chs[i].flags & kSweetWifiChanFlagPassive) != 0u) ? 1u : 0u;
			ans->flags[i]   = ch.flags;
		}
		int err = a80211_give(req, ans, sizeof(*ans));
		kfree_data(ans, sizeof(*ans));
		return err;
	}
	case 106: { /* RSSI_BOUNDS (version=1, min=-100, max=-10, autojoin_threshold=-85) */
		struct sweet_a80211_rssi_bounds rb = { 1u, -100, -10, -85 };
		return a80211_give(req, &rb, sizeof(rb));
	}
	case 11: { /* SCAN_RESULT */
		SweetWifiBss *bss = (SweetWifiBss *)kalloc_data(sizeof(*bss), Z_WAITOK | Z_ZERO);
		if (!bss) return ENOMEM;
		int pid = proc_selfpid();
		struct sweet_a80211_scan_filter filter;
		lck_mtx_lock(&g_a80211_lock);
		filter = g_a80211_read_filter;
		lck_mtx_unlock(&g_a80211_lock);
		int err = EIO;
		for (;;) {
			lck_mtx_lock(&g_a80211_lock);
			uint32_t *cur = a80211_cursor_locked(pid);
			uint32_t idx = (*cur)++;
			lck_mtx_unlock(&g_a80211_lock);
			if (!sweet_wcn3990_copy_bss(idx, bss)) {
				err = EIO;
				break;
			}
			if (sweet_a80211_bss_matches_filter(bss, &filter)) {
				err = a80211_give_bss(req, bss, idx);
				break;
			}
		}
		kfree_data(bss, sizeof(*bss));
		return err;
	}
	default:
		break;
	}

	/* Remaining GET queries require an active association (RUN state). */
	if (sweet_wcn3990_get_state() != 5u /* kWcnStaRun */) {
		switch (req->req_type) {
		case 1: case 2: case 4: case 8: case 9: case 16: case 17: case 103:
			return ENXIO;
		default:
			return EOPNOTSUPP;
		}
	}

	SweetWifiBss *joined = (SweetWifiBss *)kalloc_data(sizeof(*joined), Z_WAITOK | Z_ZERO);
	if (!joined) return ENOMEM;
	if (!sweet_wcn3990_copy_joined(joined)) {
		kfree_data(joined, sizeof(*joined));
		return ENXIO;
	}

	int err = EOPNOTSUPP;
	switch (req->req_type) {
	case 1: /* SSID */
		err = a80211_give(req, joined->ssidRaw, joined->ssidLen);
		if (err == 0) req->req_len = joined->ssidLen;
		break;
	case 9: /* BSSID */
		err = a80211_give(req, joined->bssid, 6u);
		break;
	case 4: { /* CHANNEL */
		struct { uint32_t version; struct sweet_a80211_channel ch; } ans;
		memset(&ans, 0, sizeof(ans));
		ans.version = 1u;
		sweet_a80211_fill_channel(&ans.ch, joined->freqMhz, 0u);
		err = a80211_give(req, &ans, sizeof(ans));
		break;
	}
	case 8: /* RATE (Mbps) */
		req->req_val = joined->rateMbps ? (uint32_t)joined->rateMbps : 72u;
		err = 0;
		break;
	case 16: { /* RSSI */
		struct { uint32_t version, radios, unit; int32_t each[4], all, each_ext[4], all_ext; } ans;
		memset(&ans, 0, sizeof(ans));
		ans.version     = 1u;
		ans.radios      = 1u;
		ans.each[0]     = joined->rssiDbm;
		ans.all         = joined->rssiDbm;
		ans.each_ext[0] = joined->rssiDbm;
		ans.all_ext     = joined->rssiDbm;
		err = a80211_give(req, &ans, sizeof(ans));
		uint32_t rem = __atomic_load_n(&g_a80211_rssi_log_left, __ATOMIC_RELAXED);
		if (rem > 0u && __atomic_compare_exchange_n(&g_a80211_rssi_log_left, &rem, rem - 1u,
		    false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			char who[24];
			memset(who, 0, sizeof(who));
			proc_selfname(who, sizeof(who));
			SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=a80211-rssi rssi=%d len=%u err=%d proc=%s\n",
			    (int)joined->rssiDbm, (unsigned)req->req_len, err, who);
		}
		break;
	}
	case 17: { /* NOISE */
		struct { uint32_t version, radios, unit; int32_t each[4], all, each_ext[4], all_ext; } ans;
		memset(&ans, 0, sizeof(ans));
		ans.version     = 1u;
		ans.radios      = 1u;
		ans.each[0]     = -95;
		ans.all         = -95;
		ans.each_ext[0] = -95;
		ans.all_ext     = -95;
		err = a80211_give(req, &ans, sizeof(ans));
		break;
	}
	case 2: { /* AUTH_TYPE */
		struct { uint32_t version, lower, upper, extended; } ans;
		memset(&ans, 0, sizeof(ans));
		ans.version = 1u;
		ans.lower   = 1u; /* OPEN */
		ans.upper   = (joined->security == kSweetWifiSecOpen) ? 0u : 8u /* WPA2_PSK */;
		err = a80211_give(req, &ans, sizeof(ans));
		break;
	}
	case 103: /* CURRENT_NETWORK */
		err = a80211_give_bss(req, joined, 0u);
		break;
	default:
		err = EOPNOTSUPP;
		break;
	}
	kfree_data(joined, sizeof(*joined));
	return err;
}

static int
a80211_handle_set(const struct sweet_a80211_req *req)
{
	switch (req->req_type) {
	case 10:   /* SCAN_REQ */
	case 86: { /* SCAN_REQ_MULTIPLE */
		lck_mtx_lock(&g_a80211_lock);
		bool resuming = g_sta_want_power && (g_sta_power_changing || (g_sta_work_mask & kStaWorkPower) != 0u);
		lck_mtx_unlock(&g_a80211_lock);
		if (!sweet_wcn3990_is_ready() && !resuming) return EBUSY;
		uint16_t freqs[64];
		uint32_t fcnt = 0u;
		bool passive = false;
		bool isCached = false;
		uint8_t scanSsid[32];
		uint32_t scanSsidLen = 0u;
		struct sweet_a80211_scan_filter scanFilter;
		memset(&scanFilter, 0, sizeof(scanFilter));
		uint32_t rawScanType = 1u;
		uint64_t rawScanFlags = 0ULL;
		int err = 0;

		if (req->req_type == 10) {
			if (req->req_len != sizeof(struct sweet_a80211_scan_request)) return EINVAL;
			struct sweet_a80211_scan_request *asked =
			    (struct sweet_a80211_scan_request *)kalloc_data(sizeof(*asked), Z_WAITOK);
			if (!asked) return ENOMEM;
			err = copyin(req->req_data, asked, sizeof(*asked));
			if (err == 0) {
				rawScanType  = asked->scan_type;
				rawScanFlags = asked->flags;
				isCached = (asked->scan_type == 3u);
				err = sweet_a80211_parse_scan_req(asked, freqs, &fcnt, &passive);
				if (err == 0) {
					sweet_a80211_extract_scan_filter(asked, &scanFilter);
					if (scanFilter.ssidCount > 0u) {
						scanSsidLen = scanFilter.ssidLens[0];
						memcpy(scanSsid, scanFilter.ssids[0], scanSsidLen);
						passive = false;
					}
				}
			}
			kfree_data(asked, sizeof(*asked));
		} else {
			/* SCAN_REQ_MULTIPLE (86): 0x008 ssid_count, 0x00c 10x40B {ver,len,ssid[32]},
			 * 0x200 scan_type, 0x210 chan_count, 0x214 channels[]. */
			const uint32_t kMinLen = 0x214u;
			const uint32_t kMaxCopy = 0x214u + 64u * (uint32_t)sizeof(struct sweet_a80211_channel);
			if (req->req_len < kMinLen) return EINVAL;
			uint32_t toCopy = (req->req_len < kMaxCopy) ? req->req_len : kMaxCopy;
			uint8_t *raw = (uint8_t *)kalloc_data(kMaxCopy, Z_WAITOK | Z_ZERO);
			if (!raw) return ENOMEM;
			err = copyin(req->req_data, raw, toCopy);
			if (err == 0) {
				uint32_t scnt = 0u, stype = 1u, ccnt = 0u;
				memcpy(&scnt, raw + 0x008u, 4u);
				memcpy(&stype, raw + 0x200u, 4u);
				memcpy(&ccnt, raw + 0x210u, 4u);
				rawScanType = stype;
				isCached = (stype == 3u);
				passive  = (stype == 2u);
				for (uint32_t i = 0u; i < scnt && i < SWEET_A80211_MAX_FILTER_SSIDS; ++i) {
					const uint8_t *e = raw + 0x00cu + i * 40u;
					uint32_t sl = 0u;
					memcpy(&sl, e + 4u, 4u);
					if (sl > 0u && sl <= 32u) {
						sweet_a80211_filter_add_ssid(&scanFilter, e + 8u, sl);
					}
				}
				if (scanFilter.ssidCount > 0u) {
					scanSsidLen = scanFilter.ssidLens[0];
					memcpy(scanSsid, scanFilter.ssids[0], scanSsidLen);
					passive = false;
				}
				if (ccnt > 0u && ccnt <= 64u) {
					for (uint32_t i = 0u; i < ccnt &&
					     0x214u + (i + 1u) * (uint32_t)sizeof(struct sweet_a80211_channel) <= toCopy; ++i) {
						struct sweet_a80211_channel ch;
						memcpy(&ch, raw + 0x214u + i * sizeof(ch), sizeof(ch));
						uint16_t f = sweet_a80211_channel_freq(&ch);
						if (f != 0u && fcnt < 64u) freqs[fcnt++] = f;
					}
				}
			}
			kfree_data(raw, kMaxCopy);
		}
		if (err != 0) return err;

		int pid = proc_selfpid();
		if (isCached) {
			/* scan_type == 3 (CACHED): complete asynchronously on worker with no air scan,
			 * posting SCAN_DONE right after ioctl returns so iOS 16.7.16 wifid never stalls 30s! */
			lck_mtx_lock(&g_a80211_lock);
			if (!g_sta_powered) {
				lck_mtx_unlock(&g_a80211_lock);
				return ENETDOWN;
			}
			g_a80211_read_filter = scanFilter;
			*a80211_cursor_locked(pid) = 0u;
			g_sta_work_mask |= kStaWorkScanCached;
			thread_wakeup(&g_sta_work_chan);
			lck_mtx_unlock(&g_a80211_lock);
			return 0;
		}

		lck_mtx_lock(&g_a80211_lock);
		if (!g_sta_powered) {
			lck_mtx_unlock(&g_a80211_lock);
			return ENETDOWN;
		}
		*a80211_cursor_locked(pid) = 0u;
		g_sta_scan_count     = fcnt;
		g_sta_scan_passive   = passive;
		g_sta_scan_ssid_len  = scanSsidLen;
		g_sta_scan_filter    = scanFilter;
		if (scanSsidLen > 0u) {
			memcpy(g_sta_scan_ssid, scanSsid, scanSsidLen);
			memcpy(g_last_dir_ssid, scanSsid, scanSsidLen);
			g_last_dir_ssid_len = scanSsidLen;
			g_last_dir_hit_logs = 0u;
		}
		if (fcnt > 0u) memcpy(g_sta_scan_freqs, freqs, fcnt * sizeof(uint16_t));
		g_sta_work_mask |= kStaWorkScan;
		/* Only preempt an in-flight background scan when a directed hidden-SSID scan arrives! */
		bool needCancel = (scanSsidLen > 0u && g_sta_scan_in_flight);
		thread_wakeup(&g_sta_work_chan);
		lck_mtx_unlock(&g_a80211_lock);
		if (scanSsidLen > 0u) {
			SWEET_LOG_INFO(
			    "SWEET WIFI: planID=W5 phase=a80211-scan-dir req=%d type=%u chans=%u slen=%u scnt=%u bssid=%u flags=%#llx\n",
			    (int)req->req_type, (unsigned)rawScanType, (unsigned)fcnt,
			    (unsigned)scanSsidLen, (unsigned)scanFilter.ssidCount,
			    scanFilter.hasBssid ? 1u : 0u, (unsigned long long)rawScanFlags);
		}
		if (needCancel) {
			sweet_wcn3990_cancel_scan();
		}
		return 0;
	}
	case 19: { /* POWER */
		struct { uint32_t version, radios, state[4]; } asked;
		if (req->req_len < sizeof(asked)) return EINVAL;
		int err = copyin(req->req_data, &asked, sizeof(asked));
		if (err != 0) return err;
		bool want = (asked.state[0] != 0u);
		int gateErr = sweet_a80211_eval_power_set(want, sweet_wcn3990_power_state());
		if (gateErr != 0) {
			return gateErr;
		}
		lck_mtx_lock(&g_a80211_lock);
		/* Update g_sta_powered immediately so GET POWER never bounces during async worker latency! */
		g_sta_user_off       = !want;
		g_sta_want_power     = want;
		g_sta_powered        = want;
		g_sta_power_changing = true;
		if (!want) {
			g_sta_work_mask &= ~(kStaWorkJoin | kStaWorkScan | kStaWorkScanCached);
		}
		g_sta_work_mask |= kStaWorkPower;
		thread_wakeup(&g_sta_work_chan);
		lck_mtx_unlock(&g_a80211_lock);
		if (!want) {
			sweet_wcn3990_cancel_scan();
		}
		return 0;
	}
	case 20: { /* ASSOCIATE */
		if (req->req_len < offsetof(struct sweet_a80211_assoc, rest)) return EINVAL;
		lck_mtx_lock(&g_a80211_lock);
		bool resuming = g_sta_want_power && (g_sta_power_changing || (g_sta_work_mask & kStaWorkPower) != 0u);
		lck_mtx_unlock(&g_a80211_lock);
		if (!sweet_wcn3990_is_ready() && !resuming) return EBUSY;
		struct sweet_a80211_assoc *asked =
		    (struct sweet_a80211_assoc *)kalloc_data(sizeof(*asked), Z_WAITOK | Z_ZERO);
		if (!asked) return ENOMEM;
		int err = copyin(req->req_data, asked, offsetof(struct sweet_a80211_assoc, rest));
		uint16_t aLo = asked->auth_lower, aHi = asked->auth_upper;
		uint32_t kCipher = asked->key_cipher, kLen = asked->key_length, sLen = asked->ssid_length;
		SweetWifiJoinReq jreq;
		if (err == 0) {
			err = sweet_a80211_parse_assoc_req(asked, &jreq);
		}
		a80211_zero_mem((volatile uint8_t *)asked, sizeof(*asked));
		kfree_data(asked, sizeof(*asked));
		uint32_t kfp = 2166136261u;
		if (err == 0) {
			const uint8_t *kp = jreq.hasPmk ? jreq.pmk : jreq.passphrase;
			uint32_t kl = jreq.hasPmk ? 32u : (uint32_t)jreq.passphraseLen;
			for (uint32_t i = 0u; i < kl; ++i) {
				kfp = (kfp ^ (uint32_t)kp[i]) * 16777619u;
			}
			kfp = (kfp ^ (kfp >> 16)) & 0xffffu;
		} else {
			kfp = 0u;
		}
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W5 phase=a80211-assoc slen=%u bssid=%u auth=%#x/%#x cipher=%u klen=%u kfp=%#x err=%d\n",
		    (unsigned)sLen, (err == 0 && jreq.hasBssid) ? 1u : 0u,
		    (unsigned)aLo, (unsigned)aHi, (unsigned)kCipher, (unsigned)kLen, (unsigned)kfp, err);
		if (err != 0) {
			a80211_zero_mem((volatile uint8_t *)&jreq, sizeof(jreq));
			return err;
		}
		lck_mtx_lock(&g_a80211_lock);
		g_a80211_join_result = 0u;
		g_sta_join_req       = jreq;
		g_sta_work_mask     &= ~(kStaWorkLeave | kStaWorkScan);
		g_sta_work_mask     |= kStaWorkJoin;
		thread_wakeup(&g_sta_work_chan);
		lck_mtx_unlock(&g_a80211_lock);
		a80211_zero_mem((volatile uint8_t *)&jreq, sizeof(jreq));
		/* Abort any in-flight scan immediately so tapping a network never freezes Settings. */
		sweet_wcn3990_cancel_scan();
		return 0;
	}
	case 22: /* DISASSOCIATE */
	case 29: /* DEAUTH */
		lck_mtx_lock(&g_a80211_lock);
		g_sta_work_mask &= ~kStaWorkJoin;
		g_sta_work_mask |= kStaWorkLeave;
		thread_wakeup(&g_sta_work_chan);
		lck_mtx_unlock(&g_a80211_lock);
		sweet_wcn3990_cancel_scan();
		return 0;
	case 90: /* SCANCACHE_CLEAR: reset per-PID scan cursors & read filter without wiping live AP table */
		lck_mtx_lock(&g_a80211_lock);
		memset(&g_a80211_read_filter, 0, sizeof(g_a80211_read_filter));
		a80211_reset_all_cursors_locked();
		lck_mtx_unlock(&g_a80211_lock);
		return 0;
	case 382: /* ABORT_SCAN */
		sweet_wcn3990_cancel_scan();
		return 0;
	case 25: /* HOST_AP_MODE */
	case 51: /* COUNTRY_CODE */
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

int
sweet_apple80211_ioctl(unsigned long command, void *data)
{
	if (!data || (command != SWEET_SIOCGA80211 && command != SWEET_SIOCSA80211)) {
		return EOPNOTSUPP;
	}
	struct sweet_a80211_req *req = (struct sweet_a80211_req *)data;
	bool isSet = (command == SWEET_SIOCSA80211);
	int err = isSet ? a80211_handle_set(req) : a80211_handle_get(req);

	static uint32_t g_a80211_pwr_err_streak = 0u;
	bool pwrLog = false;
	if (isSet && req->req_type == 19) {
		if (err == 0) {
			__atomic_store_n(&g_a80211_pwr_err_streak, 0u, __ATOMIC_RELAXED);
			pwrLog = true;
		} else {
			uint32_t st = __atomic_add_fetch(&g_a80211_pwr_err_streak, 1u, __ATOMIC_RELAXED);
			pwrLog = (st <= 3u || (st % 100u) == 0u);
		}
	}
	bool alwaysLog = pwrLog || (isSet && req->req_type != 19 && (req->req_type == 20 || req->req_type == 22 ||
	    req->req_type == 29 || req->req_type == 86 || req->req_type == 90 || req->req_type == 382 ||
	    (err != 0 && err != EOPNOTSUPP)));
	if (isSet && req->req_type == 383 && err == EOPNOTSUPP) {
		return err;
	}
	uint32_t cnt = isSet
	    ? __atomic_fetch_add(&g_a80211_set_log_cnt, 1u, __ATOMIC_RELAXED)
	    : __atomic_fetch_add(&g_a80211_get_log_cnt, 1u, __ATOMIC_RELAXED);
	if (alwaysLog || (isSet && cnt < 256u) || (!isSet && cnt < 192u)) {
		char who[24];
		memset(who, 0, sizeof(who));
		proc_selfname(who, sizeof(who));
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W5 phase=a80211-ioctl op=%s type=%d val=%d len=%u err=%d proc=%s\n",
		    isSet ? "SET" : "GET", (int)req->req_type, (int)req->req_val,
		    (unsigned)req->req_len, err, who);
	}
	return err;
}

#endif /* !SWEET_APPLE80211_HOST_TEST */
#endif /* ARM64_BOARD_CONFIG_MH2LM || SWEET_APPLE80211_HOST_TEST */
