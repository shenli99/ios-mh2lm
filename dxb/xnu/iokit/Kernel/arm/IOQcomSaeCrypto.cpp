/*
 * Qualcomm SM8150 WCN3990 Native WPA3-SAE (Dragonfly NIST P-256 / Group 19) Module (W7c).
 */
#include "IOQcomSaeCrypto.h"
#include "IOQcomWpaCrypto.h"

#include <string.h>

#if defined(ARM64_BOARD_CONFIG_MH2LM) || !defined(KERNEL)

namespace {

struct U256 {
	uint64_t w[4]; /* little-endian 64-bit limbs */
};

/* NIST P-256 (secp256r1) field prime p, curve parameter b, and group order r. */
static const U256 kP256P = {{
	0xffffffffffffffffULL, 0x00000000ffffffffULL,
	0x0000000000000000ULL, 0xffffffff00000001ULL
}};
static const U256 kP256B = {{
	0x3bce3c3e27d2604bULL, 0x651d06b0cc53b0f6ULL,
	0xb3ebbd55769886bcULL, 0x5ac635d8aa3a93e7ULL
}};
static const U256 kP256R = {{
	0xf3b9cac2fc632551ULL, 0xbce6faada7179e84ULL,
	0xffffffffffffffffULL, 0xffffffff00000000ULL
}};
static const U256 kP256SqrtExp = {{ /* (p + 1) / 4 since p == 3 (mod 4) */
	0x0000000000000000ULL, 0x0000000040000000ULL,
	0x4000000000000000ULL, 0x3fffffffc0000000ULL
}};
static const U256 kP256InvExp = {{ /* p - 2 */
	0xfffffffffffffffdULL, 0x00000000ffffffffULL,
	0x0000000000000000ULL, 0xffffffff00000001ULL
}};

static constexpr uint64_t kP256P0Inv = 0x0000000000000001ULL;
static const U256 kP256PR2 = {{
	0x0000000000000003ULL, 0xfffffffbffffffffULL,
	0xfffffffffffffffeULL, 0x00000004fffffffdULL
}};

static const uint8_t kP256PBe[32] = {
	0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
	0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
};

static inline void
saeZeroMem(volatile uint8_t *p, size_t n)
{
	while (n-- > 0u) *p++ = 0u;
}

static inline uint16_t
saeLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline void
saePutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline bool
saeConstTimeEq(const uint8_t *a, const uint8_t *b, uint32_t n)
{
	uint8_t d = 0u;
	for (uint32_t i = 0u; i < n; ++i) d |= (uint8_t)(a[i] ^ b[i]);
	return d == 0u;
}

static void
u256FromBe(const uint8_t in[32], U256 *out)
{
	for (int i = 0; i < 4; ++i) {
		const uint8_t *p = in + (3 - i) * 8;
		uint64_t v = 0ULL;
		for (int j = 0; j < 8; ++j) v = (v << 8) | (uint64_t)p[j];
		out->w[i] = v;
	}
}

static void
u256ToBe(const U256 &in, uint8_t out[32])
{
	for (int i = 0; i < 4; ++i) {
		uint8_t *p = out + (3 - i) * 8;
		uint64_t v = in.w[i];
		for (int j = 7; j >= 0; --j) {
			p[j] = (uint8_t)(v & 0xffu);
			v >>= 8;
		}
	}
}

static inline bool
u256IsZero(const U256 &a)
{
	return (a.w[0] | a.w[1] | a.w[2] | a.w[3]) == 0ULL;
}

static inline int
u256Cmp(const U256 &a, const U256 &b)
{
	for (int i = 3; i >= 0; --i) {
		if (a.w[i] < b.w[i]) return -1;
		if (a.w[i] > b.w[i]) return 1;
	}
	return 0;
}

static inline uint64_t
u256AddRaw(const U256 &a, const U256 &b, U256 *out)
{
	__uint128_t carry = 0;
	for (int i = 0; i < 4; ++i) {
		__uint128_t s = (__uint128_t)a.w[i] + (__uint128_t)b.w[i] + carry;
		out->w[i] = (uint64_t)s;
		carry = s >> 64;
	}
	return (uint64_t)carry;
}

static inline uint64_t
u256SubRaw(const U256 &a, const U256 &b, U256 *out)
{
	uint64_t borrow = 0ULL;
	for (int i = 0; i < 4; ++i) {
		uint64_t av = a.w[i], bv = b.w[i];
		uint64_t d1 = av - bv;
		uint64_t b1 = (av < bv) ? 1ULL : 0ULL;
		uint64_t d2 = d1 - borrow;
		uint64_t b2 = (d1 < borrow) ? 1ULL : 0ULL;
		out->w[i] = d2;
		borrow = b1 | b2;
	}
	return borrow;
}

static inline void
u256Cmov(U256 *dst, const U256 &src, uint64_t cond)
{
	uint64_t mask = (uint64_t)0 - (cond & 1ULL);
	for (int i = 0; i < 4; ++i) {
		dst->w[i] ^= mask & (dst->w[i] ^ src.w[i]);
	}
}

static void
modAdd(const U256 &a, const U256 &b, const U256 &m, U256 *out)
{
	U256 s, d;
	uint64_t c = u256AddRaw(a, b, &s);
	uint64_t br = u256SubRaw(s, m, &d);
	*out = s;
	u256Cmov(out, d, (c | (br ^ 1ULL)) & 1ULL);
}

static void
modSub(const U256 &a, const U256 &b, const U256 &m, U256 *out)
{
	U256 d, s;
	uint64_t br = u256SubRaw(a, b, &d);
	(void)u256AddRaw(d, m, &s);
	*out = d;
	u256Cmov(out, s, br);
}

/* Constant-time CIOS 256-bit Montgomery multiplication: out = a * b * R^-1 mod m. */
static void
montMul(const U256 &a, const U256 &b, const U256 &m, uint64_t m0inv, U256 *out)
{
	uint64_t t[6] = { 0, 0, 0, 0, 0, 0 };
	for (int i = 0; i < 4; ++i) {
		__uint128_t c = 0;
		for (int j = 0; j < 4; ++j) {
			__uint128_t v = (__uint128_t)t[j] + (__uint128_t)a.w[j] * (__uint128_t)b.w[i] + c;
			t[j] = (uint64_t)v;
			c = v >> 64;
		}
		__uint128_t s1 = (__uint128_t)t[4] + c;
		t[4] = (uint64_t)s1;
		t[5] = (uint64_t)(s1 >> 64);

		uint64_t u = t[0] * m0inv;
		__uint128_t v0 = (__uint128_t)t[0] + (__uint128_t)u * (__uint128_t)m.w[0];
		c = v0 >> 64;
		for (int j = 1; j < 4; ++j) {
			__uint128_t v = (__uint128_t)t[j] + (__uint128_t)u * (__uint128_t)m.w[j] + c;
			t[j - 1] = (uint64_t)v;
			c = v >> 64;
		}
		__uint128_t s2 = (__uint128_t)t[4] + c;
		t[3] = (uint64_t)s2;
		t[4] = t[5] + (uint64_t)(s2 >> 64);
		t[5] = 0ULL;
	}
	U256 res = {{ t[0], t[1], t[2], t[3] }};
	U256 sub;
	uint64_t br = u256SubRaw(res, m, &sub);
	*out = res;
	u256Cmov(out, sub, (t[4] | (br ^ 1ULL)) & 1ULL);
}

static inline void fpAdd(const U256 &a, const U256 &b, U256 *o) { modAdd(a, b, kP256P, o); }
static inline void fpSub(const U256 &a, const U256 &b, U256 *o) { modSub(a, b, kP256P, o); }
static inline void fpMulM(const U256 &a, const U256 &b, U256 *o) { montMul(a, b, kP256P, kP256P0Inv, o); }
static inline void fpSqrM(const U256 &a, U256 *o) { montMul(a, a, kP256P, kP256P0Inv, o); }
static inline void fpToMont(const U256 &a, U256 *o) { fpMulM(a, kP256PR2, o); }
static inline void fpFromMont(const U256 &a, U256 *o) {
	static const U256 kOne = {{ 1ULL, 0ULL, 0ULL, 0ULL }};
	fpMulM(a, kOne, o);
}

static void
fpPowM(const U256 &baseM, const U256 &exp, U256 *outM)
{
	static const U256 kOne = {{ 1ULL, 0ULL, 0ULL, 0ULL }};
	U256 acc;
	fpToMont(kOne, &acc);
	for (int bit = 255; bit >= 0; --bit) {
		fpSqrM(acc, &acc);
		U256 prod;
		fpMulM(acc, baseM, &prod);
		uint64_t b = (exp.w[bit / 64] >> (bit % 64)) & 1ULL;
		u256Cmov(&acc, prod, b);
	}
	*outM = acc;
}

struct JacPt {
	U256 x, y, z; /* Montgomery representation */
	bool inf;
};

/* Point doubling on P-256 (a = -3) in Jacobian coordinates (Montgomery form). */
static void
p256Double(const JacPt &p, JacPt *out)
{
	if (p.inf || u256IsZero(p.y)) {
		memset(out, 0, sizeof(*out));
		out->inf = true;
		return;
	}
	U256 delta, gamma, beta, alpha, t1, t2, x3, y3, z3;
	fpSqrM(p.z, &delta);               /* delta = Z^2 */
	fpSqrM(p.y, &gamma);               /* gamma = Y^2 */
	fpMulM(p.x, gamma, &beta);         /* beta  = X * gamma */
	fpSub(p.x, delta, &t1);
	fpAdd(p.x, delta, &t2);
	fpMulM(t1, t2, &alpha);
	fpAdd(alpha, alpha, &t1);
	fpAdd(t1, alpha, &alpha);          /* alpha = 3*(X - Z^2)*(X + Z^2) */

	fpSqrM(alpha, &x3);
	fpAdd(beta, beta, &t1);            /* 2*beta */
	fpAdd(t1, t1, &t1);                /* 4*beta */
	fpAdd(t1, t1, &t2);                /* 8*beta */
	fpSub(x3, t2, &x3);                /* X3 = alpha^2 - 8*beta */

	fpAdd(p.y, p.z, &z3);
	fpSqrM(z3, &z3);
	fpSub(z3, gamma, &z3);
	fpSub(z3, delta, &z3);             /* Z3 = (Y + Z)^2 - gamma - delta */

	fpSub(t1, x3, &t1);                /* 4*beta - X3 */
	fpMulM(alpha, t1, &y3);
	fpSqrM(gamma, &t2);                /* gamma^2 */
	fpAdd(t2, t2, &t2);                /* 2*gamma^2 */
	fpAdd(t2, t2, &t2);                /* 4*gamma^2 */
	fpAdd(t2, t2, &t2);                /* 8*gamma^2 */
	fpSub(y3, t2, &y3);                /* Y3 = alpha*(4*beta - X3) - 8*gamma^2 */

	out->x = x3; out->y = y3; out->z = z3; out->inf = false;
}

/* Full Jacobian point addition P + Q (handles P==Q, P==-Q, infinity). */
static void
p256Add(const JacPt &p, const JacPt &q, JacPt *out)
{
	if (p.inf) { *out = q; return; }
	if (q.inf) { *out = p; return; }
	U256 z1z1, z2z2, u1, u2, s1, s2, h, i, j, r, v, x3, y3, z3, t1;
	fpSqrM(p.z, &z1z1);
	fpSqrM(q.z, &z2z2);
	fpMulM(p.x, z2z2, &u1);
	fpMulM(q.x, z1z1, &u2);
	fpMulM(q.z, z2z2, &t1);
	fpMulM(p.y, t1, &s1);
	fpMulM(p.z, z1z1, &t1);
	fpMulM(q.y, t1, &s2);

	fpSub(u2, u1, &h);
	fpSub(s2, s1, &r);
	if (u256IsZero(h)) {
		if (u256IsZero(r)) {
			p256Double(p, out);
		} else {
			memset(out, 0, sizeof(*out));
			out->inf = true;
		}
		return;
	}
	fpAdd(h, h, &i);
	fpSqrM(i, &i);                     /* I = (2*H)^2 */
	fpMulM(h, i, &j);                  /* J = H * I */
	fpAdd(r, r, &r);                   /* r = 2*(S2 - S1) */
	fpMulM(u1, i, &v);                 /* V = U1 * I */

	fpSqrM(r, &x3);
	fpSub(x3, j, &x3);
	fpAdd(v, v, &t1);
	fpSub(x3, t1, &x3);                /* X3 = r^2 - J - 2*V */

	fpSub(v, x3, &t1);
	fpMulM(r, t1, &y3);
	fpMulM(s1, j, &t1);
	fpAdd(t1, t1, &t1);
	fpSub(y3, t1, &y3);                /* Y3 = r*(V - X3) - 2*S1*J */

	fpAdd(p.z, q.z, &z3);
	fpSqrM(z3, &z3);
	fpSub(z3, z1z1, &z3);
	fpSub(z3, z2z2, &z3);
	fpMulM(z3, h, &z3);                /* Z3 = ((Z1+Z2)^2 - Z1^2 - Z2^2)*H */

	out->x = x3; out->y = y3; out->z = z3; out->inf = false;
}

static bool
p256AffineToJac(const U256 &ax, const U256 &ay, JacPt *out)
{
	static const U256 kOne = {{ 1ULL, 0ULL, 0ULL, 0ULL }};
	if (u256Cmp(ax, kP256P) >= 0 || u256Cmp(ay, kP256P) >= 0) return false;
	fpToMont(ax, &out->x);
	fpToMont(ay, &out->y);
	fpToMont(kOne, &out->z);
	out->inf = false;
	return true;
}

static bool
p256JacToAffine(const JacPt &p, U256 *ax, U256 *ay)
{
	if (p.inf || u256IsZero(p.z)) return false;
	U256 zInv, zInv2, zInv3, xm, ym;
	fpPowM(p.z, kP256InvExp, &zInv);
	fpSqrM(zInv, &zInv2);
	fpMulM(zInv2, zInv, &zInv3);
	fpMulM(p.x, zInv2, &xm);
	fpMulM(p.y, zInv3, &ym);
	fpFromMont(xm, ax);
	fpFromMont(ym, ay);
	return true;
}

static bool
p256IsOnCurve(const U256 &ax, const U256 &ay)
{
	if (u256Cmp(ax, kP256P) >= 0 || u256Cmp(ay, kP256P) >= 0) return false;
	U256 xm, ym, bm, lhs, rhs, x3, threeX;
	fpToMont(ax, &xm);
	fpToMont(ay, &ym);
	fpToMont(kP256B, &bm);
	fpSqrM(ym, &lhs);
	fpSqrM(xm, &x3);
	fpMulM(x3, xm, &x3);
	fpAdd(xm, xm, &threeX);
	fpAdd(threeX, xm, &threeX);
	fpSub(x3, threeX, &rhs);
	fpAdd(rhs, bm, &rhs);
	return u256Cmp(lhs, rhs) == 0;
}

static void
p256ScalarMul(const U256 &k, const JacPt &base, JacPt *out)
{
	JacPt acc;
	memset(&acc, 0, sizeof(acc));
	acc.inf = true;
	for (int bit = 255; bit >= 0; --bit) {
		p256Double(acc, &acc);
		if (((k.w[bit / 64] >> (bit % 64)) & 1ULL) != 0ULL) {
			p256Add(acc, base, &acc);
		}
	}
	*out = acc;
}

/* IEEE 802.11-2020 §12.7.1.7.2 KDF-Hash-Length (SHA-256) for 256 or 512 bits. */
static void
saeKdfSha256(const uint8_t key[32], const char *label,
    const uint8_t *context, uint32_t contextLen,
    uint8_t *out, uint32_t outBits)
{
	uint32_t labelLen = (uint32_t)strlen(label);
	uint32_t iters = (outBits + 255u) / 256u;
	uint8_t msg[128];
	uint32_t pos = 0u;
	if (2u + labelLen + contextLen + 2u > sizeof(msg)) return;
	for (uint16_t ctr = 1u; ctr <= (uint16_t)iters; ++ctr) {
		pos = 0u;
		saePutLe16(msg + pos, ctr); pos += 2u;
		memcpy(msg + pos, label, labelLen); pos += labelLen;
		if (contextLen > 0u) { memcpy(msg + pos, context, contextLen); pos += contextLen; }
		saePutLe16(msg + pos, (uint16_t)outBits); pos += 2u;
		ioQcomWpaHmacSha256(key, 32u, msg, pos, out + (uint32_t)(ctr - 1u) * 32u);
	}
	saeZeroMem(msg, sizeof(msg));
}

/* Reduce a 32-byte random buffer into scalar in [2, r - 1]. */
static bool
saeScalarFromEntropy(const uint8_t ent[32], U256 *out)
{
	static const U256 kOne = {{ 1ULL, 0ULL, 0ULL, 0ULL }};
	static const U256 kTwo = {{ 2ULL, 0ULL, 0ULL, 0ULL }};
	U256 v;
	u256FromBe(ent, &v);
	/* Reduce mod r: since r > 2^255, at most one subtraction brings v < r. */
	if (u256Cmp(v, kP256R) >= 0) {
		(void)u256SubRaw(v, kP256R, &v);
	}
	if (u256Cmp(v, kTwo) < 0) {
		modAdd(v, kTwo, kP256R, &v);
		if (u256Cmp(v, kOne) <= 0) return false;
	}
	*out = v;
	return true;
}

static bool
saeIsValidPeerScalar(const U256 &s)
{
	static const U256 kOne = {{ 1ULL, 0ULL, 0ULL, 0ULL }};
	return u256Cmp(s, kOne) > 0 && u256Cmp(s, kP256R) < 0;
}

} /* namespace */

bool
ioQcomSaeDerivePweP256(const uint8_t staMac[6], const uint8_t apBssid[6],
    const uint8_t *passphrase, uint32_t passLen,
    uint8_t outPweX[32], uint8_t outPweY[32])
{
	if (!staMac || !apBssid || !passphrase || passLen == 0u || passLen > 63u ||
	    !outPweX || !outPweY) {
		return false;
	}
	uint8_t addrs[12];
	if (memcmp(staMac, apBssid, 6u) >= 0) {
		memcpy(addrs + 0u, staMac, 6u);
		memcpy(addrs + 6u, apBssid, 6u);
	} else {
		memcpy(addrs + 0u, apBssid, 6u);
		memcpy(addrs + 6u, staMac, 6u);
	}

	uint8_t pwdMsg[64];
	memcpy(pwdMsg, passphrase, passLen);

	U256 bm;
	fpToMont(kP256B, &bm);

	bool found = false;
	U256 foundX = {{ 0, 0, 0, 0 }}, foundY = {{ 0, 0, 0, 0 }};
	uint8_t pwdSeed[32], pwdVal[32];

	/* Run fixed 40 iterations (RFC 7664 §3.2.1 constant-count loop) to resist timing leaks. */
	for (uint32_t ctr = 1u; ctr <= 40u; ++ctr) {
		pwdMsg[passLen] = (uint8_t)ctr;
		ioQcomWpaHmacSha256(addrs, 12u, pwdMsg, passLen + 1u, pwdSeed);
		saeKdfSha256(pwdSeed, "SAE Hunting and Pecking", kP256PBe, 32u, pwdVal, 256u);

		U256 x;
		u256FromBe(pwdVal, &x);
		if (u256Cmp(x, kP256P) >= 0) continue;

		/* Compute rhs = x^3 - 3*x + b (mod p) in Montgomery domain. */
		U256 xm, x3, threeX, rhsM, yM, y2M, y;
		fpToMont(x, &xm);
		fpSqrM(xm, &x3);
		fpMulM(x3, xm, &x3);
		fpAdd(xm, xm, &threeX);
		fpAdd(threeX, xm, &threeX);
		fpSub(x3, threeX, &rhsM);
		fpAdd(rhsM, bm, &rhsM);

		/* Square root via y = rhs^((p+1)/4) mod p; valid QR iff y^2 == rhs. */
		fpPowM(rhsM, kP256SqrtExp, &yM);
		fpSqrM(yM, &y2M);
		if (u256Cmp(y2M, rhsM) == 0 && !u256IsZero(yM)) {
			fpFromMont(yM, &y);
			uint64_t wantOdd = (uint64_t)(pwdSeed[31] & 1u);
			if ((y.w[0] & 1ULL) != wantOdd) {
				U256 negY;
				(void)u256SubRaw(kP256P, y, &negY);
				y = negY;
			}
			if (!found) {
				foundX = x;
				foundY = y;
				found = true;
			}
		}
	}

	saeZeroMem(pwdMsg, sizeof(pwdMsg));
	saeZeroMem(pwdSeed, sizeof(pwdSeed));
	saeZeroMem(pwdVal, sizeof(pwdVal));

	if (!found || !p256IsOnCurve(foundX, foundY)) return false;
	u256ToBe(foundX, outPweX);
	u256ToBe(foundY, outPweY);
	return true;
}

bool
ioQcomSaePrepareCommit(WcnSaeState *st,
    const uint8_t staMac[6], const uint8_t apBssid[6],
    const uint8_t *passphrase, uint32_t passLen,
    const uint8_t randEntropy32[32], const uint8_t maskEntropy32[32])
{
	if (!st || !staMac || !apBssid || !passphrase || !randEntropy32 || !maskEntropy32) {
		return false;
	}
	ioQcomSaeZeroState(st);
	memcpy(st->staMac, staMac, 6u);
	memcpy(st->apBssid, apBssid, 6u);

	if (!ioQcomSaeDerivePweP256(staMac, apBssid, passphrase, passLen, st->pweX, st->pweY)) {
		return false;
	}
	st->pweReady = true;

	U256 randS, maskS, ownS;
	if (!saeScalarFromEntropy(randEntropy32, &randS) ||
	    !saeScalarFromEntropy(maskEntropy32, &maskS)) {
		ioQcomSaeZeroState(st);
		return false;
	}
	modAdd(randS, maskS, kP256R, &ownS);
	if (!saeIsValidPeerScalar(ownS)) {
		static const U256 kTwo = {{ 2ULL, 0ULL, 0ULL, 0ULL }};
		modAdd(maskS, kTwo, kP256R, &maskS);
		modAdd(randS, maskS, kP256R, &ownS);
		if (!saeIsValidPeerScalar(ownS)) {
			ioQcomSaeZeroState(st);
			return false;
		}
	}

	/* element = (-mask) * PWE = -(mask * PWE) = (x, p - y). */
	U256 px, py, ex, ey;
	u256FromBe(st->pweX, &px);
	u256FromBe(st->pweY, &py);
	JacPt pweJ, elemJ;
	if (!p256AffineToJac(px, py, &pweJ)) {
		ioQcomSaeZeroState(st);
		return false;
	}
	p256ScalarMul(maskS, pweJ, &elemJ);
	if (!p256JacToAffine(elemJ, &ex, &ey) || u256IsZero(ey)) {
		ioQcomSaeZeroState(st);
		return false;
	}
	U256 negEy;
	(void)u256SubRaw(kP256P, ey, &negEy);
	if (!p256IsOnCurve(ex, negEy)) {
		ioQcomSaeZeroState(st);
		return false;
	}

	u256ToBe(randS, st->randScalar);
	u256ToBe(maskS, st->maskScalar);
	u256ToBe(ownS,  st->ownScalar);
	u256ToBe(ex,    st->ownElemX);
	u256ToBe(negEy, st->ownElemY);
	st->sendConfirm = 1u;
	st->commitReady = true;
	return true;
}

bool
ioQcomSaeProcessPeerCommit(WcnSaeState *st,
    const uint8_t peerScalar[32], const uint8_t peerElemX[32], const uint8_t peerElemY[32])
{
	if (!st || !st->commitReady || !peerScalar || !peerElemX || !peerElemY) {
		return false;
	}
	/* Reject reflection attack (RFC 7664 §3.4 / IEEE 802.11-2020 §12.4.8.6.4). */
	if (saeConstTimeEq(peerScalar, st->ownScalar, 32u) &&
	    saeConstTimeEq(peerElemX,  st->ownElemX,  32u) &&
	    saeConstTimeEq(peerElemY,  st->ownElemY,  32u)) {
		return false;
	}

	U256 ps, pex, pey, px, py, randS, ownS;
	u256FromBe(peerScalar, &ps);
	u256FromBe(peerElemX,  &pex);
	u256FromBe(peerElemY,  &pey);
	if (!saeIsValidPeerScalar(ps) || !p256IsOnCurve(pex, pey)) {
		return false;
	}

	u256FromBe(st->pweX, &px);
	u256FromBe(st->pweY, &py);
	u256FromBe(st->randScalar, &randS);
	u256FromBe(st->ownScalar,  &ownS);

	/* K = rand * (peer_scalar * PWE + peer_element). */
	JacPt pweJ, peerElemJ, term1, sumPt, kPt;
	if (!p256AffineToJac(px, py, &pweJ) || !p256AffineToJac(pex, pey, &peerElemJ)) {
		return false;
	}
	p256ScalarMul(ps, pweJ, &term1);
	p256Add(term1, peerElemJ, &sumPt);
	if (sumPt.inf) return false;
	p256ScalarMul(randS, sumPt, &kPt);

	U256 kx, ky;
	if (!p256JacToAffine(kPt, &kx, &ky)) return false;

	uint8_t kBe[32], zeroKey[32], keyseed[32], scalarSumBe[32], kckPmk[64];
	u256ToBe(kx, kBe);
	memset(zeroKey, 0, sizeof(zeroKey));
	ioQcomWpaHmacSha256(zeroKey, 32u, kBe, 32u, keyseed);

	U256 scalarSum;
	modAdd(ownS, ps, kP256R, &scalarSum);
	u256ToBe(scalarSum, scalarSumBe);

	saeKdfSha256(keyseed, "SAE KCK and PMK", scalarSumBe, 32u, kckPmk, 512u);

	memcpy(st->peerScalar, peerScalar, 32u);
	memcpy(st->peerElemX,  peerElemX,  32u);
	memcpy(st->peerElemY,  peerElemY,  32u);
	memcpy(st->kck,        kckPmk + 0u,  32u);
	memcpy(st->pmk,        kckPmk + 32u, 32u);
	memcpy(st->pmkid,      scalarSumBe,  16u);
	st->keysReady = true;

	saeZeroMem(kBe, sizeof(kBe));
	saeZeroMem(keyseed, sizeof(keyseed));
	saeZeroMem(scalarSumBe, sizeof(scalarSumBe));
	saeZeroMem(kckPmk, sizeof(kckPmk));
	return true;
}

bool
ioQcomSaeComputeConfirm(const WcnSaeState *st, bool isOwn,
    uint16_t sendConfirm, uint8_t outConfirm32[32])
{
	if (!st || !st->keysReady || !outConfirm32) return false;
	/* confirm = HMAC-SHA256(KCK, send_confirm(2 LE) || s1(32) || e1(64) || s2(32) || e2(64)) = 194 B. */
	uint8_t msg[194];
	saePutLe16(msg + 0u, sendConfirm);
	if (isOwn) {
		memcpy(msg +   2u, st->ownScalar,  32u);
		memcpy(msg +  34u, st->ownElemX,   32u);
		memcpy(msg +  66u, st->ownElemY,   32u);
		memcpy(msg +  98u, st->peerScalar, 32u);
		memcpy(msg + 130u, st->peerElemX,  32u);
		memcpy(msg + 162u, st->peerElemY,  32u);
	} else {
		memcpy(msg +   2u, st->peerScalar, 32u);
		memcpy(msg +  34u, st->peerElemX,  32u);
		memcpy(msg +  66u, st->peerElemY,  32u);
		memcpy(msg +  98u, st->ownScalar,  32u);
		memcpy(msg + 130u, st->ownElemX,   32u);
		memcpy(msg + 162u, st->ownElemY,   32u);
	}
	ioQcomWpaHmacSha256(st->kck, 32u, msg, (uint32_t)sizeof(msg), outConfirm32);
	saeZeroMem(msg, sizeof(msg));
	return true;
}

bool
ioQcomSaeVerifyPeerConfirm(const WcnSaeState *st,
    uint16_t peerSendConfirm, const uint8_t peerConfirm32[32])
{
	if (!st || !st->keysReady || !peerConfirm32) return false;
	uint8_t expect[32];
	if (!ioQcomSaeComputeConfirm(st, false, peerSendConfirm, expect)) return false;
	bool ok = saeConstTimeEq(expect, peerConfirm32, 32u);
	saeZeroMem(expect, sizeof(expect));
	return ok;
}

void
ioQcomSaeZeroState(WcnSaeState *st)
{
	if (!st) return;
	saeZeroMem((volatile uint8_t *)st, sizeof(*st));
}

bool
ioQcomSaeBuildCommitFrame(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    const WcnSaeState *st, const uint8_t *antiClogToken, uint32_t tokenLen,
    uint8_t *out, uint32_t cap, uint32_t *lenOut)
{
	if (!da || !sa || !st || !st->commitReady || !out || !lenOut || tokenLen > 64u ||
	    (tokenLen > 0u && !antiClogToken)) {
		return false;
	}
	uint32_t total = 30u + 2u + tokenLen + 96u;
	if (total > cap) return false;
	memset(out, 0, 30u);
	out[0] = 0xb0u; /* Authentication */
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	saePutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	saePutLe16(out + 24u, kWpaAuthAlgSae);
	saePutLe16(out + 26u, kWpaSaeSeqCommit);
	saePutLe16(out + 28u, kWpaStatusSuccess);

	uint32_t pos = 30u;
	saePutLe16(out + pos, kWpaSaeGroupP256); pos += 2u;
	if (tokenLen > 0u) {
		memcpy(out + pos, antiClogToken, tokenLen);
		pos += tokenLen;
	}
	memcpy(out + pos, st->ownScalar, 32u); pos += 32u;
	memcpy(out + pos, st->ownElemX,  32u); pos += 32u;
	memcpy(out + pos, st->ownElemY,  32u); pos += 32u;
	*lenOut = pos;
	return true;
}

bool
ioQcomSaeBuildConfirmFrame(const uint8_t da[6], const uint8_t sa[6], uint16_t seqNum,
    const WcnSaeState *st, uint8_t *out, uint32_t cap, uint32_t *lenOut)
{
	if (!da || !sa || !st || !st->keysReady || !out || !lenOut || cap < 64u) {
		return false;
	}
	uint8_t confirm[32];
	if (!ioQcomSaeComputeConfirm(st, true, st->sendConfirm, confirm)) return false;

	memset(out, 0, 30u);
	out[0] = 0xb0u;
	out[1] = 0x00u;
	memcpy(out +  4u, da, 6u);
	memcpy(out + 10u, sa, 6u);
	memcpy(out + 16u, da, 6u);
	saePutLe16(out + 22u, (uint16_t)((seqNum & 0x0fffu) << 4));
	saePutLe16(out + 24u, kWpaAuthAlgSae);
	saePutLe16(out + 26u, kWpaSaeSeqConfirm);
	saePutLe16(out + 28u, kWpaStatusSuccess);

	saePutLe16(out + 30u, st->sendConfirm);
	memcpy(out + 32u, confirm, 32u);
	saeZeroMem(confirm, sizeof(confirm));
	*lenOut = 64u;
	return true;
}

bool
ioQcomSaeParseAuthFrame(const uint8_t *frame, uint32_t frameLen,
    const uint8_t expectBssid[6], WcnSaeParsedAuth *out)
{
	if (!frame || frameLen < 30u || !out) return false;
	uint8_t fc0 = frame[0];
	if (((fc0 >> 2) & 0x3u) != 0u || ((fc0 >> 4) & 0xfu) != 11u) return false;
	if (expectBssid && memcmp(frame + 16u, expectBssid, 6u) != 0) return false;

	memset(out, 0, sizeof(*out));
	out->authAlg = saeLe16(frame + 24u);
	out->authSeq = saeLe16(frame + 26u);
	out->status  = saeLe16(frame + 28u);
	if (out->authAlg != kWpaAuthAlgSae) return true;

	const uint8_t *body = frame + 30u;
	uint32_t bodyLen = frameLen - 30u;
	if (out->authSeq == kWpaSaeSeqCommit) {
		if (bodyLen < 2u) return false;
		out->groupId = saeLe16(body + 0u);
		if (out->groupId != kWpaSaeGroupP256) return false;
		if (out->status == kWpaStatusAntiCloggingReq) {
			uint32_t tlen = bodyLen - 2u;
			if (tlen == 0u || tlen > sizeof(out->token)) return false;
			memcpy(out->token, body + 2u, tlen);
			out->tokenLen = tlen;
			out->hasAntiClogToken = true;
			return true;
		}
		if (out->status == kWpaStatusSuccess && bodyLen >= 2u + 96u) {
			memcpy(out->peerScalar, body +  2u, 32u);
			memcpy(out->peerElemX,  body + 34u, 32u);
			memcpy(out->peerElemY,  body + 66u, 32u);
			out->hasCommit = true;
			return true;
		}
		return true;
	}
	if (out->authSeq == kWpaSaeSeqConfirm && out->status == kWpaStatusSuccess) {
		if (bodyLen < 34u) return false;
		out->peerSendConfirm = saeLe16(body + 0u);
		memcpy(out->peerConfirm, body + 2u, 32u);
		out->hasConfirm = true;
		return true;
	}
	return true;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM || !KERNEL */
