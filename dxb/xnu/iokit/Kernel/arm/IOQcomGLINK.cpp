/*
 * Qualcomm SM8150 GLINK-SMEM Four-Edge IRQ-Driven Transport IOService (H4).
 */
#include "IOQcomGLINK.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static const IOQcomGlinkEdgeConfig kGlinkEdgeConfigs[kIOQcomGlinkEdgeCount] = {
	/* name,   remotePid,           apcsBit,                  intid */
	{ "mpss",  kIOQcomSmemHostMpss, kIOQcomApcsBitMpssGlink,  481u },
	{ "adsp",  kIOQcomSmemHostAdsp, kIOQcomApcsBitAdspGlink,  188u },
	{ "slpi",  kIOQcomSmemHostSlpi, kIOQcomApcsBitSlpiGlink,  202u },
	{ "cdsp",  kIOQcomSmemHostCdsp, kIOQcomApcsBitCdspGlink,  606u },
};

static inline uint32_t
glinkAlign8(uint32_t n)
{
	return (n + (kIOQcomGlinkFifoAlign - 1u)) & ~(kIOQcomGlinkFifoAlign - 1u);
}

/* Mandatory ARM64 dsb ld after reading THEIR_HEAD (rx_head) before reading RX FIFO data. */
static inline void
glinkRxHeadBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

static inline void
glinkTxWriteBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dmb oshst" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void
glinkRingWrite(uint8_t *fifo, uint32_t fifoLen, uint32_t *headInOut,
    const uint8_t *src, uint32_t n)
{
	if (!src || n == 0u) return;
	uint32_t head = *headInOut;
	uint32_t first = fifoLen - head;
	if (first > n) first = n;
	memcpy(fifo + head, src, first);
	if (first < n) {
		memcpy(fifo, src + first, n - first);
	}
	*headInOut = (head + n) % fifoLen;
}

static bool
glinkReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}


} /* namespace */

OSDefineMetaClassAndStructors(IOQcomGLINK, IOService);
IOQcomSingletonSlot<IOQcomGLINK> IOQcomGLINK::sSlot = { NULL, NULL };
static_assert(sizeof(IOQcomGLINK) <= (16u * 1024u), "IOQcomGLINK exceeds XNU 16 KiB OSObject limit");

IOQcomGLINK *
IOQcomGLINK::copyController(void)
{
	return sSlot.copy();
}

IONotifier *
IOQcomGLINK::watchController(IOQcomGlinkReadyCallback cb, void *ctx)
{
	return ioQcomWatchService<IOQcomGLINK>("IOQcomGLINK", cb, ctx);
}

IOQcomGLINK *
IOQcomGLINK::waitForController(uint64_t timeoutNs)
{
	return ioQcomWaitForService<IOQcomGLINK>("IOQcomGLINK", sSlot, timeoutNs);
}

const IOQcomGlinkEdgeConfig *
IOQcomGLINK::edgeConfig(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return NULL;
	return &kGlinkEdgeConfigs[edgeIdx];
}

bool
IOQcomGLINK::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fStateLock = NULL;
	fProvider = NULL;
	fSmem = NULL;
	fApcs = NULL;
	fSmemNotifier = NULL;
	fApcsNotifier = NULL;
	fInitCall = NULL;
	fMode = 2u;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fInitScheduled = false;
	fInitLogged = false;
	memset(fEdges, 0, sizeof(fEdges));
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		fEdges[i].nextLcid = 1u;
		fEdges[i].features = kIOQcomGlinkFeatIntentReuse;
	}
	return true;
}

void
IOQcomGLINK::interruptHandler(OSObject *target, void *refCon, IOService *nub, int source)
{
	(void)refCon; (void)nub;
	IOQcomGLINK *self = (IOQcomGLINK *)target;
	if (self && source >= 0 && (uint32_t)source < kIOQcomGlinkEdgeCount) {
		self->handleEdgeInterrupt((uint32_t)source);
	}
}

void
IOQcomGLINK::initWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomGLINK *self = (IOQcomGLINK *)p0;
	if (self) self->runInitWork();
}

void
IOQcomGLINK::rxWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	IOQcomGLINK *self = (IOQcomGLINK *)p0;
	uint32_t edgeIdx = (uint32_t)(uintptr_t)p1;
	if (self) self->processEdgeRx(edgeIdx);
}

void
IOQcomGLINK::deliverWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	IOQcomGLINK *self = (IOQcomGLINK *)p0;
	uint32_t edgeIdx = (uint32_t)(uintptr_t)p1;
	if (self) self->deliverEdgeWork(edgeIdx);
}

bool
IOQcomGLINK::enqueueDeliverLocked(uint32_t edgeIdx, const DeliverItem &item)
{
	EdgeState &e = fEdges[edgeIdx];
	if (!e.deliverQ || e.deliverCount >= kIOQcomGlinkMaxDeliverQueue) {
		return false;
	}
	e.deliverQ[e.deliverTail] = item;
	e.deliverTail = (e.deliverTail + 1u) % kIOQcomGlinkMaxDeliverQueue;
	e.deliverCount++;
	return true;
}

void
IOQcomGLINK::clearDeliverQueueLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	while (e.deliverQ && e.deliverCount > 0u) {
		DeliverItem &it = e.deliverQ[e.deliverHead];
		if (it.data) {
			IOFreeData(it.data, it.len > 0u ? it.len : 1u);
			it.data = NULL;
		}
		e.deliverHead = (e.deliverHead + 1u) % kIOQcomGlinkMaxDeliverQueue;
		e.deliverCount--;
	}
	e.deliverHead = 0u;
	e.deliverTail = 0u;
	e.deliverCount = 0u;
	e.deliverBackpressure = false;
}

void
IOQcomGLINK::deliverEdgeWork(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	IOLockLock(e.lock);
	if (e.deliverRunning || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(e.lock);
		return;
	}
	e.deliverRunning = true;

	for (;;) {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || e.inReset ||
		    !e.deliverQ || e.deliverCount == 0u) {
			break;
		}
		DeliverItem item = e.deliverQ[e.deliverHead];
		memset(&e.deliverQ[e.deliverHead], 0, sizeof(DeliverItem));
		e.deliverHead = (e.deliverHead + 1u) % kIOQcomGlinkMaxDeliverQueue;
		e.deliverCount--;

		bool wakeRx = false;
		if (e.deliverBackpressure && e.deliverCount < (kIOQcomGlinkMaxDeliverQueue / 2u)) {
			e.deliverBackpressure = false;
			wakeRx = true;
		}
		IOLockUnlock(e.lock);

		if (wakeRx && e.rxCall && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			thread_call_enter1(e.rxCall, (thread_call_param_t)(uintptr_t)edgeIdx);
		}
		if (item.isState) {
			if (item.onState) {
				item.onState(item.ctx, edgeIdx, item.name, item.open);
			}
		} else {
			if (item.onRx && item.data) {
				item.onRx(item.ctx, edgeIdx, item.name, item.data, item.len);
			}
			if (item.data) {
				IOFreeData(item.data, item.len > 0u ? item.len : 1u);
			}
		}

		IOLockLock(e.lock);
	}

	e.deliverRunning = false;
	bool kickRx = false;
	if (e.deliverBackpressure && e.deliverCount < kIOQcomGlinkMaxDeliverQueue) {
		e.deliverBackpressure = false;
		kickRx = true;
	}
	IOLockUnlock(e.lock);

	if (kickRx && e.rxCall && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		thread_call_enter1(e.rxCall, (thread_call_param_t)(uintptr_t)edgeIdx);
	}
}

void
IOQcomGLINK::wakeEdgeWaiters(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.irqLock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
	e.irqEpoch++;
	thread_wakeup((event_t)&e.irqWaitChan);
	IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
}

bool
IOQcomGLINK::waitEdgeEvent(uint32_t edgeIdx, uint64_t seenEpoch, uint64_t deadline)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return false;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.irqLock) return false;

	uint64_t now = mach_absolute_time();
	if (now >= deadline) return false;

	uint64_t stepAbs = 0ULL;
	clock_interval_to_absolutetime_interval(20u, kMillisecondScale, &stepAbs);

	if (__atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE)) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
		if (e.irqEpoch != seenEpoch) {
			IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
			return true;
		}
		uint64_t rem = deadline - now;
		uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
		wait_result_t wr = assert_wait_deadline_with_leeway(
		    (event_t)&e.irqWaitChan, THREAD_UNINT,
		    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
		IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);
		if (wr == THREAD_WAITING) {
			thread_block(THREAD_CONTINUE_NULL);
		}
		return true;
	}
	IOSleep(1);
	return true;
}

void
IOQcomGLINK::handleEdgeInterrupt(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return;
	EdgeState &e = fEdges[edgeIdx];
	__atomic_add_fetch(&e.rxIrqs, 1ULL, __ATOMIC_RELAXED);
	wakeEdgeWaiters(edgeIdx);
	if (e.rxCall && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		thread_call_enter1(e.rxCall, (thread_call_param_t)(uintptr_t)edgeIdx);
	}
}

IOReturn
IOQcomGLINK::ringEdgeDoorbell(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return kIOReturnBadArgument;
	IOQcomAPCS *apcs = NULL;
	if (fStateLock) {
		IOLockLock(fStateLock);
		if (fApcs) {
			apcs = fApcs;
			apcs->retain();
		}
		IOLockUnlock(fStateLock);
	}
	if (!apcs) apcs = IOQcomAPCS::copyController();
	if (!apcs) return kIOReturnNotReady;
	IOReturn rc = apcs->ringBit(kGlinkEdgeConfigs[edgeIdx].apcsBit);
	apcs->release();
	if (rc == kIOReturnSuccess) {
		__atomic_add_fetch(&fEdges[edgeIdx].txRings, 1ULL, __ATOMIC_RELAXED);
	}
	return rc;
}

/* ---- SMEM FIFO Ring Primitives ---- */

bool
IOQcomGLINK::acquireRxFifoLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	if (e.rxFifo && e.rxFifoLen >= kIOQcomGlinkFifoAlign * 2u) return true;
	if (!fSmem) return false;
	void *ptr = NULL;
	size_t sz = 0u;
	IOReturn rc = fSmem->getItem(kGlinkEdgeConfigs[edgeIdx].remotePid,
	    kIOQcomGlinkSmemItemRxFifo, &ptr, &sz);
	if (rc != kIOReturnSuccess || !ptr || sz < kIOQcomGlinkFifoAlign * 4u) {
		return false;
	}
	e.rxFifo = (uint8_t *)ptr;
	e.rxFifoLen = (uint32_t)sz;
	return true;
}

uint32_t
IOQcomGLINK::rxAvailLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	if (!e.desc || !acquireRxFifoLocked(edgeIdx)) return 0u;

	uint32_t head = *(const volatile uint32_t *)&e.desc->rxHead;
	/* Mandatory ARM64 dsb ld after reading THEIR_HEAD before touching RX FIFO data. */
	glinkRxHeadBarrier();
	uint32_t tail = *(const volatile uint32_t *)&e.desc->rxTail;

	if (head >= e.rxFifoLen || tail >= e.rxFifoLen) {
		e.rxErrors++;
		return 0u;
	}
	if (head < tail) {
		return (e.rxFifoLen - tail) + head;
	}
	return head - tail;
}

void
IOQcomGLINK::rxPeekLocked(uint32_t edgeIdx, void *dst, uint32_t off, uint32_t len)
{
	EdgeState &e = fEdges[edgeIdx];
	if (!dst || len == 0u || !e.desc || !e.rxFifo || e.rxFifoLen == 0u) return;

	uint32_t tail = *(const volatile uint32_t *)&e.desc->rxTail;
	if (tail >= e.rxFifoLen) return;
	uint32_t pos = (tail + off) % e.rxFifoLen;
	uint32_t first = e.rxFifoLen - pos;
	if (first > len) first = len;
	memcpy(dst, e.rxFifo + pos, first);
	if (first < len) {
		memcpy((uint8_t *)dst + first, e.rxFifo, len - first);
	}
}

void
IOQcomGLINK::rxAdvanceLocked(uint32_t edgeIdx, uint32_t count)
{
	EdgeState &e = fEdges[edgeIdx];
	if (!e.desc || e.rxFifoLen == 0u) return;
	uint32_t tail = *(const volatile uint32_t *)&e.desc->rxTail;
	tail = (tail + count) % e.rxFifoLen;
	glinkTxWriteBarrier();
	*(volatile uint32_t *)&e.desc->rxTail = tail;
	glinkTxWriteBarrier();
}

uint32_t
IOQcomGLINK::txAvailLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	if (!e.desc || !e.txFifo || e.txFifoLen == 0u) return 0u;

	uint32_t head = *(const volatile uint32_t *)&e.desc->txHead;
	uint32_t tail = *(const volatile uint32_t *)&e.desc->txTail;
	glinkRxHeadBarrier();

	if (head >= e.txFifoLen || tail >= e.txFifoLen) return 0u;
	uint32_t avail = (tail <= head) ? ((e.txFifoLen - head) + tail) : (tail - head);
	uint32_t reserve = kIOQcomGlinkFifoFullReserve + kIOQcomGlinkTxBlockedReserve;
	if (avail <= reserve) return 0u;
	return avail - reserve;
}

bool
IOQcomGLINK::txWriteRawLocked(uint32_t edgeIdx, const void *hdr, uint32_t hlen,
    const void *data, uint32_t dlen, bool bypassReserve)
{
	EdgeState &e = fEdges[edgeIdx];
	if (!e.desc || !e.txFifo || e.txFifoLen == 0u) return false;

	uint32_t total = glinkAlign8(hlen + dlen);
	uint32_t head = *(const volatile uint32_t *)&e.desc->txHead;
	uint32_t tail = *(const volatile uint32_t *)&e.desc->txTail;
	glinkRxHeadBarrier();
	if (head >= e.txFifoLen || tail >= e.txFifoLen) return false;

	uint32_t rawAvail = (tail <= head) ? ((e.txFifoLen - head) + tail) : (tail - head);
	uint32_t reserve = bypassReserve ? kIOQcomGlinkFifoFullReserve :
	    (kIOQcomGlinkFifoFullReserve + kIOQcomGlinkTxBlockedReserve);
	if (rawAvail < reserve + total) return false;

	glinkRingWrite(e.txFifo, e.txFifoLen, &head, (const uint8_t *)hdr, hlen);
	glinkRingWrite(e.txFifo, e.txFifoLen, &head, (const uint8_t *)data, dlen);

	uint32_t pad = total - (hlen + dlen);
	if (pad > 0u) {
		uint8_t zeros[8] = { 0 };
		glinkRingWrite(e.txFifo, e.txFifoLen, &head, zeros, pad);
	}

	/* Ensure FIFO payload writes are globally visible before advancing txHead. */
	glinkTxWriteBarrier();
	*(volatile uint32_t *)&e.desc->txHead = head;
	glinkTxWriteBarrier();
	return true;
}

IOReturn
IOQcomGLINK::txSendCmdLocked(uint32_t edgeIdx, const void *hdr, uint32_t hlen,
    const void *data, uint32_t dlen, bool *needRingOut)
{
	if (!txWriteRawLocked(edgeIdx, hdr, hlen, data, dlen, false)) {
		return kIOReturnNoSpace;
	}
	if (needRingOut) *needRingOut = true;
	return kIOReturnSuccess;
}

/* ---- Channel & Intent Management ---- */

IOQcomGLINK::ChannelState *
IOQcomGLINK::findChannelByNameLocked(uint32_t edgeIdx, const char *name)
{
	if (!name) return NULL;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.channels) return NULL;
	for (uint32_t i = 0u; i < kIOQcomGlinkMaxChannels; ++i) {
		if (e.channels[i].used && strcmp(e.channels[i].name, name) == 0) {
			return &e.channels[i];
		}
	}
	return NULL;
}

IOQcomGLINK::ChannelState *
IOQcomGLINK::findChannelByLcidLocked(uint32_t edgeIdx, uint16_t lcid)
{
	if (lcid == 0u) return NULL;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.channels) return NULL;
	for (uint32_t i = 0u; i < kIOQcomGlinkMaxChannels; ++i) {
		if (e.channels[i].used && e.channels[i].lcid == lcid) {
			return &e.channels[i];
		}
	}
	return NULL;
}

IOQcomGLINK::ChannelState *
IOQcomGLINK::findChannelByRcidLocked(uint32_t edgeIdx, uint16_t rcid)
{
	if (rcid == 0u) return NULL;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.channels) return NULL;
	for (uint32_t i = 0u; i < kIOQcomGlinkMaxChannels; ++i) {
		if (e.channels[i].used && e.channels[i].rcid == rcid) {
			return &e.channels[i];
		}
	}
	return NULL;
}

IOQcomGLINK::ChannelState *
IOQcomGLINK::allocChannelLocked(uint32_t edgeIdx, const char *name)
{
	if (!name || name[0] == '\0' || strlen(name) >= kIOQcomGlinkMaxNameLen) return NULL;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.channels) return NULL;
	ChannelState *existing = findChannelByNameLocked(edgeIdx, name);
	if (existing) return existing;

	for (uint32_t i = 0u; i < kIOQcomGlinkMaxChannels; ++i) {
		if (!e.channels[i].used) {
			ChannelState &ch = e.channels[i];
			memset(&ch, 0, sizeof(ch));
			ch.used = true;
			strlcpy(ch.name, name, sizeof(ch.name));
			ch.wantRxIntents = kIOQcomGlinkDefaultRxIntents;
			ch.wantRxIntentSize = kIOQcomGlinkDefaultRxIntentSz;
			ch.nextLiid = 1u;
			return &ch;
		}
	}
	return NULL;
}

void
IOQcomGLINK::freeChannelIntentsLocked(ChannelState *ch)
{
	if (!ch) return;
	for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
		if (ch->liids[i].buf) {
			IOFreeData(ch->liids[i].buf, ch->liids[i].size);
			ch->liids[i].buf = NULL;
		}
		ch->liids[i].active = false;
		ch->liids[i].size = 0u;
		ch->liids[i].offset = 0u;
		ch->riids[i].active = false;
		ch->riids[i].inUse = false;
	}
	ch->intentsAdvertised = false;
}

IOQcomGLINK::LocalIntent *
IOQcomGLINK::allocLocalIntentLocked(ChannelState *ch, uint32_t size, bool reuse)
{
	if (!ch || size == 0u || size > kIOQcomGlinkMaxIntentSize) return NULL;
	for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
		if (!ch->liids[i].active) {
			uint8_t *buf = (uint8_t *)IOMallocData(size);
			if (!buf) return NULL;
			memset(buf, 0, size);
			ch->liids[i].active = true;
			ch->liids[i].reuse  = reuse;
			ch->liids[i].id     = ch->nextLiid++;
			ch->liids[i].size   = size;
			ch->liids[i].offset = 0u;
			ch->liids[i].buf    = buf;
			return &ch->liids[i];
		}
	}
	return NULL;
}

IOReturn
IOQcomGLINK::advertiseIntentsLocked(uint32_t edgeIdx, ChannelState *ch, bool *needRingOut)
{
	if (!ch || !ch->localOpenAcked || ch->lcid == 0u) return kIOReturnNotReady;
	if (ch->intentsAdvertised) return kIOReturnSuccess;
	if ((fEdges[edgeIdx].features & kIOQcomGlinkFeatIntentless) != 0u) {
		ch->intentsAdvertised = true;
		return kIOReturnSuccess;
	}

	uint32_t count = ch->wantRxIntents;
	if (count > kIOQcomGlinkMaxIntentsPerCh) count = kIOQcomGlinkMaxIntentsPerCh;
	uint32_t sz = ch->wantRxIntentSize;
	if (sz == 0u) sz = kIOQcomGlinkDefaultRxIntentSz;

	IOQcomGlinkWireIntentPair pairs[kIOQcomGlinkMaxIntentsPerCh];
	uint32_t built = 0u;
	for (uint32_t i = 0u; i < count; ++i) {
		LocalIntent *li = allocLocalIntentLocked(ch, sz, true);
		if (!li) break;
		pairs[built].size = li->size;
		pairs[built].iid  = li->id;
		built++;
	}
	if (built == 0u) return kIOReturnNoMemory;

	IOQcomGlinkWireMsg msg;
	msg.cmd    = (uint16_t)kIOQcomGlinkCmdIntent;
	msg.param1 = ch->lcid;
	msg.param2 = built;
	IOReturn rc = txSendCmdLocked(edgeIdx, &msg, sizeof(msg), pairs,
	    built * (uint32_t)sizeof(IOQcomGlinkWireIntentPair), needRingOut);
	if (rc == kIOReturnSuccess) {
		ch->intentsAdvertised = true;
	}
	return rc;
}

IOQcomGLINK::RemoteIntent *
IOQcomGLINK::claimRemoteIntentLocked(ChannelState *ch, uint32_t size)
{
	if (!ch) return NULL;
	RemoteIntent *best = NULL;
	for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
		RemoteIntent &ri = ch->riids[i];
		if (ri.active && !ri.inUse && ri.size >= size) {
			if (!best || ri.size < best->size) {
				best = &ri;
			}
		}
	}
	if (best) best->inUse = true;
	return best;
}

/* ---- RX Command State Machine ---- */

void
IOQcomGLINK::processEdgeRx(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	bool anyDeliverQueued = false;

	for (uint32_t guard = 0u; guard < 128u; ++guard) {
		bool needRing = false;
		bool gotAny = false;
		bool backpressured = false;

		IOLockLock(e.lock);
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || e.inReset || !e.smemReady) {
			IOLockUnlock(e.lock);
			return;
		}
		e.sentReadNotif = false;

		uint32_t avail = rxAvailLocked(edgeIdx);
		if (avail < sizeof(IOQcomGlinkWireMsg)) {
			IOLockUnlock(e.lock);
			break;
		}

		IOQcomGlinkWireMsg msg;
		rxPeekLocked(edgeIdx, &msg, 0u, sizeof(msg));
		uint16_t cmd    = msg.cmd;
		uint16_t param1 = msg.param1;
		uint32_t param2 = msg.param2;

		switch (cmd) {
		case kIOQcomGlinkCmdVersion: {
			uint32_t agreedFeat = param2 & e.features;
			e.features = agreedFeat;
			if (param1 == kIOQcomGlinkVersion1) {
				e.versionAgreed = true;
			}
			IOQcomGlinkWireMsg ack;
			ack.cmd    = (uint16_t)kIOQcomGlinkCmdVersionAck;
			ack.param1 = (param1 == kIOQcomGlinkVersion1) ? (uint16_t)kIOQcomGlinkVersion1 : 0u;
			ack.param2 = agreedFeat;
			(void)txSendCmdLocked(edgeIdx, &ack, sizeof(ack), NULL, 0u, &needRing);
			if (!e.versionSent) {
				IOQcomGlinkWireMsg ver;
				ver.cmd    = (uint16_t)kIOQcomGlinkCmdVersion;
				ver.param1 = (uint16_t)kIOQcomGlinkVersion1;
				ver.param2 = e.features;
				(void)txSendCmdLocked(edgeIdx, &ver, sizeof(ver), NULL, 0u, &needRing);
				e.versionSent = true;
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdVersionAck: {
			if (param1 == kIOQcomGlinkVersion1) {
				e.features &= param2;
				e.versionAgreed = true;
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdOpen: {
			uint32_t nameLen = param2;
			if (nameLen == 0u || nameLen > kIOQcomGlinkMaxNameLen) {
				e.rxErrors++;
				rxAdvanceLocked(edgeIdx, avail);
				break;
			}
			uint32_t totalNeed = glinkAlign8((uint32_t)sizeof(msg) + nameLen);
			if (avail < totalNeed) {
				IOLockUnlock(e.lock);
				goto out_deliver;
			}
			char nameBuf[kIOQcomGlinkMaxNameLen + 1];
			memset(nameBuf, 0, sizeof(nameBuf));
			rxPeekLocked(edgeIdx, nameBuf, sizeof(msg), nameLen);
			nameBuf[kIOQcomGlinkMaxNameLen] = '\0';
			rxAdvanceLocked(edgeIdx, totalNeed);
			gotAny = true;

			ChannelState *ch = allocChannelLocked(edgeIdx, nameBuf);
			if (ch) {
				ch->rcid = param1;
				ch->remoteOpen = true;
				/* Send OPEN_ACK for remote's rcid. */
				IOQcomGlinkWireMsg ack;
				ack.cmd    = (uint16_t)kIOQcomGlinkCmdOpenAck;
				ack.param1 = ch->rcid;
				ack.param2 = 0u;
				(void)txSendCmdLocked(edgeIdx, &ack, sizeof(ack), NULL, 0u, &needRing);

				/* If a local client registered this channel name, also open our local side! */
				if (ch->hasClient && !ch->localOpen) {
					if (ch->lcid == 0u) ch->lcid = e.nextLcid++;
					ch->localOpen = true;
					uint32_t nlen = (uint32_t)strlen(ch->name) + 1u;
					IOQcomGlinkWireMsg req;
					req.cmd    = (uint16_t)kIOQcomGlinkCmdOpen;
					req.param1 = ch->lcid;
					req.param2 = nlen;
					(void)txSendCmdLocked(edgeIdx, &req, sizeof(req), ch->name, nlen, &needRing);
				} else if (ch->localOpenAcked && ch->hasClient && ch->ops.onState) {
					(void)advertiseIntentsLocked(edgeIdx, ch, &needRing);
					DeliverItem ev;
					memset(&ev, 0, sizeof(ev));
					ev.isState = true;
					ev.open    = true;
					ev.onState = ch->ops.onState;
					ev.ctx     = ch->ops.ctx;
					strlcpy(ev.name, ch->name, sizeof(ev.name));
					if (enqueueDeliverLocked(edgeIdx, ev)) {
						anyDeliverQueued = true;
					}
				}
			}
			break;
		}
		case kIOQcomGlinkCmdOpenAck: {
			ChannelState *ch = findChannelByLcidLocked(edgeIdx, param1);
			if (ch) {
				ch->localOpenAcked = true;
				(void)advertiseIntentsLocked(edgeIdx, ch, &needRing);
				if (ch->remoteOpen && ch->hasClient && ch->ops.onState) {
					DeliverItem ev;
					memset(&ev, 0, sizeof(ev));
					ev.isState = true;
					ev.open    = true;
					ev.onState = ch->ops.onState;
					ev.ctx     = ch->ops.ctx;
					strlcpy(ev.name, ch->name, sizeof(ev.name));
					if (enqueueDeliverLocked(edgeIdx, ev)) {
						anyDeliverQueued = true;
					}
				}
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdIntent: {
			uint32_t count = param2;
			if (count > 64u) {
				e.rxErrors++;
				rxAdvanceLocked(edgeIdx, avail);
				break;
			}
			uint32_t msglen = (uint32_t)sizeof(msg) + count * (uint32_t)sizeof(IOQcomGlinkWireIntentPair);
			uint32_t totalNeed = glinkAlign8(msglen);
			if (avail < totalNeed) {
				IOLockUnlock(e.lock);
				goto out_deliver;
			}
			ChannelState *ch = findChannelByRcidLocked(edgeIdx, param1);
			for (uint32_t i = 0u; i < count; ++i) {
				IOQcomGlinkWireIntentPair pair;
				rxPeekLocked(edgeIdx, &pair,
				    (uint32_t)sizeof(msg) + i * (uint32_t)sizeof(pair), sizeof(pair));
				if (ch) {
					int32_t slot = -1;
					for (uint32_t s = 0u; s < kIOQcomGlinkMaxIntentsPerCh; ++s) {
						if (ch->riids[s].active && ch->riids[s].id == pair.iid) {
							slot = (int32_t)s;
							break;
						}
						if (!ch->riids[s].active && slot < 0) {
							slot = (int32_t)s;
						}
					}
					if (slot >= 0) {
						ch->riids[(uint32_t)slot].active = true;
						ch->riids[(uint32_t)slot].inUse  = false;
						ch->riids[(uint32_t)slot].id     = pair.iid;
						ch->riids[(uint32_t)slot].size   = pair.size;
					} else {
						e.rxErrors++;
						static uint32_t gIntentDropLog = 0u;
						if (__atomic_fetch_add(&gIntentDropLog, 1u, __ATOMIC_RELAXED) < 8u) {
							SWEET_LOG_WARN(
							    "SWEET GLINK: planID=H4 phase=intent-full edge=%u ch=%s iid=%u sz=%u cap=%u\n",
							    edgeIdx, ch->name, pair.iid, pair.size, kIOQcomGlinkMaxIntentsPerCh);
						}
					}
				}
			}
			rxAdvanceLocked(edgeIdx, totalNeed);
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdRxIntentReq: {
			ChannelState *ch = findChannelByRcidLocked(edgeIdx, param1);
			bool granted = false;
			if (ch && ch->localOpenAcked && ch->lcid != 0u &&
			    param2 > 0u && param2 <= kIOQcomGlinkMaxIntentSize) {
				LocalIntent *li = allocLocalIntentLocked(ch, param2, false);
				if (li) {
					IOQcomGlinkWireIntentPair pair = { li->size, li->id };
					IOQcomGlinkWireMsg imsg;
					imsg.cmd    = (uint16_t)kIOQcomGlinkCmdIntent;
					imsg.param1 = ch->lcid;
					imsg.param2 = 1u;
					if (txSendCmdLocked(edgeIdx, &imsg, (uint32_t)sizeof(imsg),
					    &pair, (uint32_t)sizeof(pair), &needRing) == kIOReturnSuccess) {
						granted = true;
					} else {
						IOFreeData(li->buf, li->size);
						li->buf = NULL;
						li->active = false;
						li->size = 0u;
					}
				}
				IOQcomGlinkWireMsg ack;
				ack.cmd    = (uint16_t)kIOQcomGlinkCmdRxIntentReqAck;
				ack.param1 = ch->lcid;
				ack.param2 = granted ? 1u : 0u;
				(void)txSendCmdLocked(edgeIdx, &ack, (uint32_t)sizeof(ack), NULL, 0u, &needRing);
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8((uint32_t)sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdRxIntentReqAck: {
			ChannelState *ch = findChannelByRcidLocked(edgeIdx, param1);
			if (ch) {
				ch->intentReqGranted = (param2 != 0u);
				ch->intentReqDone = true;
				ch->intentReqPending = false;
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdRxDone:
		case kIOQcomGlinkCmdRxDoneWReuse: {
			bool reuse = (cmd == kIOQcomGlinkCmdRxDoneWReuse);
			ChannelState *ch = findChannelByRcidLocked(edgeIdx, param1);
			if (ch) {
				for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
					if (ch->riids[i].active && ch->riids[i].id == param2) {
						ch->riids[i].inUse = false;
						if (!reuse) ch->riids[i].active = false;
						break;
					}
				}
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdTxData:
		case kIOQcomGlinkCmdTxDataCont: {
			if (avail < sizeof(IOQcomGlinkWireDataHdr)) {
				IOLockUnlock(e.lock);
				goto out_deliver;
			}
			IOQcomGlinkWireDataHdr dhdr;
			rxPeekLocked(edgeIdx, &dhdr, 0u, sizeof(dhdr));
			uint32_t chunkSize = dhdr.chunkSize;
			uint32_t leftSize  = dhdr.leftSize;
			if (chunkSize > e.rxFifoLen ||
			    avail < glinkAlign8((uint32_t)sizeof(dhdr) + chunkSize)) {
				if (chunkSize > e.rxFifoLen) {
					e.rxErrors++;
					rxAdvanceLocked(edgeIdx, avail);
					break;
				}
				IOLockUnlock(e.lock);
				goto out_deliver;
			}

			/* If the decoupled delivery queue is full, apply lossless backpressure
			 * by leaving this final fragment in the SMEM RX FIFO until deliverEdgeWork
			 * drains space and re-arms rxCall. */
			if (leftSize == 0u && e.deliverCount >= kIOQcomGlinkMaxDeliverQueue) {
				e.deliverBackpressure = true;
				anyDeliverQueued = true;
				backpressured = true;
				break;
			}

			ChannelState *ch = findChannelByRcidLocked(edgeIdx, param1);
			LocalIntent *li = NULL;
			if (ch) {
				for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
					if (ch->liids[i].active && ch->liids[i].id == param2) {
						li = &ch->liids[i];
						break;
					}
				}
			}

			if (li && li->buf && chunkSize <= (li->size - li->offset)) {
				rxPeekLocked(edgeIdx, li->buf + li->offset, sizeof(dhdr), chunkSize);
				li->offset += chunkSize;
				e.rxFragments++;

				if (leftSize == 0u) {
					e.rxPackets++;
					if (ch->hasClient && ch->ops.onRx) {
						uint8_t *copy = (uint8_t *)IOMallocData(li->offset > 0u ? li->offset : 1u);
						if (copy) {
							if (li->offset > 0u) memcpy(copy, li->buf, li->offset);
							DeliverItem pkt;
							memset(&pkt, 0, sizeof(pkt));
							pkt.isState = false;
							pkt.onRx    = ch->ops.onRx;
							pkt.ctx     = ch->ops.ctx;
							strlcpy(pkt.name, ch->name, sizeof(pkt.name));
							pkt.data    = copy;
							pkt.len     = li->offset;
							if (enqueueDeliverLocked(edgeIdx, pkt)) {
								anyDeliverQueued = true;
							} else {
								IOFreeData(copy, li->offset > 0u ? li->offset : 1u);
							}
						}
					}
					bool reuse = li->reuse && ((e.features & kIOQcomGlinkFeatIntentReuse) != 0u);
					IOQcomGlinkWireMsg done;
					done.cmd    = reuse ? (uint16_t)kIOQcomGlinkCmdRxDoneWReuse
					                    : (uint16_t)kIOQcomGlinkCmdRxDone;
					done.param1 = ch->lcid;
					done.param2 = li->id;
					(void)txSendCmdLocked(edgeIdx, &done, (uint32_t)sizeof(done), NULL, 0u, &needRing);
					if (reuse) {
						li->offset = 0u;
					} else {
						IOFreeData(li->buf, li->size);
						li->buf = NULL;
						li->active = false;
						li->size = 0u;
						li->offset = 0u;
					}
				}
			} else {
				e.rxErrors++;
			}

			rxAdvanceLocked(edgeIdx, glinkAlign8((uint32_t)sizeof(dhdr) + chunkSize));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdReadNotif: {
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			needRing = true;
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdClose: {
			ChannelState *ch = findChannelByRcidLocked(edgeIdx, param1);
			if (ch) {
				ch->remoteOpen = false;
				IOQcomGlinkWireMsg ack;
				ack.cmd    = (uint16_t)kIOQcomGlinkCmdCloseAck;
				ack.param1 = ch->rcid;
				ack.param2 = 0u;
				(void)txSendCmdLocked(edgeIdx, &ack, sizeof(ack), NULL, 0u, &needRing);
				if (ch->hasClient && ch->ops.onState) {
					DeliverItem ev;
					memset(&ev, 0, sizeof(ev));
					ev.isState = true;
					ev.open    = false;
					ev.onState = ch->ops.onState;
					ev.ctx     = ch->ops.ctx;
					strlcpy(ev.name, ch->name, sizeof(ev.name));
					if (enqueueDeliverLocked(edgeIdx, ev)) {
						anyDeliverQueued = true;
					}
				}
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdCloseAck: {
			ChannelState *ch = findChannelByLcidLocked(edgeIdx, param1);
			if (ch) {
				ch->localOpen = false;
				ch->localOpenAcked = false;
				freeChannelIntentsLocked(ch);
			}
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		case kIOQcomGlinkCmdSignals: {
			ChannelState *ch = findChannelByRcidLocked(edgeIdx, param1);
			if (ch) ch->remoteSignals = param2;
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		default: {
			e.rxErrors++;
			rxAdvanceLocked(edgeIdx, glinkAlign8(sizeof(msg)));
			gotAny = true;
			break;
		}
		}

		IOLockUnlock(e.lock);

		if (needRing) {
			(void)ringEdgeDoorbell(edgeIdx);
		}
		if (gotAny) {
			wakeEdgeWaiters(edgeIdx);
		}
		if (backpressured || !gotAny) break;
	}

out_deliver:
	if (anyDeliverQueued && e.deliverCall && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		thread_call_enter1(e.deliverCall, (thread_call_param_t)(uintptr_t)edgeIdx);
	}
}

/* ---- Public Control & Data APIs ---- */

IOReturn
IOQcomGLINK::initEdgeSmemLocked(uint32_t edgeIdx)
{
	EdgeState &e = fEdges[edgeIdx];
	if (e.smemReady && e.desc && e.txFifo) return kIOReturnSuccess;
	if (!fSmem) return kIOReturnNotReady;

	uint16_t pid = kGlinkEdgeConfigs[edgeIdx].remotePid;
	void *descPtr = NULL, *txPtr = NULL;
	size_t descSz = 0u, txSz = 0u;

	if (fMode < 2u) {
		/* Read-only mode: probe existing items without allocating. */
		if (fSmem->getItem(pid, kIOQcomGlinkSmemItemDesc, &descPtr, &descSz) == kIOReturnSuccess &&
		    descPtr && descSz >= kIOQcomGlinkDescSize &&
		    fSmem->getItem(pid, kIOQcomGlinkSmemItemTxFifo, &txPtr, &txSz) == kIOReturnSuccess &&
		    txPtr && txSz >= kIOQcomGlinkFifoAlign * 4u) {
			e.desc = (IOQcomGlinkWireDesc *)descPtr;
			e.txFifo = (uint8_t *)txPtr;
			e.txFifoLen = (uint32_t)txSz;
			e.smemReady = true;
		}
		(void)acquireRxFifoLocked(edgeIdx);
		return kIOReturnSuccess;
	}

	/* Allocate/acquire item 478 (32 B descriptor). */
	IOReturn rc = fSmem->getItem(pid, kIOQcomGlinkSmemItemDesc, &descPtr, &descSz);
	if (rc != kIOReturnSuccess || !descPtr) {
		rc = fSmem->allocItem(pid, kIOQcomGlinkSmemItemDesc, kIOQcomGlinkDescSize, &descPtr);
		if (rc != kIOReturnSuccess || !descPtr) return (rc == kIOReturnSuccess) ? kIOReturnNoMemory : rc;
		memset(descPtr, 0, kIOQcomGlinkDescSize);
		descSz = kIOQcomGlinkDescSize;
	}
	if (descSz < kIOQcomGlinkDescSize) return kIOReturnIOError;

	/* Allocate/acquire item 479 (16 KiB TX FIFO). */
	rc = fSmem->getItem(pid, kIOQcomGlinkSmemItemTxFifo, &txPtr, &txSz);
	if (rc != kIOReturnSuccess || !txPtr) {
		rc = fSmem->allocItem(pid, kIOQcomGlinkSmemItemTxFifo, kIOQcomGlinkTxFifoSize, &txPtr);
		if (rc != kIOReturnSuccess || !txPtr) return (rc == kIOReturnSuccess) ? kIOReturnNoMemory : rc;
		memset(txPtr, 0, kIOQcomGlinkTxFifoSize);
		txSz = kIOQcomGlinkTxFifoSize;
	}
	if (txSz < kIOQcomGlinkFifoAlign * 4u) return kIOReturnIOError;

	IOQcomGlinkWireDesc *d = (IOQcomGlinkWireDesc *)descPtr;
	*(volatile uint32_t *)&d->txHead = 0u;
	*(volatile uint32_t *)&d->rxTail = 0u;
	glinkTxWriteBarrier();

	e.desc = d;
	e.txFifo = (uint8_t *)txPtr;
	e.txFifoLen = (uint32_t)txSz;
	e.smemReady = true;
	(void)acquireRxFifoLocked(edgeIdx);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGLINK::ensureEdgeReady(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	IOLockLock(e.lock);
	if (!fReady || fStopping) {
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}
	IOReturn rc = initEdgeSmemLocked(edgeIdx);
	IOLockUnlock(e.lock);
	return rc;
}

IOReturn
IOQcomGLINK::prepareEdge(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	IOLockLock(e.lock);
	if (!fReady || fStopping) {
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}
	IOReturn rc = initEdgeSmemLocked(edgeIdx);
	if (rc != kIOReturnSuccess || !e.desc) {
		IOLockUnlock(e.lock);
		return (rc == kIOReturnSuccess) ? kIOReturnNotReady : rc;
	}
	e.inReset = false;
	e.versionSent = false;
	e.versionAgreed = false;
	e.rxFifo = NULL;
	e.rxFifoLen = 0u;
	e.features = kIOQcomGlinkFeatIntentReuse;
	*(volatile uint32_t *)&e.desc->txHead = 0u;
	*(volatile uint32_t *)&e.desc->rxTail = 0u;
	glinkTxWriteBarrier();
	IOLockUnlock(e.lock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGLINK::startEdge(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	bool needRing = false;
	IOLockLock(e.lock);
	if (!fReady || fStopping) {
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}
	IOReturn rc = initEdgeSmemLocked(edgeIdx);
	if (rc != kIOReturnSuccess || !e.desc) {
		IOLockUnlock(e.lock);
		return (rc == kIOReturnSuccess) ? kIOReturnNotReady : rc;
	}
	e.inReset = false;
	e.versionSent = false;
	e.versionAgreed = false;
	e.features = kIOQcomGlinkFeatIntentReuse;
	*(volatile uint32_t *)&e.desc->txHead = 0u;
	*(volatile uint32_t *)&e.desc->rxTail = 0u;
	glinkTxWriteBarrier();

	IOQcomGlinkWireMsg ver;
	ver.cmd    = (uint16_t)kIOQcomGlinkCmdVersion;
	ver.param1 = (uint16_t)kIOQcomGlinkVersion1;
	ver.param2 = e.features;
	rc = txSendCmdLocked(edgeIdx, &ver, sizeof(ver), NULL, 0u, &needRing);
	if (rc == kIOReturnSuccess) {
		e.versionSent = true;
	}
	IOLockUnlock(e.lock);

	if (needRing) {
		(void)ringEdgeDoorbell(edgeIdx);
	}
	return rc;
}

IOReturn
IOQcomGLINK::startEdgeIfNeeded(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	bool needRing = false;
	IOLockLock(e.lock);
	if (!fReady || fStopping) {
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}
	IOReturn rc = initEdgeSmemLocked(edgeIdx);
	if (rc != kIOReturnSuccess || !e.desc) {
		IOLockUnlock(e.lock);
		return (rc == kIOReturnSuccess) ? kIOReturnNotReady : rc;
	}
	if (e.versionAgreed || e.versionSent) {
		IOLockUnlock(e.lock);
		return kIOReturnSuccess;
	}
	e.inReset = false;
	e.features = kIOQcomGlinkFeatIntentReuse;
	IOQcomGlinkWireMsg ver;
	ver.cmd    = (uint16_t)kIOQcomGlinkCmdVersion;
	ver.param1 = (uint16_t)kIOQcomGlinkVersion1;
	ver.param2 = e.features;
	rc = txSendCmdLocked(edgeIdx, &ver, sizeof(ver), NULL, 0u, &needRing);
	if (rc == kIOReturnSuccess) {
		e.versionSent = true;
	}
	IOLockUnlock(e.lock);

	if (needRing) {
		(void)ringEdgeDoorbell(edgeIdx);
	}
	return rc;
}

IOReturn
IOQcomGLINK::resetEdge(uint32_t edgeIdx)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	struct CloseNotify {
		IOQcomGlinkStateCallback onState;
		void                    *ctx;
		char                     name[kIOQcomGlinkMaxNameLen];
	};
	CloseNotify closed[4];
	uint32_t closedCount = 0u;

	IOLockLock(e.lock);
	e.inReset = true;
	e.versionSent = false;
	e.versionAgreed = false;
	e.rxFifo = NULL;
	e.rxFifoLen = 0u;
	for (uint32_t i = 0u; e.channels && i < kIOQcomGlinkMaxChannels; ++i) {
		if (e.channels[i].used) {
			if (e.channels[i].hasClient && e.channels[i].ops.onState &&
			    (e.channels[i].localOpen || e.channels[i].localOpenAcked || e.channels[i].remoteOpen) &&
			    closedCount < 4u) {
				closed[closedCount].onState = e.channels[i].ops.onState;
				closed[closedCount].ctx     = e.channels[i].ops.ctx;
				strlcpy(closed[closedCount].name, e.channels[i].name, kIOQcomGlinkMaxNameLen);
				closedCount++;
			}
			e.channels[i].localOpen = false;
			e.channels[i].localOpenAcked = false;
			e.channels[i].remoteOpen = false;
			e.channels[i].lcid = 0u;
			e.channels[i].rcid = 0u;
			freeChannelIntentsLocked(&e.channels[i]);
			if (!e.channels[i].hasClient) {
				e.channels[i].used = false;
			}
		}
	}
	clearDeliverQueueLocked(edgeIdx);
	if (e.desc) {
		*(volatile uint32_t *)&e.desc->txHead = 0u;
		*(volatile uint32_t *)&e.desc->rxTail = 0u;
		glinkTxWriteBarrier();
	}
	IOLockUnlock(e.lock);

	wakeEdgeWaiters(edgeIdx);
	for (uint32_t i = 0u; i < closedCount; ++i) {
		closed[i].onState(closed[i].ctx, edgeIdx, closed[i].name, false);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomGLINK::registerChannelClient(uint32_t edgeIdx, const char *name,
    const IOQcomGlinkClientOps *ops, uint32_t rxIntentCount, uint32_t rxIntentSize)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !name || name[0] == '\0' ||
	    strlen(name) >= kIOQcomGlinkMaxNameLen || !ops) {
		return kIOReturnBadArgument;
	}
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	IOLockLock(e.lock);
	ChannelState *ch = allocChannelLocked(edgeIdx, name);
	if (!ch) {
		IOLockUnlock(e.lock);
		return kIOReturnNoSpace;
	}
	ch->hasClient = true;
	ch->ops = *ops;
	ch->wantRxIntents = (rxIntentCount > 0u && rxIntentCount <= kIOQcomGlinkMaxIntentsPerCh)
	    ? rxIntentCount : kIOQcomGlinkDefaultRxIntents;
	ch->wantRxIntentSize = (rxIntentSize > 0u && rxIntentSize <= kIOQcomGlinkMaxIntentSize)
	    ? rxIntentSize : kIOQcomGlinkDefaultRxIntentSz;
	IOLockUnlock(e.lock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomGLINK::openChannel(uint32_t edgeIdx, const char *name, uint32_t timeoutMs)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !name || name[0] == '\0' ||
	    strlen(name) >= kIOQcomGlinkMaxNameLen) {
		return kIOReturnBadArgument;
	}
	if (timeoutMs == 0u) timeoutMs = kIOQcomGlinkDefaultTimeoutMs;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || !e.irqLock) return kIOReturnNotReady;

	bool needRing = false;
	IOLockLock(e.lock);
	if (!fReady || fStopping || e.inReset || !e.smemReady) {
		IOLockUnlock(e.lock);
		return kIOReturnNotReady;
	}
	ChannelState *ch = allocChannelLocked(edgeIdx, name);
	if (!ch) {
		IOLockUnlock(e.lock);
		return kIOReturnNoSpace;
	}
	if (!ch->localOpen) {
		if (ch->lcid == 0u) ch->lcid = e.nextLcid++;
		ch->localOpen = true;
		uint32_t nlen = (uint32_t)strlen(ch->name) + 1u;
		IOQcomGlinkWireMsg req;
		req.cmd    = (uint16_t)kIOQcomGlinkCmdOpen;
		req.param1 = ch->lcid;
		req.param2 = nlen;
		IOReturn rc = txSendCmdLocked(edgeIdx, &req, sizeof(req), ch->name, nlen, &needRing);
		if (rc != kIOReturnSuccess) {
			ch->localOpen = false;
			IOLockUnlock(e.lock);
			return rc;
		}
	}
	IOLockUnlock(e.lock);

	if (needRing) (void)ringEdgeDoorbell(edgeIdx);

	uint64_t timeoutAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
		uint64_t seen = e.irqEpoch;
		IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);

		processEdgeRx(edgeIdx);

		IOLockLock(e.lock);
		ChannelState *c = findChannelByNameLocked(edgeIdx, name);
		bool openNow = (c && c->localOpenAcked && c->remoteOpen);
		bool aborted = (fStopping || e.inReset);
		IOLockUnlock(e.lock);

		if (openNow) return kIOReturnSuccess;
		if (aborted) return kIOReturnNotReady;
		if (!waitEdgeEvent(edgeIdx, seen, deadline)) return kIOReturnTimeout;
	}
}

IOReturn
IOQcomGLINK::closeChannel(uint32_t edgeIdx, const char *name)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !name) return kIOReturnBadArgument;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	bool needRing = false;
	IOLockLock(e.lock);
	ChannelState *ch = findChannelByNameLocked(edgeIdx, name);
	if (!ch || !ch->localOpen || ch->lcid == 0u) {
		IOLockUnlock(e.lock);
		return kIOReturnNotFound;
	}
	IOQcomGlinkWireMsg req;
	req.cmd    = (uint16_t)kIOQcomGlinkCmdClose;
	req.param1 = ch->lcid;
	req.param2 = 0u;
	IOReturn rc = txSendCmdLocked(edgeIdx, &req, sizeof(req), NULL, 0u, &needRing);
	IOLockUnlock(e.lock);

	if (needRing) (void)ringEdgeDoorbell(edgeIdx);
	return rc;
}

IOReturn
IOQcomGLINK::send(uint32_t edgeIdx, const char *name, const void *data, uint32_t len,
    uint32_t timeoutMs)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !name || !data || len == 0u ||
	    len > kIOQcomGlinkMaxIntentSize) {
		return kIOReturnBadArgument;
	}
	if (timeoutMs == 0u) timeoutMs = kIOQcomGlinkDefaultTimeoutMs;
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock || !e.irqLock) return kIOReturnNotReady;

	uint64_t timeoutAbs = 0ULL;
	clock_interval_to_absolutetime_interval(timeoutMs, kMillisecondScale, &timeoutAbs);
	uint64_t deadline = mach_absolute_time() + timeoutAbs;

	/* Step 1: Claim or request a remote RX intent (unless intentless). */
	uint16_t lcid = 0u;
	uint32_t riid = 0u;
	bool intentless = false;
	bool requestedIntent = false;

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
		uint64_t seen = e.irqEpoch;
		IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);

		bool needRing = false;
		bool haveIntent = false;

		IOLockLock(e.lock);
		if (!fReady || fStopping || e.inReset || !e.smemReady) {
			IOLockUnlock(e.lock);
			return kIOReturnNotReady;
		}
		ChannelState *ch = findChannelByNameLocked(edgeIdx, name);
		if (!ch || !ch->localOpenAcked || !ch->remoteOpen) {
			IOLockUnlock(e.lock);
			return kIOReturnNotReady;
		}
		lcid = ch->lcid;
		intentless = ((e.features & kIOQcomGlinkFeatIntentless) != 0u);
		if (intentless) {
			riid = 0u;
			haveIntent = true;
		} else {
			bool fits = false;
			uint32_t activeRiids = 0u, maxRiidSz = 0u;
			for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
				if (ch->riids[i].active) {
					activeRiids++;
					if (ch->riids[i].size > maxRiidSz) maxRiidSz = ch->riids[i].size;
					if (!ch->riids[i].inUse && ch->riids[i].size >= len) fits = true;
				}
			}
			RemoteIntent *ri = claimRemoteIntentLocked(ch, len);
			if (ri) {
				riid = ri->id;
				haveIntent = true;
			} else if (!fits && !requestedIntent) {
				ch->intentReqPending = true;
				ch->intentReqDone = false;
				ch->intentReqGranted = false;
				IOQcomGlinkWireMsg req;
				req.cmd    = (uint16_t)kIOQcomGlinkCmdRxIntentReq;
				req.param1 = ch->lcid;
				req.param2 = len;
				if (txSendCmdLocked(edgeIdx, &req, sizeof(req), NULL, 0u, &needRing) == kIOReturnSuccess) {
					requestedIntent = true;
				}
			} else if (!fits && ch->intentReqDone && !ch->intentReqGranted) {
				IOLockUnlock(e.lock);
				static uint32_t gNoResLog = 0u;
				if (__atomic_fetch_add(&gNoResLog, 1u, __ATOMIC_RELAXED) < 8u) {
					SWEET_LOG_WARN(
					    "SWEET GLINK: planID=H4 phase=send-fail edge=%u len=%u fits=0 riids=%u max=%u rc=%d\n",
					    edgeIdx, len, activeRiids, maxRiidSz, kIOReturnNoResources);
				}
				return kIOReturnNoResources;
			}
		}
		IOLockUnlock(e.lock);

		if (needRing) (void)ringEdgeDoorbell(edgeIdx);
		if (haveIntent) break;

		processEdgeRx(edgeIdx);
		if (!waitEdgeEvent(edgeIdx, seen, deadline)) {
			uint32_t activeRiids = 0u, maxRiidSz = 0u;
			bool fitsNow = false;
			IOLockLock(e.lock);
			ChannelState *ch2 = findChannelByNameLocked(edgeIdx, name);
			if (ch2) {
				for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
					if (ch2->riids[i].active) {
						activeRiids++;
						if (ch2->riids[i].size > maxRiidSz) maxRiidSz = ch2->riids[i].size;
						if (ch2->riids[i].size >= len) fitsNow = true;
					}
				}
			}
			IOLockUnlock(e.lock);
			static uint32_t gToLog = 0u;
			if (__atomic_fetch_add(&gToLog, 1u, __ATOMIC_RELAXED) < 8u) {
				SWEET_LOG_WARN(
				    "SWEET GLINK: planID=H4 phase=send-fail edge=%u len=%u fits=%u riids=%u max=%u rc=%d\n",
				    edgeIdx, len, fitsNow ? 1u : 0u, activeRiids, maxRiidSz, kIOReturnTimeout);
			}
			return kIOReturnTimeout;
		}
	}

	/* Step 2: Fragment payload into TX_DATA + TX_DATA_CONT chunks (<= kIOQcomGlinkMaxChunk). */
	const uint8_t *src = (const uint8_t *)data;
	uint32_t offset = 0u;
	bool firstChunk = true;

	while (offset < len) {
		uint32_t rem = len - offset;
		uint32_t chunk = (rem > kIOQcomGlinkMaxChunk) ? kIOQcomGlinkMaxChunk : rem;
		uint32_t left  = rem - chunk;

		for (;;) {
			IOInterruptState saved = IOSimpleLockLockDisableInterrupt(e.irqLock);
			uint64_t seen = e.irqEpoch;
			IOSimpleLockUnlockEnableInterrupt(e.irqLock, saved);

			bool needRing = false;
			bool sentChunk = false;

			IOLockLock(e.lock);
			if (!fReady || fStopping || e.inReset || !e.smemReady) {
				IOLockUnlock(e.lock);
				return kIOReturnNotReady;
			}
			uint32_t avail = txAvailLocked(edgeIdx);
			uint32_t needBytes = glinkAlign8((uint32_t)sizeof(IOQcomGlinkWireDataHdr) + chunk);
			if (avail >= needBytes) {
				IOQcomGlinkWireDataHdr dhdr;
				dhdr.msg.cmd    = firstChunk ? (uint16_t)kIOQcomGlinkCmdTxData
				                             : (uint16_t)kIOQcomGlinkCmdTxDataCont;
				dhdr.msg.param1 = lcid;
				dhdr.msg.param2 = riid;
				dhdr.chunkSize  = chunk;
				dhdr.leftSize   = left;
				if (txWriteRawLocked(edgeIdx, &dhdr, (uint32_t)sizeof(dhdr), src + offset, chunk, false)) {
					e.sentReadNotif = false;
					sentChunk = true;
					needRing = true;
					e.txFragments++;
					if (left == 0u) e.txPackets++;
				}
			} else if (!e.sentReadNotif) {
				/* TX FIFO full: send READ_NOTIF using reserved 8-byte slot so remote wakes us. */
				IOQcomGlinkWireMsg rn = { (uint16_t)kIOQcomGlinkCmdReadNotif, 0u, 0u };
				if (txWriteRawLocked(edgeIdx, &rn, sizeof(rn), NULL, 0u, true)) {
					e.sentReadNotif = true;
					needRing = true;
				}
			}
			IOLockUnlock(e.lock);

			if (needRing) (void)ringEdgeDoorbell(edgeIdx);
			if (sentChunk) break;

			processEdgeRx(edgeIdx);
			if (!waitEdgeEvent(edgeIdx, seen, deadline)) {
				/* Release claimed remote intent on TX timeout. */
				if (!intentless) {
					IOLockLock(e.lock);
					ChannelState *ch = findChannelByNameLocked(edgeIdx, name);
					if (ch) {
						for (uint32_t i = 0u; i < kIOQcomGlinkMaxIntentsPerCh; ++i) {
							if (ch->riids[i].active && ch->riids[i].id == riid) {
								ch->riids[i].inUse = false;
								break;
							}
						}
					}
					IOLockUnlock(e.lock);
				}
				return kIOReturnTimeout;
			}
		}

		offset += chunk;
		firstChunk = false;
	}

	return kIOReturnSuccess;
}

/* ---- IOService Lifecycle & Async Dependency Wiring ---- */

void
IOQcomGLINK::setupInterrupts(bool wantIrq)
{
	if (!wantIrq || !fProvider || !fProvider->propertyExists("IOInterruptSpecifiers")) return;
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		IOReturn rc = fProvider->registerInterrupt((int)i, this,
		    (IOInterruptAction)&IOQcomGLINK::interruptHandler, NULL);
		if (rc != kIOReturnSuccess) {
			SWEET_LOG_WARN("SWEET GLINK: planID=H4 phase=irq edge=%s intid=%u result=%d detail=register-failed\n",
			    kGlinkEdgeConfigs[i].name, kGlinkEdgeConfigs[i].intid, rc);
			continue;
		}
		fEdges[i].irqRegistered = true;
		rc = fProvider->enableInterrupt((int)i);
		if (rc != kIOReturnSuccess) {
			(void)fProvider->unregisterInterrupt((int)i);
			fEdges[i].irqRegistered = false;
			SWEET_LOG_WARN("SWEET GLINK: planID=H4 phase=irq edge=%s intid=%u result=%d detail=enable-failed\n",
			    kGlinkEdgeConfigs[i].name, kGlinkEdgeConfigs[i].intid, rc);
			continue;
		}
		__atomic_store_n(&fEdges[i].irqEnabled, true, __ATOMIC_RELEASE);
	}
}

void
IOQcomGLINK::teardownInterrupts(void)
{
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		__atomic_store_n(&fEdges[i].irqEnabled, false, __ATOMIC_RELEASE);
		if (fEdges[i].irqRegistered && fProvider) {
			(void)fProvider->disableInterrupt((int)i);
			(void)fProvider->unregisterInterrupt((int)i);
			fEdges[i].irqRegistered = false;
		}
	}
}

bool
IOQcomGLINK::smemMatchedHandler(void *ctx, IOQcomSMEM *smem)
{
	IOQcomGLINK *self = (IOQcomGLINK *)ctx;
	if (!self || !smem || !self->fStateLock) return true;

	IOLockLock(self->fStateLock);
	if (self->fStopping) {
		IOLockUnlock(self->fStateLock);
		return false;
	}
	if (!self->fSmem) { smem->retain(); self->fSmem = smem; }
	IOLockUnlock(self->fStateLock);

	self->tryScheduleInitWork();
	return false;
}

bool
IOQcomGLINK::apcsMatchedHandler(void *ctx, IOQcomAPCS *apcs)
{
	IOQcomGLINK *self = (IOQcomGLINK *)ctx;
	if (!self || !apcs || !self->fStateLock) return true;

	IOLockLock(self->fStateLock);
	if (self->fStopping) {
		IOLockUnlock(self->fStateLock);
		return false;
	}
	if (!self->fApcs) { apcs->retain(); self->fApcs = apcs; }
	IOLockUnlock(self->fStateLock);

	self->tryScheduleInitWork();
	return false;
}

void
IOQcomGLINK::tryScheduleInitWork(void)
{
	if (!fStateLock || !fInitCall) return;
	bool shouldSchedule = false;
	IOLockLock(fStateLock);
	if (!fStopping && !fInitScheduled && fSmem != NULL && fApcs != NULL) {
		fInitScheduled = true;
		shouldSchedule = true;
	}
	IOLockUnlock(fStateLock);
	if (shouldSchedule) {
		thread_call_enter(fInitCall);
	}
}

void
IOQcomGLINK::runInitWork(void)
{
	if (!fStateLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	uint32_t smemMask = 0u, rxMask = 0u, irqMask = 0u;
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		EdgeState &e = fEdges[i];
		if (!e.lock) continue;
		IOLockLock(e.lock);
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			(void)initEdgeSmemLocked(i);
			if (e.smemReady) smemMask |= (1u << i);
			if (e.rxFifo) rxMask |= (1u << i);
			if (__atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE)) irqMask |= (1u << i);
		}
		IOLockUnlock(e.lock);
	}

	IOLockLock(fStateLock);
	bool logNow = !fInitLogged && !fStopping;
	if (logNow) fInitLogged = true;
	IOLockUnlock(fStateLock);

	if (logNow) {
		SWEET_LOG_INFO(
		    "SWEET GLINK: planID=H4 phase=ready result=0 mode=%u edges=%u irq=%#x smem=%#x rx=%#x tx-sz=%u rings=0\n",
		    fMode, kIOQcomGlinkEdgeCount, irqMask, smemMask, rxMask, kIOQcomGlinkTxFifoSize);
	}
}

bool
IOQcomGLINK::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!glinkReadU32Prop(provider, "sweet,glink-abi", &abi) || abi != kIOQcomGlinkAbiVersion) {
		SWEET_LOG_ERROR("SWEET GLINK: planID=H4 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* sweetglink=0 disable, 1 read-only SMEM probe, 2 alloc 478+479 + 4 SPIs (0 rings). */
	uint32_t mode = 2u;
	(void)PE_parse_boot_argn("sweetglink", &mode, sizeof(mode));
	fMode = mode;
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET GLINK: planID=H4 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fStateLock = IOLockAlloc();
	fInitCall = thread_call_allocate(&IOQcomGLINK::initWorkTrampoline, (thread_call_param_t)this);
	if (!fStateLock || !fInitCall) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		fEdges[i].lock = IOLockAlloc();
		fEdges[i].irqLock = IOSimpleLockAlloc();
		fEdges[i].rxCall = thread_call_allocate(&IOQcomGLINK::rxWorkTrampoline,
		    (thread_call_param_t)this);
		fEdges[i].deliverCall = thread_call_allocate(&IOQcomGLINK::deliverWorkTrampoline,
		    (thread_call_param_t)this);
		fEdges[i].channels = IONewZero(ChannelState, kIOQcomGlinkMaxChannels);
		fEdges[i].deliverQ = IONewZero(DeliverItem, kIOQcomGlinkMaxDeliverQueue);
		if (!fEdges[i].lock || !fEdges[i].irqLock || !fEdges[i].rxCall ||
		    !fEdges[i].deliverCall || !fEdges[i].channels || !fEdges[i].deliverQ) {
			releaseResources();
			IOService::stop(provider);
			fSuperStarted = false;
			return false;
		}
	}

	if (sSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET GLINK: planID=H4 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	provider->retain();
	fProvider = provider;

	uint32_t irqArg = 1u;
	(void)PE_parse_boot_argn("sweetglinkirq", &irqArg, sizeof(irqArg));
	setupInterrupts(irqArg != 0u);

	IOLockLock(fStateLock);
	fReady = true;
	fSmem = IOQcomSMEM::copyController();
	fApcs = IOQcomAPCS::copyController();
	bool needSmem = (fSmem == NULL);
	bool needApcs = (fApcs == NULL);
	IOLockUnlock(fStateLock);

	if (!sSlot.publish(this)) {
		shutdown();
		SWEET_LOG_WARN("SWEET GLINK: planID=H4 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (needSmem) {
		fSmemNotifier = IOQcomSMEM::watchController(
		    &IOQcomGLINK::smemMatchedHandler, this);
	}
	if (needApcs) {
		fApcsNotifier = IOQcomAPCS::watchController(
		    &IOQcomGLINK::apcsMatchedHandler, this);
	}

	tryScheduleInitWork();

	setProperty("SweetGlinkABI", (unsigned long long)kIOQcomGlinkAbiVersion, 32);
	setProperty("SweetGlinkEdges", (unsigned long long)kIOQcomGlinkEdgeCount, 32);
	registerService();
	return true;
}

IOReturn
IOQcomGLINK::copyEdgeSnapshot(uint32_t edgeIdx, IOQcomGlinkEdgeSnapshot *out)
{
	if (edgeIdx >= kIOQcomGlinkEdgeCount || !out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	EdgeState &e = fEdges[edgeIdx];
	if (!e.lock) return kIOReturnNotReady;

	const IOQcomGlinkEdgeConfig &cfg = kGlinkEdgeConfigs[edgeIdx];
	IOLockLock(e.lock);
	out->irqEnabled         = __atomic_load_n(&e.irqEnabled, __ATOMIC_ACQUIRE);
	out->smemReady          = e.smemReady;
	out->rxBound            = (e.rxFifo != NULL);
	out->versionAgreed      = e.versionAgreed;
	out->inReset            = e.inReset;
	out->remotePid          = cfg.remotePid;
	out->apcsBit            = cfg.apcsBit;
	out->intid              = cfg.intid;
	out->negotiatedFeatures = e.features;
	out->txFifoLen          = e.txFifoLen;
	out->rxFifoLen          = e.rxFifoLen;
	out->rxIrqs             = __atomic_load_n(&e.rxIrqs, __ATOMIC_RELAXED);
	out->txRings            = __atomic_load_n(&e.txRings, __ATOMIC_RELAXED);
	out->rxPackets          = e.rxPackets;
	out->txPackets          = e.txPackets;
	out->rxFragments        = e.rxFragments;
	out->txFragments        = e.txFragments;
	out->rxErrors           = e.rxErrors;
	uint32_t openCh = 0u;
	for (uint32_t i = 0u; e.channels && i < kIOQcomGlinkMaxChannels; ++i) {
		if (e.channels[i].used && e.channels[i].localOpenAcked && e.channels[i].remoteOpen) {
			openCh++;
		}
	}
	out->openChannels = openCh;
	IOLockUnlock(e.lock);
	return kIOReturnSuccess;
}

void
IOQcomGLINK::shutdown(void)
{
	sSlot.unpublish(this);
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	if (fStateLock) {
		IOLockLock(fStateLock);
		fReady = false;
		IOLockUnlock(fStateLock);
	}
	teardownInterrupts();
	if (fSmemNotifier) { fSmemNotifier->remove(); fSmemNotifier = NULL; }
	if (fApcsNotifier) { fApcsNotifier->remove(); fApcsNotifier = NULL; }
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		wakeEdgeWaiters(i);
		if (fEdges[i].rxCall) thread_call_cancel_wait(fEdges[i].rxCall);
		if (fEdges[i].deliverCall) thread_call_cancel_wait(fEdges[i].deliverCall);
	}
	if (fInitCall) thread_call_cancel_wait(fInitCall);
}

void
IOQcomGLINK::releaseResources(void)
{
	teardownInterrupts();
	if (fSmemNotifier) { fSmemNotifier->remove(); fSmemNotifier = NULL; }
	if (fApcsNotifier) { fApcsNotifier->remove(); fApcsNotifier = NULL; }
	if (fInitCall) {
		thread_call_cancel_wait(fInitCall);
		thread_call_free(fInitCall);
		fInitCall = NULL;
	}
	for (uint32_t i = 0u; i < kIOQcomGlinkEdgeCount; ++i) {
		if (fEdges[i].rxCall) {
			thread_call_cancel_wait(fEdges[i].rxCall);
			thread_call_free(fEdges[i].rxCall);
			fEdges[i].rxCall = NULL;
		}
		if (fEdges[i].deliverCall) {
			thread_call_cancel_wait(fEdges[i].deliverCall);
			thread_call_free(fEdges[i].deliverCall);
			fEdges[i].deliverCall = NULL;
		}
		if (fEdges[i].lock) {
			IOLockLock(fEdges[i].lock);
			clearDeliverQueueLocked(i);
			if (fEdges[i].deliverQ) {
				IODelete(fEdges[i].deliverQ, DeliverItem, kIOQcomGlinkMaxDeliverQueue);
			}
			if (fEdges[i].channels) {
				for (uint32_t c = 0u; c < kIOQcomGlinkMaxChannels; ++c) {
					if (fEdges[i].channels[c].used) {
						freeChannelIntentsLocked(&fEdges[i].channels[c]);
					}
				}
				IODelete(fEdges[i].channels, ChannelState, kIOQcomGlinkMaxChannels);
			}
			IOLockUnlock(fEdges[i].lock);
			IOLockFree(fEdges[i].lock);
			fEdges[i].lock = NULL;
		} else {
			if (fEdges[i].deliverQ) {
				IODelete(fEdges[i].deliverQ, DeliverItem, kIOQcomGlinkMaxDeliverQueue);
			}
			if (fEdges[i].channels) {
				IODelete(fEdges[i].channels, ChannelState, kIOQcomGlinkMaxChannels);
			}
		}
		if (fEdges[i].irqLock) {
			IOSimpleLockFree(fEdges[i].irqLock);
			fEdges[i].irqLock = NULL;
		}
	}
	if (fSmem) { fSmem->release(); fSmem = NULL; }
	if (fApcs) { fApcs->release(); fApcs = NULL; }
	if (fProvider) { fProvider->release(); fProvider = NULL; }
	if (fStateLock) { IOLockFree(fStateLock); fStateLock = NULL; }
}

bool
IOQcomGLINK::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomGLINK::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomGLINK::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
