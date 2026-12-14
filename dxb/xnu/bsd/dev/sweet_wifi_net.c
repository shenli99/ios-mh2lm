/*
 * Sweet MH2LM Native Wi-Fi BSD Network Interface (en0) — W4b.
 *
 * Interrupt-driven BSD Ethernet/Wi-Fi interface layered on top of IOQcomWcn3990:
 *   - IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO, IFNET_FAMILY_ETHERNET, IFNET_SUBFAMILY_WIFI
 *   - Media reports IFM_IEEE80211 | IFM_AUTO so IO80211.framework enumerates en0 as Wi-Fi
 *   - Unknown ioctls dispatch directly to sweet_apple80211_ioctl() (SIOCGA80211 / SIOCSA80211)
 *   - Posts KEV_DL_LINK_ON / KEV_DL_LINK_OFF so configd automatically runs DHCP
 *   - Zero polling threads, zero IOSleep / delay_for_interval
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <kern/locks.h>
#include <libkern/libkern.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/vnode_internal.h>
#include "sweet_log_level.h"
#include "sweet_wifi_bridge.h"

#define SWEET_WIFI_FRAME_MAX 1522u

static LCK_GRP_DECLARE(g_wifi_net_lck_grp, "sweet-wifi-net");
static LCK_MTX_DECLARE(g_wifi_net_tx_lock, &g_wifi_net_lck_grp);

static struct {
	ifnet_t  ifp;
	bool     attached;
	bool     link_up;
	uint64_t tx_ok;
	uint64_t tx_drop;
	uint64_t rx_ok;
	uint64_t rx_drop;
	uint32_t tx_trace_cnt;
	uint32_t rx_trace_cnt;
	uint32_t ioctl_log_cnt;
	uint32_t flags_log_cnt;
	uint8_t  tx_frame_buf[SWEET_WIFI_FRAME_MAX];
} g_wifi_net;

/*
 * On iOS, configd's InterfaceNamer only creates a default Wi-Fi DHCP network service
 * for interfaces appearing after first boot when com.apple.InterfaceNamer.control.plist
 * sets ConfigureNewInterfaces = true. Because our HFS+ rootfs already has a pre-existing
 * preferences.plist without en0 (and WCN3990 attaches en0 after configd starts), ensure
 * the control plist exists right after rootfs mount (before launchd/configd launch).
 */
void
sweet_wifi_ensure_ifnamer_control(void)
{
	static const char kPath[] =
	    "/private/var/preferences/SystemConfiguration/com.apple.InterfaceNamer.control.plist";
	static const char kPlist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n"
	    "<dict>\n"
	    "\t<key>ConfigureNewInterfaces</key>\n"
	    "\t<true/>\n"
	    "</dict>\n"
	    "</plist>\n";

	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int err = vnode_open(kPath, (FREAD | O_NOFOLLOW), 0, 0, &vp, ctx);
	if (err == 0 && vp != NULLVP) {
		(void)vnode_close(vp, FREAD, ctx);
		SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=ifnamer-ctl result=0 action=exists\n");
		return;
	}

	vp = NULLVP;
	err = vnode_open(kPath, (O_CREAT | FWRITE | O_NOFOLLOW), 0644, 0, &vp, ctx);
	if (err != 0 || vp == NULLVP) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=ifnamer-ctl result=%d action=open-fail\n", err);
		return;
	}
	(void)vnode_setsize(vp, (off_t)0, 0, ctx);
	int resid = 0;
	int wrLen = (int)(sizeof(kPlist) - 1u);
	err = vn_rdwr(UIO_WRITE, vp, __DECONST(caddr_t, kPlist), wrLen, (off_t)0,
	    UIO_SYSSPACE, IO_UNIT | IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	(void)VNOP_FSYNC(vp, MNT_WAIT, ctx);
	(void)vnode_close(vp, FWRITE, ctx);
	SWEET_LOG_INFO("SWEET WIFI: planID=W5 phase=ifnamer-ctl result=%d action=created bytes=%d\n",
	    err, wrLen - resid);
}

static void
sweet_wifi_trace_eth(const char *dir, const uint8_t *frame, uint32_t len, uint32_t *counter, bool ok)
{
	uint32_t idx = __atomic_fetch_add(counter, 1u, __ATOMIC_RELAXED);
	if (idx >= 24u || !frame || len < ETHER_HDR_LEN) return;
	uint16_t ethType = (uint16_t)(((uint16_t)frame[12] << 8) | frame[13]);
	if (ethType == ETHERTYPE_IP && len >= ETHER_HDR_LEN + 20u) {
		const uint8_t *ip = frame + ETHER_HDR_LEN;
		uint32_t ihl = (uint32_t)(ip[0] & 0x0fu) * 4u;
		uint8_t proto = ip[9];
		uint16_t sp = 0u, dp = 0u;
		if ((proto == IPPROTO_UDP || proto == IPPROTO_TCP) && ihl >= 20u &&
		    ETHER_HDR_LEN + ihl + 4u <= len) {
			const uint8_t *l4 = ip + ihl;
			sp = (uint16_t)(((uint16_t)l4[0] << 8) | l4[1]);
			dp = (uint16_t)(((uint16_t)l4[2] << 8) | l4[3]);
		}
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W4b phase=en0-pkt dir=%s ok=%u len=%u IPv4 p=%u %u.%u.%u.%u:%u->%u.%u.%u.%u:%u\n",
		    dir, ok ? 1u : 0u, (unsigned)len, (unsigned)proto,
		    ip[12], ip[13], ip[14], ip[15], (unsigned)sp,
		    ip[16], ip[17], ip[18], ip[19], (unsigned)dp);
	} else {
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W4b phase=en0-pkt dir=%s ok=%u len=%u et=%#x dst=%02x:%02x:%02x:%02x:%02x:%02x\n",
		    dir, ok ? 1u : 0u, (unsigned)len, (unsigned)ethType,
		    frame[0], frame[1], frame[2], frame[3], frame[4], frame[5]);
	}
}

static void
sweet_wifi_post_dl_link_event(ifnet_t ifp, uint32_t code)
{
	_Alignas(struct kern_event_msg) char raw[sizeof(struct kern_event_msg) + sizeof(struct net_event_data)];
	memset(raw, 0, sizeof(raw));
	struct kern_event_msg *hdr = (struct kern_event_msg *)raw;
	struct net_event_data *ev  = (struct net_event_data *)(hdr + 1);

	hdr->total_size   = sizeof(raw);
	hdr->vendor_code  = KEV_VENDOR_APPLE;
	hdr->kev_class    = KEV_NETWORK_CLASS;
	hdr->kev_subclass = KEV_DL_SUBCLASS;
	hdr->event_code   = code;
	ev->if_family     = ifnet_family(ifp);
	ev->if_unit       = ifnet_unit(ifp);
	strlcpy(ev->if_name, ifnet_name(ifp), IFNAMSIZ);
	ifnet_event(ifp, hdr);
}

static errno_t
sweet_wifi_net_output(ifnet_t ifp, mbuf_t packet)
{
	size_t len = mbuf_pkthdr_len(packet);
	bool sent = false;

	if (len >= ETHER_HDR_LEN && len <= SWEET_WIFI_FRAME_MAX &&
	    __atomic_load_n(&g_wifi_net.link_up, __ATOMIC_ACQUIRE)) {
		bpf_tap_out(ifp, DLT_EN10MB, packet, NULL, 0);
		lck_mtx_lock(&g_wifi_net_tx_lock);
		if (mbuf_copydata(packet, 0, len, g_wifi_net.tx_frame_buf) == 0) {
			sent = (sweet_wcn3990_tx_eth(g_wifi_net.tx_frame_buf, (uint32_t)len) == 0);
			sweet_wifi_trace_eth("tx", g_wifi_net.tx_frame_buf, (uint32_t)len,
			    &g_wifi_net.tx_trace_cnt, sent);
		}
		lck_mtx_unlock(&g_wifi_net_tx_lock);
	}

	if (sent) {
		__atomic_fetch_add(&g_wifi_net.tx_ok, 1ULL, __ATOMIC_RELAXED);
		ifnet_stat_increment_out(ifp, 1, (uint32_t)len, 0);
	} else {
		__atomic_fetch_add(&g_wifi_net.tx_drop, 1ULL, __ATOMIC_RELAXED);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	mbuf_freem(packet);
	return 0;
}

void
sweet_wifi_net_input(const uint8_t *ethFrame, uint32_t len)
{
	ifnet_t ifp = __atomic_load_n(&g_wifi_net.ifp, __ATOMIC_ACQUIRE);
	if (!ifp || !ethFrame || len < ETHER_HDR_LEN || len > SWEET_WIFI_FRAME_MAX) {
		__atomic_fetch_add(&g_wifi_net.rx_drop, 1ULL, __ATOMIC_RELAXED);
		return;
	}

	unsigned int chunks = 1;
	mbuf_t packet = NULL;
	if (mbuf_allocpacket(MBUF_DONTWAIT, len, &chunks, &packet) != 0 || !packet) {
		__atomic_fetch_add(&g_wifi_net.rx_drop, 1ULL, __ATOMIC_RELAXED);
		return;
	}
	if (mbuf_copyback(packet, 0, len, ethFrame, MBUF_DONTWAIT) != 0) {
		mbuf_freem(packet);
		__atomic_fetch_add(&g_wifi_net.rx_drop, 1ULL, __ATOMIC_RELAXED);
		return;
	}

	char *hdr = (char *)mbuf_data(packet);
	mbuf_pkthdr_setrcvif(packet, ifp);
	mbuf_pkthdr_setheader(packet, hdr);
	mbuf_pkthdr_adjustlen(packet, -ETHER_HDR_LEN);
	mbuf_setdata(packet, hdr + ETHER_HDR_LEN, len - ETHER_HDR_LEN);
	bpf_tap_in(ifp, DLT_EN10MB, packet, hdr, ETHER_HDR_LEN);

	struct ifnet_stat_increment_param stats;
	memset(&stats, 0, sizeof(stats));
	stats.packets_in = 1;
	stats.bytes_in   = len;
	__atomic_fetch_add(&g_wifi_net.rx_ok, 1ULL, __ATOMIC_RELAXED);
	sweet_wifi_trace_eth("rx", ethFrame, len, &g_wifi_net.rx_trace_cnt, true);
	ifnet_input(ifp, packet, &stats);
}

void
sweet_wifi_net_set_link(bool up)
{
	ifnet_t ifp = __atomic_load_n(&g_wifi_net.ifp, __ATOMIC_ACQUIRE);
	if (!ifp) return;
	bool prev = __atomic_exchange_n(&g_wifi_net.link_up, up, __ATOMIC_ACQ_REL);
	if (prev == up) return;

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4b phase=en0-link up=%u flags=%#x tx=%llu tx_drop=%llu rx=%llu rx_drop=%llu\n",
	    up ? 1u : 0u, (unsigned)ifnet_flags(ifp),
	    (unsigned long long)__atomic_load_n(&g_wifi_net.tx_ok, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_wifi_net.tx_drop, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_wifi_net.rx_ok, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&g_wifi_net.rx_drop, __ATOMIC_RELAXED));
	sweet_wifi_post_dl_link_event(ifp, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF);
}

static errno_t
sweet_wifi_net_ioctl(ifnet_t ifp, u_long command, void *data)
{
	const int media[1] = { IFM_IEEE80211 | IFM_AUTO };
	struct ifreq *ifr = (struct ifreq *)data;
	struct ifmediareq *ifmr = (struct ifmediareq *)data;
	errno_t error = 0;

	switch (command) {
	case SIOCSIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		break;
	case SIOCSIFFLAGS:
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		break;
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		user_addr_t ulist = (command == SIOCGIFMEDIA64)
		    ? ((struct ifmediareq64 *)ifmr)->ifmu_ulist
		    : CAST_USER_ADDR_T(((struct ifmediareq32 *)ifmr)->ifmu_ulist);
		ifmr->ifm_active  = media[0];
		ifmr->ifm_current = media[0];
		ifmr->ifm_mask    = 0;
		ifmr->ifm_status  = IFM_AVALID | (__atomic_load_n(&g_wifi_net.link_up, __ATOMIC_ACQUIRE) ? IFM_ACTIVE : 0);
		if (ulist != USER_ADDR_NULL && ifmr->ifm_count > 0) {
			error = copyout(media, ulist, sizeof(media));
		}
		ifmr->ifm_count = 1;
		break;
	}
	case SIOCGIFDEVMTU:
		ifr->ifr_devmtu.ifdm_current = (int)ifnet_mtu(ifp);
		ifr->ifr_devmtu.ifdm_max     = ETHERMTU;
		ifr->ifr_devmtu.ifdm_min     = IF_MINMTU;
		break;
	case SIOCSIFMTU:
		if (ifr->ifr_mtu > ETHERMTU || ifr->ifr_mtu < IF_MINMTU) {
			error = EINVAL;
		} else {
			error = ifnet_set_mtu(ifp, (uint32_t)ifr->ifr_mtu);
		}
		break;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		break;
	default:
		error = sweet_apple80211_ioctl(command, data);
		return error;
	}
	if (command == SIOCSIFADDR || command == SIOCSIFFLAGS) {
		uint32_t cnt = __atomic_fetch_add(&g_wifi_net.flags_log_cnt, 1u, __ATOMIC_RELAXED);
		if (cnt < 64u) {
			char who[24];
			memset(who, 0, sizeof(who));
			proc_selfname(who, sizeof(who));
			SWEET_LOG_INFO(
			    "SWEET WIFI: planID=W4b phase=en0-ioctl cmd=%#lx flags=%#x link=%u err=%d proc=%s\n",
			    (unsigned long)command, (unsigned)ifnet_flags(ifp),
			    __atomic_load_n(&g_wifi_net.link_up, __ATOMIC_ACQUIRE) ? 1u : 0u,
			    error, who);
		}
	} else if (command == SIOCGIFMEDIA32 || command == SIOCGIFMEDIA64) {
		uint32_t cnt = __atomic_fetch_add(&g_wifi_net.ioctl_log_cnt, 1u, __ATOMIC_RELAXED);
		if (cnt < 8u) {
			char who[24];
			memset(who, 0, sizeof(who));
			proc_selfname(who, sizeof(who));
			SWEET_LOG_INFO(
			    "SWEET WIFI: planID=W4b phase=en0-ioctl cmd=%#lx flags=%#x link=%u err=%d proc=%s\n",
			    (unsigned long)command, (unsigned)ifnet_flags(ifp),
			    __atomic_load_n(&g_wifi_net.link_up, __ATOMIC_ACQUIRE) ? 1u : 0u,
			    error, who);
		}
	}
	return error;
}

/*
 * Attach en0 + IO80211Controller/SweetWLANInterface BEFORE launchd and configd start!
 * iOS 16.7.16 configd's PreferencesMonitor calls SCNetworkSetEstablishDefaultConfiguration()
 * once when InterfaceNamer posts *COMPLETE* (when IOKit busy==0). Publishing en0 here
 * guarantees configd creates the native "Wi-Fi" DHCP network service on the very first pass.
 */
void
sweet_wifi_early_attach(void)
{
	uint32_t wifiMode = 1u;
	uint32_t icnssMode = 4u;
	(void)PE_parse_boot_argn("sweetwifi", &wifiMode, sizeof(wifiMode));
	(void)PE_parse_boot_argn("sweeticnss", &icnssMode, sizeof(icnssMode));
	if (wifiMode != 1u || icnssMode < 4u) {
		return;
	}

	uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	bool fromFtm = sweet_icnss_read_factory_mac(mac);
	bool ok = sweet_wifi_net_attach(mac);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W5 phase=early-attach result=%d mac-src=%s mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    ok ? 0 : -1, fromFtm ? "ftm" : "fallback",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool
sweet_wifi_net_attach(const uint8_t mac[6])
{
	if (!mac) return false;
	if (__atomic_exchange_n(&g_wifi_net.attached, true, __ATOMIC_ACQ_REL)) {
		ifnet_t existing = __atomic_load_n(&g_wifi_net.ifp, __ATOMIC_ACQUIRE);
		if (existing) {
			ifnet_set_lladdr(existing, mac, ETHER_ADDR_LEN);
		}
		sweet_wlan_iokit_publish("en0", mac);
		return true;
	}

	static const char kUniqueId[] = "sweet-wifi-en0";
	struct ifnet_init_eparams init;
	memset(&init, 0, sizeof(init));
	init.ver             = IFNET_INIT_CURRENT_VERSION;
	init.len             = sizeof(init);
	init.flags           = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
	init.uniqueid        = kUniqueId;
	init.uniqueid_len    = (uint32_t)sizeof(kUniqueId);
	init.name            = "en";
	init.unit            = 0;
	init.softc           = &g_wifi_net;
	init.family          = IFNET_FAMILY_ETHERNET;
	init.subfamily       = IFNET_SUBFAMILY_WIFI;
	init.type            = IFT_ETHER;
	init.output          = sweet_wifi_net_output;
	init.demux           = ether_demux;
	init.add_proto       = ether_add_proto;
	init.del_proto       = ether_del_proto;
	init.check_multi     = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl           = sweet_wifi_net_ioctl;
	init.broadcast_addr  = etherbroadcastaddr;
	init.broadcast_len   = ETHER_ADDR_LEN;

	ifnet_t ifp = NULL;
	errno_t err = ifnet_allocate_extended(&init, &ifp);
	if (err != 0 || !ifp) {
		__atomic_store_n(&g_wifi_net.attached, false, __ATOMIC_RELEASE);
		SWEET_LOG_ERROR("SWEET WIFI: planID=W4b phase=en0-attach result=%d step=alloc\n", err);
		return false;
	}

	ifnet_set_capabilities_enabled(ifp, 0u, 0xffffffffu);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_baudrate(ifp, 300ULL * 1000ULL * 1000ULL);
	ifnet_set_mtu(ifp, ETHERMTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_MULTICAST | IFF_SIMPLEX, 0xffffu);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_offload(ifp, 0);

	err = ifnet_attach(ifp, NULL);
	if (err != 0) {
		ifnet_release(ifp);
		__atomic_store_n(&g_wifi_net.attached, false, __ATOMIC_RELEASE);
		SWEET_LOG_ERROR("SWEET WIFI: planID=W4b phase=en0-attach result=%d step=attach\n", err);
		return false;
	}

	ifnet_set_lladdr(ifp, mac, ETHER_ADDR_LEN);
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	__atomic_store_n(&g_wifi_net.ifp, ifp, __ATOMIC_RELEASE);

	sweet_apple80211_init();
	sweet_wlan_iokit_publish("en0", mac);

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4b phase=en0-attach result=0 if=en0 subfam=wifi mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return true;
}

void
sweet_wifi_log_net_stats(const char *reason, bool rearmWakeTrace)
{
	if (!__atomic_load_n(&g_wifi_net.attached, __ATOMIC_ACQUIRE)) return;
	uint64_t txOk   = __atomic_load_n(&g_wifi_net.tx_ok,   __ATOMIC_RELAXED);
	uint64_t txDrop = __atomic_load_n(&g_wifi_net.tx_drop, __ATOMIC_RELAXED);
	uint64_t rxOk   = __atomic_load_n(&g_wifi_net.rx_ok,   __ATOMIC_RELAXED);
	uint64_t rxDrop = __atomic_load_n(&g_wifi_net.rx_drop, __ATOMIC_RELAXED);
	bool linkUp     = __atomic_load_n(&g_wifi_net.link_up, __ATOMIC_ACQUIRE);
	if (rearmWakeTrace) {
		if (__atomic_load_n(&g_wifi_net.tx_trace_cnt, __ATOMIC_RELAXED) >= 24u) {
			__atomic_store_n(&g_wifi_net.tx_trace_cnt, 18u, __ATOMIC_RELAXED);
		}
		if (__atomic_load_n(&g_wifi_net.rx_trace_cnt, __ATOMIC_RELAXED) >= 24u) {
			__atomic_store_n(&g_wifi_net.rx_trace_cnt, 18u, __ATOMIC_RELAXED);
		}
	}
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W6 phase=en0-stats reason=%s link=%u tx=%llu tx_drop=%llu rx=%llu rx_drop=%llu\n",
	    reason ? reason : "unknown", linkUp ? 1u : 0u,
	    (unsigned long long)txOk, (unsigned long long)txDrop,
	    (unsigned long long)rxOk, (unsigned long long)rxDrop);
}

void
sweet_wifi_net_detach(void)
{
	sweet_wifi_net_set_link(false);
	sweet_apple80211_shutdown();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
