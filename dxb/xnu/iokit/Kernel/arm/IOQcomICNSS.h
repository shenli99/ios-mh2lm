/*
 * Qualcomm SM8150 WCN3990 Integrated Wi-Fi Platform Driver (IOQcomICNSS) — W0 Reconnaissance.
 *
 * ADT-matched singleton (/arm-io/icnss, "qcom,sm8150-icnss"):
 *   - Hardware geometry from LG G8X sm8150.dtsi:
 *       * SNOC MMIO: 0x18800000 / 0x800000 (8 MiB, NOT mapped/written in W0)
 *       * 12 Copy-Engine GIC SPIs: SPI 414..425 -> INTID 446..457 (level-high, flags=4)
 *       * apps_smmu Stream ID: 0x0640 / mask 0x1, Stage-1 IOVA 0xA0000000 / 256 MiB
 *       * LG G8X pil_wlan_fw_mem MSA region: 0x8BC00000 / 0x180000 (1.5 MiB)
 *   - W0 Contract (strictly zero-write):
 *       * 0 MMIO writes, 0 SMMU writes, 0 RPMh writes, 0 SCM writes.
 *       * Validates ADT ABI, reg, 12 CE IRQ specifiers, SID/MSA/IOVA bounds.
 *       * Queries IOQcomSMMU read-only to confirm SID 0x0640/0x1 is unallocated.
 *       * Binds asynchronously to IOQcomQRTR and watches WLFW (service 69 / 0x45).
 *       * Upon WLFW arrival, runs a single read-only WLFW_IND_REGISTER_REQ (0x0020)
 *         from a thread_call work item (never inside a QRTR callback or under fLock).
 *       * Boot-arg `sweeticnss=0` cleanly disables the driver with 0 side effects.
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

	/* WLFW QMI service & message IDs (drivers/net/wireless/ath/ath10k/qmi_wlfw_v01.h). */
	kIOQcomIcnssQmiSvcWlfw         = 69u,          /* 0x45 */
	kIOQcomWlfwMsgIndRegister      = 0x0020u,
	kIOQcomWlfwIndFwReady          = 0x0021u,
	kIOQcomWlfwIndMsaReady         = 0x0025u,
	kIOQcomWlfwIndPinConnect       = 0x0029u,
	kIOQcomWlfwIndFwInitDone       = 0x0038u,
	kIOQcomWlfwIndFatal            = 0x0039u,
	kIOQcomWlfwIndClientId         = 0x4b4e454cu,  /* "KNEL" */
	kIOQcomWlfwProbeTimeoutMs      = 2500u,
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
	bool     qrtrBound;
	uint32_t qrtrWatchId;
	bool     wlfwArrived;
	uint32_t wlfwInstance;
	uint32_t wlfwNode;
	uint32_t wlfwPort;
	bool     indRegAttempted;
	bool     indRegOk;
	uint16_t indRegQmiErr;
	bool     hasFwStatus;
	uint64_t fwStatus;
	uint32_t indCount;
	uint32_t writes;
};

/* Standalone WLFW_IND_REGISTER_REQ (0x0020) TLV codec (host-testable, zero HW access). */
bool ioQcomWlfwEncodeIndRegisterReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut);
bool ioQcomWlfwDecodeIndRegisterResp(const void *tlvData, uint32_t tlvLen,
    uint16_t *qmiErrOut, bool *hasFwStatusOut, uint64_t *fwStatusOut);

class IOQcomICNSS : public IOService
{
	OSDeclareDefaultStructors(IOQcomICNSS)

public:
	static IOQcomICNSS *copyController(void);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	IOReturn copySnapshot(IOQcomIcnssSnapshot *out);

	/* Virtual hooks for host ASan/UBSan & mutation tests (strictly zero-write in W0). */
	virtual bool     checkSmmuReadOnly(uint32_t sid, uint32_t sidMask,
	    bool *sidFreeOut, uint32_t *freeCbOut, uint32_t *freeSmrOut);
	virtual IOReturn probeWlfwIndRegister(uint32_t node, uint32_t port,
	    uint16_t *qmiErrOut, bool *hasFwStatusOut, uint64_t *fwStatusOut);

	/* Exposed for host tests to drive async callbacks deterministically. */
	void handleWlfwServiceEvent(bool arrived, uint32_t service, uint32_t instance,
	    uint32_t node, uint32_t port);
	void handleWlfwIndication(uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);

protected:
	static bool depMatchedHandler(void *target, void *refCon,
	    IOService *newService, IONotifier *notifier);
	static void bindWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void probeWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void wlfwWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
	    uint32_t instance, uint32_t node, uint32_t port);
	static void wlfwIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);

	bool parseAdtProperties(IOService *provider);
	void tryScheduleBindWork(void);
	void runBindWork(void);
	void runWlfwProbeWork(void);
	void shutdown(void);
	void releaseResources(void);

	IOLock         *fLock;
	IOService      *fProvider;
	IOQcomQRTR     *fQrtr;
	IONotifier     *fQrtrNotifier;
	thread_call_t   fBindCall;
	thread_call_t   fProbeCall;
	IOQcomQmiClient fWlfwClient;

	uint32_t        fMode;
	bool            fReady;
	bool            fStopping;
	bool            fSuperStarted;
	bool            fBindScheduled;
	bool            fProbeScheduled;

	/* Validated ADT hardware description (read-only in W0). */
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

	/* Read-only SMMU reconnaissance state. */
	bool            fSmmuChecked;
	bool            fSmmuSidFree;
	uint32_t        fSmmuFreeCb;
	uint32_t        fSmmuFreeSmr;

	/* QRTR WLFW watcher & QMI IND_REGISTER reconnaissance state. */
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
	uint32_t        fIndCount;
	uint32_t        fWrites;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_ICNSS_H */
