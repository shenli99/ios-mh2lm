#!/usr/bin/env python3
"""Host ASan/UBSan + RFC/IEEE test-vector + mutation suite for IOQcomWpaCrypto."""
import os
import subprocess
import sys
import tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
XNU_ARM = os.path.join(REPO, "dxb/xnu/iokit/Kernel/arm")
BEARSSL = os.path.join(REPO, "dxb/xnu/libkern/crypto/sweet_bearssl")

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "bearssl_hash.h"
#include "IOQcomWpaCrypto.h"

/* Host-only FIPS 180-4 SHA-256 provider for BearSSL's br_sha256_* prototype
 * (in XNU kernel, IOQcomWpaCrypto uses XNU's built-in SHA256_Init/Update/Final
 * backed by osfmk/corecrypto/ccsha256_ltc_di.c). */
static const uint32_t kSha256K[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};
static inline uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
static void sha256_compress(uint32_t h[8], const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = ((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i-15],7)^rotr32(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1 = rotr32(w[i-2],17)^rotr32(w[i-2],19)^(w[i-2]>>10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e,6)^rotr32(e,11)^rotr32(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = rotr32(a,2)^rotr32(a,13)^rotr32(a,22);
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
        sha256_compress(cc->val, cc->buf);
        p += 64u - idx; len -= 64u - idx; idx = 0;
    }
    while (len >= 64u) { sha256_compress(cc->val, p); p += 64u; len -= 64u; }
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

static void hex2bin(const char *hex, uint8_t *out, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        unsigned v = 0;
        sscanf(hex + i * 2, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static void assert_hex(const char *name, const uint8_t *got, const char *expHex, uint32_t n) {
    uint8_t exp[64];
    assert(n <= sizeof(exp));
    hex2bin(expHex, exp, n);
    if (memcmp(got, exp, n) != 0) {
        fprintf(stderr, "FAIL %s:\n  got: ", name);
        for (uint32_t i = 0; i < n; ++i) fprintf(stderr, "%02x", got[i]);
        fprintf(stderr, "\n  exp: %s\n", expHex);
        assert(0);
    }
}

int main(void) {
    /* 1. RFC 2202 HMAC-SHA1 Test Case 2: key="Jefe", data="what do ya want for nothing?" */
    {
        uint8_t out[20];
        ioQcomWpaHmacSha1((const uint8_t *)"Jefe", 4,
            (const uint8_t *)"what do ya want for nothing?", 28, out);
        assert_hex("RFC2202-TC2", out, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79", 20);
    }

    /* 2. RFC 4231 HMAC-SHA256 Test Case 2: key="Jefe", data="what do ya want for nothing?" */
    {
        uint8_t out[32];
        ioQcomWpaHmacSha256((const uint8_t *)"Jefe", 4,
            (const uint8_t *)"what do ya want for nothing?", 28, out);
        assert_hex("RFC4231-TC2", out,
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 32);
    }

    /* 3. RFC 4493 AES-CMAC-128 (0B, 16B, 40B, 64B) */
    {
        uint8_t key[16], msg[64], out[16];
        hex2bin("2b7e151628aed2a6abf7158809cf4f3c", key, 16);
        hex2bin("6bc1bee22e409f96e93d7e117393172a"
                "ae2d8a571e03ac9c9eb76fac45af8e51"
                "30c81c46a35ce411e5fbc1191a0a52ef"
                "f69f2445df4f9b17ad2b417be66c3710", msg, 64);

        assert(ioQcomWpaAesCmac128(key, msg, 0, out));
        assert_hex("RFC4493-0B", out, "bb1d6929e95937287fa37d129b756746", 16);

        assert(ioQcomWpaAesCmac128(key, msg, 16, out));
        assert_hex("RFC4493-16B", out, "070a16b46b4d4144f79bdd9dd04a287c", 16);

        assert(ioQcomWpaAesCmac128(key, msg, 40, out));
        assert_hex("RFC4493-40B", out, "dfa66747de9ae63030ca32611497c827", 16);

        assert(ioQcomWpaAesCmac128(key, msg, 64, out));
        assert_hex("RFC4493-64B", out, "51f0bebf7e3b9d92fc49741779363cfe", 16);

        /* Also exercise L MSB=1 (K1 Rb XOR path) using RFC 4493 K=0x00..0f (L=0xc6... MSB=1) */
        uint8_t key2[16];
        hex2bin("000102030405060708090a0b0c0d0e0f", key2, 16);
        uint8_t outA[16], outB[16];
        assert(ioQcomWpaAesCmac128(key2, msg, 16, outA));
        /* Verify K1 path is deterministic and differs from non-complete 15B */
        assert(ioQcomWpaAesCmac128(key2, msg, 15, outB));
        assert(memcmp(outA, outB, 16) != 0);
        assert_hex("CMAC-K1-MSB1", outA, "d0bc5bb4d6f60d5b17b7bf794b45436d", 16);
    }

    /* 4. IEEE 802.11i PBKDF2-HMAC-SHA1 (passphrase="password", ssid="IEEE", 4096 rounds) */
    {
        uint8_t pmk[32];
        assert(ioQcomWpaPbkdf2Sha1((const uint8_t *)"password", 8,
            (const uint8_t *)"IEEE", 4, pmk));
        assert_hex("80211i-PBKDF2", pmk,
            "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e", 32);
        /* Reject short passphrase (<8) */
        assert(!ioQcomWpaPbkdf2Sha1((const uint8_t *)"short7", 6, (const uint8_t *)"IEEE", 4, pmk));
    }

    /* 5. IEEE 802.11i PRF-384 (SHA-1) & KDF-384 (SHA-256) */
    {
        uint8_t pmk[32], aa[6], spa[6], anonce[32], snonce[32], ptk[48], ptkSwap[48];
        hex2bin("0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af", pmk, 32);
        hex2bin("a0a1a1a2a3a4", aa, 6);
        hex2bin("b0b1b2b3b4b5", spa, 6);
        hex2bin("e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff00", anonce, 32);
        hex2bin("c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0", snonce, 32);
        assert(ioQcomWpaDerivePtk(pmk, aa, spa, anonce, snonce, false, ptk));
        assert(ioQcomWpaDerivePtk(pmk, spa, aa, snonce, anonce, false, ptkSwap));
        /* Symmetry under AA/SPA & ANonce/SNonce swap + exact IEEE 802.11i vectors */
        assert(memcmp(ptk, ptkSwap, 48) == 0);
        assert_hex("80211i-PRF384", ptk,
            "f79f820d4abe04d3c464fc7f1523c3f74264f9973e8815fc1a37fa9e5223ea72bf4324f3702a06bda139f1882539aa17", 48);
        /* SHA-256 KDF produces distinct 48B PTK and is also symmetric */
        uint8_t ptk256[48], ptk256Swap[48];
        assert(ioQcomWpaDerivePtk(pmk, aa, spa, anonce, snonce, true, ptk256));
        assert(ioQcomWpaDerivePtk(pmk, spa, aa, snonce, anonce, true, ptk256Swap));
        assert(memcmp(ptk256, ptk256Swap, 48) == 0);
        assert_hex("80211w-KDF384", ptk256,
            "e493c0c0d5d16f965943c4da3af14e27941e16ba8d3ccbee89ffa50f9d2467f814a9cb585a0b4a41044b0ff314de841c", 48);
        assert(memcmp(ptk, ptk256, 48) != 0);
    }

    /* 6. RFC 3394 AES-128 Key Unwrap (128-bit KEK, 128-bit key data) */
    {
        uint8_t kek[16], wrapped[24], plain[32];
        uint32_t plainLen = 0;
        hex2bin("000102030405060708090a0b0c0d0e0f", kek, 16);
        hex2bin("1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5", wrapped, 24);
        assert(ioQcomWpaAesKeyUnwrap(kek, wrapped, 24, plain, sizeof(plain), &plainLen));
        assert(plainLen == 16);
        assert_hex("RFC3394-128", plain, "00112233445566778899aabbccddeeff", 16);

        /* Tampered ciphertext MUST fail IV check */
        wrapped[0] ^= 0x01;
        assert(!ioQcomWpaAesKeyUnwrap(kek, wrapped, 24, plain, sizeof(plain), &plainLen));
    }

    /* 7. Full EAPOL M2 + M4 + GTK KDE roundtrip */
    {
        uint8_t rsn[32], m2[256], m4[128], kck[16], rc[8], snonce[32];
        uint32_t rsnLen = 0, m2Len = 0, m4Len = 0;
        hex2bin("0102030405060708090a0b0c0d0e0f10", kck, 16);
        hex2bin("0000000000000001", rc, 8);
        memset(snonce, 0x5a, 32);
        assert(ioQcomWpaBuildRsnIe(false, false, rsn, sizeof(rsn), &rsnLen));
        assert(rsnLen == 22 && rsn[0] == 0x30 && rsn[19] == 0x02);

        /* HMAC-SHA1-128 (ver=2) */
        assert(ioQcomWpaBuildEapolM2(rc, snonce, rsn, rsnLen, kck, kWpaKeyInfoVerHmacSha1, m2, sizeof(m2), &m2Len));
        assert(m2Len == kWpaEapolKeyFixedLen + 22u);
        WcnEapolKeyMsg parsed;
        assert(ioQcomWpaParseEapolKey(m2, m2Len, &parsed));
        assert(parsed.keyDataLen == 22u);
        assert((parsed.keyInfo & kWpaKeyInfoMic) != 0);
        assert((parsed.keyInfo & kWpaKeyInfoPairwise) != 0);
        assert(ioQcomWpaVerifyEapolMic(m2, m2Len, kck, kWpaKeyInfoVerHmacSha1));
        m2[100] ^= 0x80;
        assert(!ioQcomWpaVerifyEapolMic(m2, m2Len, kck, kWpaKeyInfoVerHmacSha1));

        /* AES-CMAC-128 (ver=3) M4 */
        assert(ioQcomWpaBuildEapolM4(rc, kck, kWpaKeyInfoVerAesCmac, m4, sizeof(m4), &m4Len));
        assert(m4Len == kWpaEapolKeyFixedLen);
        assert(ioQcomWpaVerifyEapolMic(m4, m4Len, kck, kWpaKeyInfoVerAesCmac));
        m4[85] ^= 0x01;
        assert(!ioQcomWpaVerifyEapolMic(m4, m4Len, kck, kWpaKeyInfoVerAesCmac));

        /* GTK KDE extraction with preceding RSN IE and trailing 0xdd 0x00 pad */
        uint8_t kd[64];
        memset(kd, 0, sizeof(kd));
        memcpy(kd, rsn, 22);
        /* GTK KDE at offset 22: tag=0xdd, len=22, oui=00:0f:ac, type=01, keyIdx=2, rsvd=0, 16B gtk */
        uint32_t o = 22;
        kd[o++] = 0xdd; kd[o++] = 22;
        kd[o++] = 0x00; kd[o++] = 0x0f; kd[o++] = 0xac; kd[o++] = 0x01;
        kd[o++] = 0x02; kd[o++] = 0x00;
        for (uint32_t i = 0; i < 16; ++i) kd[o++] = (uint8_t)(0xa0u + i);
        kd[o++] = 0xdd; kd[o++] = 0x00;

        uint8_t gtk[32];
        uint32_t gtkLen = 0;
        uint8_t keyIdx = 0;
        assert(ioQcomWpaExtractGtkKde(kd, o, gtk, sizeof(gtk), &gtkLen, &keyIdx));
        assert(gtkLen == 16 && keyIdx == 2 && gtk[0] == 0xa0 && gtk[15] == 0xaf);
    }

    printf("ALL IOQcomWpaCrypto TESTS PASSED\n");
    return 0;
}
"""

MUTATIONS = [
    ("hmac-ipad", "0x36u", "0x35u"),
    ("hmac-opad", "0x5cu", "0x5du"),
    ("cmac-rb", "0x87u", "0x86u"),
    ("pbkdf2-iters", "iter < 4096u", "iter < 4095u"),
    ("ptk-label", '"Pairwise key expansion"', '"Pairwise key expansioN"'),
    ("unwrap-rounds", "int j = 5; j >= 0", "int j = 4; j >= 0"),
    ("unwrap-iv", "0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u", "0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa6u, 0xa7u"),
    ("eapol-mic-off", "memset(tmp + 81u, 0, 16u);", "memset(tmp + 80u, 0, 16u);"),
    ("gtk-oui", "keyData[pos + 3u] == 0x01u", "keyData[pos + 3u] == 0x02u"),
    ("rsn-ccmp", "0x00u, 0x0fu, 0xacu, 0x02u", "0x00u, 0x0fu, 0xacu, 0x01u"),
]

def compile_and_run(cpp_path, tmpdir, sanitize=True):
    harness_cpp = os.path.join(tmpdir, "harness.cpp")
    with open(harness_cpp, "w") as f:
        f.write(HARNESS)
    c_srcs = [
        os.path.join(BEARSSL, "src/hash/sha1.c"),
        os.path.join(BEARSSL, "src/symcipher/aes_ct.c"),
        os.path.join(BEARSSL, "src/symcipher/aes_ct_enc.c"),
        os.path.join(BEARSSL, "src/symcipher/aes_ct_dec.c"),
        os.path.join(BEARSSL, "src/symcipher/aes_ct_cbcenc.c"),
        os.path.join(BEARSSL, "src/symcipher/aes_ct_cbcdec.c"),
        os.path.join(BEARSSL, "src/codec/enc32be.c"),
        os.path.join(BEARSSL, "src/codec/dec32be.c"),
        os.path.join(BEARSSL, "src/codec/enc32le.c"),
        os.path.join(BEARSSL, "src/codec/dec32le.c"),
        os.path.join(BEARSSL, "src/codec/enc64be.c"),
        os.path.join(BEARSSL, "src/codec/dec64be.c"),
    ]
    objs = []
    san = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if sanitize else []
    for i, cs in enumerate(c_srcs):
        obj = os.path.join(tmpdir, f"br_{i}.o")
        subprocess.run(
            ["clang", "-O1", "-g", *san, f"-I{BEARSSL}/inc", f"-I{BEARSSL}/src", "-c", cs, "-o", obj],
            check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        objs.append(obj)
    exe = os.path.join(tmpdir, "test_wpa_crypto")
    subprocess.run(
        ["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", *san,
         f"-I{XNU_ARM}", f"-I{BEARSSL}/inc", cpp_path, harness_cpp, *objs, "-o", exe],
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    res = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return res.returncode == 0, res.stdout + res.stderr

def main():
    src_cpp = os.path.join(XNU_ARM, "IOQcomWpaCrypto.cpp")
    src_text = open(src_cpp).read()
    with tempfile.TemporaryDirectory() as td:
        ok, out = compile_and_run(src_cpp, td, sanitize=True)
        if not ok:
            print("BASE TEST FAILED:\n" + out)
            return 1
        print(out.strip())

        killed = 0
        for name, old, new in MUTATIONS:
            assert old in src_text, f"mutation {name}: pattern not found"
            mut_cpp = os.path.join(td, f"mut_{name}.cpp")
            with open(mut_cpp, "w") as f:
                f.write(src_text.replace(old, new, 1))
            mok, _ = compile_and_run(mut_cpp, td, sanitize=False)
            if mok:
                print(f"MUTATION SURVIVED: {name}")
                return 1
            killed += 1
        print(f"test-mh2lm-w4a-crypto: PASS ({killed}/{len(MUTATIONS)} mutations killed, ASan/UBSan clean)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
