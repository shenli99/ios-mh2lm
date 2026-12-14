/*
 * Qualcomm SM8150 V2 Adreno 640 (0x06040001) CP/SQE, PM4 Ringbuffer & 2D Blit Codec (G2).
 */
#include "IOQcomAdrenoCp.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <string.h>

namespace {

/* Verbatim a630_protected_regs[] used by SM8150 A640 (adreno_a6xx.c:458-492,545-570).
 * Format: (start & 0x3FFFF) | (((end - start) & 0x1FFF) << 18) | (noaccess << 31). */
static const uint32_t kA640ProtectTable[kA6xxCpProtectRegCount] = {
	0x13FC0000u, /* [0]  0x00000..0x004ff noacc=0 */
	0x00140501u, /* [1]  0x00501..0x00506 noacc=0 */
	0x0BD0050Bu, /* [2]  0x0050b..0x007ff noacc=0 */
	0x8000050Eu, /* [3]  0x0050e..0x0050e noacc=1 */
	0x80000510u, /* [4]  0x00510..0x00510 noacc=1 */
	0x80000534u, /* [5]  0x00534..0x00534 noacc=1 */
	0x82080800u, /* [6]  0x00800..0x00882 noacc=1 */
	0x802008A0u, /* [7]  0x008a0..0x008a8 noacc=1 */
	0x809008ABu, /* [8]  0x008ab..0x008cf noacc=1 */
	0x02F008D0u, /* [9]  0x008d0..0x0098c noacc=0 */
	0x81340900u, /* [10] 0x00900..0x0094d noacc=1 */
	0x89C8098Du, /* [11] 0x0098d..0x00bff noacc=1 */
	0x80040E00u, /* [12] 0x00e00..0x00e01 noacc=1 */
	0x80300E03u, /* [13] 0x00e03..0x00e0f noacc=1 */
	0x830C3C00u, /* [14] 0x03c00..0x03cc3 noacc=1 */
	0x7FFC3CC4u, /* [15] 0x03cc4..0x05cc3 noacc=0 */
	0x873C8630u, /* [16] 0x08630..0x087ff noacc=1 */
	0x80008E00u, /* [17] 0x08e00..0x08e00 noacc=1 */
	0x80008E08u, /* [18] 0x08e08..0x08e08 noacc=1 */
	0x807C8E50u, /* [19] 0x08e50..0x08e6f noacc=1 */
	0x876C9624u, /* [20] 0x09624..0x097ff noacc=1 */
	0x80049E70u, /* [21] 0x09e70..0x09e71 noacc=1 */
	0x861C9E78u, /* [22] 0x09e78..0x09fff noacc=1 */
	0x873CA630u, /* [23] 0x0a630..0x0a7ff noacc=1 */
	0x8000AE02u, /* [24] 0x0ae02..0x0ae02 noacc=1 */
	0x8CBCAE50u, /* [25] 0x0ae50..0x0b17f noacc=1 */
	0x8000B604u, /* [26] 0x0b604..0x0b604 noacc=1 */
	0x8004BE02u, /* [27] 0x0be02..0x0be03 noacc=1 */
	0xDF7CBE20u, /* [28] 0x0be20..0x0d5ff noacc=1 */
	0xAFFCF000u, /* [29] 0x0f000..0x0fbff noacc=1 */
	0x7FFCFC00u, /* [30] 0x0fc00..0x11bff noacc=0 */
	0x80011C00u, /* [31] 0x11c00..0x11c00 noacc=1 */
};

static const uint32_t kA640AddrModeTable[12] = {
	kA6xxCpAddrModeCntl,
	kA6xxVscAddrModeCntl,
	kA6xxGrasAddrModeCntl,
	kA6xxRbAddrModeCntl,
	kA6xxPcAddrModeCntl,
	kA6xxHlsqAddrModeCntl,
	kA6xxVfdAddrModeCntl,
	kA6xxVpcAddrModeCntl,
	kA6xxUcheAddrModeCntl,
	kA6xxSpAddrModeCntl,
	kA6xxTpl1AddrModeCntl,
	kA6xxRbbmSecvidTsbAddrModeCntl,
};

} /* namespace */

const uint32_t *
ioQcomA640ProtectedRegs(uint32_t *countOut)
{
	if (countOut) *countOut = kA6xxCpProtectRegCount;
	return kA640ProtectTable;
}

const uint32_t *
ioQcomA640AddrModeRegs(uint32_t *countOut)
{
	if (countOut) *countOut = (uint32_t)(sizeof(kA640AddrModeTable) / sizeof(kA640AddrModeTable[0]));
	return kA640AddrModeTable;
}

void
IOQcomPm4Ring::init(uint32_t *buf, uint32_t capDwords)
{
	words = buf;
	capacityDwords = capDwords;
	wptr = 0u;
	if (words && capacityDwords > 0u) {
		memset(words, 0, (size_t)capacityDwords * sizeof(uint32_t));
	}
}

void
IOQcomPm4Ring::emit(uint32_t w)
{
	if (!words || capacityDwords == 0u) return;
	words[wptr] = w;
	wptr = (wptr + 1u) % capacityDwords;
}

void
IOQcomPm4Ring::emitPkt7(uint32_t opcode, uint32_t cnt)
{
	emit(ioQcomPm4Pkt7(opcode, cnt));
}

void
IOQcomPm4Ring::emitPkt4(uint32_t reg, uint32_t cnt)
{
	emit(ioQcomPm4Pkt4(reg, cnt));
}

void
IOQcomPm4Ring::emitCpMeInit(void)
{
	/* Standard 8-word A6xx CP_ME_INIT (no IFPC pwrup_reglist needed in G2 active window). */
	emitPkt7(kPm4CpMeInit, 8u);
	emit(0x0000002Fu); /* BIT(0)|BIT(1)|BIT(2)|BIT(3)|BIT(5) */
	emit(0x00000003u); /* MAX_CONTEXT */
	emit(0x20000000u); /* ERROR_DETECTION_CONTROL */
	emit(0x00000000u);
	emit(0x00000000u);
	emit(0x00000000u);
	emit(0x00000000u);
	emit(0x00000000u);
}

void
IOQcomPm4Ring::emitSetSecureMode(bool secure)
{
	emitPkt7(kPm4CpSetSecureMode, 1u);
	emit(secure ? 1u : 0u);
}

void
IOQcomPm4Ring::emitMemWrite32(uint64_t gpuIova, uint32_t val)
{
	emitPkt7(kPm4CpMemWrite, 3u);
	emit((uint32_t)(gpuIova & 0xFFFFFFFFULL));
	emit((uint32_t)(gpuIova >> 32));
	emit(val);
}

void
IOQcomPm4Ring::emitWaitMemWrites(void)
{
	emitPkt7(kPm4CpWaitMemWrites, 0u);
}

void
IOQcomPm4Ring::emitWaitForIdle(void)
{
	emitPkt7(kPm4CpWaitForIdle, 0u);
}

void
IOQcomPm4Ring::emitEventWriteTs(uint32_t eventId, bool irq, uint64_t tsIova, uint32_t tsVal)
{
	emitPkt7(kPm4CpEventWrite, 4u);
	emit((eventId & 0x7FFFFFFFu) | (irq ? kPm4EventIrqBit : 0u));
	emit((uint32_t)(tsIova & 0xFFFFFFFFULL));
	emit((uint32_t)(tsIova >> 32));
	emit(tsVal);
}

void
IOQcomPm4Ring::emitWhereAmI(uint64_t rptrIova)
{
	emitPkt7(kPm4CpWhereAmI, 2u);
	emit((uint32_t)(rptrIova & 0xFFFFFFFFULL));
	emit((uint32_t)(rptrIova >> 32));
}

void
IOQcomPm4Ring::emitBlit2dSolidFillBgra8(uint64_t dstIova, uint32_t width, uint32_t height,
    uint32_t pitchBytes, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
    uint64_t ccuTsIova, uint64_t fenceTsIova, uint32_t fenceVal)
{
	if (width == 0u || height == 0u || (pitchBytes & 63u) != 0u) return;

	/* Verbatim minimal A6xx 2D Solid Fill (hakios.adreno.c:2868-2928, a6xx.hpp:4337-4427). */
	emitPkt7(kPm4CpSetMarker, 1u);
	emit(kPm4MarkerBlit2d);

	emitPkt4(kA6xxRbCcuCntl, 1u);
	emit(0x10000004u); /* sysmem CCU, concurrent resolve */

	emitPkt4(kA6xxGras2dDstTl, 2u);
	emit(0u); /* TL = (0, 0) */
	emit(((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16));

	emitPkt4(kA6xxRb2dSrcSolidC0, 4u);
	emit((uint32_t)r);
	emit((uint32_t)g);
	emit((uint32_t)b);
	emit((uint32_t)a);

	/* SOLID_COLOR(1<<7) | FMT6_8_8_8_8_UNORM(0x30<<8) | MASK(0xF<<20) | R2D_UNORM8(0x10<<24) */
	const uint32_t blitCntl = 0x10F03080u;
	emitPkt4(kA6xxRb2dBlitCntl, 2u);
	emit(blitCntl);
	emit(0x00000000u); /* RB_2D_PIXEL_CNTL */

	emitPkt4(kA6xxGras2dBlitCntl, 1u);
	emit(blitCntl);

	emitPkt4(kA6xxSp2dDstFormat, 1u);
	emit(0x0000F181u); /* NORM(1) | FMT(0x30<<3) | MASK(0xF<<12) */

	emitPkt4(kA6xxRb2dDstInfo, 4u);
	emit(0x00000430u); /* FMT(0x30) | TILE6_LINEAR(0) | SWAP_WXYZ(1<<10 = BGRA8888) */
	emit((uint32_t)(dstIova & 0xFFFFFFFFULL));
	emit((uint32_t)(dstIova >> 32));
	emit(pitchBytes >> 6);

	emitPkt4(kA6xxRb2dDstFlagsLo, 3u);
	emit(0u);
	emit(0u);
	emit(0u);

	emitWaitForIdle();

	emitPkt7(kPm4CpBlit, 1u);
	emit(kPm4BlitOpScale);

	/* Flush Color CCU + UCHE to RAM, then fire CACHE_FLUSH_TS IRQ. */
	emitEventWriteTs(kPm4EventPcCcuFlushColorTs, false, ccuTsIova, 0x0C0C0C0Cu);
	emitWaitMemWrites();
	emitEventWriteTs(kPm4EventCacheFlushTs, true, fenceTsIova, fenceVal);
	emitWaitForIdle();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
