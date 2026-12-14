/*
 * Qualcomm SM8150 WCN3990 Native WPA2-PSK / EAPOL-Key Crypto Module (IOQcomWpaCrypto).
 *
 * Self-contained, heap-free C++ implementation layered strictly on XNU's existing
 * BearSSL / libkern crypto primitives (SHA-1, SHA-256, AES-128):
 *   - HMAC-SHA1, HMAC-SHA256, AES-CMAC-128 (RFC 4493)
 *   - PBKDF2-HMAC-SHA1 (4096 rounds -> 32-byte WPA2 PMK, RFC 6070 / IEEE 802.11i)
 *   - IEEE 802.11i PRF-384 (SHA-1) & KDF-384 (SHA-256) -> 48-byte PTK (KCK/KEK/TK)
 *   - RFC 3394 AES-128 Key Unwrap (for GTK KDE in EAPOL-Key M3)
 *   - 802.1X EAPOL-Key M1..M4 parser, MIC verifier, GTK KDE extractor, and M2/M4 builders
 */
#ifndef IOQCOM_WPA_CRYPTO_H
#define IOQCOM_WPA_CRYPTO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus

enum : uint16_t {
	kWpaEtherTypeEapol      = 0x888eu,
	kWpaEapolTypeKey        = 3u,
	kWpaKeyDescTypeRsn      = 2u,

	/* IEEE 802.11i / 802.11-2020 Key Information bits (big-endian on wire). */
	kWpaKeyInfoVerMask      = 0x0007u,
	kWpaKeyInfoVerSae       = 0u, /* WPA3-SAE AKM-08: KDF-SHA-256 + AES-128-CMAC MIC */
	kWpaKeyInfoVerHmacSha1  = 2u, /* AES-CCMP + HMAC-SHA1-128 MIC */
	kWpaKeyInfoVerAesCmac   = 3u, /* AES-CCMP + AES-128-CMAC MIC (SHA-256 AKM) */
	kWpaKeyInfoPairwise     = (1u << 3),
	kWpaKeyInfoInstall      = (1u << 6),
	kWpaKeyInfoAck          = (1u << 7),
	kWpaKeyInfoMic          = (1u << 8),
	kWpaKeyInfoSecure       = (1u << 9),
	kWpaKeyInfoEncKeyData   = (1u << 12),

	kWpaEapolKeyFixedLen    = 99u, /* 4B EAPOL hdr + 95B EAPOL-Key fixed body */
};

struct WcnEapolKeyMsg {
	uint8_t  protoVer;
	uint8_t  descType;
	uint16_t keyInfo;
	uint16_t keyLen;
	uint8_t  replayCounter[8];
	uint8_t  nonce[32];
	uint8_t  rsc[8];
	uint8_t  mic[16];
	uint16_t keyDataLen;
	const uint8_t *keyData;
};

/* Core cryptographic primitives (heap-free, constant-time comparisons). */
void ioQcomWpaHmacSha1(const uint8_t *key, uint32_t keyLen,
    const uint8_t *data, uint32_t dataLen, uint8_t out20[20]);

void ioQcomWpaHmacSha256(const uint8_t *key, uint32_t keyLen,
    const uint8_t *data, uint32_t dataLen, uint8_t out32[32]);

bool ioQcomWpaAesCmac128(const uint8_t key16[16],
    const uint8_t *data, uint32_t dataLen, uint8_t out16[16]);

bool ioQcomWpaPbkdf2Sha1(const uint8_t *passphrase, uint32_t passLen,
    const uint8_t *ssid, uint32_t ssidLen, uint8_t outPmk32[32]);

/* Derives 48-byte PTK: KCK[0..15], KEK[16..31], TK[32..47]. */
bool ioQcomWpaDerivePtk(const uint8_t pmk32[32],
    const uint8_t aa[6], const uint8_t spa[6],
    const uint8_t anonce[32], const uint8_t snonce[32],
    bool useSha256Kdf, uint8_t outPtk48[48]);

/* RFC 3394 AES-128 Key Unwrap (wrappedLen must be >= 24 and multiple of 8). */
bool ioQcomWpaAesKeyUnwrap(const uint8_t kek16[16],
    const uint8_t *wrapped, uint32_t wrappedLen,
    uint8_t *outPlain, uint32_t outCap, uint32_t *outLen);

/* EAPOL-Key framing & RSN helpers (ethPayload starts at 802.1X version byte). */
bool ioQcomWpaParseEapolKey(const uint8_t *ethPayload, uint32_t len, WcnEapolKeyMsg *out);

bool ioQcomWpaVerifyEapolMic(const uint8_t *ethPayload, uint32_t len,
    const uint8_t kck16[16], uint16_t keyDescVer);

bool ioQcomWpaExtractGtkKde(const uint8_t *keyData, uint32_t keyDataLen,
    uint8_t *outGtk, uint32_t outGtkCap, uint32_t *outGtkLen, uint8_t *outKeyIdx);

/* Extract 802.11w IGTK KDE (OUI 00:0f:ac:09: 2B keyId + 6B IPN + 16B IGTK). */
bool ioQcomWpaExtractIgtkKde(const uint8_t *keyData, uint32_t keyDataLen,
    uint8_t outIgtk16[16], uint16_t *outKeyId, uint8_t outIpn6[6]);

/* Verify IEEE 802.11w BIP-CMAC-128 MMIE (IE 76, 18 B) on broadcast/multicast mgmt frame. */
bool ioQcomWpaVerifyBipCmac128(const uint8_t igtk16[16], uint16_t expectedKeyId,
    const uint8_t *mgmtFrame, uint32_t frameLen);

bool ioQcomWpaBuildRsnIe(bool useSha256Akm, bool pmfCapable,
    uint8_t *outBuf, uint32_t cap, uint32_t *outLen,
    bool useSaeAkm = false, bool pmfRequired = false, const uint8_t *pmkid16 = NULL);

bool ioQcomWpaBuildEapolM2(const uint8_t replayCounter[8], const uint8_t snonce[32],
    const uint8_t *rsnIe, uint32_t rsnIeLen,
    const uint8_t kck16[16], uint16_t keyDescVer,
    uint8_t *outBuf, uint32_t cap, uint32_t *outLen);

bool ioQcomWpaBuildEapolM4(const uint8_t replayCounter[8],
    const uint8_t kck16[16], uint16_t keyDescVer,
    uint8_t *outBuf, uint32_t cap, uint32_t *outLen);

#endif /* __cplusplus */
#endif /* IOQCOM_WPA_CRYPTO_H */
