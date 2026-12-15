#!/usr/bin/env python3
"""
Host ASan+UBSan + mutation verification suite for SWEET/MH2LM AppleKeyStore
(SweetKeyStoreCore.h & SweetKeyStore.cpp).

Usage:
    python3 tools/tests/test-mh2lm-keystore.py [path/to/dxb/xnu]
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
XNU_ROOT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else (REPO_ROOT / "dxb/xnu")
CORE_H = XNU_ROOT / "iokit/Kernel/arm/SweetKeyStoreCore.h"
DRIVER_CPP = XNU_ROOT / "iokit/Kernel/arm/SweetKeyStore.cpp"
BEARSSL_DIR = XNU_ROOT / "libkern/crypto/sweet_bearssl"


def strip_c_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    src = re.sub(r"//[^\n]*", "", src)
    return src


def run_static_checks() -> None:
    print("[1/3] Running static contract & safety checks...")
    core_txt = CORE_H.read_text(encoding="utf-8")
    drv_txt = DRIVER_CPP.read_text(encoding="utf-8")
    core_code = strip_c_comments(core_txt)
    drv_code = strip_c_comments(drv_txt)

    # Zero polling / sleep and zero legacy passcode-backoff bleed into wrap/unwrap
    for forbidden in ("IOSleep", "IODelay", "delay(", "0xe007c008", "CONFIG_PROTECT"):
        assert forbidden not in core_code, f"Forbidden token {forbidden!r} in SweetKeyStoreCore.h"
        assert forbidden not in drv_code, f"Forbidden token {forbidden!r} in SweetKeyStore.cpp"

    # Required VFS durability & safety markers
    assert drv_code.count("VNODE_LOOKUP_NOFOLLOW") >= 2, "Both read & write paths must use VNODE_LOOKUP_NOFOLLOW"
    assert drv_code.count("vnode_isreg(") >= 2, "Both read & write paths must enforce vnode_isreg(vp)"
    assert "VNOP_IOCTL(vp, F_FULLFSYNC" in drv_code and "VNOP_FSYNC(vp, MNT_WAIT" in drv_code
    assert "vnode_getattr(" in drv_code and "vnode_setattr(" in drv_code
    assert "slotIdx > 0u" in drv_code, "0-byte slot 0 EOF must fail-closed"

    # OOL descriptor prepare/complete discipline
    assert drv_code.count("->prepare()") >= 2, "Both struct_in & struct_out must call IOMemoryDescriptor::prepare()"
    assert drv_code.count("->complete()") >= 2, "Both struct_in & struct_out must call IOMemoryDescriptor::complete()"

    # Leaf lock ordering: struct_in before lock, struct_out after unlock
    em_start = drv_code.index("AppleKeyStoreUserClient::externalMethod(")
    em_body = drv_code[em_start:]
    idx_in = em_body.index("sweet_aks_struct_in(")
    idx_lock = em_body.index("IOLockLock(AppleKeyStore::sLock);")
    idx_unlock = em_body.index("IOLockUnlock(AppleKeyStore::sLock);")
    idx_out = em_body.index("sweet_aks_struct_out(")
    assert idx_in < idx_lock < idx_unlock < idx_out, (
        "IOMemoryDescriptor struct_in/struct_out must run strictly outside AppleKeyStore::sLock!"
    )

    # Required selectors handled
    for sel in (
        "kAKSWrapKey",
        "kAKSUnwrapKey",
        "kAKSLockDevice",
        "kAKSLockDeviceNow",
        "kAKSGetConfiguration",
        "kAKSSetConfiguration",
        "kAKSGetBagUUID",
        "kAKSGeneration",
        "kAKSAssertPromote",
        "kAKSPrewarm",
    ):
        assert f"case {sel}:" in drv_code, f"Missing selector handler case {sel}:"

    # Stack wipe of key material
    assert "sweet_aks_wipe(inBuf" in drv_code and "sweet_aks_wipe(outBuf" in drv_code
    print("      static checks: PASS")


HOST_TEST_CPP = r'''
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "SweetKeyStoreCore.h"

/* Host-only FIPS 180-4 SHA-256 provider for BearSSL's br_sha256_* prototype
 * (matches kernel <libkern/crypto/sha2.h> SHA256_*). */
static const uint32_t kHostSha256K[64] = {
	0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
	0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
	0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
	0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
	0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
	0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
	0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
	0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};
static inline uint32_t hostRotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
static void hostSha256Compress(uint32_t h[8], const uint8_t b[64]) {
	uint32_t w[64];
	for (int i = 0; i < 16; ++i)
		w[i] = ((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
	for (int i = 16; i < 64; ++i) {
		uint32_t s0 = hostRotr32(w[i-15],7)^hostRotr32(w[i-15],18)^(w[i-15]>>3);
		uint32_t s1 = hostRotr32(w[i-2],17)^hostRotr32(w[i-2],19)^(w[i-2]>>10);
		w[i] = w[i-16] + s0 + w[i-7] + s1;
	}
	uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
	for (int i = 0; i < 64; ++i) {
		uint32_t S1 = hostRotr32(e,6)^hostRotr32(e,11)^hostRotr32(e,25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = hh + S1 + ch + kHostSha256K[i] + w[i];
		uint32_t S0 = hostRotr32(a,2)^hostRotr32(a,13)^hostRotr32(a,22);
		uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
		uint32_t t2 = S0 + maj;
		hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
	}
	h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
}
extern "C" void br_sha256_init(br_sha256_context *cc) {
	static const uint32_t iv[8] = {
		0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
		0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
	};
	memcpy(cc->val, iv, sizeof(iv));
	cc->count = 0;
}
extern "C" void br_sha256_update(br_sha256_context *cc, const void *data, size_t len) {
	const uint8_t *p = (const uint8_t *)data;
	size_t idx = (size_t)(cc->count & 63u);
	cc->count += len;
	if (idx > 0 && idx + len >= 64u) {
		memcpy(cc->buf + idx, p, 64u - idx);
		hostSha256Compress(cc->val, cc->buf);
		p += 64u - idx; len -= 64u - idx; idx = 0;
	}
	while (len >= 64u) { hostSha256Compress(cc->val, p); p += 64u; len -= 64u; }
	if (len > 0) memcpy(cc->buf + idx, p, len);
}
extern "C" void br_sha256_out(const br_sha256_context *cc, void *dst) {
	br_sha256_context tmp = *cc;
	uint64_t bits = tmp.count * 8u;
	uint8_t pad = 0x80u;
	br_sha256_update(&tmp, &pad, 1);
	uint8_t z = 0;
	while ((tmp.count & 63u) != 56u) br_sha256_update(&tmp, &z, 1);
	uint8_t be[8];
	for (int i = 0; i < 8; ++i) be[i] = (uint8_t)(bits >> (56 - i * 8));
	br_sha256_update(&tmp, be, 8);
	uint8_t *o = (uint8_t *)dst;
	for (int i = 0; i < 8; ++i) {
		o[i*4]=(uint8_t)(tmp.val[i]>>24); o[i*4+1]=(uint8_t)(tmp.val[i]>>16);
		o[i*4+2]=(uint8_t)(tmp.val[i]>>8); o[i*4+3]=(uint8_t)tmp.val[i];
	}
}

static int gPasses = 0;
static int gFails = 0;

#define CHECK(desc, cond) do { \
	if (cond) { \
		gPasses++; \
	} else { \
		fprintf(stderr, "FAIL [line %d]: %s\n", __LINE__, (desc)); \
		gFails++; \
	} \
} while (0)

struct HostCtx {
	char     path[512];
	uint64_t rngState;
	bool     storageWritable;
	bool     failWrites;
	uint64_t writes;
};

static int
hostReadSlot(void *vctx, uint32_t slotIdx, uint8_t buf[SWEET_AKS_SLOT_SIZE])
{
	HostCtx *c = (HostCtx *)vctx;
	int fd = open(c->path, O_RDONLY);
	if (fd < 0) {
		return (errno == ENOENT) ? 1 : -1;
	}
	ssize_t n = pread(fd, buf, SWEET_AKS_SLOT_SIZE, (off_t)slotIdx * (off_t)SWEET_AKS_SLOT_SIZE);
	close(fd);
	if (n == (ssize_t)SWEET_AKS_SLOT_SIZE) {
		return 0;
	}
	if (n == 0 && slotIdx > 0u) {
		return 1;
	}
	return -1;
}

static int
hostWriteSlot(void *vctx, uint32_t slotIdx, const uint8_t buf[SWEET_AKS_SLOT_SIZE])
{
	HostCtx *c = (HostCtx *)vctx;
	if (c->failWrites) {
		return -1;
	}
	int fd = open(c->path, O_CREAT | O_RDWR, 0600);
	if (fd < 0) {
		return -1;
	}
	ssize_t n = pwrite(fd, buf, SWEET_AKS_SLOT_SIZE, (off_t)slotIdx * (off_t)SWEET_AKS_SLOT_SIZE);
	int rc = (n == (ssize_t)SWEET_AKS_SLOT_SIZE && fsync(fd) == 0) ? 0 : -1;
	close(fd);
	if (rc == 0) {
		c->writes++;
	}
	return rc;
}

static void
hostRandomBytes(void *vctx, uint8_t *buf, size_t len)
{
	HostCtx *c = (HostCtx *)vctx;
	for (size_t i = 0; i < len; ++i) {
		/* xorshift64* deterministic PRNG for reproducible tests */
		uint64_t x = c->rngState ? c->rngState : 0x9e3779b97f4a7c15ULL;
		x ^= x >> 12;
		x ^= x << 25;
		x ^= x >> 27;
		c->rngState = x;
		buf[i] = (uint8_t)((x * 2685821657736338717ULL) >> 56);
	}
}

static bool
hostIsStorageWritable(void *vctx)
{
	return ((HostCtx *)vctx)->storageWritable;
}

static struct SweetAksOps
makeOps(HostCtx *ctx)
{
	struct SweetAksOps ops;
	memset(&ops, 0, sizeof(ops));
	ops.ctx               = ctx;
	ops.readSlot          = hostReadSlot;
	ops.writeSlot         = hostWriteSlot;
	ops.randomBytes       = hostRandomBytes;
	ops.isStorageWritable = hostIsStorageWritable;
	return ops;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <tmp-bag-path>\n", argv[0]);
		return 2;
	}

	/* 1. Crypto self-test (RFC 3394 s4.6) */
	CHECK("rfc3394 selftest", sweet_aks_crypto_selftest());

	/* 2. Early boot read-only storage -> NOT_READY, not latched */
	HostCtx ctx;
	memset(&ctx, 0, sizeof(ctx));
	snprintf(ctx.path, sizeof(ctx.path), "%s", argv[1]);
	ctx.rngState = 0x123456789abcdef0ULL;
	ctx.storageWritable = false;
	unlink(ctx.path);

	struct SweetAksOps ops = makeOps(&ctx);
	struct SweetAksEngine eng;
	sweet_aks_engine_init(&eng, &ops, false);
	CHECK("cryptoGood on init", eng.cryptoGood);
	CHECK("not loaded initially", !eng.loaded);

	uint8_t plain32[32];
	uint8_t wrapped40[40];
	uint8_t unwrapped32[32];
	for (size_t i = 0; i < 32; ++i) plain32[i] = (uint8_t)(0x40u + i);

	CHECK("ro storage wrap -> NOT_READY",
	    sweet_aks_bag_wrap(&eng, 7u, plain32, 32u, wrapped40) == SWEET_AKS_RET_NOT_READY);
	CHECK("ro storage does not latch loaded", !eng.loaded);
	CHECK("ro storage zero writes", ctx.writes == 0u);

	/* 3. Storage becomes writable -> creates persistent bag & wraps/unwraps all valid classes/sizes */
	ctx.storageWritable = true;
	const uint32_t validClasses[] = { 1u, 2u, 3u, 4u, 6u, 7u, 8u, 9u, 10u, 11u };
	uint8_t savedWrapped[40];
	bool savedSet = false;
	for (size_t ci = 0; ci < sizeof(validClasses) / sizeof(validClasses[0]); ++ci) {
		uint32_t cls = validClasses[ci];
		int32_t wrc = sweet_aks_bag_wrap(&eng, cls, plain32, 32u, wrapped40);
		CHECK("wrap valid class succeeds", wrc == SWEET_AKS_RET_SUCCESS);
		if (cls == 7u) {
			memcpy(savedWrapped, wrapped40, 40u);
			savedSet = true;
		}
		memset(unwrapped32, 0, sizeof(unwrapped32));
		int32_t urc = sweet_aks_bag_unwrap(&eng, cls, wrapped40, 40u, unwrapped32);
		CHECK("unwrap valid class succeeds", urc == SWEET_AKS_RET_SUCCESS);
		CHECK("roundtrip matches plaintext", memcmp(plain32, unwrapped32, 32u) == 0);
	}
	CHECK("saved class 7 blob", savedSet);
	CHECK("first boot persisted slot 0 once", eng.loaded && eng.newestSlot == 0 && eng.record.generation == 1u && ctx.writes == 1u);

	/* 4. UUIDv4 bits valid */
	CHECK("uuid v4 version nibble", (eng.record.bagUUID[6] & 0xf0u) == 0x40u);
	CHECK("uuid v4 variant bits", (eng.record.bagUUID[8] & 0xc0u) == 0x80u);

	/* 5. All valid key lengths (16..64 step 8) & invalid length rejection */
	const size_t validLens[] = { 16u, 24u, 32u, 40u, 48u, 56u, 64u };
	for (size_t li = 0; li < sizeof(validLens) / sizeof(validLens[0]); ++li) {
		size_t len = validLens[li];
		uint8_t p[64], w[72], u[64];
		for (size_t i = 0; i < len; ++i) p[i] = (uint8_t)(i * 13u + len);
		CHECK("wrap valid len", sweet_aks_bag_wrap(&eng, 6u, p, len, w) == SWEET_AKS_RET_SUCCESS);
		CHECK("unwrap valid len", sweet_aks_bag_unwrap(&eng, 6u, w, len + 8u, u) == SWEET_AKS_RET_SUCCESS);
		CHECK("len roundtrip matches", memcmp(p, u, len) == 0);
	}
	const size_t badWrapLens[] = { 0u, 8u, 15u, 20u, 31u, 33u, 72u };
	for (size_t li = 0; li < sizeof(badWrapLens) / sizeof(badWrapLens[0]); ++li) {
		uint8_t p[80] = {0}, w[88] = {0};
		CHECK("reject bad wrap len",
		    sweet_aks_bag_wrap(&eng, 6u, p, badWrapLens[li], w) == SWEET_AKS_RET_BAD_ARGUMENT);
	}
	const size_t badUnwrapLens[] = { 0u, 8u, 16u, 23u, 25u, 39u, 73u, 80u };
	for (size_t li = 0; li < sizeof(badUnwrapLens) / sizeof(badUnwrapLens[0]); ++li) {
		uint8_t p[80] = {0}, w[88] = {0};
		CHECK("reject bad unwrap len",
		    sweet_aks_bag_unwrap(&eng, 6u, w, badUnwrapLens[li], p) == SWEET_AKS_RET_BAD_ARGUMENT);
	}

	/* 6. Class isolation & unknown/akpu rejection */
	CHECK("akpu(12) without passcode -> NOT_FOUND",
	    sweet_aks_bag_wrap(&eng, 12u, plain32, 32u, wrapped40) == SWEET_AKS_RET_NOT_FOUND);
	CHECK("akpu(12) unwrap without passcode -> NOT_FOUND",
	    sweet_aks_bag_unwrap(&eng, 12u, savedWrapped, 40u, unwrapped32) == SWEET_AKS_RET_NOT_FOUND);
	CHECK("unknown class 0 -> NOT_FOUND",
	    sweet_aks_bag_wrap(&eng, 0u, plain32, 32u, wrapped40) == SWEET_AKS_RET_NOT_FOUND);
	CHECK("unknown class 99 -> NOT_FOUND",
	    sweet_aks_bag_wrap(&eng, 99u, plain32, 32u, wrapped40) == SWEET_AKS_RET_NOT_FOUND);

	/* Cross-class isolation: even same-tier (7 vs 10 both in TIER_C) MUST fail with ERROR */
	CHECK("cross-class same-tier unwrap rejected",
	    sweet_aks_bag_unwrap(&eng, 10u, savedWrapped, 40u, unwrapped32) == SWEET_AKS_RET_ERROR);
	CHECK("cross-class diff-tier unwrap rejected",
	    sweet_aks_bag_unwrap(&eng, 6u, savedWrapped, 40u, unwrapped32) == SWEET_AKS_RET_ERROR);
	/* Plaintext output must be wiped on failure */
	uint8_t allZero[32] = {0};
	CHECK("failed unwrap wipes plainOut", memcmp(unwrapped32, allZero, 32u) == 0);

	/* 1-bit tamper rejection */
	uint8_t tampered[40];
	memcpy(tampered, savedWrapped, 40u);
	tampered[0] ^= 0x80u;
	CHECK("tampered header rejected",
	    sweet_aks_bag_unwrap(&eng, 7u, tampered, 40u, unwrapped32) == SWEET_AKS_RET_ERROR);
	memcpy(tampered, savedWrapped, 40u);
	tampered[39] ^= 0x01u;
	CHECK("tampered body rejected",
	    sweet_aks_bag_unwrap(&eng, 7u, tampered, 40u, unwrapped32) == SWEET_AKS_RET_ERROR);

	/* 7. Simulated reboot: fresh engine loads existing bag & unwraps boot-1 blob */
	uint8_t boot1Uuid[16];
	memcpy(boot1Uuid, eng.record.bagUUID, 16u);
	struct SweetAksEngine eng2;
	ctx.rngState = 0xfeedfacecafebeefULL; /* completely different RNG seed */
	sweet_aks_engine_init(&eng2, &ops, false);
	memset(unwrapped32, 0, sizeof(unwrapped32));
	CHECK("boot2 unwraps boot1 key",
	    sweet_aks_bag_unwrap(&eng2, 7u, savedWrapped, 40u, unwrapped32) == SWEET_AKS_RET_SUCCESS);
	CHECK("boot2 recovered exact plaintext", memcmp(unwrapped32, plain32, 32u) == 0);
	CHECK("boot2 preserved bagUUID", memcmp(eng2.record.bagUUID, boot1Uuid, 16u) == 0);

	/* 8. Dual-slot generation update & torn-write fallback */
	eng2.record.gracePeriod = 300u;
	CHECK("persistNext writes slot 1 gen=2", sweet_aks_persist_next(&eng2) == 0 && eng2.newestSlot == 1 && eng2.record.generation == 2u);

	struct SweetAksEngine eng3;
	sweet_aks_engine_init(&eng3, &ops, false);
	bool created3 = true;
	CHECK("boot3 loads slot 1 gen=2",
	    sweet_aks_engine_ensure_loaded(&eng3, &created3) == 0 && !created3 &&
	    eng3.newestSlot == 1 && eng3.record.generation == 2u && eng3.record.gracePeriod == 300u);

	/* Corrupt 1 bit in slot 1 payload (header magic/version/generation intact!) -> SHA-256 digest MUST reject slot 1 and fall back to slot 0! */
	{
		int fd = open(ctx.path, O_RDWR);
		CHECK("open bag for payload bitflip injection", fd >= 0);
		uint8_t byte = 0u;
		off_t payloadOff = (off_t)SWEET_AKS_SLOT_SIZE + (off_t)offsetof(struct SweetAksRecord, gracePeriod);
		CHECK("read slot 1 payload byte", pread(fd, &byte, 1u, payloadOff) == 1);
		byte ^= 0x01u;
		CHECK("flip 1 bit in slot 1 payload", pwrite(fd, &byte, 1u, payloadOff) == 1);
		close(fd);
	}
	struct SweetAksEngine eng4;
	sweet_aks_engine_init(&eng4, &ops, false);
	CHECK("torn slot1 payload falls back to slot0",
	    sweet_aks_engine_ensure_loaded(&eng4, NULL) == 0 && eng4.newestSlot == 0 && eng4.record.generation == 1u);
	CHECK("torn fallback still unwraps boot1 key",
	    sweet_aks_bag_unwrap(&eng4, 7u, savedWrapped, 40u, unwrapped32) == SWEET_AKS_RET_SUCCESS &&
	    memcmp(unwrapped32, plain32, 32u) == 0);

	/* 9. Double corruption -> fail closed (NOT_PERMITTED), NEVER silently overwrite */
	{
		int fd = open(ctx.path, O_RDWR);
		uint8_t junk[64];
		memset(junk, 0x55, sizeof(junk));
		CHECK("corrupt slot 0 too", pwrite(fd, junk, sizeof(junk), 0) == (ssize_t)sizeof(junk));
		close(fd);
	}
	struct SweetAksEngine eng5;
	sweet_aks_engine_init(&eng5, &ops, false);
	CHECK("double corrupt fails closed on wrap",
	    sweet_aks_bag_wrap(&eng5, 7u, plain32, 32u, wrapped40) == SWEET_AKS_RET_NOT_PERMITTED);
	CHECK("double corrupt marks damaged", eng5.damaged);

	/* 0-byte truncated file must also fail closed */
	{
		int fd = open(ctx.path, O_WRONLY | O_TRUNC);
		close(fd);
	}
	struct SweetAksEngine eng5b;
	sweet_aks_engine_init(&eng5b, &ops, false);
	CHECK("0-byte truncated bag fails closed",
	    sweet_aks_bag_wrap(&eng5b, 7u, plain32, 32u, wrapped40) == SWEET_AKS_RET_NOT_PERMITTED);

	/* 10. sweet_aks_reset=1 cleanly recovers from double corruption */
	struct SweetAksEngine eng6;
	sweet_aks_engine_init(&eng6, &ops, true);
	bool created6 = false;
	CHECK("reset=1 recovers cleanly",
	    sweet_aks_engine_ensure_loaded(&eng6, &created6) == 0 && created6 && !eng6.damaged &&
	    eng6.newestSlot == 1 && eng6.record.generation == 2u);
	/* Old key from pre-reset bag must NOT unwrap */
	CHECK("pre-reset blob rejected after reset",
	    sweet_aks_bag_unwrap(&eng6, 7u, savedWrapped, 40u, unwrapped32) == SWEET_AKS_RET_ERROR);
	CHECK("new wrap/unwrap works after reset",
	    sweet_aks_bag_wrap(&eng6, 7u, plain32, 32u, wrapped40) == SWEET_AKS_RET_SUCCESS &&
	    sweet_aks_bag_unwrap(&eng6, 7u, wrapped40, 40u, unwrapped32) == SWEET_AKS_RET_SUCCESS &&
	    memcmp(unwrapped32, plain32, 32u) == 0);

	/* 11. First-boot write failure fails closed (never silently runs ephemeral) */
	unlink(ctx.path);
	ctx.failWrites = true;
	struct SweetAksEngine eng7;
	sweet_aks_engine_init(&eng7, &ops, false);
	CHECK("first-boot write fail -> NOT_PERMITTED",
	    sweet_aks_bag_wrap(&eng7, 7u, plain32, 32u, wrapped40) == SWEET_AKS_RET_NOT_PERMITTED);
	ctx.failWrites = false;

	/* 12. DER helpers, permission check, sync policy */
	uint8_t der[160];
	size_t dlen = sweet_aks_der_device_state(der, SWEET_AKS_LOCK_STATE, 0u, false);
	CHECK("device state DER valid SET", dlen > 20u && dlen < sizeof(der) && der[0] == 0x31u);

	size_t clen = sweet_aks_der_configuration(der, 900u);
	CHECK("config DER valid SET", clen > 10u && clen < 64u && der[0] == 0x31u);
	uint32_t parsedGp = 0u;
	CHECK("parse grace 900s from config DER", sweet_aks_parse_grace_der(der, clen, &parsedGp) && parsedGp == 900u);

	size_t clenBig = sweet_aks_der_configuration(der, 999999u);
	CHECK("parse grace clamps > 4h", sweet_aks_parse_grace_der(der, clenBig, &parsedGp) && parsedGp == SWEET_AKS_MAX_GRACE);

	CHECK("perm 0600 root:wheel ok", !sweet_aks_perm_needs_repair(0600u, 0u, 0u));
	CHECK("perm 0644 needs repair", sweet_aks_perm_needs_repair(0644u, 0u, 0u));
	CHECK("perm non-root uid needs repair", sweet_aks_perm_needs_repair(0600u, 501u, 0u));
	CHECK("perm non-wheel gid needs repair", sweet_aks_perm_needs_repair(0600u, 0u, 20u));

	CHECK("sync 0 -> FULL_OK", sweet_aks_select_sync_policy(0) == SWEET_AKS_SYNC_FULL_OK);
	CHECK("sync ENOTSUP -> FALLBACK", sweet_aks_select_sync_policy(SWEET_AKS_ERRNO_ENOTSUP) == SWEET_AKS_SYNC_FALLBACK_FSYNC);
	CHECK("sync ENOTTY -> FALLBACK", sweet_aks_select_sync_policy(SWEET_AKS_ERRNO_ENOTTY) == SWEET_AKS_SYNC_FALLBACK_FSYNC);
	CHECK("sync EINVAL -> FALLBACK", sweet_aks_select_sync_policy(SWEET_AKS_ERRNO_EINVAL) == SWEET_AKS_SYNC_FALLBACK_FSYNC);
	CHECK("sync EIO(5) -> ERR", sweet_aks_select_sync_policy(5) == SWEET_AKS_SYNC_ERR);

	unlink(ctx.path);
	printf("RESULT: %d passed, %d failed\n", gPasses, gFails);
	return gFails == 0 ? 0 : 1;
}
'''


def compile_and_run(core_src: str, tmp_dir: Path, label: str, asan: bool = True) -> tuple[bool, str]:
    inc_dir = tmp_dir / f"inc_{label}"
    inc_dir.mkdir(parents=True, exist_ok=True)
    (inc_dir / "SweetKeyStoreCore.h").write_text(core_src, encoding="utf-8")
    test_cpp = inc_dir / "test_keystore.cpp"
    test_cpp.write_text(HOST_TEST_CPP, encoding="utf-8")
    bin_path = inc_dir / "test_keystore"
    bag_path = inc_dir / "sweet-keybag.bin"

    bearssl_srcs = [
        str(BEARSSL_DIR / "src/symcipher/aes_ct.c"),
        str(BEARSSL_DIR / "src/symcipher/aes_ct_enc.c"),
        str(BEARSSL_DIR / "src/symcipher/aes_ct_dec.c"),
        str(BEARSSL_DIR / "src/symcipher/aes_ct_cbcenc.c"),
        str(BEARSSL_DIR / "src/symcipher/aes_ct_cbcdec.c"),
        str(BEARSSL_DIR / "src/codec/enc32be.c"),
        str(BEARSSL_DIR / "src/codec/dec32be.c"),
        str(BEARSSL_DIR / "src/codec/enc32le.c"),
        str(BEARSSL_DIR / "src/codec/dec32le.c"),
    ]
    compiler = shutil.which("clang++") or shutil.which("g++")
    c_compiler = shutil.which("clang") or shutil.which("gcc")
    assert compiler and c_compiler, "Missing C/C++ compiler on host"

    san_flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if asan else []
    objs = []
    for src in bearssl_srcs:
        obj = tmp_dir / (Path(src).stem + (".asan.o" if asan else ".o"))
        if not obj.exists():
            cmd = [
                c_compiler, "-O1", "-g", *san_flags,
                f"-I{BEARSSL_DIR / 'inc'}", f"-I{BEARSSL_DIR / 'src'}",
                "-c", src, "-o", str(obj),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                return False, f"bearssl build failed: {r.stderr}"
        objs.append(str(obj))

    cmd = [
        compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", *san_flags,
        f"-I{inc_dir}", f"-I{BEARSSL_DIR / 'inc'}",
        str(test_cpp), *objs, "-o", str(bin_path),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        return False, f"compile failed: {r.stderr}"

    run_r = subprocess.run([str(bin_path), str(bag_path)], capture_output=True, text=True)
    return run_r.returncode == 0, (run_r.stdout + run_r.stderr).strip()


MUTATIONS: list[tuple[str, str, str]] = [
    ("M01_skip_icv_check",
     "bool valid = ok && sweet_aks_ct_eq(a, kExpectedIv, 8u);",
     "bool valid = ok;"),
    ("M02_wrong_rfc3394_iv",
     "memset(a, 0xa6, sizeof(a));",
     "memset(a, 0xa5, sizeof(a));"),
    ("M03_skip_class_in_kek",
     "sweet_aks_sha256_update(&s, clsLe, sizeof(clsLe));",
     "/* mutated: omit class from KEK */"),
    ("M04_allow_akpu_without_passcode",
     "if (tier == SWEET_AKS_TIER_P && eng->record.hasPasscode == 0u) {",
     "if (false && tier == SWEET_AKS_TIER_P && eng->record.hasPasscode == 0u) {"),
    ("M05_skip_digest_verify",
     "bool ok = sweet_aks_ct_eq(rec->digest, expected, sizeof(expected));",
     "bool ok = true;"),
    ("M06_pick_older_generation",
     "if (v0 && (!v1 || r0.generation >= r1.generation)) {",
     "if (v0 && (!v1 || r0.generation < r1.generation)) {"),
    ("M07_latch_loaded_on_ro_storage",
     "if (eng->ops.isStorageWritable != NULL && !eng->ops.isStorageWritable(eng->ops.ctx)) {\n\t\treturn 1;",
     "if (eng->ops.isStorageWritable != NULL && !eng->ops.isStorageWritable(eng->ops.ctx)) {\n\t\teng->loaded = true; return 1;"),
    ("M08_overwrite_on_double_corrupt",
     "if (s0 == 1 && s1 == 1) {",
     "if (s0 == 1 || s1 == 1 || true) {"),
    ("M09_no_wipe_on_unwrap_fail",
     "} else {\n\t\tsweet_aks_wipe(plainOut, plainLen);",
     "} else {\n\t\tmemcpy(plainOut, r, plainLen);"),
    ("M10_ignore_sync_io_error",
     "return SWEET_AKS_SYNC_ERR;",
     "return SWEET_AKS_SYNC_FALLBACK_FSYNC;"),
]


def main() -> int:
    run_static_checks()
    core_src = CORE_H.read_text(encoding="utf-8")

    with tempfile.TemporaryDirectory(prefix="sweet_aks_test_") as td:
        tmp_dir = Path(td)
        print("[2/3] Running baseline ASan+UBSan unit tests...")
        ok, out = compile_and_run(core_src, tmp_dir, "baseline", asan=True)
        print(f"      {out}")
        if not ok:
            print("BASELINE FAILED!", file=sys.stderr)
            return 1

        print(f"[3/3] Running {len(MUTATIONS)} mutation tests...")
        killed = 0
        for name, target, repl in MUTATIONS:
            assert target in core_src, f"Mutation {name} target not found in SweetKeyStoreCore.h!"
            mutated = core_src.replace(target, repl, 1)
            m_ok, _ = compile_and_run(mutated, tmp_dir, name, asan=False)
            if m_ok:
                print(f"      SURVIVED: {name}", file=sys.stderr)
                return 1
            killed += 1
        print(f"      mutations killed: {killed}/{len(MUTATIONS)} (100%)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
