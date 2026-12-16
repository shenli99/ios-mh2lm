/* Active SMB5 USBIN input-current-limit (ICL) policy for MH2LM (0227).
 *
 * Pure state machine: zero IOKit, MMIO, timer, or global service state.
 * Modeled on LineageOS sm8150 smb5-lib.c (set_sdp_current + smblib_icl_override):
 *   - On PC USB SDP ports (APSD SDP, or active USB gadget enumeration),
 *     apply SW_OVERRIDE_USB51_MODE (0x1366, 0x1342=1, 0x1365 bit4=0) at
 *     host-granted current (100/150/500/900 mA), eliminating ABL's 1500 mA
 *     USBIN collapse / usbin-uv oscillation on weak PC ports.
 *   - On dedicated/high-current chargers (DCP/CDP/OCP/QC2/QC3) or Type-C
 *     1.5A/3.0A non-SDP ports, release SW override to HW_AUTO_MODE so native
 *     PM8150B AICL/HC charging operates unrestricted.
 *   - On VBUS detach, release any active SW override to HW_AUTO_MODE so the
 *     next plug-in starts clean.
 *   - On bounded consecutive failures (SCB_ICL_MAX_FAILURES = 3), latch
 *     failed=true so active ICL fails safe without ever disrupting core
 *     charging/thermal/watchdog safety in sweet_charge_basic.h.
 */
#ifndef SWEET_BATT_ICL_H
#define SWEET_BATT_ICL_H

#include "sweet_battery_runtime.h"
#include "sweet_charge_basic.h"

#define SCB_ICL_MAX_FAILURES 3u

enum SweetBattUsbCurState : uint32_t {
	SB_USB_CUR_NONE         = 0u,
	SB_USB_CUR_UNCONFIGURED = 1u,
	SB_USB_CUR_CONFIGURED   = 2u,
	SB_USB_CUR_SUSPENDED    = 3u,
};

enum SweetBattIclMode : uint32_t {
	SB_ICL_MODE_KEEP    = 0u,
	SB_ICL_MODE_USB51   = 1u,
	SB_ICL_MODE_HW_AUTO = 2u,
};

enum SweetBattIclStep : uint32_t {
	SB_ICL_STEP_IDLE     = 0u,
	SB_ICL_STEP_APPLIED  = 1u,
	SB_ICL_STEP_RELEASED = 2u,
	SB_ICL_STEP_ERROR    = 3u,
};

struct SweetBattIclDecision {
	enum SweetBattIclMode mode;
	unsigned ma;
	enum SweetBattSourceType source;
};

struct SweetBattIclState {
	enum SweetBattIclMode appliedMode;
	unsigned appliedMa;
	unsigned updates;
	unsigned releases;
	unsigned failures;
	bool failed;
	int lastError;
	uint64_t programmedNs;
};

/* Downward quantization to valid PM8150B USB51 steps (never rounds up). */
static inline unsigned
sb_icl_quantize_usb51(unsigned ma)
{
	if (ma >= 900u) return 900u;
	if (ma >= 500u) return 500u;
	if (ma >= 150u) return 150u;
	return 100u;
}

static inline unsigned
sb_icl_usb51_opts(unsigned ma)
{
	switch (ma) {
	case 100u: return 0x00u;
	case 150u: return 0x04u;
	case 500u: return 0x02u;
	case 900u: return 0x06u;
	default:   return 0x00u;
	}
}

static inline bool
sb_icl_hw_matches(const SweetBattIclDecision &want, const SweetBattSnapshot &s)
{
	if (!sb_valid(s, SB_MODE) || !sb_valid(s, SB_OVERRIDE) || !sb_valid(s, SB_LOAD)) {
		return false;
	}
	if (want.mode == SB_ICL_MODE_USB51) {
		unsigned opts = sb_icl_usb51_opts(want.ma);
		return ((s.raw[SB_MODE] & 0x07u) == opts) &&
		       ((s.raw[SB_OVERRIDE] & 0x01u) == 0x01u) &&
		       ((s.raw[SB_LOAD] & 0x10u) == 0x00u);
	}
	if (want.mode == SB_ICL_MODE_HW_AUTO) {
		return ((s.raw[SB_MODE] & 0x01u) == 0x01u) &&
		       ((s.raw[SB_OVERRIDE] & 0x01u) == 0x00u) &&
		       ((s.raw[SB_LOAD] & 0x10u) == 0x00u);
	}
	return true;
}

static inline SweetBattIclDecision
sb_icl_decide(const SweetBattIclState &c, const SweetBattSnapshot &s,
    uint32_t usbState, unsigned usbMaxMa, bool enabled, bool stopping)
{
	SweetBattIclDecision d = {SB_ICL_MODE_KEEP, 0u, SB_SOURCE_UNKNOWN};
	if (!enabled || stopping || c.failed) {
		return d;
	}
	if (!sb_valid(s, SB_USB)) {
		return d;
	}
	bool vbusPresent = (s.raw[SB_USB] & 0x10u) != 0u;
	bool usbConfigured = (usbState == SB_USB_CUR_CONFIGURED);
	if (!vbusPresent) {
		/* Unplugged: release any active SW override so the next plug-in starts clean. */
		bool hwOverridden = sb_valid(s, SB_OVERRIDE) && ((s.raw[SB_OVERRIDE] & 0x01u) != 0u);
		if (c.appliedMode == SB_ICL_MODE_USB51 || hwOverridden) {
			d.mode = SB_ICL_MODE_HW_AUTO;
		}
		return d;
	}

	SweetBattSourceType src = sb_source_type(s);
	d.source = src;

	/* Dedicated/high-current sources (DCP/CDP/OCP/QC2/QC3), or FLOAT wall bricks
	 * not enumerated by a USB host: let PM8150B HW auto/AICL run unrestricted. */
	if (src == SB_SOURCE_DCP || src == SB_SOURCE_CDP || src == SB_SOURCE_OCP ||
	    src == SB_SOURCE_QC2 || src == SB_SOURCE_QC3 ||
	    (src == SB_SOURCE_FLOAT && !usbConfigured)) {
		bool hwOverridden = sb_valid(s, SB_OVERRIDE) && ((s.raw[SB_OVERRIDE] & 0x01u) != 0u);
		if (c.appliedMode == SB_ICL_MODE_USB51 || hwOverridden) {
			d.mode = SB_ICL_MODE_HW_AUTO;
		}
		return d;
	}

	/* PC USB SDP (or FLOAT/UNKNOWN actively configured by a USB host): apply USB51 override.
	 * Note: UNCONFIGURED/SUSPENDED with src==UNKNOWN (e.g. VBUS rise on a wall charger before
	 * APSD completes) MUST NOT prematurely clamp to 100 mA USB51. */
	if (src == SB_SOURCE_SDP || usbConfigured) {
		d.mode = SB_ICL_MODE_USB51;
		if (usbState == SB_USB_CUR_CONFIGURED) {
			d.ma = sb_icl_quantize_usb51(usbMaxMa);
		} else if (usbState == SB_USB_CUR_UNCONFIGURED) {
			d.ma = sb_icl_quantize_usb51(usbMaxMa);
		} else if (usbState == SB_USB_CUR_SUSPENDED) {
			/* Keep SDP USB51 at 500 mA during host USB autosuspend so idle Linux/macOS
			 * USB ports still charge instead of starving the battery at 100 mA. */
			d.ma = 500u;
		} else {
			/* APSD SDP before gadget starts (first 15s of boot or sweetusb=0):
			 * cap to 500 mA USB51 immediately to stop ABL's 1500 mA VBUS collapse. */
			d.ma = 500u;
		}
		return d;
	}

	/* Type-C Rp 1.5A/3.0A without SDP/USB enumeration: release override if previously set. */
	SweetBattCc cc = sb_cc_status(s);
	if (!cc.reasons && (cc.rp == SB_RP_1P5 || cc.rp == SB_RP_3P0)) {
		bool hwOverridden = sb_valid(s, SB_OVERRIDE) && ((s.raw[SB_OVERRIDE] & 0x01u) != 0u);
		if (c.appliedMode == SB_ICL_MODE_USB51 || hwOverridden) {
			d.mode = SB_ICL_MODE_HW_AUTO;
		}
	}
	return d;
}

static inline SweetBattIclStep
sb_icl_step(SweetBattIclState &c, const SweetBattSnapshot &s, uint64_t now,
    uint32_t usbState, unsigned usbMaxMa, bool enabled, bool stopping,
    SweetChargeCommand cmd, void *ctx, SweetBattIclDecision *decisionOut)
{
	SweetBattIclDecision want = sb_icl_decide(c, s, usbState, usbMaxMa, enabled, stopping);
	if (decisionOut) {
		*decisionOut = want;
	}
	if (want.mode == SB_ICL_MODE_KEEP) {
		return SB_ICL_STEP_IDLE;
	}

	/* Steady-state check: 0 SPMI commands if already applied and hardware agrees. */
	bool observed = (s.startedNs > c.programmedNs);
	bool drift = (c.appliedMode == want.mode && c.appliedMa == want.ma);
	if (drift) {
		if (!observed) {
			return SB_ICL_STEP_IDLE;
		}
		if (sb_icl_hw_matches(want, s)) {
			c.failures = 0u;
			return SB_ICL_STEP_IDLE;
		}
		/* Hardware drifted under us (e.g. APSD rerun cleared 0x1342): bound retries. */
		if (++c.failures >= SCB_ICL_MAX_FAILURES) {
			c.failed = true;
			c.lastError = SWEET_SPMI_VERIFY;
			return SB_ICL_STEP_ERROR;
		}
	} else if (observed && sb_icl_hw_matches(want, s)) {
		c.appliedMode = want.mode;
		c.appliedMa = want.ma;
		c.programmedNs = now;
		c.failures = 0u;
		return SB_ICL_STEP_IDLE;
	}

	unsigned actual = 0u;
	int rc;
	if (want.mode == SB_ICL_MODE_USB51) {
		rc = cmd(ctx, SWEET_CHARGER_SDP_USB51_MA, want.ma, &actual);
		if (rc || actual != want.ma) {
			c.lastError = rc ? rc : SWEET_SPMI_VERIFY;
			if (++c.failures >= SCB_ICL_MAX_FAILURES) {
				c.failed = true;
			}
			return SB_ICL_STEP_ERROR;
		}
		c.appliedMode = SB_ICL_MODE_USB51;
		c.appliedMa = want.ma;
		c.programmedNs = now;
		c.lastError = 0;
		if (!drift) c.failures = 0u;
		++c.updates;
		return SB_ICL_STEP_APPLIED;
	}

	rc = cmd(ctx, SWEET_CHARGER_ICL_HW_AUTO, 1u, &actual);
	if (rc || actual != 1u) {
		c.lastError = rc ? rc : SWEET_SPMI_VERIFY;
		if (++c.failures >= SCB_ICL_MAX_FAILURES) {
			c.failed = true;
		}
		return SB_ICL_STEP_ERROR;
	}
	c.appliedMode = SB_ICL_MODE_HW_AUTO;
	c.appliedMa = 0u;
	c.programmedNs = now;
	c.lastError = 0;
	if (!drift) c.failures = 0u;
	++c.releases;
	return SB_ICL_STEP_RELEASED;
}

#endif /* SWEET_BATT_ICL_H */
