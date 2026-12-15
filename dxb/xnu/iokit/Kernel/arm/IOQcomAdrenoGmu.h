/*
 * Qualcomm SM8150 V2 Adreno 640 (0x06040001) GMU, RSCC, PDC & HFI v2 Codec/Constants (G1).
 *
 * Pure, host-testable definitions and builders (zero hardware access). All register
 * offsets and struct layouts match ref/android_kernel_lge_sm8150 verbatim:
 *   - A6XX_GMU_* / A6XX_RSCC_* offsets are 32-bit dwords relative to GPU core base 0x02c00000;
 *     convert to byte offset inside GMU MMIO (0x02c6a000) via (off - 0x1A800u) << 2.
 *   - PDC_GPU_* offsets are 32-bit dwords relative to V2 PDC CFG (0x0b290000) / SEQ (0x0b490000);
 *     convert to byte offset via off << 2.
 *   - A6XX_RBBM_* / A6XX_GBIF_* offsets are 32-bit dwords relative to GPU core base 0x02c00000;
 *     convert to byte offset via off << 2.
 */
#ifndef IOQCOM_ADRENO_GMU_H
#define IOQCOM_ADRENO_GMU_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomAdreno640.h"

enum : uint32_t {
	/* Base conversion: (0x02c6a000 - 0x02c00000) >> 2 = 0x1A800 dwords */
	kIOQcomGmu2GpuDwordOff             = 0x1A800u,

	/* GPU Core RBBM / GBIF dword offsets (from 0x02c00000) */
	kA6xxRbbmGbifHalt                  = 0x0016u,
	kA6xxRbbmGbifHaltAck               = 0x0017u,
	kA6xxRbbmSwResetCmd                = 0x0043u,
	kA6xxRbbmInt0Status                = 0x0201u,
	kA6xxRbbmStatus                    = 0x0210u,
	kA6xxRbbmStatus3                   = 0x0213u,
	kA6xxGbifHalt                      = 0x3C45u,
	kA6xxGbifHaltAck                   = 0x3C46u,

	/* GMU ITCM / DTCM dword offsets (from 0x02c00000) */
	kA6xxGmuCm3ItcmStart               = 0x1B400u,
	kA6xxGmuCm3DtcmStart               = 0x1C400u,

	/* GMU CX CSR dword offsets (from 0x02c00000) */
	kA6xxGmuIcacheConfig               = 0x1F400u,
	kA6xxGmuDcacheConfig               = 0x1F401u,
	kA6xxGmuSysBusConfig               = 0x1F40Fu,
	kA6xxGmuCm3Sysreset                = 0x1F800u,
	kA6xxGmuCm3BootConfig              = 0x1F801u,
	kA6xxGmuCxWfiConfig                = 0x1F802u,
	kA6xxGmuCm3FwInitResult            = 0x1F81Cu,
	kA6xxGmuCm3Cfg                     = 0x1F82Du,
	kA6xxGmuCxPowerCounterEnable       = 0x1F840u,
	kA6xxGmuPwrColInterFrameCtrl       = 0x1F8C0u,
	kA6xxGmuPwrColInterFrameHyst       = 0x1F8C1u,
	kA6xxGmuPwrColSptpracHyst          = 0x1F8C2u,
	kA6xxGmuSptpracPwrClkStatus        = 0x1F8D0u,
	kA6xxGmuRpmhCtrl                   = 0x1F8E8u,
	kA6xxGmuCxRpmhPowerState           = 0x1F8ECu,
	kA6xxGmuCxPwrColCpMsg              = 0x1F900u,
	kA6xxGmuHfiCtrlStatus              = 0x1F980u,
	kA6xxGmuHfiVersionInfo             = 0x1F981u,
	kA6xxGmuHfiSfrAddr                 = 0x1F982u,
	kA6xxGmuHfiQtblInfo                = 0x1F984u,
	kA6xxGmuHfiQtblAddr                = 0x1F985u,
	kA6xxGmuHfiCtrlInit                = 0x1F986u,
	kA6xxGmuGmu2HostIntrClr            = 0x1F991u,
	kA6xxGmuGmu2HostIntrInfo           = 0x1F992u,
	kA6xxGmuGmu2HostIntrMask           = 0x1F993u,
	kA6xxGmuHost2GmuIntrSet            = 0x1F994u,
	kA6xxGmuGeneral7                   = 0x1F9CCu,

	/* GPU RSCC dword offsets (from 0x02c00000, inside GMU window 0x02c6a000..0x02c9a000) */
	kA6xxRsccRscStatus0Drv0            = 0x23404u,
	kA6xxRsccPdcSeqStartAddr           = 0x23408u,
	kA6xxRsccPdcMatchValueLo           = 0x23409u,
	kA6xxRsccPdcMatchValueHi           = 0x2340Au,
	kA6xxRsccPdcSlaveIdDrv0            = 0x2340Bu,
	kA6xxRsccHiddenTcsCmd0Addr         = 0x2340Du,
	kA6xxRsccHiddenTcsCmd0Data         = 0x2340Eu,
	kA6xxRsccOverrideStartAddr         = 0x23500u,
	kA6xxRsccSeqBusyDrv0               = 0x23501u,
	kA6xxRsccSeqMem0Drv0               = 0x23580u,

	/* GMU AO dword offsets (from 0x02c00000) */
	kA6xxGmuAoHostInterruptClr         = 0x23B04u,
	kA6xxGmuAoHostInterruptMask        = 0x23B06u,
	kA6xxGmuRsccControlReq             = 0x23B07u,
	kA6xxGmuRsccControlAck             = 0x23B08u,
	kA6xxGmuAoGpuCxBusyStatus          = 0x23B0Cu,
	kA6xxGmuAoAhbFenceCtrl             = 0x23B10u,
	kA6xxGmuAhbFenceRange0             = 0x23B11u,

	/* SM8150 V2 PDC CFG dword offsets (from 0x0b290000) */
	kPdcGpuEnablePdc                   = 0x1140u,
	kPdcGpuSeqStartAddr                = 0x1148u,
	kPdcGpuTcs1Control                 = 0x1572u,
	kPdcGpuTcs1CmdEnableBank           = 0x1573u,
	kPdcGpuTcs1CmdWaitForCmplBank      = 0x1574u,
	kPdcGpuTcs1Cmd0Msgid               = 0x1575u,
	kPdcGpuTcs1Cmd0Addr                = 0x1576u,
	kPdcGpuTcs1Cmd0Data                = 0x1577u,
	kPdcGpuTcs3Control                 = 0x15D6u,
	kPdcGpuTcs3CmdEnableBank           = 0x15D7u,
	kPdcGpuTcs3CmdWaitForCmplBank      = 0x15D8u,
	kPdcGpuTcs3Cmd0Msgid               = 0x15D9u,
	kPdcGpuTcs3Cmd0Addr                = 0x15DAu,
	kPdcGpuTcs3Cmd0Data                = 0x15DBu,
	kPdcCmdOffset                      = 4u,
	kPdcEnableRegValue                 = 0x80000001u,
	kPdcSeqMem0                        = 0x0000u, /* from 0x0b490000 */

	/* GMU boot & status constants */
	kGmuTcmBootMode                    = 2u,
	kGmuFwInitMagic                    = 0xBABEFACEu,
	kGmuAhbFenceRangeMask              = 0x80A008A0u,
	kGmuCm3CfgResetVal                 = 0x00004052u,
	kGmuPwrColInterFrameDefault        = 0x09C40400u,
	kGmuRpmhEnableMask                 = 0x00000F11u,
	kGmuHfiIrqMask                     = 0x00008006u, /* SIDEMSGQ|DBGQ|CM3_FAULT */
	kGmuAoIntMask                      = 0x00000029u, /* WDOG|AHB_BUS_ERR|FENCE_ERR */
	kGmuHfiIrqMsgqMask                 = (1u << 0),
	kGmuOobGpuSetBit                   = (1u << 30),
	kGmuOobGpuAckBit                   = (1u << 31),
	kGmuOobGpuClrBit                   = (1u << 31),
	kGmuSptpracGxGdscOff               = (1u << 6),
	kGmuSptpracGxClkOff                = (1u << 7),
	kGmuCxBusyIgnAhb                   = (1u << 30),

	/* GMU kernel VA layout (kgsl_gmu.c) */
	kGmuVaPersistMem                   = 0x60000000u,
	kGmuSizePersistMem                 = 0x00001000u, /* 4 KiB */
	kGmuVaHfiMem                       = 0x60100000u,
	kGmuSizeHfiMem                     = 0x00005000u, /* 20 KiB */
	kGmuVaLogMem                       = 0x60200000u,
	kGmuSizeLogMem                     = 0x00001000u, /* 4 KiB */

	/* HFI v2 queue geometry & message IDs */
	kHfiQueueMax                       = 4u,
	kHfiQueueSizeBytes                 = 4096u,
	kHfiQueueSizeDwords                = 1024u,
	kHfiQueue0Offset                   = 0x00E0u, /* ALIGN(216, 16) */
	kHfiCmdIdx                         = 0u,
	kHfiMsgIdx                         = 1u,
	kHfiDbgIdx                         = 2u,
	kHfiDsp0Idx                        = 3u,
	kHfiMsgTypeCmd                     = 0u,
	kHfiMsgTypeAck                     = 1u,
	kHfiCookifyWord                    = 0xFAFAFAFAu,

	kH2fMsgFwVer                       = 1u,
	kH2fMsgBwVoteTbl                   = 3u,
	kH2fMsgPerfTbl                     = 4u,
	kH2fMsgStart                       = 10u,
	kH2fMsgFeatureCtrl                 = 11u,
	kH2fMsgCoreFwStart                 = 14u,
	kH2fMsgGxBwPerfVote                = 30u,
	kH2fMsgPrepSlumber                 = 33u,

	kHfiFeatureEcp                     = 1u,
	kHfiFeatureLm                      = 7u,
	kHfiDcvsAckBlock                   = 1u,
	kHfiMaxGxLevels                    = 16u,
	kHfiMaxCxLevels                    = 4u,
	kHfiMaxCnocLevels                  = 2u,
	kHfiMaxCnocCmds                    = 6u,
	kHfiMaxBwCmds                      = 8u,
	kGmuFwSupportedVerA640             = 0x20000000u,
	kGmuDdrBwLevelsV2                  = 12u,
	kGmuDefaultFreqIdxBin0             = 1u, /* 257 MHz (lowest active OPP, slumber floor) */
	kGmuDefaultBwIdxBin0               = 3u, /* 451 MHz DDR (slumber floor) */
	kGmuActiveFreqIdxBin0              = 5u, /* 585 MHz (Bin 0 max active OPP) */
	kGmuActiveBwIdxBin0                = 10u, /* 7.2 GB/s (1804 MHz LPDDR4X active BW) */

	/* G6 Load-Aware OPP DVFS tiers (pure, host-testable policy). */
	kGmuDvfsTierLow                    = 0u, /* 257 MHz / 1.8 GB/s (idle) */
	kGmuDvfsTierMid                    = 1u, /* 345 MHz / 2.7 GB/s (light / cooldown) */
	kGmuDvfsTierHigh                   = 2u, /* 499 MHz / 6.2 GB/s (moderate / burst start) */
	kGmuDvfsTierPeak                   = 3u, /* 585 MHz / 7.2 GB/s (active rendering) */
	kGmuDvfsTierCount                  = 4u,
	kGmuDvfsBurstWindowMs              = 100u,
	kGmuDvfsDownToMidMs                = 1000u,
	kGmuDvfsDownToLowMs                = 3000u,
	kGmuDvfsTickMs                     = 250u,
};

static inline uint32_t
ioQcomGmuDwordToByteOff(uint32_t gmuDwordOff)
{
	return (gmuDwordOff - kIOQcomGmu2GpuDwordOff) << 2;
}

static inline uint32_t
ioQcomHfiMakeHdr(uint32_t msgId, uint32_t sizeBytes, uint32_t msgType, uint32_t seqNum)
{
	return ((seqNum & 0xFFFu) << 20) |
	       ((msgType & 0xFu) << 16) |
	       (((sizeBytes >> 2) & 0xFFu) << 8) |
	       (msgId & 0xFFu);
}

struct IOQcomHfiQueueTableHeader {
	uint32_t version;
	uint32_t size;
	uint32_t qhdr0Offset;
	uint32_t qhdrSize;
	uint32_t numQ;
	uint32_t numActiveQ;
};

struct IOQcomHfiQueueHeader {
	uint32_t status;
	uint32_t startAddr;
	uint32_t type;
	uint32_t queueSize;
	uint32_t msgSize;
	uint32_t dropCnt;
	uint32_t rxWm;
	uint32_t txWm;
	uint32_t rxReq;
	uint32_t txReq;
	uint32_t readIndex;
	uint32_t writeIndex;
};

struct IOQcomHfiQueueTable {
	IOQcomHfiQueueTableHeader qtblHdr;
	IOQcomHfiQueueHeader      qhdr[kHfiQueueMax];
};

struct IOQcomHfiOppGxDesc {
	uint32_t vote;
	uint32_t acd;
	uint32_t freq;
};

struct IOQcomHfiOppDesc {
	uint32_t vote;
	uint32_t freq;
};

struct IOQcomHfiFwVerCmd {
	uint32_t hdr;
	uint32_t supportedVer;
};

struct IOQcomHfiDcvsTableCmd {
	uint32_t           hdr;
	uint32_t           gpuLevelNum;
	uint32_t           gmuLevelNum;
	IOQcomHfiOppGxDesc gxVotes[kHfiMaxGxLevels];
	IOQcomHfiOppDesc   cxVotes[kHfiMaxCxLevels];
};

struct IOQcomHfiBwTableCmd {
	uint32_t hdr;
	uint32_t bwLevelNum;
	uint32_t cnocCmdsNum;
	uint32_t ddrCmdsNum;
	uint32_t cnocWaitBitmask;
	uint32_t ddrWaitBitmask;
	uint32_t cnocCmdAddrs[kHfiMaxCnocCmds];
	uint32_t cnocCmdData[kHfiMaxCnocLevels][kHfiMaxCnocCmds];
	uint32_t ddrCmdAddrs[kHfiMaxBwCmds];
	uint32_t ddrCmdData[kHfiMaxGxLevels][kHfiMaxBwCmds];
};

struct IOQcomHfiFeatureCtrlCmd {
	uint32_t hdr;
	uint32_t feature;
	uint32_t enable;
	uint32_t data;
};

struct IOQcomHfiCoreFwStartCmd {
	uint32_t hdr;
	uint32_t handle;
};

struct IOQcomHfiGxBwPerfVoteCmd {
	uint32_t hdr;
	uint32_t ackType;
	uint32_t freq;
	uint32_t bw;
};

struct IOQcomHfiStartCmd {
	uint32_t hdr;
};

struct IOQcomHfiPrepSlumberCmd {
	uint32_t hdr;
	uint32_t bw;
	uint32_t freq;
};

static_assert(sizeof(IOQcomHfiQueueTable) == 216u, "HFI queue table size mismatch");
static_assert(sizeof(IOQcomHfiFwVerCmd) == 8u, "HFI FW_VER size mismatch");
static_assert(sizeof(IOQcomHfiDcvsTableCmd) == 236u, "HFI PERF_TBL size mismatch");
static_assert(sizeof(IOQcomHfiBwTableCmd) == 640u, "HFI BW_VOTE_TBL size mismatch");
static_assert(sizeof(IOQcomHfiFeatureCtrlCmd) == 16u, "HFI FEATURE_CTRL size mismatch");
static_assert(sizeof(IOQcomHfiCoreFwStartCmd) == 8u, "HFI CORE_FW_START size mismatch");
static_assert(sizeof(IOQcomHfiGxBwPerfVoteCmd) == 16u, "HFI GX_BW_PERF_VOTE size mismatch");
static_assert(sizeof(IOQcomHfiStartCmd) == 4u, "HFI START size mismatch");
static_assert(sizeof(IOQcomHfiPrepSlumberCmd) == 12u, "HFI PREPARE_SLUMBER size mismatch");

/* Pure, host-testable SM8150 V2 GMU/HFI helpers (zero hardware access). */
uint32_t ioQcomGmuBuildChipIdSfr(uint32_t chipId);
void     ioQcomGmuInitHfiQueueTable(void *hfiMemVa, uint32_t hfiGmuVa);
uint32_t ioQcomGmuEncodeArcVote(const IOQcomAdrenoArcInfo &pri,
    const IOQcomAdrenoArcInfo &mx, uint32_t reqVlvl);
bool     ioQcomGmuBuildPerfTable(const IOQcomAdrenoArcInfo &gfx,
    const IOQcomAdrenoArcInfo &cx, const IOQcomAdrenoArcInfo &mx,
    uint32_t speedBin, IOQcomHfiDcvsTableCmd *out);
uint32_t ioQcomGmuEncodeBcmCmd(const IOQcomAdrenoBcmInfo &bcm,
    uint64_t ibBps, uint32_t busWidth, bool isAcv, bool commit);
bool     ioQcomGmuBuildBwTable(const IOQcomAdrenoBcmInfo ddrBcms[3],
    const IOQcomAdrenoBcmInfo cnocBcms[3], IOQcomHfiBwTableCmd *out);
bool     ioQcomGmuHfiRingWrite(void *hfiMemVa, uint32_t queueIdx,
    const uint32_t *msg, uint32_t dwords);
int32_t  ioQcomGmuHfiRingRead(void *hfiMemVa, uint32_t queueIdx,
    uint32_t *out, uint32_t maxDwords);

/* Pure, host-testable G6 OPP DVFS policy (zero hardware access). */
IOQcomAdrenoDvfsLevel ioQcomAdrenoDvfsLevelForTier(uint32_t tier, uint32_t maxFreqIdx);
void     ioQcomAdrenoDvfsInit(IOQcomAdrenoDvfsState *st, uint32_t speedBin, uint64_t nowMs);
bool     ioQcomAdrenoDvfsOnSubmit(IOQcomAdrenoDvfsState *st, uint64_t nowMs,
    uint32_t *newFreqIdxOut, uint32_t *newBwIdxOut);
bool     ioQcomAdrenoDvfsOnTick(IOQcomAdrenoDvfsState *st, uint64_t nowMs, bool gpuBusy,
    uint32_t *newFreqIdxOut, uint32_t *newBwIdxOut);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_ADRENO_GMU_H */
