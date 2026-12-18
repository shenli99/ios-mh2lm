/*
 * Sweet MH2LM Native Cellular BSD Network Interfaces (pdp_ip0..3) — B4.
 *
 * Raw IPv4/IPv6 point-to-point cellular interfaces layered on SM8150 IOQcomIPA:
 *   - Registers PF_INET + PF_INET6 plumbers on IFNET_FAMILY_CELLULAR
 *   - Attaches pdp_ip0..3 (IFT_CELLULAR, IFF_POINTOPOINT | IFF_MULTICAST, MTU 1500)
 *   - QMAP mux_id 1..4 maps 1:1 to pdp_ip0..3
 *   - Acyclic locking: g_pdp_tx_lock (serializes TX scratch) -> IPA TX callback;
 *     g_pdp_state_lock only guards family/blocked/stats and is NEVER held across IPA/ifnet calls.
 *   - Zero polling threads, zero >= 256 B stack buffers, static SYSCTL_PROC auto-registered.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <kern/locks.h>
#include <libkern/libkern.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/init.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <netinet/in.h>
#include <netinet6/in6_var.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#define SWEET_LOG_SINK printf
#include "sweet_log_level.h"
#include "sweet_pdp_net.h"

#define SWEET_PDP_IFACE_COUNT  4u
#define SWEET_PDP_MAX_MTU      1500u
#define SWEET_PDP_MIN_MTU      576u
#define SWEET_PDP_TX_BUF_SIZE  2048u

static LCK_GRP_DECLARE(g_pdp_lck_grp, "sweet-pdp-net");
static LCK_MTX_DECLARE(g_pdp_state_lock, &g_pdp_lck_grp);
static LCK_MTX_DECLARE(g_pdp_tx_lock, &g_pdp_lck_grp);

struct sweet_pdp_iface {
	ifnet_t  ifp;
	uint32_t unit;
	uint32_t families;   /* bit 0 = IPv4, bit 1 = IPv6 */
	bool     blocked;
	uint64_t tx_ok;
	uint64_t tx_drop;
	uint64_t rx_ok;
	uint64_t rx_drop;
};

static struct sweet_pdp_iface g_pdp_ifaces[SWEET_PDP_IFACE_COUNT];
static bool                   g_pdp_init_scheduled = false;
static bool                   g_pdp_inited = false;
static bool                   g_pdp_plumbers_v4 = false;
static bool                   g_pdp_plumbers_v6 = false;
static uint32_t               g_pdp_attached_cnt = 0u;
static sweet_pdp_tx_fn        g_pdp_tx_cb = NULL;
static void                  *g_pdp_tx_ctx = NULL;
static uint8_t                g_pdp_tx_scratch[SWEET_PDP_TX_BUF_SIZE];

static void
sweet_pdp_if_detached(ifnet_t ifp)
{
	if (ifp) {
		ifnet_release(ifp);
	}
}

static inline uint32_t
pdp_ip_family_bit(uint8_t first_byte)
{
	uint8_t ver = (uint8_t)(first_byte >> 4);
	return (ver == 4u) ? 1u : ((ver == 6u) ? 2u : 0u);
}

static errno_t
sweet_pdp_demux(ifnet_t ifp, mbuf_t m, char *frame_header, protocol_family_t *proto)
{
	(void)ifp;
	(void)frame_header;
	uint8_t first = 0u;
	if (!m || !proto || mbuf_copydata(m, 0, 1, &first) != 0) {
		return ENOENT;
	}
	uint8_t ver = (uint8_t)(first >> 4);
	if (ver == 4u) {
		*proto = PF_INET;
		return 0;
	}
	if (ver == 6u) {
		*proto = PF_INET6;
		return 0;
	}
	return EPROTONOSUPPORT;
}

static errno_t
sweet_pdp_add_proto(ifnet_t ifp, protocol_family_t family,
    const struct ifnet_demux_desc *desc, u_int32_t count)
{
	(void)ifp;
	(void)desc;
	(void)count;
	return (family == PF_INET || family == PF_INET6) ? 0 : EPROTONOSUPPORT;
}

static errno_t
sweet_pdp_del_proto(ifnet_t ifp, protocol_family_t family)
{
	(void)ifp;
	(void)family;
	return 0;
}

static errno_t
sweet_pdp_input_proto(ifnet_t ifp, protocol_family_t family, mbuf_t m, char *frame_header)
{
	(void)frame_header;
	if (proto_input(family, m) != 0) {
		mbuf_freem(m);
		ifnet_stat_increment_in(ifp, 0, 0, 1);
	}
	return 0;
}

static errno_t
sweet_pdp_pre_output(ifnet_t ifp, protocol_family_t family, mbuf_t *m,
    const struct sockaddr *dst, void *route, char *frame_type, char *dst_addr)
{
	(void)ifp; (void)family; (void)m; (void)dst;
	(void)route; (void)frame_type; (void)dst_addr;
	return 0; /* Raw IP: zero link-layer header */
}

static errno_t
sweet_pdp_plumb(ifnet_t ifp, protocol_family_t family)
{
	struct ifnet_attach_proto_param proto;
	bzero(&proto, sizeof(proto));
	proto.input      = sweet_pdp_input_proto;
	proto.pre_output = sweet_pdp_pre_output;
	return ifnet_attach_protocol(ifp, family, &proto);
}

static errno_t
sweet_pdp_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	switch (cmd) {
	case SIOCSIFMTU: {
		if (!data) return EINVAL;
		int mtu = ((struct ifreq *)data)->ifr_mtu;
		if (mtu < (int)SWEET_PDP_MIN_MTU || mtu > (int)SWEET_PDP_MAX_MTU) {
			return EINVAL;
		}
		return ifnet_set_mtu(ifp, (uint32_t)mtu);
	}
	case SIOCSIFFLAGS:
	case SIOCSIFADDR:
	case SIOCSIFDSTADDR:
	case SIOCAIFADDR:
	case SIOCSIFADDR_IN6:
	case SIOCSIFDSTADDR_IN6:
	case SIOCSIFNETMASK_IN6:
	case SIOCAIFADDR_IN6:
	case SIOCDIFADDR_IN6:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64:
		return EOPNOTSUPP;
	default:
		return EOPNOTSUPP;
	}
}

static errno_t
sweet_pdp_output(ifnet_t ifp, mbuf_t m)
{
	struct sweet_pdp_iface *p = (struct sweet_pdp_iface *)ifnet_softc(ifp);
	if (!p || !m) {
		if (m) mbuf_freem(m);
		return EINVAL;
	}

	const size_t pkt_len = mbuf_pkthdr_len(m);
	const uint32_t mtu = ifnet_mtu(ifp);
	uint8_t first = 0u;
	if (pkt_len < 20u || pkt_len > mtu || pkt_len > SWEET_PDP_TX_BUF_SIZE ||
	    mbuf_copydata(m, 0, 1, &first) != 0) {
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		lck_mtx_lock(&g_pdp_state_lock);
		p->tx_drop++;
		lck_mtx_unlock(&g_pdp_state_lock);
		return EMSGSIZE;
	}

	const uint32_t fbit = pdp_ip_family_bit(first);
	lck_mtx_lock(&g_pdp_state_lock);
	const bool allowed = (fbit != 0u) && ((p->families & fbit) != 0u) && !p->blocked;
	sweet_pdp_tx_fn tx_cb = g_pdp_tx_cb;
	void *tx_ctx = g_pdp_tx_ctx;
	if (!allowed || !tx_cb) {
		p->tx_drop++;
		lck_mtx_unlock(&g_pdp_state_lock);
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return ENETDOWN;
	}
	lck_mtx_unlock(&g_pdp_state_lock);

	/* Copy mbuf chain into serialized static TX scratch (never on stack!), then release mbuf. */
	lck_mtx_lock(&g_pdp_tx_lock);
	int cpy_err = mbuf_copydata(m, 0, pkt_len, g_pdp_tx_scratch);
	mbuf_freem(m);
	int tx_rc = (cpy_err == 0)
	    ? tx_cb(tx_ctx, (uint8_t)(p->unit + 1u), g_pdp_tx_scratch, (uint32_t)pkt_len)
	    : EIO;
	lck_mtx_unlock(&g_pdp_tx_lock);

	if (tx_rc == 0) {
		ifnet_stat_increment_out(ifp, 1, pkt_len, 0);
		lck_mtx_lock(&g_pdp_state_lock);
		p->tx_ok++;
		lck_mtx_unlock(&g_pdp_state_lock);
		return 0;
	}

	ifnet_stat_increment_out(ifp, 0, 0, 1);
	lck_mtx_lock(&g_pdp_state_lock);
	p->tx_drop++;
	lck_mtx_unlock(&g_pdp_state_lock);
	return ENOBUFS;
}

static void
sweet_pdp_net_do_init(void)
{
	lck_mtx_lock(&g_pdp_state_lock);
	if (g_pdp_inited || !g_pdp_init_scheduled) {
		lck_mtx_unlock(&g_pdp_state_lock);
		return;
	}
	g_pdp_inited = true;
	lck_mtx_unlock(&g_pdp_state_lock);

	errno_t v4_rc = proto_register_plumber(PF_INET,  IFNET_FAMILY_CELLULAR, sweet_pdp_plumb, NULL);
	errno_t v6_rc = proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, sweet_pdp_plumb, NULL);
	lck_mtx_lock(&g_pdp_state_lock);
	g_pdp_plumbers_v4 = (v4_rc == 0);
	g_pdp_plumbers_v6 = (v6_rc == 0);
	lck_mtx_unlock(&g_pdp_state_lock);

	uint32_t attached = 0u;
	for (uint32_t i = 0u; i < SWEET_PDP_IFACE_COUNT; ++i) {
		struct sweet_pdp_iface *p = &g_pdp_ifaces[i];
		lck_mtx_lock(&g_pdp_state_lock);
		uint32_t saved_fam = p->families;
		bool saved_blk = p->blocked;
		bzero(p, sizeof(*p));
		p->unit = i;
		p->families = saved_fam;
		p->blocked = saved_blk;
		lck_mtx_unlock(&g_pdp_state_lock);

		struct ifnet_init_eparams init;
		bzero(&init, sizeof(init));
		init.ver       = IFNET_INIT_CURRENT_VERSION;
		init.len       = sizeof(init);
		init.flags     = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
		init.name      = "pdp_ip";
		init.unit      = i;
		init.family    = IFNET_FAMILY_CELLULAR;
		init.type      = IFT_CELLULAR;
		init.softc     = p;
		init.output    = sweet_pdp_output;
		init.demux     = sweet_pdp_demux;
		init.add_proto = sweet_pdp_add_proto;
		init.del_proto = sweet_pdp_del_proto;
		init.ioctl     = sweet_pdp_ioctl;
		init.detach    = sweet_pdp_if_detached;

		ifnet_t ifp = NULL;
		errno_t err = ifnet_allocate_extended(&init, &ifp);
		if (err == 0 && ifp) {
			ifnet_set_hdrlen(ifp, 0);
			ifnet_set_addrlen(ifp, 0);
			ifnet_set_mtu(ifp, SWEET_PDP_MAX_MTU);
			ifnet_set_flags(ifp, IFF_POINTOPOINT | IFF_MULTICAST, 0xffff);
			err = ifnet_attach(ifp, NULL);
			if (err != 0) {
				ifnet_release(ifp);
				ifp = NULL;
			}
		}
		if (err == 0 && ifp) {
			errno_t p4 = sweet_pdp_plumb(ifp, PF_INET);
			if (p4 == 0 || p4 == EEXIST) {
				(void)sweet_pdp_plumb(ifp, PF_INET6);
			}
			lck_mtx_lock(&g_pdp_state_lock);
			p->ifp = ifp;
			uint32_t cur_fam = p->families;
			lck_mtx_unlock(&g_pdp_state_lock);
			if (cur_fam != 0u) {
				ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
			}
			attached++;
		}
	}
	g_pdp_attached_cnt = attached;
	SWEET_LOG_INFO("SWEET PDP: planID=B4 phase=init attached=%u/%u plumb=%d/%d\n",
	    attached, SWEET_PDP_IFACE_COUNT, v4_rc, v6_rc);
}

void
sweet_pdp_net_init(void)
{
	lck_mtx_lock(&g_pdp_state_lock);
	if (g_pdp_init_scheduled) {
		lck_mtx_unlock(&g_pdp_state_lock);
		return;
	}
	g_pdp_init_scheduled = true;
	lck_mtx_unlock(&g_pdp_state_lock);

	/*
	 * Standard XNU BSD networking KPI: if called before bsd_init()/net_init_run(),
	 * net_init_add() queues sweet_pdp_net_do_init() to run automatically right after
	 * dlil_init()/ether_family_init(); if networking is already live, it returns
	 * EALREADY and we attach synchronously. Zero edits to bsd_init.c required.
	 */
	if (net_init_add(sweet_pdp_net_do_init) == EALREADY) {
		sweet_pdp_net_do_init();
	}
}

void
sweet_pdp_net_detach(void)
{
	ifnet_t ifps[SWEET_PDP_IFACE_COUNT];
	bool unreg_v4 = false;
	bool unreg_v6 = false;
	bzero(ifps, sizeof(ifps));

	lck_mtx_lock(&g_pdp_state_lock);
	g_pdp_init_scheduled = false;
	g_pdp_inited = false;
	g_pdp_attached_cnt = 0u;
	g_pdp_tx_cb = NULL;
	g_pdp_tx_ctx = NULL;
	unreg_v4 = g_pdp_plumbers_v4;
	unreg_v6 = g_pdp_plumbers_v6;
	g_pdp_plumbers_v4 = false;
	g_pdp_plumbers_v6 = false;
	for (uint32_t i = 0u; i < SWEET_PDP_IFACE_COUNT; ++i) {
		ifps[i] = g_pdp_ifaces[i].ifp;
		g_pdp_ifaces[i].ifp = NULL;
		g_pdp_ifaces[i].families = 0u;
		g_pdp_ifaces[i].blocked = false;
	}
	lck_mtx_unlock(&g_pdp_state_lock);

	/* Serialize against any in-flight TX callback before detaching ifnets. */
	lck_mtx_lock(&g_pdp_tx_lock);
	lck_mtx_unlock(&g_pdp_tx_lock);

	uint32_t detached = 0u;
	for (uint32_t i = 0u; i < SWEET_PDP_IFACE_COUNT; ++i) {
		if (ifps[i]) {
			ifnet_set_flags(ifps[i], 0, IFF_UP | IFF_RUNNING);
			if (ifnet_detach(ifps[i]) != 0) {
				ifnet_release(ifps[i]);
			}
			detached++;
		}
	}
	if (unreg_v4) {
		proto_unregister_plumber(PF_INET, IFNET_FAMILY_CELLULAR);
	}
	if (unreg_v6) {
		proto_unregister_plumber(PF_INET6, IFNET_FAMILY_CELLULAR);
	}
	if (detached > 0u) {
		SWEET_LOG_INFO("SWEET PDP: planID=B7 phase=detach detached=%u/%u\n",
		    detached, SWEET_PDP_IFACE_COUNT);
	}
}

void
sweet_pdp_net_register_tx_cb(sweet_pdp_tx_fn cb, void *ctx)
{
	lck_mtx_lock(&g_pdp_state_lock);
	g_pdp_tx_cb  = cb;
	g_pdp_tx_ctx = ctx;
	lck_mtx_unlock(&g_pdp_state_lock);
}

void
sweet_pdp_net_set_families(uint32_t unit, uint32_t family_mask)
{
	if (unit >= SWEET_PDP_IFACE_COUNT) return;
	struct sweet_pdp_iface *p = &g_pdp_ifaces[unit];
	lck_mtx_lock(&g_pdp_state_lock);
	ifnet_t ifp = p->ifp;
	uint32_t old = p->families;
	p->families = family_mask;
	lck_mtx_unlock(&g_pdp_state_lock);

	if (ifp && old != family_mask) {
		ifnet_set_flags(ifp, (family_mask != 0u) ? IFF_RUNNING : 0, IFF_RUNNING);
		SWEET_LOG_INFO("SWEET PDP: planID=B4 phase=state if=pdp_ip%u fam=%u->%u\n",
		    unit, old, family_mask);
	}
}

int
sweet_pdp_net_set_blocked(uint32_t unit, bool blocked)
{
	if (unit >= SWEET_PDP_IFACE_COUNT) return EINVAL;
	struct sweet_pdp_iface *p = &g_pdp_ifaces[unit];
	lck_mtx_lock(&g_pdp_state_lock);
	bool prev = p->blocked;
	p->blocked = blocked;
	lck_mtx_unlock(&g_pdp_state_lock);
	if (prev != blocked) {
		SWEET_LOG_INFO("SWEET PDP: planID=B4 phase=block if=pdp_ip%u blocked=%u\n",
		    unit, blocked ? 1u : 0u);
	}
	return 0;
}

void
sweet_pdp_net_reset_all(void)
{
	for (uint32_t i = 0u; i < SWEET_PDP_IFACE_COUNT; ++i) {
		sweet_pdp_net_set_families(i, 0u);
	}
}

static bool
pdp_v6_is_global(const uint8_t addr[16])
{
	bool all_zero = true;
	for (uint32_t i = 0u; i < 16u; ++i) {
		if (addr[i] != 0u) { all_zero = false; break; }
	}
	if (all_zero) return false;
	bool is_loop = (addr[15] == 1u);
	for (uint32_t i = 0u; i < 15u && is_loop; ++i) {
		if (addr[i] != 0u) is_loop = false;
	}
	if (is_loop) return false;
	if (addr[0] == 0xffu) return false;
	if (addr[0] == 0xfeu && (addr[1] & 0xc0u) == 0x80u) return false;
	return true;
}

uint32_t
sweet_pdp_net_copy_v6_addrs(uint32_t unit, uint8_t out[][17], uint32_t max_out)
{
	if (unit >= SWEET_PDP_IFACE_COUNT || !out || max_out == 0u) return 0u;
	lck_mtx_lock(&g_pdp_state_lock);
	ifnet_t ifp = g_pdp_ifaces[unit].ifp;
	lck_mtx_unlock(&g_pdp_state_lock);
	if (!ifp) return 0u;

	ifaddr_t *list = NULL;
	if (ifnet_get_address_list_family(ifp, &list, AF_INET6) != 0 || !list) {
		return 0u;
	}
	uint32_t got = 0u;
	for (uint32_t i = 0u; list[i] != NULL && got < max_out; ++i) {
		struct sockaddr_in6 sin6, mask;
		bzero(&sin6, sizeof(sin6));
		bzero(&mask, sizeof(mask));
		if (ifaddr_address(list[i], (struct sockaddr *)&sin6, sizeof(sin6)) != 0 ||
		    sin6.sin6_family != AF_INET6) {
			continue;
		}
		if (!pdp_v6_is_global(sin6.sin6_addr.s6_addr)) continue;
		uint8_t prefix = 64u;
		if (ifaddr_netmask(list[i], (struct sockaddr *)&mask, sizeof(mask)) == 0 &&
		    mask.sin6_family == AF_INET6) {
			prefix = 0u;
			for (uint32_t k = 0u; k < 16u; ++k) {
				for (uint8_t bit = 0x80u; bit != 0u && (mask.sin6_addr.s6_addr[k] & bit); bit >>= 1) {
					prefix++;
				}
			}
		}
		memcpy(out[got], sin6.sin6_addr.s6_addr, 16u);
		out[got][16] = prefix;
		got++;
	}
	ifnet_free_address_list(list);
	return got;
}

int
sweet_pdp_net_input(uint8_t mux_id, const uint8_t *ip_pkt, uint32_t ip_len)
{
	if (mux_id < 1u || mux_id > SWEET_PDP_IFACE_COUNT || !ip_pkt || ip_len < 20u) {
		return 0;
	}
	struct sweet_pdp_iface *p = &g_pdp_ifaces[mux_id - 1u];
	const uint32_t fbit = pdp_ip_family_bit(ip_pkt[0]);

	lck_mtx_lock(&g_pdp_state_lock);
	ifnet_t ifp = p->ifp;
	const bool usable = (ifp != NULL) && (fbit != 0u) &&
	    ((p->families & fbit) != 0u) && !p->blocked;
	if (!usable) {
		p->rx_drop++;
		lck_mtx_unlock(&g_pdp_state_lock);
		return 0;
	}
	lck_mtx_unlock(&g_pdp_state_lock);

	if ((ifnet_flags(ifp) & IFF_UP) == 0) {
		lck_mtx_lock(&g_pdp_state_lock);
		p->rx_drop++;
		lck_mtx_unlock(&g_pdp_state_lock);
		return 0;
	}

	mbuf_t m = NULL;
	if (mbuf_allocpacket(MBUF_DONTWAIT, ip_len, NULL, &m) != 0 || !m) {
		ifnet_stat_increment_in(ifp, 0, 0, 1);
		lck_mtx_lock(&g_pdp_state_lock);
		p->rx_drop++;
		lck_mtx_unlock(&g_pdp_state_lock);
		return 0;
	}
	if (mbuf_copyback(m, 0, ip_len, ip_pkt, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		ifnet_stat_increment_in(ifp, 0, 0, 1);
		lck_mtx_lock(&g_pdp_state_lock);
		p->rx_drop++;
		lck_mtx_unlock(&g_pdp_state_lock);
		return 0;
	}
	mbuf_pkthdr_setrcvif(m, ifp);
	mbuf_pkthdr_setheader(m, NULL);

	struct ifnet_stat_increment_param inc;
	bzero(&inc, sizeof(inc));
	inc.packets_in = 1;
	inc.bytes_in   = ip_len;
	if (ifnet_input(ifp, m, &inc) != 0) {
		/* ifnet_input consumes & frees m on error. */
		lck_mtx_lock(&g_pdp_state_lock);
		p->rx_drop++;
		lck_mtx_unlock(&g_pdp_state_lock);
		return 0;
	}

	lck_mtx_lock(&g_pdp_state_lock);
	p->rx_ok++;
	lck_mtx_unlock(&g_pdp_state_lock);
	return 1;
}

static int
sysctl_sweet_pdp_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[240];
	uint32_t fam[SWEET_PDP_IFACE_COUNT], blk[SWEET_PDP_IFACE_COUNT];
	uint64_t tx[SWEET_PDP_IFACE_COUNT], rx[SWEET_PDP_IFACE_COUNT], drp[SWEET_PDP_IFACE_COUNT];

	lck_mtx_lock(&g_pdp_state_lock);
	uint32_t att = g_pdp_attached_cnt;
	uint32_t has_tx = (g_pdp_tx_cb != NULL) ? 1u : 0u;
	for (uint32_t i = 0u; i < SWEET_PDP_IFACE_COUNT; ++i) {
		fam[i] = g_pdp_ifaces[i].families;
		blk[i] = g_pdp_ifaces[i].blocked ? 1u : 0u;
		tx[i]  = g_pdp_ifaces[i].tx_ok;
		rx[i]  = g_pdp_ifaces[i].rx_ok;
		drp[i] = g_pdp_ifaces[i].tx_drop + g_pdp_ifaces[i].rx_drop;
	}
	lck_mtx_unlock(&g_pdp_state_lock);

	int n = snprintf(buf, sizeof(buf),
	    "att=%u txCb=%u p0=%u/%u:%llu/%llu/%llu p1=%u/%u:%llu/%llu/%llu p2=%u/%u:%llu/%llu/%llu p3=%u/%u:%llu/%llu/%llu\n",
	    att, has_tx,
	    fam[0], blk[0], (unsigned long long)tx[0], (unsigned long long)rx[0], (unsigned long long)drp[0],
	    fam[1], blk[1], (unsigned long long)tx[1], (unsigned long long)rx[1], (unsigned long long)drp[1],
	    fam[2], blk[2], (unsigned long long)tx[2], (unsigned long long)rx[2], (unsigned long long)drp[2],
	    fam[3], blk[3], (unsigned long long)tx[3], (unsigned long long)rx[3], (unsigned long long)drp[3]);
	if (n < 0) n = 0;
	if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1u);
	return SYSCTL_OUT(req, buf, (size_t)n);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_pdp, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_pdp_handler, "A", "MH2LM B4 BSD pdp_ip0..3 cellular interface telemetry");

#endif /* ARM64_BOARD_CONFIG_MH2LM */
