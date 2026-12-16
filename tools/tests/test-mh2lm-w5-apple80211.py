#!/usr/bin/env python3
"""Host ASan/UBSan + iOS 16 Apple80211 ABI + zero-sleep invariant + mutation test suite (W4b+W5)."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
XNU = REPO / "dxb/xnu"
BSD_DEV = XNU / "bsd/dev"
IOKIT_ARM = XNU / "iokit/Kernel/arm"

# ---- 1. Static architectural & zero-sleep invariants ----
files_arm64 = (XNU / "iokit/conf/files.arm64").read_text()
bsd_files = (XNU / "bsd/conf/files").read_text()
wlan_cpp = (IOKIT_ARM / "IOQcomWlanInterface.cpp").read_text()
wcn_cpp = (IOKIT_ARM / "IOQcomWcn3990.cpp").read_text()
net_c = (BSD_DEV / "sweet_wifi_net.c").read_text()
a80211_c = (BSD_DEV / "sweet_apple80211.c").read_text()

assert "iokit/Kernel/arm/IOQcomWlanInterface.cpp" in files_arm64
assert "bsd/dev/sweet_wifi_net.c" in bsd_files
assert "bsd/dev/sweet_apple80211.c" in bsd_files

for fname, text in [
    ("IOQcomWcn3990.cpp", wcn_cpp),
    ("IOQcomWlanInterface.cpp", wlan_cpp),
    ("sweet_wifi_net.c", net_c),
    ("sweet_apple80211.c", a80211_c),
]:
    for forbidden in ("IOSleep(", "msleep(", "delay_for_interval(", "IODelay("):
        assert forbidden not in text, f"{fname} must not contain {forbidden}!"

assert 'IO80211InterfaceRole' in wlan_cpp and '"Infrastructure"' in wlan_cpp
assert 'kIOReturnUnsupported' in wlan_cpp
assert 'IONetworkStackUserClient' in wlan_cpp and 'IODTFindMatchingEntries' in wlan_cpp
assert 'phase=dt-wlan-node' in wlan_cpp and 'phase=netstack-ready' in wlan_cpp
assert 'phase=dt-wlan-mac' in wlan_cpp and '"local-mac-address"' in wlan_cpp and '"mac-address-wifi0"' in wlan_cpp
assert 'class IONetworkController' in wlan_cpp and 'IO80211Controller : public IONetworkController' in wlan_cpp
kct = (XNU / "iokit/KernelConfigTables.cpp").read_text()
assert "'IOClass'         = IONetworkStack;" in kct
master_mh2lm = (XNU / "config/MASTER.arm64.mh2lm").read_text()
assert "no_kextd" in master_mh2lm, "MASTER.arm64.mh2lm must enable no_kextd so IOKit busyState drops to 0!"
assert 'IFNET_SUBFAMILY_WIFI' in net_c and 'IFM_IEEE80211' in net_c
assert 'KEV_DL_LINK_ON' in net_c and 'sweet_apple80211_ioctl(' in net_c
assert 'ConfigureNewInterfaces' in net_c and 'sweet_wifi_ensure_ifnamer_control' in (XNU / "bsd/kern/bsd_init.c").read_text()
assert 'sweet_wifi_early_attach' in net_c and 'sweet_wifi_early_attach()' in (XNU / "bsd/kern/bsd_init.c").read_text()
assert 'lck_mtx_sleep(&g_a80211_lock' in a80211_c and 'KEV_IEEE80211_CLASS' in a80211_c
assert 'sweet_wcn3990_cancel_scan()' in a80211_c
assert 'g_sta_scan_in_flight' in a80211_c and 'phase=a80211-scan-suppressed' in a80211_c
assert 'phase=a80211-assoc' in a80211_c and 'case 106:' in a80211_c and 'case 86:' in a80211_c
assert 'kStaWorkScanCached' in a80211_c
assert 'inIeLen > 0u && inIeLen < callerRoom' in a80211_c
assert 'phase=a80211-scan-dir' in a80211_c and 'phase=a80211-scan-hit' in a80211_c
assert 'sweet_a80211_bss_matches_filter(' in a80211_c and 'g_a80211_read_filter' in a80211_c
assert 'kSweetWifiBssFlagProbeResp' in a80211_c and 'fromProbeResp' in wcn_cpp
assert 'phase=sta-leave' in wcn_cpp and 'kWcnWmiCmdPeerFlushTids' in wcn_cpp
assert 'phase=scan-prune' in wcn_cpp and 'phase=sta-join-early' in wcn_cpp
assert 'fJoinM4TxDone' in wcn_cpp, "M4 completion must be event-driven via HTT_T2H_TX_COMPL_IND!"
print("PASS: W4b+W5 static invariants (files registered, zero sleep/polling, IO80211/en0/KEV wiring)")

HARNESS_C = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "sweet_apple80211.c"

int main(void) {
    /* 1. Channel number <-> freq + 6 GHz filtering */
    assert(sweet_a80211_channel_number(2412) == 1);
    assert(sweet_a80211_channel_number(2462) == 11);
    assert(sweet_a80211_channel_number(2484) == 14);
    assert(sweet_a80211_channel_number(5180) == 36);
    assert(sweet_a80211_channel_number(5745) == 149);
    assert(sweet_a80211_channel_number(5955) == 0);

    struct sweet_a80211_channel ch2g = { 1, 6, SWEET_A80211_CH_2GHZ | SWEET_A80211_CH_20MHZ };
    assert(sweet_a80211_channel_freq(&ch2g) == 2437);
    struct sweet_a80211_channel ch5g = { 1, 149, SWEET_A80211_CH_5GHZ | SWEET_A80211_CH_20MHZ };
    assert(sweet_a80211_channel_freq(&ch5g) == 5745);
    struct sweet_a80211_channel ch6g = { 1, 37, SWEET_A80211_CH_6GHZ | SWEET_A80211_CH_20MHZ };
    assert(sweet_a80211_channel_freq(&ch6g) == 0); /* 6 GHz must be rejected */

    struct sweet_a80211_channel outCh = {};
    sweet_a80211_fill_channel(&outCh, 5260, kSweetWifiChanFlagPassive | kSweetWifiChanFlagRadar);
    assert(outCh.version == 1 && outCh.channel == 52);
    assert((outCh.flags & SWEET_A80211_CH_5GHZ) != 0);
    assert((outCh.flags & SWEET_A80211_CH_DFS) != 0);
    assert((outCh.flags & SWEET_A80211_CH_ACTIVE) == 0);

    /* 2. CARD_CAPABILITIES 13-byte exact bitmask */
    uint8_t caps[13] = {};
    sweet_a80211_fill_card_caps(caps);
    /* bits 2,3,6 -> byte 0 = 0x4c; bits 9,10,14 -> byte 1 = 0x46; bits 17,19 -> byte 2 = 0x0a */
    assert(caps[0] == 0x4cu && caps[1] == 0x46u && caps[2] == 0x0au);
    assert((caps[9] & 0x08u) == 0x08u); /* W7c WPA3-SAE bit 75 enabled */

    /* 3. SCAN_RESULT formatting + rate extraction + callerRoom clamp */
    SweetWifiBss bss;
    memset(&bss, 0, sizeof(bss));
    uint8_t bmac[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x01 };
    memcpy(bss.bssid, bmac, 6);
    bss.freqMhz = 2437; bss.rssiDbm = -58; bss.channel = 6; bss.security = kSweetWifiSecWpa2;
    bss.ssidLen = 7; memcpy(bss.ssidRaw, "HomeNet", 7);
    bss.beaconInterval = 100; bss.capInfo = 0x0411; bss.ageMs = 250;
    bss.flags = kSweetWifiBssFlagProbeResp;
    /* IE 1 (Supported Rates: 1, 2, 5.5, 11, 24, 54 Mbps) + IE 48 (RSN stub) */
    uint8_t ies[] = { 1, 6, 0x82, 0x84, 0x8b, 0x96, 0x30, 0x6c, 48, 4, 1, 0, 0, 0 };
    bss.ieLen = (uint16_t)sizeof(ies);
    memcpy(bss.ies, ies, sizeof(ies));

    struct sweet_a80211_scan_result sr;
    sweet_a80211_fill_scan_result(&bss, 1024, &sr);
    assert(sr.version == 1 && sr.channel.channel == 6 && sr.rssi == -58 && sr.snr == 37);
    assert(sr.flags == 0x01u); /* SCAN_RESULT_FROM_PROBE_RSP */
    assert(sr.ssid_length == 7 && memcmp(sr.ssid, "HomeNet", 7) == 0 && sr.age_ms == 250);
    assert(sr.elements_length == sizeof(ies) && memcmp(sr.elements, ies, sizeof(ies)) == 0);
    assert(sr.rate_count == 6 && sr.rates[0] == 1 && sr.rates[4] == 24 && sr.rates[5] == 54);
    /* If callerRoom < ieLen, elements_length drops to 0 safely (no overflow) */
    sweet_a80211_fill_scan_result(&bss, 4, &sr);
    assert(sr.elements_length == 0);

    /* 4. ASSOCIATE parsing (Open, WPA2 passphrase, WPA2 PMK, rejections) */
    struct sweet_a80211_assoc req;
    SweetWifiJoinReq jreq;
    memset(&req, 0, sizeof(req));
    req.ssid_length = 7; memcpy(req.ssid, "HomeNet", 7);
    assert(sweet_a80211_parse_assoc_req(&req, &jreq) == 0 && jreq.security == kSweetWifiSecOpen && !jreq.hasBssid);

    req.key_cipher = SWEET_A80211_CIPHER_PASSPHRASE;
    req.key_length = 11; memcpy(req.key, "supersecret", 11);
    memcpy(req.bssid, bmac, 6);
    assert(sweet_a80211_parse_assoc_req(&req, &jreq) == 0 && jreq.security == kSweetWifiSecWpa2 && !jreq.useSha256Akm);
    assert(jreq.hasBssid && jreq.passphraseLen == 11 && memcmp(jreq.passphrase, "supersecret", 11) == 0);

    req.auth_upper = SWEET_A80211_AUTH_WPA3_SAE;
    assert(sweet_a80211_parse_assoc_req(&req, &jreq) == 0 && jreq.security == kSweetWifiSecWpa3Sae && jreq.useSha256Akm);
    req.auth_upper = 0;

    req.key_length = 6; /* too short */
    assert(sweet_a80211_parse_assoc_req(&req, &jreq) == EINVAL);

    req.key_cipher = SWEET_A80211_CIPHER_PMK;
    req.key_length = 32; memset(req.key, 0xab, 32);
    assert(sweet_a80211_parse_assoc_req(&req, &jreq) == 0 && jreq.hasPmk && jreq.pmk[0] == 0xab);
    req.auth_upper = SWEET_A80211_AUTH_WPA3_SAE;
    assert(sweet_a80211_parse_assoc_req(&req, &jreq) == EINVAL);
    req.auth_upper = SWEET_A80211_AUTH_WPA3_SAE | 0x08u; /* mixed WPA2/WPA3 PMK allowed */
    assert(sweet_a80211_parse_assoc_req(&req, &jreq) == 0 && jreq.hasPmk);

    /* 5. SCAN_REQ parsing (6 GHz filtered out, passive flag, >64 -> all channels) */
    struct sweet_a80211_scan_request sreq;
    uint16_t freqs[64]; uint32_t fcnt = 99; bool passive = false;
    memset(&sreq, 0, sizeof(sreq));
    sreq.scan_type = 2; sreq.channel_count = 3;
    sreq.channels[0] = ch2g; sreq.channels[1] = ch6g; sreq.channels[2] = ch5g;
    assert(sweet_a80211_parse_scan_req(&sreq, freqs, &fcnt, &passive) == 0);
    assert(passive && fcnt == 2 && freqs[0] == 2437 && freqs[1] == 5745);

    sreq.channel_count = 1; sreq.channels[0] = ch6g;
    assert(sweet_a80211_parse_scan_req(&sreq, freqs, &fcnt, &passive) == EINVAL);

    sreq.channel_count = 80;
    assert(sweet_a80211_parse_scan_req(&sreq, freqs, &fcnt, &passive) == 0 && fcnt == 0);

    /* 5b. Hidden SSID extraction & directed scan result filtering */
    uint8_t extracted[32];
    struct sweet_a80211_scan_filter filt;
    memset(&sreq, 0, sizeof(sreq));
    sreq.ssid_length = 7;
    memcpy(sreq.ssid, "_123asd", 7);
    memset(sreq.bssid, 0xff, 6); /* broadcast BSSID must be treated as wildcard */
    assert(sweet_a80211_extract_scan_ssid(&sreq, extracted) == 7u && memcmp(extracted, "_123asd", 7) == 0);
    sweet_a80211_extract_scan_filter(&sreq, &filt);
    assert(filt.ssidCount == 1u && !filt.hasBssid);
    /* Directed scan filter must accept matching SSID and reject unrelated neighbor APs! */
    SweetWifiBss hiddenBss, otherBss;
    memset(&hiddenBss, 0, sizeof(hiddenBss));
    memset(&otherBss, 0, sizeof(otherBss));
    hiddenBss.ssidLen = 7; memcpy(hiddenBss.ssidRaw, "_123asd", 7); memcpy(hiddenBss.bssid, bmac, 6);
    otherBss.ssidLen  = 7; memcpy(otherBss.ssidRaw, "HomeNet", 7);
    assert(sweet_a80211_bss_matches_filter(&hiddenBss, &filt));
    assert(!sweet_a80211_bss_matches_filter(&otherBss, &filt));
    /* Empty broadcast filter matches normal BSSes, but must NOT leak hidden-beacon APs! */
    struct sweet_a80211_scan_filter emptyFilt;
    memset(&emptyFilt, 0, sizeof(emptyFilt));
    assert(sweet_a80211_bss_matches_filter(&hiddenBss, &emptyFilt));
    assert(sweet_a80211_bss_matches_filter(&otherBss, &emptyFilt));
    hiddenBss.flags = kSweetWifiBssFlagProbeResp | kSweetWifiBssFlagHiddenBeacon;
    assert(!sweet_a80211_bss_matches_filter(&hiddenBss, &emptyFilt));
    assert(sweet_a80211_bss_matches_filter(&hiddenBss, &filt));
    /* Specific BSSID filter */
    memcpy(sreq.bssid, bmac, 6);
    sweet_a80211_extract_scan_filter(&sreq, &filt);
    assert(filt.hasBssid && sweet_a80211_bss_matches_filter(&hiddenBss, &filt));
    hiddenBss.bssid[5] ^= 1u;
    assert(!sweet_a80211_bss_matches_filter(&hiddenBss, &filt));
    /* Multi-SSID names[] extraction */
    memset(&sreq, 0, sizeof(sreq));
    sreq.name_count = 1;
    sreq.names[0][0] = 1; /* version=1 */
    sreq.names[0][4] = 7; /* len=7 */
    memcpy(sreq.names[0] + 8, "_123asd", 7);
    assert(sweet_a80211_extract_scan_ssid(&sreq, extracted) == 7u && memcmp(extracted, "_123asd", 7) == 0);

    /* 6. Result & state mapping */
    assert(sweet_a80211_map_join_result(0) == 1u);
    assert(sweet_a80211_map_join_result(80) == 21u);
    assert(sweet_a80211_map_join_result(60) == 9u);
    assert(sweet_a80211_map_join_result(5) == 2u);
    assert(sweet_a80211_map_sta_state(0) == 0u && sweet_a80211_map_sta_state(1) == 1u);
    assert(sweet_a80211_map_sta_state(2) == 2u && sweet_a80211_map_sta_state(4) == 3u && sweet_a80211_map_sta_state(5) == 4u);

    /* 7. Power GET/SET readiness gating (0=booting, 1=ready, 2=unavailable) */
    assert(sweet_a80211_eval_power_get(false, false, true, 1) == 0u);
    assert(sweet_a80211_eval_power_get(true, false, false, 0) == 0u);
    assert(sweet_a80211_eval_power_get(true, false, false, 2) == 0u);
    assert(sweet_a80211_eval_power_get(true, false, true, 0) == 1u);
    assert(sweet_a80211_eval_power_get(true, false, false, 1) == 1u);
    assert(sweet_a80211_eval_power_get(true, true, false, 0) == 1u);
    assert(sweet_a80211_eval_power_set(false, 2) == 0);
    assert(sweet_a80211_eval_power_set(true, 0) == 0);
    assert(sweet_a80211_eval_power_set(true, 1) == 0);
    assert(sweet_a80211_eval_power_set(true, 2) == 16);
    assert(sweet_a80211_eval_radio_ready(false));
    assert(!sweet_a80211_eval_radio_ready(true));

    printf("ALL W5 Apple80211 ABI & CODEC TESTS PASSED\n");
    return 0;
}
"""

MUTATIONS = [
    ("M1_wrong_6ghz_filter", "(ch->flags & SWEET_A80211_CH_6GHZ) != 0u", "false"),
    ("M2_wrong_dfs_active", "((flags & kSweetWifiChanFlagPassive) != 0u) ? 0u : SWEET_A80211_CH_ACTIVE", "SWEET_A80211_CH_ACTIVE"),
    ("M3_wrong_caps_bit", "static const uint8_t kCaps[] = { 2u, 3u, 6u, 9u, 10u, 14u, 17u, 19u, 75u };",
                          "static const uint8_t kCaps[] = { 2u, 3u, 6u, 9u, 10u, 14u, 17u, 20u, 75u };"),
    ("M4_skip_room_clamp", "bss->ieLen <= room", "true"),
    ("M5_wrong_rate_div", "(uint32_t)(bss->ies[pos + 2u + i] & 0x7fu) / 2u",
                          "(uint32_t)(bss->ies[pos + 2u + i] & 0x7fu)"),
    ("M6_allow_short_psk", "asked->key_length >= 8u && asked->key_length <= 63u", "asked->key_length >= 4u"),
    ("M7_allow_sae_pmk", "(asked->auth_upper & SWEET_A80211_AUTH_WPA3_SAE) != 0u &&\n\t\t    (asked->auth_upper & 0x08u /* WPA2_PSK */) == 0u", "false"),
    ("M8_wrong_eauth_code", "if (err == 80 /* EAUTH */) return 21u;", "if (err == 80 /* EAUTH */) return 2u;"),
    ("M9_wrong_run_state", "case 5u: return 4u; /* RUN */", "case 5u: return 5u; /* RUN */"),
    ("M10_allow_empty_6g_scan", "if (n == 0u) return EINVAL;", "if (n == 99u) return EINVAL;"),
    ("M11_skip_directed_filter", "if (filter->ssidCount == 0u) {", "if (filter->ssidCount >= 0u) { return true; } if (0) {"),
    ("M12_skip_probe_flag", "((bss->flags & kSweetWifiBssFlagProbeResp) != 0u) ? 0x01u : 0x00u", "0x00u"),
    ("M13_leak_hidden_on_bcast", "if (!filter->hasBssid && (bss->flags & kSweetWifiBssFlagHiddenBeacon) != 0u) {", "if (false) {"),
    ("M14_skip_wpa3_sae_sec", "out->security      = isSae ? kSweetWifiSecWpa3Sae : kSweetWifiSecWpa2;",
                              "out->security      = kSweetWifiSecWpa2;"),
    ("M15_fake_power_on_unready", "return (drvReady || powerChanging || radioState == 1) ? 1u : 0u;", "return 1u;"),
    ("M16_allow_power_set_unready", "if (want && radioState == 2) return 16 /* EBUSY */;", "if (false) return 16;"),
    ("M17_reject_booting_power_set", "if (want && radioState == 2) return 16 /* EBUSY */;", "if (want && radioState != 1) return 16;"),
    ("M18_ignore_user_off_on_ready", "return !userOff;", "return true;"),
]

def run_test(c_src_text, td, sanitize=True):
    a_path = Path(td) / "sweet_apple80211.c"
    a_path.write_text(c_src_text)
    h_path = Path(td) / "harness.c"
    h_path.write_text(HARNESS_C)
    exe = Path(td) / "test_w5"
    san = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if sanitize else []
    cp = subprocess.run(
        ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", *san,
         "-DSWEET_APPLE80211_HOST_TEST=1", f"-I{td}", f"-I{BSD_DEV}",
         str(h_path), "-o", str(exe)],
        capture_output=True, text=True,
    )
    if cp.returncode != 0:
        return False, f"COMPILE_FAIL:\n{cp.stderr}"
    rp = subprocess.run([str(exe)], capture_output=True, text=True)
    return rp.returncode == 0, rp.stdout + rp.stderr

def main():
    with tempfile.TemporaryDirectory(prefix="sweet_w5_test_") as td:
        ok, out = run_test(a80211_c, td, sanitize=True)
        if not ok:
            print("BASE TEST FAILED:\n" + out)
            return 1
        print(out.strip())
        killed = 0
        for name, old, new in MUTATIONS:
            assert old in a80211_c, f"pattern not found for {name}"
            mok, _ = run_test(a80211_c.replace(old, new, 1), td, sanitize=False)
            if mok:
                print(f"MUTATION SURVIVED: {name}")
                return 1
            killed += 1
        print(f"test-mh2lm-w5-apple80211: PASS ({killed}/{len(MUTATIONS)} mutations killed, ASan/UBSan clean)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
