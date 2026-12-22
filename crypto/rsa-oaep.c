/*
 * RSAES-OAEP decryption (RFC 8017, 7.1.2) with 2048-bit keys, SHA-256, and
 * no label, for the keys of emulated firmware
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "crypto/hash.h"
#include "crypto/rsa-oaep.h"

#define LIMBS (RSA2048_BYTES / 8)
#define HASH 32

/* The least significant limb first. */
typedef struct Num {
    uint64_t l[LIMBS];
} Num;

static Num num_load(const uint8_t *be)
{
    Num n;

    for (int i = 0; i < LIMBS; i++) {
        n.l[i] = ldq_be_p(be + 8 * (LIMBS - 1 - i));
    }
    return n;
}

static bool num_less(const Num *a, const Num *b)
{
    for (int i = LIMBS - 1; i >= 0; i--) {
        if (a->l[i] != b->l[i]) {
            return a->l[i] < b->l[i];
        }
    }
    return false;
}

static void num_sub(Num *r, const Num *a, const Num *b)
{
    bool borrow = false;

    for (int i = 0; i < LIMBS; i++) {
        r->l[i] = usub64_borrow(a->l[i], b->l[i], &borrow);
    }
}

/* Adds A times B to T, with a carry in and out. */
static uint64_t mul_add(uint64_t *t, uint64_t a, uint64_t b, uint64_t carry)
{
    uint64_t lo, hi;

    mulu64(&lo, &hi, a, b);
    hi += uadd64_overflow(lo, carry, &lo);
    hi += uadd64_overflow(lo, *t, t);
    return hi;
}

/* A times B over 2^2048, modulo N; INV is -1 / N modulo 2^64. */
static Num mont_mul(const Num *n, uint64_t inv, const Num *a, const Num *b)
{
    uint64_t t[LIMBS + 2] = { 0 };
    Num r;

    for (int i = 0; i < LIMBS; i++) {
        uint64_t c = 0, q;

        for (int j = 0; j < LIMBS; j++) {
            c = mul_add(&t[j], a->l[j], b->l[i], c);
        }
        t[LIMBS + 1] = uadd64_overflow(t[LIMBS], c, &t[LIMBS]);
        q = t[0] * inv;
        c = 0;
        for (int j = 0; j < LIMBS; j++) {
            c = mul_add(&t[j], q, n->l[j], c);
        }
        t[LIMBS + 1] += uadd64_overflow(t[LIMBS], c, &t[LIMBS]);
        memmove(t, t + 1, (LIMBS + 1) * sizeof(t[0]));
        t[LIMBS + 1] = 0;
    }
    memcpy(r.l, t, sizeof(r.l));
    if (t[LIMBS] || !num_less(&r, n)) {
        num_sub(&r, &r, n);
    }
    return r;
}

/* C to the power of D modulo N, which is odd and has its top bit set. */
static Num mod_exp(const Num *n, const Num *d, const Num *c)
{
    const Num one = { { 1 } };
    Num r = { { 0 } }, rr, base;
    uint64_t inv = 1;

    for (int i = 0; i < 6; i++) {
        inv *= 2 - n->l[0] * inv;
    }
    inv = -inv;
    /* 2^2048 modulo N, then, by doubling, 2^4096 */
    num_sub(&r, &r, n);
    rr = r;
    for (int i = 0; i < RSA2048_BYTES * 8; i++) {
        bool top = rr.l[LIMBS - 1] >> 63;

        for (int k = LIMBS - 1; k > 0; k--) {
            rr.l[k] = rr.l[k] << 1 | rr.l[k - 1] >> 63;
        }
        rr.l[0] <<= 1;
        if (top || !num_less(&rr, n)) {
            num_sub(&rr, &rr, n);
        }
    }
    base = mont_mul(n, inv, c, &rr);
    for (int i = RSA2048_BYTES * 8 - 1; i >= 0; i--) {
        r = mont_mul(n, inv, &r, &r);
        if (d->l[i / 64] >> (i % 64) & 1) {
            r = mont_mul(n, inv, &r, &base);
        }
    }
    return mont_mul(n, inv, &r, &one);
}

static void sha256(const void *data, size_t len, uint8_t digest[HASH])
{
    size_t size = HASH;

    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, data, len, &digest, &size,
                       &error_abort);
}

/* Applies the mask that MGF1 makes of SEED. */
static void mgf1(const uint8_t *seed, size_t seed_len, uint8_t *data,
                 size_t len)
{
    g_autofree uint8_t *in = g_malloc(seed_len + 4);
    uint8_t mask[HASH];

    memcpy(in, seed, seed_len);
    for (size_t i = 0; i < len; i++) {
        if (i % HASH == 0) {
            stl_be_p(in + seed_len, i / HASH);
            sha256(in, seed_len + 4, mask);
        }
        data[i] ^= mask[i % HASH];
    }
}

bool rsa2048_oaep_decrypt(const uint8_t n[RSA2048_BYTES],
                          const uint8_t d[RSA2048_BYTES],
                          const uint8_t in[RSA2048_BYTES],
                          uint8_t out[RSA2048_OAEP_MAX], size_t *len)
{
    Num modulus = num_load(n), exponent = num_load(d), c = num_load(in), m;
    uint8_t em[RSA2048_BYTES], none[HASH];
    uint8_t *seed = em + 1, *db = seed + HASH;
    const size_t db_len = sizeof(em) - 1 - HASH;
    size_t at = HASH;

    if (!num_less(&c, &modulus)) {
        return false;
    }
    m = mod_exp(&modulus, &exponent, &c);
    for (int i = 0; i < LIMBS; i++) {
        stq_be_p(em + 8 * (LIMBS - 1 - i), m.l[i]);
    }
    mgf1(db, db_len, seed, HASH);
    mgf1(seed, HASH, db, db_len);
    sha256("", 0, none);
    while (at < db_len && !db[at]) {
        at++;
    }
    if (em[0] || memcmp(db, none, HASH) || at == db_len || db[at] != 1) {
        return false;
    }
    *len = db_len - at - 1;
    memcpy(out, db + at + 1, *len);
    return true;
}
