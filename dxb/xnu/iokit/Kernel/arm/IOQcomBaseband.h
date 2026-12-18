/*
 * IOQcomBaseband.h - Native XNU C++ single-writer control-plane baseband bridge (B1).
 *
 * Publishes iOS 16 iPhone10,3 (Mav17) CommCenter / ABM / BBUpdater IOKit services:
 *   1. AppleIPAppender (UserClient selectors 0..20)
 *   2. AppleBasebandPCIMAVPDPManager : AppleBasebandPCIPDPManager : AppleBasebandPCIPDPManagerBase
 *   3. AppleBasebandPCIControl (UserClient selectors 0..3)
 *   4. 18x AppleBasebandPCIInterface (custom matchPropertyTable for ABPInterfaceProtocol/Unit)
 *   5. AppleBaseband ("baseband", DT properties, StartDevice/StopDevice, selectors 0..45)
 *
 * Bridges QMUX1/QMUX2 <-> IOQcomQRTR (SM8150 MPSS node 0) with:
 *   - QMI CTL (0x00) synthesis, QRTR port pooling, strict (srcNode, srcPort) validation
 *   - NAS (0x03) multiplexer onto <= 2 upstream QRTR ports
 *   - Apple private BSP (0xe2) & RFS (0x2c) + PDC 0x27 / UIM 0x6e / WDS 0x28(255) / 0x555b shims
 *   - 8s in-flight pending guard, DMS 0x002e 4/5->1 rewrite, WDS 0x0020 3GPP/MIP 0x0022 synth
 *   - SM8150 Embedded IPA {4, 1} endpoint rewrite + sweetbb=2 WDS data gate
 */
#ifndef IOQCOM_BASEBAND_H
#define IOQCOM_BASEBAND_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <kern/thread_call.h>

#include "IOQcomServiceReady.h"
#include "IOQcomQRTR.h"
#include "IOQcomBasebandControl.h"
#include "IOQcomBasebandSahara.h"
#include "IOQcomBasebandQmux.h"
#include "IOQcomBasebandData.h"
#include "IOQcomBasebandPdp.h"
#include "IOQcomBasebandPending.h"
#include "IOQcomBasebandIms.h"
#include "IOQcomBasebandPolicy.h"

enum : uint32_t {
	kIOQcomBbFrameMax      = 65536u,
	kIOQcomBbChannelQueue  = 1024u,
	kIOQcomBbChannelReads  = 8u,
	kIOQcomBbModeOff       = 0u,
	kIOQcomBbModeProbeOnly = 1u,
	kIOQcomBbModeControl   = 2u, /* B1/B2: SIM + control plane, WDS data gated */
	kIOQcomBbModeFullData  = 3u, /* B4+: full control + IPA/pdp_ip data plane */
};

struct IOQcomBasebandSnapshot {
	bool     published;
	bool     qrtrBound;
	bool     modemReady;
	bool     transportLost;
	bool     selfTestRan;
	bool     selfTestPassed;
	uint32_t mode;
	uint32_t servicesPublished;
	uint32_t serversKnown;
	uint32_t activeClients;
	uint32_t pendingCount;
	uint32_t pendingExpired;
	uint32_t dmsRewrites;
	uint32_t endpointFixes;
	uint32_t wdsGated;
	uint32_t bspActivations;
	uint32_t rfsSyncs;
	uint32_t ssrResets;
	uint32_t openMask;
	uint32_t saharaState;
	uint32_t qmuxTx;
	uint32_t qmuxRx;
	uint32_t dtProps;
	bool     dtConfigPresent;
};

class AppleBaseband;
class AppleBasebandPCIControl;
class AppleBasebandPCIInterface;
class AppleIPAppender;
class AppleBasebandPCIMAVPDPManager;
class IOQcomBaseband;

class IOQcomBaseband : public IOService
{
	OSDeclareDefaultStructors(IOQcomBaseband)

public:
	static IOQcomBaseband *copyController(void);

	bool init(OSDictionary *dictionary = NULL) override;
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free(void) override;
#if !defined(SWEET_BB_HOST_TEST)
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
#endif

	/* AppleBaseband setProperties("StartDevice"/"StopDevice") handler. */
	void handleDevicePowerToggle(bool start);

	/* SSR coordination called by IOQcomPIL around MPSS shutdown/restart. */
	void onModemSsrBeforeShutdown(void);
	void onModemSsrAfterShutdown(void);

	/* Seed ICCID/IMSI discovered by B0 probe before CommCenter opens UIM. */
	void seedSimIdentity(const uint8_t *iccidReadOrder, bool hasIccid,
	    const uint8_t *imsiReadOrder, bool hasImsi);

	/* Snapshot state for diagnostics & host tests. */
	IOReturn copySnapshot(IOQcomBasebandSnapshot *out);
	void     copyQmiErrSummary(char *out, uint32_t cap);
	void     copyBoardPolicy(IOQcomBbBoardPolicy *out);

	/* Internal hooks used by AppleBaseband* UserClients & host tests. */
	int32_t handleBoardControlCall(uint32_t selector, const uint64_t *in, uint32_t nin,
	    uint64_t *out, uint32_t *nout);
	IOReturn handleChannelOpen(uint32_t chIdx, void *owner);
	void     handleChannelClose(uint32_t chIdx, void *owner);
	void     handleChannelWrite(uint32_t chIdx, const uint8_t *data, uint32_t len);
	void     handleChannelSendImage(uint32_t chIdx, uint64_t bytes);
	IOReturn handleChannelReadAsync(uint32_t chIdx, void *owner, const void *asyncRef,
	    uint32_t asyncRefCount, void *memDesc, uint32_t len);
	IOReturn handleChannelReadSync(uint32_t chIdx, void *owner, uint8_t **dataOut, uint32_t *lenOut);
	void     handleChannelAbort(uint32_t chIdx, void *owner, IOReturn reason);

	/* QRTR callbacks (never invoked while holding fLock). */
	void handleQrtrServerEvent(bool arrived, uint32_t service, uint32_t instance,
	    uint32_t node, uint32_t port);
	void handleQrtrPacket(uint32_t localPort, uint32_t srcNode, uint32_t srcPort,
	    const uint8_t *data, uint32_t len);

	/* Run bounded in-kernel B1 protocol loopback self-test (no RF, zero disk writes). */
	bool runSelfTest(void);

	/* Tick expired in-flight QMI transactions (8s guard). */
	void sweepExpiredPending(uint32_t nowMs);

	uint32_t mode(void) const { return fMode; }

protected:
	struct FrameSlot {
		uint32_t len;
		uint8_t *data;
	};

	struct AsyncReadSlot {
		uint64_t asyncRef[8];
		void    *memDesc; /* IOMemoryDescriptor* in kernel */
		uint32_t len;
		void    *owner;
	};

	struct ChannelState {
		FrameSlot    *frames;
		uint32_t      head;
		uint32_t      count;
		AsyncReadSlot reads[kIOQcomBbChannelReads];
		uint32_t      readsWaiting;
		void         *owner;
		uint32_t      opens;
		uint32_t      framesIn;
		uint32_t      framesOut;
		uint32_t      framesDropped;
	};

	struct PendingTx {
		bool     valid;
		uint32_t localPort;
		uint32_t dstNode;
		uint32_t dstPort;
		uint32_t len;
		uint8_t *data;
	};

	struct PortCtx {
		IOQcomBaseband *self;
		uint32_t        localPort;
		bool            opened;
	};

	struct ImsTripSlot {
		uint32_t chIdx;
		uint32_t len;
		uint8_t  frame[72];
	};
	static constexpr uint32_t kImsTripSlots = 16u;

	struct ImsPrivLog {
		bool     log;
		uint8_t  kind;   /* 1 = audio-e1, 2 = imsrtp */
		uint16_t msgId;
		uint16_t err;
		uint8_t  a;      /* audio event or rtp sendInd */
		uint8_t  b;      /* audio session or rtp cid */
	};

	static constexpr uint32_t kMaxChildServices = 4u + kIOQcomBbChannelCount;

	bool publishChildServices(IOService *provider);
	void unpublishChildServices(void);
	bool bindQrtrLocked(IOQcomQRTR *qrtr);
	void attachToQrtr(IOQcomQRTR *qrtr);
	bool ensureQrtrPortOpen(uint32_t localPort);
	void sendPendingTxUnlocked(PendingTx *tx);
	void pushChannelFrameLocked(uint32_t chIdx, const uint8_t *data, uint32_t len);
	bool popChannelFrameLocked(uint32_t chIdx, FrameSlot *out);
	void flushChannelLocked(uint32_t chIdx);
	bool armPendingTimerLocked(void);
	void restartSaharaLocked(void);
	void handlePrivateServiceLocked(uint32_t chIdx, const IOQcomQmuxResult &r, const uint8_t *sdu,
	         ImsPrivLog *logOut = nullptr, bool *armTripOut = nullptr);
	void queueImsTripLocked(uint32_t chIdx, const uint8_t *frame, uint32_t len, bool *armTripOut);
	void flushImsTripsLocked(void);
	void drainImsTrips(void);
	void runImsDadTimer(void);
	void handleUimSniffRequestLocked(uint32_t localPort, uint16_t txn, const uint8_t *sdu, uint32_t len);
	void handleUimSniffResponseLocked(uint32_t localPort, uint16_t txn, const uint8_t *sdu, uint32_t len);
	void recordQmiResponseErrLocked(uint8_t svc, const uint8_t *sdu, uint32_t len);
	void sendBspActivationIndLocked(void);
	bool isFullDataEnabled(void) const;
	void observeWdsLocked(uint32_t localPort, uint8_t qmuxCh, uint8_t cid,
	         const uint8_t *sdu, uint32_t len, bool *changedOut);
	void updatePdpInterfaces(void);
	uint32_t nowMs(void);

	static bool qrtrReadyCb(void *ctx, IOQcomQRTR *qrtr);
	static void qrtrServerTrampoline(void *ctx, bool arrived, uint32_t service,
	    uint32_t instance, uint32_t node, uint32_t port);
	static void qrtrRxTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
	    const void *data, uint32_t len);
	static void completeThreadCall(thread_call_param_t p0, thread_call_param_t p1);
	static void pendingTimerAction(OSObject *owner, IOTimerEventSource *sender);
	static void selfTestThreadCall(thread_call_param_t p0, thread_call_param_t p1);
	static void imsTripTimerAction(OSObject *owner, IOTimerEventSource *sender);
	static void imsDadTimerAction(OSObject *owner, IOTimerEventSource *sender);

	void drainAsyncCompletions(void);

	IOLock                 *fLock;
	IOWorkLoop             *fWorkLoop;
	IOTimerEventSource     *fPendingTimer;
	bool                    fPendingTimerAdded;
	bool                    fPendingTimerArmed;
	IOTimerEventSource     *fImsTripTimer;
	bool                    fImsTripTimerAdded;
	IOTimerEventSource     *fImsDadTimer;
	bool                    fImsDadTimerAdded;
	thread_call_t           fCompleteCall;
	thread_call_t           fSelfTestCall;
	IONotifier             *fQrtrNotifier;
	IOQcomQRTR             *fQrtr;
	uint32_t                fQrtrWatchId;

	uint32_t                fMode;
	bool                    fPublished;
	bool                    fStopping;
	bool                    fModemReady;
	bool                    fTransportLost;
	bool                    fBootImageSent;
	bool                    fHelloWanted;
	bool                    fSelfTestRan;
	bool                    fSelfTestPassed;
	bool                    fSelfTestScheduled;
	bool                    fPdpNetStarted;
	bool                    fPmInitialized;
	uint32_t                fPmPowerState;
	uint32_t                fServicesPublished;
	IOService              *fChildServices[kMaxChildServices];
	uint32_t                fChildCount;

	/* Heap-allocated large tables (keeps sizeof(IOQcomBaseband) small). */
	ChannelState           *fChannels;
	FrameSlot              *fChannelFrames; /* kIOQcomBbChannelCount * kIOQcomBbChannelQueue */
	IOQcomQmuxBridge       *fQmux;
	IOQcomSaharaDevice     *fSahara;
	IOQcomBbPendingTable   *fPending;
	uint8_t                *fOutScratch; /* kIOQcomBbFrameMax, guarded by fLock */
	uint8_t                *fFixScratch; /* 2048 B, guarded by fLock */
	PortCtx                *fPortCtxs;   /* kIOQcomQmuxMaxClients + kIOQcomNasMuxSubs */
	IOQcomBbPdpClient      *fPdpClients; /* kIOQcomQmuxMaxClients, guarded by fLock */
	IOQcomBbDadState       *fDadStates;  /* kIOQcomQmuxMaxClients, guarded by fLock */
	ImsTripSlot            *fImsTrips;   /* kImsTripSlots, guarded by fLock */
	uint8_t                *fImsRtpSessions; /* kIOQcomQmuxMaxClients, guarded by fLock */
	uint32_t                fImsTripHead;
	uint32_t                fImsTripCount;
	bool                    fImsEnabled;
	bool                    fImsVopsLogged;
	bool                    fImsDmsLogged;
	uint16_t                fImsDadTxn;
	uint16_t                fImsAudioSeenMask;
	uint64_t                fImsRtpSeenMask[2];
	uint32_t                fImsVopsFlips;
	uint32_t                fImsWdsV6Rewrites;
	uint32_t                fImsDadSent;
	uint32_t                fImsRtpOk;
	uint32_t                fImsAudioOk;
	uint32_t                fImsDmsFallbacks;

	IOQcomBbControlState    fControl;
	IOQcomBbBoardPolicy     fPolicy;

	/* BSP activation tracking & UIM ICCID/IMSI snooping. */
	bool                    fBspActRegistered;
	uint8_t                 fBspActChannel;
	uint8_t                 fBspActCid;
	bool                    fHasIccid;
	bool                    fHasImsi;
	uint8_t                 fIccid[kIOQcomBbIccidBytes];
	uint8_t                 fImsi[kIOQcomBbImsiBytes];
	struct UimSniffSlot {
		bool     used;
		uint32_t localPort;
		uint16_t txn;
		uint16_t fileId;
	};
	UimSniffSlot            fUimSniff[8];

	/* Counters for diagnostics. */
	uint32_t                fDmsRewrites;
	uint32_t                fEndpointFixes;
	uint32_t                fWdsGated;
	uint32_t                fWdsBindLocalOk;
	uint32_t                fBspActivations;
	uint32_t                fRfsSyncs;
	uint32_t                fSsrResets;
	bool                    fPostRegClamped;
	uint32_t                fLastClampMs;
	uint32_t                fClampAttempts;
	uint32_t                fNasSigIndCount;
	uint32_t                fTlvsStripped;
	uint32_t                fNas03LocalOk;
	uint32_t                fDtProps;
	bool                    fDtConfigPresent;
	uint32_t                fMilestoneLogged;
	uint32_t                fQmuxTxCount;
	uint32_t                fQmuxRxCount;
	struct QmiErrEntry {
		uint8_t  svc;
		uint16_t msg;
		uint16_t err;
		uint16_t count;
	};
	static constexpr uint32_t kQmiErrRingCap = 24u;
	QmiErrEntry             fQmiErrRing[kQmiErrRingCap];
	uint32_t                fQmiErrUnique;
	uint32_t                fQmiErrTotal;

	static IOQcomSingletonSlot<IOQcomBaseband> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_BASEBAND_H */
