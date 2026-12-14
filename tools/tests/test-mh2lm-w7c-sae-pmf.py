#!/usr/bin/env python3
"""
W7c host test: WPA3-SAE (Dragonfly NIST P-256 / Group 19) + 802.11w PMF (IGTK & BIP-CMAC-128).

Cross-verifies IOQcomSaeCrypto.cpp + IOQcomWpaCrypto.cpp under ASan/UBSan against an
independent pure-Python arbitrary-precision NIST P-256 IEEE 802.11-2020 §12.4 reference,
checks static invariants (files.arm64, zero IOSleep, zero >=256B stack arrays), and kills
10 targeted W7c security/crypto mutations.
"""
import hashlib
import hmac
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
XNU = REPO / "dxb/xnu"
ARM_DIR = XNU / "iokit/Kernel/arm"
BEARSSL_ROOT = XNU / "libkern/crypto/sweet_bearssl"
BEARSSL_SRC = BEARSSL_ROOT / "src"
BEARSSL_INC = BEARSSL_ROOT / "inc"

sae_h = (ARM_DIR / "IOQcomSaeCrypto.h").read_text()
sae_cpp = (ARM_DIR / "IOQcomSaeCrypto.cpp").read_text()
wpa_h = (ARM_DIR / "IOQcomWpaCrypto.h").read_text()
wpa_cpp = (ARM_DIR / "IOQcomWpaCrypto.cpp").read_text()
files_arm64 = (XNU / "iokit/conf/files.arm64").read_text()

# ---- 1. Static invariants ----
assert "iokit/Kernel/arm/IOQcomSaeCrypto.cpp" in files_arm64
assert "IOSleep(" not in sae_cpp and "IODelay(" not in sae_cpp
for idx_l, ln in enumerate(sae_cpp.splitlines(), 1):
    st = ln.strip()
    if st.startswith(("static ", "const ", "//", "*")):
        continue
    m_arr = re.search(r"\b(?:uint8_t|char)\s+(\w+)\s*\[\s*(\d+)\s*\]", st)
    if m_arr:
        assert int(m_arr.group(2)) < 256, f"Stack buffer >= 256B at IOQcomSaeCrypto.cpp:{idx_l}: {st}"
print("PASS: W7c static invariants (IOQcomSaeCrypto.cpp in files.arm64, zero sleep, zero >=256B stack)")

# ---- 2. Independent Pure-Python NIST P-256 SAE (IEEE 802.11-2020 §12.4) Reference ----
P256_P = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
P256_A = P256_P - 3
P256_B = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b
P256_R = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551


def ec_add(pt1, pt2):
    if pt1 is None:
        return pt2
    if pt2 is None:
        return pt1
    x1, y1 = pt1
    x2, y2 = pt2
    if x1 == x2:
        if (y1 + y2) % P256_P == 0:
            return None
        lam = (3 * x1 * x1 + P256_A) * pow(2 * y1, P256_P - 2, P256_P) % P256_P
    else:
        lam = (y2 - y1) * pow(x2 - x1, P256_P - 2, P256_P) % P256_P
    x3 = (lam * lam - x1 - x2) % P256_P
    y3 = (lam * (x1 - x3) - y1) % P256_P
    return (x3, y3)


def ec_mul(k, pt):
    res = None
    addend = pt
    while k > 0:
        if k & 1:
            res = ec_add(res, addend)
        addend = ec_add(addend, addend)
        k >>= 1
    return res


def ec_neg(pt):
    if pt is None:
        return None
    return (pt[0], (P256_P - pt[1]) % P256_P)


def kdf_sha256_256(key: bytes, label: bytes, context: bytes, length_bits: int) -> bytes:
    n_blocks = (length_bits + 255) // 256
    out = b""
    for i in range(1, n_blocks + 1):
        msg = struct.pack("<H", i) + label + context + struct.pack("<H", length_bits)
        out += hmac.new(key, msg, hashlib.sha256).digest()
    return out[: length_bits // 8]


def py_sae_derive_pwe(mac1: bytes, mac2: bytes, password: bytes):
    salt = (mac1 + mac2) if mac1 >= mac2 else (mac2 + mac1)
    for counter in range(1, 41):
        pwd_seed = hmac.new(salt, password + bytes([counter]), hashlib.sha256).digest()
        pwd_val = int.from_bytes(
            kdf_sha256_256(pwd_seed, b"SAE Hunting and Pecking", P256_P.to_bytes(32, "big"), 256),
            "big",
        )
        if pwd_val >= P256_P:
            continue
        rhs = (pow(pwd_val, 3, P256_P) + P256_A * pwd_val + P256_B) % P256_P
        # P256_P % 4 == 3 -> sqrt = rhs^((p+1)/4) mod p
        y = pow(rhs, (P256_P + 1) // 4, P256_P)
        if (y * y) % P256_P != rhs:
            continue
        if (y & 1) != (pwd_seed[-1] & 1):
            y = (P256_P - y) % P256_P
        return (pwd_val, y)
    raise RuntimeError("PWE not found")


def py_scalar_from_entropy(ent: bytes) -> int:
    v = int.from_bytes(ent, "big") % P256_R
    return (v + 2) if v < 2 else v


def py_sae_run(sta_mac: bytes, ap_mac: bytes, pwd: bytes,
               sta_rand_ent: bytes, sta_mask_ent: bytes,
               ap_rand_ent: bytes, ap_mask_ent: bytes):
    pwe = py_sae_derive_pwe(sta_mac, ap_mac, pwd)
    s_rand = py_scalar_from_entropy(sta_rand_ent)
    s_mask = py_scalar_from_entropy(sta_mask_ent)
    s_scalar = (s_rand + s_mask) % P256_R
    s_elem = ec_neg(ec_mul(s_mask, pwe))

    a_rand = py_scalar_from_entropy(ap_rand_ent)
    a_mask = py_scalar_from_entropy(ap_mask_ent)
    a_scalar = (a_rand + a_mask) % P256_R
    a_elem = ec_neg(ec_mul(a_mask, pwe))

    # STA shared secret K = x(s_rand * (a_scalar * PWE + a_elem))
    k_pt_sta = ec_mul(s_rand, ec_add(ec_mul(a_scalar, pwe), a_elem))
    k_pt_ap = ec_mul(a_rand, ec_add(ec_mul(s_scalar, pwe), s_elem))
    assert k_pt_sta == k_pt_ap and k_pt_sta is not None

    k_bytes = k_pt_sta[0].to_bytes(32, "big")
    keyseed = hmac.new(b"\x00" * 32, k_bytes, hashlib.sha256).digest()
    pmkid_ctx = ((s_scalar + a_scalar) % P256_R).to_bytes(32, "big")
    kck_pmk = kdf_sha256_256(keyseed, b"SAE KCK and PMK", pmkid_ctx, 512)
    kck = kck_pmk[:32]
    pmk = kck_pmk[32:64]
    pmkid = pmkid_ctx[:16]

    def make_confirm(sc: int, s1: int, e1, s2: int, e2) -> bytes:
        msg = (struct.pack("<H", sc) +
               s1.to_bytes(32, "big") + e1[0].to_bytes(32, "big") + e1[1].to_bytes(32, "big") +
               s2.to_bytes(32, "big") + e2[0].to_bytes(32, "big") + e2[1].to_bytes(32, "big"))
        return hmac.new(kck, msg, hashlib.sha256).digest()

    sta_confirm = make_confirm(1, s_scalar, s_elem, a_scalar, a_elem)
    ap_confirm = make_confirm(1, a_scalar, a_elem, s_scalar, s_elem)
    return {
        "pwe_x": pwe[0].to_bytes(32, "big"),
        "pwe_y": pwe[1].to_bytes(32, "big"),
        "s_scalar": s_scalar.to_bytes(32, "big"),
        "s_elem_x": s_elem[0].to_bytes(32, "big"),
        "s_elem_y": s_elem[1].to_bytes(32, "big"),
        "a_scalar": a_scalar.to_bytes(32, "big"),
        "a_elem_x": a_elem[0].to_bytes(32, "big"),
        "a_elem_y": a_elem[1].to_bytes(32, "big"),
        "kck": kck,
        "pmk": pmk,
        "pmkid": pmkid,
        "sta_confirm": sta_confirm,
        "ap_confirm": ap_confirm,
    }


def c_hex_arr(name: str, data: bytes) -> str:
    return f"static const uint8_t {name}[{len(data)}] = {{ " + ", ".join(f"0x{b:02x}u" for b in data) + " };"


STA_MAC_1 = bytes([0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44])
AP_MAC_1 = bytes([0x10, 0x20, 0x30, 0x40, 0x50, 0x02])
PWD_1 = b"WPA3-Dragonfly-Secret!"
STA_RAND_1 = bytes((0x21 + i * 3) & 0xff for i in range(32))
STA_MASK_1 = bytes((0x73 + i * 5) & 0xff for i in range(32))
AP_RAND_1 = bytes((0x55 + i * 7) & 0xff for i in range(32))
AP_MASK_1 = bytes((0x91 + i * 11) & 0xff for i in range(32))

VEC1 = py_sae_run(STA_MAC_1, AP_MAC_1, PWD_1, STA_RAND_1, STA_MASK_1, AP_RAND_1, AP_MASK_1)
# Reverse MAC ordering check (staMac < apBssid)
STA_MAC_2 = bytes([0x02, 0x11, 0x22, 0x33, 0x44, 0x55])
AP_MAC_2 = bytes([0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56])
VEC2 = py_sae_run(STA_MAC_2, AP_MAC_2, b"ShortPass", AP_RAND_1, AP_MASK_1, STA_RAND_1, STA_MASK_1)

HARNESS_CPP = f"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "bearssl_hash.h"
#include "IOQcomWpaCrypto.h"
#include "IOQcomSaeCrypto.h"

static const uint32_t kSha256K[64] = {{
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
}};
static inline uint32_t rotr32(uint32_t x, unsigned n) {{ return (x >> n) | (x << (32u - n)); }}
static void sha256_compress(uint32_t h[8], const uint8_t b[64]) {{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = ((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
    for (int i = 16; i < 64; ++i) {{
        uint32_t s0 = rotr32(w[i-15],7)^rotr32(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1 = rotr32(w[i-2],17)^rotr32(w[i-2],19)^(w[i-2]>>10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }}
    uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i = 0; i < 64; ++i) {{
        uint32_t S1 = rotr32(e,6)^rotr32(e,11)^rotr32(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = rotr32(a,2)^rotr32(a,13)^rotr32(a,22);
        uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
        uint32_t t2 = S0 + maj;
        hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
    }}
    h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
}}
extern "C" void br_sha256_init(br_sha256_context *cc) {{
    static const uint32_t iv[8] = {{
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    }};
    memcpy(cc->val, iv, sizeof(iv));
    cc->count = 0;
}}
extern "C" void br_sha256_update(br_sha256_context *cc, const void *data, size_t len) {{
    const uint8_t *p = (const uint8_t *)data;
    size_t idx = (size_t)(cc->count & 63u);
    cc->count += len;
    if (idx > 0 && idx + len >= 64u) {{
        memcpy(cc->buf + idx, p, 64u - idx);
        sha256_compress(cc->val, cc->buf);
        p += 64u - idx; len -= 64u - idx; idx = 0;
    }}
    while (len >= 64u) {{ sha256_compress(cc->val, p); p += 64u; len -= 64u; }}
    if (len > 0) memcpy(cc->buf + idx, p, len);
}}
extern "C" void br_sha256_out(const br_sha256_context *cc, void *dst) {{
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
    for (int i = 0; i < 8; ++i) {{
        o[i*4]=(uint8_t)(tmp.val[i]>>24); o[i*4+1]=(uint8_t)(tmp.val[i]>>16);
        o[i*4+2]=(uint8_t)(tmp.val[i]>>8); o[i*4+3]=(uint8_t)tmp.val[i];
    }}
}}

{c_hex_arr("kStaMac1", STA_MAC_1)}
{c_hex_arr("kApMac1", AP_MAC_1)}
{c_hex_arr("kPwd1", PWD_1)}
{c_hex_arr("kStaRand1", STA_RAND_1)}
{c_hex_arr("kStaMask1", STA_MASK_1)}
{c_hex_arr("kApRand1", AP_RAND_1)}
{c_hex_arr("kApMask1", AP_MASK_1)}
{c_hex_arr("kExpPweX1", VEC1["pwe_x"])}
{c_hex_arr("kExpPweY1", VEC1["pwe_y"])}
{c_hex_arr("kExpSScalar1", VEC1["s_scalar"])}
{c_hex_arr("kExpSElemX1", VEC1["s_elem_x"])}
{c_hex_arr("kExpSElemY1", VEC1["s_elem_y"])}
{c_hex_arr("kExpAScalar1", VEC1["a_scalar"])}
{c_hex_arr("kExpAElemX1", VEC1["a_elem_x"])}
{c_hex_arr("kExpAElemY1", VEC1["a_elem_y"])}
{c_hex_arr("kExpKck1", VEC1["kck"])}
{c_hex_arr("kExpPmk1", VEC1["pmk"])}
{c_hex_arr("kExpPmkid1", VEC1["pmkid"])}
{c_hex_arr("kExpStaConf1", VEC1["sta_confirm"])}
{c_hex_arr("kExpApConf1", VEC1["ap_confirm"])}

{c_hex_arr("kStaMac2", STA_MAC_2)}
{c_hex_arr("kApMac2", AP_MAC_2)}
{c_hex_arr("kPwd2", b"ShortPass")}
{c_hex_arr("kExpPmk2", VEC2["pmk"])}
{c_hex_arr("kExpPmkid2", VEC2["pmkid"])}

int main(void) {{
    /* 1. Cross-verify P-256 PWE, Commit, KCK, PMK, PMKID, Confirm byte-for-byte vs Python reference */
    uint8_t pweX[32], pweY[32];
    assert(ioQcomSaeDerivePweP256(kStaMac1, kApMac1, kPwd1, sizeof(kPwd1), pweX, pweY));
    assert(memcmp(pweX, kExpPweX1, 32) == 0);
    assert(memcmp(pweY, kExpPweY1, 32) == 0);
    /* Symmetry: PWE(sta, ap) == PWE(ap, sta) */
    uint8_t pweXrev[32], pweYrev[32];
    assert(ioQcomSaeDerivePweP256(kApMac1, kStaMac1, kPwd1, sizeof(kPwd1), pweXrev, pweYrev));
    assert(memcmp(pweX, pweXrev, 32) == 0 && memcmp(pweY, pweYrev, 32) == 0);

    WcnSaeState sta, ap;
    assert(ioQcomSaePrepareCommit(&sta, kStaMac1, kApMac1, kPwd1, sizeof(kPwd1), kStaRand1, kStaMask1));
    assert(ioQcomSaePrepareCommit(&ap,  kApMac1, kStaMac1, kPwd1, sizeof(kPwd1), kApRand1, kApMask1));
    assert(memcmp(sta.ownScalar, kExpSScalar1, 32) == 0);
    assert(memcmp(sta.ownElemX,  kExpSElemX1,  32) == 0);
    assert(memcmp(sta.ownElemY,  kExpSElemY1,  32) == 0);
    assert(memcmp(ap.ownScalar,  kExpAScalar1, 32) == 0);
    assert(memcmp(ap.ownElemX,   kExpAElemX1,  32) == 0);
    assert(memcmp(ap.ownElemY,   kExpAElemY1,  32) == 0);

    /* 2. Security negative checks on Commit processing */
    /* 2a. Reflection attack: peer echoes our own scalar + element */
    assert(!ioQcomSaeProcessPeerCommit(&sta, sta.ownScalar, sta.ownElemX, sta.ownElemY));
    /* 2b. Off-curve element */
    uint8_t badY[32];
    memcpy(badY, ap.ownElemY, 32);
    badY[31] ^= 1u;
    assert(!ioQcomSaeProcessPeerCommit(&sta, ap.ownScalar, ap.ownElemX, badY));
    /* 2c. Invalid scalar (0 and 1 and >= r) */
    uint8_t zero32[32] = {{}};
    uint8_t one32[32] = {{}}; one32[31] = 1u;
    uint8_t ff32[32]; memset(ff32, 0xff, 32);
    assert(!ioQcomSaeProcessPeerCommit(&sta, zero32, ap.ownElemX, ap.ownElemY));
    assert(!ioQcomSaeProcessPeerCommit(&sta, one32,  ap.ownElemX, ap.ownElemY));
    assert(!ioQcomSaeProcessPeerCommit(&sta, ff32,   ap.ownElemX, ap.ownElemY));

    /* 3. Valid mutual Commit -> identical KCK, PMK, PMKID */
    assert(ioQcomSaeProcessPeerCommit(&sta, ap.ownScalar, ap.ownElemX, ap.ownElemY));
    assert(ioQcomSaeProcessPeerCommit(&ap,  sta.ownScalar, sta.ownElemX, sta.ownElemY));
    assert(memcmp(sta.kck,   kExpKck1,   32) == 0 && memcmp(ap.kck,   kExpKck1,   32) == 0);
    assert(memcmp(sta.pmk,   kExpPmk1,   32) == 0 && memcmp(ap.pmk,   kExpPmk1,   32) == 0);
    assert(memcmp(sta.pmkid, kExpPmkid1, 16) == 0 && memcmp(ap.pmkid, kExpPmkid1, 16) == 0);

    /* 4. Confirm generation & constant-time verification */
    uint8_t staConf[32], apConf[32];
    assert(ioQcomSaeComputeConfirm(&sta, true, 1u, staConf));
    assert(ioQcomSaeComputeConfirm(&ap,  true, 1u, apConf));
    assert(memcmp(staConf, kExpStaConf1, 32) == 0);
    assert(memcmp(apConf,  kExpApConf1,  32) == 0);
    assert(ioQcomSaeVerifyPeerConfirm(&sta, 1u, apConf));
    assert(ioQcomSaeVerifyPeerConfirm(&ap,  1u, staConf));
    /* Tampered confirm must fail */
    apConf[15] ^= 0x80u;
    assert(!ioQcomSaeVerifyPeerConfirm(&sta, 1u, apConf));
    apConf[15] ^= 0x80u;
    /* Wrong send_confirm counter must fail */
    assert(!ioQcomSaeVerifyPeerConfirm(&sta, 2u, apConf));

    /* 5. Wrong passphrase AP must fail Confirm verification */
    WcnSaeState badAp;
    const uint8_t wrongPwd[] = "WrongPassword!";
    assert(ioQcomSaePrepareCommit(&badAp, kApMac1, kStaMac1, wrongPwd, sizeof(wrongPwd) - 1u, kApRand1, kApMask1));
    assert(ioQcomSaeProcessPeerCommit(&badAp, sta.ownScalar, sta.ownElemX, sta.ownElemY));
    uint8_t badConf[32];
    assert(ioQcomSaeComputeConfirm(&badAp, true, 1u, badConf));
    assert(!ioQcomSaeVerifyPeerConfirm(&sta, 1u, badConf));

    /* 6. Reverse MAC ordering (staMac < apBssid) cross-check */
    WcnSaeState sta2, ap2;
    assert(ioQcomSaePrepareCommit(&sta2, kStaMac2, kApMac2, kPwd2, sizeof(kPwd2), kApRand1, kApMask1));
    assert(ioQcomSaePrepareCommit(&ap2,  kApMac2, kStaMac2, kPwd2, sizeof(kPwd2), kStaRand1, kStaMask1));
    assert(ioQcomSaeProcessPeerCommit(&sta2, ap2.ownScalar, ap2.ownElemX, ap2.ownElemY));
    assert(memcmp(sta2.pmk,   kExpPmk2,   32) == 0);
    assert(memcmp(sta2.pmkid, kExpPmkid2, 16) == 0);

    /* 7. 802.11 SAE Auth frame build & parse (Commit, Anti-Clogging status 76, Confirm) */
    uint8_t frm[256];
    uint32_t flen = 0u;
    WcnSaeParsedAuth parsed;
    assert(ioQcomSaeBuildCommitFrame(kStaMac1, kApMac1, 7u, &ap, NULL, 0u, frm, sizeof(frm), &flen));
    memcpy(frm + 16u, kApMac1, 6u); /* AP-originated frame carries BSSID = AP MAC in Addr3 */
    assert(flen == 24u + 6u + 2u + 32u + 64u);
    assert(ioQcomSaeParseAuthFrame(frm, flen, kApMac1, &parsed));
    assert(parsed.authAlg == kWpaAuthAlgSae && parsed.authSeq == kWpaSaeSeqCommit && parsed.status == 0u);
    assert(parsed.hasCommit && !parsed.hasAntiClogToken && !parsed.hasConfirm);
    assert(memcmp(parsed.peerScalar, ap.ownScalar, 32) == 0);
    assert(memcmp(parsed.peerElemX,  ap.ownElemX,  32) == 0);
    assert(memcmp(parsed.peerElemY,  ap.ownElemY,  32) == 0);

    /* Anti-Clogging Token (status 76) frame */
    uint8_t acFrm[24 + 6 + 2 + 16] = {{}};
    acFrm[0] = 0xb0u;
    memcpy(acFrm + 4, kStaMac1, 6);
    memcpy(acFrm + 10, kApMac1, 6);
    memcpy(acFrm + 16, kApMac1, 6);
    acFrm[24] = 3u; acFrm[26] = 1u; acFrm[28] = 76u; acFrm[30] = 19u;
    for (uint32_t i = 0; i < 16; ++i) acFrm[32 + i] = (uint8_t)(0xa0u + i);
    assert(ioQcomSaeParseAuthFrame(acFrm, sizeof(acFrm), kApMac1, &parsed));
    assert(parsed.hasAntiClogToken && !parsed.hasCommit && parsed.status == 76u && parsed.tokenLen == 16u);
    assert(parsed.token[0] == 0xa0u && parsed.token[15] == 0xafu);
    /* Rebuild STA Commit with Anti-Clogging Token */
    assert(ioQcomSaeBuildCommitFrame(kApMac1, kStaMac1, 8u, &sta, parsed.token, parsed.tokenLen, frm, sizeof(frm), &flen));
    assert(flen == 24u + 6u + 2u + 16u + 32u + 64u);
    assert(memcmp(frm + 32u, parsed.token, 16u) == 0);

    /* Confirm frame */
    assert(ioQcomSaeBuildConfirmFrame(kStaMac1, kApMac1, 9u, &ap, frm, sizeof(frm), &flen));
    memcpy(frm + 16u, kApMac1, 6u); /* AP-originated frame carries BSSID = AP MAC in Addr3 */
    assert(flen == 24u + 6u + 2u + 32u);
    assert(ioQcomSaeParseAuthFrame(frm, flen, kApMac1, &parsed));
    assert(parsed.hasConfirm && parsed.peerSendConfirm == 1u && memcmp(parsed.peerConfirm, kExpApConf1, 32) == 0);

    /* Zero state wipes secrets */
    ioQcomSaeZeroState(&sta);
    assert(memcmp(sta.pmk, zero32, 32) == 0 && !sta.keysReady);

    /* 8. RSN IE with SAE AKM-08 + MFPC|MFPR + PMKID + BIP-CMAC-128 GMCS */
    uint8_t rsn[64];
    uint32_t rsnLen = 0u;
    assert(ioQcomWpaBuildRsnIe(true, true, rsn, sizeof(rsn), &rsnLen, true, true, kExpPmkid1));
    assert(rsnLen == 44u && rsn[0] == 0x30u && rsn[1] == 42u);
    assert(rsn[19] == 0x08u); /* AKM 00:0f:ac:08 (SAE) */
    assert(rsn[20] == 0xc0u && rsn[21] == 0x00u); /* MFPC | MFPR */
    assert(rsn[22] == 0x01u && rsn[23] == 0x00u); /* PMKID count = 1 */
    assert(memcmp(rsn + 24u, kExpPmkid1, 16u) == 0);
    assert(rsn[40] == 0x00u && rsn[41] == 0x0fu && rsn[42] == 0xacu && rsn[43] == 0x06u); /* BIP-CMAC-128 */

    /* 9. EAPOL-Key Desc Version 0 (SAE: KDF-SHA256 + AES-128-CMAC MIC) */
    uint8_t ptk[48], snonce[32], anonce[32];
    for (uint32_t i = 0; i < 32; ++i) {{ snonce[i] = (uint8_t)(0x40 + i); anonce[i] = (uint8_t)(0x10 + i); }}
    assert(ioQcomWpaDerivePtk(kExpPmk1, kStaMac1, kApMac1, anonce, snonce, true, ptk));
    uint8_t rc8[8] = {{ 0,0,0,0,0,0,0,1 }};
    uint8_t m2[256], m4[128];
    uint32_t m2Len = 0u, m4Len = 0u;
    assert(ioQcomWpaBuildEapolM2(rc8, snonce, rsn, rsnLen, ptk, kWpaKeyInfoVerSae, m2, sizeof(m2), &m2Len));
    assert(ioQcomWpaVerifyEapolMic(m2, m2Len, ptk, kWpaKeyInfoVerSae));
    m2[100] ^= 1u;
    assert(!ioQcomWpaVerifyEapolMic(m2, m2Len, ptk, kWpaKeyInfoVerSae));
    assert(ioQcomWpaBuildEapolM4(rc8, ptk, kWpaKeyInfoVerSae, m4, sizeof(m4), &m4Len));
    assert(ioQcomWpaVerifyEapolMic(m4, m4Len, ptk, kWpaKeyInfoVerSae));

    /* 10. IGTK KDE extraction (OUI 00:0f:ac:09) */
    uint8_t kde[30] = {{
        0xdd, 28, 0x00, 0x0f, 0xac, 0x09,
        0x04, 0x00, /* KeyID = 4 (LE) */
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, /* IPN */
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00
    }};
    uint8_t igtk[16], ipn[6];
    uint16_t keyId = 0u;
    assert(ioQcomWpaExtractIgtkKde(kde, sizeof(kde), igtk, &keyId, ipn));
    assert(keyId == 4u && ipn[0] == 1u && ipn[5] == 6u && igtk[0] == 0x11u && igtk[15] == 0x00u);
    assert(!ioQcomWpaExtractIgtkKde(kde, 20u, igtk, &keyId, ipn)); /* truncated */

    /* 11. 802.11w BIP-CMAC-128 MMIE (IE 76) verification on broadcast Deauth */
    uint8_t bdeauth[24 + 2 + 18] = {{}};
    bdeauth[0] = 0xc0u; /* Deauth */
    bdeauth[1] = 0x00u;
    memset(bdeauth + 4, 0xff, 6); /* Broadcast DA */
    memcpy(bdeauth + 10, kApMac1, 6);
    memcpy(bdeauth + 16, kApMac1, 6);
    bdeauth[24] = 0x03u; /* reason = 3 */
    /* MMIE IE 76 (len 16): KeyID(2 LE) + IPN(6) + MIC(8) */
    uint8_t *mmie = bdeauth + 26u;
    mmie[0] = 76u; mmie[1] = 16u;
    mmie[2] = 0x04u; mmie[3] = 0x00u; /* KeyID = 4 */
    memcpy(mmie + 4u, ipn, 6u);
    /* Build AAD + body + MMIE(zero MIC) and compute AES-CMAC-128 MIC */
    uint8_t bipMsg[20 + 2 + 18] = {{}};
    bipMsg[0] = (uint8_t)(bdeauth[0] & 0xcfu);
    bipMsg[1] = (uint8_t)(bdeauth[1] & 0xc7u);
    memcpy(bipMsg + 2u, bdeauth + 4u, 18u);
    memcpy(bipMsg + 20u, bdeauth + 24u, 2u + 18u); /* MIC bytes are 0 */
    uint8_t cmac16[16];
    assert(ioQcomWpaAesCmac128(igtk, bipMsg, sizeof(bipMsg), cmac16));
    memcpy(mmie + 10u, cmac16, 8u);
    /* Valid MMIE passes */
    assert(ioQcomWpaVerifyBipCmac128(igtk, 4u, bdeauth, sizeof(bdeauth)));
    /* Wrong KeyID fails */
    assert(!ioQcomWpaVerifyBipCmac128(igtk, 5u, bdeauth, sizeof(bdeauth)));
    /* Spoofed reason code fails */
    bdeauth[24] ^= 1u;
    assert(!ioQcomWpaVerifyBipCmac128(igtk, 4u, bdeauth, sizeof(bdeauth)));
    bdeauth[24] ^= 1u;
    /* Tampered MIC fails */
    mmie[17] ^= 0x01u;
    assert(!ioQcomWpaVerifyBipCmac128(igtk, 4u, bdeauth, sizeof(bdeauth)));
    mmie[17] ^= 0x01u;
    /* Stripped MMIE fails */
    assert(!ioQcomWpaVerifyBipCmac128(igtk, 4u, bdeauth, 26u));

    printf("ALL W7c WPA3-SAE & 802.11w PMF CRYPTO TESTS PASSED\\n");
    return 0;
}}
"""

MUTATIONS = [
    ("M1_sae_wrong_p_prime",
     "IOQcomSaeCrypto.cpp",
     "static constexpr uint64_t kP256P0Inv = 0x0000000000000001ULL;",
     "static constexpr uint64_t kP256P0Inv = 0x0000000000000003ULL;"),
    ("M2_sae_wrong_p_r2",
     "IOQcomSaeCrypto.cpp",
     "0x0000000000000003ULL, 0xfffffffbffffffffULL,",
     "0x0000000000000005ULL, 0xfffffffbffffffffULL,"),
    ("M3_sae_skip_reflection_check",
     "IOQcomSaeCrypto.cpp",
     "if (saeConstTimeEq(peerScalar, st->ownScalar, 32u) &&",
     "if (false && saeConstTimeEq(peerScalar, st->ownScalar, 32u) &&"),
    ("M4_sae_skip_on_curve_check",
     "IOQcomSaeCrypto.cpp",
     "if (!saeIsValidPeerScalar(ps) || !p256IsOnCurve(pex, pey)) {",
     "if (!saeIsValidPeerScalar(ps)) {"),
    ("M5_sae_wrong_pwe_y_parity",
     "IOQcomSaeCrypto.cpp",
     "uint64_t wantOdd = (uint64_t)(pwdSeed[31] & 1u);",
     "uint64_t wantOdd = (uint64_t)((pwdSeed[31] & 1u) ^ 1u);"),
    ("M6_sae_skip_mac_order_sort",
     "IOQcomSaeCrypto.cpp",
     "if (memcmp(staMac, apBssid, 6u) >= 0) {",
     "if (true) {"),
    ("M7_sae_skip_anticlog_status",
     "IOQcomSaeCrypto.cpp",
     "if (out->status == kWpaStatusAntiCloggingReq) {",
     "if (out->status == 999u) {"),
    ("M8_pmf_skip_rsn_mfpr_bit",
     "IOQcomWpaCrypto.cpp",
     "outBuf[20] = (uint8_t)(0x80u | (wantMfpr ? 0x40u : 0x00u));",
     "outBuf[20] = 0x80u;"),
    ("M9_pmf_wrong_igtk_oui",
     "IOQcomWpaCrypto.cpp",
     "keyData[pos + 2u] == 0xacu && keyData[pos + 3u] == 0x09u",
     "keyData[pos + 2u] == 0xacu && keyData[pos + 3u] == 0x01u"),
    ("M10_pmf_skip_bip_mic_verify",
     "IOQcomWpaCrypto.cpp",
     "wpaConstTimeEq(cmac, mmie + 10u, 8u);",
     "true;"),
]

BEARSSL_FILES = [
    BEARSSL_SRC / "hash/sha1.c",
    BEARSSL_SRC / "symcipher/aes_ct.c",
    BEARSSL_SRC / "symcipher/aes_ct_enc.c",
    BEARSSL_SRC / "symcipher/aes_ct_dec.c",
    BEARSSL_SRC / "symcipher/aes_ct_cbcenc.c",
    BEARSSL_SRC / "symcipher/aes_ct_cbcdec.c",
    BEARSSL_SRC / "codec/enc32be.c",
    BEARSSL_SRC / "codec/dec32be.c",
    BEARSSL_SRC / "codec/enc32le.c",
    BEARSSL_SRC / "codec/dec32le.c",
    BEARSSL_SRC / "codec/enc64be.c",
    BEARSSL_SRC / "codec/dec64be.c",
]

with tempfile.TemporaryDirectory(prefix="sweet_w7c_sae_") as td:
    td_p = Path(td)
    (td_p / "IOQcomWpaCrypto.h").write_text(wpa_h)
    (td_p / "IOQcomWpaCrypto.cpp").write_text(wpa_cpp)
    (td_p / "IOQcomSaeCrypto.h").write_text(sae_h)
    (td_p / "IOQcomSaeCrypto.cpp").write_text(sae_cpp)
    (td_p / "harness.cpp").write_text(HARNESS_CPP)

    common_flags = ["-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                    "-DARM64_BOARD_CONFIG_MH2LM=1", "-DSWEET_ICNSS_HOST_TEST=1",
                    f"-I{td_p}", f"-I{BEARSSL_INC}"]

    br_objs = []
    for bf in BEARSSL_FILES:
        bo = td_p / (bf.stem + ".o")
        cp = subprocess.run(["clang", "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
                             f"-I{BEARSSL_INC}", f"-I{BEARSSL_SRC}", "-c", str(bf), "-o", str(bo)],
                            capture_output=True, text=True)
        assert cp.returncode == 0, f"BearSSL compile failed: {cp.stderr}"
        br_objs.append(str(bo))

    def build_and_run(override_fn=None, override_txt=None):
        if override_fn:
            (td_p / override_fn).write_text(override_txt)
        exe = td_p / "test_w7c"
        cp = subprocess.run(
            ["clang++", "-std=c++14", *common_flags,
             str(td_p / "IOQcomWpaCrypto.cpp"),
             str(td_p / "IOQcomSaeCrypto.cpp"),
             str(td_p / "harness.cpp"),
             *br_objs, "-o", str(exe)],
            capture_output=True, text=True,
        )
        if override_fn:
            (td_p / override_fn).write_text(sae_cpp if override_fn == "IOQcomSaeCrypto.cpp" else wpa_cpp)
        if cp.returncode != 0:
            return False, f"COMPILE_FAIL:\n{cp.stderr}"
        rp = subprocess.run([str(exe)], capture_output=True, text=True)
        return rp.returncode == 0, rp.stdout + rp.stderr

    ok, out = build_and_run()
    if not ok:
        print("BASE TEST FAILED:\n" + out)
        sys.exit(1)
    print(out.strip())

    killed = 0
    for name, fn, old, new in MUTATIONS:
        src = sae_cpp if fn == "IOQcomSaeCrypto.cpp" else wpa_cpp
        assert old in src, f"Pattern not found for {name} in {fn}"
        mok, mout = build_and_run(fn, src.replace(old, new, 1))
        if mok:
            print(f"MUTATION SURVIVED: {name}\n{mout}")
            sys.exit(1)
        killed += 1
    print(f"test-mh2lm-w7c-sae-pmf: PASS ({killed}/{len(MUTATIONS)} mutations killed, ASan/UBSan clean)")
