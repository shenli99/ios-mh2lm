/*
 * Pure-logic Qualcomm SM8150 GENI SE FIFO I2C register & word-packing helpers.
 *
 * Verbatim register layout from vendor qcom-geni-se.h / i2c-qcom-geni.c.
 * Zero IOKit/XNU headers so host ASan+UBSan and mutation tests include directly.
 */
#ifndef IOQCOM_GENI_I2C_FIFO_H
#define IOQCOM_GENI_I2C_FIFO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

enum : uint32_t {
	/* GENI SE common init & clock registers (qcom-geni-se.h) */
	kGeniForceDefaultRegOff   = 0x0020u,
	kGeniOutputCtrlOff        = 0x0024u,
	kGeniCgcCtrlOff           = 0x0028u,
	kGeniSerMClkCfgOff        = 0x0048u,
	kGeniClkSelOff            = 0x007cu,
	kGeniByteGranOff          = 0x0254u,
	kGeniTxPackingCfg0Off     = 0x0260u,
	kGeniTxPackingCfg1Off     = 0x0264u,
	kGeniI2cTxTransLenOff     = 0x026cu,
	kGeniI2cRxTransLenOff     = 0x0270u,
	kGeniI2cSclCountersOff    = 0x0278u,
	kGeniRxPackingCfg0Off     = 0x0284u,
	kGeniRxPackingCfg1Off     = 0x0288u,
	kGeniMCmd0Off             = 0x0600u,
	kGeniMCmdCtrlRegOff       = 0x0604u,
	kGeniMIrqStatusOff        = 0x0610u,
	kGeniTxFifo0Off           = 0x0700u,
	kGeniRxFifo0Off           = 0x0780u,
	kGeniRxFifoStatusOff      = 0x0804u,
	kGeniTxWatermarkRegOff    = 0x080cu,
	kGeniRxWatermarkRegOff    = 0x0810u,
	kGeniRxRfrWatermarkRegOff = 0x0814u,
	kGeniHwParam0Off          = 0x0e24u,
	kGeniDmaGeneralCfgOff     = 0x0e30u,

	/* Init field masks */
	kGeniForceDefaultBit      = (1u << 0),
	kGeniDefaultOutputCtrl    = 0x7fu,
	kGeniDefaultCgcEn         = 0x7fu,
	kGeniDmaGenCfgDefault     = 0x0fu, /* RX|TX|AHB_SLV|AHB_SEC_SLV CGC */
	kGeniSeIrqEnFifo          = 0x0fu, /* DMA_RX|DMA_TX|GENI_M|GENI_S */

	/* 8-bit x 4 words MSB-to-LSB FIFO packing (se_get_packing_config(8,4,true)) */
	kGeniPack8x4Cfg0          = 0x0007f8feu,
	kGeniPack8x4Cfg1          = 0x000ffefeu,

	/* M_CMD0 opcodes & params (i2c-qcom-geni.c) */
	kGeniI2cMCmdWrite         = 0x1u,
	kGeniI2cMCmdRead          = 0x2u,
	kGeniI2cMParamStretch     = (1u << 2),
	kGeniI2cMParamAddrShift   = 9u,
	kGeniMCmdOpcodeShift      = 27u,
	kGeniMCmdParamsMask       = 0x07ffffffu,

	/* M_CMD_CTRL_REG bits */
	kGeniMCmdAbort            = (1u << 1),
	kGeniMCmdCancel           = (1u << 2),

	/* M_IRQ_STATUS / M_IRQ_EN bits */
	kGeniMIrqCmdDone          = (1u << 0),
	kGeniMIrqCmdOverrun       = (1u << 1),
	kGeniMIrqIllegalCmd       = (1u << 2),
	kGeniMIrqCmdFailure       = (1u << 3),
	kGeniMIrqCmdCancel        = (1u << 4),
	kGeniMIrqCmdAbort         = (1u << 5),
	kGeniMIrqGp0              = (1u << 9),
	kGeniMIrqGp1Nack          = (1u << 10),
	kGeniMIrqGp3Proto         = (1u << 12),
	kGeniMIrqGp4Arb           = (1u << 13),
	kGeniMIrqRxFifoWm         = (1u << 26),
	kGeniMIrqRxFifoLast       = (1u << 27),
	kGeniMIrqTxFifoWm         = (1u << 30),

	kGeniMIrqCommonMask       = 0x0fc0007eu, /* bits 1..6 + 22..27? No: verbatim below */
	kGeniMIrqI2cFifoMask      = kGeniMIrqCmdDone | kGeniMIrqCmdOverrun |
	                            kGeniMIrqIllegalCmd | kGeniMIrqCmdFailure |
	                            kGeniMIrqCmdCancel | kGeniMIrqCmdAbort |
	                            (0x3fu << 9) |
	                            kGeniMIrqRxFifoWm | kGeniMIrqRxFifoLast |
	                            kGeniMIrqTxFifoWm,

	kGeniMIrqErrAnyMask       = kGeniMIrqCmdFailure | kGeniMIrqCmdCancel |
	                            kGeniMIrqCmdAbort | kGeniMIrqCmdOverrun |
	                            kGeniMIrqIllegalCmd,

	kGeniRxFifoWcMask         = 0x01ffffffu,
	kGeniTxFifoDepthMask      = 0x003f0000u,
	kGeniTxFifoDepthShift     = 16u,
};

enum IOQcomGeniFifoErrKind : uint32_t {
	kGeniFifoErrNone  = 0u,
	kGeniFifoErrNack  = 1u,
	kGeniFifoErrProto = 2u,
	kGeniFifoErrArb   = 3u,
	kGeniFifoErrOther = 4u,
};

static inline uint32_t
ioQcomGeniEncodeSerClkCfg(uint8_t clkDiv)
{
	return ((uint32_t)clkDiv << 4) | 1u;
}

static inline uint32_t
ioQcomGeniEncodeSclCounters(uint8_t tHigh, uint8_t tLow, uint8_t tCycle)
{
	return ((uint32_t)tHigh << 20) | ((uint32_t)tLow << 10) | (uint32_t)tCycle;
}

static inline uint32_t
ioQcomGeniEncodeI2cMCmd0(uint32_t opcode, uint8_t addr7, bool stretch)
{
	uint32_t params = (((uint32_t)(addr7 & 0x7fu)) << kGeniI2cMParamAddrShift);
	if (stretch) params |= kGeniI2cMParamStretch;
	return ((opcode & 0x1fu) << kGeniMCmdOpcodeShift) | (params & kGeniMCmdParamsMask);
}

/* Pack up to 4 bytes at buf[pos..len) into one little-endian 32-bit GENI TX FIFO word. */
static inline uint32_t
ioQcomGeniPackTxWord(const uint8_t *buf, uint32_t len, uint32_t *posInOut)
{
	if (!buf || !posInOut) return 0u;
	uint32_t word = 0u;
	uint32_t pos = *posInOut;
	for (uint32_t p = 0u; p < 4u && pos < len; ++p, ++pos) {
		word |= ((uint32_t)buf[pos] << (p * 8u));
	}
	*posInOut = pos;
	return word;
}

/* Unpack one 32-bit GENI RX FIFO word into buf[pos..len). */
static inline void
ioQcomGeniUnpackRxWord(uint32_t word, uint8_t *buf, uint32_t len, uint32_t *posInOut)
{
	if (!buf || !posInOut) return;
	uint32_t pos = *posInOut;
	for (uint32_t p = 0u; p < 4u && pos < len; ++p, ++pos) {
		buf[pos] = (uint8_t)((word >> (p * 8u)) & 0xffu);
	}
	*posInOut = pos;
}

/* Decode M_IRQ_STATUS error bits into a deterministic error kind. */
static inline uint32_t
ioQcomGeniClassifyFifoIrqErr(uint32_t mStat)
{
	if ((mStat & kGeniMIrqErrAnyMask) == 0u) return kGeniFifoErrNone;
	if (mStat & kGeniMIrqGp1Nack) return kGeniFifoErrNack;
	if (mStat & kGeniMIrqGp3Proto) return kGeniFifoErrProto;
	if (mStat & kGeniMIrqGp4Arb) return kGeniFifoErrArb;
	return kGeniFifoErrOther;
}

/* Compute TX FIFO depth from SE_HW_PARAM_0 (default 16 words if 0). */
static inline uint32_t
ioQcomGeniDecodeTxFifoDepth(uint32_t hwParam0)
{
	uint32_t d = (hwParam0 & kGeniTxFifoDepthMask) >> kGeniTxFifoDepthShift;
	return (d >= 2u) ? d : 16u;
}

#endif /* IOQCOM_GENI_I2C_FIFO_H */
