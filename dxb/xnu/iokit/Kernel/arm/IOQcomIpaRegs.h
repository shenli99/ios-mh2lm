/*
 * Qualcomm SM8150 (LG G8X mh2lm) IPA v4.1 + GSI v2.0 Hardware Register,
 * SRAM Partition, Endpoint, and Immediate Command Definitions (B3).
 *
 * Pure C++ header (zero IOKit / MMIO dependencies) so every offset, SRAM canary
 * boundary, GSI TRE, and immediate command encoder runs directly under host
 * ASan/UBSan + mutation testing.
 *
 * Verified against:
 *   - android_kernel_lge_sm8150/arch/arm64/boot/dts/qcom/sm8150-mh2lm_common.dtsi
 *   - android_kernel_lge_sm8150/arch/arm64/boot/dts/qcom/sm8150.dtsi
 *   - android_kernel_lge_sm8150/drivers/platform/msm/ipa/ipa_v3/ipa_utils.c (ipa_4_1_mem_part)
 *   - android_kernel_lge_sm8150/drivers/platform/msm/ipa/ipa_v3/ipahal/ipahal_i.h
 *   - android_kernel_lge_sm8150/drivers/platform/msm/gsi/gsi.h & gsi_reg_v1.h
 *   - hotdog-linux-bringup IPA v4.1 patches (0144..0146)
 */
#ifndef IOQCOM_IPA_REGS_H
#define IOQCOM_IPA_REGS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

enum : uint64_t {
	/* LG G8X (mh2lm) SM8150 physical regions & carve-outs. */
	kIOQcomIpaRegBasePa        = 0x01e40000ULL,
	kIOQcomIpaRegSize          = 0x00007000ULL,
	kIOQcomIpaSramBasePa       = 0x01e47000ULL,
	kIOQcomIpaSramWindowSize   = 0x00004000ULL,
	kIOQcomIpaSramHwSize       = 0x00002800ULL, /* 10 KiB HW limit on IPA v4.1 */
	kIOQcomIpaGsiBasePa        = 0x01e04000ULL,
	kIOQcomIpaGsiSize          = 0x00028000ULL,

	/* Strict LG G8X (+18 MiB shifted) IPA firmware & IMEM regions. */
	kIOQcomIpaFwCarvePa        = 0x99900000ULL,
	kIOQcomIpaFwCarveSize      = 0x00010000ULL, /* 64 KiB */
	kIOQcomIpaGsiCarvePa       = 0x99910000ULL,
	kIOQcomIpaGsiCarveSize     = 0x00005000ULL, /* 20 KiB */
	kIOQcomIpaImemPa           = 0x146bd000ULL, /* LG G8X sm8150.dtsi:3689 */
	kIOQcomIpaImemSize         = 0x00002000ULL, /* 8 KiB */

	/* AP Stage-1 IOVA allocator window (sm8150.dtsi:3687). */
	kIOQcomIpaIovaBase         = 0x20000000ULL,
	kIOQcomIpaIovaSize         = 0x40000000ULL,
};

enum : uint32_t {
	kIOQcomIpaAbiVersion       = 1u,

	/* GICv3 INTIDs (SPI + 32). */
	kIOQcomIpaIntidIpa         = 343u, /* GIC_SPI 311, EDGE_RISING */
	kIOQcomIpaIntidGsi         = 464u, /* GIC_SPI 432, LEVEL_HIGH  */

	/* apps_smmu Stream IDs (strictly separate mask=0 SMRs on SM8150 HYP!). */
	kIOQcomIpaSmmuSidAp        = 0x520u,
	kIOQcomIpaSmmuSidUc        = 0x522u,

	/* SMEM & SMP2P definitions (sm8150.dtsi + ipa_i.h:232,306). */
	kIOQcomIpaSmemFilterItem   = 497u,
	kIOQcomIpaSmemFilterSize   = 0x2000u, /* IPA_SMEM_SIZE = 8 KiB */
	kIOQcomIpaSmp2pInClkQuery  = (1u << 0),
	kIOQcomIpaSmp2pInSetupRdy  = (1u << 1),
	kIOQcomIpaSmp2pOutClkValid = (1u << 0),
	kIOQcomIpaSmp2pOutClkOn    = (1u << 1),
	kIOQcomIpaSmp2pOutBoth     = (kIOQcomIpaSmp2pOutClkValid | kIOQcomIpaSmp2pOutClkOn),

	/* IPA v4.1 registers (offsets from ipa-reg 0x01E40000). */
	kIOQcomIpaRegVersion             = 0x0034u,
	kIOQcomIpaRegCompCfg             = 0x003cu,
	kIOQcomIpaRegClkonCfg            = 0x0044u,
	kIOQcomIpaRegRoute               = 0x0048u,
	kIOQcomIpaRegSharedMemSize       = 0x0054u,
	kIOQcomIpaRegQsbMaxWrites        = 0x0074u,
	kIOQcomIpaRegQsbMaxReads         = 0x0078u,
	kIOQcomIpaRegStateAggrActive     = 0x00b4u,
	kIOQcomIpaRegFiltRoutHashEn      = 0x0148u,
	kIOQcomIpaRegFiltRoutHashFlush   = 0x014cu,
	kIOQcomIpaRegBcr                 = 0x01d0u,
	kIOQcomIpaRegLocalPktProcCntxt   = 0x01e8u,
	kIOQcomIpaRegAggrForceClose      = 0x01ecu,
	kIOQcomIpaRegCounterCfg          = 0x01f0u,
	kIOQcomIpaRegTxCfg               = 0x01fcu,
	kIOQcomIpaRegFlavor0             = 0x0210u,
	kIOQcomIpaRegIdleIndicationCfg   = 0x0220u,
	kIOQcomIpaRegSrcRsrcGrp01Base    = 0x0400u, /* + 0x20 * n (n = 0..4) */
	kIOQcomIpaRegSrcRsrcGrp23Base    = 0x0404u, /* + 0x20 * n (n = 0..4) */
	kIOQcomIpaRegDstRsrcGrp01Base    = 0x0500u, /* + 0x20 * n (n = 0..1) */
	kIOQcomIpaRegDstRsrcGrp23Base    = 0x0504u, /* + 0x20 * n (n = 0..1) */
	kIOQcomIpaRegHpsFtchArbWeights   = 0x05a4u,

	/* Per-endpoint IPA v4.1 registers: base + 0x70 * epId. */
	kIOQcomIpaEndpStride             = 0x0070u,
	kIOQcomIpaEndpInitCtrlBase       = 0x0800u,
	kIOQcomIpaEndpInitCfgBase        = 0x0808u,
	kIOQcomIpaEndpInitNatBase        = 0x080cu,
	kIOQcomIpaEndpInitHdrBase        = 0x0810u,
	kIOQcomIpaEndpInitHdrExtBase     = 0x0814u,
	kIOQcomIpaEndpInitHdrMdMaskBase  = 0x0818u,
	kIOQcomIpaEndpInitModeBase       = 0x0820u,
	kIOQcomIpaEndpInitAggrBase       = 0x0824u,
	kIOQcomIpaEndpInitHolBlockEnBase = 0x082cu,
	kIOQcomIpaEndpInitHolBlockTmrBase= 0x0830u,
	kIOQcomIpaEndpInitDeaggrBase     = 0x0834u,
	kIOQcomIpaEndpInitRsrcGrpBase    = 0x0838u,
	kIOQcomIpaEndpInitSeqBase        = 0x083cu,
	kIOQcomIpaEndpStatusBase         = 0x0840u,
	kIOQcomIpaEndpFiltRoutHshCfgBase = 0x085cu,

	/* IPA EE=0 IRQ registers (offsets from ipa-reg 0x01E40000). */
	kIOQcomIpaRegIrqSttsEe0          = 0x3008u,
	kIOQcomIpaRegIrqEnEe0            = 0x300cu,
	kIOQcomIpaRegIrqClrEe0           = 0x3010u,
	kIOQcomIpaRegIrqEeUc0            = 0x301cu,
	kIOQcomIpaRegSuspendIrqInfoEe0   = 0x3030u,
	kIOQcomIpaRegSuspendIrqEnEe0     = 0x3034u,
	kIOQcomIpaRegSuspendIrqClrEe0    = 0x3038u,

	/* IPA EE=0 IRQ bits (ipa_interrupts.c:45-72). */
	kIOQcomIpaIrqUc0                 = (1u << 2),  /* uC event */
	kIOQcomIpaIrqUc1                 = (1u << 3),  /* uC response / INIT_COMPLETED */
	kIOQcomIpaIrqTxSuspend           = (1u << 14),

	/* IPA v4.1 init constants. */
	kIOQcomIpaCompCfgInitBits        = (1u << 7) | (1u << 8) | (1u << 15), /* 0x8180 */
	kIOQcomIpaClkonCfgInitVal        = (1u << 28) | (1u << 29),            /* 0x30000000 */
	kIOQcomIpaBcrV41Val              = 0x00000039u,
	kIOQcomIpaQsbMaxWritesV41        = 0x00000048u, /* DDR=8, PCIe=4 */
	kIOQcomIpaQsbMaxReadsV41         = 0x000000ccu, /* DDR=12, PCIe=12 */
	kIOQcomIpaCounterCfgV41          = (15u << 4),  /* 500 us granularity */
	kIOQcomIpaTxCfgPaMaskBit         = (1u << 12),
	kIOQcomIpaIdleDebounceVal        = 256u,
	kIOQcomIpaHashFlushAll           = 0x1111u,
	kIOQcomIpaCanaryWord             = 0xdeadbeefu,

	/* uC shared memory responseOp / eventOp at ipa-shared + 0x0000. */
	kIOQcomIpaUcShmCmdOpOff          = 0x0000u,
	kIOQcomIpaUcShmCmdParamsOff      = 0x0004u,
	kIOQcomIpaUcShmRespOpOff         = 0x000cu,
	kIOQcomIpaUcShmRespParamsOff     = 0x0010u,
	kIOQcomIpaUcShmEventOpOff        = 0x0014u,
	kIOQcomIpaUcShmEventParamsOff    = 0x0018u,
	kIOQcomIpaUcRespInitCompleted    = 1u,

	/*
	 * GSI v2.0 registers for SM8150 (gsi_reg_v1.h, EE = 0, offsets from 0x01E04000).
	 * CRITICAL: SM8150 EE=0 sits at +0x1C000..+0x1FFFF (NOT SM8250's +0x0F000/+0x12000!).
	 */
	kIOQcomGsiRegInterEe0ChIrq       = 0x0c018u,
	kIOQcomGsiRegInterEe0EvIrq       = 0x0c01cu,
	kIOQcomGsiRegInterEe0ChIrqMsk    = 0x0c020u,
	kIOQcomGsiRegInterEe0EvIrqMsk    = 0x0c024u,
	kIOQcomGsiRegInterEe0ChIrqClr    = 0x0c028u,
	kIOQcomGsiRegInterEe0EvIrqClr    = 0x0c02cu,

	kIOQcomGsiRegChCntxtBase         = 0x1c000u, /* + 0x80 * ch + 4 * n */
	kIOQcomGsiRegChQosOff            = 0x005cu,
	kIOQcomGsiRegChScratch0Off       = 0x0060u,
	kIOQcomGsiRegEvCntxtBase         = 0x1d000u, /* + 0x80 * ev + 4 * n */
	kIOQcomGsiRegChDoorbellBase      = 0x1e000u, /* + 0x08 * ch (LSB +0, MSB +4) */
	kIOQcomGsiRegEvDoorbellBase      = 0x1e100u, /* + 0x08 * ev (LSB +0, MSB +4) */

	kIOQcomGsiRegStatus              = 0x1f000u,
	kIOQcomGsiRegChCmd               = 0x1f008u,
	kIOQcomGsiRegEvCmd               = 0x1f010u,
	kIOQcomGsiRegHwParam2            = 0x1f040u,
	kIOQcomGsiRegCntxtTypeIrq        = 0x1f080u,
	kIOQcomGsiRegCntxtTypeIrqMsk     = 0x1f088u,
	kIOQcomGsiRegCntxtSrcChIrq       = 0x1f090u,
	kIOQcomGsiRegCntxtSrcEvIrq       = 0x1f094u,
	kIOQcomGsiRegCntxtSrcChIrqMsk    = 0x1f098u,
	kIOQcomGsiRegCntxtSrcEvIrqMsk    = 0x1f09cu,
	kIOQcomGsiRegCntxtSrcChIrqClr    = 0x1f0a0u,
	kIOQcomGsiRegCntxtSrcEvIrqClr    = 0x1f0a4u,
	kIOQcomGsiRegCntxtSrcIeobIrq     = 0x1f0b0u,
	kIOQcomGsiRegCntxtSrcIeobIrqMsk  = 0x1f0b8u,
	kIOQcomGsiRegCntxtSrcIeobIrqClr  = 0x1f0c0u,
	kIOQcomGsiRegCntxtGlobIrqStts    = 0x1f100u,
	kIOQcomGsiRegCntxtGlobIrqEn      = 0x1f108u,
	kIOQcomGsiRegCntxtGlobIrqClr     = 0x1f110u,
	kIOQcomGsiRegCntxtGsiIrqStts     = 0x1f118u,
	kIOQcomGsiRegCntxtGsiIrqEn       = 0x1f120u,
	kIOQcomGsiRegCntxtGsiIrqClr      = 0x1f128u,
	kIOQcomGsiRegCntxtIntset         = 0x1f180u,
	kIOQcomGsiRegCntxtMsiBaseLsb     = 0x1f188u,
	kIOQcomGsiRegCntxtMsiBaseMsb     = 0x1f18cu,
	kIOQcomGsiRegErrorLog            = 0x1f200u,
	kIOQcomGsiRegErrorLogClr         = 0x1f210u,

	/* GSI command opcodes & states. */
	kIOQcomGsiChCmdAlloc             = 0u,
	kIOQcomGsiChCmdStart             = 1u,
	kIOQcomGsiChCmdStop              = 2u,
	kIOQcomGsiChCmdReset             = 9u,
	kIOQcomGsiChCmdDealloc           = 10u,

	kIOQcomGsiEvCmdAlloc             = 0u,
	kIOQcomGsiEvCmdReset             = 9u,
	kIOQcomGsiEvCmdDealloc           = 10u,

	kIOQcomGsiStateNotAlloc          = 0u,
	kIOQcomGsiStateAllocated         = 1u,
	kIOQcomGsiStateStarted           = 2u,
	kIOQcomGsiStateStopped           = 3u,

	/* GSI type IRQ bits (EE_0_CNTXT_TYPE_IRQ). */
	kIOQcomGsiIrqTypeChCtrl          = (1u << 0),
	kIOQcomGsiIrqTypeEvCtrl          = (1u << 1),
	kIOQcomGsiIrqTypeGlobEe          = (1u << 2),
	kIOQcomGsiIrqTypeIeob            = (1u << 3),
	kIOQcomGsiIrqTypeInterEeCh       = (1u << 4),
	kIOQcomGsiIrqTypeInterEeEv       = (1u << 5),
	kIOQcomGsiIrqTypeGeneral         = (1u << 6),
	kIOQcomGsiIrqTypeAll             = 0x7fu,

	/* GSI TRE / Event element geometry (16 bytes each). */
	kIOQcomGsiElemSize               = 16u,
	kIOQcomGsiProtGpi                = 2u,
	kIOQcomGsiReTypeXfer             = 0x2u,
	kIOQcomGsiReTypeImmdCmd          = 0x3u,
	kIOQcomGsiReTypeNop              = 0x4u,
	kIOQcomGsiTreFlagChain           = (1u << 0),
	kIOQcomGsiTreFlagIeob            = (1u << 8),
	kIOQcomGsiTreFlagIeot            = (1u << 9),
	kIOQcomGsiTreFlagBei             = (1u << 10),
	kIOQcomGsiCmdTimeoutMs           = 1000u, /* 1 s hard timeout to prevent SSR deadlock */

	/* IPA Immediate Command opcodes (ipahal_i.h). */
	kIOQcomIpaImmCmdIpV4FilterInit   = 3u,
	kIOQcomIpaImmCmdIpV6FilterInit   = 4u,
	kIOQcomIpaImmCmdIpV4RoutingInit  = 7u,
	kIOQcomIpaImmCmdIpV6RoutingInit  = 8u,
	kIOQcomIpaImmCmdHdrInitLocal     = 9u,
	kIOQcomIpaImmCmdRegisterWrite    = 12u,
	kIOQcomIpaImmCmdDmaSharedMem     = 19u,

	/* SM8150 IPA v4.1 endpoint & GSI channel assignments (EE=0 AP + EE=1 Modem refs). */
	kIOQcomIpaEpApModemTx            = 2u,
	kIOQcomIpaChApModemTx            = 3u,
	kIOQcomIpaEpModemApTx            = 3u,
	kIOQcomIpaEpApCmdTx              = 5u,
	kIOQcomIpaChApCmdTx              = 4u,
	kIOQcomIpaEpApLanRx              = 10u,
	kIOQcomIpaChApLanRx              = 5u,
	kIOQcomIpaEpApModemRx            = 11u,
	kIOQcomIpaChApModemRx            = 6u,
	kIOQcomIpaEpModemApRx            = 13u,

	kIOQcomIpaApChanCount            = 4u,
	kIOQcomIpaRouteEntryCount        = 15u, /* modem 0..7, apps 8..14 */
	kIOQcomIpaModemRouteHi           = 7u,
	/* SM8150 filtering endpoints: ep 2 (AP_MODEM_TX) + ep 3 (MODEM_AP_TX). */
	kIOQcomIpaFilteredEpMask         = (1u << kIOQcomIpaEpApModemTx) | (1u << kIOQcomIpaEpModemApTx),
	kIOQcomIpaFilterEntryCount       = 3u,  /* 1 bitmap + 2 filtering endpoints = 24 B */
};

/*
 * Exact LG G8X SM8150 IPA v4.1 SRAM partition offsets (ipa_4_1_mem_part,
 * android_kernel_lge_sm8150/drivers/platform/msm/ipa/ipa_v3/ipa_utils.c:3189-3278).
 * All offsets are relative to (ipa-shared + smem_restricted_bytes).
 */
enum : uint32_t {
	kIOQcomIpaMemUcSharedOff         = 0x0000u,
	kIOQcomIpaMemUcSharedSize        = 0x0080u,
	kIOQcomIpaMemUcInfoOff           = 0x0080u,
	kIOQcomIpaMemUcInfoSize          = 0x0200u,
	kIOQcomIpaMemStartOff            = 0x0280u, /* Never zero < 0x280 (uC area!) */

	kIOQcomIpaMemV4FltHashOff        = 0x0288u,
	kIOQcomIpaMemV4FltHashSize       = 0x0078u,
	kIOQcomIpaMemV4FltNhashOff       = 0x0308u,
	kIOQcomIpaMemV4FltNhashSize      = 0x0078u,
	kIOQcomIpaMemV6FltHashOff        = 0x0388u,
	kIOQcomIpaMemV6FltHashSize       = 0x0078u,
	kIOQcomIpaMemV6FltNhashOff       = 0x0408u,
	kIOQcomIpaMemV6FltNhashSize      = 0x0078u,

	kIOQcomIpaMemV4RtHashOff         = 0x0488u,
	kIOQcomIpaMemV4RtHashSize        = 0x0078u,
	kIOQcomIpaMemV4RtNhashOff        = 0x0508u,
	kIOQcomIpaMemV4RtNhashSize       = 0x0078u,
	kIOQcomIpaMemV6RtHashOff         = 0x0588u,
	kIOQcomIpaMemV6RtHashSize        = 0x0078u,
	kIOQcomIpaMemV6RtNhashOff        = 0x0608u,
	kIOQcomIpaMemV6RtNhashSize       = 0x0078u,

	kIOQcomIpaMemModemHdrOff         = 0x0688u,
	kIOQcomIpaMemModemHdrSize        = 0x0140u,
	kIOQcomIpaMemModemProcCtxOff     = 0x07d0u,
	kIOQcomIpaMemModemProcCtxSize    = 0x0200u,
	kIOQcomIpaMemApProcCtxOff        = 0x09d0u,
	kIOQcomIpaMemApProcCtxSize       = 0x0200u,
	kIOQcomIpaMemPdnConfigOff        = 0x0bd8u,
	kIOQcomIpaMemPdnConfigSize       = 0x0050u,
	kIOQcomIpaMemStatsQuotaQ6Off     = 0x0c30u,
	kIOQcomIpaMemStatsQuotaQ6Size    = 0x0060u,
	kIOQcomIpaMemStatsTethOff        = 0x0c90u,
	kIOQcomIpaMemStatsTethSize       = 0x0140u,
	kIOQcomIpaMemStatsFltV4Off       = 0x0dd0u,
	kIOQcomIpaMemStatsFltV4Size      = 0x0180u,
	kIOQcomIpaMemStatsFltV6Off       = 0x0f50u,
	kIOQcomIpaMemStatsFltV6Size      = 0x0180u,
	kIOQcomIpaMemStatsRtV4Off        = 0x10d0u,
	kIOQcomIpaMemStatsRtV4Size       = 0x0180u,
	kIOQcomIpaMemStatsRtV6Off        = 0x1250u,
	kIOQcomIpaMemStatsRtV6Size       = 0x0180u,
	kIOQcomIpaMemStatsDropOff        = 0x13d0u,
	kIOQcomIpaMemStatsDropSize       = 0x0020u,
	kIOQcomIpaMemModemOff            = 0x13f0u,
	kIOQcomIpaMemModemSize           = 0x100cu,
	kIOQcomIpaMemUcDescRamOff        = 0x2400u,
	kIOQcomIpaMemUcDescRamSize       = 0x0400u,
	kIOQcomIpaMemEndOff              = 0x2800u,
};

/* SM8150 IPA v4.1 resource group limits (ipa_data-v4.1.c:183-268 & ipa_utils.c:496). */
static const uint32_t kIOQcomIpaSrcRsrcGrp01[5] = {
	0x3f013f01u, 0x0a0a0a0au, 0x0e0e0c0cu, 0x3f003f00u, 0x14140e0eu,
};
static const uint32_t kIOQcomIpaSrcRsrcGrp23[5] = {
	0x3f010000u, 0x08080000u, 0x08080000u, 0x3f003f00u, 0x0e0e0000u,
};
static const uint32_t kIOQcomIpaDstRsrcGrp01[2] = {
	0x04040404u, 0x3f013f02u,
};
static const uint32_t kIOQcomIpaDstRsrcGrp23[2] = {
	0x02020303u, 0x02000201u,
};

struct IOQcomIpaSramRegion {
	uint32_t offset;
	uint32_t size;
	uint8_t  canariesBefore; /* 0, 1, or 2 32-bit 0xDEADBEEF words immediately before offset */
	bool     zeroOnInit;
};

static const IOQcomIpaSramRegion kIOQcomIpaV41SramRegions[] = {
	{ kIOQcomIpaMemV4FltHashOff,     kIOQcomIpaMemV4FltHashSize,     2u, true  },
	{ kIOQcomIpaMemV4FltNhashOff,    kIOQcomIpaMemV4FltNhashSize,    2u, true  },
	{ kIOQcomIpaMemV6FltHashOff,     kIOQcomIpaMemV6FltHashSize,     2u, true  },
	{ kIOQcomIpaMemV6FltNhashOff,    kIOQcomIpaMemV6FltNhashSize,    2u, true  },
	{ kIOQcomIpaMemV4RtHashOff,      kIOQcomIpaMemV4RtHashSize,      2u, true  },
	{ kIOQcomIpaMemV4RtNhashOff,     kIOQcomIpaMemV4RtNhashSize,     2u, true  },
	{ kIOQcomIpaMemV6RtHashOff,      kIOQcomIpaMemV6RtHashSize,      2u, true  },
	{ kIOQcomIpaMemV6RtNhashOff,     kIOQcomIpaMemV6RtNhashSize,     2u, true  },
	{ kIOQcomIpaMemModemHdrOff,      kIOQcomIpaMemModemHdrSize,      2u, true  },
	{ kIOQcomIpaMemModemProcCtxOff,  kIOQcomIpaMemModemProcCtxSize,  2u, true  },
	{ kIOQcomIpaMemApProcCtxOff,     kIOQcomIpaMemApProcCtxSize,     0u, true  },
	{ kIOQcomIpaMemPdnConfigOff,     kIOQcomIpaMemPdnConfigSize,     2u, true  },
	{ kIOQcomIpaMemStatsQuotaQ6Off,  kIOQcomIpaMemStatsQuotaQ6Size,  2u, true  },
	{ kIOQcomIpaMemStatsTethOff,     kIOQcomIpaMemStatsTethSize,     0u, true  },
	{ kIOQcomIpaMemStatsFltV4Off,    kIOQcomIpaMemStatsFltV4Size,    0u, true  },
	{ kIOQcomIpaMemStatsFltV6Off,    kIOQcomIpaMemStatsFltV6Size,    0u, true  },
	{ kIOQcomIpaMemStatsRtV4Off,     kIOQcomIpaMemStatsRtV4Size,     0u, true  },
	{ kIOQcomIpaMemStatsRtV6Off,     kIOQcomIpaMemStatsRtV6Size,     0u, true  },
	{ kIOQcomIpaMemStatsDropOff,     kIOQcomIpaMemStatsDropSize,     0u, true  },
	{ kIOQcomIpaMemModemOff,         kIOQcomIpaMemModemSize,         0u, true  },
	{ kIOQcomIpaMemUcDescRamOff,     kIOQcomIpaMemUcDescRamSize,     1u, false },
};

static constexpr uint32_t kIOQcomIpaV41SramRegionCount =
    (uint32_t)(sizeof(kIOQcomIpaV41SramRegions) / sizeof(kIOQcomIpaV41SramRegions[0]));

struct IOQcomIpaApChanSpec {
	const char *name;
	uint8_t     epId;
	uint8_t     chId;
	uint8_t     evId;
	bool        towardIpa; /* true = TX (DIR=1), false = RX (DIR=0) */
	uint16_t    treCount;  /* power of two, ring bytes = treCount * 16 */
	uint16_t    evCount;
	uint8_t     rsrcGrp;
};

static const IOQcomIpaApChanSpec kIOQcomIpaApChans[kIOQcomIpaApChanCount] = {
	{ "ap-cmd-tx",   kIOQcomIpaEpApCmdTx,   kIOQcomIpaChApCmdTx,   0u, true,  64u,  64u,  1u },
	{ "ap-lan-rx",   kIOQcomIpaEpApLanRx,   kIOQcomIpaChApLanRx,   1u, false, 64u,  64u,  1u },
	{ "ap-modem-tx", kIOQcomIpaEpApModemTx, kIOQcomIpaChApModemTx, 2u, true,  128u, 128u, 1u },
	{ "ap-modem-rx", kIOQcomIpaEpApModemRx, kIOQcomIpaChApModemRx, 3u, false, 128u, 128u, 1u },
};

/* Pure LE helpers (no unaligned / packed UB). */
static inline void
ioQcomIpaPutLe16(uint8_t *dst, uint16_t v)
{
	dst[0] = (uint8_t)(v & 0xffu);
	dst[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
ioQcomIpaPutLe32(uint8_t *dst, uint32_t v)
{
	dst[0] = (uint8_t)(v & 0xffu);
	dst[1] = (uint8_t)((v >> 8) & 0xffu);
	dst[2] = (uint8_t)((v >> 16) & 0xffu);
	dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void
ioQcomIpaPutLe64(uint8_t *dst, uint64_t v)
{
	ioQcomIpaPutLe32(dst, (uint32_t)(v & 0xffffffffULL));
	ioQcomIpaPutLe32(dst + 4, (uint32_t)(v >> 32));
}

static inline uint16_t
ioQcomIpaGetLe16(const uint8_t *src)
{
	return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
}

static inline uint32_t
ioQcomIpaGetLe32(const uint8_t *src)
{
	return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
	    ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static inline uint64_t
ioQcomIpaGetLe64(const uint8_t *src)
{
	return (uint64_t)ioQcomIpaGetLe32(src) | ((uint64_t)ioQcomIpaGetLe32(src + 4) << 32);
}

/* Register address helpers. */
static inline uint32_t ioQcomIpaEndpReg(uint32_t baseOff, uint32_t epId)
{
	return baseOff + kIOQcomIpaEndpStride * epId;
}

static inline uint32_t ioQcomGsiChCntxtReg(uint32_t chId, uint32_t wordIdx)
{
	return kIOQcomGsiRegChCntxtBase + 0x80u * chId + 4u * wordIdx;
}

static inline uint32_t ioQcomGsiChQosReg(uint32_t chId)
{
	return kIOQcomGsiRegChCntxtBase + 0x80u * chId + kIOQcomGsiRegChQosOff;
}

static inline uint32_t ioQcomGsiChScratchReg(uint32_t chId, uint32_t wordIdx)
{
	return kIOQcomGsiRegChCntxtBase + 0x80u * chId + kIOQcomGsiRegChScratch0Off + 4u * wordIdx;
}

static inline uint32_t ioQcomGsiEvCntxtReg(uint32_t evId, uint32_t wordIdx)
{
	return kIOQcomGsiRegEvCntxtBase + 0x80u * evId + 4u * wordIdx;
}

static inline uint32_t ioQcomGsiChDoorbellLsb(uint32_t chId)
{
	return kIOQcomGsiRegChDoorbellBase + 8u * chId;
}

static inline uint32_t ioQcomGsiChDoorbellMsb(uint32_t chId)
{
	return kIOQcomGsiRegChDoorbellBase + 8u * chId + 4u;
}

static inline uint32_t ioQcomGsiEvDoorbellLsb(uint32_t evId)
{
	return kIOQcomGsiRegEvDoorbellBase + 8u * evId;
}

static inline uint32_t ioQcomGsiEvDoorbellMsb(uint32_t evId)
{
	return kIOQcomGsiRegEvDoorbellBase + 8u * evId + 4u;
}

static inline uint32_t ioQcomGsiStateFromCntxt0(uint32_t cntxt0)
{
	return (cntxt0 >> 20) & 0xfu;
}

/* Validate SRAM partition table strictly stays in [0x280, hwLimit) without overlaps. */
static inline bool
ioQcomIpaValidateSramTable(uint32_t hwLimit)
{
	if (hwLimit < kIOQcomIpaMemEndOff || hwLimit > (uint32_t)kIOQcomIpaSramWindowSize) {
		return false;
	}
	uint32_t prevEnd = kIOQcomIpaMemStartOff;
	for (uint32_t i = 0u; i < kIOQcomIpaV41SramRegionCount; ++i) {
		const IOQcomIpaSramRegion &r = kIOQcomIpaV41SramRegions[i];
		uint32_t canaryBytes = (uint32_t)r.canariesBefore * 4u;
		if (r.offset < kIOQcomIpaMemStartOff + canaryBytes) return false;
		uint32_t start = r.offset - canaryBytes;
		if (start < prevEnd) return false;
		if (r.size == 0u || r.offset > hwLimit || r.size > (hwLimit - r.offset)) return false;
		prevEnd = r.offset + r.size;
	}
	return prevEnd == kIOQcomIpaMemEndOff;
}

/* Encode one 16-byte GSI TRE (GSI_RE_XFER or GSI_RE_IMMD_CMD). */
static inline void
ioQcomGsiEncodeTre(uint8_t dst[kIOQcomGsiElemSize], uint64_t bufIova,
    uint16_t lenOrOpcode, uint16_t flags, uint8_t reType)
{
	ioQcomIpaPutLe64(dst + 0, bufIova);
	ioQcomIpaPutLe16(dst + 8, lenOrOpcode);
	ioQcomIpaPutLe16(dst + 10, 0u);
	ioQcomIpaPutLe16(dst + 12, flags);
	dst[14] = reType;
	dst[15] = 0u;
}

struct IOQcomGsiDecodedEvent {
	uint64_t xferPtr;
	uint16_t len;
	uint8_t  veid;
	uint8_t  code;
	uint8_t  type;
	uint8_t  chId;
};

static inline void
ioQcomGsiDecodeEvent(const uint8_t src[kIOQcomGsiElemSize], IOQcomGsiDecodedEvent *out)
{
	out->xferPtr = ioQcomIpaGetLe64(src + 0);
	out->len     = ioQcomIpaGetLe16(src + 8);
	out->veid    = src[10];
	out->code    = src[11];
	out->type    = src[14];
	out->chId    = src[15];
}

/*
 * Build IPA v4.1 empty filter/route table buffer in DMA memory:
 *   t[0] = 0ULL                                  (8B zero rule)
 *   t[1] = (uint64_t)kIOQcomIpaFilteredEpMask<<1 (bitmap: bit ep+1 set)
 *   t[2..2+14] = tableBaseIova                   (15 zero-rule pointers)
 * Filter table starts at tableBaseIova + 8 (3*8 = 24 B);
 * Route  table starts at tableBaseIova + 16 (15*8 = 120 B).
 */
static inline uint32_t
ioQcomIpaFillEmptyTableBuf(uint8_t *buf, uint32_t bufCap, uint64_t tableBaseIova)
{
	const uint32_t need = (2u + kIOQcomIpaRouteEntryCount) * 8u; /* 136 B */
	if (!buf || bufCap < need) return 0u;
	ioQcomIpaPutLe64(buf + 0u, 0ULL);
	ioQcomIpaPutLe64(buf + 8u, (uint64_t)kIOQcomIpaFilteredEpMask << 1);
	for (uint32_t i = 0u; i < kIOQcomIpaRouteEntryCount; ++i) {
		ioQcomIpaPutLe64(buf + 16u + i * 8u, tableBaseIova);
	}
	return need;
}

/* Build 24-byte IP_V4/V6_FILTER_INIT or IP_V4/V6_ROUTING_INIT immediate command payload. */
static inline uint32_t
ioQcomIpaEncodeTableInitCmd(uint8_t dst[24], uint64_t tableSrcIova,
    uint32_t tableBytes, uint32_t hashLocalOff, uint32_t nhashLocalOff,
    uint32_t smemRestrBytes)
{
	uint64_t hLocal  = (uint64_t)(smemRestrBytes + hashLocalOff) & 0xffffULL;
	uint64_t nhLocal = (uint64_t)(smemRestrBytes + nhashLocalOff) & 0xffffULL;
	uint64_t sz      = (uint64_t)tableBytes & 0xfffULL;
	uint64_t flags   = sz | (hLocal << 12) | (sz << 28) | (nhLocal << 40);
	ioQcomIpaPutLe64(dst + 0, tableSrcIova);
	ioQcomIpaPutLe64(dst + 8, flags);
	ioQcomIpaPutLe64(dst + 16, tableSrcIova);
	return 24u;
}

/* Build 16-byte HDR_INIT_LOCAL immediate command payload. */
static inline uint32_t
ioQcomIpaEncodeHdrInitLocalCmd(uint8_t dst[16], uint64_t zeroBufIova,
    uint32_t hdrBytes, uint32_t hdrLocalOff, uint32_t smemRestrBytes)
{
	uint32_t localAddr = (smemRestrBytes + hdrLocalOff) & 0xffffu;
	uint32_t flags     = (hdrBytes & 0xfffu) | (localAddr << 12);
	ioQcomIpaPutLe64(dst + 0, zeroBufIova);
	ioQcomIpaPutLe32(dst + 8, flags);
	ioQcomIpaPutLe32(dst + 12, 0u);
	return 16u;
}

#endif /* IOQCOM_IPA_REGS_H */
