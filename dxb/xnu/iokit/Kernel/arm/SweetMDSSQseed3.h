/*
 * SM8150 MDSS VIG0 QSEED3 hardware bilinear scaling (1125x2436 -> 1080x2340)
 * and matching edge-to-edge touch coordinate normalization.
 *
 * Pure logic (zero IOKit/XNU dependencies) so host ASan/UBSan + mutation tests
 * verify every register value and coordinate transformation directly.
 *
 * Hardware register layout and bilinear filter bit definitions cross-verified
 * against LG Lineage SM8150 SDE driver:
 *   - drivers/gpu/drm/msm/sde/sde_hw_util.c (sde_hw_setup_scaler3, sde_init_scaler_blk)
 *   - drivers/gpu/drm/msm/sde/sde_plane.c   (_sde_plane_setup_scaler3, PHASE_STEP_SHIFT=21)
 *   - drivers/gpu/drm/msm/sde/sde_hw_sspp.c (sde_hw_sspp_setup_pe_config)
 *   - drivers/gpu/drm/msm/sde/sde_hw_sspp.h (SDE_SCALE_BIL=3, SDE_SCALE_ALPHA_BIL=1)
 *   - arch/arm64/boot/dts/qcom/sm8150-sde.dtsi (qseed-off=0xa00 inside VIG0 0x0ae05000)
 */
#ifndef SWEET_MDSS_QSEED3_H
#define SWEET_MDSS_QSEED3_H

#include <stdint.h>

enum : uint32_t {
	kSweetQseed3BlockOffset       = 0x0a00u,
	kSweetQseed3RegHwVersion      = 0x0a00u,
	kSweetQseed3RegOpMode         = 0x0a04u,
	kSweetQseed3RegPhaseInit      = 0x0a0cu, /* Legacy v1.0.2 (hwVersion == 0x1002) */
	kSweetQseed3RegPhaseStepYH    = 0x0a10u,
	kSweetQseed3RegPhaseStepYV    = 0x0a14u,
	kSweetQseed3RegPhaseStepUvH   = 0x0a18u,
	kSweetQseed3RegPhaseStepUvV   = 0x0a1cu,
	kSweetQseed3RegPreload        = 0x0a20u,
	kSweetQseed3RegSrcSizeYRgbA   = 0x0a40u,
	kSweetQseed3RegSrcSizeUv      = 0x0a44u,
	kSweetQseed3RegDstSize        = 0x0a48u,
	kSweetQseed3RegPhaseInitYH    = 0x0a90u, /* QSEED3 v1.0.3+ (SM8150) */
	kSweetQseed3RegPhaseInitYV    = 0x0a94u,
	kSweetQseed3RegPhaseInitUvH   = 0x0a98u,
	kSweetQseed3RegPhaseInitUvV   = 0x0a9cu,

	kSweetQseed3VersionLegacy1002 = 0x1002u,
	kSweetQseed3VersionQseed4     = 0x3000u,

	kSweetQseed3PhaseStepShift    = 21u,
	kSweetQseed3FilterBil         = 3u, /* SDE_SCALE_BIL */
	kSweetQseed3AlphaFilterBil    = 1u, /* SDE_SCALE_ALPHA_BIL */
	kSweetQseed3PreloadH          = 4u, /* QSEED3_DEFAULT_PRELOAD_H */
	kSweetQseed3PreloadV          = 3u, /* QSEED3_DEFAULT_PRELOAD_V (< 0x3000) */
	kSweetQseed4PreloadV          = 2u, /* QSEED4_DEFAULT_PRELOAD_V (>= 0x3000) */

	kSweetLogicalW                = 1125u,
	kSweetLogicalH                = 2436u,
	kSweetPanelW                  = 1080u,
	kSweetPanelH                  = 2340u,
	kSweetLogicalSizeReg          = (kSweetLogicalH << 16) | kSweetLogicalW, /* 0x09840465 */
	kSweetPanelSizeReg            = (kSweetPanelH << 16) | kSweetPanelW,     /* 0x09240438 */
	kSweetLegacyCropXY            = (48u << 16) | 22u,                       /* 0x00300016 */
};

struct SweetMDSSQseed3Regs {
	uint32_t srcSize;       /* SSPP_SRC_SIZE, SW_PIX_EXT_REQ, QSEED3_SRC_SIZE_Y_RGB_A/UV */
	uint32_t srcXY;         /* SSPP_SRC_XY (always 0 when scaling full canvas) */
	uint32_t outSize;       /* SSPP_OUT_SIZE, QSEED3_DST_SIZE */
	uint32_t phaseStepH;    /* QSEED3_PHASE_STEP_Y_H and UV_H */
	uint32_t phaseStepV;    /* QSEED3_PHASE_STEP_Y_V and UV_V */
	uint32_t preload;       /* QSEED3_PRELOAD */
	uint32_t opMode;        /* QSEED3_OP_MODE */
	bool     legacyVer1002; /* true iff hwVersion == 0x1002 */
};

/*
 * Compute exact QSEED3 bilinear scaler registers for 8-bit non-DX BGRA8888
 * (SSPP_SRC_FORMAT = 0x237ff: RGB, !DX, alpha_enable=1).
 * Bilinear filter mode uses hardware built-in interpolation and needs zero LUT writes.
 */
static inline bool
sweetMdssComputeQseed3Bilinear(uint32_t srcW, uint32_t srcH,
    uint32_t dstW, uint32_t dstH, uint32_t hwVersion, SweetMDSSQseed3Regs *out)
{
	if (!out || srcW == 0u || srcH == 0u || dstW == 0u || dstH == 0u ||
	    srcW > 0x1ffffu || srcH > 0x1ffffu || dstW > 0x1ffffu || dstH > 0x1ffffu) {
		return false;
	}

	/* Guard against degenerate scaling ratios (>4x downscale or >20x upscale). */
	if (srcW > dstW * 4u || srcH > dstH * 4u || dstW > srcW * 20u || dstH > srcH * 20u) {
		return false;
	}

	const uint64_t unit = 1ULL << kSweetQseed3PhaseStepShift;
	const uint32_t stepH = (uint32_t)((unit * (uint64_t)srcW) / (uint64_t)dstW);
	const uint32_t stepV = (uint32_t)((unit * (uint64_t)srcH) / (uint64_t)dstH);
	if (stepH == 0u || stepV == 0u || stepH > 0xffffffu || stepV > 0xffffffu) {
		return false;
	}

	const uint32_t preloadH = kSweetQseed3PreloadH;
	const uint32_t preloadV = (hwVersion >= kSweetQseed3VersionQseed4)
	    ? kSweetQseed4PreloadV : kSweetQseed3PreloadV;
	const bool legacy1002 = (hwVersion == kSweetQseed3VersionLegacy1002);

	/*
	 * Matches sde_hw_setup_scaler3() in sde_hw_util.c:
	 *   BIT(0)                       : enable
	 *   (SDE_SCALE_BIL & 3) << 16    : y_rgb_filter_cfg = 3 (bilinear)
	 *   BIT(31)                      : blend_cfg = 1
	 *   BIT(14)                      : !SDE_FORMAT_IS_DX (8-bit BGRA8888)
	 *   BIT(10)                      : format->alpha_enable (SRCC3_EN in 0x237ff)
	 *   alpha_filter_cfg = 1 (BIL)   : << 30 for v1.0.2, << 29 for v1.0.3+ (SM8150)
	 */
	uint32_t op = (1u << 0) |
	    ((kSweetQseed3FilterBil & 0x3u) << 16) |
	    (1u << 31) |
	    (1u << 14) |
	    (1u << 10);
	if (legacy1002) {
		op |= (kSweetQseed3AlphaFilterBil & 0x1u) << 30;
	} else {
		op |= (kSweetQseed3AlphaFilterBil & 0x3u) << 29;
	}

	out->srcSize       = ((srcH & 0xffffu) << 16) | (srcW & 0xffffu);
	out->srcXY         = 0u;
	out->outSize       = ((dstH & 0xffffu) << 16) | (dstW & 0xffffu);
	out->phaseStepH    = stepH & 0xffffffu;
	out->phaseStepV    = stepV & 0xffffffu;
	out->preload       = (preloadH & 0x7fu) |
	    ((preloadV & 0x7fu) << 8) |
	    ((preloadH & 0x7fu) << 16) |
	    ((preloadV & 0x7fu) << 24);
	out->opMode        = op;
	out->legacyVer1002 = legacy1002;
	return true;
}

/*
 * Normalize physical panel pixel coordinates (x in [0, panelW-1], y in [0, panelH-1])
 * into 16.16 fixed-point [0, 1) digitizer coordinates for iOS backboardd.
 *
 * When QSEED3 full-screen scaling is active (1125x2436 mapped edge-to-edge onto
 * 1080x2340), normalized coordinates divide directly by panelW/panelH so physical
 * edges map to [0, 1) of the logical canvas. In legacy crop mode, panel coordinates
 * shift by (offX, offY) into logicalW x logicalH.
 */
static inline void
sweetHidNormalizeTouch(int x, int y, uint32_t panelW, uint32_t panelH,
    uint32_t logicalW, uint32_t logicalH, int32_t offX, int32_t offY,
    bool qseedScaled, int32_t *nxOut, int32_t *nyOut)
{
	if (!nxOut || !nyOut || panelW == 0u || panelH == 0u ||
	    logicalW == 0u || logicalH == 0u) {
		return;
	}
	if (x < 0) x = 0;
	else if (x > (int)panelW - 1) x = (int)panelW - 1;
	if (y < 0) y = 0;
	else if (y > (int)panelH - 1) y = (int)panelH - 1;

	if (qseedScaled) {
		*nxOut = (int32_t)(((int64_t)x << 16) / (int64_t)panelW);
		*nyOut = (int32_t)(((int64_t)y << 16) / (int64_t)panelH);
	} else {
		*nxOut = (int32_t)(((int64_t)(x + offX) << 16) / (int64_t)logicalW);
		*nyOut = (int32_t)(((int64_t)(y + offY) << 16) / (int64_t)logicalH);
	}
}

#endif /* SWEET_MDSS_QSEED3_H */
