/*
 * Qualcomm SM8150 GSI / GPI DMA TRE & Event Ring engine and channel FSM (G1).
 *
 * Pure software implementation (zero MMIO writes) transcribed verbatim from
 * vendor SM8150 include/linux/msm_gpi.h & drivers/dma/qcom/gpi.c:
 *   - 16-byte TRE encoders: DMA Buffer (0x10), DMA Immediate (0x11),
 *     I2C Config0 (0x22), I2C Go (0x20, including STOP_ONLY).
 *   - 16-byte Event Ring Element (ERE) decoder: XFER_COMPLETE (0x22),
 *     IMMEDIATE_DATA (0x30), QUP_NOTIF (0x31), STALE (0xFF).
 *   - Power-of-2 ring buffers with GSI alignment & 1-slot full sentinel,
 *     atomic multi-TRE batch enqueue, wrap-around doorbell IOVA tracking,
 *     and validated RP completion advance.
 *   - Channel state machine (NOT_ALLOCATED / ALLOCATED / STARTED /
 *     STOP_IN_PROC / STOPPED / ERROR) with strict illegal-transition refusal.
 */
#ifndef IOQCOM_GPI_RING_H
#define IOQCOM_GPI_RING_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOReturn.h>

enum : uint32_t {
	kIOQcomGpiElemBytes   = 16u,
	kIOQcomGpiMinRingLen  = 8u,
	kIOQcomGpiMaxRingLen  = 1024u,
	kIOQcomGpiMaxDmaLen   = 0x00ffffffu,
	kIOQcomGpiMaxImmBytes = 8u,
};

/* TRE major[23:20] | minor[19:16] encodings (msm_gpi.h). */
enum : uint32_t {
	kIOQcomGpiTreDmaBuffer    = (0x1u << 20) | (0x0u << 16),
	kIOQcomGpiTreDmaImmediate = (0x1u << 20) | (0x1u << 16),
	kIOQcomGpiTreI2cGo        = (0x2u << 20) | (0x0u << 16),
	kIOQcomGpiTreI2cConfig0   = (0x2u << 20) | (0x2u << 16),
};

/* I2C GO opcodes (i2c-msm-geni.c / msm_gpi.h). */
enum IOQcomGpiI2cOpcode : uint8_t {
	kIOQcomGpiI2cOpWrite         = 1u,
	kIOQcomGpiI2cOpRead          = 2u,
	kIOQcomGpiI2cOpWriteThenRead = 3u,
	kIOQcomGpiI2cOpReadThenWrite = 4u,
	kIOQcomGpiI2cOpBusClear      = 6u,
	kIOQcomGpiI2cOpStopOnly      = 7u,
};

/* Event types (gpi.c enum GPI_EV_TYPE). */
enum IOQcomGpiEvType : uint8_t {
	kIOQcomGpiEvXferComplete  = 0x22u,
	kIOQcomGpiEvImmediateData = 0x30u,
	kIOQcomGpiEvQupNotif      = 0x31u,
	kIOQcomGpiEvStale         = 0xffu,
};

/* Channel states (gpi.c enum gpi_ch_state). */
enum IOQcomGpiChState : uint32_t {
	kIOQcomGpiChNotAllocated = 0x0u,
	kIOQcomGpiChAllocated    = 0x1u,
	kIOQcomGpiChStarted      = 0x2u,
	kIOQcomGpiChStopped      = 0x3u,
	kIOQcomGpiChStopInProc   = 0x4u,
	kIOQcomGpiChError        = 0xfu,
};

enum IOQcomGpiChCmd : uint32_t {
	kIOQcomGpiCmdAllocate = 0u,
	kIOQcomGpiCmdStart    = 1u,
	kIOQcomGpiCmdStop     = 2u,
	kIOQcomGpiCmdReset    = 3u,
	kIOQcomGpiCmdDealloc  = 4u,
};

struct IOQcomGpiTre {
	uint32_t dword[4];
};

struct IOQcomGpiTreFlags {
	bool linkRx;
	bool bei;   /* block event interrupt */
	bool ieot;  /* interrupt on end of transfer */
	bool ieob;  /* interrupt on end of block */
	bool chain; /* chain to next TRE */
};

struct IOQcomGpiI2cConfig0 {
	uint8_t  pack;
	uint8_t  tCycle;
	uint8_t  tHigh;
	uint8_t  tLow;
	uint16_t interDelay;
	uint16_t noiseRej;
	uint8_t  clkSrc;
	uint16_t clkDiv;
};

struct IOQcomGpiI2cGo {
	uint8_t  flags;
	uint8_t  slaveAddr; /* 7-bit I2C address (0..0x7f) */
	uint8_t  opcode;
	uint32_t rxLength;  /* 24-bit */
};

struct IOQcomGpiDecodedEvent {
	uint8_t  type;
	uint8_t  chid;
	uint8_t  code;
	uint16_t status;
	uint32_t length;
	uint64_t trePtr;       /* XFER_COMPLETE */
	uint32_t qupStatus;    /* QUP_NOTIF */
	uint32_t qupTime;      /* QUP_NOTIF */
	uint16_t treIndex;     /* IMMEDIATE_DATA */
	uint8_t  immBytes[8];  /* IMMEDIATE_DATA */
	bool     valid;
};

/* Pure TRE encoders and ERE decoder. */
IOReturn ioQcomGpiEncodeDmaBuffer(uint64_t iova, uint32_t length,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out);
IOReturn ioQcomGpiEncodeDmaImmediate(const uint8_t *data, uint32_t length,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out);
IOReturn ioQcomGpiEncodeI2cConfig0(const IOQcomGpiI2cConfig0 &cfg,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out);
IOReturn ioQcomGpiEncodeI2cGo(const IOQcomGpiI2cGo &go,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out);
IOReturn ioQcomGpiDecodeEvent(const IOQcomGpiTre &ere, IOQcomGpiDecodedEvent *out);

class IOQcomGpiTreRing {
public:
	IOQcomGpiTreRing();

	IOReturn init(IOQcomGpiTre *storage, uint64_t baseIova, uint32_t capacity);
	void     reset(void);

	bool     isInitialized(void) const { return fStorage != NULL; }
	uint32_t capacity(void) const { return fCapacity; }
	uint32_t usableCapacity(void) const { return fCapacity ? (fCapacity - 1u) : 0u; }
	uint32_t usedSlots(void) const;
	uint32_t freeSlots(void) const;
	uint32_t readIndex(void) const { return fRp; }
	uint32_t writeIndex(void) const { return fWp; }
	uint64_t baseIova(void) const { return fBaseIova; }
	uint64_t rpIova(void) const { return fBaseIova + (uint64_t)fRp * kIOQcomGpiElemBytes; }
	uint64_t wpIova(void) const { return fBaseIova + (uint64_t)fWp * kIOQcomGpiElemBytes; }

	IOReturn enqueue(const IOQcomGpiTre &tre, uint64_t *slotIovaOut = NULL);
	IOReturn enqueueBatch(const IOQcomGpiTre *tres, uint32_t count, uint64_t *newWpIovaOut = NULL);
	IOReturn advanceReadPointer(uint64_t completedNextIova, uint32_t *completedCountOut = NULL);

private:
	IOQcomGpiTre *fStorage;
	uint64_t      fBaseIova;
	uint32_t      fCapacity;
	uint32_t      fMask;
	uint32_t      fRp;
	uint32_t      fWp;
};

class IOQcomGpiEventRing {
public:
	IOQcomGpiEventRing();

	IOReturn init(IOQcomGpiTre *storage, uint64_t baseIova, uint32_t capacity);
	void     reset(void);

	uint32_t capacity(void) const { return fCapacity; }
	uint32_t readIndex(void) const { return fRp; }
	uint64_t rpIova(void) const { return fBaseIova + (uint64_t)fRp * kIOQcomGpiElemBytes; }
	uint64_t doorbellIova(void) const;

	/* Poll up to maxEvents from [rp, hwWpIova); marks consumed entries STALE. */
	IOReturn consumeUntil(uint64_t hwWpIova, IOQcomGpiDecodedEvent *outEvents,
	    uint32_t maxEvents, uint32_t *countOut);

private:
	IOQcomGpiTre *fStorage;
	uint64_t      fBaseIova;
	uint32_t      fCapacity;
	uint32_t      fMask;
	uint32_t      fRp;
};

class IOQcomGpiChannelFsm {
public:
	IOQcomGpiChannelFsm();

	uint32_t state(void) const { return fState; }
	bool     canSubmit(void) const { return fState == kIOQcomGpiChStarted; }
	uint32_t errorCount(void) const { return fErrorCount; }

	IOReturn applyCommand(IOQcomGpiChCmd cmd);
	IOReturn completeStop(void);
	void     onHardwareError(void);

private:
	uint32_t fState;
	uint32_t fErrorCount;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_GPI_RING_H */
