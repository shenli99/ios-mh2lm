/*
 * Qualcomm SM8150 WCN3990 Native WPA3-SAE (Dragonfly NIST P-256 / Group 19) Module (W7c).
 *
 * Self-contained, heap-free, constant-time C++ implementation of IEEE 802.11-2020 §12.4
 * / RFC 7664 SAE over NIST P-256 (secp256r1, IANA group 19) using HMAC-SHA256 from
 * IOQcomWpaCrypto:
 *   - Constant-time 256-bit CIOS Montgomery arithmetic (mod p and mod r)
 *   - NIST P-256 Jacobian point arithmetic + scalar multiplication + curve validation
 *   - IEEE 802.11-2020 §12.4.4.2.2 Hunt-and-Peck Password Element (PWE) derivation
 *   - SAE Commit (alg=3, seq=1, group=19, optional anti-clogging token) & Confirm (seq=2)
 *   - Shared secret K -> KCK[32] + PMK[32] + PMKID[16] derivation & peer Confirm verify
 */
#ifndef IOQCOM_SAE_CRYPTO_H
#define IOQCOM_SAE_CRYPTO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus

enum : uint16_t {
	kWpaAuthAlgOpen             = 0u,
	kWpaAuthAlgSae              = 3u,
	kWpaSaeGroupP256            = 19u,
	kWpaSaeSeqCommit            = 1u,
	kWpaSaeSeqConfirm           = 2u,
	kWpaStatusSuccess           = 0u,
	kWpaStatusAntiCloggingReq   = 76u,
};

struct WcnSaeState {
	uint8_t  staMac[6];
	uint8_t  apBssid[6];
	uint8_t  pweX[32];
	uint8_t  pweY[32];
	uint8_t  randScalar[32];
	uint8_t  maskScalar[32];
	uint8_t  ownScalar[32];
	uint8_t  ownElemX[32];
	uint8_t  ownElemY[32];
	uint8_t  peerScalar[32];
	uint8_t  peerElemX[32];
	uint8_t  peerElemY[32];
	uint8_t  kck[32];
	uint8_t  pmk[32];
	uint8_t  pmkid[16];
	uint16_t sendConfirm;
	bool     pweReady;
	bool     commitReady;
	bool     keysReady;
};

/* IEEE 802.11-2020 §12.4.4.2.2 P-256 Hunt-and-Peck PWE derivation (group 19). */
bool ioQcomSaeDerivePweP256(const uint8_t staMac[6], const uint8_t apBssid[6],
    const uint8_t *passphrase, uint32_t passLen,
    uint8_t outPweX[32], uint8_t outPweY[32]);

/* Prepare SAE Commit scalar/element using caller-supplied 32B rand/mask entropy. */
bool ioQcomSaePrepareCommit(WcnSaeState *st,
    const uint8_t staMac[6], const uint8_t apBssid[6],
    const uint8_t *passphrase, uint32_t passLen,
    const uint8_t randEntropy32[32], const uint8_t maskEntropy32[32]);

/* Process AP Commit (peer_scalar + peer_element), deriving KCK[32], PMK[32], PMKID[16]. */
bool ioQcomSaeProcessPeerCommit(WcnSaeState *st,
    const uint8_t peerScalar[32], const uint8_t peerElemX[32], const uint8_t peerElemY[32]);

/* Compute 32-byte SAE Confirm hash for own (isOwn=true) or peer (isOwn=false) check. */
bool ioQcomSaeComputeConfirm(const WcnSaeState *st, bool isOwn,
    uint16_t sendConfirm, uint8_t outConfirm32[32]);

/* Verify AP's SAE Confirm hash in constant time. */
bool ioQcomSaeVerifyPeerConfirm(const WcnSaeState *st,
    uint16_t peerSendConfirm, const uint8_t peerConfirm32[32]);

/* Wipe all secret material from WcnSaeState. */
void ioQcomSaeZeroState(WcnSaeState *st);

/* 802.11 SAE Authentication frame builders & parsers (group 19 P-256). */
bool ioQcomSaeBuildCommitFrame(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    const WcnSaeState *st, const uint8_t *antiClogToken, uint32_t tokenLen,
    uint8_t *out, uint32_t cap, uint32_t *lenOut);

bool ioQcomSaeBuildConfirmFrame(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    const WcnSaeState *st, uint8_t *out, uint32_t cap, uint32_t *lenOut);

struct WcnSaeParsedAuth {
	uint16_t authAlg;
	uint16_t authSeq;
	uint16_t status;
	uint16_t groupId;
	bool     hasCommit;
	uint8_t  peerScalar[32];
	uint8_t  peerElemX[32];
	uint8_t  peerElemY[32];
	bool     hasAntiClogToken;
	uint32_t tokenLen;
	uint8_t  token[64];
	bool     hasConfirm;
	uint16_t peerSendConfirm;
	uint8_t  peerConfirm[32];
};

bool ioQcomSaeParseAuthFrame(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], WcnSaeParsedAuth *out);

#endif /* __cplusplus */
#endif /* IOQCOM_SAE_CRYPTO_H */
