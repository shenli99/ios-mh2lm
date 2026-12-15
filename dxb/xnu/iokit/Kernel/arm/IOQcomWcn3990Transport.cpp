/*
 * Qualcomm SM8150 WCN3990 CE64 / HTC / HTT Transport Layer (IOQcomWcn3990Transport) — W5.5c.
 */
#include "IOQcomWcn3990Internal.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

void
IOQcomWcn3990::onAfterRxPosted(void)
{
}

void
IOQcomWcn3990::onAfterSendCe(uint32_t ceIdx, const uint8_t *pkt, uint32_t len, uint8_t transferId)
{
	(void)ceIdx; (void)pkt; (void)len; (void)transferId;
}

bool
IOQcomWcn3990::getPipeDmaInfo(uint32_t ceId, IOQcomIcnssDmaBuf *ringOut, IOQcomIcnssDmaBuf *bufOut,
    uint32_t *nentriesOut, uint32_t *swIdxOut, uint32_t *wrIdxOut)
{
	if (ceId >= kWcnCePipeMax || !fPipes[ceId].initialized) return false;
	if (ringOut)     *ringOut     = fPipes[ceId].ringDma;
	if (bufOut)      *bufOut      = fPipes[ceId].bufDma;
	if (nentriesOut) *nentriesOut = fPipes[ceId].nentries;
	if (swIdxOut)    *swIdxOut    = fPipes[ceId].swIdx;
	if (wrIdxOut)    *wrIdxOut    = fPipes[ceId].wrIdx;
	return true;
}

void
IOQcomWcn3990::ceIrqTrampoline(void *ctx, uint32_t ceIdx)
{
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)ctx;
	if (self) self->onCeIrqIsr(ceIdx);
}

void
IOQcomWcn3990::ceCtrlWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)p0;
	if (self) self->drainCePipesMask(&self->fCeCtrlPendingMask);
}

void
IOQcomWcn3990::ceDataWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomWcn3990 *self = (IOQcomWcn3990 *)p0;
	if (self) self->drainCePipesMask(&self->fCeDataPendingMask);
}

void
IOQcomWcn3990::onCeIrqIsr(uint32_t ceIdx)
{
	if (ceIdx >= kWcnCePipeMax || !fPipes[ceIdx].initialized || !fIcnss) return;
	/* Level-high GICv3 CE IRQ: mask immediately in ISR, dispatch control (CE0/2/3)
	 * and data (CE1/4) onto separate thread_call workers so scans never stall data RX! */
	(void)fIcnss->disableCeIrq(ceIdx);
	__atomic_fetch_add(&fCeIrqs, 1u, __ATOMIC_RELAXED);
	uint32_t bit = (1u << ceIdx);
	if ((kWcnCeDataPipeMask & bit) != 0u) {
		__atomic_fetch_or(&fCeDataPendingMask, bit, __ATOMIC_ACQ_REL);
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fCeDataWorkCall) {
			thread_call_enter(fCeDataWorkCall);
		}
	} else {
		__atomic_fetch_or(&fCeCtrlPendingMask, bit, __ATOMIC_ACQ_REL);
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fCeCtrlWorkCall) {
			thread_call_enter(fCeCtrlWorkCall);
		}
	}
}

void
IOQcomWcn3990::drainCePipesMask(uint32_t *pendingMask)
{
	if (!pendingMask) return;
	for (;;) {
		uint32_t mask = __atomic_exchange_n(pendingMask, 0u, __ATOMIC_ACQ_REL);
		if (mask == 0u) break;
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if ((mask & (1u << i)) == 0u) continue;
			if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
				serviceCePipe(i);
			}
		}
	}
}

void
IOQcomWcn3990::drainCePipes(void)
{
	for (;;) {
		bool hadCtrl = (__atomic_load_n(&fCeCtrlPendingMask, __ATOMIC_ACQUIRE) != 0u);
		bool hadData = (__atomic_load_n(&fCeDataPendingMask, __ATOMIC_ACQUIRE) != 0u);
		if (!hadCtrl && !hadData) break;
		if (hadCtrl) drainCePipesMask(&fCeCtrlPendingMask);
		if (hadData) drainCePipesMask(&fCeDataPendingMask);
	}
}

IOReturn
IOQcomWcn3990::initTxPipe(uint32_t ceId, uint32_t nentries, uint32_t bufSize)
{
	CePipe &p = fPipes[ceId];
	p.ceId     = ceId;
	p.nentries = nentries;
	p.mask     = nentries - 1u;
	p.bufSize  = bufSize;
	p.isRx     = false;

	IOReturn rc = fIcnss->allocDma(4096u, &p.ringDma);
	if (rc != kIOReturnSuccess) return rc;
	rc = fIcnss->allocDma((size_t)nentries * bufSize, &p.bufDma);
	if (rc != kIOReturnSuccess) {
		fIcnss->freeDma(&p.ringDma);
		return rc;
	}
	memset(p.ringDma.va, 0, p.ringDma.size);
	memset(p.bufDma.va, 0, p.bufDma.size);
	wcnDmaWriteBarrier();

	uint32_t base = wcnCeBase(ceId);
	uint32_t curSrri = 0u, curWr = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCurSrri, &curSrri);
	(void)fIcnss->readMmio32(base + kWcnCeRegSrWrIdx, &curWr);
	p.swIdx = curSrri & p.mask;
	p.wrIdx = curWr & p.mask;

	(void)fIcnss->writeMmio32(base + kWcnCeRegSrBaseLo, (uint32_t)(p.ringDma.iova & 0xffffffffULL));
	(void)fIcnss->writeMmio32(base + kWcnCeRegSrBaseHi, (uint32_t)((p.ringDma.iova >> 32) & 0x1fu));
	(void)fIcnss->writeMmio32(base + kWcnCeRegSrSize, nentries);

	uint32_t ctrl1 = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCtrl1, &ctrl1);
	ctrl1 = (ctrl1 & ~0x0000ffffu) | (bufSize & 0xffffu);
	ctrl1 &= ~kWcnCeCtrl1SrcSwapBit;
	ctrl1 |= kWcnCeCtrl1UpdBit;
	(void)fIcnss->writeMmio32(base + kWcnCeRegCtrl1, ctrl1);

	(void)fIcnss->writeMmio32(base + kWcnCeRegWmSrcr, nentries & 0xffffu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, kWcnCeHostIsCcMask);

	p.initialized = true;
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::initRxPipe(uint32_t ceId, uint32_t nentries)
{
	CePipe &p = fPipes[ceId];
	p.ceId     = ceId;
	p.nentries = nentries;
	p.mask     = nentries - 1u;
	p.bufSize  = kWcnCeBufSize;
	p.isRx     = true;

	IOReturn rc = fIcnss->allocDma(4096u, &p.ringDma);
	if (rc != kIOReturnSuccess) return rc;
	rc = fIcnss->allocDma((size_t)nentries * kWcnCeBufSize, &p.bufDma);
	if (rc != kIOReturnSuccess) {
		fIcnss->freeDma(&p.ringDma);
		return rc;
	}
	memset(p.ringDma.va, 0, p.ringDma.size);
	memset(p.bufDma.va, 0, p.bufDma.size);

	uint32_t base = wcnCeBase(ceId);
	uint32_t curDrri = 0u, curWr = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCurDrri, &curDrri);
	(void)fIcnss->readMmio32(base + kWcnCeRegDstWrIdx, &curWr);
	p.swIdx = curDrri & p.mask;
	p.wrIdx = curWr & p.mask;

	(void)fIcnss->writeMmio32(base + kWcnCeRegDrBaseLo, (uint32_t)(p.ringDma.iova & 0xffffffffULL));
	uint32_t hiReg = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegDrBaseHi, &hiReg);
	hiReg = (hiReg & ~0x1fu) | (uint32_t)((p.ringDma.iova >> 32) & 0x1fu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegDrBaseHi, hiReg);
	(void)fIcnss->writeMmio32(base + kWcnCeRegDrSize, nentries);

	uint32_t ctrl1 = 0u;
	(void)fIcnss->readMmio32(base + kWcnCeRegCtrl1, &ctrl1);
	ctrl1 &= ~kWcnCeCtrl1DstSwapBit;
	ctrl1 |= kWcnCeCtrl1UpdBit;
	(void)fIcnss->writeMmio32(base + kWcnCeRegCtrl1, ctrl1);

	(void)fIcnss->writeMmio32(base + kWcnCeRegWmDstr, nentries & 0xffffu);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, kWcnCeHostIsCcMask);

	p.initialized = true;
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::postInitialRxBuffers(uint32_t ceId)
{
	if (!fIcnss || ceId >= kWcnCePipeMax) return;
	CePipe &p = fPipes[ceId];
	if (!p.initialized || !p.isRx) return;
	uint32_t base = wcnCeBase(ceId);

	/* Post (nentries - 1) RX buffers so write_index stays strictly 1 behind sw_index. */
	Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
	for (uint32_t k = 0u; k < p.nentries - 1u; ++k) {
		uint32_t idx = p.wrIdx;
		uint64_t bufIova = p.bufDma.iova + (uint64_t)idx * kWcnCeBufSize;
		ring[idx].addr         = bufIova & 0x00000007ffffffffULL;
		ring[idx].nbytes       = 0u;
		ring[idx].flags        = 0u;
		ring[idx].toeplitzHash = 0u;
		p.wrIdx = (p.wrIdx + 1u) & p.mask;
	}
	wcnDmaWriteBarrier();
	(void)fIcnss->writeMmio32(base + kWcnCeRegDstWrIdx, p.wrIdx);
}

IOReturn
IOQcomWcn3990::initCopyEngines(void)
{
	/* Allocate DDR RRI page (4 KiB) & program CE_RRI_LOW/HIGH + CTRL1 UPD bit across all 12 CEs. */
	IOReturn rc = fIcnss->allocDma(4096u, &fRriDma);
	if (rc != kIOReturnSuccess) return rc;
	memset(fRriDma.va, 0, fRriDma.size);
	wcnDmaWriteBarrier();

	(void)fIcnss->writeMmio32(kIOQcomWcn3990CeRriLowOff, (uint32_t)(fRriDma.iova & 0xffffffffULL));
	(void)fIcnss->writeMmio32(kIOQcomWcn3990CeRriHighOff, (uint32_t)((fRriDma.iova >> 32) & 0x1fu));
	for (uint32_t i = 0u; i < kIOQcomIcnssCeIrqCount; ++i) {
		uint32_t c1 = 0u;
		(void)fIcnss->readMmio32(wcnCeBase(i) + kWcnCeRegCtrl1, &c1);
		(void)fIcnss->writeMmio32(wcnCeBase(i) + kWcnCeRegCtrl1, c1 | kWcnCeCtrl1UpdBit);
	}

	if ((rc = initTxPipe(0u, kWcnCe0Entries, kWcnCeBufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(1u, kWcnCe1Entries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(2u, kWcnCe2Entries)) != kIOReturnSuccess) goto fail;
	if ((rc = initTxPipe(3u, kWcnCe3Entries, kWcnCeBufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initTxPipe(4u, kWcnCe4Entries, kWcnCe4BufSize)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(8u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(9u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(10u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;
	if ((rc = initRxPipe(11u, kWcnCeExtraRxEntries)) != kIOReturnSuccess) goto fail;

	/* Attach & enable GICv3 level-high IRQs for all initialized CEs BEFORE posting RX buffers (matches ath10k_snoc_hif_start). */
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (!fPipes[i].initialized) continue;
		rc = fIcnss->attachCeIrq(i, &IOQcomWcn3990::ceIrqTrampoline, this);
		if (rc != kIOReturnSuccess) goto fail;
		rc = fIcnss->enableCeIrq(i);
		if (rc != kIOReturnSuccess) goto fail;
	}

	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (fPipes[i].initialized && fPipes[i].isRx) {
			postInitialRxBuffers(i);
		}
	}
	fCeReady = true;
	onAfterRxPosted();
	return kIOReturnSuccess;

fail:
	teardownCopyEngines(true);
	return rc;
}

void
IOQcomWcn3990::teardownCopyEngines(bool hwAlive)
{
	if (!fIcnss) return;
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		if (!fPipes[i].initialized) continue;
		(void)fIcnss->disableCeIrq(i);
		(void)fIcnss->detachCeIrq(i);
		if (hwAlive) {
			uint32_t base = wcnCeBase(i);
			(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, 0u);
			(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs,
			    kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
		}
		fIcnss->freeDma(&fPipes[i].bufDma);
		fIcnss->freeDma(&fPipes[i].ringDma);
		fPipes[i].initialized = false;
	}
	if (fRriDma.size != 0u) {
		fIcnss->freeDma(&fRriDma);
	}
	fCeReady = false;
}

IOReturn
IOQcomWcn3990::ceSendScatter(uint32_t ceId, uint8_t transferId,
    const void *seg0, uint32_t len0,
    const void *seg1, uint32_t len1,
    const void *seg2, uint32_t len2)
{
	uint32_t total = len0 + len1 + len2;
	if (!fIcnss || ceId >= kWcnCePipeMax || total == 0u) {
		return kIOReturnBadArgument;
	}
	if ((len0 > 0u && !seg0) || (len1 > 0u && !seg1) || (len2 > 0u && !seg2)) {
		return kIOReturnBadArgument;
	}
	CePipe &p = fPipes[ceId];
	if (!p.initialized || p.isRx) return kIOReturnNotReady;
	if (total > p.bufSize) return kIOReturnBadArgument;

	IOLockLock(fTxLock);
	uint32_t curSrri = 0u;
	(void)fIcnss->readMmio32(wcnCeBase(ceId) + kWcnCeRegCurSrri, &curSrri);
	p.swIdx = curSrri & p.mask;
	uint32_t nextWr = (p.wrIdx + 1u) & p.mask;
	if (nextWr == p.swIdx) {
		IOLockUnlock(fTxLock);
		return kIOReturnNoResources;
	}

	uint32_t slot = p.wrIdx;
	uint8_t *dstBuf = (uint8_t *)p.bufDma.va + (size_t)slot * p.bufSize;
	uint32_t off = 0u;
	if (len0 > 0u) { memcpy(dstBuf + off, seg0, len0); off += len0; }
	if (len1 > 0u) { memcpy(dstBuf + off, seg1, len1); off += len1; }
	if (len2 > 0u) { memcpy(dstBuf + off, seg2, len2); off += len2; }

	Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
	uint64_t bufIova = p.bufDma.iova + (uint64_t)slot * p.bufSize;
	ring[slot].addr         = bufIova & 0x00000007ffffffffULL;
	ring[slot].nbytes       = (uint16_t)total;
	ring[slot].flags        = (uint16_t)(((uint32_t)transferId << kWcnCeDescMetaShift) & kWcnCeDescMetaMask);
	ring[slot].toeplitzHash = 0u;

	wcnDmaWriteBarrier();
	p.wrIdx = nextWr;
	(void)fIcnss->writeMmio32(wcnCeBase(ceId) + kWcnCeRegSrWrIdx, p.wrIdx);
	fCeTxFrames++;
	IOLockUnlock(fTxLock);

	onAfterSendCe(ceId, dstBuf, total, transferId);
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::ceSendPacket(uint32_t ceId, uint8_t transferId, const void *data, uint32_t len)
{
	return ceSendScatter(ceId, transferId, data, len, NULL, 0u, NULL, 0u);
}

void
IOQcomWcn3990::serviceCePipe(uint32_t ceId)
{
	if (!fIcnss || ceId >= kWcnCePipeMax || !fPipes[ceId].initialized) return;
	uint32_t base = wcnCeBase(ceId);

	/* 1. Clear copy-complete status before draining. */
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsCcMask);

	CePipe &p = fPipes[ceId];
	if (p.isRx) {
		uint8_t *pktCopy = ((kWcnCeDataPipeMask & (1u << ceId)) != 0u)
		    ? fCeDataRxScratch : fCeCtrlRxScratch;
		for (uint32_t budget = 0u; budget < p.nentries; ++budget) {
			Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)p.ringDma.va;
			wcnDmaReadBarrier();
			uint32_t idx = p.swIdx;
			uint16_t nbytes = ring[idx].nbytes;
			if (nbytes == 0u) break;
			if (nbytes > kWcnCeBufSize) nbytes = kWcnCeBufSize;

			const uint8_t *src = (const uint8_t *)p.bufDma.va + (size_t)idx * kWcnCeBufSize;
			memcpy(pktCopy, src, nbytes);
			ring[idx].nbytes = 0u;
			p.swIdx = (p.swIdx + 1u) & p.mask;
			__atomic_fetch_add(&fCeRxFrames, 1u, __ATOMIC_RELAXED);
			fCeRxByPipe[ceId]++;

			/* Repost freed slot immediately at write_index. */
			uint32_t widx = p.wrIdx;
			uint64_t bufIova = p.bufDma.iova + (uint64_t)widx * kWcnCeBufSize;
			ring[widx].addr         = bufIova & 0x00000007ffffffffULL;
			ring[widx].nbytes       = 0u;
			ring[widx].flags        = 0u;
			ring[widx].toeplitzHash = 0u;
			wcnDmaWriteBarrier();
			p.wrIdx = (p.wrIdx + 1u) & p.mask;
			(void)fIcnss->writeMmio32(base + kWcnCeRegDstWrIdx, p.wrIdx);

			handleRxPacket(ceId, pktCopy, (uint32_t)nbytes);
		}
	} else {
		uint32_t srri = 0u;
		(void)fIcnss->readMmio32(base + kWcnCeRegCurSrri, &srri);
		IOLockLock(fTxLock);
		p.swIdx = srri & p.mask;
		IOLockUnlock(fTxLock);
	}

	/* 2. Clear watermark interrupts and re-enable GICv3 level-high line. */
	(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs, kWcnCeHostIsWmMask);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		(void)fIcnss->enableCeIrq(ceId);
	}
}

void
IOQcomWcn3990::processHtcTrailer(const uint8_t *trailer, uint32_t len)
{
	if (!trailer || len < 4u) return;
	uint32_t off = 0u;
	bool woke = false;
	while (off + 4u <= len) {
		uint8_t recId  = trailer[off + 0u];
		uint8_t recLen = trailer[off + 1u];
		off += 4u;
		if ((uint32_t)recLen > (len - off)) break;
		if (recId == 1u && recLen >= 4u) { /* ATH10K_HTC_RECORD_CREDITS */
			uint32_t n = (uint32_t)recLen / 4u;
			IOLockLock(fTxLock);
			for (uint32_t i = 0u; i < n; ++i) {
				uint8_t repEid  = trailer[off + i * 4u + 0u];
				uint8_t repCred = trailer[off + i * 4u + 1u];
				if (fWmiEid != 0u && repEid == fWmiEid && repCred > 0u) {
					fWmiCredits += (uint32_t)repCred;
					fWmiHasCredits = (fWmiCredits > 0u);
					woke = true;
				}
			}
			IOLockUnlock(fTxLock);
		}
		off += (uint32_t)recLen;
	}
	if (woke) wakeWaiters(kWcnWaitTx);
}

void
IOQcomWcn3990::handleRxPacket(uint32_t ceId, const uint8_t *data, uint32_t len)
{
	(void)ceId;
	if (!data || len < kWcnHtcHdrSize) return;
	uint8_t  eid        = data[0];
	uint8_t  flags      = data[1];
	uint16_t payLen     = wcnLe16(data + 2u);
	uint8_t  trailerLen = data[4];

	if ((uint32_t)payLen > (len - kWcnHtcHdrSize)) return;
	const uint8_t *payload = data + kWcnHtcHdrSize;
	uint32_t bodyLen = (uint32_t)payLen;
	if ((flags & kWcnHtcFlagTrailerPresent) != 0u) {
		if ((uint32_t)trailerLen > bodyLen) return;
		bodyLen -= (uint32_t)trailerLen;
		if (trailerLen > 0u) {
			processHtcTrailer(payload + bodyLen, (uint32_t)trailerLen);
		}
	}
	if (bodyLen == 0u) return;

	if (eid == 0u) {
		handleHtcControlRx(payload, bodyLen);
	} else if (fWmiEid != 0u && eid == fWmiEid) {
		handleWmiEventRx(payload, bodyLen);
	} else if (fHttEid != 0u && eid == fHttEid) {
		handleHttRx(payload, bodyLen);
	}
}

bool
IOQcomWcn3990::lookupHttRxBuf(uint64_t paddr, uint8_t **vaOut)
{
	if (!vaOut) return false;
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		const IOQcomIcnssDmaBuf &dm = fHttRxBufChunks[c];
		if (!dm.va || dm.size == 0u) continue;
		if (paddr >= dm.iova && paddr < dm.iova + dm.size) {
			uint64_t off = paddr - dm.iova;
			if ((off % kWcnCeBufSize) != 0u) return false;
			*vaOut = (uint8_t *)dm.va + off;
			return true;
		}
	}
	return false;
}

void
IOQcomWcn3990::replenishHttRxSlot(uint64_t paddr, uint8_t *slotVa)
{
	if (!fHttRxRingDma.va || !fHttRxIdxDma.va || !slotVa) return;
	/* Clear attention.flags before handing buffer back to WCN3990 MAC RXDMA. */
	wcnPutLe32(slotVa + kWcnHttRxAttnOff, 0u);
	wcnPutLe32(slotVa + 0u, 0u);
	uint32_t idx = fHttRxWriteIdx & (kWcnHttRxRingEntries - 1u);
	uint64_t *paddrs = (uint64_t *)fHttRxRingDma.va;
	paddrs[idx] = paddr;
	fHttRxWriteIdx = (idx + 1u) & (kWcnHttRxRingEntries - 1u);
	wcnDmaWriteBarrier();
	wcnPutLe32((uint8_t *)fHttRxIdxDma.va, fHttRxWriteIdx);
	wcnDmaWriteBarrier();
}

void
IOQcomWcn3990::handleHttRxInOrdPaddr(const uint8_t *payload, uint32_t len)
{
	/* htt_rx_in_ord_ind header: [0]=0x12, [1]=info, [2..3]=peer_id, [4]=vdev_id,
	 * [5]=rsvd, [6..7]=msdu_count, [8..]=msdu_count * 12B htt_rx_in_ord_msdu_desc_ext. */
	if (!payload || len < 8u) return;
	uint16_t msduCount = wcnLe16(payload + 6u);
	uint32_t avail = (len - 8u) / 12u;
	if ((uint32_t)msduCount > avail) msduCount = (uint16_t)avail;

	wcnDmaReadBarrier();
	for (uint16_t i = 0u; i < msduCount; ++i) {
		const uint8_t *desc = payload + 8u + (uint32_t)i * 12u;
		uint64_t paddr   = wcnLe64(desc + 0u);
		uint16_t msduLen = wcnLe16(desc + 8u);

		uint8_t *slotVa = NULL;
		if (!lookupHttRxBuf(paddr, &slotVa)) {
			__atomic_fetch_add(&fDataRxDropped, 1u, __ATOMIC_RELAXED);
			continue;
		}
		uint32_t attn = wcnLe32(slotVa + kWcnHttRxAttnOff);
		bool ok = ((attn & kWcnHttRxAttnMsduDone) != 0u) &&
		          ((attn & (kWcnHttRxAttnFcsErr | kWcnHttRxAttnDecryptErr | kWcnHttRxAttnTkipMicErr)) == 0u) &&
		          (msduLen >= 14u) &&
		          ((uint32_t)kWcnHttRxDescSize + (uint32_t)msduLen <= kWcnCeBufSize);
		const uint8_t *ethPtr = NULL;
		uint32_t ethLen = 0u;
		bool zeroCopySlot = false;
		if (ok) {
			uint32_t msduInfo1 = wcnLe32(slotVa + kWcnHttRxMsduStartInfo1Off);
			uint8_t decapFmt   = (uint8_t)((msduInfo1 >> 8) & 0x3u);
			if (decapFmt == kWcnHttRxDecapEth2 && msduLen <= (uint16_t)sizeof(fHttRxEthScratch)) {
				/* W5.5a zero-copy fast path: HW RXDMA already decapped to Ethernet II.
				 * Keep DMA slot owned by host until handleEapolRx / mbuf copy completes. */
				ethPtr       = slotVa + kWcnHttRxDescSize;
				ethLen       = (uint32_t)msduLen;
				zeroCopySlot = true;
				__atomic_fetch_add(&fDataRxZeroCopy, 1u, __ATOMIC_RELAXED);
			} else {
				ok = ioQcomWcnConvertRxToEthernet(slotVa + kWcnHttRxDescSize, msduLen,
				    decapFmt, fHttRxEthScratch, (uint32_t)sizeof(fHttRxEthScratch), &ethLen);
				ethPtr = fHttRxEthScratch;
			}
		}
		if (!zeroCopySlot) {
			/* Slow path or invalid frame: replenish DMA slot immediately. */
			replenishHttRxSlot(paddr, slotVa);
		}

		if (!ok || !ethPtr || ethLen < 14u) {
			if (zeroCopySlot) replenishHttRxSlot(paddr, slotVa);
			__atomic_fetch_add(&fDataRxDropped, 1u, __ATOMIC_RELAXED);
			continue;
		}
		uint16_t ethType = wcnBe16(ethPtr + 12u);
		if (ethType == kWpaEtherTypeEapol) {
			handleEapolRx(ethPtr, ethLen);
			if (zeroCopySlot) replenishHttRxSlot(paddr, slotVa);
			continue;
		}
		__atomic_fetch_add(&fDataRxDelivered, 1u, __ATOMIC_RELAXED);
		WcnRxDataFn cb = NULL;
		void *ctx = NULL;
		IOLockLock(fStateLock);
		cb  = fRxDataCb;
		ctx = fRxDataCtx;
		IOLockUnlock(fStateLock);
		if (cb) cb(ctx, ethPtr, ethLen);
		if (zeroCopySlot) replenishHttRxSlot(paddr, slotVa);
	}
}

void
IOQcomWcn3990::handleHttRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 1u) return;
	/* CE4 has CE_ATTR_DIS_INTR: poll TX completions on every HTT RX (matches ath10k snoc.c:626). */
	if (fPipes[4].initialized) serviceCePipe(4u);

	uint8_t msgType = payload[0];
	__atomic_fetch_add(&fHttT2hCount, 1u, __ATOMIC_RELAXED);
	__atomic_store_n(&fHttLastT2hType, msgType, __ATOMIC_RELAXED);
	if (msgType == kWcnHttT2hVerConf && len >= 3u) {
		IOLockLock(fStateLock);
		fHttVerMinor = payload[1];
		fHttVerMajor = payload[2];
		fHttVerReady = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitCtrl);
	} else if (msgType == kWcnHttT2hPeerMap) {
		uint8_t vdevId = 0u;
		uint16_t peerId = 0u;
		uint8_t mac[6];
		if (ioQcomWcnDecodeHttPeerMap(payload, len, &vdevId, &peerId, mac)) {
			IOLockLock(fStateLock);
			if (memcmp(mac, fJoinBssid, 6u) == 0 || !fPeerMapSeen) {
				fApPeerId    = peerId;
				fPeerMapSeen = true;
			}
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (msgType == kWcnHttT2hPeerUnmap) {
		uint16_t peerId = 0u;
		if (ioQcomWcnDecodeHttPeerUnmap(payload, len, &peerId)) {
			IOLockLock(fStateLock);
			if (peerId == fApPeerId) {
				fApPeerId      = 0xffffu;
				fPeerUnmapSeen = true;
			}
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (msgType == kWcnHttT2hTxCompl) {
		uint8_t status = 0u;
		uint16_t ids[64];
		uint32_t cnt = 0u;
		if (ioQcomWcnDecodeHttTxCompl(payload, len, &status, ids, 64u, &cnt)) {
			bool wakeTx = false;
			bool m4Hit = false;
			uint16_t m4Id = __atomic_load_n(&fJoinM4MsduId, __ATOMIC_ACQUIRE);
			IOLockLock(fTxLock);
			for (uint32_t i = 0u; i < cnt; ++i) {
				if (ids[i] < kWcnHttTxSlots) {
					uint32_t w = ids[i] >> 6;
					uint64_t bit = 1ULL << (ids[i] & 63u);
					if ((fHttTxInFlightBits[w] & bit) != 0ULL) {
						fHttTxInFlightBits[w] &= ~bit;
						if (fHttTxInFlightCount > 0u) fHttTxInFlightCount--;
					}
				}
				if (m4Id != 0xffffu && ids[i] == m4Id) {
					m4Hit = true;
				}
				fDataTxCompleted++;
				if (status != 0u) fDataTxErrors++;
			}
			if (fHttTxInFlightCount < kWcnHttTxSlots && !fHttTxHasSpace) {
				fHttTxHasSpace = true;
				wakeTx = true;
			}
			if (fHttTxInFlightCount == 0u && !fHttTxIdle) {
				fHttTxIdle = true;
				wakeTx = true;
			}
			IOLockUnlock(fTxLock);
			if (wakeTx) wakeWaiters(kWcnWaitTx);
			if (m4Hit) {
				IOLockLock(fStateLock);
				fJoinM4TxDone = true;
				IOLockUnlock(fStateLock);
				wakeWaiters(kWcnWaitJoin);
			}
		}
	} else if (msgType == kWcnHttT2hSecInd) {
		uint8_t secType = 0u;
		bool isUnicast = false;
		uint16_t peerId = 0u;
		if (ioQcomWcnDecodeHttSecInd(payload, len, &secType, &isUnicast, &peerId)) {
			IOLockLock(fStateLock);
			fSecIndCount++;
			fSecIndSeen = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (msgType == kWcnHttT2hRxInOrdPaddr) {
		handleHttRxInOrdPaddr(payload, len);
	}
}

void
IOQcomWcn3990::handleHtcControlRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 2u) return;
	uint16_t msgId = wcnLe16(payload);
	if (msgId == kWcnHtcMsgReady && len >= 8u) {
		uint16_t credits   = wcnLe16(payload + 2u);
		uint16_t creditSz  = wcnLe16(payload + 4u);
		IOLockLock(fStateLock);
		fHtcCredits    = credits;
		fHtcCreditSize = creditSz;
		fHtcReady      = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitCtrl);
	} else if (msgId == kWcnHtcMsgConnectSvcResp && len >= 8u) {
		uint16_t svcId  = wcnLe16(payload + 2u);
		uint8_t  status = payload[4];
		uint8_t  eid    = payload[5];
		IOLockLock(fStateLock);
		fConnRespSvc    = svcId;
		fConnRespStatus = status;
		fConnRespEid    = eid;
		fConnRespValid  = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitCtrl);
	} else if (msgId == kWcnHtcMsgSendSuspendComplete) {
		IOLockLock(fStateLock);
		fHtcSuspendComplete = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitCtrl);
	}
}

IOReturn
IOQcomWcn3990::htcSend2(uint8_t eid, uint32_t ceId,
    const void *seg0, uint32_t len0, const void *seg1, uint32_t len1)
{
	uint32_t payLen = len0 + len1;
	if (payLen == 0u || kWcnHtcHdrSize + payLen > kWcnCeBufSize) {
		return kIOReturnBadArgument;
	}
	uint8_t hdr[kWcnHtcHdrSize];
	memset(hdr, 0, sizeof(hdr));
	hdr[0] = eid;
	/* Match ath10k_htc_prepare_tx_skb: credit-flow-controlled WMI endpoint MUST set
	 * ATH10K_HTC_FLAG_NEED_CREDIT_UPDATE (0x01) so FW returns credits for commands
	 * that do not emit a WMI event (e.g. WMI_PDEV_SET_PARAM). */
	hdr[1] = (eid == fWmiEid && fHtcCredits > 0u) ? kWcnHtcFlagNeedCreditUpdate : 0u;
	wcnPutLe16(hdr + 2u, (uint16_t)payLen);
	hdr[4] = 0u;
	hdr[5] = __atomic_fetch_add(&fHtcSeq[eid & 7u], 1u, __ATOMIC_RELAXED);
	return ceSendScatter(ceId, eid, hdr, kWcnHtcHdrSize, seg0, len0, seg1, len1);
}

IOReturn
IOQcomWcn3990::htcSend(uint8_t eid, uint32_t ceId, const void *payload, uint32_t len)
{
	return htcSend2(eid, ceId, payload, len, NULL, 0u);
}

IOReturn
IOQcomWcn3990::wmiSendCmd(uint32_t cmdId, const void *tlv, uint32_t tlvLen)
{
	if (fWmiEid == 0u || !tlv || tlvLen == 0u || 4u + tlvLen + kWcnHtcHdrSize > kWcnCeBufSize) {
		return kIOReturnBadArgument;
	}
	if (fHtcCredits > 0u) {
		for (;;) {
			IOLockLock(fTxLock);
			if (fWmiCredits > 0u) {
				fWmiCredits--;
				fWmiHasCredits = (fWmiCredits > 0u);
				IOLockUnlock(fTxLock);
				break;
			}
			fWmiHasCredits = false;
			IOLockUnlock(fTxLock);
			if (!waitFlag(&fWmiHasCredits, 3000u)) {
				return kIOReturnTimeout;
			}
		}
	}
	uint8_t wmiHdr[4];
	wcnPutLe32(wmiHdr, cmdId & 0x00ffffffu);
	/* WMI_CONTROL UL maps to CE3 (target_service_to_ce_map_wlan). */
	return htcSend2(fWmiEid, 3u, wmiHdr, 4u, tlv, tlvLen);
}

void
IOQcomWcn3990::freeHttResources(void)
{
	if (!fIcnss) return;
	if (fMgmtTxBufDma.size   != 0u) fIcnss->freeDma(&fMgmtTxBufDma);
	for (uint32_t c = 0u; c < kWcnHttTxBufChunkCount; ++c) {
		if (fHttTxBufChunks[c].size != 0u) fIcnss->freeDma(&fHttTxBufChunks[c]);
	}
	if (fHttFragDescDma.size != 0u) fIcnss->freeDma(&fHttFragDescDma);
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		if (fHttRxBufChunks[c].size != 0u) fIcnss->freeDma(&fHttRxBufChunks[c]);
	}
	if (fHttRxIdxDma.size    != 0u) fIcnss->freeDma(&fHttRxIdxDma);
	if (fHttRxRingDma.size   != 0u) fIcnss->freeDma(&fHttRxRingDma);
	memset(fHttTxInFlightBits, 0, sizeof(fHttTxInFlightBits));
	fHttTxInFlightCount = 0u;
	fHttTxNextSlot = 0u;
	fHttTxIdle = true;
	fHttTxHasSpace = true;
	fHttRxWriteIdx = 0u;
}

IOReturn
IOQcomWcn3990::setupHtt(void)
{
	if (!fIcnss || fHttEid == 0u) return kIOReturnNotReady;

	/* 1. Allocate 64-bit HTT RX ring (2048 entries = 16 KiB, matching ath10k WCN3990
	 *    HTT_RX_RING_SIZE_MAX / HTT_RX_RING_FILL_LEVEL_DUAL_MAC = 2047), shadow alloc_idx,
	 *    16 x 256 KiB RX buffer chunks (4 MiB total, <=256 KiB contiguous each),
	 *    20 KiB continuous 64-bit frag_desc bank, 128 KiB HTT TX pool (64 x 2 KiB),
	 *    and 32 KiB MGMT TX pool (16 x 2 KiB). */
	IOReturn rc = fIcnss->allocDma((size_t)kWcnHttRxRingEntries * sizeof(uint64_t), &fHttRxRingDma);
	if (rc != kIOReturnSuccess) goto fail;
	rc = fIcnss->allocDma(4096u, &fHttRxIdxDma);
	if (rc != kIOReturnSuccess) goto fail;
	for (uint32_t c = 0u; c < kWcnHttRxBufChunkCount; ++c) {
		rc = fIcnss->allocDma((size_t)kWcnHttRxBufsPerChunk * kWcnCeBufSize, &fHttRxBufChunks[c]);
		if (rc != kIOReturnSuccess) goto fail;
		memset(fHttRxBufChunks[c].va, 0, fHttRxBufChunks[c].size);
	}
	rc = fIcnss->allocDma(20480u, &fHttFragDescDma);
	if (rc != kIOReturnSuccess) goto fail;
	for (uint32_t c = 0u; c < kWcnHttTxBufChunkCount; ++c) {
		rc = fIcnss->allocDma((size_t)kWcnHttTxBufsPerChunk * kWcnCeBufSize, &fHttTxBufChunks[c]);
		if (rc != kIOReturnSuccess) goto fail;
		memset(fHttTxBufChunks[c].va, 0, fHttTxBufChunks[c].size);
	}
	rc = fIcnss->allocDma((size_t)kWcnMgmtTxSlots * kWcnCeBufSize, &fMgmtTxBufDma);
	if (rc != kIOReturnSuccess) goto fail;

	memset(fHttRxRingDma.va, 0, fHttRxRingDma.size);
	memset(fHttRxIdxDma.va, 0, fHttRxIdxDma.size);
	memset(fHttFragDescDma.va, 0, fHttFragDescDma.size);
	memset(fMgmtTxBufDma.va, 0, fMgmtTxBufDma.size);

	{
		uint64_t *paddrs = (uint64_t *)fHttRxRingDma.va;
		for (uint32_t i = 0u; i < kWcnHttRxFillLevel; ++i) {
			uint32_t chunk = i / kWcnHttRxBufsPerChunk;
			uint32_t slot  = i % kWcnHttRxBufsPerChunk;
			paddrs[i] = fHttRxBufChunks[chunk].iova + (uint64_t)slot * kWcnCeBufSize;
		}
		fHttRxWriteIdx = kWcnHttRxFillLevel;
		wcnPutLe32((uint8_t *)fHttRxIdxDma.va, fHttRxWriteIdx);
		wcnDmaWriteBarrier();
	}

	/* 2. HTT_H2T_MSG_TYPE_VERSION_REQ on CE4 (UL) -> wait HTT_T2H_MSG_TYPE_VERSION_CONF on CE1 (DL). */
	{
		uint8_t msg[64];
		uint32_t mlen = 0u;
		if (!ioQcomWcnEncodeHttVerReq(msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}
		bool gotVer = waitFlag(&fHttVerReady, 3000u);
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htt-ver result=%d ver=%u.%u\n",
		    gotVer ? kIOReturnSuccess : kIOReturnTimeout,
		    (unsigned)fHttVerMajor, (unsigned)fHttVerMinor);
		if (!gotVer) {
			rc = kIOReturnTimeout;
			goto fail;
		}

		/* 3. HTT_H2T_MSG_TYPE_FRAG_DESC_BANK_CFG (64-bit, continuous_frag_desc=true on WCN3990). */
		if (!ioQcomWcnEncodeHttFragDescBankCfg64(fHttFragDescDma.iova,
		    (uint16_t)(kWcnHttFragDescCount - 1u), msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		/* 4. HTT_H2T_MSG_TYPE_RX_RING_CFG (64-bit, enables WCN3990 MAC RXDMA). */
		if (!ioQcomWcnEncodeHttRxRingCfg64(fHttRxIdxDma.iova, fHttRxRingDma.iova,
		    (uint16_t)kWcnHttRxRingEntries, (uint16_t)kWcnHttRxFillLevel,
		    msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		/* 5. HTT_H2T_MSG_TYPE_AGGR_CFG (ampdu=64, amsdu=3). */
		if (!ioQcomWcnEncodeHttAggrCfg(64u, 3u, msg, (uint32_t)sizeof(msg), &mlen) ||
		    (rc = htcSend(fHttEid, 4u, msg, mlen)) != kIOReturnSuccess) {
			goto fail;
		}

		IOLockLock(fStateLock);
		fHttRxCfgSent = true;
		IOLockUnlock(fStateLock);
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htt-rx-cfg result=0 ring-iova=%#llx entries=%u\n",
		    (unsigned long long)fHttRxRingDma.iova, kWcnHttRxRingEntries);
	}
	return kIOReturnSuccess;

fail:
	SWEET_LOG_ERROR("SWEET WIFI: planID=W3b phase=htt-rx-cfg result=%d ring-iova=%#llx entries=%u\n",
	    rc, (unsigned long long)fHttRxRingDma.iova, kWcnHttRxRingEntries);
	return rc;
}

IOReturn
IOQcomWcn3990::sendHttTxFrame(const uint8_t *frame, uint32_t len, uint8_t pktType,
    uint8_t extTid, bool noEncrypt, uint16_t offchanFreq, uint16_t *msduIdOut)
{
	if (!frame || len == 0u || len > 1600u || !fHttTxBufChunks[0].va || !fHttFragDescDma.va ||
	    fHttEid == 0u || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	if (fPipes[4].initialized) serviceCePipe(4u);

	uint32_t slot = kWcnHttTxSlots;
	for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
		IOLockLock(fTxLock);
		uint32_t start = fHttTxNextSlot;
		for (uint32_t n = 0u; n < kWcnHttTxSlots; ++n) {
			uint32_t cand = (start + n) & (kWcnHttTxSlots - 1u);
			uint32_t w = cand >> 6;
			uint64_t bit = 1ULL << (cand & 63u);
			if ((fHttTxInFlightBits[w] & bit) == 0ULL) {
				fHttTxInFlightBits[w] |= bit;
				fHttTxInFlightCount++;
				fHttTxNextSlot = (cand + 1u) & (kWcnHttTxSlots - 1u);
				fHttTxIdle = false;
				if (fHttTxInFlightCount >= kWcnHttTxSlots) {
					fHttTxHasSpace = false;
				}
				slot = cand;
				break;
			}
		}
		if (slot >= kWcnHttTxSlots) {
			fHttTxHasSpace = false;
		}
		IOLockUnlock(fTxLock);
		if (slot < kWcnHttTxSlots || attempt == 1u) break;
		/* Event-driven backpressure on HTT_T2H_TX_COMPL_IND (zero IOSleep). */
		(void)waitFlag(&fHttTxHasSpace, 20u);
		if (fPipes[4].initialized) serviceCePipe(4u);
	}
	if (slot >= kWcnHttTxSlots) return kIOReturnNoSpace;
	if (msduIdOut) *msduIdOut = (uint16_t)slot;

	uint32_t txChunk = slot / kWcnHttTxBufsPerChunk;
	uint32_t txOff   = slot % kWcnHttTxBufsPerChunk;
	uint8_t *bufVa   = (uint8_t *)fHttTxBufChunks[txChunk].va + (size_t)txOff * kWcnCeBufSize;
	uint64_t bufIova = fHttTxBufChunks[txChunk].iova + (uint64_t)txOff * kWcnCeBufSize;
	memcpy(bufVa, frame, len);

	uint64_t fragOrBufPaddr = bufIova;
	if (pktType != kWcnHttTxPktTypeMgmt) {
		uint8_t *ext = (uint8_t *)fHttFragDescDma.va + (size_t)slot * kWcnHttFragDescSize64;
		memset(ext, 0, kWcnHttFragDescSize64);
		/* struct htt_msdu_ext_desc_64: frags[0] starts at byte 24 (tword_addr: paddr_lo, paddr_hi, len_16). */
		wcnPutLe32(ext + 24u, (uint32_t)(bufIova & 0xffffffffULL));
		wcnPutLe16(ext + 28u, (uint16_t)((bufIova >> 32) & 0xffffULL));
		wcnPutLe16(ext + 30u, (uint16_t)len);
		fragOrBufPaddr = fHttFragDescDma.iova + (uint64_t)slot * kWcnHttFragDescSize64;
	}
	wcnDmaWriteBarrier();

	uint8_t httPayload[128];
	uint32_t httLen = 0u;
	if (!ioQcomWcnEncodeHttTxFrm64(0u, pktType, extTid, noEncrypt, (uint16_t)slot,
	    fragOrBufPaddr, 0xffffu, offchanFreq, frame, len,
	    httPayload, (uint32_t)sizeof(httPayload), &httLen)) {
		IOLockLock(fTxLock);
		uint32_t w = slot >> 6;
		uint64_t bit = 1ULL << (slot & 63u);
		if ((fHttTxInFlightBits[w] & bit) != 0ULL) {
			fHttTxInFlightBits[w] &= ~bit;
			if (fHttTxInFlightCount > 0u) fHttTxInFlightCount--;
		}
		fHttTxHasSpace = (fHttTxInFlightCount < kWcnHttTxSlots);
		if (fHttTxInFlightCount == 0u) fHttTxIdle = true;
		IOLockUnlock(fTxLock);
		return kIOReturnBadArgument;
	}
	IOReturn rc = htcSend(fHttEid, 4u, httPayload, httLen);
	if (rc != kIOReturnSuccess) {
		IOLockLock(fTxLock);
		uint32_t w = slot >> 6;
		uint64_t bit = 1ULL << (slot & 63u);
		if ((fHttTxInFlightBits[w] & bit) != 0ULL) {
			fHttTxInFlightBits[w] &= ~bit;
			if (fHttTxInFlightCount > 0u) fHttTxInFlightCount--;
		}
		fHttTxHasSpace = (fHttTxInFlightCount < kWcnHttTxSlots);
		if (fHttTxInFlightCount == 0u) fHttTxIdle = true;
		IOLockUnlock(fTxLock);
		return rc;
	}
	__atomic_fetch_add(&fDataTxSubmitted, 1u, __ATOMIC_RELAXED);
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::sendEthernetFrame(const uint8_t *ethFrame, uint32_t len, bool noEncrypt, uint16_t *msduIdOut)
{
	if (!ethFrame || len < 14u || len > 1522u) return kIOReturnBadArgument;
	if (!noEncrypt) {
		IOLockLock(fStateLock);
		bool canTx = (fStaState == kWcnStaRun);
		IOLockUnlock(fStateLock);
		if (!canTx) return kIOReturnNotReady;
	}
	/* Match ath10k_htt_tx_get_tid: QoS Best-Effort TID 0 for normal data on QoS peer,
	 * NON_QOS for unencrypted EAPOL handshake frames. */
	uint8_t tid = noEncrypt ? kWcnHttTxExtTidNonQos : 0u;
	return sendHttTxFrame(ethFrame, len, kWcnHttTxPktTypeEth, tid, noEncrypt, 0u, msduIdOut);
}

IOReturn
IOQcomWcn3990::sendMgmtFrame(const uint8_t *frame, uint32_t len, uint16_t freqMhz)
{
	if (!frame || len < 24u || len > 1536u || !fMgmtTxBufDma.va ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	if (fSvcInfo.hasMgmtTxWmi) {
		uint32_t descId = __atomic_fetch_add(&fMgmtTxNextSlot, 1u, __ATOMIC_RELAXED);
		uint32_t slot = descId % kWcnMgmtTxSlots;
		uint8_t *va = (uint8_t *)fMgmtTxBufDma.va + (size_t)slot * kWcnCeBufSize;
		uint64_t iova = fMgmtTxBufDma.iova + (uint64_t)slot * kWcnCeBufSize;
		memcpy(va, frame, len);
		wcnDmaWriteBarrier();

		uint8_t tlv[128];
		uint32_t tlvLen = 0u;
		if (!ioQcomWcnEncodeWmiMgmtTxSend(0u, descId, freqMhz, iova, frame, len,
		    tlv, (uint32_t)sizeof(tlv), &tlvLen)) {
			return kIOReturnBadArgument;
		}
		return wmiSendCmd(kWcnWmiCmdMgmtTxSend, tlv, tlvLen);
	}
	return sendHttTxFrame(frame, len, kWcnHttTxPktTypeMgmt, kWcnHttTxExtTidMgmt, true, freqMhz);
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
