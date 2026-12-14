/*
 * Private internal helpers shared across the 5 IOQcomWcn3990 compilation units (W5.5c).
 */
#ifndef IOQCOM_WCN3990_INTERNAL_H
#define IOQCOM_WCN3990_INTERNAL_H

#include "IOQcomWcn3990.h"
#include "IOQcomWpaCrypto.h"
#include "IOQcomSaeCrypto.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <string.h>
#if defined(SWEET_ICNSS_HOST_TEST)
#include <stdlib.h>
#else
#include <kern/locks.h>
#include <pexpert/pexpert.h>
#include "../../../bsd/dev/sweet_wifi_bridge.h"
extern "C" void read_random(void *buffer, unsigned int numBytes);
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

/* W5.5a: RAII heap scratch guard so cold control-plane paths never place >=256B buffers on stack. */
struct WcnHeapBuf {
	uint8_t *ptr;
	size_t   len;

	explicit WcnHeapBuf(size_t n) : ptr(NULL), len(n)
	{
		if (n > 0u) {
#if defined(SWEET_ICNSS_HOST_TEST)
			ptr = (uint8_t *)malloc(n);
#else
			ptr = (uint8_t *)IOMalloc(n);
#endif
		}
	}
	~WcnHeapBuf(void)
	{
		if (ptr) {
#if defined(SWEET_ICNSS_HOST_TEST)
			free(ptr);
#else
			IOFree(ptr, len);
#endif
			ptr = NULL;
		}
	}
	WcnHeapBuf(const WcnHeapBuf &) = delete;
	WcnHeapBuf &operator=(const WcnHeapBuf &) = delete;
};

static const uint16_t kDefaultScanFreqsMhz[kWcnScanChanCount] = {
	/* 2.4 GHz channels 1..13 */
	2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u,
	2447u, 2452u, 2457u, 2462u, 2467u, 2472u,
	/* 5 GHz channels 36,40,44,48,52,56,60,64,149,153,157,161,165 */
	5180u, 5200u, 5220u, 5240u, 5260u, 5280u, 5300u, 5320u,
	5745u, 5765u, 5785u, 5805u, 5825u,
};

static inline uint64_t
wcnLe64(const uint8_t *p)
{
	return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
	       ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
	       ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
	       ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static inline uint16_t
wcnBe16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void
wcnPutBe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)((v >> 8) & 0xffu);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline uint32_t
wcnRoundUp4(uint32_t n)
{
	return (n + 3u) & ~3u;
}

static inline uint16_t
wcnLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
wcnLe32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
wcnPutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
wcnPutLe32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void
wcnPutLe64(uint8_t *p, uint64_t v)
{
	wcnPutLe32(p + 0u, (uint32_t)(v & 0xffffffffULL));
	wcnPutLe32(p + 4u, (uint32_t)(v >> 32));
}

static inline void
wcnPutTlvHdr(uint8_t *p, uint16_t tag, uint16_t len)
{
	/* WMI-TLV wire order (wmi-tlv.h:1578): __le16 len; __le16 tag; */
	wcnPutLe16(p + 0u, len);
	wcnPutLe16(p + 2u, tag);
}

static inline uint32_t
wcnCeBase(uint32_t ceId)
{
	return kIOQcomWcn3990Ce0Base + ceId * kIOQcomWcn3990CeStride;
}

static inline void
wcnDmaWriteBarrier(void)
{
#if defined(__aarch64__) && !defined(SWEET_ICNSS_HOST_TEST)
	__asm__ volatile("dsb st" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void
wcnDmaReadBarrier(void)
{
#if defined(__aarch64__) && !defined(SWEET_ICNSS_HOST_TEST)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

static inline uint64_t
wcnNowMs(void)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	uint64_t abstime = 0ULL, ns = 0ULL;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns / 1000000ULL;
#else
	return 0ULL;
#endif
}

#if !defined(SWEET_ICNSS_HOST_TEST)
void wcnBridgeRxData(void *ctx, const uint8_t *eth, uint32_t len);
void wcnBridgeLinkEvent(void *ctx, WcnLinkEventType ev, int32_t st);
#endif

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* IOQCOM_WCN3990_INTERNAL_H */
