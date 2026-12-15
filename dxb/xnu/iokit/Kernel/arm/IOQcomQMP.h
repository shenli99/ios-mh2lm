/*
 * Qualcomm SM8150 AOP QMP (Qualcomm Messaging Protocol) Mailbox IOService (H2b).
 *
 * ADT-matched singleton (/arm-io/aop-qmp, "qcom,sm8150-qmp-aop"):
 *   - MSGRAM 0x0c300000 / 0x1000 (strictly 32-bit aligned MMIO access).
 *   - Outbound doorbell via IOQcomAPCS bit 0 (0x17c0000C, no polling: uses
 *     addMatchingNotification if APCS publishes after QMP).
 *   - Inbound IRQ on GIC SPI 389 (INTID 421, edge-rising).
 *   - LIAM (0x4d41494c) v1 link + channel open state machine, with already-open
 *     detection, boot-arg modes (sweetqmp=0 disable, 1 read-only, 2 full open),
 *     and production sendText()/sendPacket() for Track P PIL image/rail msgs.
 */
#ifndef IOQCOM_QMP_H
#define IOQCOM_QMP_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread_call.h>
#include "IOQcomAPCS.h"

enum : uint32_t {
	kIOQcomQmpAbiVersion          = 1u,
	kIOQcomQmpIntId               = 421u, /* SM8150 GIC_SPI 389 (32 + 389) */
	kIOQcomQmpDefaultDoorbellBit  = kIOQcomApcsBitAopQmp, /* bit 0 */

	/* LIAM v1 MSGRAM header offsets (msm_qmp.c struct mbox_desc). */
	kIOQcomQmpRegMagic            = 0x00u,
	kIOQcomQmpRegVersion          = 0x04u,
	kIOQcomQmpRegFeatures         = 0x08u,
	kIOQcomQmpRegUcoreLink        = 0x0cu,
	kIOQcomQmpRegUcoreLinkAck     = 0x10u,
	kIOQcomQmpRegUcoreCh          = 0x14u,
	kIOQcomQmpRegUcoreChAck       = 0x18u,
	kIOQcomQmpRegUcoreMboxSize    = 0x1cu,
	kIOQcomQmpRegUcoreMboxOff     = 0x20u,
	kIOQcomQmpRegMcoreLink        = 0x24u,
	kIOQcomQmpRegMcoreLinkAck     = 0x28u,
	kIOQcomQmpRegMcoreCh          = 0x2cu,
	kIOQcomQmpRegMcoreChAck       = 0x30u,
	kIOQcomQmpRegMcoreMboxSize    = 0x34u,
	kIOQcomQmpRegMcoreMboxOff     = 0x38u,
	kIOQcomQmpHeaderSize          = 0x3cu,

	/* Protocol constants. */
	kIOQcomQmpMagic               = 0x4d41494cu, /* "LIAM" LE / 'MAIL' */
	kIOQcomQmpVersion1            = 1u,
	kIOQcomQmpStateUp             = 0x0000ffffu,
	kIOQcomQmpStateDown           = 0xffff0000u,
	kIOQcomQmpMinMboxSize         = 68u,         /* 4B len + >= 64B payload */
	kIOQcomQmpMaxPayloadBytes     = 96u,         /* SM8150 AOP MSGRAM max */
	kIOQcomQmpDefaultTimeoutMs    = 1000u,
};

enum IOQcomQmpState : uint32_t {
	kIOQcomQmpLinkDisconnected = 0u,
	kIOQcomQmpLinkNegotiation  = 1u,
	kIOQcomQmpLinkConnected    = 2u,
	kIOQcomQmpLocalConnecting  = 3u,
	kIOQcomQmpChannelConnected = 4u,
};

struct IOQcomQmpSnapshot {
	bool           ready;
	bool           irqEnabled;
	bool           alreadyOpen;
	IOQcomQmpState state;
	uint64_t       basePa;
	uint64_t       regSize;
	uint32_t       magic;
	uint32_t       version;
	uint32_t       features;
	uint32_t       ucoreOff;
	uint32_t       ucoreSize;
	uint32_t       mcoreOff;
	uint32_t       mcoreSize;
	uint32_t       doorbellBit;
	uint64_t       txRings;
	uint64_t       rxIrqs;
	uint64_t       irqWakeups;
	uint64_t       pollRechecks;
	uint64_t       txMsgs;
	uint64_t       txTimeouts;
	uint64_t       txBusyErrors;
};

class IONotifier;
class IOQcomQMP;

typedef bool (*IOQcomQmpReadyCallback)(void *ctx, IOQcomQMP *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomQMP : public IOService
{
	OSDeclareDefaultStructors(IOQcomQMP)

public:
	static IOQcomQMP  *copyController(void);
	static IONotifier *watchController(IOQcomQmpReadyCallback cb, void *ctx);
	static IOQcomQMP  *waitForController(uint64_t timeoutNs = 5000000000ULL);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	/* Open LIAM v1 link + channel (idempotent; detects already-open). */
	IOReturn openChannel(uint32_t timeoutMs = kIOQcomQmpDefaultTimeoutMs);

	/* Send a 4-byte-aligned binary/JSON packet and wait for AOP to consume (len==0). */
	IOReturn sendPacket(const void *data, uint32_t len,
	    uint32_t timeoutMs = kIOQcomQmpDefaultTimeoutMs);

	/* Convenience wrapper: pads NUL-terminated ASCII text to 4B alignment and sends. */
	IOReturn sendText(const char *text,
	    uint32_t timeoutMs = kIOQcomQmpDefaultTimeoutMs);

	IOReturn copySnapshot(IOQcomQmpSnapshot *out);

	/* Virtual hooks for host unit & mutation testing. */
	virtual uint32_t read32(uint32_t off) const;
	virtual void     write32(uint32_t off, uint32_t val) const;
	virtual IOReturn ringRemote(void);
	virtual bool     waitForWordEq(uint32_t off, uint32_t expected, uint32_t timeoutMs);

	/* Exposed for host tests to simulate INTID 421 arrival cleanly. */
	void handlePrimaryInterrupt(void);

protected:
	static void interruptHandler(OSObject *target, void *refCon,
	    IOService *nub, int source);
	static bool apcsMatchedHandler(void *ctx, IOQcomAPCS *apcs);
	static void handshakeTrampoline(thread_call_param_t p0, thread_call_param_t p1);

	bool     validateHeaderLocked(void);
	void     setupInterrupts(bool wantIrq);
	void     teardownInterrupts(void);
	void     attachApcsAndScheduleHandshake(IOQcomAPCS *apcs);
	void     shutdown(void);
	void     releaseResources(void);

	IOLock         *fLock;
	IOSimpleLock   *fIrqLock;
	IOService      *fProvider;
	IOMemoryMap    *fMap;
	IOQcomAPCS     *fApcs;
	IONotifier     *fApcsNotifier;
	thread_call_t   fHandshakeCall;

	uint64_t        fBasePa;
	uint64_t        fRegSize;
	vm_offset_t     fBase;
	uint32_t        fDoorbellBit;
	uint32_t        fMode;

	uint32_t        fMagic;
	uint32_t        fVersion;
	uint32_t        fFeatures;
	uint32_t        fUcoreOff;
	uint32_t        fUcoreSize;
	uint32_t        fMcoreOff;
	uint32_t        fMcoreSize;

	IOQcomQmpState  fState;
	bool            fReady;
	bool            fStopping;
	bool            fSuperStarted;
	bool            fIrqRegistered;
	bool            fIrqEnabled;
	bool            fAlreadyOpen;

	uint32_t        fIrqWaitChan;
	uint64_t        fIrqEpoch;
	uint64_t        fTxRings;
	uint64_t        fRxIrqs;
	uint64_t        fIrqWakeups;
	uint64_t        fPollRechecks;
	uint64_t        fTxMsgs;
	uint64_t        fTxTimeouts;
	uint64_t        fTxBusyErrors;

private:
	static IOQcomSingletonSlot<IOQcomQMP> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_QMP_H */
