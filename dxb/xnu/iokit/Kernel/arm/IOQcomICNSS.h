/*
 * Qualcomm SM8150 WCN3990 Integrated Wi-Fi Platform Driver (IOQcomICNSS) — W0 + W1 Bring-Up.
 *
 * ADT-matched singleton (/arm-io/icnss, "qcom,sm8150-icnss"):
 *   - Hardware geometry from LG G8X sm8150.dtsi:
 *       * SNOC MMIO: 0x18800000 / 0x800000 (8 MiB, NOT mapped in W0/W1)
 *       * 12 Copy-Engine GIC SPIs: SPI 414..425 -> INTID 446..457 (level-high, flags=4)
 *       * apps_smmu Stream ID: 0x0640 / mask 0x1, Stage-1 IOVA 0xA0000000 / 256 MiB
 *       * LG G8X pil_wlan_fw_mem MSA region: 0x8BC00000 / 0x180000 (1.5 MiB)
 *       * LG G8X 4-rail PMIC VRM supplies: ldoa1 (752 mV), ldoa7 (1800 mV),
 *         ldoc2 (1304 mV), ldoc11 (3104 mV) via single-writer SweetRPMh (NO ldoc10!).
 *       * AOSS QMP clock: {class: clock, res: qdss, val: 1/0}.
 *   - Boot-arg `sweeticnss`:
 *       * 0: disabled (0 writes)
 *       * 1: W0 zero-write reconnaissance only (ADT/SMMU check, FTM MAC, PDR, WLFW 0x0020)
 *       * 2: W1 bring-up only (SMMU + MSA + CAP + 4-rail VRM + QDSS)
 *       * 3: W2 full QMI WLFW handshake (default): W1 + HOST_CAP (0x34) +
 *            DYN_FEATURE_MASK (0x3b) + read-only ext4 vendor_a BDF (modem_a fallback) +
 *            chunked BDF_DOWNLOAD (0x25) + CAL_REPORT (0x26) + wait FW_READY_IND (0x21) +
 *            MAC_ADDR (0x33), with symmetric teardown on shutdown/reboot.
 */
#ifndef IOQCOM_ICNSS_H
#define IOQCOM_ICNSS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "IOQcomQRTR.h"
#include "IOQcomQMI.h"
#if !defined(SWEET_ICNSS_HOST_TEST)
#include "IOQcomIommuDomain.h"
#endif

class SweetRPMh;

enum : uint32_t {
	kIOQcomIcnssAbiVersion         = 1u,
	kIOQcomIcnssCeIrqCount         = 12u,
	kIOQcomIcnssExpectedMmioBase   = 0x18800000u,
	kIOQcomIcnssExpectedMmioSize   = 0x00800000u,
	kIOQcomIcnssDefaultCeIntidBase = 446u, /* SPI 414 + 32 */
	kIOQcomIcnssIrqLevelHigh       = 4u,
	kIOQcomIcnssDefaultSid         = 0x0640u,
	kIOQcomIcnssDefaultSidMask     = 0x0001u,
	kIOQcomIcnssDefaultMsaBase     = 0x8bc00000u,
	kIOQcomIcnssDefaultMsaSize     = 0x00180000u,
	kIOQcomIcnssDefaultIovaBase    = 0xa0000000u,
	kIOQcomIcnssDefaultIovaSize    = 0x10000000u,
	kIOQcomIcnssMaxMsaRegions      = 2u,
	kIOQcomIcnssVrmRailCount       = 4u,   /* LG G8X: ldoa1, ldoa7, ldoc2, ldoc11 (NO ldoc10!) */
	kIOQcomIcnssFtmMacOffset       = 0x6000u, /* LGFTM_WLAN_MAC_ADDR item 6 in LUN 0 ftm */
	kIOQcomIcnssMaxBdfBytes        = 131072u, /* 128 KiB BDF ceiling (LG G8X bdwlan.bin = 26,328 B) */

	/* QMI Services & Message IDs (verified against LG SM8150 qmi_wlfw_v01.h). */
	kIOQcomIcnssQmiSvcServregNotif = 66u,          /* 0x42 SERVREG_NOTIF */
	kIOQcomIcnssServregWlanInst    = 46081u,       /* (180 << 8) | 1 */
	kIOQcomPdrMsgRegister          = 0x0020u,
	kIOQcomPdrMsgStateInd          = 0x0022u,
	kIOQcomPdrMsgStateAck          = 0x0023u,

	kIOQcomIcnssQmiSvcWlfw         = 69u,          /* 0x45 WLFW */
	kIOQcomWlfwMsgIndRegister      = 0x0020u,
	kIOQcomWlfwIndFwReady          = 0x0021u,
	kIOQcomWlfwMsgCap              = 0x0024u,
	kIOQcomWlfwMsgBdfDownload      = 0x0025u,
	kIOQcomWlfwMsgCalReport        = 0x0026u,
	kIOQcomWlfwIndMsaReady         = 0x002bu,
	kIOQcomWlfwIndPinConnect       = 0x002cu,
	kIOQcomWlfwMsgMsaInfo          = 0x002du,
	kIOQcomWlfwMsgMsaReady         = 0x002eu,
	kIOQcomWlfwMsgIni              = 0x002fu,
	kIOQcomWlfwMsgMacAddr          = 0x0033u,
	kIOQcomWlfwMsgHostCap          = 0x0034u,
	kIOQcomWlfwIndFwInitDone       = 0x0038u,
	kIOQcomWlfwIndFatal            = 0x0039u,
	kIOQcomWlfwMsgDynFeatureMask   = 0x003bu,
	kIOQcomWlfwMaxDataSize         = 6144u,        /* QMI_WLFW_MAX_DATA_SIZE_V01 */
	kIOQcomWlfwDefaultDynFeatMask  = 0x01u,        /* ICNSS_DEFAULT_FEATURE_MASK */
	kIOQcomWlfwIndClientId         = 0x4b4e454cu,  /* "KNEL" */
	kIOQcomWlfwProbeTimeoutMs      = 3000u,
	kIOQcomWlfwBdfTimeoutMs        = 5000u,
	kIOQcomWlfwFwReadyTimeoutMs    = 10000u,
};

struct IOQcomWlfwMsaRegion {
	uint64_t addr;
	uint32_t size;
	uint8_t  secureFlag; /* 0: HLOS -> MSS|WLAN|WLAN_CE, 1: HLOS -> MSS|WLAN */
	uint32_t assignedOwnersMask;
};

struct IOQcomWlfwCapInfo {
	bool     hasChipInfo;
	uint32_t chipId;
	uint32_t chipFamily;
	bool     hasBoardInfo;
	uint32_t boardId;
	bool     hasSocInfo;
	uint32_t socId;
	bool     hasFwVersion;
	uint32_t fwVersion;
	char     fwTimestamp[36];
};

struct IOQcomIcnssVrmRailSpec {
	const char *name;
	uint32_t    voltageMv;
	uint32_t    mode;
};

struct IOQcomIcnssSnapshot {
	bool     ready;
	uint32_t mode;
	uint64_t mmioBase;
	uint64_t mmioSize;
	uint32_t ceIrqCount;
	uint32_t ceIntidFirst;
	uint32_t ceIntidLast;
	uint32_t sid;
	uint32_t sidMask;
	uint64_t msaBase;
	uint64_t msaSize;
	uint64_t iovaBase;
	uint64_t iovaSize;
	bool     smmuChecked;
	bool     smmuSidFree;
	uint32_t smmuFreeCb;
	uint32_t smmuFreeSmr;
	bool     smmuActive;
	uint32_t smmuCb;
	uint32_t smmuSmr;
	bool     qrtrBound;
	uint32_t qrtrWatchId;
	bool     pdrSubscribed;
	uint32_t pdrState;
	uint32_t pdrAcks;
	bool     macValid;
	uint8_t  mac[6];
	bool     wlfwArrived;
	uint32_t wlfwInstance;
	uint32_t wlfwNode;
	uint32_t wlfwPort;
	bool     indRegAttempted;
	bool     indRegOk;
	uint16_t indRegQmiErr;
	bool     hasFwStatus;
	uint64_t fwStatus;
	uint32_t msaRegionCount;
	bool     msaAssigned;
	bool     msaReadySent;
	bool     capOk;
	IOQcomWlfwCapInfo cap;
	bool     vrmPowered;
	bool     qdssOn;
	bool     w1Ready;
	bool     hostCapOk;
	bool     dynFeatOk;
	bool     msaReadyInd;
	bool     bdfLoaded;
	bool     bdfFromVendor;
	uint32_t bdfSize;
	uint32_t bdfSegs;
	bool     bdfDownloaded;
	bool     calReportOk;
	bool     fwReadyInd;
	bool     macAddrSent;
	bool     w2Ready;
	uint32_t indCount;
	uint32_t writes;
};

/* Read-only ext4 single-file reader callback & entrypoint (0 writes, host-testable). */
typedef bool (*IOQcomExt4ReadAtFn)(void *ctx, uint64_t byteOffset, void *dst, uint32_t len);
IOReturn ioQcomExt4ReadFile(IOQcomExt4ReadAtFn readAt, void *ctx,
    const char *absPath, uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut);

/* Standalone WLFW / PDR / MAC codecs (host-testable, zero hardware access). */
bool ioQcomIcnssValidateMac(const uint8_t mac[6]);
bool ioQcomWlfwEncodeIndRegisterReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwDecodeIndRegisterResp(const void *tlvData, uint32_t tlvLen,
    uint16_t *qmiErrOut, bool *hasFwStatusOut, uint64_t *fwStatusOut);
bool ioQcomWlfwEncodeHostCapReq(uint32_t daemonSupport,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeDynFeatureMaskReq(uint64_t mask,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeMsaInfoReq(uint64_t msaBase, uint32_t msaSize,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwDecodeMsaInfoResp(const void *tlvData, uint32_t tlvLen,
    uint64_t msaBase, uint64_t msaSize,
    IOQcomWlfwMsaRegion *regionsOut, uint32_t *countOut, uint16_t *qmiErrOut);
bool ioQcomWlfwDecodeCapResp(const void *tlvData, uint32_t tlvLen,
    IOQcomWlfwCapInfo *capOut, uint16_t *qmiErrOut);
bool ioQcomWlfwEncodeBdfDownloadReq(uint32_t fileId, uint32_t totalSize,
    uint32_t segId, const uint8_t *chunk, uint16_t chunkLen, bool isEnd,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeCalReportReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeMacAddrReq(const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomPdrEncodeRegisterReq(const char *domain, uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomPdrDecodeStateInd(const void *tlvData, uint32_t tlvLen, const char *expectedDomain,
    uint32_t *stateOut, uint16_t *txnIdOut);
bool ioQcomPdrEncodeAckReq(const char *domain, uint16_t txnId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);

class IOQcomICNSS : public IOService
{
	OSDeclareDefaultStructors(IOQcomICNSS)

public:
	static IOQcomICNSS *copyController(void);
	static const IOQcomIcnssVrmRailSpec *vrmRailTable(uint32_t *countOut = NULL);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	IOReturn copySnapshot(IOQcomIcnssSnapshot *out);
	bool     copyWlanMac(uint8_t out[6]);
	void     shutdownNow(void);

	/* Virtual platform hooks for host ASan/UBSan & mutation tests. */
	virtual bool     checkSmmuReadOnly(uint32_t sid, uint32_t sidMask,
	    bool *sidFreeOut, uint32_t *freeCbOut, uint32_t *freeSmrOut);
	virtual bool     readFtmWlanMac(uint8_t macOut[6]);
	virtual IOReturn setupSmmuStage1(uint32_t *cbOut, uint32_t *smrOut);
	virtual void     teardownSmmuStage1(void);
	virtual IOReturn scmAssignMsaRegion(uint64_t physAddr, uint32_t sizeBytes,
	    uint32_t srcVmMask, uint32_t dstVmMask, uint32_t perm);
	virtual IOReturn setVrmRail(const char *railName, uint32_t voltageMv,
	    uint32_t mode, bool enable);
	virtual IOReturn setQdssClock(bool enable);
	virtual IOReturn probeWlfwIndRegister(uint32_t node, uint32_t port,
	    uint16_t *qmiErrOut, bool *hasFwStatusOut, uint64_t *fwStatusOut);
	virtual IOReturn sendWlfwSync(uint32_t node, uint32_t port, uint16_t msgId,
	    const void *reqTlv, uint32_t reqLen,
	    void *respTlv, uint32_t respCap, uint32_t *respLenOut);
	virtual IOReturn loadBdfFile(uint8_t *dst, uint32_t dstCap,
	    uint32_t *sizeOut, bool *fromVendorOut);
	virtual bool     waitForIndicationFlag(const bool *flag, uint32_t timeoutMs);

	/* Exposed for host tests to drive async callbacks deterministically. */
	void handleWlfwServiceEvent(bool arrived, uint32_t service, uint32_t instance,
	    uint32_t node, uint32_t port);
	void handleWlfwIndication(uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	void handlePdrServiceEvent(bool arrived, uint32_t service, uint32_t instance,
	    uint32_t node, uint32_t port);
	void handlePdrIndication(uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);

protected:
	static bool qrtrMatchedHandler(void *ctx, IOQcomQRTR *qrtr);
	static void bindWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void probeWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void pdrWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void wlfwWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
	    uint32_t instance, uint32_t node, uint32_t port);
	static void pdrWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
	    uint32_t instance, uint32_t node, uint32_t port);
	static void wlfwIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	static void pdrIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);

	bool     parseAdtProperties(IOService *provider);
	void     tryScheduleBindWork(void);
	void     runBindWork(void);
	void     runPdrWork(void);
	void     runWlfwProbeWork(void);
	void     wakeIndicationWaiters(void);
	IOReturn powerRailsAndQdss(bool enable);
	void     revokeMsaRegions(void);
	void     shutdown(void);
	void     releaseResources(void);

	IOLock         *fLock;
	IOSimpleLock   *fIndWaitLock;
	uint32_t        fIndWaitEpoch;
	uint32_t        fIndWaitChan;
	IOService      *fProvider;
	IOQcomQRTR     *fQrtr;
	IONotifier     *fQrtrNotifier;
	SweetRPMh      *fRpmh;
	uint64_t        fRpmhClient;
	thread_call_t   fBindCall;
	thread_call_t   fProbeCall;
	thread_call_t   fPdrCall;
	IOQcomQmiClient fWlfwClient;
	IOQcomQmiClient fPdrClient;

	uint32_t        fMode;
	bool            fReady;
	bool            fStopping;
	bool            fSuperStarted;
	bool            fBindScheduled;
	bool            fProbeScheduled;
	bool            fPdrScheduled;

	/* Validated ADT hardware description. */
	uint64_t        fMmioBase;
	uint64_t        fMmioSize;
	uint32_t        fCeIrqCount;
	uint32_t        fCeIntids[kIOQcomIcnssCeIrqCount];
	uint32_t        fSid;
	uint32_t        fSidMask;
	uint64_t        fMsaBase;
	uint64_t        fMsaSize;
	uint64_t        fIovaBase;
	uint64_t        fIovaSize;

	/* SMMU state. */
	bool            fSmmuChecked;
	bool            fSmmuSidFree;
	uint32_t        fSmmuFreeCb;
	uint32_t        fSmmuFreeSmr;
	bool            fSmmuActive;
	uint32_t        fSmmuCb;
	uint64_t        fSmmuCbToken;
	uint32_t        fSmmuSmr;
	uint64_t        fSmmuSmrToken;
#if !defined(SWEET_ICNSS_HOST_TEST)
	IOQcomIommuDomain fIommuDomain;
#endif

	/* Factory Wi-Fi MAC (LUN 0 ftm@0x6000, DMS fallback). */
	bool            fMacValid;
	uint8_t         fMac[6];

	/* QRTR PDR (SERVREG_NOTIF 66:46081) state. */
	uint32_t        fPdrWatchId;
	bool            fPdrArrived;
	uint32_t        fPdrNode;
	uint32_t        fPdrPort;
	bool            fPdrSubscribed;
	uint32_t        fPdrState;
	uint32_t        fPdrAcks;
	bool            fPdrAckPending;
	uint16_t        fPdrAckTxnId;

	/* QRTR WLFW (69) + W1 bring-up state. */
	bool            fQrtrBound;
	uint32_t        fQrtrWatchId;
	bool            fWlfwArrived;
	uint32_t        fWlfwInstance;
	uint32_t        fWlfwNode;
	uint32_t        fWlfwPort;
	bool            fIndRegAttempted;
	bool            fIndRegOk;
	uint16_t        fIndRegQmiErr;
	bool            fHasFwStatus;
	uint64_t        fFwStatus;
	uint32_t        fMsaRegionCount;
	IOQcomWlfwMsaRegion fMsaRegions[kIOQcomIcnssMaxMsaRegions];
	bool            fMsaAssigned;
	bool            fMsaReadySent;
	bool            fCapOk;
	IOQcomWlfwCapInfo fCap;
	bool            fVrmTouched;
	bool            fVrmPowered;
	bool            fQdssOn;
	bool            fW1Ready;
	bool            fHostCapOk;
	bool            fDynFeatOk;
	bool            fMsaReadyInd;
	bool            fBdfLoaded;
	bool            fBdfFromVendor;
	uint32_t        fBdfSize;
	uint32_t        fBdfSegs;
	bool            fBdfDownloaded;
	bool            fCalReportOk;
	bool            fFwReadyInd;
	bool            fMacAddrSent;
	bool            fW2Ready;
	uint32_t        fIndCount;
	uint32_t        fWrites;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#ifdef __cplusplus
extern "C" {
#endif
#if defined(ARM64_BOARD_CONFIG_MH2LM)
void sweet_icnss_shutdown(void);
#endif
#ifdef __cplusplus
}
#endif

#endif /* IOQCOM_ICNSS_H */
