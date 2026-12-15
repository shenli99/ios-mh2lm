/*
 * Qualcomm SM8150 WCN3990 WPA2-PSK 4-Way Handshake / EAPOL-Key Engine (IOQcomWcn3990Eapol) — W5.5c.
 */
#include "IOQcomWcn3990Internal.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

void
IOQcomWcn3990::handleEapolRx(const uint8_t *ethFrame, uint32_t ethLen, bool isReplay)
{
	if (!ethFrame || ethLen < 14u + kWpaEapolKeyFixedLen) return;
	if (!isReplay) {
		__atomic_fetch_add(&fEapolRxCount, 1u, __ATOMIC_RELAXED);
	}

	const uint8_t *eapol = ethFrame + 14u;
	uint32_t eapolLen = ethLen - 14u;
	WcnEapolKeyMsg msg;
	if (!ioQcomWpaParseEapolKey(eapol, eapolLen, &msg)) return;

	bool isPairwise = (msg.keyInfo & kWpaKeyInfoPairwise) != 0u;
	bool isAck      = (msg.keyInfo & kWpaKeyInfoAck) != 0u;
	bool isMic      = (msg.keyInfo & kWpaKeyInfoMic) != 0u;
	bool isInstall  = (msg.keyInfo & kWpaKeyInfoInstall) != 0u;
	bool isSecure   = (msg.keyInfo & kWpaKeyInfoSecure) != 0u;
	bool isEncKd    = (msg.keyInfo & kWpaKeyInfoEncKeyData) != 0u;
	uint16_t kVer   = (uint16_t)(msg.keyInfo & kWpaKeyInfoVerMask);

	if (isPairwise && isAck && !isMic) {
		/* EAPOL-Key M1: derive PTK and transmit signed M2 (unencrypted).
		 * If M1 arrives before WMI_PEER_ASSOC + WMI_VDEV_UP finish, defer it cleanly
		 * so M2 is never sent into a non-UP VDEV and silently dropped by firmware! */
		uint8_t ptk[48], bssid[6], mac[6], rsnIe[64], snonce[32];
		uint32_t rsnLen = 0u;
		bool useSha256 = false;
		bool deferred = false;
		uint8_t pmk[32];
		IOLockLock(fStateLock);
		if (!isReplay) {
			fJoinM1Rx++;
		}
		fJoinM1KeyVer = kVer;
		bool validState = fJoinSecured &&
		    (fStaState == kWcnStaAssoc || fStaState == kWcnStaHandshake || fStaState == kWcnStaRun);
		if (validState && !fJoinVdevUp) {
			if (ethLen <= sizeof(fPendingM1Buf)) {
				memcpy(fPendingM1Buf, ethFrame, ethLen);
				fPendingM1Len = ethLen;
				fJoinM1Deferred++;
			}
			deferred = true;
		} else {
			memcpy(pmk, fJoinPmk, 32u);
			memcpy(bssid, fJoinBssid, 6u);
			memcpy(mac, fWlanMac, 6u);
			memcpy(snonce, fJoinSnonce, 32u);
			rsnLen = fJoinRsnIeLen;
			if (rsnLen > sizeof(rsnIe)) rsnLen = (uint32_t)sizeof(rsnIe);
			if (rsnLen > 0u) memcpy(rsnIe, fJoinRsnIe, rsnLen);
			useSha256 = fJoinUseSha256 || fJoinUseSae ||
			    (kVer == kWpaKeyInfoVerAesCmac) || (kVer == kWpaKeyInfoVerSae);
		}
		IOLockUnlock(fStateLock);
		if (deferred || !validState || rsnLen == 0u) return;

		if (!ioQcomWpaDerivePtk(pmk, bssid, mac, msg.nonce, snonce, useSha256, ptk)) return;

		uint8_t m2Frame[192];
		memcpy(m2Frame + 0u, bssid, 6u);
		memcpy(m2Frame + 6u, mac, 6u);
		wcnPutBe16(m2Frame + 12u, kWpaEtherTypeEapol);
		uint32_t m2PayLen = 0u;
		if (!ioQcomWpaBuildEapolM2(msg.replayCounter, snonce, rsnIe, rsnLen,
		    ptk, kVer, m2Frame + 14u, (uint32_t)sizeof(m2Frame) - 14u, &m2PayLen)) {
			return;
		}
		IOLockLock(fStateLock);
		memcpy(fJoinPtk, ptk, 48u);
		fJoinPtkReady   = true;
		fJoinKeyDescVer = kVer;
		IOLockUnlock(fStateLock);

		if (sendEthernetFrame(m2Frame, 14u + m2PayLen, true) == kIOReturnSuccess) {
			__atomic_fetch_add(&fEapolTxCount, 1u, __ATOMIC_RELAXED);
			IOLockLock(fStateLock);
			fJoinM2Tx++;
			IOLockUnlock(fStateLock);
		}
	} else if (isPairwise && isAck && isMic && isInstall) {
		/* EAPOL-Key M3: verify MIC, unwrap GTK KDE if encrypted, transmit signed M4. */
		uint8_t ptk[48], bssid[6], mac[6];
		bool ptkReady = false;
		IOLockLock(fStateLock);
		fJoinM3Rx++;
		ptkReady = fJoinPtkReady;
		memcpy(ptk, fJoinPtk, 48u);
		memcpy(bssid, fJoinBssid, 6u);
		memcpy(mac, fWlanMac, 6u);
		IOLockUnlock(fStateLock);
		if (!ptkReady) return;
		if (!ioQcomWpaVerifyEapolMic(eapol, eapolLen, ptk, kVer)) {
			IOLockLock(fStateLock);
			fJoinM3MicFail++;
			IOLockUnlock(fStateLock);
			return;
		}

		uint8_t gtk[32];
		uint32_t gtkLen = 0u;
		uint8_t gtkIdx = 0u;
		bool gotGtk = false;
		uint8_t igtk[16], igtkIpn[6];
		uint16_t igtkId = 0u;
		bool gotIgtk = false;
		if (msg.keyData && msg.keyDataLen > 0u) {
			if (isEncKd) {
				uint32_t plainLen = 0u;
				if (ioQcomWpaAesKeyUnwrap(ptk + 16u, msg.keyData, msg.keyDataLen,
				    fEapolPlainScratch, (uint32_t)sizeof(fEapolPlainScratch), &plainLen)) {
					gotGtk = ioQcomWpaExtractGtkKde(fEapolPlainScratch, plainLen,
					    gtk, (uint32_t)sizeof(gtk), &gtkLen, &gtkIdx);
					gotIgtk = ioQcomWpaExtractIgtkKde(fEapolPlainScratch, plainLen,
					    igtk, &igtkId, igtkIpn);
				}
			} else {
				gotGtk = ioQcomWpaExtractGtkKde(msg.keyData, msg.keyDataLen,
				    gtk, (uint32_t)sizeof(gtk), &gtkLen, &gtkIdx);
				gotIgtk = ioQcomWpaExtractIgtkKde(msg.keyData, msg.keyDataLen,
				    igtk, &igtkId, igtkIpn);
			}
		}

		uint8_t m4Frame[160];
		memcpy(m4Frame + 0u, bssid, 6u);
		memcpy(m4Frame + 6u, mac, 6u);
		wcnPutBe16(m4Frame + 12u, kWpaEtherTypeEapol);
		uint32_t m4PayLen = 0u;
		if (!ioQcomWpaBuildEapolM4(msg.replayCounter, ptk, kVer,
		    m4Frame + 14u, (uint32_t)sizeof(m4Frame) - 14u, &m4PayLen)) {
			return;
		}
		bool noEnc = !fKeysInstalled;
		uint16_t m4MsduId = 0xffffu;
		IOLockLock(fStateLock);
		fJoinM4TxDone = false;
		__atomic_store_n(&fJoinM4MsduId, (uint16_t)0xffffu, __ATOMIC_RELEASE);
		IOLockUnlock(fStateLock);
		if (sendEthernetFrame(m4Frame, 14u + m4PayLen, noEnc, &m4MsduId) == kIOReturnSuccess) {
			__atomic_fetch_add(&fEapolTxCount, 1u, __ATOMIC_RELAXED);
			IOLockLock(fStateLock);
			if (gotGtk) {
				memcpy(fJoinGtk, gtk, gtkLen);
				fJoinGtkLen   = gtkLen;
				fJoinGtkIdx   = gtkIdx;
				fJoinGtkReady = true;
			}
			if (gotIgtk) {
				memcpy(fJoinIgtk, igtk, 16u);
				memcpy(fJoinIgtkIpn, igtkIpn, 6u);
				fJoinIgtkId    = igtkId;
				fJoinIgtkReady = true;
			}
			__atomic_store_n(&fJoinM4MsduId, m4MsduId, __ATOMIC_RELEASE);
			/* Strict lock order fStateLock -> fTxLock: check if M4 TX already completed. */
			IOLockLock(fTxLock);
			bool m4Cleared = (m4MsduId < kWcnHttTxSlots &&
			    (fHttTxInFlightBits[m4MsduId >> 6] & (1ULL << (m4MsduId & 63u))) == 0ULL);
			IOLockUnlock(fTxLock);
			if (m4Cleared) {
				fJoinM4TxDone = true;
			}
			fJoinM4Sent = true;
			IOLockUnlock(fStateLock);
			wakeWaiters(kWcnWaitJoin);
		}
	} else if (!isPairwise && isAck && isMic && isSecure && isEncKd) {
		/* Group Key Message 1 (GTK rekey): verify MIC, unwrap GTK, send Group M2. */
		uint8_t ptk[48], bssid[6], mac[6];
		bool ptkReady = false;
		IOLockLock(fStateLock);
		ptkReady = fJoinPtkReady && fKeysInstalled;
		memcpy(ptk, fJoinPtk, 48u);
		memcpy(bssid, fJoinBssid, 6u);
		memcpy(mac, fWlanMac, 6u);
		IOLockUnlock(fStateLock);
		if (!ptkReady || !ioQcomWpaVerifyEapolMic(eapol, eapolLen, ptk, kVer)) return;
		uint8_t gtk[32];
		uint32_t plainLen = 0u, gtkLen = 0u;
		uint8_t gtkIdx = 0u;
		if (msg.keyData && msg.keyDataLen >= 24u &&
		    ioQcomWpaAesKeyUnwrap(ptk + 16u, msg.keyData, msg.keyDataLen,
		        fEapolPlainScratch, (uint32_t)sizeof(fEapolPlainScratch), &plainLen) &&
		    ioQcomWpaExtractGtkKde(fEapolPlainScratch, plainLen, gtk, (uint32_t)sizeof(gtk), &gtkLen, &gtkIdx)) {
			uint8_t reIgtk[16], reIpn[6];
			uint16_t reIgtkId = 0u;
			if (ioQcomWpaExtractIgtkKde(fEapolPlainScratch, plainLen, reIgtk, &reIgtkId, reIpn)) {
				IOLockLock(fStateLock);
				memcpy(fJoinIgtk, reIgtk, 16u);
				memcpy(fJoinIgtkIpn, reIpn, 6u);
				fJoinIgtkId    = reIgtkId;
				fJoinIgtkReady = true;
				IOLockUnlock(fStateLock);
			}
			uint8_t keyTlv[192];
			uint32_t keyTlvLen = 0u;
			if (ioQcomWcnEncodeWmiVdevInstallKey(0u, bssid, gtkIdx, kWcnWmiKeyFlagGroup,
			    kWcnWmiCipherAesCcm, gtk, gtkLen, keyTlv, (uint32_t)sizeof(keyTlv), &keyTlvLen)) {
				(void)wmiSendCmd(kWcnWmiCmdVdevInstallKey, keyTlv, keyTlvLen);
			}
			uint8_t g2Frame[160];
			memcpy(g2Frame + 0u, bssid, 6u);
			memcpy(g2Frame + 6u, mac, 6u);
			wcnPutBe16(g2Frame + 12u, kWpaEtherTypeEapol);
			uint32_t g2Len = 0u;
			if (ioQcomWpaBuildEapolM4(msg.replayCounter, ptk, kVer,
			    g2Frame + 14u, (uint32_t)sizeof(g2Frame) - 14u, &g2Len)) {
				/* Clear Pairwise bit for Group Key M2 and recompute MIC using kVer. */
				g2Frame[14u + 6u] &= (uint8_t)(~kWpaKeyInfoPairwise);
				memset(g2Frame + 14u + 81u, 0, 16u);
				if (kVer == kWpaKeyInfoVerHmacSha1) {
					uint8_t d[20];
					ioQcomWpaHmacSha1(ptk, 16u, g2Frame + 14u, g2Len, d);
					memcpy(g2Frame + 14u + 81u, d, 16u);
				} else if (kVer == kWpaKeyInfoVerAesCmac || kVer == kWpaKeyInfoVerSae) {
					uint8_t d[16];
					if (ioQcomWpaAesCmac128(ptk, g2Frame + 14u, g2Len, d)) {
						memcpy(g2Frame + 14u + 81u, d, 16u);
					}
				}
				if (sendEthernetFrame(g2Frame, 14u + g2Len, false) == kIOReturnSuccess) {
					__atomic_fetch_add(&fEapolTxCount, 1u, __ATOMIC_RELAXED);
				}
			}
		}
	}
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
