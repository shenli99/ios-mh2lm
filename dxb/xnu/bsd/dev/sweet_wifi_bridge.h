/*
 * Sweet MH2LM Wi-Fi C Bridge ABI (IOQcomWcn3990 <-> BSD en0 <-> Apple80211 / IO80211Controller).
 *
 * Pure C header shared by:
 *   - iokit/Kernel/arm/IOQcomWcn3990.cpp       (WCN3990 SNOC runtime & HTT64/WMI-TLV/WPA2 engine)
 *   - iokit/Kernel/arm/IOQcomWlanInterface.cpp (IO80211Controller + IONetworkInterface registry)
 *   - bsd/dev/sweet_wifi_net.c                 (BSD en0 ifnet, IFNET_SUBFAMILY_WIFI, KEV_DL_LINK_*)
 *   - bsd/dev/sweet_apple80211.c               (iOS 16 SIOCGA80211/SIOCSA80211, KEV_IEEE80211_CLASS,
 *                                               event-driven station worker thread — zero polling/sleep)
 */
#ifndef SWEET_WIFI_BRIDGE_H
#define SWEET_WIFI_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	kSweetWifiLinkEvScanDone     = 1,
	kSweetWifiLinkEvAssocDone    = 2,
	kSweetWifiLinkEvLinkUp       = 3,
	kSweetWifiLinkEvLinkDown     = 4,
	kSweetWifiLinkEvPowerChanged = 5,
	kSweetWifiLinkEvRssiChanged  = 6,
};

enum {
	kSweetWifiChanFlagPassive = (1u << 0),
	kSweetWifiChanFlagRadar   = (1u << 1),
};

enum {
	kSweetWifiSecOpen    = 0,
	kSweetWifiSecWep     = 1,
	kSweetWifiSecWpa     = 2,
	kSweetWifiSecWpa2    = 3,
	kSweetWifiSecWpa3Sae = 4,
	kSweetWifiSecWpa23   = 5,
};

typedef struct {
	uint16_t freqMhz;
	uint16_t flags;
} SweetWifiChan;

enum {
	kSweetWifiBssFlagProbeResp    = (1u << 0),
	kSweetWifiBssFlagHiddenBeacon = (1u << 1),
};

typedef struct {
	uint8_t  bssid[6];
	uint16_t freqMhz;
	int16_t  rssiDbm;
	uint8_t  channel;
	uint8_t  security;
	uint8_t  ssidLen;
	uint8_t  flags;
	uint8_t  ssidRaw[32];
	uint16_t beaconInterval;
	uint16_t capInfo;
	uint16_t rateMbps;
	uint8_t  bwMhz;
	uint32_t ageMs;
	uint16_t ieLen;
	uint8_t  ies[512];
} SweetWifiBss;

typedef struct {
	uint8_t  bssid[6];
	bool     hasBssid;
	uint8_t  ssid[32];
	uint8_t  ssidLen;
	uint16_t freqMhz;
	uint8_t  security;
	uint8_t  passphrase[64];
	uint8_t  passphraseLen;
	uint8_t  pmk[32];
	bool     hasPmk;
	bool     useSha256Akm;
} SweetWifiJoinReq;

/* ---- Implemented by iokit/Kernel/arm/IOQcomWlanInterface.cpp ---- */
void sweet_wlan_iokit_publish(const char *ifname, const uint8_t mac[6]);

/* ---- Implemented by bsd/dev/sweet_wifi_net.c ---- */
void sweet_wifi_ensure_ifnamer_control(void);
void sweet_wifi_early_attach(void);
bool sweet_wifi_net_attach(const uint8_t mac[6]);
void sweet_wifi_net_detach(void);
void sweet_wifi_net_input(const uint8_t *ethFrame, uint32_t len);
void sweet_wifi_net_set_link(bool up);
void sweet_wifi_log_net_stats(const char *reason, bool rearmWakeTrace);

/* ---- Implemented by iokit/Kernel/arm/IOQcomICNSS.cpp ---- */
bool sweet_icnss_read_factory_mac(uint8_t macOut[6]);

/* ---- Implemented by bsd/dev/sweet_apple80211.c ---- */
void sweet_apple80211_init(void);
void sweet_apple80211_shutdown(void);
int  sweet_apple80211_ioctl(unsigned long command, void *data);
void sweet_apple80211_on_driver_event(uint8_t evType, int32_t statusOrReason);
void sweet_apple80211_on_radio_ready(void);
void sweet_apple80211_on_radio_failed(void);

/* ---- Implemented by iokit/Kernel/arm/IOQcomWcn3990.cpp ---- */
bool     sweet_wcn3990_is_ready(void);
bool     sweet_wcn3990_can_power_on(void);
int      sweet_wcn3990_power_state(void); /* 0=booting, 1=ready, 2=unavailable */
uint8_t  sweet_wcn3990_get_state(void); /* 0=INIT, 1=SCAN, 2=AUTH, 3=ASSOC, 4=HANDSHAKE, 5=RUN */
uint32_t sweet_wcn3990_get_channels(SweetWifiChan *out, uint32_t maxCount);
bool     sweet_wcn3990_copy_bss(uint32_t index, SweetWifiBss *out);
bool     sweet_wcn3990_copy_joined(SweetWifiBss *out);
void     sweet_wcn3990_clear_scan_cache(void);
int      sweet_wcn3990_tx_eth(const uint8_t *ethFrame, uint32_t len);
int      sweet_wcn3990_do_scan(const uint16_t *freqsMhz, uint32_t count,
             const uint8_t *ssid, uint32_t ssidLen, bool passive);
void     sweet_wcn3990_cancel_scan(void);
int      sweet_wcn3990_do_join(const SweetWifiJoinReq *req);
int      sweet_wcn3990_do_leave(void);
int      sweet_wcn3990_set_radio_power(bool enable);

#ifdef __cplusplus
}
#endif

#endif /* SWEET_WIFI_BRIDGE_H */
