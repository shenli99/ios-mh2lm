/*
 * Qualcomm SM8150 WCN3990 Native SNOC Wi-Fi Driver (IOQcomWcn3990) — W3b Bring-Up.
 *
 * Self-contained XNU C++ driver layered strictly on top of single-writer IOQcomICNSS:
 *   - Copy Engine (CE0 TX HTC, CE1 RX HTT+HTC, CE2 RX WMI, CE3 TX WMI) with
 *     64-bit WCN3990 descriptors, DDR RRI, contiguous Stage-1 IOVA DMA pools
 *     (zero per-packet map/unmap, zero leaks), and level-high GICv3 CE IRQs
 *     (mask-in-ISR -> thread_call drain -> clear HOST_IS -> unmask).
 *   - HTC handshake: READY (1) -> CONNECT_SERVICE (2) for HTT (0x0300) &
 *     WMI_CONTROL (0x0100) -> SETUP_COMPLETE_EX (5).
 *   - WMI-TLV handshake & live 2.4G/5G scan:
 *     SERVICE_READY (0x0001) -> host_memory_chunk alloc -> INIT (0x0001) ->
 *     READY (0x0002) -> VDEV_CREATE (0x5001, STA) -> SCAN_CHAN_LIST (0x3003) ->
 *     START_SCAN (0x3001) -> live MGMT_RX (0x7001) Beacon/ProbeResp parsing ->
 *     SCAN_EVENT COMPLETED (0x3001) -> clean teardown.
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
	kWcnHttMsgVerReq            = 0u,    /* HTT_H2T_MSG_TYPE_VERSION_REQ */
	kWcnHttMsgRxRingCfg         = 2u,    /* HTT_H2T_MSG_TYPE_RX_RING_CFG */
	kWcnHttMsgAggrCfg           = 5u,    /* HTT_H2T_MSG_TYPE_AGGR_CFG */
	kWcnHttMsgFragDescBankCfg   = 6u,    /* HTT_H2T_MSG_TYPE_FRAG_DESC_BANK_CFG */
	kWcnHttT2hVerConf           = 0u,    /* HTT_T2H_MSG_TYPE_VERSION_CONF */
	/* Normal STA/scan RX ring flags (LG G8X qcacld-3.0 htt_h2t.c:520-571):
	 * MGMT_RX=0 so WCN3990 delivers Beacons/ProbeResps via WMI_MGMT_RX_EVENTID. */
	kWcnHttRxFlagsScan          = 0x0fc2u,
	kWcnMaxHostMemChunks        = 16u,
	kWcnMaxHostMemChunkBytes    = 131072u, /* 128 KiB contiguous chunk cap */
	kWcnMaxScanBss              = 64u,
	kWcnScanChanCount           = 22u,   /* 13x 2.4 GHz + 9x 5 GHz non-DFS */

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
	kWcnWmiCmdVdevSetParam      = 0x5008u,
	kWcnWmiCmdStaPsParam        = 0x9002u,
	kWcnWmiCmdRequestStats      = 0x16001u,

	kWcnWmiEvServiceReady       = 0x0001u,
	kWcnWmiEvReady              = 0x0002u,
	kWcnWmiEvServiceAvailable   = 0x0003u,
	kWcnWmiEvScan               = 0x3001u,
	kWcnWmiEvChanInfo           = 0x4002u,
	kWcnWmiEvPhyErr             = 0x4003u,
	kWcnWmiEvSvcReadyExt        = 0x4009u,
	kWcnWmiEvMgmtRx             = 0x7001u,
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
	kWcnWmiTagVdevSetParamCmd   = 95u,
	kWcnWmiTagStaPsParamCmd     = 109u,
	kWcnWmiTagRequestStatsCmd   = 143u,
	kWcnWmiStatPdev             = (1u << 2),
	kWcnWmiStatMib              = (1u << 7),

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
	uint32_t seenCount;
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
bool ioQcomWcnEncodeWmiStaPsParam(uint32_t vdevId, uint32_t paramId, uint32_t paramValue,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiScanChanList(const uint16_t *freqsMhz, uint32_t count,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWcnEncodeWmiStartScan(uint32_t vdevId, uint32_t scanId,
    const uint16_t *freqsMhz, uint32_t count, const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut, bool passive = false);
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

class IOQcomWcn3990 {
public:
	IOQcomWcn3990(void);
	virtual ~IOQcomWcn3990(void);

	IOReturn runBringupAndScan(IOQcomICNSS *icnss);
	void     stop(void);
	void     copySnapshot(Wcn3990Snapshot *out);
	uint32_t copyScanResults(WcnScanBss *out, uint32_t maxCount);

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

	static void ceIrqTrampoline(void *ctx, uint32_t ceIdx);
	static void ceWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);

	IOReturn initCopyEngines(void);
	void     teardownCopyEngines(bool hwAlive = false);
	IOReturn initTxPipe(uint32_t ceId, uint32_t nentries, uint32_t bufSize = kWcnCeBufSize);
	IOReturn initRxPipe(uint32_t ceId, uint32_t nentries);
	void     postInitialRxBuffers(uint32_t ceId);
	IOReturn ceSendPacket(uint32_t ceId, uint8_t transferId, const void *data, uint32_t len);
	void     serviceCePipe(uint32_t ceId);
	void     handleRxPacket(uint32_t ceId, const uint8_t *data, uint32_t len);
	void     processHtcTrailer(const uint8_t *trailer, uint32_t len);
	void     handleHtcControlRx(const uint8_t *payload, uint32_t len);
	void     handleHttRx(const uint8_t *payload, uint32_t len);
	void     handleWmiEventRx(const uint8_t *payload, uint32_t len);
	void     recordScanBss(const WcnScanBss &bss);
	IOReturn htcSend(uint8_t eid, uint32_t ceId, const void *payload, uint32_t len);
	IOReturn wmiSendCmd(uint32_t cmdId, const void *tlv, uint32_t tlvLen);
	IOReturn setupHtt(void);
	void     freeHttResources(void);
	IOReturn allocHostMemChunks(const WcnWmiSvcReadyInfo &svc);
	void     freeHostMemChunks(void);
	void     wakeWaiters(void);

	IOQcomICNSS   *fIcnss;
	IOLock        *fLock;
	IOSimpleLock  *fWaitLock;
	uint32_t       fWaitEpoch;
	uint32_t       fWaitChan;
	thread_call_t  fCeWorkCall;
	uint32_t       fCePendingMask;
	bool           fStopping;

	IOQcomIcnssDmaBuf fRriDma;
	CePipe            fPipes[kWcnCePipeMax];
	IOQcomIcnssDmaBuf fHttRxRingDma;
	IOQcomIcnssDmaBuf fHttRxIdxDma;
	IOQcomIcnssDmaBuf fHttRxBufChunks[kWcnHttRxBufChunkCount];
	IOQcomIcnssDmaBuf fHttFragDescDma;
	IOQcomIcnssDmaBuf fHostChunksDma[kWcnMaxHostMemChunks];
	WcnWmiHostMemChunk fHostChunks[kWcnMaxHostMemChunks];
	uint32_t          fHostChunkCount;

	bool           fCeReady;
	bool           fHtcReady;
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
	bool           fScanStarted;
	bool           fScanCompleted;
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
};

IOReturn sweet_wcn3990_run_scan(IOQcomICNSS *icnss);
void     sweet_wcn3990_stop(void);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_WCN3990_H */
