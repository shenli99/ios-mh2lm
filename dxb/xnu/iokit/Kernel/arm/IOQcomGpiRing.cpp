/*
 * Qualcomm SM8150 GSI / GPI DMA TRE & Event Ring engine and channel FSM (G1).
 *
 * Pure software translation unit (zero MMIO access).
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomGpiRing.h"
#include <string.h>

static inline uint32_t
encodeDword3(uint32_t typeBits, const IOQcomGpiTreFlags &f)
{
	return typeBits |
	    (f.linkRx ? (1u << 11) : 0u) |
	    (f.bei    ? (1u << 10) : 0u) |
	    (f.ieot   ? (1u << 9)  : 0u) |
	    (f.ieob   ? (1u << 8)  : 0u) |
	    (f.chain  ? 1u         : 0u);
}

static inline bool
isPowerOfTwo(uint32_t v)
{
	return v != 0u && (v & (v - 1u)) == 0u;
}

IOReturn
ioQcomGpiEncodeDmaBuffer(uint64_t iova, uint32_t length,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out)
{
	if (!out || !iova || length == 0u || length > kIOQcomGpiMaxDmaLen) {
		return kIOReturnBadArgument;
	}
	out->dword[0] = (uint32_t)(iova & 0xffffffffULL);
	out->dword[1] = (uint32_t)(iova >> 32);
	out->dword[2] = length & kIOQcomGpiMaxDmaLen;
	out->dword[3] = encodeDword3(kIOQcomGpiTreDmaBuffer, flags);
	return kIOReturnSuccess;
}

IOReturn
ioQcomGpiEncodeDmaImmediate(const uint8_t *data, uint32_t length,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out)
{
	if (!out || !data || length == 0u || length > kIOQcomGpiMaxImmBytes) {
		return kIOReturnBadArgument;
	}
	uint8_t b[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
	for (uint32_t i = 0; i < length; ++i) b[i] = data[i];
	out->dword[0] = ((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) |
	                ((uint32_t)b[1] << 8)  | (uint32_t)b[0];
	out->dword[1] = ((uint32_t)b[7] << 24) | ((uint32_t)b[6] << 16) |
	                ((uint32_t)b[5] << 8)  | (uint32_t)b[4];
	out->dword[2] = length & 0xfu;
	out->dword[3] = encodeDword3(kIOQcomGpiTreDmaImmediate, flags);
	return kIOReturnSuccess;
}

IOReturn
ioQcomGpiEncodeI2cConfig0(const IOQcomGpiI2cConfig0 &cfg,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out)
{
	if (!out || cfg.tCycle == 0u || cfg.clkDiv == 0u) {
		return kIOReturnBadArgument;
	}
	out->dword[0] = ((uint32_t)cfg.pack << 24) | ((uint32_t)cfg.tCycle << 16) |
	                ((uint32_t)cfg.tHigh << 8) | (uint32_t)cfg.tLow;
	out->dword[1] = ((uint32_t)cfg.interDelay << 16) | (uint32_t)cfg.noiseRej;
	out->dword[2] = ((uint32_t)cfg.clkSrc << 16) | (uint32_t)cfg.clkDiv;
	out->dword[3] = encodeDword3(kIOQcomGpiTreI2cConfig0, flags);
	return kIOReturnSuccess;
}

IOReturn
ioQcomGpiEncodeI2cGo(const IOQcomGpiI2cGo &go,
    const IOQcomGpiTreFlags &flags, IOQcomGpiTre *out)
{
	if (!out || go.slaveAddr > 0x7fu || go.rxLength > kIOQcomGpiMaxDmaLen) {
		return kIOReturnBadArgument;
	}
	if (go.opcode != kIOQcomGpiI2cOpWrite &&
	    go.opcode != kIOQcomGpiI2cOpRead &&
	    go.opcode != kIOQcomGpiI2cOpWriteThenRead &&
	    go.opcode != kIOQcomGpiI2cOpReadThenWrite &&
	    go.opcode != kIOQcomGpiI2cOpBusClear &&
	    go.opcode != kIOQcomGpiI2cOpStopOnly) {
		return kIOReturnBadArgument;
	}
	out->dword[0] = ((uint32_t)go.flags << 24) |
	                ((uint32_t)go.slaveAddr << 8) |
	                (uint32_t)go.opcode;
	out->dword[1] = 0u;
	out->dword[2] = go.rxLength & kIOQcomGpiMaxDmaLen;
	out->dword[3] = encodeDword3(kIOQcomGpiTreI2cGo, flags);
	return kIOReturnSuccess;
}

IOReturn
ioQcomGpiDecodeEvent(const IOQcomGpiTre &ere, IOQcomGpiDecodedEvent *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	uint32_t w0 = ere.dword[0];
	uint32_t w1 = ere.dword[1];
	uint32_t w2 = ere.dword[2];
	uint32_t w3 = ere.dword[3];

	uint8_t evType = (uint8_t)((w3 >> 16) & 0xffu);
	uint8_t chid   = (uint8_t)((w3 >> 24) & 0xffu);
	out->type   = evType;
	out->chid   = chid;
	out->status = (uint16_t)(w3 & 0xffffu);

	switch (evType) {
	case kIOQcomGpiEvXferComplete:
		out->trePtr = ((uint64_t)w1 << 32) | (uint64_t)w0;
		out->length = w2 & 0x00ffffffu;
		out->code   = (uint8_t)((w2 >> 24) & 0xffu);
		out->valid  = true;
		return kIOReturnSuccess;
	case kIOQcomGpiEvImmediateData:
		for (uint32_t i = 0; i < 4u; ++i) {
			out->immBytes[i]     = (uint8_t)((w0 >> (i * 8u)) & 0xffu);
			out->immBytes[i + 4] = (uint8_t)((w1 >> (i * 8u)) & 0xffu);
		}
		out->length   = w2 & 0xfu;
		out->treIndex = (uint16_t)((w2 >> 8) & 0xffffu);
		out->code     = (uint8_t)((w2 >> 24) & 0xffu);
		out->valid    = (out->length <= kIOQcomGpiMaxImmBytes);
		return out->valid ? kIOReturnSuccess : kIOReturnIOError;
	case kIOQcomGpiEvQupNotif:
		out->qupStatus = w0;
		out->qupTime   = w1;
		out->length    = w2 & 0x00ffffffu;
		out->valid     = true;
		return kIOReturnSuccess;
	case kIOQcomGpiEvStale:
		out->valid = false;
		return kIOReturnNotFound;
	default:
		out->valid = false;
		return kIOReturnUnsupported;
	}
}

/* ---- IOQcomGpiTreRing ---- */

IOQcomGpiTreRing::IOQcomGpiTreRing()
    : fStorage(NULL), fBaseIova(0), fCapacity(0), fMask(0), fRp(0), fWp(0)
{
}

IOReturn
IOQcomGpiTreRing::init(IOQcomGpiTre *storage, uint64_t baseIova, uint32_t capacity)
{
	if (!storage || !baseIova ||
	    capacity < kIOQcomGpiMinRingLen || capacity > kIOQcomGpiMaxRingLen ||
	    !isPowerOfTwo(capacity)) {
		return kIOReturnBadArgument;
	}
	/* Qualcomm GSI hardware requires ring base IOVA aligned to ring byte size. */
	uint64_t ringBytes = (uint64_t)capacity * kIOQcomGpiElemBytes;
	if ((baseIova & (ringBytes - 1ULL)) != 0ULL) {
		return kIOReturnBadArgument;
	}
	fStorage  = storage;
	fBaseIova = baseIova;
	fCapacity = capacity;
	fMask     = capacity - 1u;
	reset();
	return kIOReturnSuccess;
}

void
IOQcomGpiTreRing::reset(void)
{
	fRp = 0;
	fWp = 0;
	if (fStorage && fCapacity) {
		memset(fStorage, 0, (size_t)fCapacity * sizeof(IOQcomGpiTre));
	}
}

uint32_t
IOQcomGpiTreRing::usedSlots(void) const
{
	if (!fCapacity) return 0u;
	return (fWp - fRp) & fMask;
}

uint32_t
IOQcomGpiTreRing::freeSlots(void) const
{
	if (!fCapacity) return 0u;
	return (fCapacity - 1u) - usedSlots();
}

IOReturn
IOQcomGpiTreRing::enqueue(const IOQcomGpiTre &tre, uint64_t *slotIovaOut)
{
	if (!fStorage) return kIOReturnNotReady;
	if (freeSlots() == 0u) return kIOReturnNoResources;
	uint32_t idx = fWp;
	fStorage[idx] = tre;
	fWp = (fWp + 1u) & fMask;
	if (slotIovaOut) {
		*slotIovaOut = fBaseIova + (uint64_t)idx * kIOQcomGpiElemBytes;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomGpiTreRing::enqueueBatch(const IOQcomGpiTre *tres, uint32_t count,
    uint64_t *newWpIovaOut)
{
	if (!fStorage) return kIOReturnNotReady;
	if (!tres || count == 0u) return kIOReturnBadArgument;
	if (freeSlots() < count) return kIOReturnNoResources;
	for (uint32_t i = 0; i < count; ++i) {
		fStorage[fWp] = tres[i];
		fWp = (fWp + 1u) & fMask;
	}
	if (newWpIovaOut) *newWpIovaOut = wpIova();
	return kIOReturnSuccess;
}

IOReturn
IOQcomGpiTreRing::advanceReadPointer(uint64_t completedNextIova,
    uint32_t *completedCountOut)
{
	if (completedCountOut) *completedCountOut = 0;
	if (!fStorage) return kIOReturnNotReady;
	uint64_t ringBytes = (uint64_t)fCapacity * kIOQcomGpiElemBytes;
	if (completedNextIova < fBaseIova ||
	    completedNextIova >= fBaseIova + ringBytes ||
	    ((completedNextIova - fBaseIova) % kIOQcomGpiElemBytes) != 0ULL) {
		return kIOReturnIOError;
	}
	uint32_t targetIdx = (uint32_t)((completedNextIova - fBaseIova) / kIOQcomGpiElemBytes);
	uint32_t inFlight = usedSlots();
	uint32_t advance = (targetIdx - fRp) & fMask;
	if (advance > inFlight) {
		return kIOReturnIOError;
	}
	fRp = targetIdx;
	if (completedCountOut) *completedCountOut = advance;
	return kIOReturnSuccess;
}

/* ---- IOQcomGpiEventRing ---- */

IOQcomGpiEventRing::IOQcomGpiEventRing()
    : fStorage(NULL), fBaseIova(0), fCapacity(0), fMask(0), fRp(0)
{
}

IOReturn
IOQcomGpiEventRing::init(IOQcomGpiTre *storage, uint64_t baseIova, uint32_t capacity)
{
	if (!storage || !baseIova ||
	    capacity < kIOQcomGpiMinRingLen || capacity > kIOQcomGpiMaxRingLen ||
	    !isPowerOfTwo(capacity)) {
		return kIOReturnBadArgument;
	}
	uint64_t ringBytes = (uint64_t)capacity * kIOQcomGpiElemBytes;
	if ((baseIova & (ringBytes - 1ULL)) != 0ULL) {
		return kIOReturnBadArgument;
	}
	fStorage  = storage;
	fBaseIova = baseIova;
	fCapacity = capacity;
	fMask     = capacity - 1u;
	reset();
	return kIOReturnSuccess;
}

void
IOQcomGpiEventRing::reset(void)
{
	fRp = 0;
	if (fStorage && fCapacity) {
		for (uint32_t i = 0; i < fCapacity; ++i) {
			fStorage[i].dword[0] = 0u;
			fStorage[i].dword[1] = 0u;
			fStorage[i].dword[2] = 0u;
			fStorage[i].dword[3] = ((uint32_t)kIOQcomGpiEvStale << 16);
		}
	}
}

uint64_t
IOQcomGpiEventRing::doorbellIova(void) const
{
	if (!fCapacity) return 0ULL;
	/* Event ring doorbell points to one slot behind RP (all capacity-1 slots open). */
	uint32_t dbIdx = (fRp + fCapacity - 1u) & fMask;
	return fBaseIova + (uint64_t)dbIdx * kIOQcomGpiElemBytes;
}

IOReturn
IOQcomGpiEventRing::consumeUntil(uint64_t hwWpIova, IOQcomGpiDecodedEvent *outEvents,
    uint32_t maxEvents, uint32_t *countOut)
{
	if (countOut) *countOut = 0;
	if (!fStorage) return kIOReturnNotReady;
	if (!outEvents || maxEvents == 0u || !countOut) return kIOReturnBadArgument;

	uint64_t ringBytes = (uint64_t)fCapacity * kIOQcomGpiElemBytes;
	if (hwWpIova < fBaseIova ||
	    hwWpIova >= fBaseIova + ringBytes ||
	    ((hwWpIova - fBaseIova) % kIOQcomGpiElemBytes) != 0ULL) {
		return kIOReturnIOError;
	}
	uint32_t targetWp = (uint32_t)((hwWpIova - fBaseIova) / kIOQcomGpiElemBytes);
	uint32_t consumed = 0;
	while (fRp != targetWp && consumed < maxEvents) {
		IOQcomGpiDecodedEvent ev;
		IOReturn rc = ioQcomGpiDecodeEvent(fStorage[fRp], &ev);
		/* Mark slot STALE so re-reading cannot replay an old event. */
		fStorage[fRp].dword[3] = ((uint32_t)kIOQcomGpiEvStale << 16);
		fRp = (fRp + 1u) & fMask;
		if (rc == kIOReturnSuccess) {
			outEvents[consumed++] = ev;
		} else if (rc != kIOReturnNotFound) {
			*countOut = consumed;
			return rc;
		}
	}
	*countOut = consumed;
	return kIOReturnSuccess;
}

/* ---- IOQcomGpiChannelFsm ---- */

IOQcomGpiChannelFsm::IOQcomGpiChannelFsm()
    : fState(kIOQcomGpiChNotAllocated), fErrorCount(0)
{
}

IOReturn
IOQcomGpiChannelFsm::applyCommand(IOQcomGpiChCmd cmd)
{
	switch (cmd) {
	case kIOQcomGpiCmdAllocate:
		if (fState != kIOQcomGpiChNotAllocated) return kIOReturnNotPermitted;
		fState = kIOQcomGpiChAllocated;
		return kIOReturnSuccess;
	case kIOQcomGpiCmdStart:
		if (fState != kIOQcomGpiChAllocated && fState != kIOQcomGpiChStopped) {
			return kIOReturnNotPermitted;
		}
		fState = kIOQcomGpiChStarted;
		return kIOReturnSuccess;
	case kIOQcomGpiCmdStop:
		if (fState != kIOQcomGpiChStarted) return kIOReturnNotPermitted;
		fState = kIOQcomGpiChStopInProc;
		return kIOReturnSuccess;
	case kIOQcomGpiCmdReset:
		if (fState == kIOQcomGpiChNotAllocated) return kIOReturnNotPermitted;
		fState = kIOQcomGpiChAllocated;
		return kIOReturnSuccess;
	case kIOQcomGpiCmdDealloc:
		if (fState != kIOQcomGpiChAllocated && fState != kIOQcomGpiChStopped) {
			return kIOReturnNotPermitted;
		}
		fState = kIOQcomGpiChNotAllocated;
		return kIOReturnSuccess;
	default:
		return kIOReturnBadArgument;
	}
}

IOReturn
IOQcomGpiChannelFsm::completeStop(void)
{
	if (fState != kIOQcomGpiChStopInProc) return kIOReturnNotPermitted;
	fState = kIOQcomGpiChStopped;
	return kIOReturnSuccess;
}

void
IOQcomGpiChannelFsm::onHardwareError(void)
{
	if (fState != kIOQcomGpiChNotAllocated) {
		fState = kIOQcomGpiChError;
		fErrorCount++;
	}
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
