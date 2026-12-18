/*
 * Sweet MH2LM Cellular BSD Network Interfaces (pdp_ip0..3) — B4.
 *
 * C ABI bridge between XNU BSD IFNET_FAMILY_CELLULAR (sweet_pdp_net.c) and
 * C++ IOQcomBaseband / IOQcomIPA.
 */
#ifndef SWEET_PDP_NET_H
#define SWEET_PDP_NET_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*sweet_pdp_tx_fn)(void *ctx, uint8_t mux_id, const uint8_t *ip_pkt, uint32_t ip_len);

/* Register PF_INET/PF_INET6 cellular plumbers and attach pdp_ip0..3 (via standard XNU net_init_add). */
void sweet_pdp_net_init(void);

/* Symmetrically detach pdp_ip0..3 and unregister cellular plumbers (called on IOQcomBaseband::stop). */
void sweet_pdp_net_detach(void);

/* Register/clear IPA TX callback (invoked outside pdp state lock). */
void sweet_pdp_net_register_tx_cb(sweet_pdp_tx_fn cb, void *ctx);

/* Update active IP families for pdp_ip<unit> (bit 0 = IPv4, bit 1 = IPv6); toggles IFF_RUNNING. */
void sweet_pdp_net_set_families(uint32_t unit, uint32_t family_mask);

/* AppleIPAppender selector 16: block/unblock traffic on pdp_ip<unit>. */
int  sweet_pdp_net_set_blocked(uint32_t unit, bool blocked);

/* Deliver one raw IPv4/IPv6 packet from IPA QMAP mux_id (1..4) into pdp_ip<mux_id-1>. */
int  sweet_pdp_net_input(uint8_t mux_id, const uint8_t *ip_pkt, uint32_t ip_len);

/* Tear down all pdp_ip0..3 IFF_RUNNING state (called on MPSS SSR / shutdown). */
void sweet_pdp_net_reset_all(void);

/* Snapshot up to max_out global IPv6 addresses (16B addr + 1B prefix) on pdp_ip<unit>.
 * MUST be called outside caller's locks (uses Z_WAITOK ifnet_get_address_list_family). */
uint32_t sweet_pdp_net_copy_v6_addrs(uint32_t unit, uint8_t out[][17], uint32_t max_out);

#ifdef __cplusplus
}
#endif

#endif /* SWEET_PDP_NET_H */
