/*
 * SweetKeyStoreCore.h
 *
 * Self-contained, heap-free RFC 3394 AES-256 Key Wrap + dual-slot persistent
 * keybag engine for SWEET / MH2LM AppleKeyStore (iOS 16.7 / XNU-8796).
 *
 * Shared single-source-of-truth between:
 *   1. XNU-8796 kernel driver (iokit/Kernel/arm/SweetKeyStore.cpp)
 *   2. Host ASan+UBSan+mutation test suite (tools/tests/test-mh2lm-keystore.py)
 *
 * Safety & persistence invariants:
 *   - Zero filesystem encryption (CONFIG_PROTECT stays disabled; /private/var
 *     is never encrypted or locked out).
 *   - Real RFC 3394 AES-256 Key Wrap verified at startup against RFC 3394 s4.6.
 *   - Dual-slot 4 KiB persistence at /private/var/sweet-keybag (monotonic
 *     generation + SHA-256 integrity digest); torn writes fall back to the
 *     surviving slot; double corruption fails closed (kIOReturnNotPermitted);
 *     boot-arg sweet_aks_reset=1 wipes and reinitializes both slots cleanly.
 *   - Strict securityd ks_crypt error-code contract:
 *       0xe00002d8 (kIOReturnNotReady)     storage not yet mounted RW
 *       0xe00002e2 (kIOReturnNotPermitted) keybag damaged or tier locked
 *       0xe00002f0 (kIOReturnNotFound)     unknown class or akpu w/o passcode
 *       0xe00002c2 (kIOReturnBadArgument)  invalid length / null args
 *       0xe00002bc (kIOReturnError)        RFC 3394 ICV mismatch / wrong class
 */

#ifndef _IOKIT_SWEET_KEYSTORE_CORE_H
#define _IOKIT_SWEET_KEYSTORE_CORE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#if defined(KERNEL)
#include <libkern/crypto/sha2.h>
#include <libkern/crypto/aes.h>
#else
#include "bearssl_hash.h"
#include "bearssl_block.h"
#endif

/* =========================================================================
 * Constants & Error Codes (matching IOKit IOReturn & securityd ks_crypt)
 * ========================================================================= */

#define SWEET_AKS_RET_SUCCESS        ((int32_t)0x00000000)
#define SWEET_AKS_RET_ERROR          ((int32_t)0xe00002bc) /* kIOReturnError -> errSecDecode */
#define SWEET_AKS_RET_NO_SPACE       ((int32_t)0xe00002bf) /* kIOReturnNoSpace */
#define SWEET_AKS_RET_BAD_ARGUMENT   ((int32_t)0xe00002c2) /* kIOReturnBadArgument */
#define SWEET_AKS_RET_UNSUPPORTED    ((int32_t)0xe00002c7) /* kIOReturnUnsupported */
#define SWEET_AKS_RET_NOT_READY      ((int32_t)0xe00002d8) /* kIOReturnNotReady */
#define SWEET_AKS_RET_NOT_PERMITTED  ((int32_t)0xe00002e2) /* kIOReturnNotPermitted */
#define SWEET_AKS_RET_NOT_FOUND      ((int32_t)0xe00002f0) /* kIOReturnNotFound -> errSecNotAvailable */

#define SWEET_AKS_SYSTEM_HANDLE      0u
#define SWEET_AKS_LOCK_STATE         0x4u /* unlocked since boot */

#define SWEET_AKS_BAG_PATH           "/private/var/sweet-keybag"
#define SWEET_AKS_SLOT_SIZE          4096u
#define SWEET_AKS_EXPECTED_MODE      0600u
#define SWEET_AKS_EXPECTED_UID       0u
#define SWEET_AKS_EXPECTED_GID       0u
#define SWEET_AKS_MAGIC              0x53574b42u /* 'SWKB' */
#define SWEET_AKS_VERSION            1u

#define SWEET_AKS_ROOT_SIZE          32u
#define SWEET_AKS_KW_OVERHEAD        8u
#define SWEET_AKS_MIN_WRAP_KEY       16u
#define SWEET_AKS_MAX_WRAP_KEY       64u
#define SWEET_AKS_MAX_GRACE          (4u * 3600u)
#define SWEET_AKS_MAX_UNLOCK_ATTEMPTS 10u

/* Portable XNU/BSD errno values for F_FULLFSYNC fallback classification */
#define SWEET_AKS_ERRNO_EINVAL       22
#define SWEET_AKS_ERRNO_ENOTTY       25
#define SWEET_AKS_ERRNO_ENOTSUP      45

enum {
	SWEET_AKS_SYNC_FULL_OK        = 0,
	SWEET_AKS_SYNC_FALLBACK_FSYNC = 1,
	SWEET_AKS_SYNC_ERR            = 2,
};

/* Keychain protection tiers (future-ready for passcode/lockscreen) */
enum {
	SWEET_AKS_TIER_A       = 0, /* classes 1, 6 (ak), 9 (aku) */
	SWEET_AKS_TIER_B       = 1, /* class 2 */
	SWEET_AKS_TIER_C       = 2, /* classes 3, 7 (ck), 10 (cku) */
	SWEET_AKS_TIER_P       = 3, /* class 12 (akpu) - requires passcode */
	SWEET_AKS_TIER_D       = 4, /* classes 4, 8 (dk), 11 (dku) */
	SWEET_AKS_TIER_COUNT   = 5,
	SWEET_AKS_TIER_INVALID = -1,
};

/* =========================================================================
 * Low-level Helpers (Zero-Heap, Constant-Time)
 * ========================================================================= */

static inline void
sweet_aks_wipe(void *ptr, size_t len)
{
	volatile uint8_t *p = (volatile uint8_t *)ptr;
	while (len-- > 0u) {
		*p++ = 0u;
	}
}

static inline bool
sweet_aks_ct_eq(const uint8_t *a, const uint8_t *b, size_t len)
{
	uint8_t diff = 0u;
	for (size_t i = 0u; i < len; ++i) {
		diff |= (uint8_t)(a[i] ^ b[i]);
	}
	return diff == 0u;
}

static inline void
sweet_aks_store32_le(uint8_t out[4], uint32_t v)
{
	out[0] = (uint8_t)(v & 0xffu);
	out[1] = (uint8_t)((v >> 8) & 0xffu);
	out[2] = (uint8_t)((v >> 16) & 0xffu);
	out[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void
sweet_aks_store64_le(uint8_t out[8], uint64_t v)
{
	for (uint32_t i = 0u; i < 8u; ++i) {
		out[i] = (uint8_t)((v >> (8u * i)) & 0xffu);
	}
}

static inline bool
sweet_aks_perm_needs_repair(uint16_t mode, uint32_t uid, uint32_t gid)
{
	return ((mode & 07777u) != SWEET_AKS_EXPECTED_MODE) ||
	       (uid != SWEET_AKS_EXPECTED_UID) ||
	       (gid != SWEET_AKS_EXPECTED_GID);
}

static inline int
sweet_aks_select_sync_policy(int fullSyncErr)
{
	if (fullSyncErr == 0) {
		return SWEET_AKS_SYNC_FULL_OK;
	}
	if (fullSyncErr == SWEET_AKS_ERRNO_EINVAL ||
	    fullSyncErr == SWEET_AKS_ERRNO_ENOTTY ||
	    fullSyncErr == SWEET_AKS_ERRNO_ENOTSUP) {
		return SWEET_AKS_SYNC_FALLBACK_FSYNC;
	}
	return SWEET_AKS_SYNC_ERR;
}

/* =========================================================================
 * Platform Crypto Adapter (XNU libkern vs Host BearSSL)
 * ========================================================================= */

#if defined(KERNEL)

struct SweetAksSha256 {
	SHA256_CTX ctx;
};

static inline void
sweet_aks_sha256_init(struct SweetAksSha256 *s)
{
	SHA256_Init(&s->ctx);
}

static inline void
sweet_aks_sha256_update(struct SweetAksSha256 *s, const void *data, size_t len)
{
	if (len > 0u) {
		SHA256_Update(&s->ctx, data, len);
	}
}

static inline void
sweet_aks_sha256_final(struct SweetAksSha256 *s, uint8_t out[32])
{
	SHA256_Final(out, &s->ctx);
	sweet_aks_wipe(s, sizeof(*s));
}

static inline bool
sweet_aks_aes256_ecb_encrypt(const uint8_t key32[32], const uint8_t in16[16], uint8_t out16[16])
{
	aes_encrypt_ctx cx;
	uint8_t zeroIv[16];
	memset(zeroIv, 0, sizeof(zeroIv));
	if (aes_encrypt_key256(key32, &cx) != aes_good) {
		sweet_aks_wipe(&cx, sizeof(cx));
		return false;
	}
	aes_rval r = aes_encrypt_cbc(in16, zeroIv, 1u, out16, &cx);
	sweet_aks_wipe(&cx, sizeof(cx));
	return r == aes_good;
}

static inline bool
sweet_aks_aes256_ecb_decrypt(const uint8_t key32[32], const uint8_t in16[16], uint8_t out16[16])
{
	aes_decrypt_ctx cx;
	uint8_t zeroIv[16];
	memset(zeroIv, 0, sizeof(zeroIv));
	if (aes_decrypt_key256(key32, &cx) != aes_good) {
		sweet_aks_wipe(&cx, sizeof(cx));
		return false;
	}
	aes_rval r = aes_decrypt_cbc(in16, zeroIv, 1u, out16, &cx);
	sweet_aks_wipe(&cx, sizeof(cx));
	return r == aes_good;
}

#else /* Host test build using BearSSL */

struct SweetAksSha256 {
	br_sha256_context ctx;
};

static inline void
sweet_aks_sha256_init(struct SweetAksSha256 *s)
{
	br_sha256_init(&s->ctx);
}

static inline void
sweet_aks_sha256_update(struct SweetAksSha256 *s, const void *data, size_t len)
{
	if (len > 0u) {
		br_sha256_update(&s->ctx, data, len);
	}
}

static inline void
sweet_aks_sha256_final(struct SweetAksSha256 *s, uint8_t out[32])
{
	br_sha256_out(&s->ctx, out);
	sweet_aks_wipe(s, sizeof(*s));
}

static inline bool
sweet_aks_aes256_ecb_encrypt(const uint8_t key32[32], const uint8_t in16[16], uint8_t out16[16])
{
	br_aes_ct_cbcenc_keys cx;
	uint8_t iv[16];
	memset(iv, 0, sizeof(iv));
	memcpy(out16, in16, 16u);
	br_aes_ct_cbcenc_init(&cx, key32, 32u);
	br_aes_ct_cbcenc_run(&cx, iv, out16, 16u);
	sweet_aks_wipe(&cx, sizeof(cx));
	return true;
}

static inline bool
sweet_aks_aes256_ecb_decrypt(const uint8_t key32[32], const uint8_t in16[16], uint8_t out16[16])
{
	br_aes_ct_cbcdec_keys cx;
	uint8_t iv[16];
	memset(iv, 0, sizeof(iv));
	memcpy(out16, in16, 16u);
	br_aes_ct_cbcdec_init(&cx, key32, 32u);
	br_aes_ct_cbcdec_run(&cx, iv, out16, 16u);
	sweet_aks_wipe(&cx, sizeof(cx));
	return true;
}

#endif

/* =========================================================================
 * RFC 3394 AES-256 Key Wrap / Unwrap (Heap-Free, Constant-Time ICV)
 * ========================================================================= */

static inline bool
sweet_aks_kw_plain_len_valid(size_t plainLen)
{
	return plainLen >= SWEET_AKS_MIN_WRAP_KEY &&
	       plainLen <= SWEET_AKS_MAX_WRAP_KEY &&
	       ((plainLen & 7u) == 0u);
}

static inline bool
sweet_aks_aes256_kw_wrap(const uint8_t kek[32],
    const uint8_t *plain, size_t plainLen, uint8_t *wrappedOut)
{
	if (kek == NULL || plain == NULL || wrappedOut == NULL ||
	    !sweet_aks_kw_plain_len_valid(plainLen)) {
		return false;
	}
	const size_t n = plainLen / 8u;
	uint8_t a[8];
	uint8_t r[SWEET_AKS_MAX_WRAP_KEY];
	uint8_t blkIn[16];
	uint8_t blkOut[16];

	memset(a, 0xa6, sizeof(a));
	memcpy(r, plain, plainLen);

	bool ok = true;
	for (size_t j = 0u; j < 6u && ok; ++j) {
		for (size_t i = 1u; i <= n; ++i) {
			memcpy(blkIn, a, 8u);
			memcpy(blkIn + 8u, r + (i - 1u) * 8u, 8u);
			if (!sweet_aks_aes256_ecb_encrypt(kek, blkIn, blkOut)) {
				ok = false;
				break;
			}
			uint64_t t = (uint64_t)(n * j + i);
			memcpy(a, blkOut, 8u);
			for (int k = 7; k >= 0; --k) {
				a[k] ^= (uint8_t)(t & 0xffu);
				t >>= 8;
			}
			memcpy(r + (i - 1u) * 8u, blkOut + 8u, 8u);
		}
	}

	if (ok) {
		memcpy(wrappedOut, a, 8u);
		memcpy(wrappedOut + 8u, r, plainLen);
	} else {
		sweet_aks_wipe(wrappedOut, plainLen + SWEET_AKS_KW_OVERHEAD);
	}
	sweet_aks_wipe(a, sizeof(a));
	sweet_aks_wipe(r, sizeof(r));
	sweet_aks_wipe(blkIn, sizeof(blkIn));
	sweet_aks_wipe(blkOut, sizeof(blkOut));
	return ok;
}

static inline bool
sweet_aks_aes256_kw_unwrap(const uint8_t kek[32],
    const uint8_t *wrapped, size_t wrappedLen, uint8_t *plainOut)
{
	if (kek == NULL || wrapped == NULL || plainOut == NULL ||
	    wrappedLen < SWEET_AKS_MIN_WRAP_KEY + SWEET_AKS_KW_OVERHEAD ||
	    wrappedLen > SWEET_AKS_MAX_WRAP_KEY + SWEET_AKS_KW_OVERHEAD ||
	    ((wrappedLen - SWEET_AKS_KW_OVERHEAD) & 7u) != 0u) {
		return false;
	}
	const size_t plainLen = wrappedLen - SWEET_AKS_KW_OVERHEAD;
	const size_t n = plainLen / 8u;
	uint8_t a[8];
	uint8_t r[SWEET_AKS_MAX_WRAP_KEY];
	uint8_t blkIn[16];
	uint8_t blkOut[16];
	static const uint8_t kExpectedIv[8] = {
		0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u
	};

	memcpy(a, wrapped, 8u);
	memcpy(r, wrapped + 8u, plainLen);

	bool ok = true;
	for (int j = 5; j >= 0 && ok; --j) {
		for (size_t i = n; i >= 1u; --i) {
			uint64_t t = (uint64_t)(n * (size_t)j + i);
			memcpy(blkIn, a, 8u);
			for (int k = 7; k >= 0; --k) {
				blkIn[k] ^= (uint8_t)(t & 0xffu);
				t >>= 8;
			}
			memcpy(blkIn + 8u, r + (i - 1u) * 8u, 8u);
			if (!sweet_aks_aes256_ecb_decrypt(kek, blkIn, blkOut)) {
				ok = false;
				break;
			}
			memcpy(a, blkOut, 8u);
			memcpy(r + (i - 1u) * 8u, blkOut + 8u, 8u);
		}
	}

	bool valid = ok && sweet_aks_ct_eq(a, kExpectedIv, 8u);
	if (valid) {
		memcpy(plainOut, r, plainLen);
	} else {
		sweet_aks_wipe(plainOut, plainLen);
	}
	sweet_aks_wipe(a, sizeof(a));
	sweet_aks_wipe(r, sizeof(r));
	sweet_aks_wipe(blkIn, sizeof(blkIn));
	sweet_aks_wipe(blkOut, sizeof(blkOut));
	return valid;
}

/* Official RFC 3394 s4.6 (256-bit KEK, 256-bit Key Data) + tamper rejection self-test */
static inline bool
sweet_aks_crypto_selftest(void)
{
	static const uint8_t kKek[32] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
		0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
	};
	static const uint8_t kPlain[32] = {
		0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	};
	static const uint8_t kExpectedWrap[40] = {
		0x28, 0xc9, 0xf4, 0x04, 0xc4, 0xb8, 0x10, 0xf4,
		0xcb, 0xcc, 0xb3, 0x5c, 0xfb, 0x87, 0xf8, 0x26,
		0x3f, 0x57, 0x86, 0xe2, 0xd8, 0x0e, 0xd3, 0x26,
		0xcb, 0xc7, 0xf0, 0xe7, 0x1a, 0x99, 0xf4, 0x3b,
		0xfb, 0x98, 0x8b, 0x9b, 0x7a, 0x02, 0xdd, 0x21,
	};
	uint8_t wrapped[40];
	uint8_t unwrapped[32];

	if (!sweet_aks_aes256_kw_wrap(kKek, kPlain, sizeof(kPlain), wrapped)) {
		return false;
	}
	if (!sweet_aks_ct_eq(wrapped, kExpectedWrap, sizeof(kExpectedWrap))) {
		return false;
	}
	if (!sweet_aks_aes256_kw_unwrap(kKek, wrapped, sizeof(wrapped), unwrapped)) {
		return false;
	}
	if (!sweet_aks_ct_eq(unwrapped, kPlain, sizeof(kPlain))) {
		return false;
	}
	/* Flip 1 bit -> unwrap MUST reject */
	wrapped[19] ^= 0x01u;
	if (sweet_aks_aes256_kw_unwrap(kKek, wrapped, sizeof(wrapped), unwrapped)) {
		return false;
	}
	return true;
}

/* =========================================================================
 * Class -> Tier Mapping & DER Helpers
 * ========================================================================= */

static inline int
sweet_aks_class_to_tier(uint32_t keyClass)
{
	switch (keyClass) {
	case 1u:  /* kAKSKeyClassA */
	case 6u:  /* ak  - WhenUnlocked */
	case 9u:  /* aku - WhenUnlockedThisDeviceOnly */
		return SWEET_AKS_TIER_A;
	case 2u:  /* kAKSKeyClassB */
		return SWEET_AKS_TIER_B;
	case 3u:  /* kAKSKeyClassC */
	case 7u:  /* ck  - AfterFirstUnlock */
	case 10u: /* cku - AfterFirstUnlockThisDeviceOnly */
		return SWEET_AKS_TIER_C;
	case 12u: /* akpu - WhenPasscodeSetThisDeviceOnly */
		return SWEET_AKS_TIER_P;
	case 4u:  /* kAKSKeyClassD */
	case 8u:  /* dk  - Always */
	case 11u: /* dku - AlwaysThisDeviceOnly */
		return SWEET_AKS_TIER_D;
	default:
		return SWEET_AKS_TIER_INVALID;
	}
}

static inline void
sweet_aks_derive_class_kek(const uint8_t tierRoot[32], uint32_t keyClass, uint8_t kekOut[32])
{
	static const uint8_t kDomain[16] = {
		'S','W','E','E','T','-','A','K','S','-','K','E','K','-','V','1'
	};
	uint8_t clsLe[4];
	sweet_aks_store32_le(clsLe, keyClass);

	struct SweetAksSha256 s;
	sweet_aks_sha256_init(&s);
	sweet_aks_sha256_update(&s, kDomain, sizeof(kDomain));
	sweet_aks_sha256_update(&s, tierRoot, SWEET_AKS_ROOT_SIZE);
	sweet_aks_sha256_update(&s, clsLe, sizeof(clsLe));
	sweet_aks_sha256_final(&s, kekOut);
}

/* Append DER SEQUENCE { UTF8String key, INTEGER u32 } */
static inline size_t
sweet_aks_der_put_u32(uint8_t *buf, size_t off, const char *key, uint32_t value)
{
	size_t klen = strlen(key);
	uint8_t ibuf[5];
	size_t ilen = 0u;

	if (value == 0u) {
		ibuf[0] = 0u;
		ilen = 1u;
	} else {
		uint8_t tmp[4];
		size_t n = 0u;
		uint32_t v = value;
		while (v > 0u) {
			tmp[n++] = (uint8_t)(v & 0xffu);
			v >>= 8;
		}
		if ((tmp[n - 1u] & 0x80u) != 0u) {
			ibuf[ilen++] = 0u;
		}
		while (n-- > 0u) {
			ibuf[ilen++] = tmp[n];
		}
	}

	buf[off++] = 0x30u;
	buf[off++] = (uint8_t)(2u + klen + 2u + ilen);
	buf[off++] = 0x0cu;
	buf[off++] = (uint8_t)klen;
	memcpy(buf + off, key, klen);
	off += klen;
	buf[off++] = 0x02u;
	buf[off++] = (uint8_t)ilen;
	memcpy(buf + off, ibuf, ilen);
	off += ilen;
	return off;
}

static inline size_t
sweet_aks_der_finish_set(uint8_t *buf, size_t endOff)
{
	size_t body = endOff - 4u;
	if (body < 128u) {
		buf[0] = 0x31u;
		buf[1] = (uint8_t)body;
		memmove(buf + 2u, buf + 4u, body);
		return body + 2u;
	}
	buf[0] = 0x31u;
	buf[1] = 0x81u;
	buf[2] = (uint8_t)body;
	memmove(buf + 3u, buf + 4u, body);
	return body + 3u;
}

/* Device state DER (selectors 17, 35); buf >= 160 bytes */
static inline size_t
sweet_aks_der_device_state(uint8_t *buf, uint32_t lockFlags, uint32_t lockState, bool graceSet)
{
	size_t off = 4u;
	off = sweet_aks_der_put_u32(buf, off, "ss", lockFlags);
	off = sweet_aks_der_put_u32(buf, off, "sls", lockState);
	off = sweet_aks_der_put_u32(buf, off, "sb", 0u);
	off = sweet_aks_der_put_u32(buf, off, "sfa", 0u);
	off = sweet_aks_der_put_u32(buf, off, "sgs", 0u);
	off = sweet_aks_der_put_u32(buf, off, "sas", 0u);
	off = sweet_aks_der_put_u32(buf, off, "sgpe", graceSet ? 1u : 0u);
	off = sweet_aks_der_put_u32(buf, off, "srcd", 0u);
	return sweet_aks_der_finish_set(buf, off);
}

/* Configuration DER (selector 31); buf >= 64 bytes */
static inline size_t
sweet_aks_der_configuration(uint8_t *buf, uint32_t gracePeriod)
{
	size_t off = 4u;
	off = sweet_aks_der_put_u32(buf, off, "bd", 0u);
	off = sweet_aks_der_put_u32(buf, off, "gp", gracePeriod);
	off = sweet_aks_der_put_u32(buf, off, "mua", SWEET_AKS_MAX_UNLOCK_ATTEMPTS);
	return sweet_aks_der_finish_set(buf, off);
}

static inline bool
sweet_aks_der_next(const uint8_t **p, const uint8_t *end, uint8_t *tag,
    const uint8_t **val, size_t *vlen)
{
	const uint8_t *q = *p;
	if ((size_t)(end - q) < 2u) {
		return false;
	}
	*tag = *q++;
	size_t n = *q++;
	if ((n & 0x80u) != 0u) {
		size_t bytes = n & 0x7fu;
		if (bytes == 0u || bytes > 2u || (size_t)(end - q) < bytes) {
			return false;
		}
		n = 0u;
		while (bytes-- > 0u) {
			n = (n << 8) | *q++;
		}
	}
	if ((size_t)(end - q) < n) {
		return false;
	}
	*val = q;
	*vlen = n;
	*p = q + n;
	return true;
}

/* Parse "gp" integer from selector 30 DER configuration input */
static inline bool
sweet_aks_parse_grace_der(const uint8_t *der, size_t size, uint32_t *graceOut)
{
	if (der == NULL || graceOut == NULL) {
		return false;
	}
	const uint8_t *p = der;
	const uint8_t *end = der + size;
	const uint8_t *body = NULL;
	size_t bodyLen = 0u;
	uint8_t tag = 0u;
	bool found = false;

	if (!sweet_aks_der_next(&p, end, &tag, &body, &bodyLen) ||
	    (tag != 0x31u && tag != 0x30u)) {
		return false;
	}
	p = body;
	end = body + bodyLen;
	while (p < end) {
		const uint8_t *item = NULL, *key = NULL, *num = NULL;
		size_t itemLen = 0u, keyLen = 0u, numLen = 0u;
		uint8_t t1 = 0u, t2 = 0u;
		if (!sweet_aks_der_next(&p, end, &tag, &item, &itemLen) || tag != 0x30u) {
			return found;
		}
		const uint8_t *q = item;
		const uint8_t *iend = item + itemLen;
		if (!sweet_aks_der_next(&q, iend, &t1, &key, &keyLen) || t1 != 0x0cu ||
		    !sweet_aks_der_next(&q, iend, &t2, &num, &numLen) || t2 != 0x02u ||
		    numLen == 0u || numLen > 8u) {
			continue;
		}
		uint64_t v = 0u;
		for (size_t i = 0u; i < numLen; ++i) {
			v = (v << 8) | num[i];
		}
		if (keyLen == 2u && key[0] == 'g' && key[1] == 'p') {
			*graceOut = v > SWEET_AKS_MAX_GRACE ? SWEET_AKS_MAX_GRACE : (uint32_t)v;
			found = true;
		}
	}
	return found;
}

/* =========================================================================
 * Dual-Slot Persistent Keybag Record (2 x 4096 B)
 * ========================================================================= */

struct SweetAksRecord {
	uint32_t magic;
	uint32_t version;
	uint64_t generation;
	uint8_t  digest[32];    /* SHA-256 over header fields + payload */
	uint32_t hasPasscode;   /* 0 = passwordless (reserved for future lockscreen) */
	uint32_t gracePeriod;
	uint8_t  bagUUID[16];
	uint8_t  tierRoot[SWEET_AKS_TIER_COUNT][SWEET_AKS_ROOT_SIZE];
};

static inline void
sweet_aks_record_compute_digest(const struct SweetAksRecord *rec, uint8_t digestOut[32])
{
	static const uint8_t kTag[16] = {
		'S','W','E','E','T','-','A','K','S','-','R','E','C','-','V','1'
	};
	uint8_t hdr[16];
	sweet_aks_store32_le(hdr + 0u, rec->magic);
	sweet_aks_store32_le(hdr + 4u, rec->version);
	sweet_aks_store64_le(hdr + 8u, rec->generation);

	const uint8_t *payload = (const uint8_t *)&rec->hasPasscode;
	size_t payloadLen = sizeof(*rec) - offsetof(struct SweetAksRecord, hasPasscode);

	struct SweetAksSha256 s;
	sweet_aks_sha256_init(&s);
	sweet_aks_sha256_update(&s, kTag, sizeof(kTag));
	sweet_aks_sha256_update(&s, hdr, sizeof(hdr));
	sweet_aks_sha256_update(&s, payload, payloadLen);
	sweet_aks_sha256_final(&s, digestOut);
}

static inline bool
sweet_aks_record_valid(const struct SweetAksRecord *rec)
{
	if (rec->magic != SWEET_AKS_MAGIC || rec->version != SWEET_AKS_VERSION ||
	    rec->generation == 0u || rec->hasPasscode > 1u ||
	    rec->gracePeriod > SWEET_AKS_MAX_GRACE) {
		return false;
	}
	uint8_t expected[32];
	sweet_aks_record_compute_digest(rec, expected);
	bool ok = sweet_aks_ct_eq(rec->digest, expected, sizeof(expected));
	sweet_aks_wipe(expected, sizeof(expected));
	return ok;
}

/* Platform callbacks (implemented by SweetKeyStore.cpp and host test) */
typedef int  (*SweetAksReadSlotFn)(void *ctx, uint32_t slotIdx, uint8_t buf[SWEET_AKS_SLOT_SIZE]);
typedef int  (*SweetAksWriteSlotFn)(void *ctx, uint32_t slotIdx, const uint8_t buf[SWEET_AKS_SLOT_SIZE]);
typedef void (*SweetAksRandomFn)(void *ctx, uint8_t *buf, size_t len);
typedef bool (*SweetAksStorageWritableFn)(void *ctx);

struct SweetAksOps {
	void                     *ctx;
	SweetAksReadSlotFn        readSlot;          /* 0=ok, 1=ENOENT/EOF-slot1, -1=err */
	SweetAksWriteSlotFn       writeSlot;         /* 0=ok, -1=err */
	SweetAksRandomFn          randomBytes;
	SweetAksStorageWritableFn isStorageWritable;
};

struct SweetAksStats {
	uint64_t wrapOk;
	uint64_t wrapErr;
	uint64_t unwrapOk;
	uint64_t unwrapErr;
	uint64_t persistOk;
	uint64_t persistErr;
};

struct SweetAksEngine {
	struct SweetAksOps    ops;
	bool                  cryptoGood;
	bool                  loaded;
	bool                  damaged;
	bool                  notifyState;
	bool                  resetRequested;
	int                   newestSlot; /* -1 = none persisted yet, 0 or 1 */
	struct SweetAksRecord record;
	bool                  tierLoaded[SWEET_AKS_TIER_COUNT];
	struct SweetAksStats  stats;
	uint8_t               slotScratch[SWEET_AKS_SLOT_SIZE];
};

static inline void
sweet_aks_engine_init(struct SweetAksEngine *eng, const struct SweetAksOps *ops, bool resetRequested)
{
	memset(eng, 0, sizeof(*eng));
	if (ops != NULL) {
		eng->ops = *ops;
	}
	eng->newestSlot = -1;
	eng->resetRequested = resetRequested;
	eng->cryptoGood = sweet_aks_crypto_selftest();
}

static inline int
sweet_aks_write_record_slot(struct SweetAksEngine *eng, uint32_t slotIdx, struct SweetAksRecord *rec)
{
	if (eng->ops.writeSlot == NULL) {
		return -1;
	}
	memset(eng->slotScratch, 0, SWEET_AKS_SLOT_SIZE);
	rec->magic = SWEET_AKS_MAGIC;
	rec->version = SWEET_AKS_VERSION;
	sweet_aks_record_compute_digest(rec, rec->digest);
	memcpy(eng->slotScratch, rec, sizeof(*rec));
	int rc = eng->ops.writeSlot(eng->ops.ctx, slotIdx, eng->slotScratch);
	sweet_aks_wipe(eng->slotScratch, SWEET_AKS_SLOT_SIZE);
	if (rc == 0) {
		eng->stats.persistOk++;
	} else {
		eng->stats.persistErr++;
	}
	return rc;
}

static inline int
sweet_aks_persist_next(struct SweetAksEngine *eng)
{
	uint32_t targetSlot = (eng->newestSlot == 0) ? 1u : 0u;
	struct SweetAksRecord tmp = eng->record;
	tmp.generation++;
	if (tmp.generation == 0u) {
		tmp.generation = 1u;
	}
	int rc = sweet_aks_write_record_slot(eng, targetSlot, &tmp);
	if (rc == 0) {
		eng->record = tmp;
		eng->newestSlot = (int)targetSlot;
	}
	sweet_aks_wipe(&tmp, sizeof(tmp));
	return rc;
}

static inline void
sweet_aks_activate_loaded_tiers(struct SweetAksEngine *eng)
{
	eng->tierLoaded[SWEET_AKS_TIER_A] = true;
	eng->tierLoaded[SWEET_AKS_TIER_B] = true;
	eng->tierLoaded[SWEET_AKS_TIER_C] = true;
	eng->tierLoaded[SWEET_AKS_TIER_D] = true;
	eng->tierLoaded[SWEET_AKS_TIER_P] = (eng->record.hasPasscode != 0u);
}

static inline void
sweet_aks_generate_fresh_record(struct SweetAksEngine *eng, struct SweetAksRecord *rec)
{
	sweet_aks_wipe(rec, sizeof(*rec));
	rec->magic = SWEET_AKS_MAGIC;
	rec->version = SWEET_AKS_VERSION;
	rec->generation = 1u;
	rec->hasPasscode = 0u;
	rec->gracePeriod = 0u;
	if (eng->ops.randomBytes != NULL) {
		eng->ops.randomBytes(eng->ops.ctx, rec->bagUUID, sizeof(rec->bagUUID));
		eng->ops.randomBytes(eng->ops.ctx, (uint8_t *)rec->tierRoot, sizeof(rec->tierRoot));
	}
	/* Mark UUIDv4 version/variant bits cleanly */
	rec->bagUUID[6] = (uint8_t)((rec->bagUUID[6] & 0x0fu) | 0x40u);
	rec->bagUUID[8] = (uint8_t)((rec->bagUUID[8] & 0x3fu) | 0x80u);
}

/*
 * Lazily load or create the persistent dual-slot keybag once /private/var is writable.
 * Returns:
 *   0  -> ready (loaded && !damaged)
 *   1  -> storage not writable yet (not latched; caller returns kIOReturnNotReady)
 *  -1  -> damaged / persist error (fail-closed; caller returns kIOReturnNotPermitted)
 */
static inline int
sweet_aks_engine_ensure_loaded(struct SweetAksEngine *eng, bool *createdOut)
{
	if (createdOut != NULL) {
		*createdOut = false;
	}
	if (eng->loaded) {
		return eng->damaged ? -1 : 0;
	}
	if (eng->ops.isStorageWritable != NULL && !eng->ops.isStorageWritable(eng->ops.ctx)) {
		return 1;
	}

	if (eng->resetRequested) {
		struct SweetAksRecord fresh;
		sweet_aks_generate_fresh_record(eng, &fresh);
		int rc0 = sweet_aks_write_record_slot(eng, 0u, &fresh);
		fresh.generation = 2u;
		int rc1 = (rc0 == 0) ? sweet_aks_write_record_slot(eng, 1u, &fresh) : -1;
		eng->resetRequested = false;
		if (rc0 == 0 && rc1 == 0) {
			eng->record = fresh;
			eng->newestSlot = 1;
			eng->damaged = false;
			eng->loaded = true;
			sweet_aks_activate_loaded_tiers(eng);
			if (createdOut != NULL) *createdOut = true;
		} else {
			eng->damaged = true;
			eng->loaded = true;
		}
		sweet_aks_wipe(&fresh, sizeof(fresh));
		return eng->damaged ? -1 : 0;
	}

	struct SweetAksRecord r0, r1;
	memset(&r0, 0, sizeof(r0));
	memset(&r1, 0, sizeof(r1));
	bool v0 = false, v1 = false;
	int s0 = (eng->ops.readSlot != NULL) ? eng->ops.readSlot(eng->ops.ctx, 0u, eng->slotScratch) : -1;
	if (s0 == 0) {
		memcpy(&r0, eng->slotScratch, sizeof(r0));
		v0 = sweet_aks_record_valid(&r0);
	}
	sweet_aks_wipe(eng->slotScratch, SWEET_AKS_SLOT_SIZE);

	int s1 = (eng->ops.readSlot != NULL) ? eng->ops.readSlot(eng->ops.ctx, 1u, eng->slotScratch) : -1;
	if (s1 == 0) {
		memcpy(&r1, eng->slotScratch, sizeof(r1));
		v1 = sweet_aks_record_valid(&r1);
	}
	sweet_aks_wipe(eng->slotScratch, SWEET_AKS_SLOT_SIZE);

	if (v0 || v1) {
		if (v0 && (!v1 || r0.generation >= r1.generation)) {
			eng->record = r0;
			eng->newestSlot = 0;
		} else {
			eng->record = r1;
			eng->newestSlot = 1;
		}
		eng->damaged = false;
		eng->loaded = true;
		sweet_aks_activate_loaded_tiers(eng);
		sweet_aks_wipe(&r0, sizeof(r0));
		sweet_aks_wipe(&r1, sizeof(r1));
		return 0;
	}

	sweet_aks_wipe(&r0, sizeof(r0));
	sweet_aks_wipe(&r1, sizeof(r1));

	if (s0 == 1 && s1 == 1) {
		/* First boot: keybag file does not exist yet -> create & persist atomically. */
		struct SweetAksRecord fresh;
		sweet_aks_generate_fresh_record(eng, &fresh);
		int rc = sweet_aks_write_record_slot(eng, 0u, &fresh);
		if (rc == 0) {
			eng->record = fresh;
			eng->newestSlot = 0;
			eng->damaged = false;
			eng->loaded = true;
			sweet_aks_activate_loaded_tiers(eng);
			if (createdOut != NULL) *createdOut = true;
		} else {
			eng->damaged = true;
			eng->loaded = true;
		}
		sweet_aks_wipe(&fresh, sizeof(fresh));
		return eng->damaged ? -1 : 0;
	}

	/* File existed or unreadable, and NEITHER slot had a valid digest -> fail closed! */
	eng->damaged = true;
	eng->loaded = true;
	return -1;
}

/* Keychain class wrap (selector 10 / 0x0a) */
static inline int32_t
sweet_aks_bag_wrap(struct SweetAksEngine *eng, uint32_t keyClass,
    const uint8_t *plain, size_t plainLen, uint8_t *wrappedOut)
{
	if (!eng->cryptoGood) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_UNSUPPORTED;
	}
	int lrc = sweet_aks_engine_ensure_loaded(eng, NULL);
	if (lrc == 1) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_NOT_READY;
	}
	if (lrc < 0 || eng->damaged) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_NOT_PERMITTED;
	}
	int tier = sweet_aks_class_to_tier(keyClass);
	if (tier == SWEET_AKS_TIER_INVALID) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_NOT_FOUND;
	}
	if (tier == SWEET_AKS_TIER_P && eng->record.hasPasscode == 0u) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_NOT_FOUND;
	}
	if (!eng->tierLoaded[tier]) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_NOT_PERMITTED;
	}
	if (plain == NULL || wrappedOut == NULL || !sweet_aks_kw_plain_len_valid(plainLen)) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_BAD_ARGUMENT;
	}
	uint8_t kek[32];
	sweet_aks_derive_class_kek(eng->record.tierRoot[tier], keyClass, kek);
	bool ok = sweet_aks_aes256_kw_wrap(kek, plain, plainLen, wrappedOut);
	sweet_aks_wipe(kek, sizeof(kek));
	if (!ok) {
		eng->stats.wrapErr++;
		return SWEET_AKS_RET_ERROR;
	}
	eng->stats.wrapOk++;
	return SWEET_AKS_RET_SUCCESS;
}

/* Keychain class unwrap (selector 11 / 0x0b) */
static inline int32_t
sweet_aks_bag_unwrap(struct SweetAksEngine *eng, uint32_t keyClass,
    const uint8_t *wrapped, size_t wrappedLen, uint8_t *plainOut)
{
	if (!eng->cryptoGood) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_UNSUPPORTED;
	}
	int lrc = sweet_aks_engine_ensure_loaded(eng, NULL);
	if (lrc == 1) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_NOT_READY;
	}
	if (lrc < 0 || eng->damaged) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_NOT_PERMITTED;
	}
	int tier = sweet_aks_class_to_tier(keyClass);
	if (tier == SWEET_AKS_TIER_INVALID) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_NOT_FOUND;
	}
	if (tier == SWEET_AKS_TIER_P && eng->record.hasPasscode == 0u) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_NOT_FOUND;
	}
	if (!eng->tierLoaded[tier]) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_NOT_PERMITTED;
	}
	if (wrapped == NULL || plainOut == NULL ||
	    wrappedLen < SWEET_AKS_MIN_WRAP_KEY + SWEET_AKS_KW_OVERHEAD ||
	    wrappedLen > SWEET_AKS_MAX_WRAP_KEY + SWEET_AKS_KW_OVERHEAD ||
	    ((wrappedLen - SWEET_AKS_KW_OVERHEAD) & 7u) != 0u) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_BAD_ARGUMENT;
	}
	uint8_t kek[32];
	sweet_aks_derive_class_kek(eng->record.tierRoot[tier], keyClass, kek);
	bool ok = sweet_aks_aes256_kw_unwrap(kek, wrapped, wrappedLen, plainOut);
	sweet_aks_wipe(kek, sizeof(kek));
	if (!ok) {
		eng->stats.unwrapErr++;
		return SWEET_AKS_RET_ERROR;
	}
	eng->stats.unwrapOk++;
	return SWEET_AKS_RET_SUCCESS;
}

#endif /* _IOKIT_SWEET_KEYSTORE_CORE_H */
