/*
 * Qualcomm SM8150 WCN3990 Core Lifecycle, WMI Events & STA State Machine (IOQcomWcn3990) — W5.5c.
 */
#include "IOQcomWcn3990Internal.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#if !defined(SWEET_ICNSS_HOST_TEST)
#include <sys/sysctl.h>
#endif

/* ---- IOQcomWcn3990 Driver Implementation ---- */

IOQcomWcn3990::IOQcomWcn3990(void)
    : fIcnss(NULL),
      fStateLock(IOLockAlloc()),
      fBssLock(IOLockAlloc()),
      fTxLock(IOLockAlloc()),
      fWaitLock(IOSimpleLockAlloc()),
      fCeCtrlWorkCall(thread_call_allocate(&IOQcomWcn3990::ceCtrlWorkTrampoline, (thread_call_param_t)this)),
      fCeDataWorkCall(thread_call_allocate(&IOQcomWcn3990::ceDataWorkTrampoline, (thread_call_param_t)this)),
      fCeCtrlPendingMask(0u),
      fCeDataPendingMask(0u),
      fStopping(false),
      fStopped(false),
      fDataRxZeroCopy(0u),
      fHostChunkCount(0u),
      fHttRxWriteIdx(0u),
      fHttTxInFlightCount(0u),
      fHttTxNextSlot(0u),
      fHttTxIdle(true),
      fHttTxHasSpace(true),
      fMgmtTxNextSlot(0u),
      fMgmtSeqNum(1u),
      fScanNextId(1u),
      fRuntimeActive(false),
      fCeReady(false),
      fHtcReady(false),
      fHtcSuspendComplete(false),
      fHtcCredits(0u),
      fHtcCreditSize(0u),
      fConnRespValid(false),
      fConnRespSvc(0u),
      fConnRespStatus(0u),
      fConnRespEid(0u),
      fWmiEid(0u),
      fHttEid(0u),
      fHttVerReady(false),
      fHttVerMajor(0u),
      fHttVerMinor(0u),
      fHttRxCfgSent(false),
      fHttT2hCount(0u),
      fHttLastT2hType(0u),
      fWmiCredits(0u),
      fWmiHasCredits(false),
      fWmiSvcReady(false),
      fWmiReady(false),
      fVdevCreated(false),
      fScanInProgress(false),
      fScanStarted(false),
      fScanCompleted(false),
      fScanHwDone(false),
      fScanAborted(false),
      fActiveScanId(0u),
      fLastScanDoneMs(0ULL),
      fScanReason(0u),
      fW3bReady(false),
      fCeIrqs(0u),
      fCeRxFrames(0u),
      fCeTxFrames(0u),
      fMgmtRxCount(0u),
      fWmiEvMgmtRaw(0u),
      fMgmtDecodeFail(0u),
      fMgmtParseFail(0u),
      fWmiEvScanCnt(0u),
      fWmiEvChanInfoCnt(0u),
      fChanInfoErr(0u),
      fChanInfoLastNf(0),
      fChanInfoMaxCyc(0u),
      fChanInfoMaxClr(0u),
      fChanInfoSumRxFrm(0u),
      fChanInfoSumTxFrm(0u),
      fChan2gNf(0),
      fChan2gMaxClr(0u),
      fChan2gSumRxFrm(0u),
      fChan2gSumTxFrm(0u),
      fChan5gNf(0),
      fChan5gMaxClr(0u),
      fChan5gSumRxFrm(0u),
      fChan5gSumTxFrm(0u),
      fChanMacClkMhz(0u),
      fWmiEvOtherCnt(0u),
      fWmiLastOtherEvId(0u),
      fWmiOtherEvUnique(0u),
      fPostScanWrapIs(0u),
      fPostScanRawIsMask(0u),
      fCe4PostSrri(0u),
      fCe4PostWrIdx(0u),
      fHttPostIdx(0u),
      fHttPostNonZero(0u),
      fWmiEvPhyErrCnt(0u),
      fSvcExtSeen(false),
      fSvcExtConcCfg(0u),
      fSvcExtFwCfg(0u),
      fSvcExtVerExt(0u),
      fRegCcStatus(0u),
      fRegCcAlpha2(0u),
      fRegCcN2g(0u),
      fRegCcN5g(0u),
      fRegCcSeen(false),
      fPassiveScanTried(false),
      fPdevStatsReady(false),
      fBssCount(0u),
      fStaState(kWcnStaInit),
      fVdevStarted(false),
      fVdevStartRespOk(false),
      fVdevStartRespSeen(false),
      fVdevStoppedSeen(false),
      fPeerCreated(false),
      fPeerMapSeen(false),
      fPeerUnmapSeen(false),
      fMgmtTxComplSeen(false),
      fApPeerId(0xffffu),
      fAuthRespSeen(false),
      fAuthRespStatus(0xffffu),
      fAssocRespSeen(false),
      fAssocRespStatus(0xffffu),
      fAssocAid(0u),
      fSecIndSeen(false),
      fSecIndCount(0u),
      fJoinFreqMhz(0u),
      fJoinSecured(false),
      fJoinUseSha256(false),
      fJoinUseSae(false),
      fJoinPmfActive(false),
      fJoinRsnIeLen(0u),
      fJoinPtkReady(false),
      fJoinGtkLen(0u),
      fJoinGtkIdx(0u),
      fJoinGtkReady(false),
      fJoinIgtkId(0u),
      fJoinIgtkReady(false),
      fSaeCommitRx(false),
      fSaeAntiClogRx(false),
      fSaeConfirmRx(false),
      fSaeCommitStatus(0xffffu),
      fSaeConfirmStatus(0xffffu),
      fSaeTokenLen(0u),
      fSaePeerSendConfirm(0u),
      fJoinM4Sent(false),
      fJoinM4MsduId(0xffffu),
      fJoinM4TxDone(false),
      fJoinVdevUp(false),
      fPendingM1Len(0u),
      fJoinM1Rx(0u),
      fJoinM1Deferred(0u),
      fJoinM2Tx(0u),
      fJoinM3Rx(0u),
      fJoinM3MicFail(0u),
      fJoinM1KeyVer(0u),
      fJoinKeyDescVer(kWpaKeyInfoVerHmacSha1),
      fKeysInstalled(false),
      fWantPowerSave(false),
      fPowerSaveActive(false),
      fPsTransitions(0u),
      fLastRssiEvDbm(0),
      fLastRssiEvMs(0ULL),
      fDataTxSubmitted(0u),
      fDataTxCompleted(0u),
      fDataTxErrors(0u),
      fDataRxDelivered(0u),
      fDataRxDropped(0u),
      fEapolRxCount(0u),
      fEapolTxCount(0u),
      fRxDataCb(NULL),
      fRxDataCtx(NULL),
      fLinkCb(NULL),
      fLinkCtx(NULL)
{
	memset(&fRriDma, 0, sizeof(fRriDma));
	memset(fPipes, 0, sizeof(fPipes));
	memset(fCeRxByPipe, 0, sizeof(fCeRxByPipe));
	memset(&fHttRxRingDma, 0, sizeof(fHttRxRingDma));
	memset(&fHttRxIdxDma, 0, sizeof(fHttRxIdxDma));
	memset(fHttRxBufChunks, 0, sizeof(fHttRxBufChunks));
	memset(&fHttFragDescDma, 0, sizeof(fHttFragDescDma));
	memset(fHttTxBufChunks, 0, sizeof(fHttTxBufChunks));
	memset(fHttTxInFlightBits, 0, sizeof(fHttTxInFlightBits));
	memset(&fMgmtTxBufDma, 0, sizeof(fMgmtTxBufDma));
	memset(fHostChunksDma, 0, sizeof(fHostChunksDma));
	memset(fHostChunks, 0, sizeof(fHostChunks));
	memset(fWlanMac, 0, sizeof(fWlanMac));
	memset(fHtcSeq, 0, sizeof(fHtcSeq));
	memset(&fSvcInfo, 0, sizeof(fSvcInfo));
	memset(&fReadyInfo, 0, sizeof(fReadyInfo));
	memset(fChanChainNf, 0, sizeof(fChanChainNf));
	memset(fWmiOtherEvIds, 0, sizeof(fWmiOtherEvIds));
	memset(&fPdevStats, 0, sizeof(fPdevStats));
	memset(fBssList, 0, sizeof(fBssList));
	memset(&fJoinedBss, 0, sizeof(fJoinedBss));
	memset(fJoinBssid, 0, sizeof(fJoinBssid));
	memset(fJoinPmk, 0, sizeof(fJoinPmk));
	memset(fJoinRsnIe, 0, sizeof(fJoinRsnIe));
	memset(fJoinSnonce, 0, sizeof(fJoinSnonce));
	memset(fJoinPtk, 0, sizeof(fJoinPtk));
	memset(fJoinGtk, 0, sizeof(fJoinGtk));
	memset(fJoinIgtk, 0, sizeof(fJoinIgtk));
	memset(fJoinIgtkIpn, 0, sizeof(fJoinIgtkIpn));
	memset(fSaePeerScalar, 0, sizeof(fSaePeerScalar));
	memset(fSaePeerElemX, 0, sizeof(fSaePeerElemX));
	memset(fSaePeerElemY, 0, sizeof(fSaePeerElemY));
	memset(fSaeToken, 0, sizeof(fSaeToken));
	memset(fSaePeerConfirm, 0, sizeof(fSaePeerConfirm));
	memset(fCeCtrlRxScratch, 0, sizeof(fCeCtrlRxScratch));
	memset(fCeDataRxScratch, 0, sizeof(fCeDataRxScratch));
	memset(fHttRxEthScratch, 0, sizeof(fHttRxEthScratch));
	memset(fEapolPlainScratch, 0, sizeof(fEapolPlainScratch));
	memset(&fCtrlBssScratch, 0, sizeof(fCtrlBssScratch));
	memset(fWaitEpochs, 0, sizeof(fWaitEpochs));
	memset(fWaitChans, 0, sizeof(fWaitChans));
}

IOQcomWcn3990::~IOQcomWcn3990(void)
{
	stop();
	if (fCeCtrlWorkCall) { thread_call_free(fCeCtrlWorkCall); fCeCtrlWorkCall = NULL; }
	if (fCeDataWorkCall) { thread_call_free(fCeDataWorkCall); fCeDataWorkCall = NULL; }
	if (fWaitLock)       { IOSimpleLockFree(fWaitLock);       fWaitLock       = NULL; }
	if (fTxLock)         { IOLockFree(fTxLock);               fTxLock         = NULL; }
	if (fBssLock)        { IOLockFree(fBssLock);              fBssLock        = NULL; }
	if (fStateLock)      { IOLockFree(fStateLock);            fStateLock      = NULL; }
}

void
IOQcomWcn3990::resolveWaitTarget(const bool *flag, WcnWaitDomain *domOut, IOLock **lockOut) const
{
	WcnWaitDomain dom = kWcnWaitCtrl;
	IOLock *lk = fStateLock;
	if (flag == &fWmiHasCredits || flag == &fHttTxIdle || flag == &fHttTxHasSpace) {
		dom = kWcnWaitTx;
		lk  = fTxLock;
	} else if (flag == &fScanCompleted || flag == &fScanHwDone) {
		dom = kWcnWaitScan;
		lk  = fStateLock;
	} else if (flag == &fPeerMapSeen || flag == &fPeerUnmapSeen ||
	           flag == &fVdevStartRespSeen || flag == &fVdevStoppedSeen ||
	           flag == &fAuthRespSeen || flag == &fAssocRespSeen ||
	           flag == &fSaeCommitRx || flag == &fSaeConfirmRx ||
	           flag == &fJoinM4Sent || flag == &fJoinM4TxDone ||
	           flag == &fSecIndSeen || flag == &fMgmtTxComplSeen) {
		dom = kWcnWaitJoin;
		lk  = fStateLock;
	}
	if (domOut) *domOut = dom;
	if (lockOut) *lockOut = lk;
}

void
IOQcomWcn3990::wakeWaiters(WcnWaitDomain domain)
{
	if (!fWaitLock || (uint32_t)domain >= kWcnWaitCount) return;
	uint32_t idx = (uint32_t)domain;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
	fWaitEpochs[idx]++;
	IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
	thread_wakeup((event_t)&fWaitChans[idx]);
}

void
IOQcomWcn3990::wakeAllWaiters(void)
{
	for (uint32_t i = 0u; i < kWcnWaitCount; ++i) {
		wakeWaiters((WcnWaitDomain)i);
	}
}

bool
IOQcomWcn3990::waitFlag(const bool *flag, uint32_t timeoutMs)
{
	if (!flag || !fStateLock || !fTxLock || !fWaitLock) return false;
	WcnWaitDomain dom = kWcnWaitCtrl;
	IOLock *domLock = fStateLock;
	resolveWaitTarget(flag, &dom, &domLock);
	uint32_t idx = (uint32_t)dom;

	uint64_t deadline = 0ULL, stepAbs = 0ULL;
	clock_interval_to_deadline(timeoutMs, NSEC_PER_MSEC, &deadline);
	clock_interval_to_deadline(100u, NSEC_PER_MSEC, &stepAbs);
	uint64_t now0 = mach_absolute_time();
	stepAbs = (stepAbs > now0) ? (stepAbs - now0) : 1ULL;

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		uint32_t seen = fWaitEpochs[idx];
		IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);

		IOLockLock(domLock);
		bool hit = *flag;
		IOLockUnlock(domLock);
		bool stopping = __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
		if (hit) return true;
		if (stopping) return false;

		uint64_t now = mach_absolute_time();
		if (now >= deadline) return false;

		saved = IOSimpleLockLockDisableInterrupt(fWaitLock);
		if (fWaitEpochs[idx] == seen) {
			uint64_t rem  = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&fWaitChans[idx], THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSimpleLockUnlockEnableInterrupt(fWaitLock, saved);
		}
	}
}

void
IOQcomWcn3990::emitLinkEvent(WcnLinkEventType ev, int32_t statusOrReason)
{
	WcnLinkEventFn cb = NULL;
	void *ctx = NULL;
	if (fStateLock) {
		IOLockLock(fStateLock);
		cb  = fLinkCb;
		ctx = fLinkCtx;
		IOLockUnlock(fStateLock);
	}
	if (cb) cb(ctx, ev, statusOrReason);
}

void
IOQcomWcn3990::recordScanBss(const WcnScanBss &bss)
{
	uint64_t nowMs = wcnNowMs();
	/* Keep associated AP RSSI fresh from live Beacons/ProbeResps (zero lock nesting: fStateLock then fBssLock). */
	bool notifyRssi = false;
	int16_t notifyRssiDbm = 0;
	if (fStateLock && bss.rssiDbm < 0) {
		IOLockLock(fStateLock);
		if (fStaState >= kWcnStaAssoc && memcmp(fJoinedBss.bssid, bss.bssid, 6u) == 0) {
			fJoinedBss.rssiDbm    = bss.rssiDbm;
			fJoinedBss.lastSeenMs = nowMs;
			if (fStaState == kWcnStaRun && !fPowerSaveActive) {
				int32_t delta = (int32_t)bss.rssiDbm - (int32_t)fLastRssiEvDbm;
				if (delta < 0) delta = -delta;
				uint64_t elapsed = (nowMs >= fLastRssiEvMs) ? (nowMs - fLastRssiEvMs) : 0ULL;
				if (fLastRssiEvMs == 0ULL ||
				    (elapsed >= 3000ULL && (delta >= 3 || elapsed >= 15000ULL))) {
					fLastRssiEvDbm = bss.rssiDbm;
					fLastRssiEvMs  = nowMs;
					notifyRssi     = true;
					notifyRssiDbm  = bss.rssiDbm;
				}
			}
		}
		IOLockUnlock(fStateLock);
	}
	if (notifyRssi) {
		emitLinkEvent(kWcnLinkEvRssiChanged, (int32_t)notifyRssiDbm);
	}
	IOLockLock(fBssLock);
	for (uint32_t i = 0u; i < fBssCount; ++i) {
		if (memcmp(fBssList[i].bssid, bss.bssid, 6u) == 0) {
			fBssList[i].seenCount++;
			fBssList[i].lastSeenMs = nowMs;
			if (bss.rssiDbm > fBssList[i].rssiDbm) fBssList[i].rssiDbm = bss.rssiDbm;
			if (bss.fromProbeResp) fBssList[i].fromProbeResp = true;
			if (bss.dtimPeriod >= 1u && bss.dtimPeriod <= 16u) fBssList[i].dtimPeriod = bss.dtimPeriod;
			if (bss.ssidLen == 0u) fBssList[i].hiddenBeacon = true;
			if (bss.hasHt && !fBssList[i].hasHt) {
				fBssList[i].hasHt        = true;
				fBssList[i].htCapInfo    = bss.htCapInfo;
				fBssList[i].htSecOffset  = bss.htSecOffset;
				fBssList[i].htStaWidth40 = bss.htStaWidth40;
				fBssList[i].htMaxNss     = bss.htMaxNss;
			}
			if (bss.hasVht && !fBssList[i].hasVht) {
				fBssList[i].hasVht        = true;
				fBssList[i].vhtCapInfo    = bss.vhtCapInfo;
				fBssList[i].vhtOpWidth    = bss.vhtOpWidth;
				fBssList[i].vhtCenterSeg0 = bss.vhtCenterSeg0;
				fBssList[i].vhtRxMcsMap   = bss.vhtRxMcsMap;
				fBssList[i].vhtTxMcsMap   = bss.vhtTxMcsMap;
			}
			bool revealed = false;
			if (fBssList[i].ssidLen == 0u && bss.ssidLen > 0u) {
				fBssList[i].ssidLen = bss.ssidLen;
				memcpy(fBssList[i].ssid, bss.ssid, sizeof(fBssList[i].ssid));
				memcpy(fBssList[i].ssidRaw, bss.ssidRaw, bss.ssidLen);
				/* Also adopt Probe Response IEs (which contain the revealed SSID IE!). */
				if (bss.ieLen > 0u) {
					fBssList[i].ieLen = bss.ieLen;
					memcpy(fBssList[i].ies, bss.ies, bss.ieLen);
				}
				if (bss.security != kWcnSecOpen) fBssList[i].security = bss.security;
				revealed = true;
			} else if ((bss.ssidLen > 0u || fBssList[i].ssidLen == 0u) && bss.ieLen > fBssList[i].ieLen) {
				fBssList[i].ieLen = bss.ieLen;
				memcpy(fBssList[i].ies, bss.ies, bss.ieLen);
			}
			IOLockUnlock(fBssLock);
			if (revealed) {
				SWEET_LOG_INFO(
				    "SWEET WIFI: planID=W3b phase=scan-bss-reveal idx=%u ch=%u(%uMHz) rssi=%ddBm sec=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=\"%s\"\n",
				    i, (unsigned)bss.channel, (unsigned)bss.freqMhz, (int)bss.rssiDbm,
				    ioQcomWcnSecurityName(bss.security),
				    bss.bssid[0], bss.bssid[1], bss.bssid[2],
				    bss.bssid[3], bss.bssid[4], bss.bssid[5], bss.ssid);
			}
			return;
		}
	}
	if (fBssCount < kWcnMaxScanBss) {
		fBssList[fBssCount] = bss;
		fBssList[fBssCount].hiddenBeacon = (bss.ssidLen == 0u);
		fBssList[fBssCount].seenCount  = 1u;
		fBssList[fBssCount].lastSeenMs = nowMs;
		uint32_t idx = fBssCount++;
		IOLockUnlock(fBssLock);
		if (idx < 24u) {
			SWEET_LOG_INFO(
			    "SWEET WIFI: planID=W3b phase=scan-bss idx=%u ch=%u(%uMHz) rssi=%ddBm sec=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x ssid=\"%s\"\n",
			    idx, (unsigned)bss.channel, (unsigned)bss.freqMhz, (int)bss.rssiDbm,
			    ioQcomWcnSecurityName(bss.security),
			    bss.bssid[0], bss.bssid[1], bss.bssid[2],
			    bss.bssid[3], bss.bssid[4], bss.bssid[5],
			    bss.ssidLen ? bss.ssid : "<hidden>");
		}
		return;
	}
	IOLockUnlock(fBssLock);
}

void
IOQcomWcn3990::pruneStaleScanBss(const uint16_t *scannedFreqs, uint32_t scannedCount, bool passive, uint64_t nowMs)
{
	if (!fBssLock || !fStateLock) return;
	uint8_t joinedBssid[6];
	bool hasJoined = false;
	IOLockLock(fStateLock);
	hasJoined = (fStaState == kWcnStaRun);
	if (hasJoined) memcpy(joinedBssid, fJoinBssid, 6u);
	IOLockUnlock(fStateLock);

	uint32_t evicted = 0u, remain = 0u;
	IOLockLock(fBssLock);
	uint32_t dst = 0u;
	for (uint32_t i = 0u; i < fBssCount; ++i) {
		const WcnScanBss &b = fBssList[i];
		bool isJoined = (hasJoined && memcmp(b.bssid, joinedBssid, 6u) == 0);
		uint64_t ageMs = (nowMs >= b.lastSeenMs) ? (nowMs - b.lastSeenMs) : 0ULL;
		bool onScannedChan = false;
		if (!passive && scannedFreqs && scannedCount > 0u) {
			for (uint32_t c = 0u; c < scannedCount; ++c) {
				if (scannedFreqs[c] == b.freqMhz) {
					onScannedChan = true;
					break;
				}
			}
		}
		bool stale = !isJoined && ((onScannedChan && ageMs > 15000ULL) || ageMs > 45000ULL);
		if (stale) {
			evicted++;
		} else {
			if (dst != i) fBssList[dst] = fBssList[i];
			dst++;
		}
	}
	fBssCount = dst;
	remain    = dst;
	IOLockUnlock(fBssLock);
	if (evicted > 0u) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=scan-prune evicted=%u remain=%u\n", evicted, remain);
	}
}

void
IOQcomWcn3990::handleWmiEventRx(const uint8_t *payload, uint32_t len)
{
	if (!payload || len < 4u) return;
	uint32_t evId = wcnLe32(payload) & 0x00ffffffu;
	const uint8_t *tlv = payload + 4u;
	uint32_t tlvLen = len - 4u;

	if (evId == kWcnWmiEvServiceReady) {
		WcnWmiSvcReadyInfo info;
		if (ioQcomWcnDecodeWmiSvcReady(tlv, tlvLen, &info)) {
			IOLockLock(fStateLock);
			fSvcInfo     = info;
			fWmiSvcReady = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitCtrl);
		}
	} else if (evId == kWcnWmiEvReady) {
		WcnWmiReadyInfo info;
		if (ioQcomWcnDecodeWmiReady(tlv, tlvLen, &info)) {
			IOLockLock(fStateLock);
			fReadyInfo = info;
			fWmiReady  = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitCtrl);
		}
	} else if (evId == kWcnWmiEvMgmtRx) {
		__atomic_fetch_add(&fWmiEvMgmtRaw, 1u, __ATOMIC_RELAXED);
		WcnWmiMgmtRxMeta meta;
		if (ioQcomWcnDecodeWmiMgmtRx(tlv, tlvLen, &meta)) {
			__atomic_fetch_add(&fMgmtRxCount, 1u, __ATOMIC_RELAXED);
			int16_t rssiDbm = (int16_t)((int32_t)meta.snr - 95);
			uint16_t freqMhz = ioQcomWcnChannelToFreq(meta.channelMhz);
			uint8_t ftype = (meta.bufLen >= 2u) ? (uint8_t)((meta.frame[0] >> 2) & 0x3u) : 0xffu;
			uint8_t fsub  = (meta.bufLen >= 2u) ? (uint8_t)((meta.frame[0] >> 4) & 0xfu) : 0xffu;
			if (ftype == 0u && (fsub == 8u || fsub == 5u)) {
				if (ioQcomWcnParseBeaconOrProbe(meta.frame, meta.bufLen,
				    freqMhz, rssiDbm, &fCtrlBssScratch)) {
					recordScanBss(fCtrlBssScratch);
				} else {
					__atomic_fetch_add(&fMgmtParseFail, 1u, __ATOMIC_RELAXED);
				}
			} else if (ftype == 0u && fsub == 11u) {
				uint8_t bssid[6];
				IOLockLock(fStateLock);
				memcpy(bssid, fJoinBssid, 6u);
				IOLockUnlock(fStateLock);
				if (meta.bufLen >= 30u && wcnLe16(meta.frame + 24u) == kWpaAuthAlgSae) {
					WcnSaeParsedAuth saeRx;
					if (ioQcomSaeParseAuthFrame(meta.frame, meta.bufLen, bssid, &saeRx)) {
						IOLockLock(fStateLock);
						if (saeRx.hasAntiClogToken) {
							fSaeCommitStatus = saeRx.status;
							fSaeTokenLen = saeRx.tokenLen;
							if (saeRx.tokenLen > 0u) memcpy(fSaeToken, saeRx.token, saeRx.tokenLen);
							fSaeAntiClogRx = true;
							fSaeCommitRx   = true;
						} else if (saeRx.hasCommit) {
							fSaeCommitStatus = saeRx.status;
							memcpy(fSaePeerScalar, saeRx.peerScalar, 32u);
							memcpy(fSaePeerElemX,  saeRx.peerElemX,  32u);
							memcpy(fSaePeerElemY,  saeRx.peerElemY,  32u);
							fSaeAntiClogRx = false;
							fSaeCommitRx   = true;
						} else if (saeRx.hasConfirm) {
							fSaeConfirmStatus   = saeRx.status;
							fSaePeerSendConfirm = saeRx.peerSendConfirm;
							memcpy(fSaePeerConfirm, saeRx.peerConfirm, 32u);
							fSaeConfirmRx = true;
						} else if (saeRx.authSeq == kWpaSaeSeqCommit) {
							fSaeCommitStatus = saeRx.status;
							fSaeAntiClogRx   = false;
							fSaeCommitRx     = true;
						} else if (saeRx.authSeq == kWpaSaeSeqConfirm) {
							fSaeConfirmStatus = saeRx.status;
							fSaeConfirmRx     = true;
						}
						IOLockUnlock(fStateLock);
						wakeWaiters(kWcnWaitJoin);
					}
				} else {
					uint16_t authSeq = 0u, st = 0xffffu;
					if (ioQcomWcnParseAuthResp(meta.frame, meta.bufLen, bssid, &authSeq, &st) &&
					    authSeq == 2u) {
						IOLockLock(fStateLock);
						fAuthRespStatus = st;
						fAuthRespSeen   = true;
						IOLockUnlock(fStateLock);
						wakeWaiters(kWcnWaitJoin);
					}
				}
			} else if (ftype == 0u && (fsub == 1u || fsub == 3u)) {
				uint16_t st = 0xffffu, aid = 0u;
				uint8_t bssid[6];
				IOLockLock(fStateLock);
				memcpy(bssid, fJoinBssid, 6u);
				IOLockUnlock(fStateLock);
				if (ioQcomWcnParseAssocResp(meta.frame, meta.bufLen, bssid, &st, &aid)) {
					IOLockLock(fStateLock);
					fAssocRespStatus = st;
					fAssocAid        = aid;
					fAssocRespSeen   = true;
					IOLockUnlock(fStateLock);
					wakeWaiters(kWcnWaitJoin);
				}
			} else if (ftype == 0u && (fsub == 10u || fsub == 12u) && meta.bufLen >= 26u) {
				bool matched = false;
				bool bcastDrop = false;
				bool bcastDa = ((meta.frame[4] & 1u) != 0u);
				bool checkBip = false;
				uint8_t igtk[16];
				uint16_t igtkId = 0u;
				uint16_t reason = wcnLe16(meta.frame + 24u);
				IOLockLock(fStateLock);
				if (fStaState >= kWcnStaAuth && memcmp(meta.frame + 16u, fJoinBssid, 6u) == 0) {
					if (bcastDa && fJoinPmfActive && fJoinIgtkReady) {
						memcpy(igtk, fJoinIgtk, 16u);
						igtkId   = fJoinIgtkId;
						checkBip = true;
					} else {
						fStaState = kWcnStaInit;
						fLastRssiEvDbm = 0;
						fLastRssiEvMs  = 0ULL;
						matched = true;
					}
				}
				IOLockUnlock(fStateLock);
				if (checkBip) {
					if (ioQcomWpaVerifyBipCmac128(igtk, igtkId, meta.frame, meta.bufLen)) {
						IOLockLock(fStateLock);
						if (fStaState >= kWcnStaAuth && memcmp(meta.frame + 16u, fJoinBssid, 6u) == 0) {
							fStaState = kWcnStaInit;
							fLastRssiEvDbm = 0;
							fLastRssiEvMs  = 0ULL;
							matched   = true;
						}
						IOLockUnlock(fStateLock);
					} else {
						bcastDrop = true;
					}
					memset(igtk, 0, sizeof(igtk));
				}
				if (bcastDrop) {
					SWEET_LOG_INFO("SWEET WIFI: planID=W7c phase=pmf-bip-drop sub=%u reason=%u len=%u\n",
					    (unsigned)fsub, (unsigned)reason, meta.bufLen);
				}
				if (matched) {
					SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=ap-deauth sub=%u reason=%u\n",
					    (unsigned)fsub, (unsigned)reason);
					emitLinkEvent(kWcnLinkEvLinkDown, (int32_t)reason);
					wakeWaiters(kWcnWaitJoin);
				}
			} else {
				__atomic_fetch_add(&fMgmtParseFail, 1u, __ATOMIC_RELAXED);
			}
		} else {
			__atomic_fetch_add(&fMgmtDecodeFail, 1u, __ATOMIC_RELAXED);
		}
	} else if (evId == kWcnWmiEvVdevStartResp) {
		uint32_t vid = 0u, st = 0xffffffffu;
		if (ioQcomWcnDecodeWmiVdevStartResp(tlv, tlvLen, &vid, &st)) {
			IOLockLock(fStateLock);
			fVdevStartRespOk   = (st == 0u);
			fVdevStartRespSeen = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (evId == kWcnWmiEvVdevStopped) {
		IOLockLock(fStateLock);
		fVdevStoppedSeen = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitJoin);
	} else if (evId == kWcnWmiEvPeerStaKickout) {
		uint8_t kmac[6];
		if (ioQcomWcnDecodeWmiPeerKickout(tlv, tlvLen, kmac)) {
			bool matched = false;
			IOLockLock(fStateLock);
			if (fStaState >= kWcnStaAssoc && memcmp(kmac, fJoinBssid, 6u) == 0) {
				fStaState = kWcnStaInit;
				matched = true;
			}
			IOLockUnlock(fStateLock);
			if (matched) {
				SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=peer-kickout\n");
				emitLinkEvent(kWcnLinkEvLinkDown, 4);
				wakeWaiters(kWcnWaitJoin);
			}
		}
	} else if (evId == kWcnWmiEvMgmtTxCompl) {
		uint32_t descId = 0u, st = 0u;
		(void)ioQcomWcnDecodeWmiMgmtTxCompl(tlv, tlvLen, &descId, &st);
		IOLockLock(fStateLock);
		fMgmtTxComplSeen = true;
		IOLockUnlock(fStateLock);
		wakeWaiters(kWcnWaitJoin);
	} else if (evId == kWcnWmiEvScan) {
		__atomic_fetch_add(&fWmiEvScanCnt, 1u, __ATOMIC_RELAXED);
		uint32_t evType = 0u, reason = 0u, freq = 0u;
		if (ioQcomWcnDecodeWmiScanEvent(tlv, tlvLen, &evType, &reason, &freq)) {
			bool wake = false;
			IOLockLock(fStateLock);
			if ((evType & kWcnWmiScanEvStarted) != 0u) {
				fScanStarted = true;
			}
			if ((evType & (kWcnWmiScanEvCompleted | kWcnWmiScanEvStartFailed)) != 0u) {
				fScanReason    = reason;
				fScanCompleted = true;
				fScanHwDone    = true;
				wake = true;
			}
			IOLockUnlock(fStateLock);
			if (wake) wakeWaiters(kWcnWaitScan);
		}
	} else if (evId == kWcnWmiEvChanInfo) {
		__atomic_fetch_add(&fWmiEvChanInfoCnt, 1u, __ATOMIC_RELAXED);
		uint32_t pos = 0u;
		while (pos + 4u <= tlvLen) {
			uint16_t clen = wcnLe16(tlv + pos + 0u);
			uint16_t ctag = wcnLe16(tlv + pos + 2u);
			pos += 4u;
			if (pos + (uint32_t)clen > tlvLen) break;
			if (ctag == kWcnWmiTagChanInfoEv && clen >= 24u) {
				const uint8_t *cv = tlv + pos;
				uint32_t cerr  = wcnLe32(cv +  0u);
				uint32_t cfreq = wcnLe32(cv +  4u);
				int32_t  cnf   = (int32_t)wcnLe32(cv + 12u);
				uint32_t cclr  = wcnLe32(cv + 16u);
				uint32_t ccyc  = wcnLe32(cv + 20u);
				uint32_t crxf  = (clen >= 36u) ? wcnLe32(cv + 32u) : 0u;
				uint32_t ctxf  = (clen >= 48u) ? wcnLe32(cv + 44u) : 0u;
				uint32_t cclk  = (clen >= 52u) ? wcnLe32(cv + 48u) : 0u;
				int32_t  cnf0  = (clen >= 60u) ? (int32_t)wcnLe32(cv + 56u) : 0;
				int32_t  cnf1  = (clen >= 64u) ? (int32_t)wcnLe32(cv + 60u) : 0;
				IOLockLock(fStateLock);
				if (cerr != 0u) fChanInfoErr = cerr;
				if (cnf != 0) fChanInfoLastNf = cnf;
				if (cnf0 != 0) fChanChainNf[0] = cnf0;
				if (cnf1 != 0) fChanChainNf[1] = cnf1;
				if (ccyc > fChanInfoMaxCyc) fChanInfoMaxCyc = ccyc;
				if (cclr > fChanInfoMaxClr) fChanInfoMaxClr = cclr;
				if (cclk != 0u) fChanMacClkMhz = cclk;
				/* rx_frame_count is cumulative in wmi_chan_info_event_fixed_param (wmi_unified.h:21636). */
				if (crxf > fChanInfoSumRxFrm) fChanInfoSumRxFrm = crxf;
				fChanInfoSumTxFrm += ctxf;
				if (cfreq >= 2400u && cfreq < 5000u) {
					if (cnf != 0) fChan2gNf = cnf;
					if (cclr > fChan2gMaxClr) fChan2gMaxClr = cclr;
					if (crxf > fChan2gSumRxFrm) fChan2gSumRxFrm = crxf;
					fChan2gSumTxFrm += ctxf;
				} else if (cfreq >= 5000u) {
					if (cnf != 0) fChan5gNf = cnf;
					if (cclr > fChan5gMaxClr) fChan5gMaxClr = cclr;
					if (crxf > fChan5gSumRxFrm) fChan5gSumRxFrm = crxf;
					fChan5gSumTxFrm += ctxf;
				}
				IOLockUnlock(fStateLock);
				break;
			}
			pos += (uint32_t)clen;
		}
	} else if (evId == kWcnWmiEvUpdateStats) {
		WcnWmiPdevStats ps;
		if (ioQcomWcnDecodeWmiPdevStats(tlv, tlvLen, &ps)) {
			IOLockLock(fStateLock);
			fPdevStats      = ps;
			fPdevStatsReady = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitCtrl);
		}
	} else if (evId == kWcnWmiEvRegChanListCc) {
		if (tlvLen >= 60u) {
			uint16_t rlen = wcnLe16(tlv + 0u);
			if ((uint32_t)rlen >= 56u && 4u + (uint32_t)rlen <= tlvLen) {
				const uint8_t *rv = tlv + 4u;
				IOLockLock(fStateLock);
				fRegCcStatus = wcnLe32(rv +  0u);
				fRegCcAlpha2 = wcnLe32(rv +  8u);
				fRegCcN2g    = wcnLe32(rv + 48u);
				fRegCcN5g    = wcnLe32(rv + 52u);
				fRegCcSeen   = true;
				IOLockUnlock(fStateLock);
			}
		}
	} else if (evId == kWcnWmiEvPhyErr) {
		__atomic_fetch_add(&fWmiEvPhyErrCnt, 1u, __ATOMIC_RELAXED);
	} else if (evId == kWcnWmiEvSvcReadyExt) {
		if (tlvLen >= 12u) {
			uint16_t elen = wcnLe16(tlv + 0u);
			if ((uint32_t)elen >= 8u && 4u + (uint32_t)elen <= tlvLen) {
				const uint8_t *ev = tlv + 4u;
				IOLockLock(fStateLock);
				fSvcExtConcCfg = wcnLe32(ev + 0u);
				fSvcExtFwCfg   = wcnLe32(ev + 4u);
				/* wmi_ppe_threshold is 36 B at +8 -> mpdu_density @ +48, max_bssid @ +52, fw_build_vers_ext @ +56. */
				fSvcExtVerExt  = (elen >= 60u) ? wcnLe32(ev + 56u) : 0u;
				fSvcExtSeen    = true;
				IOLockUnlock(fStateLock);
			}
		}
	} else {
		__atomic_fetch_add(&fWmiEvOtherCnt, 1u, __ATOMIC_RELAXED);
		__atomic_store_n(&fWmiLastOtherEvId, evId, __ATOMIC_RELAXED);
		IOLockLock(fStateLock);
		bool seen = false;
		for (uint32_t i = 0u; i < fWmiOtherEvUnique; ++i) {
			if (fWmiOtherEvIds[i] == evId) { seen = true; break; }
		}
		if (!seen && fWmiOtherEvUnique < 4u) {
			fWmiOtherEvIds[fWmiOtherEvUnique++] = evId;
		}
		IOLockUnlock(fStateLock);
	}
}

IOReturn
IOQcomWcn3990::allocHostMemChunks(const WcnWmiSvcReadyInfo &svc)
{
	freeHostMemChunks();
	for (uint32_t i = 0u; i < svc.numMemReqs && i < 8u; ++i) {
		const WcnWmiHostMemReq &req = svc.memReqs[i];
		uint32_t units = req.numUnits;
		if ((req.numUnitInfo & 0x4u) != 0u || (req.numUnitInfo & 0x1u) != 0u) {
			units = kWcnTargetNumPeers + 1u;
		} else if ((req.numUnitInfo & 0x2u) != 0u) {
			units = kWcnTargetNumVdevs + 1u;
		}
		if (units == 0u || req.unitSize == 0u) continue;
		uint64_t total = (uint64_t)units * (uint64_t)req.unitSize;
		if (total > 2u * 1024u * 1024u) {
			freeHostMemChunks();
			return kIOReturnNoMemory;
		}
		while (units > 0u) {
			if (fHostChunkCount >= kWcnMaxHostMemChunks) {
				freeHostMemChunks();
				return kIOReturnNoSpace;
			}
			uint32_t maxUnits = kWcnMaxHostMemChunkBytes / req.unitSize;
			if (maxUnits == 0u) maxUnits = 1u;
			uint32_t take = (units < maxUnits) ? units : maxUnits;
			uint32_t byteLen = take * req.unitSize;
			size_t allocLen = ((size_t)byteLen + 4095u) & ~((size_t)4095u);
			IOQcomIcnssDmaBuf &dm = fHostChunksDma[fHostChunkCount];
			IOReturn rc = fIcnss->allocDma(allocLen, &dm);
			if (rc != kIOReturnSuccess) {
				freeHostMemChunks();
				return rc;
			}
			memset(dm.va, 0, dm.size);
			wcnDmaWriteBarrier();
			fHostChunks[fHostChunkCount].reqId = req.reqId;
			fHostChunks[fHostChunkCount].iova  = (uint32_t)(dm.iova & 0xffffffffULL);
			fHostChunks[fHostChunkCount].size  = byteLen;
			fHostChunkCount++;
			units -= take;
		}
	}
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::freeHostMemChunks(void)
{
	if (!fIcnss) {
		fHostChunkCount = 0u;
		return;
	}
	for (uint32_t i = 0u; i < fHostChunkCount; ++i) {
		fIcnss->freeDma(&fHostChunksDma[i]);
	}
	memset(fHostChunks, 0, sizeof(fHostChunks));
	fHostChunkCount = 0u;
}

IOReturn
IOQcomWcn3990::bringupCore(IOQcomICNSS *icnss)
{
	if (!icnss || !fStateLock || !fBssLock || !fTxLock || !fWaitLock ||
	    !fCeCtrlWorkCall || !fCeDataWorkCall) {
		return kIOReturnBadArgument;
	}
	fIcnss = icnss;
	__atomic_store_n(&fStopping, false, __ATOMIC_RELEASE);
	__atomic_store_n(&fStopped, false, __ATOMIC_RELEASE);

	uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	(void)icnss->copyWlanMac(mac);
	memcpy(fWlanMac, mac, 6u);

	/* 1. Initialize WCN3990 Copy Engines (RRI + CE0..CE4, CE8..CE11 + GICv3 IRQs). */
	IOReturn rc = initCopyEngines();
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=ce-init result=%d rri-iova=%#llx pipes=%u\n",
	    rc, (unsigned long long)fRriDma.iova, kWcnCeActivePipeCount);
	if (rc != kIOReturnSuccess) return rc;

	/* 2. Wait event-driven for HTC_MSG_READY_ID (1) on CE2. */
	bool gotHtc = waitFlag(&fHtcReady, 4000u);
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htc-ready result=%d credits=%u credit-sz=%u irqs=%u\n",
	    gotHtc ? kIOReturnSuccess : kIOReturnTimeout,
	    (unsigned)fHtcCredits, (unsigned)fHtcCreditSize,
	    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED));
	if (!gotHtc) {
		stop();
		return kIOReturnTimeout;
	}

	/* 3. Connect HTT_DATA (0x0300) and WMI_CONTROL (0x0100) services over HTC EP0 (CE0). */
	auto connectSvc = [&](uint16_t svcId, uint8_t *eidOut) -> IOReturn {
		IOLockLock(fStateLock);
		fConnRespValid  = false;
		fConnRespSvc    = 0u;
		fConnRespStatus = 0xffu;
		fConnRespEid    = 0u;
		IOLockUnlock(fStateLock);

		uint16_t connFlags = (svcId == kWcnHtcSvcWmiControl)
		    ? (uint16_t)(((uint32_t)(fHtcCredits & 0xffu)) << 8)
		    : 0x0008u; /* ATH10K_HTC_CONN_FLAGS_DISABLE_CREDIT_FLOW_CTRL */
		uint8_t msg[8];
		memset(msg, 0, sizeof(msg));
		wcnPutLe16(msg + 0u, kWcnHtcMsgConnectSvc);
		wcnPutLe16(msg + 2u, svcId);
		wcnPutLe16(msg + 4u, connFlags);
		IOReturn src = htcSend(0u, 0u, msg, sizeof(msg));
		if (src != kIOReturnSuccess) return src;
		if (!waitFlag(&fConnRespValid, 3000u)) return kIOReturnTimeout;
		if (fConnRespSvc != svcId || fConnRespStatus != 0u || fConnRespEid == 0u) {
			return kIOReturnError;
		}
		if (eidOut) *eidOut = fConnRespEid;
		return kIOReturnSuccess;
	};

	uint8_t httEid = 0u, wmiEid = 0u;
	IOReturn httRc = connectSvc(kWcnHtcSvcHttData, &httEid);
	fHttEid = (httRc == kIOReturnSuccess) ? httEid : 0u;
	IOReturn wmiConnRc = connectSvc(kWcnHtcSvcWmiControl, &wmiEid);
	fWmiEid = (wmiConnRc == kIOReturnSuccess) ? wmiEid : 0u;
	IOLockLock(fTxLock);
	fWmiCredits    = (wmiConnRc == kIOReturnSuccess) ? (uint32_t)fHtcCredits : 0u;
	fWmiHasCredits = (fWmiCredits > 0u);
	IOLockUnlock(fTxLock);
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=htc-connect result=%d wmi-eid=%u htt-eid=%u\n",
	    wmiConnRc, (unsigned)fWmiEid, (unsigned)fHttEid);
	if (wmiConnRc != kIOReturnSuccess) {
		stop();
		return wmiConnRc;
	}

	/* 4. Send HTC_MSG_SETUP_COMPLETE_EX_ID (5) on CE0. */
	uint8_t setupMsg[12];
	memset(setupMsg, 0, sizeof(setupMsg));
	wcnPutLe16(setupMsg + 0u, kWcnHtcMsgSetupCompleteEx);
	rc = htcSend(0u, 0u, setupMsg, sizeof(setupMsg));
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	/* 5. Wait for WMI_TLV_SERVICE_READY_EVENTID (0x0001). */
	bool gotSvc = waitFlag(&fWmiSvcReady, 5000u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=wmi-svc-ready result=%d fw=%#x chains=%u mem-reqs=%u reorder=%u mgmt=%u/%u svc=%#x/%#x/%#x\n",
	    gotSvc ? kIOReturnSuccess : kIOReturnTimeout,
	    fSvcInfo.fwBuildVers, fSvcInfo.numRfChains, fSvcInfo.numMemReqs,
	    fSvcInfo.hasRxFullReorder ? 1u : 0u,
	    fSvcInfo.hasMgmtTxWmi ? 1u : 0u, fSvcInfo.hasMgmtTxHtt ? 1u : 0u,
	    fSvcInfo.svcBitmap[0], fSvcInfo.svcBitmap[1], fSvcInfo.svcBitmap[2]);
	if (!gotSvc) {
		stop();
		return kIOReturnTimeout;
	}

	/* 6. Allocate firmware host_memory_chunks (32-bit Stage-1 IOVA) & send WMI_TLV_INIT_CMDID. */
	rc = allocHostMemChunks(fSvcInfo);
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET WIFI: planID=W3b phase=wmi-mem-alloc result=%d\n", rc);
		stop();
		return rc;
	}
	uint32_t chainMask = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 3u)
	    ? ((1u << fSvcInfo.numRfChains) - 1u) : 0x3u;
	WcnHeapBuf tlvBuf(1024u);
	if (!tlvBuf.ptr) {
		stop();
		return kIOReturnNoMemory;
	}
	uint32_t initLen = 0u;
	if (!ioQcomWcnEncodeWmiInit(fHostChunks, fHostChunkCount, fSvcInfo.hasRxFullReorder,
	    tlvBuf.ptr, 512u, &initLen, chainMask)) {
		stop();
		return kIOReturnBadArgument;
	}
	rc = wmiSendCmd(kWcnWmiCmdInit, tlvBuf.ptr, initLen);
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	bool gotReady = waitFlag(&fWmiReady, 5000u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=wmi-ready result=%d status=%u chunks=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    gotReady ? kIOReturnSuccess : kIOReturnTimeout,
	    fReadyInfo.status, fHostChunkCount,
	    fReadyInfo.mac[0], fReadyInfo.mac[1], fReadyInfo.mac[2],
	    fReadyInfo.mac[3], fReadyInfo.mac[4], fReadyInfo.mac[5]);
	if (!gotReady || fReadyInfo.status != 0u) {
		stop();
		return gotReady ? kIOReturnError : kIOReturnTimeout;
	}

	/* 6a. Initialize 64-bit HTT (VERSION_REQ -> FRAG_DESC_BANK_CFG -> RX_RING_CFG -> AGGR_CFG). */
	rc = setupHtt();
	if (rc != kIOReturnSuccess) {
		stop();
		return rc;
	}

	/* 6b. Configure PDEV RF chains, PMF/BW/ANI/TXPWR + ath10k_regd_update. */
	auto sendPdevParam = [&](uint32_t pid, uint32_t pval) -> IOReturn {
		uint8_t pt[16];
		uint32_t pl = 0u;
		if (!ioQcomWcnEncodeWmiPdevSetParam(pid, pval, pt, (uint32_t)sizeof(pt), &pl)) {
			return kIOReturnBadArgument;
		}
		return wmiSendCmd(kWcnWmiCmdPdevSetParam, pt, pl);
	};
	uint32_t pdevOk = 0u;
	if (sendPdevParam(kWcnWmiPdevParamPmfQos, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamDynamicBw, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxChainMask, chainMask) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamRxChainMask, chainMask) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamArpAcOvr, 0u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamAniEnable, 1u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamBurstEnable, 0u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxPower2g, 40u) == kIOReturnSuccess) pdevOk++;
	if (sendPdevParam(kWcnWmiPdevParamTxPower5g, 40u) == kIOReturnSuccess) pdevOk++;

	uint32_t chanLen = 0u;
	if (!ioQcomWcnEncodeWmiScanChanList(kDefaultScanFreqsMhz, kWcnScanChanCount,
	    tlvBuf.ptr, (uint32_t)tlvBuf.len, &chanLen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdScanChanList, tlvBuf.ptr, chanLen)) != kIOReturnSuccess) {
		stop();
		return (rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument;
	}
	{
		uint32_t rd = (fSvcInfo.eepromRd != 0u && (fSvcInfo.eepromRd & 0x8000u) == 0u)
		    ? (fSvcInfo.eepromRd & 0xfffu) : 0x0060u;
		uint32_t ctl = (rd == 0x0060u) ? 0xffu : 0x10u;
		uint8_t rdTlv[28];
		uint32_t rdLen = 0u;
		if (ioQcomWcnEncodeWmiPdevSetRegdomain(rd, ctl, ctl, rdTlv, (uint32_t)sizeof(rdTlv), &rdLen) &&
		    wmiSendCmd(kWcnWmiCmdPdevSetRegdomain, rdTlv, rdLen) == kIOReturnSuccess) {
			pdevOk++;
		}
		SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=pdev-cfg result=%d chains=%#x rd=%#x ctl=%#x ee=%#x ok=%u/10\n",
		    (pdevOk == 10u) ? kIOReturnSuccess : kIOReturnTimeout, chainMask, rd, ctl, fSvcInfo.eepromRd, pdevOk);
	}

	/* 7. Create STA VDEV 0 + ath10k_add_interface params (TX_ENCAP/NSS/STA_PS/RTS). */
	uint8_t vdevTlv[32];
	uint32_t vdevLen = 0u;
	if (!ioQcomWcnEncodeWmiVdevCreate(0u, mac, vdevTlv, (uint32_t)sizeof(vdevTlv), &vdevLen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdVdevCreate, vdevTlv, vdevLen)) != kIOReturnSuccess) {
		stop();
		return (rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument;
	}
	fVdevCreated = true;
	{
		uint8_t vp[16];
		uint32_t vpl = 0u;
		uint32_t nss = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 2u) ? fSvcInfo.numRfChains : 2u;
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamTxEncapType, kWcnRxDecapEthernet, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamNss, nss, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 0u /* RX_WAKE_POLICY */, 0u /* WAKE */, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 1u /* TX_WAKE_THRESHOLD */, 2u, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 2u /* PSPOLL_COUNT */, 0u, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiStaPsParam(0u, 3u /* INACTIVITY_TIME */, 200u, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdStaPsParam, vp, vpl);
		}
		if (ioQcomWcnEncodeWmiVdevSetParam(0u, kWcnWmiVdevParamRtsThresh, 0x92bu, vp, (uint32_t)sizeof(vp), &vpl)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevSetParam, vp, vpl);
		}
	}
	return kIOReturnSuccess;
}

void
IOQcomWcn3990::cancelScan(void)
{
	if (!fStateLock) return;
	bool woke = false;
	IOLockLock(fStateLock);
	if (fScanInProgress && !fScanAborted) {
		fScanAborted   = true;
		fScanCompleted = true;
		woke = true;
	}
	IOLockUnlock(fStateLock);
	if (woke) wakeWaiters(kWcnWaitScan);
}

IOReturn
IOQcomWcn3990::triggerScan(const uint16_t *freqsMhz, uint32_t count,
    const uint8_t *ssid, uint32_t ssidLen, bool passive)
{
	if (!fVdevCreated || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
	if (ssidLen > 32u) ssidLen = 32u;
	bool hasDirected = (ssid != NULL && ssidLen > 0u);
	const uint16_t *useFreqs = (freqsMhz && count > 0u) ? freqsMhz : kDefaultScanFreqsMhz;
	uint32_t useCount = (freqsMhz && count > 0u) ? count : kWcnScanChanCount;
	if (useCount > 64u) useCount = 64u;

	uint64_t nowMs = wcnNowMs();
	IOLockLock(fStateLock);
	bool connected = (fStaState == kWcnStaRun);
	IOLockUnlock(fStateLock);

	if (connected && !hasDirected) {
		/* Prevent wifid from hammering firmware with rapid back-to-back off-channel scans while connected! */
		IOLockLock(fBssLock);
		bool throttle = (fBssCount > 0u &&
		    fLastScanDoneMs > 0ULL && nowMs >= fLastScanDoneMs && (nowMs - fLastScanDoneMs) < 4000ULL);
		IOLockUnlock(fBssLock);
		if (throttle) {
			emitLinkEvent(kWcnLinkEvScanDone, 0);
			return kIOReturnSuccess;
		}
	}

	uint32_t scanId = __atomic_fetch_add(&fScanNextId, 1u, __ATOMIC_RELAXED);
	IOLockLock(fStateLock);
	connected       = (fStaState == kWcnStaRun);
	fScanInProgress = true;
	fScanStarted    = false;
	fScanCompleted  = false;
	fScanHwDone     = false;
	fScanAborted    = false;
	fActiveScanId   = scanId;
	fScanReason     = 0u;
	if (fStaState == kWcnStaInit) fStaState = kWcnStaScan;
	IOLockUnlock(fStateLock);

	WcnHeapBuf scanTlv(1024u);
	uint32_t scanLen = 0u;
	IOReturn rc = scanTlv.ptr ? kIOReturnBadArgument : kIOReturnNoMemory;
	if (!scanTlv.ptr ||
	    !ioQcomWcnEncodeWmiStartScan(0u, scanId, useFreqs, useCount, fWlanMac,
	    scanTlv.ptr, (uint32_t)scanTlv.len, &scanLen, passive, ssid, ssidLen, connected) ||
	    (rc = wmiSendCmd(kWcnWmiCmdStartScan, scanTlv.ptr, scanLen)) != kIOReturnSuccess) {
		IOLockLock(fStateLock);
		fScanInProgress = false;
		if (fStaState == kWcnStaScan) fStaState = kWcnStaInit;
		IOLockUnlock(fStateLock);
		return rc;
	}
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=scan-start result=0 chans=%u directed=%u conn=%u\n",
	    useCount, hasDirected ? 1u : 0u, connected ? 1u : 0u);

	bool scanDone = waitFlag(&fScanCompleted, 9000u);
	bool aborted = false;
	bool hwDone = false;
	IOLockLock(fStateLock);
	aborted = fScanAborted;
	hwDone  = fScanHwDone;
	IOLockUnlock(fStateLock);

	if (!hwDone && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		uint8_t stopTlv[24];
		uint32_t stopLen = 0u;
		if (ioQcomWcnEncodeWmiStopScan(0u, scanId, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen) &&
		    wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen) == kIOReturnSuccess) {
			/* Wait briefly event-driven for WMI_SCAN_EVENT_COMPLETED so next WMI cmd starts clean. */
			(void)waitFlag(&fScanHwDone, 500u);
		}
	}
	IOLockLock(fStateLock);
	fScanInProgress = false;
	if (fStaState == kWcnStaScan) fStaState = kWcnStaInit;
	IOLockUnlock(fStateLock);

	uint64_t doneMs = wcnNowMs();
	IOLockLock(fBssLock);
	fLastScanDoneMs = doneMs;
	IOLockUnlock(fBssLock);

	if (scanDone && !aborted) {
		pruneStaleScanBss(useFreqs, useCount, passive, doneMs);
	}

	IOLockLock(fBssLock);
	uint32_t bssCount = fBssCount;
	IOLockUnlock(fBssLock);
	IOLockLock(fStateLock);
	fW3bReady = (scanDone && !aborted) || (bssCount > 0u);
	IOLockUnlock(fStateLock);

	emitLinkEvent(kWcnLinkEvScanDone, aborted ? kIOReturnAborted : (scanDone ? 0 : kIOReturnTimeout));
	if (aborted) return kIOReturnAborted;
	return (scanDone || bssCount > 0u) ? kIOReturnSuccess : kIOReturnTimeout;
}

IOReturn
IOQcomWcn3990::leaveNetwork(void)
{
	if (!fVdevCreated) return kIOReturnSuccess;
	uint8_t bssid[6];
	bool hadPeer = false, hadVdevStart = false;
	uint16_t freq = 0u;
	IOLockLock(fStateLock);
	hadPeer          = fPeerCreated;
	hadVdevStart     = fVdevStarted;
	memcpy(bssid, fJoinBssid, 6u);
	freq             = fJoinFreqMhz;
	/* Immediately gate off BSD data TX before tearing down VDEV/peer! */
	fStaState        = kWcnStaInit;
	fMgmtTxComplSeen = false;
	fVdevStoppedSeen = false;
	fPeerUnmapSeen   = false;
	IOLockUnlock(fStateLock);

	bool deauthDone = false, flushed = false, unmapped = false, vstopped = false;
	uint64_t txRem = 0ULL;
	if (hadPeer || hadVdevStart) {
		/* 1. Drain any in-flight HTT data TX slots event-driven before VDEV/peer teardown. */
		(void)waitFlag(&fHttTxIdle, 300u);
		IOLockLock(fTxLock);
		txRem = (uint64_t)fHttTxInFlightCount;
		IOLockUnlock(fTxLock);
	}
	if (hadPeer && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		/* 2. Transmit Deauth and wait event-driven for WMI_MGMT_TX_COMPLETION_EVENT. */
		uint8_t deauth[32];
		uint32_t dlen = 0u;
		if (ioQcomWcnBuildDeauthFrame(bssid, fWlanMac, fMgmtSeqNum++, 3u /* DEAUTH_LEAVING */,
		    deauth, (uint32_t)sizeof(deauth), &dlen) &&
		    sendMgmtFrame(deauth, dlen, freq) == kIOReturnSuccess) {
			deauthDone = waitFlag(&fMgmtTxComplSeen, 300u);
		}
	}
	if (hadVdevStart) {
		/* 3. ath10k_bss_disassoc: bring VDEV down BEFORE peer delete & VDEV stop. */
		uint8_t tlv[16];
		uint32_t tlen = 0u;
		if (ioQcomWcnEncodeWmiVdevDown(0u, tlv, (uint32_t)sizeof(tlv), &tlen)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevDown, tlv, tlen);
		}
	}
	if (hadPeer) {
		/* 4. Flush all 17 TIDs then delete AP peer BEFORE WMI_VDEV_STOP (exact ath10k order!). */
		uint8_t ftlv[24];
		uint32_t ftlen = 0u;
		if (ioQcomWcnEncodeWmiPeerFlushTids(0u, bssid, 0x1ffffu,
		    ftlv, (uint32_t)sizeof(ftlv), &ftlen) &&
		    wmiSendCmd(kWcnWmiCmdPeerFlushTids, ftlv, ftlen) == kIOReturnSuccess) {
			flushed = true;
		}
		uint8_t tlv[24];
		uint32_t tlen = 0u;
		if (ioQcomWcnEncodeWmiPeerDelete(0u, bssid, tlv, (uint32_t)sizeof(tlv), &tlen) &&
		    wmiSendCmd(kWcnWmiCmdPeerDelete, tlv, tlen) == kIOReturnSuccess) {
			unmapped = waitFlag(&fPeerUnmapSeen, 1500u);
		}
	}
	if (hadVdevStart) {
		/* 5. ath10k_mac_op_unassign_vif_chanctx: stop VDEV AFTER peer is unmapped! */
		uint8_t tlv[16];
		uint32_t tlen = 0u;
		if (ioQcomWcnEncodeWmiVdevStop(0u, tlv, (uint32_t)sizeof(tlv), &tlen) &&
		    wmiSendCmd(kWcnWmiCmdVdevStop, tlv, tlen) == kIOReturnSuccess) {
			vstopped = waitFlag(&fVdevStoppedSeen, 1500u);
		}
	}

	IOLockLock(fStateLock);
	fStaState      = kWcnStaInit;
	fVdevStarted   = false;
	fPeerCreated   = false;
	fPeerMapSeen   = false;
	fApPeerId      = 0xffffu;
	fJoinSecured   = false;
	fJoinUseSha256 = false;
	fJoinUseSae    = false;
	fJoinPmfActive = false;
	fJoinPtkReady  = false;
	fJoinGtkReady  = false;
	fJoinIgtkReady = false;
	fJoinIgtkId    = 0u;
	fSaeCommitRx      = false;
	fSaeAntiClogRx    = false;
	fSaeConfirmRx     = false;
	fSaeCommitStatus  = 0xffffu;
	fSaeConfirmStatus = 0xffffu;
	fSaeTokenLen      = 0u;
	fSaePeerSendConfirm = 0u;
	fJoinM4Sent    = false;
	__atomic_store_n(&fJoinM4MsduId, (uint16_t)0xffffu, __ATOMIC_RELEASE);
	fJoinVdevUp    = false;
	fPendingM1Len  = 0u;
	fKeysInstalled = false;
	fPowerSaveActive = false;
	fLastRssiEvDbm   = 0;
	fLastRssiEvMs    = 0ULL;
	memset(&fJoinedBss, 0, sizeof(fJoinedBss));
	memset(fJoinBssid, 0, sizeof(fJoinBssid));
	memset(fJoinPmk, 0, sizeof(fJoinPmk));
	memset(fJoinPtk, 0, sizeof(fJoinPtk));
	memset(fJoinGtk, 0, sizeof(fJoinGtk));
	memset(fJoinIgtk, 0, sizeof(fJoinIgtk));
	memset(fJoinIgtkIpn, 0, sizeof(fJoinIgtkIpn));
	memset(fSaePeerScalar, 0, sizeof(fSaePeerScalar));
	memset(fSaePeerElemX, 0, sizeof(fSaePeerElemX));
	memset(fSaePeerElemY, 0, sizeof(fSaePeerElemY));
	memset(fSaeToken, 0, sizeof(fSaeToken));
	memset(fSaePeerConfirm, 0, sizeof(fSaePeerConfirm));
	IOLockUnlock(fStateLock);

	if (hadPeer || hadVdevStart) {
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W4a phase=sta-leave deauth=%u flush=%u unmap=%u vstop=%u txq=0x%llx\n",
		    deauthDone ? 1u : 0u, flushed ? 1u : 0u, unmapped ? 1u : 0u,
		    vstopped ? 1u : 0u, (unsigned long long)txRem);
		emitLinkEvent(kWcnLinkEvLinkDown, 0);
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::joinNetwork(const WcnJoinConfig &cfg)
{
	if (!fVdevCreated || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=not-ready\n",
		    kIOReturnNotReady);
		emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnNotReady);
		return kIOReturnNotReady;
	}
	if (!cfg.hasBssid && cfg.ssidLen == 0u) {
		SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=bad-arg\n",
		    kIOReturnBadArgument);
		emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnBadArgument);
		return kIOReturnBadArgument;
	}

	/* Cleanly leave any prior association first. */
	(void)leaveNetwork();

	/* Resolve target BSS from scan cache (heap scratch keeps joinNetwork stack tiny). */
	struct WcnJoinScratch {
		WcnScanBss  target;
		WcnSaeState sae;
		uint8_t     tlv[256];
		uint8_t     assocReq[256];
		uint8_t     saeFrame[256];
		uint8_t     pendM1[256];
	};
	WcnHeapBuf jbuf(sizeof(WcnJoinScratch));
	if (!jbuf.ptr) {
		emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnNoMemory);
		return kIOReturnNoMemory;
	}
	WcnJoinScratch *js = (WcnJoinScratch *)jbuf.ptr;
	WcnScanBss &target = js->target;
	bool found = false;
	memset(&target, 0, sizeof(target));
	IOLockLock(fBssLock);
	for (uint32_t i = 0u; i < fBssCount; ++i) {
		const WcnScanBss &b = fBssList[i];
		if (cfg.hasBssid && memcmp(b.bssid, cfg.bssid, 6u) == 0) {
			target = b;
			found = true;
			break;
		}
		if (!cfg.hasBssid && b.ssidLen == cfg.ssidLen &&
		    memcmp(b.ssidRaw, cfg.ssid, cfg.ssidLen) == 0) {
			if (!found || b.rssiDbm > target.rssiDbm) {
				target = b;
				found = true;
			}
		}
	}
	IOLockUnlock(fBssLock);

	if (!found && cfg.ssidLen > 0u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		/* Hidden-SSID on-demand directed probe before failing join! */
		(void)triggerScan(kDefaultScanFreqsMhz, kWcnScanChanCount, cfg.ssid, cfg.ssidLen, false);
		IOLockLock(fBssLock);
		for (uint32_t i = 0u; i < fBssCount; ++i) {
			const WcnScanBss &b = fBssList[i];
			if (cfg.hasBssid && memcmp(b.bssid, cfg.bssid, 6u) == 0) {
				target = b;
				found = true;
				break;
			}
			if (!cfg.hasBssid && b.ssidLen == cfg.ssidLen &&
			    memcmp(b.ssidRaw, cfg.ssid, cfg.ssidLen) == 0) {
				if (!found || b.rssiDbm > target.rssiDbm) {
					target = b;
					found = true;
				}
			}
		}
		IOLockUnlock(fBssLock);
	}

	if (found && target.ssidLen == 0u && cfg.ssidLen > 0u) {
		/* Hidden BSS matched by BSSID: adopt caller's SSID so PBKDF2 & AssocReq succeed! */
		uint8_t sl = (cfg.ssidLen <= 32u) ? cfg.ssidLen : 32u;
		target.ssidLen = sl;
		memcpy(target.ssidRaw, cfg.ssid, sl);
		memcpy(target.ssid, cfg.ssid, sl);
		target.ssid[sl] = '\0';
	}

	if (!found) {
		if (!cfg.hasBssid || cfg.freqMhz < 2412u) {
			SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=not-found slen=%u\n",
			    kIOReturnNotFound, (unsigned)cfg.ssidLen);
			emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnNotFound);
			return kIOReturnNotFound;
		}
		memcpy(target.bssid, cfg.bssid, 6u);
		target.freqMhz        = cfg.freqMhz;
		target.channel        = ioQcomWcnFreqToChannel(cfg.freqMhz);
		target.security       = cfg.security;
		target.ssidLen        = cfg.ssidLen;
		target.beaconInterval = 100u;
		if (cfg.ssidLen > 0u) {
			memcpy(target.ssidRaw, cfg.ssid, cfg.ssidLen);
			memcpy(target.ssid, cfg.ssid, cfg.ssidLen);
			target.ssid[cfg.ssidLen] = '\0';
		}
	}

	/* Wi-Fi Alliance WPA3 Transition Mode spec §3.3: prefer WPA3-SAE (AKM 8) + PMF
	 * whenever an AP advertises WPA2/3 and we have the raw passphrase. */
	bool useSae = (target.security == kWcnSecWpa3Sae) ||
	    (target.security == kWcnSecWpa23 && cfg.passphraseLen > 0u);
	bool secured = (target.security == kWcnSecWpa2 || target.security == kWcnSecWpa23 ||
	    target.security == kWcnSecWpa3Sae || cfg.hasPmk || cfg.passphraseLen > 0u);
	bool usePmf = secured && (useSae || target.hasPmfRequired || target.hasPmfCapable);
	uint8_t pmk[32];
	memset(pmk, 0, sizeof(pmk));
	uint8_t rsnIe[64];
	memset(rsnIe, 0, sizeof(rsnIe));
	uint32_t rsnIeLen = 0u;
	bool useSha256 = useSae || cfg.useSha256Akm || target.hasSha256Akm;
	if (secured) {
		if (useSae) {
			if (cfg.passphraseLen == 0u) {
				SWEET_LOG_INFO(
				    "SWEET WIFI: planID=W7c phase=sta-join-early result=%d reason=sae-nopass\n",
				    kIOReturnBadArgument);
				emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnBadArgument);
				return kIOReturnBadArgument;
			}
		} else {
			if (cfg.hasPmk) {
				memcpy(pmk, cfg.pmk, 32u);
			} else {
				if (!ioQcomWpaPbkdf2Sha1(cfg.passphrase, cfg.passphraseLen,
				    target.ssidRaw, target.ssidLen, pmk)) {
					SWEET_LOG_INFO(
					    "SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=pbkdf2 pass=%u slen=%u\n",
					    kIOReturnBadArgument, (unsigned)cfg.passphraseLen, (unsigned)target.ssidLen);
					emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnBadArgument);
					return kIOReturnBadArgument;
				}
			}
			if (!ioQcomWpaBuildRsnIe(useSha256, usePmf, rsnIe, (uint32_t)sizeof(rsnIe), &rsnIeLen,
			    false, target.hasPmfRequired, NULL)) {
				SWEET_LOG_INFO("SWEET WIFI: planID=W4a phase=sta-join-early result=%d reason=rsn\n",
				    kIOReturnBadArgument);
				emitLinkEvent(kWcnLinkEvAssocDone, kIOReturnBadArgument);
				return kIOReturnBadArgument;
			}
		}
	}

	uint8_t snonce[32];
#if !defined(SWEET_ICNSS_HOST_TEST)
	read_random(snonce, (unsigned int)sizeof(snonce));
#else
	for (uint32_t i = 0u; i < 32u; ++i) snonce[i] = (uint8_t)(0x41u + i);
#endif

	IOLockLock(fStateLock);
	fStaState          = kWcnStaAuth;
	fJoinedBss         = target;
	memcpy(fJoinBssid, target.bssid, 6u);
	fJoinFreqMhz       = target.freqMhz;
	fJoinSecured       = secured;
	fJoinUseSha256     = useSha256;
	fJoinUseSae        = useSae;
	fJoinPmfActive     = usePmf;
	memcpy(fJoinPmk, pmk, 32u);
	fJoinRsnIeLen      = rsnIeLen;
	if (rsnIeLen > 0u) memcpy(fJoinRsnIe, rsnIe, rsnIeLen);
	memcpy(fJoinSnonce, snonce, 32u);
	fVdevStartRespSeen = false;
	fVdevStartRespOk   = false;
	fPeerMapSeen       = false;
	fAuthRespSeen      = false;
	fAuthRespStatus    = 0xffffu;
	fAssocRespSeen     = false;
	fAssocRespStatus   = 0xffffu;
	fAssocAid          = 0u;
	fJoinPtkReady      = false;
	fPowerSaveActive   = false;
	fJoinGtkReady      = false;
	fJoinIgtkReady     = false;
	fJoinIgtkId        = 0u;
	memset(fJoinIgtk, 0, sizeof(fJoinIgtk));
	memset(fJoinIgtkIpn, 0, sizeof(fJoinIgtkIpn));
	fSaeCommitRx       = false;
	fSaeAntiClogRx     = false;
	fSaeConfirmRx      = false;
	fSaeCommitStatus   = 0xffffu;
	fSaeConfirmStatus  = 0xffffu;
	fSaeTokenLen       = 0u;
	fSaePeerSendConfirm = 0u;
	fJoinM4Sent        = false;
	__atomic_store_n(&fJoinM4MsduId, (uint16_t)0xffffu, __ATOMIC_RELEASE);
	fJoinVdevUp        = false;
	fPendingM1Len      = 0u;
	fJoinM1Rx          = 0u;
	fJoinM1Deferred    = 0u;
	fJoinM2Tx          = 0u;
	fJoinM3Rx          = 0u;
	fJoinM3MicFail     = 0u;
	fJoinM1KeyVer      = 0u;
	fKeysInstalled     = false;
	fSecIndSeen        = false;
	IOLockUnlock(fStateLock);
	uint32_t rxDropBefore = __atomic_load_n(&fDataRxDropped, __ATOMIC_RELAXED);
	memset(&js->sae, 0, sizeof(js->sae));

	uint8_t *tlv = js->tlv;
	uint32_t tlvCap = (uint32_t)sizeof(js->tlv);
	uint32_t tlen = 0u;
	IOReturn rc = kIOReturnError;
	uint32_t localChains = (fSvcInfo.numRfChains >= 1u && fSvcInfo.numRfChains <= 2u) ? fSvcInfo.numRfChains : 2u;
	WcnChanModeSel chanSel;
	ioQcomWcnSelectChannelMode(target, localChains, &chanSel);
	target.negotiatedRateMbps = chanSel.rateMbps;
	target.negotiatedBwMhz    = chanSel.bwMhz;
	target.negotiatedPhyMode  = chanSel.phyMode;
	IOLockLock(fStateLock);
	fJoinedBss.negotiatedRateMbps = chanSel.rateMbps;
	fJoinedBss.negotiatedBwMhz    = chanSel.bwMhz;
	fJoinedBss.negotiatedPhyMode  = chanSel.phyMode;
	IOLockUnlock(fStateLock);

	const uint8_t dtimPeriod = (target.dtimPeriod >= 1u && target.dtimPeriod <= 16u) ? target.dtimPeriod : 1u;
	bool applyDeferredPs = false;

	/* 1. WMI_PEER_CREATE for AP BSSID -> wait HTT PEER_MAP. */
	if (!ioQcomWcnEncodeWmiPeerCreate(0u, target.bssid, 0u, tlv, tlvCap, &tlen) ||
	    (rc = wmiSendCmd(kWcnWmiCmdPeerCreate, tlv, tlen)) != kIOReturnSuccess) {
		goto fail;
	}
	fPeerCreated = true;
	if (!waitFlag(&fPeerMapSeen, 2000u)) { rc = kIOReturnTimeout; goto fail; }

	/* 2. WMI_VDEV_START_REQUEST on target channel (with 40/80 MHz centerFreq1, phyMode, real DTIM & PMF) -> wait RESP. */
	if (!ioQcomWcnEncodeWmiVdevStart(0u, target.freqMhz, target.beaconInterval, dtimPeriod,
	    target.ssidRaw, target.ssidLen, tlv, tlvCap, &tlen,
	    chanSel.centerFreq1, chanSel.phyMode, chanSel.ht40Plus, usePmf) ||
	    (rc = wmiSendCmd(kWcnWmiCmdVdevStartRequest, tlv, tlen)) != kIOReturnSuccess) {
		goto fail;
	}
	if (!waitFlag(&fVdevStartRespSeen, 2000u) || !fVdevStartRespOk) {
		rc = fVdevStartRespSeen ? kIOReturnError : kIOReturnTimeout;
		goto fail;
	}
	fVdevStarted = true;

	/* 3. 802.11 Authentication: WPA3-SAE Dragonfly (alg=3, Commit + Confirm) or Open System (alg=0). */
	if (useSae) {
		uint8_t randEnt[32], maskEnt[32];
#if !defined(SWEET_ICNSS_HOST_TEST)
		read_random(randEnt, (unsigned int)sizeof(randEnt));
		read_random(maskEnt, (unsigned int)sizeof(maskEnt));
#else
		for (uint32_t i = 0u; i < 32u; ++i) {
			randEnt[i] = (uint8_t)(0x21u + i * 3u);
			maskEnt[i] = (uint8_t)(0x73u + i * 5u);
		}
#endif
		bool prepOk = ioQcomSaePrepareCommit(&js->sae, fWlanMac, target.bssid,
		    cfg.passphrase, cfg.passphraseLen, randEnt, maskEnt);
		memset(randEnt, 0, sizeof(randEnt));
		memset(maskEnt, 0, sizeof(maskEnt));
		if (!prepOk) {
			rc = kIOReturnBadArgument;
			goto fail;
		}
		uint32_t slen = 0u;
		if (!ioQcomSaeBuildCommitFrame(target.bssid, fWlanMac, fMgmtSeqNum++,
		    &js->sae, NULL, 0u, js->saeFrame, (uint32_t)sizeof(js->saeFrame), &slen) ||
		    (rc = sendMgmtFrame(js->saeFrame, slen, target.freqMhz)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!waitFlag(&fSaeCommitRx, 2000u)) {
			rc = kIOReturnTimeout;
			goto fail;
		}
		/* Handle AP Anti-Clogging Token (status 76) once per IEEE 802.11-2020 §12.4.8.6.4. */
		bool gotAntiClog = false;
		uint8_t acTok[64];
		uint32_t acTokLen = 0u;
		IOLockLock(fStateLock);
		if (fSaeAntiClogRx && fSaeCommitStatus == kWpaStatusAntiCloggingReq && fSaeTokenLen > 0u) {
			gotAntiClog = true;
			acTokLen = (fSaeTokenLen <= sizeof(acTok)) ? fSaeTokenLen : (uint32_t)sizeof(acTok);
			memcpy(acTok, fSaeToken, acTokLen);
			fSaeCommitRx     = false;
			fSaeAntiClogRx   = false;
			fSaeCommitStatus = 0xffffu;
		}
		IOLockUnlock(fStateLock);
		if (gotAntiClog) {
			if (!ioQcomSaeBuildCommitFrame(target.bssid, fWlanMac, fMgmtSeqNum++,
			    &js->sae, acTok, acTokLen, js->saeFrame, (uint32_t)sizeof(js->saeFrame), &slen) ||
			    (rc = sendMgmtFrame(js->saeFrame, slen, target.freqMhz)) != kIOReturnSuccess) {
				goto fail;
			}
			if (!waitFlag(&fSaeCommitRx, 2000u)) {
				rc = kIOReturnTimeout;
				goto fail;
			}
		}
		uint16_t commitSt = 0xffffu;
		bool antiClogAgain = false;
		uint8_t peerScalar[32], peerElemX[32], peerElemY[32];
		IOLockLock(fStateLock);
		commitSt      = fSaeCommitStatus;
		antiClogAgain = fSaeAntiClogRx;
		memcpy(peerScalar, fSaePeerScalar, 32u);
		memcpy(peerElemX,  fSaePeerElemX,  32u);
		memcpy(peerElemY,  fSaePeerElemY,  32u);
		IOLockUnlock(fStateLock);
		if (commitSt != kWpaStatusSuccess || antiClogAgain ||
		    !ioQcomSaeProcessPeerCommit(&js->sae, peerScalar, peerElemX, peerElemY)) {
			fAuthRespStatus = (commitSt != 0xffffu) ? commitSt : 1u;
			rc = kIOReturnNotPermitted;
			goto fail;
		}
		if (!ioQcomSaeBuildConfirmFrame(target.bssid, fWlanMac, fMgmtSeqNum++,
		    &js->sae, js->saeFrame, (uint32_t)sizeof(js->saeFrame), &slen) ||
		    (rc = sendMgmtFrame(js->saeFrame, slen, target.freqMhz)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!waitFlag(&fSaeConfirmRx, 2000u)) {
			rc = kIOReturnTimeout;
			goto fail;
		}
		uint16_t confSt = 0xffffu, peerSc = 0u;
		uint8_t peerConf[32];
		IOLockLock(fStateLock);
		confSt = fSaeConfirmStatus;
		peerSc = fSaePeerSendConfirm;
		memcpy(peerConf, fSaePeerConfirm, 32u);
		IOLockUnlock(fStateLock);
		if (confSt != kWpaStatusSuccess ||
		    !ioQcomSaeVerifyPeerConfirm(&js->sae, peerSc, peerConf)) {
			fAuthRespStatus = (confSt != 0xffffu) ? confSt : 1u;
			rc = kIOReturnNotPermitted;
			goto fail;
		}
		memcpy(pmk, js->sae.pmk, 32u);
		if (!ioQcomWpaBuildRsnIe(true, true, rsnIe, (uint32_t)sizeof(rsnIe), &rsnIeLen,
		    true, true, js->sae.pmkid)) {
			rc = kIOReturnBadArgument;
			goto fail;
		}
		IOLockLock(fStateLock);
		fAuthRespStatus = 0u;
		memcpy(fJoinPmk, pmk, 32u);
		fJoinRsnIeLen = rsnIeLen;
		memcpy(fJoinRsnIe, rsnIe, rsnIeLen);
		IOLockUnlock(fStateLock);
		ioQcomSaeZeroState(&js->sae);
	} else {
		uint8_t authReq[64];
		uint32_t alen = 0u;
		if (!ioQcomWcnBuildAuthReq(target.bssid, fWlanMac, fMgmtSeqNum++,
		    authReq, (uint32_t)sizeof(authReq), &alen) ||
		    (rc = sendMgmtFrame(authReq, alen, target.freqMhz)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!waitFlag(&fAuthRespSeen, 2000u) || fAuthRespStatus != 0u) {
			rc = fAuthRespSeen ? kIOReturnNotPermitted : kIOReturnTimeout;
			goto fail;
		}
	}

	/* 4. 802.11 Association Request -> wait Assoc Resp (status 0, AID). */
	IOLockLock(fStateLock);
	fStaState = kWcnStaAssoc;
	IOLockUnlock(fStateLock);
	{
		uint32_t alen = 0u;
		bool is5g = (target.freqMhz >= 5000u);
		if (!ioQcomWcnBuildAssocReq(target.bssid, fWlanMac, fMgmtSeqNum++,
		    target.ssidRaw, target.ssidLen, is5g,
		    secured ? rsnIe : NULL, secured ? rsnIeLen : 0u,
		    js->assocReq, (uint32_t)sizeof(js->assocReq), &alen,
		    chanSel.useVht, (uint8_t)localChains) ||
		    (rc = sendMgmtFrame(js->assocReq, alen, target.freqMhz)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!waitFlag(&fAssocRespSeen, 2000u) || fAssocRespStatus != 0u) {
			rc = fAssocRespSeen ? kIOReturnNotPermitted : kIOReturnTimeout;
			goto fail;
		}
	}

	/* 5. WMI_PEER_ASSOC + WMI_VDEV_UP + WMI_PEER_DUMMY_VAR=1 (ath10k mac.c:2845-2931).
	 *    Transition to HANDSHAKE before VDEV_UP so an immediate AP EAPOL M1 is never dropped! */
	if (secured) {
		IOLockLock(fStateLock);
		fStaState = kWcnStaHandshake;
		IOLockUnlock(fStateLock);
	}
	{
		WcnWmiPeerAssocParams pa;
		memset(&pa, 0, sizeof(pa));
		memcpy(pa.bssid, target.bssid, 6u);
		pa.vdevId       = 0u;
		pa.assocId      = fAssocAid ? fAssocAid : 1u;
		pa.flags        = kWcnWmiPeerFlagAuth | kWcnWmiPeerFlagQos | chanSel.peerFlags |
		                  (usePmf ? kWcnWmiPeerFlagPmf : 0u) |
		                  (secured ? (kWcnWmiPeerFlagNeedPtk4Way | kWcnWmiPeerFlagNeedGtk2Way) : 0u);
		pa.caps         = target.capInfo ? target.capInfo : 0x0421u;
		pa.listenIntval = 10u;
		pa.htCaps       = chanSel.htCaps;
		pa.maxMpdu      = chanSel.maxMpdu;
		pa.vhtCaps      = chanSel.vhtCaps;
		pa.vhtRxMcsMap  = chanSel.vhtRxMcsMap;
		pa.vhtTxMcsMap  = chanSel.vhtTxMcsMap;
		pa.nss          = chanSel.nss;
		bool is5g       = (target.freqMhz >= 5000u);
		pa.phyMode      = chanSel.phyMode;
		if (is5g) {
			static const uint8_t kLeg5g[8] = { 12, 18, 24, 36, 48, 72, 96, 108 };
			memcpy(pa.legacyRates, kLeg5g, 8u);
			pa.numLegacyRates = 8u;
		} else {
			static const uint8_t kLeg2g[12] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
			memcpy(pa.legacyRates, kLeg2g, 12u);
			pa.numLegacyRates = 12u;
		}
		uint32_t mcsCnt = chanSel.useHt ? ((pa.nss >= 2u) ? 16u : 8u) : 0u;
		for (uint32_t i = 0u; i < mcsCnt; ++i) pa.htRates[i] = (uint8_t)i;
		pa.numHtRates = mcsCnt;

		if (!ioQcomWcnEncodeWmiPeerAssoc(pa, tlv, tlvCap, &tlen) ||
		    (rc = wmiSendCmd(kWcnWmiCmdPeerAssoc, tlv, tlen)) != kIOReturnSuccess) {
			goto fail;
		}
		if (!ioQcomWcnEncodeWmiVdevUp(0u, pa.assocId, target.bssid, tlv, tlvCap, &tlen) ||
		    (rc = wmiSendCmd(kWcnWmiCmdVdevUp, tlv, tlen)) != kIOReturnSuccess) {
			goto fail;
		}
		if (ioQcomWcnEncodeWmiPeerSetParam(0u, target.bssid, kWcnWmiPeerParamDummyVar, 1u,
		    tlv, tlvCap, &tlen)) {
			(void)wmiSendCmd(kWcnWmiCmdPeerSetParam, tlv, tlen);
		}
		/* VDEV is now UP and peer is associated: replay any EAPOL M1 captured early. */
		uint32_t pendM1Len = 0u;
		IOLockLock(fStateLock);
		fJoinVdevUp = true;
		if (fPendingM1Len > 0u && fPendingM1Len <= sizeof(js->pendM1)) {
			pendM1Len = fPendingM1Len;
			memcpy(js->pendM1, fPendingM1Buf, pendM1Len);
			fPendingM1Len = 0u;
		}
		IOLockUnlock(fStateLock);
		if (pendM1Len > 0u) {
			handleEapolRx(js->pendM1, pendM1Len, true);
		}
	}

	/* 6. If WPA2-PSK: wait for EAPOL 4-way handshake (M1->M2->M3->M4) and event-driven
	 *    HTT_T2H_TX_COMPL_IND confirmation of M4 TX (zero blind sleep!) before PTK+GTK install. */
	if (secured) {
		if (!waitFlag(&fJoinM4Sent, 5000u)) {
			rc = kIOReturnTimeout;
			goto fail;
		}
		(void)waitFlag(&fJoinM4TxDone, 500u);
		uint8_t tk[16], gtk[32];
		uint32_t gtkLen = 0u;
		uint8_t gtkIdx = 0u;
		bool hasGtk = false;
		IOLockLock(fStateLock);
		memcpy(tk, fJoinPtk + 32u, 16u);
		hasGtk = fJoinGtkReady;
		gtkLen = fJoinGtkLen;
		gtkIdx = fJoinGtkIdx;
		if (hasGtk && gtkLen <= sizeof(gtk)) memcpy(gtk, fJoinGtk, gtkLen);
		fSecIndSeen = false;
		IOLockUnlock(fStateLock);

		if (!ioQcomWcnEncodeWmiVdevInstallKey(0u, target.bssid, 0u, kWcnWmiKeyFlagPairwise,
		    kWcnWmiCipherAesCcm, tk, 16u, tlv, tlvCap, &tlen) ||
		    (rc = wmiSendCmd(kWcnWmiCmdVdevInstallKey, tlv, tlen)) != kIOReturnSuccess) {
			goto fail;
		}
		(void)waitFlag(&fSecIndSeen, 1000u);

		if (hasGtk && gtkLen > 0u) {
			IOLockLock(fStateLock);
			fSecIndSeen = false;
			IOLockUnlock(fStateLock);
			/* STA GTK uses peer_macaddr = AP BSSID (ath10k mac.c:5826). */
			if (ioQcomWcnEncodeWmiVdevInstallKey(0u, target.bssid, gtkIdx, kWcnWmiKeyFlagGroup,
			    kWcnWmiCipherAesCcm, gtk, gtkLen, tlv, tlvCap, &tlen) &&
			    wmiSendCmd(kWcnWmiCmdVdevInstallKey, tlv, tlen) == kIOReturnSuccess) {
				(void)waitFlag(&fSecIndSeen, 1000u);
			}
		}
		IOLockLock(fStateLock);
		fKeysInstalled = true;
		IOLockUnlock(fStateLock);
	}

	if (ioQcomWcnEncodeWmiPeerSetParam(0u, target.bssid, kWcnWmiPeerParamAuthorize, 1u,
	    tlv, tlvCap, &tlen)) {
		(void)wmiSendCmd(kWcnWmiCmdPeerSetParam, tlv, tlen);
	}

	IOLockLock(fStateLock);
	fStaState = kWcnStaRun;
	applyDeferredPs = fWantPowerSave && !fPowerSaveActive;
	IOLockUnlock(fStateLock);

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4a phase=sta-join result=0 ch=%u(%uMHz/%uMHz m=%u %ux%u %uMbps) aid=%u peer=%u sec=%s sae=%u pmf=%u keys=%u dtim=%u m1=%u(%u) m2=%u m3=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    (unsigned)target.channel, (unsigned)target.freqMhz, (unsigned)chanSel.bwMhz,
	    (unsigned)chanSel.phyMode, (unsigned)chanSel.nss, (unsigned)chanSel.nss,
	    (unsigned)chanSel.rateMbps, (unsigned)fAssocAid,
	    (unsigned)fApPeerId, ioQcomWcnSecurityName(target.security),
	    useSae ? 1u : 0u, usePmf ? 1u : 0u, fKeysInstalled ? 1u : 0u, (unsigned)dtimPeriod,
	    (unsigned)fJoinM1Rx, (unsigned)fJoinM1Deferred, (unsigned)fJoinM2Tx, (unsigned)fJoinM3Rx,
	    target.bssid[0], target.bssid[1], target.bssid[2],
	    target.bssid[3], target.bssid[4], target.bssid[5]);
	memset(pmk, 0, sizeof(pmk));
	emitLinkEvent(kWcnLinkEvAssocDone, 0);
	emitLinkEvent(kWcnLinkEvLinkUp, 0);
	if (applyDeferredPs) {
		(void)setPowerSave(true);
	}
	return kIOReturnSuccess;

fail:
	ioQcomSaeZeroState(&js->sae);
	memset(pmk, 0, sizeof(pmk));
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4a phase=sta-join result=%d state=%u auth=%u assoc=%u m1=%u(%u) m2=%u m3=%u micf=%u kv=%u m4=%u rxdrop=%u\n",
	    rc, (unsigned)fStaState, (unsigned)fAuthRespStatus,
	    (unsigned)fAssocRespStatus, (unsigned)fJoinM1Rx, (unsigned)fJoinM1Deferred,
	    (unsigned)fJoinM2Tx, (unsigned)fJoinM3Rx, (unsigned)fJoinM3MicFail,
	    (unsigned)fJoinM1KeyVer, fJoinM4Sent ? 1u : 0u,
	    (unsigned)(__atomic_load_n(&fDataRxDropped, __ATOMIC_RELAXED) - rxDropBefore));
	(void)leaveNetwork();
	emitLinkEvent(kWcnLinkEvAssocDone, rc);
	return rc;
}

IOReturn
IOQcomWcn3990::startRuntime(IOQcomICNSS *icnss, bool isRecovery, bool skipInitialScan)
{
	IOReturn rc = bringupCore(icnss);
	if (rc != kIOReturnSuccess) return rc;

	IOLockLock(fStateLock);
	fRuntimeActive = true;
	IOLockUnlock(fStateLock);

	uint32_t bssCount = 0u;
	if (!skipInitialScan) {
		/* Run initial 2.4G/5G scan while keeping WCN3990 alive in MISSION mode. */
		IOReturn scanRc = triggerScan(kDefaultScanFreqsMhz, kWcnScanChanCount);
		IOLockLock(fBssLock);
		bssCount = fBssCount;
		IOLockUnlock(fBssLock);

		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-scan-done result=%d completed=%u reason=%u aps=%u mgmt-rx=%u ce-irqs=%u rx=%u tx=%u pas=0\n",
		    scanRc, fScanCompleted ? 1u : 0u, fScanReason, bssCount,
		    __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED),
		    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED),
		    fCeRxFrames, fCeTxFrames);
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-rf-bands 2g=%d/%u/%u/%u 5g=%d/%u/%u/%u clk=%u ce=%u,%u,%u,%u,%u,%u\n",
		    fChan2gNf, fChan2gMaxClr, fChan2gSumRxFrm, fChan2gSumTxFrm,
		    fChan5gNf, fChan5gMaxClr, fChan5gSumRxFrm, fChan5gSumTxFrm,
		    fChanMacClkMhz,
		    fCeRxByPipe[1], fCeRxByPipe[2], fCeRxByPipe[8],
		    fCeRxByPipe[9], fCeRxByPipe[10], fCeRxByPipe[11]);
	}
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W4a phase=w4a-ready result=0 live=1 rec=%u aps=%u tx-slots=%u rx-ring=%u mgmt-wmi=%u\n",
	    isRecovery ? 1u : 0u, bssCount, kWcnHttTxSlots, kWcnHttRxRingEntries, fSvcInfo.hasMgmtTxWmi ? 1u : 0u);

#if !defined(SWEET_ICNSS_HOST_TEST)
	/* W4b+W5: Register BSD en0 + IO80211Controller/IONetworkInterface + Apple80211 station!
	 * en0 is already attached early before configd so notify wifid that radio & initial scan are ready. */
	setRxDataCallback(wcnBridgeRxData, NULL);
	setLinkCallback(wcnBridgeLinkEvent, NULL);
	if (!skipInitialScan) {
		(void)sweet_wifi_net_attach(fWlanMac);
		emitLinkEvent(kWcnLinkEvPowerChanged, 1);
		if (!isRecovery && bssCount > 0u) {
			emitLinkEvent(kWcnLinkEvScanDone, 0);
		}
	}

	/* Optional boot-arg test join: sweetwifi_join=<SSID> [sweetwifi_psk=<PASSPHRASE>]. */
	char joinSsid[36];
	memset(joinSsid, 0, sizeof(joinSsid));
	if (PE_parse_boot_argn("sweetwifi_join", joinSsid, sizeof(joinSsid) - 1u) && joinSsid[0] != '\0') {
		WcnJoinConfig jcfg;
		memset(&jcfg, 0, sizeof(jcfg));
		size_t slen = strlen(joinSsid);
		if (slen > 32u) slen = 32u;
		memcpy(jcfg.ssid, joinSsid, slen);
		jcfg.ssidLen = (uint8_t)slen;
		char joinPsk[68];
		memset(joinPsk, 0, sizeof(joinPsk));
		if (PE_parse_boot_argn("sweetwifi_psk", joinPsk, sizeof(joinPsk) - 1u) && joinPsk[0] != '\0') {
			size_t plen = strlen(joinPsk);
			if (plen > 63u) plen = 63u;
			memcpy(jcfg.passphrase, joinPsk, plen);
			jcfg.passphraseLen = (uint8_t)plen;
			jcfg.security = kWcnSecWpa2;
		}
		(void)joinNetwork(jcfg);
	}
#endif
	return kIOReturnSuccess;
}

IOReturn
IOQcomWcn3990::runBringupAndScan(IOQcomICNSS *icnss)
{
	IOReturn rc = bringupCore(icnss);
	if (rc != kIOReturnSuccess) return rc;

	WcnHeapBuf scanTlv(512u);
	uint32_t scanLen = 0u;
	if (!scanTlv.ptr ||
	    !ioQcomWcnEncodeWmiStartScan(0u, 1u, kDefaultScanFreqsMhz, kWcnScanChanCount, fWlanMac,
	    scanTlv.ptr, (uint32_t)scanTlv.len, &scanLen, false) ||
	    (rc = wmiSendCmd(kWcnWmiCmdStartScan, scanTlv.ptr, scanLen)) != kIOReturnSuccess) {
		stop();
		return !scanTlv.ptr ? kIOReturnNoMemory : ((rc != kIOReturnSuccess) ? rc : kIOReturnBadArgument);
	}
	SWEET_LOG_INFO("SWEET WIFI: planID=W3b phase=scan-start result=0 chans=%u (13x2.4G+13x5G)\n",
	    kWcnScanChanCount);

	bool scanDone = waitFlag(&fScanCompleted, 8000u);
	if (!scanDone) {
		uint8_t stopTlv[24];
		uint32_t stopLen = 0u;
		if (ioQcomWcnEncodeWmiStopScan(0u, 1u, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen)) {
			(void)wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen);
		}
	} else {
		IOLockLock(fBssLock);
		uint32_t activeBss = fBssCount;
		IOLockUnlock(fBssLock);
		if (activeBss == 0u) {
			static const uint16_t kPassiveFreqs[5] = { 2412u, 2437u, 2462u, 5180u, 5745u };
			IOLockLock(fStateLock);
			fScanCompleted = false;
			fPassiveScanTried = true;
			IOLockUnlock(fStateLock);
			uint32_t plen = 0u;
			if (ioQcomWcnEncodeWmiStartScan(0u, 2u, kPassiveFreqs, 5u, fWlanMac,
			    scanTlv.ptr, (uint32_t)scanTlv.len, &plen, true) &&
			    wmiSendCmd(kWcnWmiCmdStartScan, scanTlv.ptr, plen) == kIOReturnSuccess) {
				if (!waitFlag(&fScanCompleted, 3000u)) {
					uint8_t stopTlv[24];
					uint32_t stopLen = 0u;
					if (ioQcomWcnEncodeWmiStopScan(0u, 2u, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen)) {
						(void)wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen);
					}
				}
			}
		}
	}

	/* Request firmware PDEV TX/RX stats right after scan for ground-truth MAC visibility. */
	{
		uint8_t stTlv[24];
		uint32_t stLen = 0u;
		IOLockLock(fStateLock);
		fPdevStatsReady = false;
		IOLockUnlock(fStateLock);
		if (ioQcomWcnEncodeWmiRequestStats(kWcnWmiStatPdev | kWcnWmiStatMib, 0u, stTlv, (uint32_t)sizeof(stTlv), &stLen) &&
		    wmiSendCmd(kWcnWmiCmdRequestStats, stTlv, stLen) == kIOReturnSuccess) {
			(void)waitFlag(&fPdevStatsReady, 500u);
		}
	}

	if (fVdevCreated) {
		uint8_t delTlv[16];
		uint32_t delLen = 0u;
		if (ioQcomWcnEncodeWmiVdevDelete(0u, delTlv, (uint32_t)sizeof(delTlv), &delLen)) {
			(void)wmiSendCmd(kWcnWmiCmdVdevDelete, delTlv, delLen);
		}
		fVdevCreated = false;
	}

	/* Sample CE wrapper interrupt summary, CE4 SRRI/WR_IDX & raw HOST_IS BEFORE WLAN_MODE=OFF. */
	(void)fIcnss->readMmio32(kIOQcomWcn3990CeWrapIntrSumOff, &fPostScanWrapIs);
	(void)fIcnss->readMmio32(wcnCeBase(4u) + kWcnCeRegCurSrri, &fCe4PostSrri);
	(void)fIcnss->readMmio32(wcnCeBase(4u) + kWcnCeRegSrWrIdx, &fCe4PostWrIdx);
	uint32_t rawIsMask = 0u;
	for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
		uint32_t his = 0u;
		if (fIcnss->readMmio32(wcnCeBase(i) + kWcnCeRegHostIs, &his) == kIOReturnSuccess && his != 0u) {
			rawIsMask |= (1u << i);
		}
	}
	fPostScanRawIsMask = rawIsMask;

	/* Inspect HTT RX ring shadow idx & buffer attention flags BEFORE WLAN_MODE=OFF. */
	if (fHttRxIdxDma.va) {
		wcnDmaReadBarrier();
		fHttPostIdx = wcnLe32((const uint8_t *)fHttRxIdxDma.va);
		uint32_t nz = 0u;
		for (uint32_t i = 0u; i < kWcnHttRxFillLevel; ++i) {
			uint32_t chunk = i / kWcnHttRxBufsPerChunk;
			uint32_t slotIdx = i % kWcnHttRxBufsPerChunk;
			if (!fHttRxBufChunks[chunk].va) continue;
			const uint8_t *slot = (const uint8_t *)fHttRxBufChunks[chunk].va + (size_t)slotIdx * kWcnCeBufSize;
			if (wcnLe32(slot + 4u) != 0u || wcnLe32(slot + 0u) != 0u ||
			    wcnLe32(slot + 16u) != 0u || wcnLe32(slot + 296u) != 0u) {
				nz++;
			}
		}
		fHttPostNonZero = nz;
	}

	uint32_t bssCount = 0u;
	IOLockLock(fBssLock);
	bssCount = fBssCount;
	IOLockUnlock(fBssLock);
	IOLockLock(fStateLock);
	fW3bReady = scanDone || (bssCount > 0u);
	IOLockUnlock(fStateLock);

	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-scan-done result=%d completed=%u reason=%u aps=%u mgmt-rx=%u ce-irqs=%u rx=%u tx=%u pas=%u\n",
	    fW3bReady ? kIOReturnSuccess : kIOReturnTimeout,
	    scanDone ? 1u : 0u, fScanReason, bssCount,
	    __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED),
	    fCeRxFrames, fCeTxFrames, fPassiveScanTried ? 1u : 0u);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-wmi-stats mgmt-raw=%u dec=%u prs=%u scan=%u ci=%u oth=%u ids=%#x,%#x,%#x,%#x\n",
	    __atomic_load_n(&fWmiEvMgmtRaw, __ATOMIC_RELAXED),
	    __atomic_load_n(&fMgmtDecodeFail, __ATOMIC_RELAXED),
	    __atomic_load_n(&fMgmtParseFail, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvScanCnt, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvChanInfoCnt, __ATOMIC_RELAXED),
	    __atomic_load_n(&fWmiEvOtherCnt, __ATOMIC_RELAXED),
	    fWmiOtherEvIds[0], fWmiOtherEvIds[1], fWmiOtherEvIds[2], fWmiOtherEvIds[3]);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-rf-stats err=%u nf=%d cyc=%u clr=%u rx-frm=%u tx-frm=%u htt=%u/%#x wrap=%#x raw=%#x\n",
	    fChanInfoErr, fChanInfoLastNf, fChanInfoMaxCyc, fChanInfoMaxClr,
	    fChanInfoSumRxFrm, fChanInfoSumTxFrm,
	    __atomic_load_n(&fHttT2hCount, __ATOMIC_RELAXED),
	    (unsigned)__atomic_load_n(&fHttLastT2hType, __ATOMIC_RELAXED),
	    fPostScanWrapIs, fPostScanRawIsMask);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-rf-bands 2g=%d/%u/%u/%u 5g=%d/%u/%u/%u clk=%u ce=%u,%u,%u,%u,%u,%u\n",
	    fChan2gNf, fChan2gMaxClr, fChan2gSumRxFrm, fChan2gSumTxFrm,
	    fChan5gNf, fChan5gMaxClr, fChan5gSumRxFrm, fChan5gSumTxFrm,
	    fChanMacClkMhz,
	    fCeRxByPipe[1], fCeRxByPipe[2], fCeRxByPipe[8],
	    fCeRxByPipe[9], fCeRxByPipe[10], fCeRxByPipe[11]);
	SWEET_LOG_INFO(
	    "SWEET WIFI: planID=W3b phase=w3b-pdev-stats got=%u tx=%u/%u/%u rx=%u/%u/%u/%u/%u/%u\n",
	    fPdevStatsReady ? 1u : 0u,
	    fPdevStats.txLocalEnqued, fPdevStats.txHwQueued, fPdevStats.txHwReaped,
	    fPdevStats.rxStatusRcvd, fPdevStats.rxHttMpdus, fPdevStats.rxLocMpdus,
	    fPdevStats.rxPhyErrs, fPdevStats.rxPhyErrDrop, fPdevStats.rxMpduErrs);
	{
		char cc0 = fRegCcSeen ? (char)(fRegCcAlpha2 & 0xffu) : '-';
		char cc1 = fRegCcSeen ? (char)((fRegCcAlpha2 >> 8) & 0xffu) : '-';
		if (cc0 < 0x20 || cc0 > 0x7e) cc0 = '?';
		if (cc1 < 0x20 || cc1 > 0x7e) cc1 = '?';
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-xray pd=%u/%u nf=%d phy=%u seq=%u/%u ovfl=%u htt-idx=%u/%u reg=%u/%c%c/%u,%u ch-nf=%d,%d\n",
		    fPdevStats.numPdev, fPdevStats.dataLen, (int)fPdevStats.chanNf, fPdevStats.phyErrCnt,
		    fPdevStats.txSeqPosted, fPdevStats.txSeqDone, fPdevStats.rxOvflErrs,
		    fHttPostIdx, fHttPostNonZero,
		    fRegCcStatus, cc0, cc1, fRegCcN2g, fRegCcN5g,
		    (int)fChanChainNf[0], (int)fChanChainNf[1]);
		SWEET_LOG_INFO(
		    "SWEET WIFI: planID=W3b phase=w3b-xray2 ce4=%u/%u ext=%u:%#x/%#x/%#x mib=%u:%u/%u/%u phyev=%u\n",
		    fCe4PostSrri, fCe4PostWrIdx,
		    fSvcExtSeen ? 1u : 0u, fSvcExtConcCfg, fSvcExtFwCfg, fSvcExtVerExt,
		    fPdevStats.numMib, fPdevStats.mibRxFrag, fPdevStats.mibRxFcsErr, fPdevStats.mibTxFrm,
		    __atomic_load_n(&fWmiEvPhyErrCnt, __ATOMIC_RELAXED));
	}

	IOReturn finalRc = fW3bReady ? kIOReturnSuccess : kIOReturnTimeout;
	stop();
	return finalRc;
}

void
IOQcomWcn3990::abortForRecovery(void)
{
	bool wasStopping = __atomic_exchange_n(&fStopping, true, __ATOMIC_ACQ_REL);
	fRuntimeActive = false;
	if (fStateLock) {
		IOLockLock(fStateLock);
		bool wasJoined = (fStaState >= kWcnStaAssoc);
		fStaState      = kWcnStaInit;
		fScanAborted   = true;
		fScanCompleted = true;
		IOLockUnlock(fStateLock);
		wakeAllWaiters();
		if (!wasStopping && wasJoined) {
			emitLinkEvent(kWcnLinkEvLinkDown, 4);
		}
	} else {
		wakeAllWaiters();
	}
}

void
IOQcomWcn3990::stop(bool forRecovery, bool keepNetAlive)
{
	if (__atomic_exchange_n(&fStopped, true, __ATOMIC_ACQ_REL)) return;
	if (forRecovery) {
		abortForRecovery();
	} else {
#if !defined(SWEET_ICNSS_HOST_TEST)
		if (fRuntimeActive) {
			if (keepNetAlive) {
				sweet_wifi_net_set_link(false);
			} else {
				sweet_wifi_net_detach();
			}
		}
#else
		(void)keepNetAlive;
#endif
		/* Best-effort graceful ath10k_core_stop teardown while CE/WMI are still alive:
		 * STOP_SCAN -> leaveNetwork() -> VDEV_DELETE -> WMI_PDEV_SUSPEND_AND_DISABLE_INTR! */
		if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fIcnss) {
			if (fScanInProgress) {
				uint8_t stopTlv[24];
				uint32_t stopLen = 0u;
				uint32_t sid = fActiveScanId;
				if (ioQcomWcnEncodeWmiStopScan(0u, sid, stopTlv, (uint32_t)sizeof(stopTlv), &stopLen) &&
				    wmiSendCmd(kWcnWmiCmdStopScan, stopTlv, stopLen) == kIOReturnSuccess) {
					(void)waitFlag(&fScanHwDone, 500u);
				}
			}
			if (fVdevCreated) {
				if (fPeerCreated || fVdevStarted) {
					(void)leaveNetwork();
				}
				uint8_t delTlv[16];
				uint32_t delLen = 0u;
				if (ioQcomWcnEncodeWmiVdevDelete(0u, delTlv, (uint32_t)sizeof(delTlv), &delLen)) {
					(void)wmiSendCmd(kWcnWmiCmdVdevDelete, delTlv, delLen);
				}
				fVdevCreated = false;
			}
			if (fWmiReady) {
				IOLockLock(fStateLock);
				fHtcSuspendComplete = false;
				IOLockUnlock(fStateLock);
				uint8_t suspTlv[12];
				uint32_t suspLen = 0u;
				bool suspOk = false;
				if (ioQcomWcnEncodeWmiPdevSuspend(kWcnWmiPdevSuspendDisableIntr,
				    suspTlv, (uint32_t)sizeof(suspTlv), &suspLen) &&
				    wmiSendCmd(kWcnWmiCmdPdevSuspend, suspTlv, suspLen) == kIOReturnSuccess) {
					suspOk = waitFlag(&fHtcSuspendComplete, 1000u);
				}
				SWEET_LOG_INFO("SWEET WIFI: planID=W7b phase=pdev-suspend ok=%u\n", suspOk ? 1u : 0u);
			}
		}
		__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
		fRuntimeActive = false;
		wakeAllWaiters();
	}
	/* 1. Mask & detach GIC CE0..CE3 IRQs and drain pending thread_call. */
	if (fIcnss) {
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if (!fPipes[i].initialized) continue;
			(void)fIcnss->disableCeIrq(i);
			(void)fIcnss->detachCeIrq(i);
		}
	}
	if (fCeCtrlWorkCall) {
		thread_call_cancel_wait(fCeCtrlWorkCall);
	}
	if (fCeDataWorkCall) {
		thread_call_cancel_wait(fCeDataWorkCall);
	}
	if (fIcnss && !forRecovery) {
		for (uint32_t i = 0u; i < kWcnCePipeMax; ++i) {
			if (fPipes[i].initialized) {
				uint32_t base = wcnCeBase(i);
				(void)fIcnss->writeMmio32(base + kWcnCeRegHostIe, 0u);
				(void)fIcnss->writeMmio32(base + kWcnCeRegHostIs,
				    kWcnCeHostIsCcMask | kWcnCeHostIsWmMask);
			}
		}
		/* 2. Tell WLFW WLAN_MODE=OFF BEFORE freeing DMA buffers (matches
		 *    ath10k_snoc_hif_power_down; prevents wlan_pd DMA fault!).
		 *    After WLAN_MODE=OFF, SNOC clocks are gated: ZERO MMIO to 0x18800000! */
		(void)fIcnss->disableWlanForTeardown();
	}
	/* 3. Free all Stage-1 DMA buffers with ZERO MMIO accesses (hwAlive=false). */
	teardownCopyEngines(false);
	freeHttResources();
	freeHostMemChunks();
	fIcnss = NULL;
}

void
IOQcomWcn3990::copySnapshot(Wcn3990Snapshot *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	if (!fStateLock || !fBssLock || !fTxLock) return;
	IOLockLock(fStateLock);
	out->ceReady       = fCeReady;
	out->htcReady      = fHtcReady;
	out->htcCredits    = fHtcCredits;
	out->htcCreditSize = fHtcCreditSize;
	out->wmiEid        = fWmiEid;
	out->httEid        = fHttEid;
	out->httVerReady   = fHttVerReady;
	out->httVerMajor   = fHttVerMajor;
	out->httVerMinor   = fHttVerMinor;
	out->httRxCfgSent  = fHttRxCfgSent;
	out->httT2hCount   = __atomic_load_n(&fHttT2hCount, __ATOMIC_RELAXED);
	out->wmiSvcReady   = fWmiSvcReady;
	out->fwBuildVers   = fSvcInfo.fwBuildVers;
	out->numRfChains   = fSvcInfo.numRfChains;
	out->hostMemChunks = fHostChunkCount;
	out->wmiReady      = fWmiReady;
	memcpy(out->wmiMac, fReadyInfo.mac, 6u);
	out->vdevCreated   = fVdevCreated;
	out->scanStarted   = fScanStarted;
	out->scanCompleted = fScanCompleted;
	out->scanReason    = fScanReason;
	out->ceIrqs        = __atomic_load_n(&fCeIrqs, __ATOMIC_RELAXED);
	out->ceRxFrames    = __atomic_load_n(&fCeRxFrames, __ATOMIC_RELAXED);
	out->mgmtRxCount   = __atomic_load_n(&fMgmtRxCount, __ATOMIC_RELAXED);
	out->w3bReady      = fW3bReady;
	out->runtimeActive = fRuntimeActive;
	out->staState      = (uint8_t)fStaState;
	out->wantPowerSave   = fWantPowerSave;
	out->powerSaveActive = fPowerSaveActive;
	out->psTransitions   = fPsTransitions;
	out->joinedDtim      = fJoinedBss.dtimPeriod ? fJoinedBss.dtimPeriod : 1u;
	out->joinedChannel   = fJoinedBss.channel;
	out->joinedBwMhz     = fJoinedBss.negotiatedBwMhz;
	out->joinedRssiDbm   = fJoinedBss.rssiDbm;
	out->dataTxSubmitted = __atomic_load_n(&fDataTxSubmitted, __ATOMIC_RELAXED);
	out->dataRxDelivered = __atomic_load_n(&fDataRxDelivered, __ATOMIC_RELAXED);
	out->eapolRxCount    = __atomic_load_n(&fEapolRxCount, __ATOMIC_RELAXED);
	out->eapolTxCount    = __atomic_load_n(&fEapolTxCount, __ATOMIC_RELAXED);
	IOLockUnlock(fStateLock);

	IOLockLock(fBssLock);
	out->bssCount = fBssCount;
	IOLockUnlock(fBssLock);

	IOLockLock(fTxLock);
	out->ceTxFrames      = fCeTxFrames;
	out->dataTxCompleted = fDataTxCompleted;
	IOLockUnlock(fTxLock);
}

void
IOQcomWcn3990::setRxDataCallback(WcnRxDataFn fn, void *ctx)
{
	if (!fStateLock) return;
	IOLockLock(fStateLock);
	fRxDataCb  = fn;
	fRxDataCtx = ctx;
	IOLockUnlock(fStateLock);
}

void
IOQcomWcn3990::setLinkCallback(WcnLinkEventFn fn, void *ctx)
{
	if (!fStateLock) return;
	IOLockLock(fStateLock);
	fLinkCb  = fn;
	fLinkCtx = ctx;
	IOLockUnlock(fStateLock);
}

WcnStaState
IOQcomWcn3990::getStaState(void)
{
	if (!fStateLock) return kWcnStaInit;
	IOLockLock(fStateLock);
	WcnStaState s = fStaState;
	IOLockUnlock(fStateLock);
	return s;
}

bool
IOQcomWcn3990::copyJoinedBss(WcnScanBss *out)
{
	if (!out || !fStateLock) return false;
	IOLockLock(fStateLock);
	bool ok = (fStaState >= kWcnStaAssoc);
	if (ok) *out = fJoinedBss;
	IOLockUnlock(fStateLock);
	return ok;
}

void
IOQcomWcn3990::copyWlanMac(uint8_t out[6])
{
	if (!out) return;
	memcpy(out, fWlanMac, 6u);
}

uint32_t
IOQcomWcn3990::copyScanResults(WcnScanBss *out, uint32_t maxCount)
{
	if (!out || maxCount == 0u || !fBssLock) return 0u;
	IOLockLock(fBssLock);
	uint32_t n = (fBssCount < maxCount) ? fBssCount : maxCount;
	if (n > 0u) memcpy(out, fBssList, (size_t)n * sizeof(WcnScanBss));
	IOLockUnlock(fBssLock);
	return n;
}

void
IOQcomWcn3990::clearScanCache(void)
{
	if (!fBssLock) return;
	IOLockLock(fBssLock);
	fBssCount = 0u;
	memset(fBssList, 0, sizeof(fBssList));
	IOLockUnlock(fBssLock);
}

bool
IOQcomWcn3990::copyScanBssAt(uint32_t index, WcnScanBss *out, uint32_t *ageMsOut)
{
	if (!out || !fBssLock) return false;
	uint64_t nowMs = wcnNowMs();
	IOLockLock(fBssLock);
	if (index >= fBssCount) {
		IOLockUnlock(fBssLock);
		return false;
	}
	*out = fBssList[index];
	if (ageMsOut) {
		uint64_t age = (nowMs >= out->lastSeenMs) ? (nowMs - out->lastSeenMs) : 0ULL;
		*ageMsOut = (age > 0xffffffffULL) ? 0xffffffffu : (uint32_t)age;
	}
	IOLockUnlock(fBssLock);
	return true;
}

IOReturn
IOQcomWcn3990::setPowerSave(bool enable)
{
	if (!fStateLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	if (enable) {
		cancelScan();
	}
	IOLockLock(fStateLock);
	fWantPowerSave = enable;
	bool live = fRuntimeActive && (fStaState == kWcnStaRun);
	bool already = (fPowerSaveActive == enable);
	IOLockUnlock(fStateLock);
	if (!live) {
		IOLockLock(fStateLock);
		fPowerSaveActive = false;
		fLastRssiEvDbm   = 0;
		fLastRssiEvMs    = 0ULL;
		IOLockUnlock(fStateLock);
		return kIOReturnSuccess;
	}
	if (already) {
		return kIOReturnSuccess;
	}
	uint8_t tlv[16];
	uint32_t tlen = 0u;
	if (!ioQcomWcnEncodeWmiStaPsMode(0u, enable, tlv, (uint32_t)sizeof(tlv), &tlen)) {
		return kIOReturnBadArgument;
	}
	IOReturn rc = wmiSendCmd(kWcnWmiCmdStaPsMode, tlv, tlen);
	uint32_t cnt = 0u;
	int16_t wakeRssi = 0;
	if (rc == kIOReturnSuccess) {
		IOLockLock(fStateLock);
		fPowerSaveActive = enable;
		cnt = ++fPsTransitions;
		if (!enable && fStaState == kWcnStaRun && fJoinedBss.rssiDbm < 0) {
			wakeRssi = fJoinedBss.rssiDbm;
			fLastRssiEvDbm = wakeRssi;
			fLastRssiEvMs  = wcnNowMs();
		}
		IOLockUnlock(fStateLock);
	}
	SWEET_LOG_INFO("SWEET WIFI: planID=W6 phase=sta-ps enable=%u result=%d count=%u\n",
	    enable ? 1u : 0u, rc, cnt);
	if (wakeRssi < 0) {
		emitLinkEvent(kWcnLinkEvRssiChanged, (int32_t)wakeRssi);
	}
	return rc;
}

#if !defined(SWEET_ICNSS_HOST_TEST)
static int
sysctl_sweet_wifi_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[220];
	IOQcomWcn3990 *wcn = sweet_wcn3990_get_active();
	IOQcomICNSS *icnss = IOQcomICNSS::copyController();
	Wcn3990Snapshot ws = {};
	IOQcomIcnssSnapshot is = {};
	if (wcn) wcn->copySnapshot(&ws);
	if (icnss) {
		(void)icnss->copySnapshot(&is);
		icnss->release();
	}
	int n = snprintf(buf, sizeof(buf),
	    "sta=%u ps=%u want_ps=%u ps_cnt=%u slp=%u disp=%u pm=%u sc=%u/%u ch=%u bw=%u rssi=%d dtim=%u tx=%u rx=%u irq=%u\n",
	    (unsigned)ws.staState, ws.powerSaveActive ? 1u : 0u, ws.wantPowerSave ? 1u : 0u,
	    ws.psTransitions, is.systemSleeping ? 1u : 0u,
	    is.displaySleeping ? 1u : 0u, is.pmSystemSleeping ? 1u : 0u,
	    is.sleepCount, is.wakeCount, (unsigned)ws.joinedChannel, (unsigned)ws.joinedBwMhz,
	    (int)ws.joinedRssiDbm, (unsigned)ws.joinedDtim,
	    ws.dataTxSubmitted, ws.dataRxDelivered, ws.ceIrqs);
	if (n < 0) n = 0;
	if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1u);
	return SYSCTL_OUT(req, buf, (size_t)n);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_wifi, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_wifi_handler, "A", "MH2LM WCN3990/ICNSS Wi-Fi STA power-save and traffic telemetry");
#endif

#endif /* ARM64_BOARD_CONFIG_MH2LM */
