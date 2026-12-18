/*
 * Qualcomm SM8150 (LG G8X mh2lm) IPA v4.1 + GSI v2.0 Native IOService (B3).
 *
 * ADT-matched singleton (/arm-io/ipa, "qcom,sm8150-ipa"):
 *   - Boot-arg `sweetipa`: 0=disabled (default until B3 verified), 1=B3 foundation +
 *     bidirectional QMI IPA/DPM/WDA dry-run, 2=B4 full GSI + pdp_ip0..3 data plane.
 *   - Strictly initializes BEFORE IOQcomPIL releases MPSS (PAS 4) from reset:
 *       1. Allocates SMEM_IPA_FILTER_TABLE (497, SMEM_MODEM=1, 0x2000 B) zeroed.
 *       2. Votes SM8150 IPA RPMh BCMs (IP0, CN0, SH5/SH2/SN15/SN3, SN11/SN1,
 *          SN0/SH0/MC0/ACV) through single-writer SweetRPMh.
 *       3. Allocates 1 apps_smmu Stage-1 CB + 2 separate mask=0 SMRs (SID 0x520
 *          AP + SID 0x522 uC), 1:1 maps LG IMEM (0x146BD000/0x2000) & SMEM 497,
 *          and maps GSI ring / table / command / RX drain DMA buffers in IOVA
 *          0x20000000+.
 *       4. Loads & authenticates image/ipa_fws (PAS 15 @ LG G8X 0x99900000/64 KiB)
 *          via IOQcomPIL::bootIpaFirmware().
 *       5. Configures IPA v4.1 HW + SRAM 0xDEADBEEF canaries & zeroing (0x288..0x2800)
 *          + LOCAL_PKT_PROC_CNTXT_BASE + GSI v2.0 EE=0 (+0x1C000..+0x1FFFF) with
 *          true GICv3 SPI 311 (INTID 343) & SPI 432 (INTID 464) interrupts.
 *       6. Allocates & starts 4 AP GSI channels (ep 5/ch 4, ep 10/ch 5, ep 2/ch 3,
 *          ep 11/ch 6), posts RX drain buffers, submits empty filter/route/header
 *          immediate commands with 1 s hard timeout, flushes hash caches & sets IPA_ROUTE.
 *       7. Sets SMP2P "ipa" outbound = 3 on MPSS edge 0, registers inbound SMP2P
 *          watcher, and publishes AP QMI IPA Server (0x31:0x0101) BEFORE MPSS boots.
 *   - Post-MPSS bring-up: completes bidirectional QMI IPA (0x20/0x21/0x22/0x35/0x23/0x24),
 *     DPM Open Port (0x2F:0x20 {4,1,2,11}), and WDA Set Data Format (0x1A:0x20 Raw IP/QMAP).
 */
#ifndef IOQCOM_IPA_H
#define IOQCOM_IPA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <kern/thread_call.h>
#include "IOQcomIpaRegs.h"
#include "IOQcomIpaProtocol.h"
#include "IOQcomSMMU.h"
#include "IOQcomIommuDomain.h"
#include "IOQcomQMI.h"
#include "IOQcomServiceReady.h"

class IOQcomPIL;
class IOQcomSMEM;
class IOQcomSMP2P;
class IOQcomQRTR;
class IOQcomQMP;
class SweetRPMh;

struct IOQcomIpaDmaBuf {
	IOQcomSmmuDmaBuffer buf;
	bool                allocated;
	bool                mapped;
};

struct IOQcomIpaChanState {
	IOQcomIpaApChanSpec spec;
	IOQcomIpaDmaBuf     treRing;
	IOQcomIpaDmaBuf     evRing;
	uint32_t            treNext;
	uint32_t            treDone;
	uint32_t            evNext;
	bool                evAllocated;
	bool                chAllocated;
	bool                chStarted;
};

struct IOQcomIpaSnapshot {
	uint32_t mode;
	bool     hwReady;
	bool     qmiReady;
	bool     ucReady;
	bool     dpmOpenOk;
	bool     wdaFmtOk;
	bool     ipaPcSent;
	uint32_t ipaVersion;
	uint32_t smemSize;
	uint32_t smemRestrBytes;
	uint32_t gsiStatus;
	uint32_t gsiMaxCh;
	uint32_t gsiMaxEv;
	uint32_t smmuCb;
	uint32_t smmuSmrAp;
	uint32_t smmuSmrUc;
	uint32_t smmuGlobalFaults;
	uint32_t smmuCbFaults;
	uint32_t chStartedMask;
	uint32_t immCmdsOk;
	uint32_t smp2pInBits;
	uint32_t smp2pOutBits;
	uint32_t ipaIrqCount;
	uint32_t gsiIrqCount;
	uint32_t rxDrainPkts;
	uint64_t txDataPkts;
	uint64_t txDataBytes;
	uint64_t txDataDrops;
	uint64_t rxDataPkts;
	uint64_t rxDataBytes;
	uint32_t rxBadFrames;
	uint32_t errCount;
	uint32_t qmiIndReg;
	uint32_t qmiInitDriverOk;
	uint32_t qmiInitCompleteInd;
	uint32_t qmiModemCmplt;
	uint32_t qmiFilterReqs;
	uint32_t qmiFilterRules;
	uint32_t bcmVotedMask;
	IOReturn lastError;
};

class IOQcomIPA : public IOService
{
	OSDeclareDefaultStructors(IOQcomIPA)

public:
	static IOQcomIPA *copyController(void);
	static uint32_t   bootMode(void);

	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	/*
	 * Called by IOQcomPIL strictly BEFORE releasing MPSS (PAS 4) from reset.
	 * Brings up SMEM 497, RPMh BCMs, apps_smmu 0x520/0x522, ipa_fws (PAS 15),
	 * IPA v4.1 HW + SRAM + GSI v2.0 + 4 AP channels + empty tables + SMP2P "ipa"=3
	 * + AP QMI IPA Server (0x31:0x0101).
	 */
	IOReturn prepareBeforeModemBoot(IOQcomPIL *pil);

	/* Called on MPSS SSR or platform shutdown after MPSS stops. */
	void     notifyModemStopped(bool ssr);

	/* B4 cellular data plane (QMAP v1 over GSI v2.0 AP_MODEM_TX/RX). */
	bool     isDataPlaneReady(void) const;
	IOReturn transmitPacket(uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen);

	void     copySnapshot(IOQcomIpaSnapshot *out);

private:
	static constexpr uint32_t kLanRxSlots          = 8u;
	static constexpr uint32_t kModemRxSlots        = 32u;
	static constexpr uint32_t kRxDataBufSize       = 16384u; /* 16 KiB = 1 XNU page for QMAP DL aggr */
	static constexpr uint32_t kModemTxPages        = 8u;     /* 8 * 16 KiB = 64 * 2 KiB TX slots */
	static constexpr uint32_t kModemTxSlotBytes    = 2048u;
	static constexpr uint32_t kModemTxSlots        = 64u;
	static constexpr uint32_t kQmiScratchBytes     = 1024u;

	IOService          *fProvider;
	IOLock             *fLock;
	IOLock             *fTxLock;
	IOSimpleLock       *fWaitLock;
	IOWorkLoop         *fWorkLoop;
	IOCommandGate      *fCmdGate;
	bool                fCmdGateAdded;
	uint32_t            fMode;
	bool                fReady;
	bool                fStopping;
	bool                fPublished;
	bool                fSuperStarted;
	bool                fPmInitialized;
	uint32_t            fPmPowerState;
	bool                fModemActive;
	bool                fBcmSuspended;

	/* ADT-driven IPA/GSI regions & SMMU parameters (defaults from IOQcomIpaRegs.h). */
	uint64_t            fIpaRegPa;
	uint64_t            fIpaRegSize;
	uint64_t            fIpaSramPa;
	uint64_t            fIpaSramWinSize;
	uint64_t            fGsiPa;
	uint64_t            fGsiWinSize;
	uint64_t            fImemPa;
	uint64_t            fImemSize;
	uint64_t            fIovaBase;
	uint64_t            fIovaSize;
	uint32_t            fSmmuSidAp;
	uint32_t            fSmmuSidUc;

	/* MMIO mappings (16 KiB-aligned: reg + sram combined window, plus gsi window). */
	vm_offset_t         fIpaRegBase;
	vm_size_t           fIpaRegMapSize;
	vm_offset_t         fIpaSramBase;
	vm_size_t           fIpaSramSize;
	vm_offset_t         fGsiBase;
	vm_size_t           fGsiSize;

	/* GICv3 interrupts on fWorkLoop (index 0 = INTID 343 ipa-irq, index 1 = INTID 464 gsi-irq). */
	IOFilterInterruptEventSource *fIpaIrqSource;
	IOFilterInterruptEventSource *fGsiIrqSource;
	bool                fIpaIrqAdded;
	bool                fGsiIrqAdded;
	bool                fHwIrqsEnabled;
	uint32_t            fGsiWaitChan;
	uint32_t            fGsiChIrqLatched;
	uint32_t            fGsiEvIrqLatched;
	uint32_t            fGsiIeobLatched;
	uint32_t            fGsiGlobErrLatched;
	uint32_t            fIpaIrqCount;
	uint32_t            fGsiIrqCount;

	/* SMEM 497 & SMP2P state. */
	void               *fSmemFilterVa;
	uint64_t            fSmemFilterPa;
	uint64_t            fSmemFilterMappedIova;
	uint64_t            fSmemFilterMappedSize;
	bool                fSmp2pRegistered;
	uint32_t            fSmp2pInBits;
	uint32_t            fSmp2pOutBits;

	/* Single-writer SweetRPMh votes. */
	uint64_t            fRpmhClientId;
	bool                fRpmhCn0Voted;
	uint32_t            fBcmVotedMask;

	/* apps_smmu Stage-1 CB + separate mask=0 SMRs (0x520 AP + 0x522 uC). */
	IOQcomIommuDomain   fIommuDomain;
	bool                fIommuInit;
	bool                fSmmuActive;
	uint32_t            fSmmuCb;
	uint64_t            fSmmuCbToken;
	uint32_t            fSmmuSmrAp;
	uint64_t            fSmmuSmrApToken;
	uint32_t            fSmmuSmrUc;
	uint64_t            fSmmuSmrUcToken;
	uint64_t            fNextIova;
	bool                fImemMapped;

	/* IPA / GSI hardware state & DMA buffers. */
	bool                fHwReady;
	bool                fUcReady;
	bool                fIpaPcSent;
	bool                fIsSsrReload;
	uint32_t            fIpaVersion;
	uint32_t            fSmemHwSize;
	uint32_t            fSmemRestrBytes;
	uint32_t            fGsiStatus;
	uint32_t            fGsiMaxCh;
	uint32_t            fGsiMaxEv;
	uint32_t            fImmCmdsOk;
	uint32_t            fRxDrainPkts;
	uint64_t            fTxDataPkts;
	uint64_t            fTxDataBytes;
	uint64_t            fTxDataDrops;
	uint64_t            fRxDataPkts;
	uint64_t            fRxDataBytes;
	uint32_t            fRxBadFrames;
	uint32_t            fErrCount;
	IOReturn            fLastError;

	IOQcomIpaChanState  fChans[kIOQcomIpaApChanCount];
	IOQcomIpaDmaBuf     fTableBuf;     /* 4 KiB: zero rule + bitmap + 15 route ptrs */
	IOQcomIpaDmaBuf     fZeroBuf;      /* 4 KiB: zero buffer for HDR_INIT_LOCAL */
	IOQcomIpaDmaBuf     fCmdScratch;   /* 4 KiB: immediate command payload staging */
	IOQcomIpaDmaBuf     fLanRxBufs[kLanRxSlots];
	IOQcomIpaDmaBuf     fModemRxBufs[kModemRxSlots];
	IOQcomIpaDmaBuf     fModemTxPages[kModemTxPages];
	bool                fPdpTxRegistered;

	/* Bidirectional QMI IPA (0x31:0x0101 <-> 0x31:0x0201), DPM (0x2F), WDA (0x1A). */
	IOQcomQmiServer     fIpaServer;
	bool                fIpaServerUp;
	uint32_t            fWatchIdIpaQ6;
	uint32_t            fWatchIdDpm;
	uint32_t            fWatchIdWda;
	bool                fQmiIpaQ6Found;
	bool                fQmiDpmFound;
	bool                fQmiWdaFound;
	uint32_t            fQmiIpaQ6Node;
	uint32_t            fQmiIpaQ6Port;
	uint32_t            fQmiDpmNode;
	uint32_t            fQmiDpmPort;
	uint32_t            fQmiWdaNode;
	uint32_t            fQmiWdaPort;
	bool                fQmiReady;
	bool                fDpmOpenOk;
	bool                fWdaFmtOk;
	IOQcomIpaQmiServerState fServerState;

	thread_call_t       fHandshakeCall;

	/* MMIO helpers. */
	uint32_t ipaRead32(uint32_t off) const;
	void     ipaWrite32(uint32_t off, uint32_t val) const;
	uint32_t sramRead32(uint32_t off) const;
	void     sramWrite32(uint32_t off, uint32_t val) const;
	uint32_t gsiRead32(uint32_t off) const;
	void     gsiWrite32(uint32_t off, uint32_t val) const;
	void     ringChDoorbell(uint32_t chId, uint64_t iova) const;
	void     ringEvDoorbell(uint32_t evId, uint64_t iova) const;
	void     cleanDmaRange(const void *va, size_t len) const;

	/* Resource & hardware bring-up stages. */
	void     parseAdtConfig(IOService *provider);
	IOReturn mapMmioRegions(void);
	void     unmapMmioRegions(void);
	IOReturn registerInterrupts(void);
	void     teardownInterrupts(void);
	void     enableHwInterrupts(void);
	void     maskHwInterrupts(void);
	IOReturn allocSmemFilterTable(void);
	IOReturn voteIpaClocksAndBcms(bool enable);
	IOReturn voteOneBcmSync(SweetRPMh *rpmh, const char *name, uint32_t voteX,
	             uint32_t voteY, bool enable);
	IOReturn setupSmmu(void);
	void     teardownSmmu(void);
	IOReturn allocAndMapDma(size_t size, IOQcomIpaDmaBuf *out);
	void     freeAndUnmapDma(IOQcomIpaDmaBuf *buf);
	IOReturn initIpaHardware(void);
	IOReturn initIpaSram(void);
	IOReturn initGsiHardware(void);
	IOReturn setupApChannel(uint32_t idx);
	IOReturn startApChannel(uint32_t idx);
	void     programEndpoint(uint32_t idx);
	IOReturn postRxDrainBuffers(uint32_t idx);
	IOReturn allocModemTxPool(void);
	void     reclaimModemTxLocked(void);
	IOReturn waitGsiChIrq(uint32_t chId, uint32_t timeoutMs);
	IOReturn waitGsiEvIrq(uint32_t evId, uint32_t timeoutMs);
	IOReturn submitImmediateCmd(const char *tag, uint16_t opcode,
	             const void *payload, uint32_t len);
	IOReturn initEmptyTables(void);
	IOReturn setupSmp2pIpa(void);
	IOReturn startQmiServices(void);
	void     stopQmiServices(void);
	void     checkSmmuFaults(uint32_t *gfsrOut, uint32_t *cbFsrOut);
	void     releaseDmaBuffers(void);

	/* IRQ (IOFilterInterruptEventSource), SMP2P, QRTR & QMI callbacks. */
	static bool ipaIrqFilter(OSObject *owner, IOFilterInterruptEventSource *sender);
	static void ipaIrqAction(OSObject *owner, IOInterruptEventSource *sender, int count);
	static bool gsiIrqFilter(OSObject *owner, IOFilterInterruptEventSource *sender);
	static void gsiIrqAction(OSObject *owner, IOInterruptEventSource *sender, int count);
	static void smp2pCallback(void *ctx, uint32_t edgeIdx,
	                const char *entryName, uint32_t oldVal, uint32_t newVal);
	static void qrtrLookupCallback(void *ctx, bool arrived, uint32_t service,
	                uint32_t instance, uint32_t node, uint32_t port);
	static void ipaQmiServerReqCallback(void *ctx, uint32_t srcNode, uint32_t srcPort,
	                uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen);
	static void handshakeWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void qmapRxTrampoline(void *ctx, uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen);
	static int  pdpTxTrampoline(void *ctx, uint8_t muxId, const uint8_t *ipPkt, uint32_t ipLen);

	void     runQmiHandshake(void);
	void     runRxDrain(void);
	void     runUcWork(void);
	void     maybeSendInitCompleteInd(void);

	static IOQcomSingletonSlot<IOQcomIPA> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_IPA_H */
