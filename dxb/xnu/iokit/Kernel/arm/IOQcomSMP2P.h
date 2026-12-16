/*
 * Qualcomm SM8150 SMP2P (Shared Memory Point-to-Point) IOService (H3).
 *
 * ADT-matched singleton (/arm-io/smp2p, "qcom,sm8150-smp2p"):
 *   - Manages all 4 SM8150 remoteproc SMP2P edges (sm8150-smp2p.dtsi):
 *       0: MPSS (remote-pid 1, SMEM <435, 428>, APCS bit 14, GIC SPI 451 / INTID 483)
 *       1: ADSP (remote-pid 2, SMEM <443, 429>, APCS bit 10, GIC SPI 158 / INTID 190)
 *       2: SLPI (remote-pid 3, SMEM <481, 430>, APCS bit 26, GIC SPI 172 / INTID 204)
 *       3: CDSP (remote-pid 5, SMEM < 94, 432>, APCS bit  6, GIC SPI 576 / INTID 608)
 *   - Uses IOQcomSMEM private partitions + IOQcomAPCS doorbells + 4 edge-rising GIC SPIs.
 *   - Enforces the mandatory DSP_STOP -> STOP_ACK clean shutdown fence (requestStop /
 *     checkReloadSafe) to prevent SM8150 SoC hard resets on DSP reload.
 */
#ifndef IOQCOM_SMP2P_H
#define IOQCOM_SMP2P_H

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
	kIOQcomSmp2pAbiVersion       = 1u,
	kIOQcomSmp2pEdgeCount        = 4u,

	/* Edge indices matching ADT interrupts[0..3]. */
	kIOQcomSmp2pEdgeMpss         = 0u,
	kIOQcomSmp2pEdgeAdsp         = 1u,
	kIOQcomSmp2pEdgeSlpi         = 2u,
	kIOQcomSmp2pEdgeCdsp         = 3u,

	/* Wire protocol constants (Linux drivers/soc/qcom/smp2p.c). */
	kIOQcomSmp2pMagic            = 0x504d5324u, /* "$SMP" LE */
	kIOQcomSmp2pVersion1         = 1u,
	kIOQcomSmp2pFeatSsrAck       = 0x1u,
	kIOQcomSmp2pFlagRestartDone  = (1u << 0),
	kIOQcomSmp2pFlagRestartAck   = (1u << 1),
	kIOQcomSmp2pMaxEntries       = 16u,
	kIOQcomSmp2pMaxEntryName     = 16u,
	kIOQcomSmp2pMaxCallbacks     = 4u,
	kIOQcomSmp2pDefaultTimeoutMs = 5000u,

	/* Standard master-kernel (APPS -> DSP) state bits. */
	kIOQcomSmp2pOutStop          = (1u << 0),

	/* Standard slave-kernel (DSP -> APPS) state bits. */
	kIOQcomSmp2pInFatal          = (1u << 0),
	kIOQcomSmp2pInReady          = (1u << 1),
	kIOQcomSmp2pInHandover       = (1u << 2),
	kIOQcomSmp2pInStopAck        = (1u << 3),
	kIOQcomSmp2pInShutdownAck    = (1u << 7),
};

struct IOQcomSmp2pWireEntry {
	char     name[kIOQcomSmp2pMaxEntryName];
	uint32_t value;
};

struct IOQcomSmp2pWireItem {
	uint32_t             magic;
	uint32_t             verFeat;      /* bits[7:0]=version, bits[31:8]=features */
	uint16_t             localPid;
	uint16_t             remotePid;
	uint16_t             totalEntries;
	uint16_t             validEntries;
	uint32_t             flags;
	IOQcomSmp2pWireEntry entries[kIOQcomSmp2pMaxEntries];
};
static_assert(sizeof(IOQcomSmp2pWireEntry) == 20u, "IOQcomSmp2pWireEntry size mismatch");
static_assert(sizeof(IOQcomSmp2pWireItem) == 340u, "IOQcomSmp2pWireItem size mismatch");

struct IOQcomSmp2pEdgeConfig {
	const char *name;
	uint16_t    remotePid;
	uint16_t    inItem;
	uint16_t    outItem;
	uint32_t    apcsBit;
	uint32_t    intid;
};

struct IOQcomSmp2pEdgeSnapshot {
	bool     irqEnabled;
	bool     outReady;
	bool     outExisted;
	bool     inFound;
	bool     open;
	bool     ssrAckEnabled;
	bool     ssrAckState;
	bool     stoppedCleanly;
	bool     dirtyShutdown;
	uint16_t remotePid;
	uint16_t inItem;
	uint16_t outItem;
	uint32_t apcsBit;
	uint32_t intid;
	uint32_t outMasterVal;
	uint32_t inSlaveVal;
	uint64_t rxIrqs;
	uint64_t txRings;
	uint64_t ssrAcksSent;
};

typedef void (*IOQcomSmp2pCallback)(void *ctx, uint32_t edgeIdx,
    const char *entryName, uint32_t oldVal, uint32_t newVal);

class IONotifier;
class IOQcomSMP2P;

typedef bool (*IOQcomSmp2pReadyCallback)(void *ctx, IOQcomSMP2P *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomSMP2P : public IOService
{
	OSDeclareDefaultStructors(IOQcomSMP2P)

public:
	static IOQcomSMP2P *copyController(void);
	static IONotifier  *watchController(IOQcomSmp2pReadyCallback cb, void *ctx);
	static IOQcomSMP2P *waitForController(uint64_t timeoutNs = 5000000000ULL);
	static const IOQcomSmp2pEdgeConfig *edgeConfig(uint32_t edgeIdx);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	/* Initialize outbound SMEM items once SMEM + APCS are available (idempotent). */
	IOReturn ensureOutboundReady(uint32_t edgeIdx);

	/* Ensure a named outbound entry exists (e.g. "master-kernel", "sleepstate"). */
	IOReturn ensureOutboundEntry(uint32_t edgeIdx, const char *name, uint32_t *idxOut = NULL);

	/* Update bits in a named outbound entry and optionally ring APCS doorbell. */
	IOReturn updateOutboundBits(uint32_t edgeIdx, const char *entryName,
	    uint32_t mask, uint32_t value, bool ring = true);

	/* Read current 32-bit value of a named inbound entry (e.g. "slave-kernel"). */
	IOReturn readInboundBits(uint32_t edgeIdx, const char *entryName, uint32_t *valOut);

	/* IRQ-driven wait until (inboundVal & mask) matches expected. */
	IOReturn waitForInboundBits(uint32_t edgeIdx, const char *entryName,
	    uint32_t mask, uint32_t expected, uint32_t timeoutMs, uint32_t *finalValOut = NULL);

	/* IRQ-driven wait until ANY bit in anyMask becomes set (e.g. READY | FATAL). */
	IOReturn waitForInboundAnyBits(uint32_t edgeIdx, const char *entryName,
	    uint32_t anyMask, uint32_t timeoutMs, uint32_t *finalValOut = NULL);

	/*
	 * Mandatory clean-shutdown fence (Plan §3.3):
	 *   Asserts master-kernel bit 0 (DSP_STOP), rings APCS doorbell, waits via edge
	 *   GIC SPI for slave-kernel STOP_ACK (or FATAL), then always clears DSP_STOP and
	 *   rings again. Marks dirtyShutdown=true if STOP_ACK is not received.
	 */
	IOReturn requestStop(uint32_t edgeIdx, uint32_t timeoutMs, bool *ackedOut = NULL);

	/*
	 * Pre-reload safety gate:
	 *   Returns kIOReturnNotPermitted if a prior stop lacked STOP_ACK (dirtyShutdown),
	 *   or kIOReturnBusy if remote slave-kernel still shows READY without STOP_ACK,
	 *   unless forceOverride is explicitly requested.
	 */
	IOReturn checkReloadSafe(uint32_t edgeIdx, bool forceOverride = false);

	/* Clear dirty/stopped latch after a full cold power-cycle or explicit override. */
	void resetFenceState(uint32_t edgeIdx);

	/* Prepare edge outbound/fence state before SSR pasAuthAndReset; returns prior ssrAcksSent. */
	uint32_t prepareForSsr(uint32_t edgeIdx);

	/* Wait via GIC SPI until restarted DSP clears stale FATAL/READY or completes SMP2P SSR_ACK. */
	IOReturn waitForSsrClear(uint32_t edgeIdx, uint32_t prevSsrAcks, uint32_t timeoutMs,
	    uint32_t *inFlagsOut = NULL, uint32_t *outFlagsOut = NULL, uint32_t *acksOut = NULL);

	/* Register/unregister a callback fired in thread context when a named inbound entry changes. */
	IOReturn registerInboundCallback(uint32_t edgeIdx, const char *entryName,
	    IOQcomSmp2pCallback cb, void *ctx);
	IOReturn unregisterInboundCallback(uint32_t edgeIdx,
	    IOQcomSmp2pCallback cb, void *ctx);

	/* Process incoming SMEM state, version negotiation, SSR_ACK, and callbacks. */
	void processEdgeInbound(uint32_t edgeIdx);

	IOReturn copyEdgeSnapshot(uint32_t edgeIdx, IOQcomSmp2pEdgeSnapshot *out);

	/* Exposed for host unit & mutation tests to simulate edge GIC SPI arrival. */
	void handleEdgeInterrupt(uint32_t edgeIdx);

	/* Virtual hooks for host testing. */
	virtual IOReturn ringEdgeDoorbell(uint32_t edgeIdx);

protected:
	struct CallbackSlot {
		bool                active;
		char                entryName[kIOQcomSmp2pMaxEntryName];
		uint32_t            lastVal;
		IOQcomSmp2pCallback cb;
		void               *ctx;
	};

	struct EdgeState {
		IOLock              *lock;
		IOSimpleLock        *irqLock;
		thread_call_t        rxCall;
		IOQcomSmp2pWireItem *outItem;
		IOQcomSmp2pWireItem *inItem;
		uint32_t             inItemSize;
		bool                 irqRegistered;
		bool                 irqEnabled;
		bool                 outReady;
		bool                 outExisted;
		bool                 open;
		bool                 ssrAckEnabled;
		bool                 ssrAckState;
		bool                 stoppedCleanly;
		bool                 dirtyShutdown;
		uint32_t             irqWaitChan;
		uint64_t             irqEpoch;
		uint64_t             rxIrqs;
		uint64_t             txRings;
		uint64_t             ssrAcksSent;
		CallbackSlot         callbacks[kIOQcomSmp2pMaxCallbacks];
	};

	static void interruptHandler(OSObject *target, void *refCon,
	    IOService *nub, int source);
	static bool smemMatchedHandler(void *ctx, IOQcomSMEM *smem);
	static bool apcsMatchedHandler(void *ctx, IOQcomAPCS *apcs);
	static void initWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);
	static void rxWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1);

	void     setupInterrupts(bool wantIrq);
	void     teardownInterrupts(void);
	void     tryScheduleInitWork(void);
	void     runInitWork(void);
	IOReturn initEdgeOutboundLocked(uint32_t edgeIdx);
	int      findEntryLocked(const IOQcomSmp2pWireItem *item, const char *name) const;
	bool     acquireInboundLocked(uint32_t edgeIdx);
	void     negotiateLocked(uint32_t edgeIdx);
	bool     checkAndHandleSsrLocked(uint32_t edgeIdx);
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
	EdgeState     fEdges[kIOQcomSmp2pEdgeCount];

private:
	static IOQcomSingletonSlot<IOQcomSMP2P> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_SMP2P_H */
