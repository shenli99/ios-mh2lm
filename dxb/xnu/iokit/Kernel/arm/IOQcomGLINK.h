/*
 * Qualcomm SM8150 GLINK-SMEM Four-Edge IRQ-Driven Transport IOService (H4).
 *
 * ADT-matched singleton (/arm-io/glink, "qcom,sm8150-glink"):
 *   - Manages all 4 SM8150 GLINK-SMEM edges (sm8150.dtsi):
 *       0: MPSS (remote-pid 1, APCS bit 12, GIC SPI 449 / INTID 481)
 *       1: ADSP (remote-pid 2, APCS bit  8, GIC SPI 156 / INTID 188)
 *       2: SLPI (remote-pid 3, APCS bit 24, GIC SPI 170 / INTID 202)
 *       3: CDSP (remote-pid 5, APCS bit  4, GIC SPI 574 / INTID 606)
 *   - SMEM private partition items:
 *       478: 32 B descriptor { tx_tail, tx_head, rx_tail, rx_head, rsvd[4] }
 *       479: 16 KiB APPS -> DSP TX FIFO
 *       480: DSP -> APPS RX FIFO (allocated by remote DSP, lazily bound on RX)
 *   - Mandatory ARM64 `dsb ld` after reading THEIR_HEAD (rx_head) before FIFO read.
 *   - Full GLINK v1 protocol: VERSION/ACK, OPEN/OPEN_ACK, INTENT, RX_INTENT_REQ/ACK,
 *     RX_DONE / RX_DONE_W_REUSE, TX_DATA / TX_DATA_CONT reassembly, READ_NOTIF,
 *     CLOSE/CLOSE_ACK, SIGNALS, and named channel routing ("IPCRTR", "apr_audio_svc", ...).
 */
#ifndef IOQCOM_GLINK_H
#define IOQCOM_GLINK_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "IOQcomSMEM.h"
#include "IOQcomAPCS.h"

enum : uint32_t {
	kIOQcomGlinkAbiVersion         = 1u,
	kIOQcomGlinkEdgeCount          = 4u,

	/* Edge indices matching ADT interrupts[0..3]. */
	kIOQcomGlinkEdgeMpss           = 0u,
	kIOQcomGlinkEdgeAdsp           = 1u,
	kIOQcomGlinkEdgeSlpi           = 2u,
	kIOQcomGlinkEdgeCdsp           = 3u,

	/* SMEM items per remote-pid private partition (qcom_glink_smem.c). */
	kIOQcomGlinkSmemItemDesc       = 478u,
	kIOQcomGlinkSmemItemTxFifo     = 479u,
	kIOQcomGlinkSmemItemRxFifo     = 480u,
	kIOQcomGlinkDescSize           = 32u,
	kIOQcomGlinkTxFifoSize         = 16384u,
	kIOQcomGlinkFifoAlign          = 8u,
	kIOQcomGlinkFifoFullReserve    = 8u,
	kIOQcomGlinkTxBlockedReserve   = 8u,
	kIOQcomGlinkMaxChunk           = 8192u,

	/* GLINK wire protocol v1 & features. */
	kIOQcomGlinkVersion1           = 1u,
	kIOQcomGlinkFeatIntentReuse    = (1u << 0),
	kIOQcomGlinkFeatIntentless     = (1u << 1),

	/* GLINK wire command opcodes (qcom_glink_native.c). */
	kIOQcomGlinkCmdVersion         = 0u,
	kIOQcomGlinkCmdVersionAck      = 1u,
	kIOQcomGlinkCmdOpen            = 2u,
	kIOQcomGlinkCmdClose           = 3u,
	kIOQcomGlinkCmdOpenAck         = 4u,
	kIOQcomGlinkCmdIntent          = 5u,
	kIOQcomGlinkCmdRxDone          = 6u,
	kIOQcomGlinkCmdRxIntentReq     = 7u,
	kIOQcomGlinkCmdRxIntentReqAck  = 8u,
	kIOQcomGlinkCmdTxData          = 9u,
	kIOQcomGlinkCmdCloseAck        = 11u,
	kIOQcomGlinkCmdTxDataCont      = 12u,
	kIOQcomGlinkCmdReadNotif       = 13u,
	kIOQcomGlinkCmdRxDoneWReuse    = 14u,
	kIOQcomGlinkCmdSignals         = 15u,

	/* Channel & intent table limits. */
	kIOQcomGlinkMaxNameLen         = 32u,
	kIOQcomGlinkMaxChannels        = 32u,
	kIOQcomGlinkMaxIntentsPerCh    = 64u,
	kIOQcomGlinkDefaultRxIntents   = 4u,
	kIOQcomGlinkDefaultRxIntentSz  = 4096u,
	kIOQcomGlinkMaxIntentSize      = 65536u,
	kIOQcomGlinkDefaultTimeoutMs   = 2000u,
	kIOQcomGlinkMaxDeliverQueue    = 128u,
};

struct IOQcomGlinkWireDesc {
	uint32_t txTail;
	uint32_t txHead;
	uint32_t rxTail;
	uint32_t rxHead;
	uint32_t reserved[4];
};
static_assert(sizeof(IOQcomGlinkWireDesc) == 32u, "IOQcomGlinkWireDesc size mismatch");

struct IOQcomGlinkWireMsg {
	uint16_t cmd;
	uint16_t param1;
	uint32_t param2;
};
static_assert(sizeof(IOQcomGlinkWireMsg) == 8u, "IOQcomGlinkWireMsg size mismatch");

struct IOQcomGlinkWireDataHdr {
	IOQcomGlinkWireMsg msg;
	uint32_t           chunkSize;
	uint32_t           leftSize;
};
static_assert(sizeof(IOQcomGlinkWireDataHdr) == 16u, "IOQcomGlinkWireDataHdr size mismatch");

struct IOQcomGlinkWireIntentPair {
	uint32_t size;
	uint32_t iid;
};
static_assert(sizeof(IOQcomGlinkWireIntentPair) == 8u, "IOQcomGlinkWireIntentPair size mismatch");

struct IOQcomGlinkEdgeConfig {
	const char *name;
	uint16_t    remotePid;
	uint32_t    apcsBit;
	uint32_t    intid;
};

struct IOQcomGlinkEdgeSnapshot {
	bool     irqEnabled;
	bool     smemReady;
	bool     rxBound;
	bool     versionAgreed;
	bool     inReset;
	uint16_t remotePid;
	uint32_t apcsBit;
	uint32_t intid;
	uint32_t negotiatedFeatures;
	uint32_t txFifoLen;
	uint32_t rxFifoLen;
	uint32_t openChannels;
	uint64_t rxIrqs;
	uint64_t txRings;
	uint64_t rxPackets;
	uint64_t txPackets;
	uint64_t rxFragments;
	uint64_t txFragments;
	uint64_t rxErrors;
};

typedef void (*IOQcomGlinkRxCallback)(void *ctx, uint32_t edgeIdx,
    const char *channelName, const void *data, uint32_t len);
typedef void (*IOQcomGlinkStateCallback)(void *ctx, uint32_t edgeIdx,
    const char *channelName, bool open);

struct IOQcomGlinkClientOps {
	void                     *ctx;
	IOQcomGlinkRxCallback     onRx;
	IOQcomGlinkStateCallback  onState;
};

class IONotifier;
class IOQcomGLINK;

typedef bool (*IOQcomGlinkReadyCallback)(void *ctx, IOQcomGLINK *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomGLINK : public IOService
{
	OSDeclareDefaultStructors(IOQcomGLINK)

public:
	static IOQcomGLINK *copyController(void);
	static IONotifier  *watchController(IOQcomGlinkReadyCallback cb, void *ctx);
	static IOQcomGLINK *waitForController(uint64_t timeoutNs = 5000000000ULL);
	static const IOQcomGlinkEdgeConfig *edgeConfig(uint32_t edgeIdx);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	/* Ensure edge SMEM descriptor & TX FIFO are initialized (idempotent, zero polling). */
	IOReturn ensureEdgeReady(uint32_t edgeIdx);

	/* Prepare an edge before subsystem pasAuthAndReset (clears local FIFO pointers
	 * and arms RX without sending VERSION or ringing APCS yet). */
	IOReturn prepareEdge(uint32_t edgeIdx);

	/* Prepare/start an edge for live communication (resets local pointers & sends VERSION). */
	IOReturn startEdge(uint32_t edgeIdx);

	/* Initiate VERSION only if remote DSP has not already started negotiation. */
	IOReturn startEdgeIfNeeded(uint32_t edgeIdx);

	/* Reset edge state cleanly (before/after DSP shutdown). */
	IOReturn resetEdge(uint32_t edgeIdx);

	/* Register a named channel handler (auto-acks remote OPEN, advertises RX intents). */
	IOReturn registerChannelClient(uint32_t edgeIdx, const char *name,
	    const IOQcomGlinkClientOps *ops,
	    uint32_t rxIntentCount = kIOQcomGlinkDefaultRxIntents,
	    uint32_t rxIntentSize = kIOQcomGlinkDefaultRxIntentSz);

	/* Initiate local OPEN on a registered channel. */
	IOReturn openChannel(uint32_t edgeIdx, const char *name,
	    uint32_t timeoutMs = kIOQcomGlinkDefaultTimeoutMs);

	/* Close a channel cleanly. */
	IOReturn closeChannel(uint32_t edgeIdx, const char *name);

	/* Send a packet on an open channel (handles intent selection, fragmentation & backpressure). */
	IOReturn send(uint32_t edgeIdx, const char *name, const void *data, uint32_t len,
	    uint32_t timeoutMs = kIOQcomGlinkDefaultTimeoutMs);

	/* Drain incoming RX FIFO commands (called by IRQ thread_call and host tests). */
	void processEdgeRx(uint32_t edgeIdx);

	/* Exposed for host tests to simulate edge GIC SPI arrival. */
	void handleEdgeInterrupt(uint32_t edgeIdx);

	IOReturn copyEdgeSnapshot(uint32_t edgeIdx, IOQcomGlinkEdgeSnapshot *out);

	/* Virtual hooks for host unit & mutation tests. */
	virtual IOReturn ringEdgeDoorbell(uint32_t edgeIdx);

protected:
	struct LocalIntent {
		bool     active;
		bool     reuse;
		uint32_t id;
		uint32_t size;
		uint32_t offset;
		uint8_t *buf;
	};

	struct RemoteIntent {
		bool     active;
		bool     inUse;
		uint32_t id;
		uint32_t size;
	};

	struct ChannelState {
		bool                     used;
		char                     name[kIOQcomGlinkMaxNameLen];
		uint16_t                 lcid;
		uint16_t                 rcid;
		bool                     localOpen;
		bool                     localOpenAcked;
		bool                     remoteOpen;
		bool                     intentsAdvertised;
		bool                     hasClient;
		IOQcomGlinkClientOps     ops;
		uint32_t                 wantRxIntents;
		uint32_t                 wantRxIntentSize;
		uint32_t                 nextLiid;
		uint32_t                 remoteSignals;
		bool                     intentReqPending;
		bool                     intentReqDone;
		bool                     intentReqGranted;
		LocalIntent              liids[kIOQcomGlinkMaxIntentsPerCh];
		RemoteIntent             riids[kIOQcomGlinkMaxIntentsPerCh];
	};

	struct DeliverItem {
		bool                      isState;
		bool                      open;
		IOQcomGlinkRxCallback     onRx;
		IOQcomGlinkStateCallback  onState;
		void                     *ctx;
		char                      name[kIOQcomGlinkMaxNameLen];
		uint8_t                  *data;
		uint32_t                  len;
	};

	struct EdgeState {
		IOLock              *lock;
		IOSimpleLock        *irqLock;
		thread_call_t        rxCall;
		thread_call_t        deliverCall;
		IOQcomGlinkWireDesc *desc;
		uint8_t             *txFifo;
		uint32_t             txFifoLen;
		uint8_t             *rxFifo;
		uint32_t             rxFifoLen;
		bool                 irqRegistered;
		bool                 irqEnabled;
		bool                 smemReady;
		bool                 versionSent;
		bool                 versionAgreed;
		bool                 inReset;
		bool                 sentReadNotif;
		bool                 deliverRunning;
		bool                 deliverBackpressure;
		uint32_t             features;
		uint16_t             nextLcid;
		uint32_t             irqWaitChan;
		uint64_t             irqEpoch;
		uint64_t             rxIrqs;
		uint64_t             txRings;
		uint64_t             rxPackets;
		uint64_t             txPackets;
		uint64_t             rxFragments;
		uint64_t             txFragments;
		uint64_t             rxErrors;
		ChannelState        *channels;
		DeliverItem         *deliverQ;
		uint32_t             deliverHead;
		uint32_t             deliverTail;
		uint32_t             deliverCount;
	};

	static void interruptHandler(OSObject *target, void *refCon,
	    IOService *nub, int source);
	static bool smemMatchedHandler(void *ctx, IOQcomSMEM *smem);
	static bool apcsMatchedHandler(void *ctx, IOQcomAPCS *apcs);
	static void initWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void rxWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void deliverWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);

	void     deliverEdgeWork(uint32_t edgeIdx);
	bool     enqueueDeliverLocked(uint32_t edgeIdx, const DeliverItem &item);
	void     clearDeliverQueueLocked(uint32_t edgeIdx);

	void     setupInterrupts(bool wantIrq);
	void     teardownInterrupts(void);
	void     tryScheduleInitWork(void);
	void     runInitWork(void);
	IOReturn initEdgeSmemLocked(uint32_t edgeIdx);
	bool     acquireRxFifoLocked(uint32_t edgeIdx);

	/* FIFO ring helpers (caller holds edge lock). */
	uint32_t rxAvailLocked(uint32_t edgeIdx);
	void     rxPeekLocked(uint32_t edgeIdx, void *dst, uint32_t off, uint32_t len);
	void     rxAdvanceLocked(uint32_t edgeIdx, uint32_t count);
	uint32_t txAvailLocked(uint32_t edgeIdx);
	bool     txWriteRawLocked(uint32_t edgeIdx, const void *hdr, uint32_t hlen,
	             const void *data, uint32_t dlen, bool bypassReserve = false);
	IOReturn txSendCmdLocked(uint32_t edgeIdx, const void *hdr, uint32_t hlen,
	             const void *data, uint32_t dlen, bool *needRingOut);

	/* Channel & intent helpers (caller holds edge lock). */
	ChannelState *findChannelByNameLocked(uint32_t edgeIdx, const char *name);
	ChannelState *findChannelByLcidLocked(uint32_t edgeIdx, uint16_t lcid);
	ChannelState *findChannelByRcidLocked(uint32_t edgeIdx, uint16_t rcid);
	ChannelState *allocChannelLocked(uint32_t edgeIdx, const char *name);
	void          freeChannelIntentsLocked(ChannelState *ch);
	IOReturn      advertiseIntentsLocked(uint32_t edgeIdx, ChannelState *ch, bool *needRingOut);
	LocalIntent  *allocLocalIntentLocked(ChannelState *ch, uint32_t size, bool reuse);
	RemoteIntent *claimRemoteIntentLocked(ChannelState *ch, uint32_t size);
	void          wakeEdgeWaiters(uint32_t edgeIdx);
	bool          waitEdgeEvent(uint32_t edgeIdx, uint64_t seenEpoch, uint64_t deadline);

	void     shutdown(void);
	void     releaseResources(void);

	IOLock       *fStateLock;
	IOService    *fProvider;
	IOQcomSMEM   *fSmem;
	IOQcomAPCS   *fApcs;
	IONotifier   *fSmemNotifier;
	IONotifier   *fApcsNotifier;
	thread_call_t fInitCall;

	uint32_t      fMode;
	bool          fReady;
	bool          fStopping;
	bool          fSuperStarted;
	bool          fInitScheduled;
	bool          fInitLogged;
	EdgeState     fEdges[kIOQcomGlinkEdgeCount];

private:
	static IOQcomSingletonSlot<IOQcomGLINK> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_GLINK_H */
