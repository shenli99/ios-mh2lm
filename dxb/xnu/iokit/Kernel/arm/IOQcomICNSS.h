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
 *       * 3: W2 full QMI WLFW handshake only (through FW_READY_IND 0x21 + MAC_ADDR 0x33)
 *       * 4: W3a SNOC platform bridge (default): W2 + SNOC MMIO map + 12 CE GICv3 IRQs
 *            (masked until client enables) + Stage-1 IOVA DMA allocator self-test +
 *            WLFW_WLAN_CFG (0x23) + WLFW_WLAN_MODE (0x22 MISSION -> CE MMIO readback -> OFF),
 *            plus full runtime MMIO/IRQ/DMA/QMI APIs for W3b ath10k, with symmetric teardown.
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
#include "IOQcomExt4.h"
#if !defined(SWEET_ICNSS_HOST_TEST)
#include "IOQcomIommuDomain.h"
#endif

class IOMemoryMap;
class SweetRPMh;
class IOQcomSMP2P;
template <typename T>
struct IOQcomSingletonSlot;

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
	kIOQcomWlfwMsgWlanMode         = 0x0022u,
	kIOQcomWlfwMsgWlanCfg          = 0x0023u,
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
	kIOQcomWlfwModeMission         = 0u,
	kIOQcomWlfwModeOff             = 4u,
	kIOQcomWlfwMaxDataSize         = 6144u,        /* QMI_WLFW_MAX_DATA_SIZE_V01 */
	kIOQcomWlfwDefaultDynFeatMask  = 0x01u,        /* ICNSS_DEFAULT_FEATURE_MASK */
	kIOQcomWlfwIndClientId         = 0x4b4e454cu,  /* "KNEL" */
	kIOQcomWlfwProbeTimeoutMs      = 3000u,
	kIOQcomWlfwBdfTimeoutMs        = 5000u,
	kIOQcomWlfwFwReadyTimeoutMs    = 10000u,

	/* WCN3990 SNOC CE register offsets (LG SM8150 ath10k/hw.c). */
	kIOQcomWcn3990Ce0Base          = 0x00240000u,
	kIOQcomWcn3990CeStride         = 0x00001000u,
	kIOQcomWcn3990CeCtrl1Off       = 0x00000018u,
	kIOQcomWcn3990CeHostIeOff      = 0x0000002cu,
	kIOQcomWcn3990CeSrWrIdxOff     = 0x0000003cu,
	kIOQcomWcn3990CeDstWrIdxOff    = 0x00000040u,
	kIOQcomWcn3990CeWrapBase       = 0x0024c000u,
	kIOQcomWcn3990CeWrapIntrSumOff = 0x0024c000u,
	kIOQcomWcn3990CeRriLowOff      = 0x0024c004u,
	kIOQcomWcn3990CeRriHighOff     = 0x0024c008u,
	kIOQcomIcnssMaxIovaExtents     = 64u,
};

struct IOQcomWlfwCeTgtPipeCfg {
	uint32_t pipeNum;
	uint32_t pipeDir;
	uint32_t nentries;
	uint32_t nbytesMax;
	uint32_t flags;
};

struct IOQcomWlfwCeSvcPipeCfg {
	uint32_t serviceId;
	uint32_t pipeDir;
	uint32_t pipeNum;
};

struct IOQcomWlfwShadowRegCfg {
	uint16_t ceId;
	uint16_t regOffset;
};

struct IOQcomIcnssDmaBuf {
	void     *va;
	uint64_t  pa;
	uint64_t  iova;
	size_t    size;
	void     *cookie;
	bool      mapped;
};

typedef void (*IOQcomIcnssCeIrqHandler)(void *ctx, uint32_t ceIdx);

/* Pure coalescing Stage-1 IOVA free-extent allocator (zero leaks, host-testable). */
struct IOQcomIcnssIovaExtent {
	uint64_t base;
	uint64_t size;
};

class IOQcomIcnssIovaPool {
public:
	void     reset(uint64_t base, uint64_t size);
	bool     alloc(uint64_t size, uint64_t *iovaOut);
	bool     free(uint64_t iova, uint64_t size);
	uint32_t liveCount(void) const { return fLiveCount; }
	uint64_t liveBytes(void) const { return fLiveBytes; }
	uint32_t extentCount(void) const { return fExtentCount; }

private:
	uint64_t fBase        = 0ULL;
	uint64_t fSize        = 0ULL;
	uint32_t fExtentCount = 0u;
	uint32_t fLiveCount   = 0u;
	uint64_t fLiveBytes   = 0ULL;
	IOQcomIcnssIovaExtent fExtents[kIOQcomIcnssMaxIovaExtents];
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

struct IOQcomWlfwPinConnectInfo {
	bool     hasPwr;
	uint32_t pwrResult;
	bool     hasPhyIo;
	uint32_t phyIoResult;
	bool     hasRf;
	uint32_t rfResult;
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
	bool     pinConnectSeen;
	IOQcomWlfwPinConnectInfo pinConnect;
	bool     fwReadyInd;
	bool     macAddrSent;
	bool     w2Ready;
	bool     mmioMapped;
	uint32_t ceIrqRegistered;
	uint32_t ceIrqSpurious;
	bool     wlanCfgOk;
	bool     wlanModeMission;
	bool     wlanModeOffOk;
	bool     dmaSelfTestOk;
	uint32_t dmaLiveCount;
	uint64_t dmaLiveBytes;
	uint32_t ceWrapIntrSum;
	uint32_t ce0Ctrl1;
	uint32_t ce1Ctrl1;
	uint32_t smmuCbFsr;
	bool     w3aReady;
	bool     pmAttached;
	bool     displaySleeping;
	bool     pmSystemSleeping;
	bool     systemSleeping;
	bool     smp2pBound;
	uint32_t sleepCount;
	uint32_t wakeCount;
	uint32_t crashDetectCount;
	uint32_t pdrRecoveryCount;
	uint32_t indCount;
	uint32_t writes;
};

/* Re-exported from IOQcomExt4.h for backward compatibility (0 writes, host-testable). */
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
bool ioQcomWlfwDecodePinConnectInd(const void *tlvData, uint32_t tlvLen,
    IOQcomWlfwPinConnectInfo *pinOut);
bool ioQcomWlfwEncodeBdfDownloadReq(uint32_t fileId, uint32_t totalSize,
    uint32_t segId, const uint8_t *chunk, uint16_t chunkLen, bool isEnd,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeCalReportReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeMacAddrReq(const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeWlanCfgReq(const IOQcomWlfwCeTgtPipeCfg *tgtCfg, uint32_t tgtCount,
    const IOQcomWlfwCeSvcPipeCfg *svcCfg, uint32_t svcCount,
    const IOQcomWlfwShadowRegCfg *shadowCfg, uint32_t shadowCount,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeDefaultWlanCfgReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwEncodeWlanModeReq(uint32_t mode, uint8_t hwDebug,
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
	static void notifyDisplaySleep(bool sleeping);
	static const IOQcomIcnssVrmRailSpec *vrmRailTable(uint32_t *countOut = NULL);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;
#if !defined(SWEET_ICNSS_HOST_TEST)
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
	    IOService *whatDevice) override;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
	    IOService *whatDevice) override;
#endif

	IOReturn copySnapshot(IOQcomIcnssSnapshot *out);
	bool     copyWlanMac(uint8_t out[6]);
	void     shutdownNow(void);

	/* W3a/W3b runtime platform bridge for ath10k SNOC (MMIO, 12 CE IRQs, Stage-1 DMA, WLFW). */
	IOReturn readMmio32(uint32_t offset, uint32_t *valOut);
	IOReturn writeMmio32(uint32_t offset, uint32_t val);
	IOReturn attachCeIrq(uint32_t ceIdx, IOQcomIcnssCeIrqHandler handler, void *ctx);
	IOReturn detachCeIrq(uint32_t ceIdx);
	IOReturn enableCeIrq(uint32_t ceIdx);
	IOReturn disableCeIrq(uint32_t ceIdx);
	IOReturn allocDma(size_t size, IOQcomIcnssDmaBuf *out);
	void     freeDma(IOQcomIcnssDmaBuf *buf);
	IOReturn sendWlanConfigDefault(uint16_t *qmiErrOut = NULL);
	IOReturn setWlanMode(uint32_t mode, uint16_t *qmiErrOut = NULL);
	enum : uint32_t {
		kLifecycleBooting      = 0u,
		kLifecycleReady        = 1u,
		kLifecycleUnavailable  = 2u,
	};

	IOReturn disableWlanForTeardown(uint16_t *qmiErrOut = NULL);
	IOReturn enableWlanForResume(uint16_t *qmiErrOut = NULL);
	bool     isW3aReady(void);
	uint32_t getLifecycleState(void);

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
	virtual IOReturn mapSnocMmio(void);
	virtual void     unmapSnocMmio(void);
	virtual uint32_t hwReadMmio32(uint32_t offset);
	virtual void     hwWriteMmio32(uint32_t offset, uint32_t val);
	virtual IOReturn hwRegisterCeIrq(uint32_t ceIdx);
	virtual void     hwUnregisterCeIrq(uint32_t ceIdx);
	virtual IOReturn hwSetCeIrqEnabled(uint32_t ceIdx, bool enable);
	virtual IOReturn hwAllocMapDma(uint64_t iova, size_t size, IOQcomIcnssDmaBuf *out);
	virtual void     hwUnmapFreeDma(IOQcomIcnssDmaBuf *buf);
	virtual bool     hwQuerySmmuCbFsr(uint32_t *fsrOut);
	virtual void     onFirmwareCrashDetected(const char *reason, uint32_t detail);
	virtual void     onSleepPowerSave(bool enable);

	/* W6 sleep/wake & unified crash-recovery hooks (host-testable). */
	enum : uint32_t {
		kIOQcomIcnssPmEvSleep    = 1u,
		kIOQcomIcnssPmEvWake     = 2u,
		kIOQcomIcnssPmEvShutdown = 3u,
	};
	void triggerFirmwareCrashRecovery(const char *reason, uint32_t detail);
	void handleSmp2pInbound(uint32_t edgeIdx, const char *entryName,
	    uint32_t oldVal, uint32_t newVal);
	void handleSleepWakeEvent(uint32_t pmEvent, bool fromDisplay = false);

	/* Serialized PIL <-> ICNSS MPSS SSR hooks (prevents concurrent QDSS/VRM/MSA races). */
	void onModemSsrBeforeShutdown(void);
	void onModemSsrAfterShutdown(void);

	/* Exposed for host tests to drive async callbacks deterministically. */
	void handleWlfwServiceEvent(bool arrived, uint32_t service, uint32_t instance,
	    uint32_t node, uint32_t port);
	void handleWlfwIndication(uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	void handlePdrServiceEvent(bool arrived, uint32_t service, uint32_t instance,
	    uint32_t node, uint32_t port);
	void handlePdrIndication(uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	void handleCeInterrupt(uint32_t ceIdx);

protected:
	static bool qrtrMatchedHandler(void *ctx, IOQcomQRTR *qrtr);
	static bool smp2pMatchedHandler(void *ctx, IOQcomSMP2P *smp2p);
	static void smp2pInboundTrampoline(void *ctx, uint32_t edgeIdx,
	    const char *entryName, uint32_t oldVal, uint32_t newVal);
	static void bindWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void probeWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void pdrWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void recoverWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void pmWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
#if !defined(SWEET_ICNSS_HOST_TEST)
	static IOReturn sleepWakeNotice(void *target, void *refCon, UInt32 messageType,
	    IOService *provider, void *messageArgument, vm_size_t argSize);
#endif
	static void wlfwWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
	    uint32_t instance, uint32_t node, uint32_t port);
	static void pdrWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
	    uint32_t instance, uint32_t node, uint32_t port);
	static void wlfwIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	static void pdrIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	static void ceInterruptTrampoline(OSObject *target, void *refCon,
	    IOService *nub, int source);

	bool     parseAdtProperties(IOService *provider);
	void     tryScheduleBindWork(void);
	void     runBindWork(void);
	void     runPdrWork(void);
	void     runWlfwProbeWork(bool isRecovery = false);
	void     runPdrRecoverWork(void);
	void     runPmWork(void);
	void     bindSmp2pController(IOQcomSMP2P *smp2p);
#if !defined(SWEET_ICNSS_HOST_TEST)
	bool     attachPowerPlane(IOService *provider);
	void     detachPowerPlane(void);
#endif
	void     wakeIndicationWaiters(void);
	IOReturn setupCeInterrupts(void);
	void     teardownCeInterrupts(void);
	IOReturn powerRailsAndQdss(bool enable);
	void     revokeMsaRegions(void);
	void     shutdown(bool fromPowerNotice = false);
	void     releaseResources(void);

	IOLock         *fLock;
	IOLock         *fPmLock;
	IOSimpleLock   *fIndWaitLock;
	uint32_t        fIndWaitEpoch;
	uint32_t        fIndWaitChan;
	IOService      *fProvider;
	IOQcomQRTR     *fQrtr;
	IONotifier     *fQrtrNotifier;
	IOQcomSMP2P    *fSmp2p;
	IONotifier     *fSmp2pNotifier;
	IONotifier     *fPowerNotice;
	SweetRPMh      *fRpmh;
	uint64_t        fRpmhClient;
	thread_call_t   fBindCall;
	thread_call_t   fProbeCall;
	thread_call_t   fPdrCall;
	thread_call_t   fRecoverCall;
	thread_call_t   fPmWorkCall;
	IOQcomQmiClient fWlfwClient;
	IOQcomQmiClient fPdrClient;

	uint32_t        fMode;
	bool            fReady;
	bool            fStopping;
	bool            fModemSsrQuiescing;
	bool            fSuperStarted;
	bool            fBindScheduled;
	bool            fProbeScheduled;
	bool            fPdrScheduled;
	bool            fPdrRecoveryNeeded;
	bool            fPdrRecoverScheduled;
	uint32_t        fPdrRecoveryCount;
	uint32_t        fCrashDetectCount;
	bool            fSmp2pBound;
	bool            fPmInitialized;
	bool            fPmJoined;
	bool            fPmRegistered;
	bool            fPmStopping;
	bool            fDisplaySleeping;
	bool            fPmSystemSleeping;
	bool            fSystemSleeping;
	bool            fPmWorkPending;
	bool            fPmWantSleep;
	uint32_t        fPmCurrentState;
	uint32_t        fSleepCount;
	uint32_t        fWakeCount;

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
	bool            fPinConnectSeen;
	IOQcomWlfwPinConnectInfo fPinConnect;
	bool            fFwReadyInd;
	bool            fMacAddrSent;
	bool            fW2Ready;

	/* W3a SNOC MMIO, 12 CE IRQs, Stage-1 IOVA DMA pool & WLAN_CFG/MODE state. */
	IOMemoryMap    *fMmioMap;
	vm_offset_t     fMmioVirt;
	bool            fMmioMapped;
	bool            fCeIrqRegistered[kIOQcomIcnssCeIrqCount];
	bool            fCeIrqEnabled[kIOQcomIcnssCeIrqCount];
	IOQcomIcnssCeIrqHandler fCeIrqHandlers[kIOQcomIcnssCeIrqCount];
	void           *fCeIrqCtxs[kIOQcomIcnssCeIrqCount];
	uint32_t        fCeIrqCountReg;
	uint32_t        fCeIrqSpurious;
	IOQcomIcnssIovaPool fIovaPool;
	bool            fWlanCfgOk;
	bool            fWlanModeMission;
	bool            fWlanModeOffOk;
	bool            fDmaSelfTestOk;
	uint32_t        fCeWrapIntrSum;
	uint32_t        fCe0Ctrl1;
	uint32_t        fCe1Ctrl1;
	uint32_t        fSmmuCbFsr;
	bool            fW3aReady;
	uint32_t        fLifecycle;

	uint32_t        fIndCount;
	uint32_t        fWrites;

	static IOQcomSingletonSlot<IOQcomICNSS> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#ifdef __cplusplus
extern "C" {
#endif
#if defined(ARM64_BOARD_CONFIG_MH2LM)
bool sweet_icnss_read_factory_mac(uint8_t macOut[6]);
void sweet_icnss_shutdown(void);
#endif
#ifdef __cplusplus
}
#endif

#endif /* IOQCOM_ICNSS_H */
