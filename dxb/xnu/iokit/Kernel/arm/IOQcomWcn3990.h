/*
 * Qualcomm SM8150 WCN3990 Native SNOC Wi-Fi Driver (IOQcomWcn3990) — W3b/W4a Runtime.
 *
 * Self-contained XNU C++ driver layered strictly on top of single-writer IOQcomICNSS:
 *   - Copy Engine (CE0..CE4, CE8..CE11) with 64-bit WCN3990 descriptors, DDR RRI,
 *     contiguous Stage-1 IOVA DMA pools (zero per-packet map/unmap, zero leaks),
 *     and level-high GICv3 CE IRQs (mask-in-ISR -> thread_call drain -> unmask).
 *   - HTC handshake + 2-credit WMI flow control + creditless HTT CE4/CE1 data pipes.
 *   - 64-bit HTT data plane (TX_FRM / TX_COMPL_IND / PEER_MAP / PEER_UNMAP /
 *     SEC_IND / RX_IN_ORD_PADDR_IND with O(1) RX buffer lookup & ring replenish).
 *   - WMI-TLV control plane (INIT / PDEV / REGDOMAIN / VDEV / SCAN / PEER_CREATE /
 *     VDEV_START / MGMT_TX_SEND / PEER_ASSOC / VDEV_UP / VDEV_INSTALL_KEY /
 *     PEER_SET_PARAM / VDEV_DOWN / VDEV_STOP / PEER_DELETE).
 *   - 802.11 STA Auth/Assoc + Open & WPA2-PSK (4-way EAPOL via IOQcomWpaCrypto).
 */
#ifndef IOQCOM_WCN3990_H
#define IOQCOM_WCN3990_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOReturn.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "IOQcomICNSS.h"

enum : uint32_t {
	/* Copy Engine geometry for W3b (matches LG SM8150 ath10k/snoc.c). */
	kWcnCeBufSize               = 2048u,
	kWcnCe4BufSize              = 256u,  /* target_ce_config_wlan[4].nbytes_max */
	kWcnCe0Entries              = 32u,   /* HTC TX (matches target_ce_config_wlan[0].nentries) */
	kWcnCe1Entries              = 32u,   /* HTT+HTC RX */
	kWcnCe2Entries              = 64u,   /* WMI RX */
	kWcnCe3Entries              = 32u,   /* WMI TX */
	kWcnCe4Entries              = 256u,  /* HTT H2T TX (matches target_ce_config_wlan[4].nentries) */
	kWcnCeExtraRxEntries        = 32u,   /* CE8..CE11 RX (uMC/HTT2/HTT3/PKTLOG) */
	kWcnCePipeMax               = 12u,   /* Total WCN3990 CE slots (0..11) */
	kWcnCeActivePipeCount       = 9u,    /* Initialized CEs: CE0..4 + CE8..11 */
	kWcnHttRxRingEntries        = 2048u, /* HTT_RX_RING_SIZE_MAX (ath10k WCN3990 dual-MAC) */
	kWcnHttRxFillLevel          = 2047u, /* HTT_RX_RING_FILL_LEVEL_DUAL_MAC (core.c:546) */
	kWcnHttRxBufChunkCount      = 16u,   /* 16 * 128 * 2048B = 4MiB in 256KiB DMA chunks */
	kWcnHttRxBufsPerChunk       = 128u,  /* 256 KiB contiguous per DMA chunk */
	kWcnHttRxBufSize            = 1920u, /* HTT_RX_BUF_SIZE (multiple of 128B) */
	kWcnHttFragDescCount        = 256u,  /* 256 * 72B = 18432B in 20KiB DMA */
	kWcnHttFragDescSize64       = 72u,   /* sizeof(struct htt_msdu_ext_desc_64) */
	kWcnHttTxSlots              = 256u,  /* 4 x 64 * 2048B = 512KiB in 128KiB DMA chunks */
	kWcnHttTxBufChunkCount      = 4u,
	kWcnHttTxBufsPerChunk       = 64u,   /* 128 KiB contiguous per DMA chunk */
	kWcnMgmtTxSlots             = 16u,   /* 16 * 2048B = 32KiB contiguous DMA */
	kWcnHttRxDescSize           = 360u,  /* sizeof(struct htt_rx_desc) on WCN3990 (0x168) */
	kWcnHttRxAttnOff            = 4u,    /* offsetof(htt_rx_desc, attention.flags) */
	kWcnHttRxMsduStartInfo1Off  = 0x24u, /* offsetof(htt_rx_desc, msdu_start.common.info1) */
	kWcnHttRxAttnMsduDone       = 0x80000000u,
	kWcnHttRxAttnFcsErr         = 0x40000000u,
	kWcnHttRxAttnDecryptErr     = 0x20000000u,
	kWcnHttRxAttnTkipMicErr     = 0x10000000u,
	kWcnHttRxDecapRaw           = 0u,
	kWcnHttRxDecapNwifi         = 1u,
	kWcnHttRxDecapEth2          = 2u,
	kWcnHttRxDecap8023Snap      = 3u,

	/* HTT H2T & T2H message types (LG SM8150 ath10k/htt.h). */
	kWcnHttMsgVerReq            = 0u,    /* HTT_H2T_MSG_TYPE_VERSION_REQ */
	kWcnHttMsgTxFrm             = 1u,    /* HTT_H2T_MSG_TYPE_TX_FRM */
	kWcnHttMsgRxRingCfg         = 2u,    /* HTT_H2T_MSG_TYPE_RX_RING_CFG */
	kWcnHttMsgAggrCfg           = 5u,    /* HTT_H2T_MSG_TYPE_AGGR_CFG */
	kWcnHttMsgFragDescBankCfg   = 6u,    /* HTT_H2T_MSG_TYPE_FRAG_DESC_BANK_CFG */
	kWcnHttT2hVerConf           = 0u,    /* HTT_T2H_MSG_TYPE_VERSION_CONF */
	kWcnHttT2hPeerMap           = 3u,    /* HTT_T2H_MSG_TYPE_PEER_MAP */
	kWcnHttT2hPeerUnmap         = 4u,    /* HTT_T2H_MSG_TYPE_PEER_UNMAP */
	kWcnHttT2hTxCompl           = 7u,    /* HTT_T2H_MSG_TYPE_TX_COMPL_IND */
	kWcnHttT2hSecInd            = 0x0bu, /* HTT_T2H_MSG_TYPE_SEC_IND */
	kWcnHttT2hRxInOrdPaddr      = 0x12u, /* HTT_TLV_T2H_MSG_TYPE_RX_IN_ORD_PADDR_IND */

	/* HTT_DATA_TX_DESC_FLAGS0 / FLAGS1 bits (ath10k/htt.h:143-165). */
	kWcnHttTxFlags0MacHdr       = (1u << 0),
	kWcnHttTxFlags0NoAggr       = (1u << 1),
	kWcnHttTxFlags0NoEncrypt    = (1u << 2),
	kWcnHttTxFlags0NoClassify   = (1u << 3),
	kWcnHttTxPktTypeRaw         = 0u,
	kWcnHttTxPktTypeNwifi       = 1u,
	kWcnHttTxPktTypeEth         = 2u,
	kWcnHttTxPktTypeMgmt        = 3u,
	kWcnHttTxFlags1Postponed    = (1u << 11),
	kWcnHttTxExtTidNonQos       = 16u,
	kWcnHttTxExtTidMgmt         = 17u,
	kWcnHttTxPrefetchMax        = 50u,
	/* Normal STA/scan RX ring flags (LG G8X qcacld-3.0 htt_h2t.c:520-571):
	 * MGMT_RX=0 so WCN3990 delivers Beacons/ProbeResps via WMI_MGMT_RX_EVENTID. */
	kWcnHttRxFlagsScan          = 0x0fc2u,
	kWcnMaxHostMemChunks        = 16u,
	kWcnMaxHostMemChunkBytes    = 131072u, /* 128 KiB contiguous chunk cap */
	kWcnMaxScanBss              = 64u,
	kWcnScanChanCount           = 26u,   /* 13x 2.4 GHz + 13x 5 GHz (36..64, 149..165) */

	/* WCN3990 CE per-pipe register offsets (LG SM8150 ath10k/hw.c). */
	kWcnCeRegSrBaseLo           = 0x00u,
	kWcnCeRegSrBaseHi           = 0x04u,
	kWcnCeRegSrSize             = 0x08u,
	kWcnCeRegDrBaseLo           = 0x0cu,
	kWcnCeRegDrBaseHi           = 0x10u,
	kWcnCeRegDrSize             = 0x14u,
	kWcnCeRegCtrl1              = 0x18u,
	kWcnCeRegHostIe             = 0x2cu,
	kWcnCeRegHostIs             = 0x30u,
	kWcnCeRegMiscIe             = 0x34u,
	kWcnCeRegMiscIs             = 0x38u,
	kWcnCeRegSrWrIdx            = 0x3cu,
	kWcnCeRegDstWrIdx           = 0x40u,
	kWcnCeRegCurSrri            = 0x44u,
	kWcnCeRegCurDrri            = 0x48u,
	kWcnCeRegWmSrcr             = 0x4cu,
	kWcnCeRegWmDstr             = 0x50u,

	kWcnCeCtrl1SrcSwapBit       = (1u << 17),
	kWcnCeCtrl1DstSwapBit       = (1u << 18),
	kWcnCeCtrl1UpdBit           = (1u << 19),
	kWcnCeHostIsCcMask          = 0x00000001u,
	kWcnCeHostIsWmMask          = 0x0000001eu,
	kWcnCeDescMetaShift         = 4u,
	kWcnCeDescMetaMask          = 0xfff0u,

	/* HTC protocol constants (ath10k/htc.h). */
	kWcnHtcHdrSize              = 8u,
	kWcnHtcMsgReady             = 1u,
	kWcnHtcMsgConnectSvc        = 2u,
	kWcnHtcMsgConnectSvcResp    = 3u,
	kWcnHtcMsgSetupCompleteEx   = 5u,
	kWcnHtcMsgSendSuspendComplete = 6u,
	kWcnHtcSvcRsvdCtrl          = 0x0001u,
	kWcnHtcSvcWmiControl        = 0x0100u,
	kWcnHtcSvcHttData           = 0x0300u,
	kWcnHtcFlagNeedCreditUpdate = 0x01u,
	kWcnHtcFlagTrailerPresent   = 0x02u,
	kWcnHtcRecCreditReport      = 1u,

	/* WMI-TLV command & event IDs (LG SM8150 ath10k/wmi-tlv.h). */
	kWcnWmiCmdInit              = 0x0001u,
	kWcnWmiCmdStartScan         = 0x3001u,
	kWcnWmiCmdStopScan          = 0x3002u,
	kWcnWmiCmdScanChanList      = 0x3003u,
	kWcnWmiCmdPdevSetRegdomain  = 0x4001u,
	kWcnWmiCmdPdevSetParam      = 0x4003u,
	kWcnWmiCmdVdevCreate        = 0x5001u,
	kWcnWmiCmdVdevDelete        = 0x5002u,
	kWcnWmiCmdVdevStartRequest  = 0x5003u,
	kWcnWmiCmdVdevUp            = 0x5005u,
	kWcnWmiCmdVdevStop          = 0x5006u,
	kWcnWmiCmdVdevDown          = 0x5007u,
	kWcnWmiCmdVdevSetParam      = 0x5008u,
	kWcnWmiCmdVdevInstallKey    = 0x5009u,
	kWcnWmiCmdPeerCreate        = 0x6001u,
	kWcnWmiCmdPeerDelete        = 0x6002u,
	kWcnWmiCmdPeerFlushTids     = 0x6003u,
	kWcnWmiCmdPeerSetParam      = 0x6004u,
	kWcnWmiCmdPeerAssoc         = 0x6005u,
	kWcnWmiCmdMgmtTx            = 0x7006u,
	kWcnWmiCmdMgmtTxSend        = 0x7008u,
	kWcnWmiCmdStaPsMode         = 0x9001u,
	kWcnWmiCmdStaPsParam        = 0x9002u,
	kWcnWmiCmdPdevSuspend       = 0x11001u,
	kWcnWmiCmdRequestStats      = 0x16001u,

	kWcnWmiEvServiceReady       = 0x0001u,
	kWcnWmiEvReady              = 0x0002u,
	kWcnWmiEvServiceAvailable   = 0x0003u,
	kWcnWmiEvScan               = 0x3001u,
	kWcnWmiEvChanInfo           = 0x4002u,
	kWcnWmiEvPhyErr             = 0x4003u,
	kWcnWmiEvSvcReadyExt        = 0x4009u,
	kWcnWmiEvVdevStartResp      = 0x5001u,
	kWcnWmiEvVdevStopped        = 0x5002u,
	kWcnWmiEvPeerStaKickout     = 0x6001u,
	kWcnWmiEvPeerAssocConf      = 0x6006u,
	kWcnWmiEvMgmtRx             = 0x7001u,
	kWcnWmiEvMgmtTxCompl        = 0x7006u,
	kWcnWmiEvUpdateStats        = 0x1d004u,
	kWcnWmiEvRegChanListCc      = 0x3a001u,

	/* WMI-TLV tag IDs (exact enum values from wmi-tlv.h). */
	kWcnWmiTagArrayU32          = 16u,
	kWcnWmiTagArrayByte         = 17u,
	kWcnWmiTagArrayStruct       = 18u,
	kWcnWmiTagArrayFixedStruct  = 19u,
	kWcnWmiTagSvcReadyEv        = 32u,
	kWcnWmiTagHalRegCaps        = 33u,
	kWcnWmiTagHostMemReq        = 34u,
	kWcnWmiTagReadyEv           = 35u,
	kWcnWmiTagScanEv            = 36u,
	kWcnWmiTagChanInfoEv        = 38u,
	kWcnWmiTagVdevStartRespEv   = 40u,
	kWcnWmiTagVdevStoppedEv     = 41u,
	kWcnWmiTagPeerKickoutEv     = 43u,
	kWcnWmiTagMgmtRxHdr         = 44u,
	kWcnWmiTagStatsEv           = 70u,
	kWcnWmiTagInitCmd           = 74u,
	kWcnWmiTagResourceCfg       = 75u,
	kWcnWmiTagHostMemChunk      = 76u,
	kWcnWmiTagStartScanCmd      = 77u,
	kWcnWmiTagStopScanCmd       = 78u,
	kWcnWmiTagScanChanListCmd   = 79u,
	kWcnWmiTagChannel           = 80u,
	kWcnWmiTagPdevSetRdCmd      = 81u,
	kWcnWmiTagPdevSetParamCmd   = 82u,
	kWcnWmiTagVdevCreateCmd     = 86u,
	kWcnWmiTagVdevDeleteCmd     = 87u,
	kWcnWmiTagVdevStartCmd      = 88u,
	kWcnWmiTagVdevUpCmd         = 92u,
	kWcnWmiTagVdevStopCmd       = 93u,
	kWcnWmiTagVdevDownCmd       = 94u,
	kWcnWmiTagVdevSetParamCmd   = 95u,
	kWcnWmiTagVdevInstallKeyCmd = 96u,
	kWcnWmiTagPeerCreateCmd     = 97u,
	kWcnWmiTagPeerDeleteCmd     = 98u,
	kWcnWmiTagPeerFlushTidsCmd  = 99u,
	kWcnWmiTagPeerSetParamCmd   = 100u,
	kWcnWmiTagPeerAssocCmd      = 101u,
	kWcnWmiTagVhtRateSet        = 102u,
	kWcnWmiTagStaPsModeCmd      = 108u,
	kWcnWmiTagStaPsParamCmd     = 109u,
	kWcnWmiTagPdevSuspendCmd    = 115u,
	kWcnWmiTagRequestStatsCmd   = 143u,
	kWcnWmiPdevSuspendDisableIntr = 1u,
	kWcnWmiTagMgmtTxCmd         = 422u,
	kWcnWmiTagMgmtTxComplEv     = 423u,
	kWcnWmiStatPdev             = (1u << 2),
	kWcnWmiStatMib              = (1u << 7),

	/* WMI-TLV STA peer/cipher/key constants (verified against LG SM8150 ath10k/wmi-tlv.h:539-554). */
	kWcnWmiPeerParamAuthorize   = 0x03u,
	kWcnWmiPeerParamDummyVar    = 0xffu,
	kWcnWmiPeerFlagAuth         = 0x00000001u,
	kWcnWmiPeerFlagQos          = 0x00000002u,
	kWcnWmiPeerFlagNeedPtk4Way  = 0x00000004u,
	kWcnWmiPeerFlagNeedGtk2Way  = 0x00000010u,
	kWcnWmiPeerFlagHt           = 0x00001000u,
	kWcnWmiPeerFlag40Mhz        = 0x00002000u,
	kWcnWmiPeerFlagStbc         = 0x00008000u,
	kWcnWmiPeerFlagLdpc         = 0x00010000u,
	kWcnWmiPeerFlagVht          = 0x02000000u,
	kWcnWmiPeerFlag80Mhz        = 0x04000000u,
	kWcnWmiPeerFlagPmf          = 0x08000000u,
	kWcnWmiChanFlagHt40Plus     = (1u << 6),
	kWcnWmiChanFlagAllowHt      = (1u << 11),
	kWcnWmiChanFlagAllowVht     = (1u << 12),
	/* WMI PHY modes (verified against ath10k/wmi.h:1867-1886). */
	kWcnWmiMode11A              = 0u,
	kWcnWmiMode11G              = 1u,
	kWcnWmiMode11NaHt20         = 4u,
	kWcnWmiMode11NgHt20         = 5u,
	kWcnWmiMode11NaHt40         = 6u,
	kWcnWmiMode11NgHt40         = 7u,
	kWcnWmiMode11AcVht20        = 8u,
	kWcnWmiMode11AcVht40        = 9u,
	kWcnWmiMode11AcVht80        = 10u,
	kWcnWmiKeyFlagPairwise      = 0x00u,
	kWcnWmiKeyFlagGroup         = 0x01u,
	kWcnWmiKeyFlagTxUsage       = 0x02u,
	kWcnWmiCipherNone           = 0u,
	kWcnWmiCipherTkip           = 2u,
	kWcnWmiCipherAesCcm         = 4u,
	kWcnWmiCipherAesGcm         = 9u,

	/* WMI-TLV PDEV & VDEV parameter IDs (verified from LG SM8150 ath10k/wmi-tlv.h). */
	kWcnWmiPdevParamTxChainMask = 0x01u,
	kWcnWmiPdevParamRxChainMask = 0x02u,
	kWcnWmiPdevParamTxPower2g   = 0x03u,
	kWcnWmiPdevParamTxPower5g   = 0x04u,
	kWcnWmiPdevParamDynamicBw   = 0x0au,
	kWcnWmiPdevParamPmfQos      = 0x22u,
	kWcnWmiPdevParamArpAcOvr    = 0x23u,
	kWcnWmiPdevParamAniEnable   = 0x25u,
	kWcnWmiPdevParamBurstEnable = 0x30u,
	kWcnWmiVdevParamRtsThresh   = 0x01u,
	kWcnWmiVdevParamNss         = 0x22u,
	kWcnWmiVdevParamTxEncapType = 0x30u,

	/* WMI-TLV ABI & target resource constants (wmi-tlv.c / hw.h). */
	kWcnWmiAbiVer0              = 0x01000000u,
	kWcnWmiAbiVer1              = 53u,
	kWcnWmiAbiNs0               = 0x5f414351u, /* "QCA_" */
	kWcnWmiAbiNs1               = 0x00004c4du, /* "ML\0\0" */
	kWcnWmiAbiNs2               = 0x00000000u,
	kWcnWmiAbiNs3               = 0x00000000u,
	kWcnTargetNumVdevs          = 4u,
	kWcnTargetNumPeers          = 14u, /* TARGET_HL_10_TLV_NUM_PEERS */
	kWcnTargetAstSkidLimit      = 6u,  /* TARGET_HL_10_TLV_AST_SKID_LIMIT */
	kWcnTargetNumWdsEntries     = 2u,  /* TARGET_HL_10_TLV_NUM_WDS_ENTRIES */
	kWcnTargetNumTids           = 66u, /* TARGET_TLV_NUM_TIDS (33 * 2) */
	kWcnTargetNumMsduDesc       = 1056u, /* 1024 + 32 */
	kWcnRxDecapEthernet         = 2u,  /* ATH10K_HW_TXRX_ETHERNET */

	/* WMI scan flags & event bits. */
	kWcnWmiScanEvStarted        = (1u << 0),
	kWcnWmiScanEvCompleted      = (1u << 1),
	kWcnWmiScanEvBssChan        = (1u << 2),
	kWcnWmiScanEvForeignChan    = (1u << 3),
	kWcnWmiScanEvDequeued       = (1u << 4),
	kWcnWmiScanEvStartFailed    = (1u << 6),
	kWcnWmiScanEvForeignExit    = (1u << 8),
	kWcnWmiScanCtrlPassive      = 0x01u,
	kWcnWmiScanCtrlAddBcast     = 0x02u,
	kWcnWmiScanCtrlAddCck       = 0x04u,
	kWcnWmiScanCtrlAddOfdm      = 0x08u,
	kWcnWmiScanCtrlChanStat     = 0x10u,
	kWcnWmiScanCtrlFilterProbe  = 0x20u,
	kWcnWmiScanCtrlPromisc      = 0x100u,
	kWcnWmiScanCtrlCapPhyErr    = 0x8000u,
	kWcnWmiScanReqPrefix        = 0xa000u,
	kWcnWmiVdevTypeSta          = 2u,
};

/* WCN3990 64-bit Copy Engine hardware descriptor (16 bytes LE). */
struct Wcn3990CeDesc64 {
	uint64_t addr;
	uint16_t nbytes;
	uint16_t flags;
	uint32_t toeplitzHash;
};
static_assert(sizeof(Wcn3990CeDesc64) == 16u, "Wcn3990CeDesc64 size mismatch");

enum WcnBssSecurity : uint8_t {
	kWcnSecOpen    = 0u,
	kWcnSecWep     = 1u,
	kWcnSecWpa     = 2u,
	kWcnSecWpa2    = 3u,
	kWcnSecWpa3Sae = 4u,
	kWcnSecWpa23   = 5u,
};

struct WcnScanBss {
	uint8_t  bssid[6];
	uint16_t freqMhz;
	int16_t  rssiDbm;
	uint8_t  channel;
	uint8_t  security;
	uint8_t  ssidLen;
	char     ssid[33];
	uint8_t  ssidRaw[32];
	uint16_t beaconInterval;
	uint8_t  dtimPeriod;      /* Parsed from TIM IE 5 (1..16); 0 = unknown (fallback 1) */
	uint16_t capInfo;
	uint16_t ieLen;
	uint8_t  ies[512];
	uint8_t  rsnIeLen;
	uint8_t  rsnIe[64];
	bool     hasPmfCapable;
	bool     hasPmfRequired;
	bool     hasSha256Akm;
	bool     hasHt;
	uint16_t htCapInfo;
	uint8_t  htSecOffset;     /* 0=none, 1=above(+20), 3=below(-20) */
	bool     htStaWidth40;
	uint8_t  htMaxNss;
	bool     hasVht;
	uint32_t vhtCapInfo;
	uint8_t  vhtOpWidth;      /* 0=20/40, 1=80, 2=160, 3=80+80 */
	uint8_t  vhtCenterSeg0;   /* 5 GHz center channel index for 80 MHz */
	uint16_t vhtRxMcsMap;
	uint16_t vhtTxMcsMap;
	uint16_t negotiatedRateMbps;
	uint8_t  negotiatedBwMhz;
	uint8_t  negotiatedPhyMode;
	bool     fromProbeResp;
	bool     hiddenBeacon;
	uint64_t lastSeenMs;
	uint32_t seenCount;
};

enum WcnStaState : uint8_t {
	kWcnStaInit      = 0u,
	kWcnStaScan      = 1u,
	kWcnStaAuth      = 2u,
	kWcnStaAssoc     = 3u,
	kWcnStaHandshake = 4u,
	kWcnStaRun       = 5u,
};

enum WcnLinkEventType : uint8_t {
	kWcnLinkEvScanDone     = 1u,
	kWcnLinkEvAssocDone    = 2u,
	kWcnLinkEvLinkUp       = 3u,
	kWcnLinkEvLinkDown     = 4u,
	kWcnLinkEvPowerChanged = 5u,
	kWcnLinkEvRssiChanged  = 6u,
};

typedef void (*WcnRxDataFn)(void *ctx, const uint8_t *ethFrame, uint32_t len);
typedef void (*WcnLinkEventFn)(void *ctx, WcnLinkEventType ev, int32_t statusOrReason);

struct WcnJoinConfig {
	uint8_t  bssid[6];
	bool     hasBssid;
	uint8_t  ssid[32];
	uint8_t  ssidLen;
	uint16_t freqMhz;
	uint8_t  security; /* WcnBssSecurity */
	uint8_t  passphrase[64];
	uint8_t  passphraseLen;
	uint8_t  pmk[32];
	bool     hasPmk;
	bool     useSha256Akm;
};

struct WcnChanModeSel {
	uint16_t centerFreq1;
	uint8_t  bwMhz;        /* 20, 40, or 80 */
	uint8_t  phyMode;      /* kWcnWmiMode* */
	bool     ht40Plus;
	bool     useHt;
	bool     useVht;
	uint8_t  nss;          /* 1 or 2 */
	uint32_t peerFlags;    /* HT / 40MHZ / VHT / 80MHZ / LDPC / STBC */
	uint32_t htCaps;
	uint32_t vhtCaps;
	uint32_t maxMpdu;
	uint16_t vhtRxMcsMap;
	uint16_t vhtTxMcsMap;
	uint16_t rateMbps;     /* Negotiated max PHY link rate (Mbps) */
};

struct WcnWmiPeerAssocParams {
	uint8_t  bssid[6];
	uint32_t vdevId;
	uint32_t assocId;
	uint32_t flags;
	uint32_t caps;
	uint32_t listenIntval;
	uint32_t htCaps;
	uint32_t maxMpdu;
	uint32_t vhtCaps;
	uint32_t nss;
	uint32_t phyMode;
	uint8_t  legacyRates[16];
	uint32_t numLegacyRates;
	uint8_t  htRates[16];
	uint32_t numHtRates;
	uint32_t vhtRxMaxRate;
	uint32_t vhtRxMcsMap;
	uint32_t vhtTxMaxRate;
	uint32_t vhtTxMcsMap;
};

struct WcnWmiHostMemReq {
	uint32_t reqId;
	uint32_t unitSize;
	uint32_t numUnitInfo;
	uint32_t numUnits;
};

struct WcnWmiSvcReadyInfo {
	uint32_t fwBuildVers;
	uint32_t abiVer0;
	uint32_t abiVer1;
	uint32_t phyCapab;
	uint32_t numRfChains;
	uint32_t htCap;
	uint32_t vhtCap;
	uint32_t minTxPower;
	uint32_t maxTxPower;
	uint32_t eepromRd;
	uint32_t svcBitmap[32];
	uint32_t svcBitmapWords;
	uint32_t numMemReqs;
	bool     hasRxFullReorder;
	bool     hasMgmtTxWmi;
	bool     hasMgmtTxHtt;
	bool     hasPeerAssocConf;
	uint32_t tlvCount;
	uint16_t tlvTags[6];
	uint16_t tlvLens[6];
	WcnWmiHostMemReq memReqs[8];
};

struct WcnWmiReadyInfo {
	uint32_t status;
	uint8_t  mac[6];
};

struct WcnWmiHostMemChunk {
	uint32_t reqId;
	uint32_t iova;
	uint32_t size;
};

struct WcnWmiMgmtRxMeta {
	uint32_t channelMhz;
	uint32_t snr;
	uint32_t rate;
	uint32_t phyMode;
	uint32_t bufLen;
	uint32_t status;
	const uint8_t *frame;
};

struct WcnWmiPdevStats {
	uint32_t numPdev;
	uint32_t numMib;
	uint32_t dataLen;
	int32_t  chanNf;
	uint32_t phyErrCnt;
	uint32_t txLocalEnqued;
	uint32_t txHwQueued;
	uint32_t txHwReaped;
	uint32_t txSeqPosted;
	uint32_t txSeqDone;
	uint32_t rxStatusRcvd;
	uint32_t rxHttMpdus;
	uint32_t rxLocMpdus;
	uint32_t rxPhyErrs;
	uint32_t rxPhyErrDrop;
	uint32_t rxMpduErrs;
	uint32_t rxOvflErrs;
	uint32_t mibRxFrag;
	uint32_t mibRxFcsErr;
	uint32_t mibTxFrm;
};

struct Wcn3990Snapshot {
	bool     ceReady;
	bool     htcReady;
	uint16_t htcCredits;
	uint16_t htcCreditSize;
	uint8_t  wmiEid;
	uint8_t  httEid;
	bool     httVerReady;
	uint8_t  httVerMajor;
	uint8_t  httVerMinor;
	bool     httRxCfgSent;
	uint32_t httT2hCount;
	bool     wmiSvcReady;
	uint32_t fwBuildVers;
	uint32_t numRfChains;
	uint32_t hostMemChunks;
	bool     wmiReady;
	uint8_t  wmiMac[6];
	bool     vdevCreated;
	bool     scanStarted;
	bool     scanCompleted;
	uint32_t scanReason;
	uint32_t ceIrqs;
	uint32_t ceRxFrames;
	uint32_t ceTxFrames;
	uint32_t mgmtRxCount;
	uint32_t bssCount;
	bool     w3bReady;
	bool     runtimeActive;
	uint8_t  staState;
	bool     wantPowerSave;
	bool     powerSaveActive;
	uint32_t psTransitions;
	uint8_t  joinedDtim;
	uint8_t  joinedChannel;
	uint8_t  joinedBwMhz;
	int16_t  joinedRssiDbm;
	uint32_t dataTxSubmitted;
	uint32_t dataTxCompleted;
	uint32_t dataRxDelivered;
	uint32_t eapolRxCount;
	uint32_t eapolTxCount;
};

/* Standalone WMI-TLV & 802.11 Beacon/ProbeResp codecs (pure, host-testable). */
uint8_t  ioQcomWcnFreqToChannel(uint16_t freqMhz);
uint16_t ioQcomWcnChannelToFreq(uint32_t chanOrFreq);
const char *ioQcomWcnSecurityName(uint8_t sec);
bool ioQcomWcnParseBeaconOrProbe(const uint8_t *frame, uint32_t frameLen,
    uint16_t freqMhz, int16_t rssiDbm, WcnScanBss *out);

bool ioQcomWcnDecodeWmiSvcReady(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiSvcReadyInfo *out);
bool ioQcomWcnDecodeWmiReady(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiReadyInfo *out);
bool ioQcomWcnDecodeWmiScanEvent(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *evTypeOut, uint32_t *reasonOut, uint32_t *freqOut);
bool ioQcomWcnDecodeWmiMgmtRx(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiMgmtRxMeta *out);
bool ioQcomWcnDecodeWmiPdevStats(const uint8_t *tlvBuf, uint32_t tlvLen, WcnWmiPdevStats *out);

bool ioQcomWcnEncodeWmiInit(const WcnWmiHostMemChunk *chunks, uint32_t chunkCount,
    bool rxFullReorder, uint8_t *buf, uint32_t cap, uint32_t *lenOut, uint32_t chainMask = 0x3u);
bool ioQcomWcnEncodeWmiPdevSetParam(uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiPdevSetRegdomain(uint32_t regd, uint32_t ctl2g, uint32_t ctl5g,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiVdevCreate(uint32_t vdevId, const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiVdevDelete(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiVdevSetParam(uint32_t vdevId, uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiStaPsMode(uint32_t vdevId, bool enable,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiStaPsParam(uint32_t vdevId, uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiPdevSuspend(uint32_t opt,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiScanChanList(const uint16_t *freqsMhz, uint32_t count,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiStartScan(uint32_t vdevId, uint32_t scanId,
    const uint16_t *freqsMhz, uint32_t count, const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut, bool passive = false,
    const uint8_t *ssid = NULL, uint32_t ssidLen = 0u, bool connected = false);
bool ioQcomWcnEncodeWmiStopScan(uint32_t vdevId, uint32_t scanId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiRequestStats(uint32_t statsMask, uint32_t vdevId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);

bool ioQcomWcnEncodeHttVerReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeHttFragDescBankCfg64(uint64_t fragBaseIova, uint16_t maxTxIdx,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeHttRxRingCfg64(uint64_t idxShadowIova, uint64_t ringBaseIova,
    uint16_t ringLen, uint16_t initFillIdx, uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeHttAggrCfg(uint8_t maxAmpdu, uint8_t maxAmsdu,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);

/* W4a/W7a WMI-TLV STA codecs & 802.11 management frame builders/parsers (pure, host-testable). */
void ioQcomWcnSelectChannelMode(const WcnScanBss &bss, uint32_t localChains, WcnChanModeSel *out);
bool ioQcomWcnEncodeWmiVdevStart(uint32_t vdevId, uint16_t freqMhz, uint16_t bcnInterval,
    uint8_t dtimPeriod, const uint8_t *ssid, uint32_t ssidLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut,
    uint16_t centerFreq1 = 0u, uint8_t phyMode = 0xffu, bool ht40Plus = false,
    bool pmfEnabled = false);
bool ioQcomWcnEncodeWmiVdevUp(uint32_t vdevId, uint32_t assocId, const uint8_t bssid[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiVdevDown(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiVdevStop(uint32_t vdevId, uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiPeerCreate(uint32_t vdevId, const uint8_t peerMac[6], uint32_t peerType,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiPeerDelete(uint32_t vdevId, const uint8_t peerMac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiPeerFlushTids(uint32_t vdevId, const uint8_t peerMac[6], uint32_t tidBitmap,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiPeerSetParam(uint32_t vdevId, const uint8_t peerMac[6],
    uint32_t paramId, uint32_t paramValue, uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiPeerAssoc(const WcnWmiPeerAssocParams &p,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiVdevInstallKey(uint32_t vdevId, const uint8_t peerMac[6],
    uint32_t keyIdx, uint32_t keyFlags, uint32_t cipher,
    const uint8_t *keyData, uint32_t keyLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiMgmtTxSend(uint32_t vdevId, uint32_t descId, uint16_t chanFreqMhz,
    uint64_t framePaddr, const uint8_t *frame, uint32_t frameLen,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);

bool ioQcomWcnDecodeWmiVdevStartResp(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *vdevIdOut, uint32_t *statusOut);
bool ioQcomWcnDecodeWmiPeerKickout(const uint8_t *tlvBuf, uint32_t tlvLen, uint8_t peerMacOut[6]);
bool ioQcomWcnDecodeWmiMgmtTxCompl(const uint8_t *tlvBuf, uint32_t tlvLen,
    uint32_t *descIdOut, uint32_t *statusOut);

bool ioQcomWcnBuildAuthReq(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    uint8_t *out, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnParseAuthResp(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], uint16_t *authSeqOut, uint16_t *statusOut);
bool ioQcomWcnBuildAssocReq(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    const uint8_t *ssid, uint32_t ssidLen, bool is5g,
    const uint8_t *rsnIe, uint32_t rsnIeLen,
    uint8_t *out, uint32_t cap, uint32_t *lenOut,
    bool allowVht = false, uint8_t localNss = 2u);
bool ioQcomWcnParseAssocResp(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], uint16_t *statusOut, uint16_t *aidOut);
bool ioQcomWcnBuildDeauthFrame(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    uint16_t reasonCode, uint8_t *out, uint32_t cap, uint32_t *lenOut);

/* W4a 64-bit HTT data plane codecs (pure, host-testable). */
bool ioQcomWcnEncodeHttTxFrm64(uint8_t vdevId, uint8_t pktType, uint8_t extTid,
    bool noEncrypt, uint16_t msduId, uint64_t fragDescOrBufPaddr, uint16_t peerId,
    uint16_t offchanFreq, const uint8_t *frame, uint32_t frameLen,
    uint8_t *outHttPayload, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnDecodeHttTxCompl(const uint8_t *httPayload, uint32_t len,
    uint8_t *statusOut, uint16_t *msduIdsOut, uint32_t maxIds, uint32_t *countOut);
bool ioQcomWcnDecodeHttPeerMap(const uint8_t *httPayload, uint32_t len,
    uint8_t *vdevIdOut, uint16_t *peerIdOut, uint8_t macOut[6]);
bool ioQcomWcnDecodeHttPeerUnmap(const uint8_t *httPayload, uint32_t len, uint16_t *peerIdOut);
bool ioQcomWcnDecodeHttSecInd(const uint8_t *httPayload, uint32_t len,
    uint8_t *secTypeOut, bool *isUnicastOut, uint16_t *peerIdOut);
bool ioQcomWcnConvertRxToEthernet(const uint8_t *msduPayload, uint32_t msduLen, uint8_t decapFmt,
    uint8_t *outEth, uint32_t outCap, uint32_t *outLen);

class IOQcomWcn3990 {
public:
	IOQcomWcn3990(void);
	virtual ~IOQcomWcn3990(void);

	IOReturn runBringupAndScan(IOQcomICNSS *icnss);
	IOReturn startRuntime(IOQcomICNSS *icnss, bool isRecovery = false, bool skipInitialScan = false);
	void     stop(bool forRecovery = false, bool keepNetAlive = false);
	void     abortForRecovery(void);
	void     copySnapshot(Wcn3990Snapshot *out);
	uint32_t copyScanResults(WcnScanBss *out, uint32_t maxCount);
	IOReturn triggerScan(const uint16_t *freqsMhz, uint32_t count,
	    const uint8_t *ssid = NULL, uint32_t ssidLen = 0u, bool passive = false);
	void     cancelScan(void);
	void     clearScanCache(void);
	bool     copyScanBssAt(uint32_t index, WcnScanBss *out, uint32_t *ageMsOut = NULL);
	IOReturn joinNetwork(const WcnJoinConfig &cfg);
	IOReturn leaveNetwork(void);
	IOReturn setPowerSave(bool enable);
	IOReturn sendEthernetFrame(const uint8_t *ethFrame, uint32_t len, bool noEncrypt = false,
	    uint16_t *msduIdOut = NULL);
	void     setRxDataCallback(WcnRxDataFn fn, void *ctx);
	void     setLinkCallback(WcnLinkEventFn fn, void *ctx);
	WcnStaState getStaState(void);
	bool     copyJoinedBss(WcnScanBss *out);
	void     copyWlanMac(uint8_t out[6]);

	/* Virtual hooks for deterministic single-threaded host tests. */
	virtual bool waitFlag(const bool *flag, uint32_t timeoutMs);
	virtual void onAfterRxPosted(void);
	virtual void onAfterSendCe(uint32_t ceIdx, const uint8_t *pkt, uint32_t len, uint8_t transferId);

	/* Public CE IRQ entry & test inspection for host tests. */
	void onCeIrqIsr(uint32_t ceIdx);
	void drainCePipes(void);
	bool getPipeDmaInfo(uint32_t ceId, IOQcomIcnssDmaBuf *ringOut, IOQcomIcnssDmaBuf *bufOut,
	    uint32_t *nentriesOut, uint32_t *swIdxOut, uint32_t *wrIdxOut);

private:
	struct CePipe {
		uint32_t ceId;
		uint32_t nentries;
		uint32_t mask;
		uint32_t bufSize;
		bool     isRx;
		uint32_t swIdx;
		uint32_t wrIdx;
		IOQcomIcnssDmaBuf ringDma;
		IOQcomIcnssDmaBuf bufDma;
		bool     initialized;
	};

	enum WcnWaitDomain : uint32_t {
		kWcnWaitCtrl  = 0u,
		kWcnWaitScan  = 1u,
		kWcnWaitJoin  = 2u,
		kWcnWaitTx    = 3u,
		kWcnWaitCount = 4u,
	};

	static const uint32_t kWcnCeDataPipeMask = (1u << 1) | (1u << 4);
	static const uint32_t kWcnCeCtrlPipeMask = ((1u << kWcnCePipeMax) - 1u) & ~kWcnCeDataPipeMask;

	static void ceIrqTrampoline(void *ctx, uint32_t ceIdx);
	static void ceCtrlWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void ceDataWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	void        drainCePipesMask(uint32_t *pendingMask);

	IOReturn initCopyEngines(void);
	void     teardownCopyEngines(bool hwAlive = false);
	IOReturn initTxPipe(uint32_t ceId, uint32_t nentries, uint32_t bufSize = kWcnCeBufSize);
	IOReturn initRxPipe(uint32_t ceId, uint32_t nentries);
	void     postInitialRxBuffers(uint32_t ceId);
	IOReturn ceSendScatter(uint32_t ceId, uint8_t transferId,
	    const void *seg0, uint32_t len0,
	    const void *seg1, uint32_t len1,
	    const void *seg2, uint32_t len2);
	IOReturn ceSendPacket(uint32_t ceId, uint8_t transferId, const void *data, uint32_t len);
	void     serviceCePipe(uint32_t ceId);
	void     handleRxPacket(uint32_t ceId, const uint8_t *data, uint32_t len);
	void     processHtcTrailer(const uint8_t *trailer, uint32_t len);
	void     handleHtcControlRx(const uint8_t *payload, uint32_t len);
	void     handleHttRx(const uint8_t *payload, uint32_t len);
	void     handleWmiEventRx(const uint8_t *payload, uint32_t len);
	void     recordScanBss(const WcnScanBss &bss);
	void     pruneStaleScanBss(const uint16_t *scannedFreqs, uint32_t scannedCount, bool passive, uint64_t nowMs);
	IOReturn htcSend2(uint8_t eid, uint32_t ceId,
	    const void *seg0, uint32_t len0, const void *seg1, uint32_t len1);
	IOReturn htcSend(uint8_t eid, uint32_t ceId, const void *payload, uint32_t len);
	IOReturn wmiSendCmd(uint32_t cmdId, const void *tlv, uint32_t tlvLen);
	IOReturn setupHtt(void);
	void     freeHttResources(void);
	IOReturn bringupCore(IOQcomICNSS *icnss);
	IOReturn sendMgmtFrame(const uint8_t *frame, uint32_t len, uint16_t freqMhz);
	IOReturn sendHttTxFrame(const uint8_t *frame, uint32_t len, uint8_t pktType,
	    uint8_t extTid, bool noEncrypt, uint16_t offchanFreq = 0u, uint16_t *msduIdOut = NULL);
	void     handleHttRxInOrdPaddr(const uint8_t *payload, uint32_t len);
	void     replenishHttRxSlot(uint64_t paddr, uint8_t *slotVa);
	bool     lookupHttRxBuf(uint64_t paddr, uint8_t **vaOut);
	void     handleEapolRx(const uint8_t *ethFrame, uint32_t ethLen, bool isReplay = false);
	void     emitLinkEvent(WcnLinkEventType ev, int32_t statusOrReason);
	IOReturn allocHostMemChunks(const WcnWmiSvcReadyInfo &svc);
	void     freeHostMemChunks(void);
	void     resolveWaitTarget(const bool *flag, WcnWaitDomain *domOut, IOLock **lockOut) const;
	void     wakeWaiters(WcnWaitDomain domain);
	void     wakeAllWaiters(void);

	/*
	 * W5.5b fine-grained lock hierarchy (strict acyclic order if ever nested):
	 *   fStateLock (STA/EAPOL/Scan/WMI control) -> fBssLock (scan BSS cache) -> fTxLock (CE/HTT TX & credits)
	 */
	IOQcomICNSS   *fIcnss;
	IOLock        *fStateLock;
	IOLock        *fBssLock;
	IOLock        *fTxLock;
	IOSimpleLock  *fWaitLock;
	uint32_t       fWaitEpochs[kWcnWaitCount];
	uint32_t       fWaitChans[kWcnWaitCount];
	thread_call_t  fCeCtrlWorkCall;
	thread_call_t  fCeDataWorkCall;
	uint32_t       fCeCtrlPendingMask;
	uint32_t       fCeDataPendingMask;
	bool           fStopping;
	bool           fStopped;

	/* W5.5a: Preallocated per-domain scratch buffers (zero large arrays on 16 KiB kernel stack). */
	uint8_t        fCeCtrlRxScratch[kWcnCeBufSize];
	uint8_t        fCeDataRxScratch[kWcnCeBufSize];
	uint8_t        fHttRxEthScratch[1600];
	uint8_t        fEapolPlainScratch[512];
	WcnScanBss     fCtrlBssScratch;
	uint32_t       fDataRxZeroCopy;

	IOQcomIcnssDmaBuf fRriDma;
	CePipe            fPipes[kWcnCePipeMax];
	IOQcomIcnssDmaBuf fHttRxRingDma;
	IOQcomIcnssDmaBuf fHttRxIdxDma;
	IOQcomIcnssDmaBuf fHttRxBufChunks[kWcnHttRxBufChunkCount];
	IOQcomIcnssDmaBuf fHttFragDescDma;
	IOQcomIcnssDmaBuf fHttTxBufChunks[kWcnHttTxBufChunkCount];
	IOQcomIcnssDmaBuf fMgmtTxBufDma;
	IOQcomIcnssDmaBuf fHostChunksDma[kWcnMaxHostMemChunks];
	WcnWmiHostMemChunk fHostChunks[kWcnMaxHostMemChunks];
	uint32_t          fHostChunkCount;
	uint32_t          fHttRxWriteIdx;
	uint64_t          fHttTxInFlightBits[4];
	uint32_t          fHttTxInFlightCount;
	uint32_t          fHttTxNextSlot;
	bool              fHttTxIdle;
	bool              fHttTxHasSpace;
	uint32_t          fMgmtTxNextSlot;
	uint16_t          fMgmtSeqNum;
	uint32_t          fScanNextId;
	uint8_t           fWlanMac[6];
	bool              fRuntimeActive;

	bool           fCeReady;
	bool           fHtcReady;
	bool           fHtcSuspendComplete;
	uint16_t       fHtcCredits;
	uint16_t       fHtcCreditSize;
	uint8_t        fHtcSeq[8];
	bool           fConnRespValid;
	uint16_t       fConnRespSvc;
	uint8_t        fConnRespStatus;
	uint8_t        fConnRespEid;
	uint8_t        fWmiEid;
	uint8_t        fHttEid;
	bool           fHttVerReady;
	uint8_t        fHttVerMajor;
	uint8_t        fHttVerMinor;
	bool           fHttRxCfgSent;
	uint32_t       fHttT2hCount;
	uint8_t        fHttLastT2hType;
	uint32_t       fWmiCredits;
	bool           fWmiHasCredits;

	bool           fWmiSvcReady;
	WcnWmiSvcReadyInfo fSvcInfo;
	bool           fWmiReady;
	WcnWmiReadyInfo fReadyInfo;
	bool           fVdevCreated;
	bool           fScanInProgress;
	bool           fScanStarted;
	bool           fScanCompleted;
	bool           fScanHwDone;
	bool           fScanAborted;
	uint32_t       fActiveScanId;
	uint64_t       fLastScanDoneMs;
	uint32_t       fScanReason;
	bool           fW3bReady;

	uint32_t       fCeIrqs;
	uint32_t       fCeRxFrames;
	uint32_t       fCeTxFrames;
	uint32_t       fCeRxByPipe[kWcnCePipeMax];
	uint32_t       fMgmtRxCount;
	uint32_t       fWmiEvMgmtRaw;
	uint32_t       fMgmtDecodeFail;
	uint32_t       fMgmtParseFail;
	uint32_t       fWmiEvScanCnt;
	uint32_t       fWmiEvChanInfoCnt;
	uint32_t       fChanInfoErr;
	int32_t        fChanInfoLastNf;
	uint32_t       fChanInfoMaxCyc;
	uint32_t       fChanInfoMaxClr;
	uint32_t       fChanInfoSumRxFrm;
	uint32_t       fChanInfoSumTxFrm;
	int32_t        fChan2gNf;
	uint32_t       fChan2gMaxClr;
	uint32_t       fChan2gSumRxFrm;
	uint32_t       fChan2gSumTxFrm;
	int32_t        fChan5gNf;
	uint32_t       fChan5gMaxClr;
	uint32_t       fChan5gSumRxFrm;
	uint32_t       fChan5gSumTxFrm;
	uint32_t       fChanMacClkMhz;
	int32_t        fChanChainNf[2];
	uint32_t       fWmiEvOtherCnt;
	uint32_t       fWmiLastOtherEvId;
	uint32_t       fWmiOtherEvIds[4];
	uint32_t       fWmiOtherEvUnique;
	uint32_t       fPostScanWrapIs;
	uint32_t       fPostScanRawIsMask;
	uint32_t       fCe4PostSrri;
	uint32_t       fCe4PostWrIdx;
	uint32_t       fHttPostIdx;
	uint32_t       fHttPostNonZero;
	uint32_t       fWmiEvPhyErrCnt;
	bool           fSvcExtSeen;
	uint32_t       fSvcExtConcCfg;
	uint32_t       fSvcExtFwCfg;
	uint32_t       fSvcExtVerExt;
	uint32_t       fRegCcStatus;
	uint32_t       fRegCcAlpha2;
	uint32_t       fRegCcN2g;
	uint32_t       fRegCcN5g;
	bool           fRegCcSeen;
	bool           fPassiveScanTried;
	bool           fPdevStatsReady;
	WcnWmiPdevStats fPdevStats;
	uint32_t       fBssCount;
	WcnScanBss     fBssList[kWcnMaxScanBss];

	/* W4a STA / HTT / WPA2 4-way handshake state. */
	WcnStaState    fStaState;
	WcnScanBss     fJoinedBss;
	bool           fVdevStarted;
	bool           fVdevStartRespOk;
	bool           fVdevStartRespSeen;
	bool           fVdevStoppedSeen;
	bool           fPeerCreated;
	bool           fPeerMapSeen;
	bool           fPeerUnmapSeen;
	bool           fMgmtTxComplSeen;
	uint16_t       fApPeerId;
	bool           fAuthRespSeen;
	uint16_t       fAuthRespStatus;
	bool           fAssocRespSeen;
	uint16_t       fAssocRespStatus;
	uint16_t       fAssocAid;
	bool           fSecIndSeen;
	uint32_t       fSecIndCount;
	uint8_t        fJoinBssid[6];
	uint16_t       fJoinFreqMhz;
	bool           fJoinSecured;
	bool           fJoinUseSha256;
	bool           fJoinUseSae;
	bool           fJoinPmfActive;
	uint8_t        fJoinPmk[32];
	uint8_t        fJoinRsnIe[64];
	uint32_t       fJoinRsnIeLen;
	uint8_t        fJoinSnonce[32];
	uint8_t        fJoinPtk[48];
	bool           fJoinPtkReady;
	uint8_t        fJoinGtk[32];
	uint32_t       fJoinGtkLen;
	uint8_t        fJoinGtkIdx;
	bool           fJoinGtkReady;
	uint8_t        fJoinIgtk[16];
	uint16_t       fJoinIgtkId;
	uint8_t        fJoinIgtkIpn[6];
	bool           fJoinIgtkReady;
	/* W7c WPA3-SAE Dragonfly handshake RX scratch */
	bool           fSaeCommitRx;
	bool           fSaeAntiClogRx;
	bool           fSaeConfirmRx;
	uint16_t       fSaeCommitStatus;
	uint16_t       fSaeConfirmStatus;
	uint8_t        fSaePeerScalar[32];
	uint8_t        fSaePeerElemX[32];
	uint8_t        fSaePeerElemY[32];
	uint8_t        fSaeToken[64];
	uint32_t       fSaeTokenLen;
	uint16_t       fSaePeerSendConfirm;
	uint8_t        fSaePeerConfirm[32];
	bool           fJoinM4Sent;
	uint16_t       fJoinM4MsduId;
	bool           fJoinM4TxDone;
	bool           fJoinVdevUp;
	uint8_t        fPendingM1Buf[256];
	uint32_t       fPendingM1Len;
	uint32_t       fJoinM1Rx;
	uint32_t       fJoinM1Deferred;
	uint32_t       fJoinM2Tx;
	uint32_t       fJoinM3Rx;
	uint32_t       fJoinM3MicFail;
	uint16_t       fJoinM1KeyVer;
	uint16_t       fJoinKeyDescVer;
	bool           fKeysInstalled;
	bool           fWantPowerSave;
	bool           fPowerSaveActive;
	uint32_t       fPsTransitions;
	int16_t        fLastRssiEvDbm;
	uint64_t       fLastRssiEvMs;
	uint32_t       fDataTxSubmitted;
	uint32_t       fDataTxCompleted;
	uint32_t       fDataTxErrors;
	uint32_t       fDataRxDelivered;
	uint32_t       fDataRxDropped;
	uint32_t       fEapolRxCount;
	uint32_t       fEapolTxCount;
	WcnRxDataFn    fRxDataCb;
	void          *fRxDataCtx;
	WcnLinkEventFn fLinkCb;
	void          *fLinkCtx;
};

IOReturn      sweet_wcn3990_run_scan(IOQcomICNSS *icnss);
IOReturn      sweet_wcn3990_start_runtime(IOQcomICNSS *icnss, bool isRecovery = false, bool skipInitialScan = false);
IOQcomWcn3990 *sweet_wcn3990_get_active(void);
void          sweet_wcn3990_stop(void);
void          sweet_wcn3990_on_pdr_down(void);
void          sweet_wcn3990_stop_for_recovery(void);
void          sweet_wcn3990_set_power_save(bool enable);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_WCN3990_H */
