/*
 * Qualcomm SM8150 V2 Adreno 640 (0x06040001) CP/SQE, PM4 Ringbuffer & 2D Blit Codec (G2).
 *
 * Pure, host-testable definitions and PM4 builders (zero hardware access).
 * All GPU register offsets are 32-bit dwords relative to 0x02c00000 (byte = dword << 2),
 * verbatim from ref/android_kernel_lge_sm8150 (adreno_a6xx.c, a6xx_reg.h, adreno_pm4types.h)
 * and ref/hakios-xnu-kernel (hakios.adreno.c, a6xx.hpp).
 */
#ifndef IOQCOM_ADRENO_CP_H
#define IOQCOM_ADRENO_CP_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

enum : uint32_t {
	/* ---- RBBM / Core control dword offsets (from 0x02c00000) ---- */
	kA6xxRbbmGbifClientQosCntl         = 0x0011u,
	kA6xxRbbmInterfaceHangIntCntl      = 0x001Fu,
	kA6xxRbbmIntClearCmd               = 0x0037u,
	kA6xxRbbmInt0Mask                  = 0x0038u,
	kA6xxRbbmClockCntl                 = 0x00AEu,
	kA6xxRbbmPerfctrCntl               = 0x0500u,
	kA6xxRbbmPerfctrGpuBusyMasked      = 0x050Bu,
	kA6xxRbbmSecvidTrustCntl           = 0xF400u,
	kA6xxRbbmSecvidTsbTrustedBaseLo    = 0xF800u,
	kA6xxRbbmSecvidTsbTrustedBaseHi    = 0xF801u,
	kA6xxRbbmSecvidTsbTrustedSize      = 0xF802u,
	kA6xxRbbmSecvidTsbCntl             = 0xF803u,
	kA6xxRbbmSecvidTsbAddrModeCntl     = 0xF810u,

	/* ---- CP Ringbuffer, SQE & Protect dword offsets ---- */
	kA6xxCpRbBase                      = 0x0800u,
	kA6xxCpRbBaseHi                    = 0x0801u,
	kA6xxCpRbCntl                      = 0x0802u,
	kA6xxCpRbRptrAddrLo                = 0x0804u,
	kA6xxCpRbRptrAddrHi                = 0x0805u,
	kA6xxCpRbRptr                      = 0x0806u,
	kA6xxCpRbWptr                      = 0x0807u,
	kA6xxCpSqeCntl                     = 0x0808u,
	kA6xxCpHwFault                     = 0x0821u,
	kA6xxCpInterruptStatus             = 0x0823u,
	kA6xxCpProtectStatus               = 0x0824u,
	kA6xxCpSqeInstrBaseLo              = 0x0830u,
	kA6xxCpSqeInstrBaseHi              = 0x0831u,
	kA6xxCpAddrModeCntl                = 0x0842u,
	kA6xxCpProtectCntl                 = 0x084Fu,
	kA6xxCpProtectRegBase              = 0x0850u,
	kA6xxCpProtectRegCount             = 32u,
	kA6xxCpRoqThresholds1              = 0x08C1u,
	kA6xxCpRoqThresholds2              = 0x08C2u,
	kA6xxCpMemPoolSize                 = 0x08C3u,
	kA6xxCpAhbCntl                     = 0x098Du,

	/* ---- 64-bit addressing mode controls (write 1 to all 12) ---- */
	kA6xxVscAddrModeCntl               = 0x0C01u,
	kA6xxUcheAddrModeCntl              = 0x0E00u,
	kA6xxGrasAddrModeCntl              = 0x8601u,
	kA6xxRbAddrModeCntl                = 0x8E05u,
	kA6xxVpcAddrModeCntl               = 0x9601u,
	kA6xxPcAddrModeCntl                = 0x9E01u,
	kA6xxVfdAddrModeCntl               = 0xA601u,
	kA6xxSpAddrModeCntl                = 0xAE01u,
	kA6xxTpl1AddrModeCntl              = 0xB601u,
	kA6xxHlsqAddrModeCntl              = 0xBE05u,

	/* ---- UCHE, UBWC, PC & GBIF dword offsets ---- */
	kA6xxUcheModeCntl                  = 0x0E01u,
	kA6xxUcheWriteRangeMaxLo           = 0x0E05u,
	kA6xxUcheWriteRangeMaxHi           = 0x0E06u,
	kA6xxUcheWriteThruBaseLo           = 0x0E07u,
	kA6xxUcheWriteThruBaseHi           = 0x0E08u,
	kA6xxUcheTrapBaseLo                = 0x0E09u,
	kA6xxUcheTrapBaseHi                = 0x0E0Au,
	kA6xxUcheGmemRangeMinLo            = 0x0E0Bu,
	kA6xxUcheGmemRangeMinHi            = 0x0E0Cu,
	kA6xxUcheGmemRangeMaxLo            = 0x0E0Du,
	kA6xxUcheGmemRangeMaxHi            = 0x0E0Eu,
	kA6xxUcheCacheWays                 = 0x0E17u,
	kA6xxUcheFilterCntl                = 0x0E18u,
	kA6xxUcheClientPf                  = 0x0E19u,
	kA6xxGbifQsbSide0                  = 0x3C03u,
	kA6xxGbifQsbSide1                  = 0x3C04u,
	kA6xxGbifQsbSide2                  = 0x3C05u,
	kA6xxGbifQsbSide3                  = 0x3C06u,
	kA6xxRbCcuCntl                     = 0x8E07u,
	kA6xxRbNcModeCntl                  = 0x8E08u,
	kA6xxPcDbgEcoCntl                  = 0x9E00u,
	kA6xxSpNcModeCntl                  = 0xAE02u,
	kA6xxTpl1NcModeCntl                = 0xB604u,

	/* ---- 2D Hardware Blit dword offsets (written via PKT4) ---- */
	kA6xxGras2dBlitCntl                = 0x8400u,
	kA6xxGras2dDstTl                   = 0x8405u,
	kA6xxGras2dDstBr                   = 0x8406u,
	kA6xxRb2dBlitCntl                  = 0x8C00u,
	kA6xxRb2dPixelCntl                 = 0x8C01u,
	kA6xxRb2dDstInfo                   = 0x8C17u,
	kA6xxRb2dDstLo                     = 0x8C18u,
	kA6xxRb2dDstHi                     = 0x8C19u,
	kA6xxRb2dDstPitch                  = 0x8C1Au,
	kA6xxRb2dDstFlagsLo                = 0x8C20u,
	kA6xxRb2dSrcSolidC0                = 0x8C2Cu,
	kA6xxSp2dDstFormat                 = 0xACC0u,

	/* ---- GMU/AO helper dword offsets for CP/IRQ/fence ---- */
	kA6xxGmuPwrColKeepalive            = 0x1F8C3u,
	kA6xxGmuCxPowerCounterSelect0      = 0x1F841u,
	kA6xxGmuCxPowerCounterSelect1      = 0x1F842u,
	kA6xxGmuAoGpuCxBusyMask            = 0x23B0Eu,
	kA6xxGmuAhbFenceStatus             = 0x23B13u,
	kA6xxGmuAoBusyGpuIgnAhb            = (1u << 23),
	kA6xxGmuAhbFenceWriteDropped0      = (1u << 0),

	/* ---- RBBM_INT_0 bits (a6xx_reg.h:19-42) ---- */
	kA6xxIntCpAhbError                 = (1u << 1),
	kA6xxIntAtbAsyncFifoOverflow       = (1u << 6),
	kA6xxIntRbbmGpcError               = (1u << 7),
	kA6xxIntCpSw                       = (1u << 8),
	kA6xxIntCpHwError                  = (1u << 9),
	kA6xxIntCpIb2                      = (1u << 13),
	kA6xxIntCpIb1                      = (1u << 14),
	kA6xxIntCpRb                       = (1u << 15),
	kA6xxIntCpCacheFlushTs             = (1u << 20),
	kA6xxIntRbbmAtbBusOverflow         = (1u << 22),
	kA6xxIntRbbmHangDetect             = (1u << 23),
	kA6xxIntUcheOobAccess              = (1u << 24),
	kA6xxIntUcheTrapIntr               = (1u << 25),
	kA6xxIntTsbWriteError              = (1u << 28),
	kA6xxIntMaskDefault                = 0x13D0E3C2u,
	kA6xxIntFatalStickyMask            = (kA6xxIntCpAhbError | kA6xxIntRbbmGpcError |
	                                      kA6xxIntCpHwError  | kA6xxIntRbbmHangDetect),

	/* ---- A640 V2 Core Init Constants ---- */
	kA640CpRbSizeBytes                 = 32768u, /* 32 KiB */
	kA640CpRbDwords                    = 8192u,
	kA640CpRbMask                      = 8191u,
	/* RB_NO_UPDATE(1<<27) | BLKSZ(ilog2(4)<<8) | BUFSZ(ilog2(8192/2)) = 0x0800020C */
	kA640CpRbCntlDefault               = 0x0800020Cu,
	kA640CpProtectCntlDefault          = 0x0000000Bu,
	kA640CpRoqThresholds1              = 0x8040362Cu,
	kA640CpRoqThresholds2              = 0x02000140u,
	kA640CpMemPoolSize                 = 0x00000080u,
	kA640PcDbgEcoCntl                  = 0x00200000u,
	kA640GbifQsbSide                   = 0x00071620u,
	kA640UcheGmemBase                  = 0x00100000u,
	kA640UcheGmemMax                   = 0x001FFFFFu,
	/* SM8150 UBWC 3.0, highest-bank-bit=15 (enc=2), min-access-len=32 */
	kA640RbNcModeCntl                  = 0x00000014u,
	kA640Tpl1NcModeCntl                = 0x00000004u,
	kA640SpNcModeCntl                  = 0x00000004u,
	kA640UcheModeCntl                  = 0x00400000u,
	kA640HangIntCntl                   = 0x40CFFFFFu,

	/* ---- PM4 Type-7 Opcodes & Events ---- */
	kPm4CpNop                          = 0x10u,
	kPm4CpWaitMemWrites                = 0x12u,
	kPm4CpWaitForMe                    = 0x13u,
	kPm4CpWaitForIdle                  = 0x26u,
	kPm4CpBlit                         = 0x2Cu,
	kPm4CpMemWrite                     = 0x3Du,
	kPm4CpIndirectBufferPfe            = 0x3Fu,
	kPm4CpEventWrite                   = 0x46u,
	kPm4CpMeInit                       = 0x48u,
	kPm4CpSetProtectedMode             = 0x5Fu,
	kPm4CpWhereAmI                     = 0x62u,
	kPm4CpSetMarker                    = 0x65u,
	kPm4CpSetSecureMode                = 0x66u,

	kPm4EventCacheFlushTs              = 4u,
	kPm4EventPcCcuFlushColorTs         = 29u,
	kPm4EventIrqBit                    = (1u << 31),
	kPm4MarkerBlit2d                   = 0x0Cu,
	kPm4BlitOpScale                    = 0x03u,

	/* ---- G2 gfx3d_user CB0 GPU IOVA layout (above GMEM 0x00100000..0x001FFFFF!) ---- */
	kG2UserVaSqeFw                     = 0x10000000u, /*  64 KiB R|X (a630_sqe.fw sans 4B hdr) */
	kG2UserSizeSqeFw                   = 0x00010000u,
	kG2UserVaRing                      = 0x10100000u, /*  32 KiB R|W (8192 dwords) */
	kG2UserSizeRing                    = 0x00008000u,
	kG2UserVaScratch                   = 0x10200000u, /*   4 KiB R|W (rptr/memwr/ccu/fence) */
	kG2UserSizeScratch                 = 0x00001000u,
	kG2UserVaBlitDst                   = 0x10300000u, /*  16 KiB R|W (64x64 BGRA8888 linear) */
	kG2UserSizeBlitDst                 = 0x00004000u,
	kG2UserDmaBufCount                 = 4u,

	/* Scratch dword indices (byte offset = idx * 4) */
	kG2ScratchIdxRptr                  = 0u,
	kG2ScratchIdxMemWrite              = 1u,
	kG2ScratchIdxCcuTs                 = 2u,
	kG2ScratchIdxFenceTs               = 3u,

	kG2MemWriteMagic1                  = 0x600DC0DEu,
	kG2MemWriteMagicRecover            = 0xCAFEBABEu,
	kG2BlitWidth                       = 64u,
	kG2BlitHeight                      = 64u,
	kG2BlitPitchBytes                  = 256u, /* 64 * 4, multiple of 64B */
	/* BGRA8888: memory word = (A<<24) | (R<<16) | (G<<8) | B -> 0x78123456 */
	kG2BlitColorR                      = 0x12u,
	kG2BlitColorG                      = 0x34u,
	kG2BlitColorB                      = 0x56u,
	kG2BlitColorA                      = 0x78u,
	kG2BlitExpectedPixel               = 0x78123456u,
};

static inline constexpr uint32_t
ioQcomPm4OddParity(uint32_t v)
{
	uint32_t x = v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^
	             (v >> 16) ^ (v >> 20) ^ (v >> 24) ^ (v >> 28);
	return (0x9669u >> (x & 0xFu)) & 1u;
}

static inline constexpr uint32_t
ioQcomPm4Pkt7(uint32_t opcode, uint32_t cnt)
{
	return 0x70000000u |
	       (cnt & 0x3FFFu) |
	       (ioQcomPm4OddParity(cnt) << 15) |
	       ((opcode & 0x7Fu) << 16) |
	       (ioQcomPm4OddParity(opcode) << 23);
}

static inline constexpr uint32_t
ioQcomPm4Pkt4(uint32_t reg, uint32_t cnt)
{
	return 0x40000000u |
	       (cnt & 0x7Fu) |
	       (ioQcomPm4OddParity(cnt) << 7) |
	       ((reg & 0x3FFFFu) << 8) |
	       (ioQcomPm4OddParity(reg) << 27);
}

/* Compile-time verification against KGSL/hakios reference packet headers. */
static_assert(ioQcomPm4Pkt7(kPm4CpMeInit, 8u)          == 0x70C80008u, "CP_ME_INIT hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpSetSecureMode, 1u)   == 0x70E60001u, "CP_SET_SECURE_MODE hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpMemWrite, 3u)        == 0x703D8003u, "CP_MEM_WRITE hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpEventWrite, 4u)      == 0x70460004u, "CP_EVENT_WRITE hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpWaitForIdle, 0u)     == 0x70268000u, "CP_WAIT_FOR_IDLE hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpWaitMemWrites, 0u)   == 0x70928000u, "CP_WAIT_MEM_WRITES hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpWhereAmI, 2u)        == 0x70620002u, "CP_WHERE_AM_I hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpSetMarker, 1u)       == 0x70E50001u, "CP_SET_MARKER hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpBlit, 1u)            == 0x702C0001u, "CP_BLIT hdr mismatch");
static_assert(ioQcomPm4Pkt7(kPm4CpIndirectBufferPfe, 3u) == 0x70BF8003u, "CP_INDIRECT_BUFFER_PFE hdr mismatch");
static_assert(ioQcomPm4Pkt4(kA6xxRbCcuCntl, 1u)        == 0x408E0701u, "PKT4(RB_CCU_CNTL) hdr mismatch");

struct IOQcomPm4Ring {
	uint32_t *words;
	uint32_t  capacityDwords; /* Power of 2 (kA640CpRbDwords = 8192) */
	uint32_t  wptr;

	void init(uint32_t *buf, uint32_t capDwords);
	void emit(uint32_t w);
	void emitPkt7(uint32_t opcode, uint32_t cnt);
	void emitPkt4(uint32_t reg, uint32_t cnt);
	void emitCpMeInit(void);
	void emitSetSecureMode(bool secure);
	void emitMemWrite32(uint64_t gpuIova, uint32_t val);
	void emitWaitMemWrites(void);
	void emitWaitForIdle(void);
	void emitEventWriteTs(uint32_t eventId, bool irq, uint64_t tsIova, uint32_t tsVal);
	void emitWhereAmI(uint64_t rptrIova);
	void emitIndirectBuffer(uint64_t ibIova, uint32_t dwords);
	void emitBlit2dSolidFillBgra8(uint64_t dstIova, uint32_t width, uint32_t height,
	    uint32_t pitchBytes, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
	    uint64_t ccuTsIova, uint64_t fenceTsIova, uint32_t fenceVal);
	void emitBlit2dSolidFillBgra8Ib(uint64_t dstIova, uint32_t width, uint32_t height,
	    uint32_t pitchBytes, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
	    uint64_t ccuTsIova);
};

/* Verbatim 32-entry A640 CP_PROTECT table (adreno_a6xx.c:458-492). */
const uint32_t *ioQcomA640ProtectedRegs(uint32_t *countOut);

/* Pure 64-bit address mode register list (12 registers, write 1 to each). */
const uint32_t *ioQcomA640AddrModeRegs(uint32_t *countOut);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_ADRENO_CP_H */
