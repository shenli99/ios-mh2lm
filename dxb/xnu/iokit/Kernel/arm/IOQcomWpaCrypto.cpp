/*
 * Qualcomm SM8150 WCN3990 Native WPA2-PSK / EAPOL-Key Crypto Module (IOQcomWpaCrypto).
 */
#include "IOQcomWpaCrypto.h"

#include <string.h>

#if defined(KERNEL)
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <libkern/crypto/sha1.h>
#include <libkern/crypto/sha2.h>
#include <libkern/crypto/aes.h>
#define WPA_CRYPTO_ACTIVE 1
#endif
#else
/* Host test build: link directly against XNU's staged BearSSL sources. */
#include "bearssl_hash.h"
#include "bearssl_block.h"
#define WPA_CRYPTO_ACTIVE 1
#endif

#if defined(WPA_CRYPTO_ACTIVE)

namespace {

static inline uint16_t
wpaBe16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void
wpaPutBe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)((v >> 8) & 0xffu);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline void
wpaPutBe32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)((v >> 24) & 0xffu);
	p[1] = (uint8_t)((v >> 16) & 0xffu);
	p[2] = (uint8_t)((v >> 8) & 0xffu);
	p[3] = (uint8_t)(v & 0xffu);
}

static inline void
wpaPutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static bool
wpaConstTimeEq(const uint8_t *a, const uint8_t *b, uint32_t n)
{
	uint8_t diff = 0u;
	for (uint32_t i = 0u; i < n; ++i) {
		diff |= (uint8_t)(a[i] ^ b[i]);
	}
	return diff == 0u;
}

static void
wpaZeroMem(volatile uint8_t *p, size_t n)
{
	while (n-- > 0u) {
		*p++ = 0u;
	}
}

/* ---- Platform-agnostic SHA-1 / SHA-256 / AES-128 block adapters ---- */

#if defined(KERNEL)

struct WpaSha1Ctx {
	SHA1_CTX c;
	void init(void) { SHA1Init(&c); }
	void update(const void *d, uint32_t n) { if (n > 0u) SHA1Update(&c, d, n); }
	void final(uint8_t out[20]) { SHA1Final(out, &c); }
};

struct WpaSha256Ctx {
	SHA256_CTX c;
	void init(void) { SHA256_Init(&c); }
	void update(const void *d, uint32_t n) { if (n > 0u) SHA256_Update(&c, d, n); }
	void final(uint8_t out[32]) { SHA256_Final(out, &c); }
};

static bool
wpaAes128EcbEncrypt(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16])
{
	aes_encrypt_ctx cx;
	uint8_t zeroIv[16];
	memset(zeroIv, 0, sizeof(zeroIv));
	if (aes_encrypt_key128(key16, &cx) != aes_good) {
		wpaZeroMem((volatile uint8_t *)&cx, sizeof(cx));
		return false;
	}
	aes_rval r = aes_encrypt_cbc(in16, zeroIv, 1u, out16, &cx);
	wpaZeroMem((volatile uint8_t *)&cx, sizeof(cx));
	return r == aes_good;
}

static bool
wpaAes128EcbDecrypt(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16])
{
	aes_decrypt_ctx cx;
	uint8_t zeroIv[16];
	memset(zeroIv, 0, sizeof(zeroIv));
	if (aes_decrypt_key128(key16, &cx) != aes_good) {
		wpaZeroMem((volatile uint8_t *)&cx, sizeof(cx));
		return false;
	}
	aes_rval r = aes_decrypt_cbc(in16, zeroIv, 1u, out16, &cx);
	wpaZeroMem((volatile uint8_t *)&cx, sizeof(cx));
	return r == aes_good;
}

#else /* Host test build using BearSSL directly */

struct WpaSha1Ctx {
	br_sha1_context c;
	void init(void) { br_sha1_init(&c); }
	void update(const void *d, uint32_t n) { if (n > 0u) br_sha1_update(&c, d, n); }
	void final(uint8_t out[20]) { br_sha1_out(&c, out); }
};

struct WpaSha256Ctx {
	br_sha256_context c;
	void init(void) { br_sha256_init(&c); }
	void update(const void *d, uint32_t n) { if (n > 0u) br_sha256_update(&c, d, n); }
	void final(uint8_t out[32]) { br_sha256_out(&c, out); }
};

static bool
wpaAes128EcbEncrypt(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16])
{
	br_aes_ct_cbcenc_keys cx;
	alignas(4) uint8_t alignedKey[16];
	uint8_t iv[16];
	memcpy(alignedKey, key16, 16u);
	memset(iv, 0, sizeof(iv));
	memcpy(out16, in16, 16u);
	br_aes_ct_cbcenc_init(&cx, alignedKey, 16u);
	br_aes_ct_cbcenc_run(&cx, iv, out16, 16u);
	wpaZeroMem(alignedKey, sizeof(alignedKey));
	wpaZeroMem((volatile uint8_t *)&cx, sizeof(cx));
	return true;
}

static bool
wpaAes128EcbDecrypt(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16])
{
	br_aes_ct_cbcdec_keys cx;
	alignas(4) uint8_t alignedKey[16];
	uint8_t iv[16];
	memcpy(alignedKey, key16, 16u);
	memset(iv, 0, sizeof(iv));
	memcpy(out16, in16, 16u);
	br_aes_ct_cbcdec_init(&cx, alignedKey, 16u);
	br_aes_ct_cbcdec_run(&cx, iv, out16, 16u);
	wpaZeroMem(alignedKey, sizeof(alignedKey));
	wpaZeroMem((volatile uint8_t *)&cx, sizeof(cx));
	return true;
}

#endif

static void
wpaCmacLeftShift1(const uint8_t in[16], uint8_t out[16])
{
	uint8_t carry = 0u;
	for (int i = 15; i >= 0; --i) {
		uint8_t b = in[i];
		out[i] = (uint8_t)((b << 1) | carry);
		carry = (uint8_t)((b >> 7) & 1u);
	}
}

static bool
wpaComputeEapolMic(const uint8_t *msg, uint32_t msgLen,
    const uint8_t kck16[16], uint16_t keyDescVer, uint8_t outMic16[16])
{
	if (!msg || msgLen < kWpaEapolKeyFixedLen || msgLen > 1024u) {
		return false;
	}
	uint8_t tmp[1024];
	memcpy(tmp, msg, msgLen);
	/* Zero the 16-byte Key MIC field at offset 81..96 (4B EAPOL + 77B key body). */
	memset(tmp + 81u, 0, 16u);

	if (keyDescVer == kWpaKeyInfoVerHmacSha1) {
		uint8_t d[20];
		ioQcomWpaHmacSha1(kck16, 16u, tmp, msgLen, d);
		memcpy(outMic16, d, 16u);
		wpaZeroMem(d, sizeof(d));
		return true;
	}
	if (keyDescVer == kWpaKeyInfoVerAesCmac || keyDescVer == kWpaKeyInfoVerSae) {
		return ioQcomWpaAesCmac128(kck16, tmp, msgLen, outMic16);
	}
	return false;
}

} /* namespace */

void
ioQcomWpaHmacSha1(const uint8_t *key, uint32_t keyLen,
    const uint8_t *data, uint32_t dataLen, uint8_t out20[20])
{
	uint8_t kBlock[64];
	uint8_t ipad[64];
	uint8_t opad[64];
	uint8_t inner[20];

	memset(kBlock, 0, sizeof(kBlock));
	if (key && keyLen > 64u) {
		WpaSha1Ctx hc;
		hc.init();
		hc.update(key, keyLen);
		hc.final(kBlock);
	} else if (key && keyLen > 0u) {
		memcpy(kBlock, key, keyLen);
	}

	for (uint32_t i = 0u; i < 64u; ++i) {
		ipad[i] = (uint8_t)(kBlock[i] ^ 0x36u);
		opad[i] = (uint8_t)(kBlock[i] ^ 0x5cu);
	}

	WpaSha1Ctx c;
	c.init();
	c.update(ipad, 64u);
	if (data && dataLen > 0u) {
		c.update(data, dataLen);
	}
	c.final(inner);

	c.init();
	c.update(opad, 64u);
	c.update(inner, 20u);
	c.final(out20);

	wpaZeroMem(kBlock, sizeof(kBlock));
	wpaZeroMem(ipad, sizeof(ipad));
	wpaZeroMem(opad, sizeof(opad));
	wpaZeroMem(inner, sizeof(inner));
}

void
ioQcomWpaHmacSha256(const uint8_t *key, uint32_t keyLen,
    const uint8_t *data, uint32_t dataLen, uint8_t out32[32])
{
	uint8_t kBlock[64];
	uint8_t ipad[64];
	uint8_t opad[64];
	uint8_t inner[32];

	memset(kBlock, 0, sizeof(kBlock));
	if (key && keyLen > 64u) {
		WpaSha256Ctx hc;
		hc.init();
		hc.update(key, keyLen);
		hc.final(kBlock);
	} else if (key && keyLen > 0u) {
		memcpy(kBlock, key, keyLen);
	}

	for (uint32_t i = 0u; i < 64u; ++i) {
		ipad[i] = (uint8_t)(kBlock[i] ^ 0x36u);
		opad[i] = (uint8_t)(kBlock[i] ^ 0x5cu);
	}

	WpaSha256Ctx c;
	c.init();
	c.update(ipad, 64u);
	if (data && dataLen > 0u) {
		c.update(data, dataLen);
	}
	c.final(inner);

	c.init();
	c.update(opad, 64u);
	c.update(inner, 32u);
	c.final(out32);

	wpaZeroMem(kBlock, sizeof(kBlock));
	wpaZeroMem(ipad, sizeof(ipad));
	wpaZeroMem(opad, sizeof(opad));
	wpaZeroMem(inner, sizeof(inner));
}

bool
ioQcomWpaAesCmac128(const uint8_t key16[16],
    const uint8_t *data, uint32_t dataLen, uint8_t out16[16])
{
	if (!key16 || !out16 || (dataLen > 0u && !data)) {
		return false;
	}
	uint8_t zero[16];
	uint8_t l[16];
	uint8_t k1[16];
	uint8_t k2[16];
	memset(zero, 0, sizeof(zero));
	if (!wpaAes128EcbEncrypt(key16, zero, l)) {
		return false;
	}
	wpaCmacLeftShift1(l, k1);
	if ((l[0] & 0x80u) != 0u) {
		k1[15] ^= 0x87u;
	}
	wpaCmacLeftShift1(k1, k2);
	if ((k1[0] & 0x80u) != 0u) {
		k2[15] ^= 0x87u;
	}

	uint32_t nBlocks = (dataLen + 15u) / 16u;
	bool complete = (dataLen > 0u) && ((dataLen % 16u) == 0u);
	if (nBlocks == 0u) {
		nBlocks = 1u;
		complete = false;
	}

	uint8_t x[16];
	uint8_t y[16];
	memset(x, 0, sizeof(x));

	for (uint32_t b = 0u; b + 1u < nBlocks; ++b) {
		for (uint32_t i = 0u; i < 16u; ++i) {
			y[i] = (uint8_t)(x[i] ^ data[b * 16u + i]);
		}
		if (!wpaAes128EcbEncrypt(key16, y, x)) {
			return false;
		}
	}

	uint8_t mLast[16];
	uint32_t remOff = (nBlocks - 1u) * 16u;
	uint32_t remLen = (dataLen > remOff) ? (dataLen - remOff) : 0u;
	if (complete) {
		for (uint32_t i = 0u; i < 16u; ++i) {
			mLast[i] = (uint8_t)(data[remOff + i] ^ k1[i]);
		}
	} else {
		memset(mLast, 0, sizeof(mLast));
		if (remLen > 0u) {
			memcpy(mLast, data + remOff, remLen);
		}
		mLast[remLen] = 0x80u;
		for (uint32_t i = 0u; i < 16u; ++i) {
			mLast[i] ^= k2[i];
		}
	}

	for (uint32_t i = 0u; i < 16u; ++i) {
		y[i] = (uint8_t)(x[i] ^ mLast[i]);
	}
	bool ok = wpaAes128EcbEncrypt(key16, y, out16);

	wpaZeroMem(l, sizeof(l));
	wpaZeroMem(k1, sizeof(k1));
	wpaZeroMem(k2, sizeof(k2));
	wpaZeroMem(x, sizeof(x));
	wpaZeroMem(y, sizeof(y));
	wpaZeroMem(mLast, sizeof(mLast));
	return ok;
}

bool
ioQcomWpaPbkdf2Sha1(const uint8_t *passphrase, uint32_t passLen,
    const uint8_t *ssid, uint32_t ssidLen, uint8_t outPmk32[32])
{
	if (!passphrase || passLen < 8u || passLen > 63u ||
	    !ssid || ssidLen == 0u || ssidLen > 32u || !outPmk32) {
		return false;
	}
	uint8_t salt[36];
	memcpy(salt, ssid, ssidLen);

	uint8_t u[20];
	uint8_t t[20];
	for (uint32_t blk = 1u; blk <= 2u; ++blk) {
		wpaPutBe32(salt + ssidLen, blk);
		ioQcomWpaHmacSha1(passphrase, passLen, salt, ssidLen + 4u, u);
		memcpy(t, u, 20u);
		for (uint32_t iter = 1u; iter < 4096u; ++iter) {
			ioQcomWpaHmacSha1(passphrase, passLen, u, 20u, u);
			for (uint32_t j = 0u; j < 20u; ++j) {
				t[j] ^= u[j];
			}
		}
		if (blk == 1u) {
			memcpy(outPmk32, t, 20u);
		} else {
			memcpy(outPmk32 + 20u, t, 12u);
		}
	}
	wpaZeroMem(u, sizeof(u));
	wpaZeroMem(t, sizeof(t));
	return true;
}

bool
ioQcomWpaDerivePtk(const uint8_t pmk32[32],
    const uint8_t aa[6], const uint8_t spa[6],
    const uint8_t anonce[32], const uint8_t snonce[32],
    bool useSha256Kdf, uint8_t outPtk48[48])
{
	if (!pmk32 || !aa || !spa || !anonce || !snonce || !outPtk48) {
		return false;
	}

	/* Context = min(AA, SPA) || max(AA, SPA) || min(ANonce, SNonce) || max(ANonce, SNonce) (76 B). */
	uint8_t ctx[76];
	if (memcmp(aa, spa, 6u) < 0) {
		memcpy(ctx + 0u, aa, 6u);
		memcpy(ctx + 6u, spa, 6u);
	} else {
		memcpy(ctx + 0u, spa, 6u);
		memcpy(ctx + 6u, aa, 6u);
	}
	if (memcmp(anonce, snonce, 32u) < 0) {
		memcpy(ctx + 12u, anonce, 32u);
		memcpy(ctx + 44u, snonce, 32u);
	} else {
		memcpy(ctx + 12u, snonce, 32u);
		memcpy(ctx + 44u, anonce, 32u);
	}

	static const char kLabel[] = "Pairwise key expansion";
	const uint32_t kLabelLen = 22u;

	if (!useSha256Kdf) {
		/* IEEE 802.11i PRF-384: 3 * HMAC-SHA1(PMK, label || 0x00 || ctx || i), i=0..2. */
		uint8_t input[22u + 1u + 76u + 1u];
		memcpy(input, kLabel, kLabelLen);
		input[kLabelLen] = 0u;
		memcpy(input + kLabelLen + 1u, ctx, 76u);

		uint8_t full[60];
		for (uint8_t i = 0u; i < 3u; ++i) {
			input[sizeof(input) - 1u] = i;
			ioQcomWpaHmacSha1(pmk32, 32u, input, (uint32_t)sizeof(input), full + (uint32_t)i * 20u);
		}
		memcpy(outPtk48, full, 48u);
		wpaZeroMem(full, sizeof(full));
		wpaZeroMem(input, sizeof(input));
	} else {
		/* IEEE 802.11w KDF-SHA256-384: 2 * HMAC-SHA256(PMK, le16(i) || label || ctx || le16(384)). */
		uint8_t input[2u + 22u + 76u + 2u];
		memcpy(input + 2u, kLabel, kLabelLen);
		memcpy(input + 2u + kLabelLen, ctx, 76u);
		wpaPutLe16(input + sizeof(input) - 2u, 384u);

		uint8_t full[64];
		for (uint16_t i = 1u; i <= 2u; ++i) {
			wpaPutLe16(input, i);
			ioQcomWpaHmacSha256(pmk32, 32u, input, (uint32_t)sizeof(input), full + (uint32_t)(i - 1u) * 32u);
		}
		memcpy(outPtk48, full, 48u);
		wpaZeroMem(full, sizeof(full));
		wpaZeroMem(input, sizeof(input));
	}
	wpaZeroMem(ctx, sizeof(ctx));
	return true;
}

bool
ioQcomWpaAesKeyUnwrap(const uint8_t kek16[16],
    const uint8_t *wrapped, uint32_t wrappedLen,
    uint8_t *outPlain, uint32_t outCap, uint32_t *outLen)
{
	if (!kek16 || !wrapped || !outPlain || !outLen ||
	    wrappedLen < 24u || (wrappedLen % 8u) != 0u || wrappedLen > 520u) {
		return false;
	}
	uint32_t n = (wrappedLen / 8u) - 1u;
	uint32_t plainLen = n * 8u;
	if (plainLen > outCap) {
		return false;
	}

	uint8_t a[8];
	uint8_t r[512];
	memcpy(a, wrapped, 8u);
	memcpy(r, wrapped + 8u, plainLen);

	uint8_t blkIn[16];
	uint8_t blkOut[16];
	for (int j = 5; j >= 0; --j) {
		for (uint32_t i = n; i >= 1u; --i) {
			uint32_t t = n * (uint32_t)j + i;
			memcpy(blkIn, a, 8u);
			blkIn[4] ^= (uint8_t)((t >> 24) & 0xffu);
			blkIn[5] ^= (uint8_t)((t >> 16) & 0xffu);
			blkIn[6] ^= (uint8_t)((t >> 8) & 0xffu);
			blkIn[7] ^= (uint8_t)(t & 0xffu);
			memcpy(blkIn + 8u, r + (i - 1u) * 8u, 8u);
			if (!wpaAes128EcbDecrypt(kek16, blkIn, blkOut)) {
				wpaZeroMem(a, sizeof(a));
				wpaZeroMem(r, sizeof(r));
				return false;
			}
			memcpy(a, blkOut, 8u);
			memcpy(r + (i - 1u) * 8u, blkOut + 8u, 8u);
		}
	}

	static const uint8_t kDefaultIv[8] = {
		0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u
	};
	bool ok = wpaConstTimeEq(a, kDefaultIv, 8u);
	if (ok) {
		memcpy(outPlain, r, plainLen);
		*outLen = plainLen;
	} else {
		*outLen = 0u;
	}
	wpaZeroMem(a, sizeof(a));
	wpaZeroMem(r, sizeof(r));
	wpaZeroMem(blkIn, sizeof(blkIn));
	wpaZeroMem(blkOut, sizeof(blkOut));
	return ok;
}

bool
ioQcomWpaParseEapolKey(const uint8_t *ethPayload, uint32_t len, WcnEapolKeyMsg *out)
{
	if (!ethPayload || !out || len < kWpaEapolKeyFixedLen) {
		return false;
	}
	uint8_t ver = ethPayload[0];
	uint8_t type = ethPayload[1];
	uint16_t bodyLen = wpaBe16(ethPayload + 2u);
	if (ver < 1u || type != kWpaEapolTypeKey || (uint32_t)bodyLen + 4u > len || bodyLen < 95u) {
		return false;
	}
	uint8_t descType = ethPayload[4];
	if (descType != kWpaKeyDescTypeRsn) {
		return false;
	}
	uint16_t keyDataLen = wpaBe16(ethPayload + 97u);
	if ((uint32_t)kWpaEapolKeyFixedLen + (uint32_t)keyDataLen > (uint32_t)bodyLen + 4u) {
		return false;
	}

	memset(out, 0, sizeof(*out));
	out->protoVer   = ver;
	out->descType   = descType;
	out->keyInfo    = wpaBe16(ethPayload + 5u);
	out->keyLen     = wpaBe16(ethPayload + 7u);
	memcpy(out->replayCounter, ethPayload + 9u, 8u);
	memcpy(out->nonce, ethPayload + 17u, 32u);
	memcpy(out->rsc, ethPayload + 65u, 8u);
	memcpy(out->mic, ethPayload + 81u, 16u);
	out->keyDataLen = keyDataLen;
	out->keyData    = (keyDataLen > 0u) ? (ethPayload + kWpaEapolKeyFixedLen) : NULL;
	return true;
}

bool
ioQcomWpaVerifyEapolMic(const uint8_t *ethPayload, uint32_t len,
    const uint8_t kck16[16], uint16_t keyDescVer)
{
	WcnEapolKeyMsg msg;
	if (!kck16 || !ioQcomWpaParseEapolKey(ethPayload, len, &msg)) {
		return false;
	}
	uint32_t eapolLen = (uint32_t)wpaBe16(ethPayload + 2u) + 4u;
	uint8_t calc[16];
	if (!wpaComputeEapolMic(ethPayload, eapolLen, kck16, keyDescVer, calc)) {
		return false;
	}
	bool ok = wpaConstTimeEq(calc, msg.mic, 16u);
	wpaZeroMem(calc, sizeof(calc));
	return ok;
}

bool
ioQcomWpaExtractGtkKde(const uint8_t *keyData, uint32_t keyDataLen,
    uint8_t *outGtk, uint32_t outGtkCap, uint32_t *outGtkLen, uint8_t *outKeyIdx)
{
	if (!keyData || !outGtk || !outGtkLen || !outKeyIdx) {
		return false;
	}
	uint32_t pos = 0u;
	while (pos + 2u <= keyDataLen) {
		uint8_t elemId = keyData[pos];
		if (elemId == 0xdd && keyData[pos + 1u] == 0u) {
			/* IEEE 802.11i padding terminator (0xdd 0x00). */
			break;
		}
		uint8_t elemLen = keyData[pos + 1u];
		pos += 2u;
		if (pos + elemLen > keyDataLen) {
			break;
		}
		/* GTK KDE: OUI 00:0f:ac, Data Type 01, 2B [keyIdx|Tx, rsvd], GTK bytes (16B CCMP / 32B TKIP). */
		if (elemId == 0xdd && elemLen >= 6u &&
		    keyData[pos + 0u] == 0x00u && keyData[pos + 1u] == 0x0fu &&
		    keyData[pos + 2u] == 0xacu && keyData[pos + 3u] == 0x01u) {
			uint8_t keyIdx = (uint8_t)(keyData[pos + 4u] & 0x03u);
			uint32_t gtkLen = (uint32_t)elemLen - 6u;
			if (gtkLen == 16u || gtkLen == 32u) {
				if (gtkLen > outGtkCap) {
					return false;
				}
				memcpy(outGtk, keyData + pos + 6u, gtkLen);
				*outGtkLen = gtkLen;
				*outKeyIdx = keyIdx;
				return true;
			}
		}
		pos += elemLen;
	}
	return false;
}

bool
ioQcomWpaExtractIgtkKde(const uint8_t *keyData, uint32_t keyDataLen,
    uint8_t outIgtk16[16], uint16_t *outKeyId, uint8_t outIpn6[6])
{
	if (!keyData || !outIgtk16 || !outKeyId) return false;
	uint32_t pos = 0u;
	while (pos + 2u <= keyDataLen) {
		uint8_t elemId = keyData[pos];
		if (elemId == 0xdd && keyData[pos + 1u] == 0u) break;
		uint8_t elemLen = keyData[pos + 1u];
		pos += 2u;
		if (pos + elemLen > keyDataLen) break;
		/* IGTK KDE: OUI 00:0f:ac, Data Type 09, 2B KeyID (LE), 6B IPN, 16B IGTK (total elemLen=28). */
		if (elemId == 0xdd && elemLen == 28u &&
		    keyData[pos + 0u] == 0x00u && keyData[pos + 1u] == 0x0fu &&
		    keyData[pos + 2u] == 0xacu && keyData[pos + 3u] == 0x09u) {
			*outKeyId = (uint16_t)((uint16_t)keyData[pos + 4u] | ((uint16_t)keyData[pos + 5u] << 8));
			if (outIpn6) memcpy(outIpn6, keyData + pos + 6u, 6u);
			memcpy(outIgtk16, keyData + pos + 12u, 16u);
			return true;
		}
		pos += elemLen;
	}
	return false;
}

bool
ioQcomWpaVerifyBipCmac128(const uint8_t igtk16[16], uint16_t expectedKeyId,
    const uint8_t *mgmtFrame, uint32_t frameLen)
{
	/* Minimum: 24B 802.11 mgmt header + 2B fixed body + 18B MMIE (IE 76, len 16). */
	if (!igtk16 || !mgmtFrame || frameLen < 24u + 18u || frameLen > 244u) {
		return false;
	}
	const uint8_t *mmie = mgmtFrame + frameLen - 18u;
	if (mmie[0] != 76u || mmie[1] != 16u) return false;
	uint16_t keyId = (uint16_t)((uint16_t)mmie[2] | ((uint16_t)mmie[3] << 8));
	if (keyId != expectedKeyId) return false;

	/* IEEE 802.11-2020 §12.5.4.4 BIP AAD: FC(2, retry/pwr/moredata masked) || A1(6) || A2(6) || A3(6)
	 * || management body up to MMIE || MMIE(10B hdr+keyId+ipn) || zero(8B). */
	uint32_t bodyLen = frameLen - 24u;
	uint32_t aadLen = 20u + bodyLen;
	uint8_t aad[240];
	if (aadLen > sizeof(aad)) return false;

	aad[0] = mgmtFrame[0];
	aad[1] = (uint8_t)(mgmtFrame[1] & ~(0x08u | 0x10u | 0x20u)); /* Mask Retry|PwrMgt|MoreData */
	memcpy(aad +  2u, mgmtFrame +  4u, 6u); /* A1 */
	memcpy(aad +  8u, mgmtFrame + 10u, 6u); /* A2 */
	memcpy(aad + 14u, mgmtFrame + 16u, 6u); /* A3 */
	memcpy(aad + 20u, mgmtFrame + 24u, bodyLen);
	memset(aad + aadLen - 8u, 0, 8u); /* Zero MIC field in MMIE */

	uint8_t cmac[16];
	bool ok = ioQcomWpaAesCmac128(igtk16, aad, aadLen, cmac) &&
	    wpaConstTimeEq(cmac, mmie + 10u, 8u);
	wpaZeroMem(cmac, sizeof(cmac));
	return ok;
}

bool
ioQcomWpaBuildRsnIe(bool useSha256Akm, bool pmfCapable,
    uint8_t *outBuf, uint32_t cap, uint32_t *outLen,
    bool useSaeAkm, bool pmfRequired, const uint8_t *pmkid16)
{
	if (!outBuf || !outLen) {
		return false;
	}
	bool wantPmf = useSaeAkm || pmfRequired || pmfCapable;
	bool wantMfpr = useSaeAkm || pmfRequired;
	uint32_t extra = 0u;
	if (wantPmf) {
		extra = 2u + (pmkid16 ? 16u : 0u) + 4u; /* PMKID count + [PMKID] + BIP-CMAC-128 GMCS */
	} else if (pmkid16) {
		extra = 2u + 16u;
	}
	uint32_t total = 22u + extra;
	if (cap < total) return false;

	/* Standard 22-byte RSN IE base: CCMP-128 group + CCMP-128 pairwise + AKM (2=PSK, 6=PSK-SHA256, 8=SAE). */
	static const uint8_t kBase[22] = {
		0x30u, 20u,
		0x01u, 0x00u,                         /* Version 1 */
		0x00u, 0x0fu, 0xacu, 0x04u,           /* Group cipher: CCMP-128 */
		0x01u, 0x00u,                         /* Pairwise count: 1 */
		0x00u, 0x0fu, 0xacu, 0x04u,           /* Pairwise cipher: CCMP-128 */
		0x01u, 0x00u,                         /* AKM count: 1 */
		0x00u, 0x0fu, 0xacu, 0x02u,           /* AKM: PSK (2), PSK-SHA256 (6), or SAE (8) */
		0x00u, 0x00u                          /* RSN Capabilities */
	};
	memcpy(outBuf, kBase, 22u);
	outBuf[1] = (uint8_t)(total - 2u);
	if (useSaeAkm) {
		outBuf[19] = 0x08u;
	} else if (useSha256Akm) {
		outBuf[19] = 0x06u;
	}
	if (wantPmf) {
		outBuf[20] = (uint8_t)(0x80u | (wantMfpr ? 0x40u : 0x00u)); /* MFPC (bit 7) | MFPR (bit 6) */
	}
	uint32_t pos = 22u;
	if (wantPmf || pmkid16) {
		wpaPutLe16(outBuf + pos, pmkid16 ? 1u : 0u);
		pos += 2u;
		if (pmkid16) {
			memcpy(outBuf + pos, pmkid16, 16u);
			pos += 16u;
		}
	}
	if (wantPmf) {
		/* Group Management Cipher Suite: 00:0f:ac:06 (BIP-CMAC-128). */
		outBuf[pos + 0u] = 0x00u;
		outBuf[pos + 1u] = 0x0fu;
		outBuf[pos + 2u] = 0xacu;
		outBuf[pos + 3u] = 0x06u;
		pos += 4u;
	}
	*outLen = pos;
	return true;
}

bool
ioQcomWpaBuildEapolM2(const uint8_t replayCounter[8], const uint8_t snonce[32],
    const uint8_t *rsnIe, uint32_t rsnIeLen,
    const uint8_t kck16[16], uint16_t keyDescVer,
    uint8_t *outBuf, uint32_t cap, uint32_t *outLen)
{
	if (!replayCounter || !snonce || !rsnIe || rsnIeLen == 0u || rsnIeLen > 256u ||
	    !kck16 || !outBuf || !outLen) {
		return false;
	}
	uint32_t total = kWpaEapolKeyFixedLen + rsnIeLen;
	if (total > cap) {
		return false;
	}
	memset(outBuf, 0, total);
	outBuf[0] = 0x01u; /* 802.1X-2001 */
	outBuf[1] = kWpaEapolTypeKey;
	wpaPutBe16(outBuf + 2u, (uint16_t)(total - 4u));
	outBuf[4] = kWpaKeyDescTypeRsn;
	uint16_t keyInfo = (uint16_t)((keyDescVer & kWpaKeyInfoVerMask) |
	    kWpaKeyInfoPairwise | kWpaKeyInfoMic);
	wpaPutBe16(outBuf + 5u, keyInfo);
	wpaPutBe16(outBuf + 7u, 0u); /* Key Length = 0 in M2 */
	memcpy(outBuf + 9u, replayCounter, 8u);
	memcpy(outBuf + 17u, snonce, 32u);
	wpaPutBe16(outBuf + 97u, (uint16_t)rsnIeLen);
	memcpy(outBuf + 99u, rsnIe, rsnIeLen);

	uint8_t mic[16];
	if (!wpaComputeEapolMic(outBuf, total, kck16, keyDescVer, mic)) {
		return false;
	}
	memcpy(outBuf + 81u, mic, 16u);
	wpaZeroMem(mic, sizeof(mic));
	*outLen = total;
	return true;
}

bool
ioQcomWpaBuildEapolM4(const uint8_t replayCounter[8],
    const uint8_t kck16[16], uint16_t keyDescVer,
    uint8_t *outBuf, uint32_t cap, uint32_t *outLen)
{
	if (!replayCounter || !kck16 || !outBuf || !outLen || cap < kWpaEapolKeyFixedLen) {
		return false;
	}
	memset(outBuf, 0, kWpaEapolKeyFixedLen);
	outBuf[0] = 0x01u;
	outBuf[1] = kWpaEapolTypeKey;
	wpaPutBe16(outBuf + 2u, (uint16_t)(kWpaEapolKeyFixedLen - 4u));
	outBuf[4] = kWpaKeyDescTypeRsn;
	uint16_t keyInfo = (uint16_t)((keyDescVer & kWpaKeyInfoVerMask) |
	    kWpaKeyInfoPairwise | kWpaKeyInfoMic | kWpaKeyInfoSecure);
	wpaPutBe16(outBuf + 5u, keyInfo);
	wpaPutBe16(outBuf + 7u, 0u);
	memcpy(outBuf + 9u, replayCounter, 8u);

	uint8_t mic[16];
	if (!wpaComputeEapolMic(outBuf, kWpaEapolKeyFixedLen, kck16, keyDescVer, mic)) {
		return false;
	}
	memcpy(outBuf + 81u, mic, 16u);
	wpaZeroMem(mic, sizeof(mic));
	*outLen = kWpaEapolKeyFixedLen;
	return true;
}

#endif /* WPA_CRYPTO_ACTIVE */
