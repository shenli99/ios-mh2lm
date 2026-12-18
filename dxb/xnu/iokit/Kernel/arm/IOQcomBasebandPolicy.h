/*
 * IOQcomBasebandPolicy.h - Pure-logic ADT-driven baseband board/RF policy (B7).
 *
 * Single source of truth shared between IOQcomBaseband and IOQcomPIL so board-specific
 * RF band calibration masks, domain preferences, and quirk flags are never duplicated
 * across drivers and can be overridden from /arm-io/baseband ADT properties.
 *
 * Zero IOKit/XNU dependencies so host ASan/UBSan + mutation tests compile directly.
 */
#ifndef IOQCOM_BASEBAND_POLICY_H
#define IOQCOM_BASEBAND_POLICY_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/*
 * Default MH2LM (LM-G850UM AT&T) hardware-calibrated LTE bands (att_home_rf_bands):
 *   lo: B2, B3, B4, B5, B7, B12, B14, B29, B30, B46 (0x000020003000285e)
 *   hi: B66 (0x0000000000000002)
 * Prevents MPSS rflte_dm_rx.c:7331 crash on uncalibrated roaming bands.
 */
static constexpr uint64_t kIOQcomBbDefaultLteBandMaskLo = 0x000020003000285eULL;
static constexpr uint64_t kIOQcomBbDefaultLteBandMaskHi = 0x0000000000000002ULL;
static constexpr uint32_t kIOQcomBbDefaultSrvDomainPref = 1u; /* PS_ONLY */
static constexpr uint32_t kIOQcomBbDefaultUsageSetting  = 2u; /* DATA_CENTRIC */

enum : uint32_t {
	kIOQcomBbQuirkLteBandClamp     = (1u << 0), /* Enforce calibrated LTE bands + PS_ONLY + DATA_CENTRIC */
	kIOQcomBbQuirkLgVssCommon      = (1u << 1), /* LG QMI_VSS_COMMON vendor quirks */
	kIOQcomBbQuirkZeroImeiFallback = (1u << 2), /* RAM-only all-zero IMEI fallback when DMS TLV 0x11 absent */
	kIOQcomBbQuirkImsIpv6Only      = (1u << 3), /* Rewrite "ims" APN IPv4v6 -> IPv6 for VoLTE */
	kIOQcomBbQuirkDefaults         = kIOQcomBbQuirkLteBandClamp |
	                                 kIOQcomBbQuirkLgVssCommon |
	                                 kIOQcomBbQuirkZeroImeiFallback |
	                                 kIOQcomBbQuirkImsIpv6Only,
};

struct IOQcomBbBoardPolicy {
	uint64_t lteBandMaskLo;
	uint64_t lteBandMaskHi;
	uint32_t srvDomainPref;
	uint32_t usageSetting;
	uint32_t quirkFlags;
};

static inline uint32_t
ioQcomBbPolRd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
ioQcomBbPolRd64(const uint8_t *p)
{
	return (uint64_t)ioQcomBbPolRd32(p) | ((uint64_t)ioQcomBbPolRd32(p + 4u) << 32);
}

static inline void
ioQcomBbPolWr64(uint8_t *p, uint64_t v)
{
	for (uint32_t i = 0u; i < 8u; ++i) {
		p[i] = (uint8_t)((v >> (i * 8u)) & 0xffu);
	}
}

static inline void
ioQcomBbPolicyInitDefault(IOQcomBbBoardPolicy *p)
{
	if (!p) return;
	p->lteBandMaskLo = kIOQcomBbDefaultLteBandMaskLo;
	p->lteBandMaskHi = kIOQcomBbDefaultLteBandMaskHi;
	p->srvDomainPref = kIOQcomBbDefaultSrvDomainPref;
	p->usageSetting  = kIOQcomBbDefaultUsageSetting;
	p->quirkFlags    = kIOQcomBbQuirkDefaults;
}

/*
 * Overlay optional ADT properties from /arm-io/baseband onto an initialized policy:
 *   - calibrated-lte-bands : 16 bytes (<2Q>: lo, hi); must be non-zero to override
 *   - srv-domain-pref      : 4 bytes (<I>); 0..2
 *   - usage-setting        : 4 bytes (<I>); 0..2
 *   - baseband-quirks      : 4 bytes (<I>); bitmask of kIOQcomBbQuirk*
 * Absent or malformed blobs safely preserve existing defaults.
 */
static inline void
ioQcomBbPolicyApplyAdtBlobs(IOQcomBbBoardPolicy *p,
    const uint8_t *bandBlob, uint32_t bandLen,
    const uint8_t *domBlob, uint32_t domLen,
    const uint8_t *usageBlob, uint32_t usageLen,
    const uint8_t *quirkBlob, uint32_t quirkLen)
{
	if (!p) return;
	if (bandBlob && bandLen == 16u) {
		uint64_t lo = ioQcomBbPolRd64(bandBlob + 0u);
		uint64_t hi = ioQcomBbPolRd64(bandBlob + 8u);
		if ((lo | hi) != 0ULL) {
			p->lteBandMaskLo = lo;
			p->lteBandMaskHi = hi;
		}
	}
	if (domBlob && domLen == 4u) {
		uint32_t dom = ioQcomBbPolRd32(domBlob);
		if (dom <= 2u) {
			p->srvDomainPref = dom;
		}
	}
	if (usageBlob && usageLen == 4u) {
		uint32_t u = ioQcomBbPolRd32(usageBlob);
		if (u <= 2u) {
			p->usageSetting = u;
		}
	}
	if (quirkBlob && quirkLen == 4u) {
		p->quirkFlags = ioQcomBbPolRd32(quirkBlob);
	}
}

/*
 * Check whether a NAS SYS_SEL_PREF_IND (0x0034) diverges from the board policy
 * (uncalibrated LTE bands in TLV 0x15 or extended 32B TLV 0x23, or wrong srv_domain
 * in TLV 0x18 / usage_setting in TLV 0x1F).
 */
static inline bool
ioQcomBbPolicyNeedsSysSelClamp(const IOQcomBbBoardPolicy *p,
    const uint8_t *v15, uint32_t v15Len,
    const uint8_t *v23, uint32_t v23Len,
    const uint8_t *v18, uint32_t v18Len,
    const uint8_t *v1f, uint32_t v1fLen)
{
	if (!p || (p->quirkFlags & kIOQcomBbQuirkLteBandClamp) == 0u) {
		return false;
	}
	if (v15 && v15Len == 8u) {
		uint64_t bands = ioQcomBbPolRd64(v15);
		if ((bands & ~p->lteBandMaskLo) != 0ULL) return true;
	}
	if (v23 && v23Len == 32u) {
		uint64_t lo = ioQcomBbPolRd64(v23 + 0u);
		uint64_t hi = ioQcomBbPolRd64(v23 + 8u);
		uint64_t w2 = ioQcomBbPolRd64(v23 + 16u);
		uint64_t w3 = ioQcomBbPolRd64(v23 + 24u);
		if ((lo & ~p->lteBandMaskLo) != 0ULL ||
		    (hi & ~p->lteBandMaskHi) != 0ULL ||
		    w2 != 0ULL || w3 != 0ULL) {
			return true;
		}
	}
	if (v18 && v18Len == 4u) {
		if (ioQcomBbPolRd32(v18) != p->srvDomainPref) return true;
	}
	if (v1f && v1fLen == 4u) {
		if (ioQcomBbPolRd32(v1f) != p->usageSetting) return true;
	}
	return false;
}

static inline void
ioQcomBbPolicyFillBandExt32(const IOQcomBbBoardPolicy *p, uint8_t ext32[32])
{
	if (!ext32) return;
	memset(ext32, 0, 32u);
	if (!p) return;
	ioQcomBbPolWr64(ext32 + 0u, p->lteBandMaskLo);
	ioQcomBbPolWr64(ext32 + 8u, p->lteBandMaskHi);
}

#endif /* IOQCOM_BASEBAND_POLICY_H */
