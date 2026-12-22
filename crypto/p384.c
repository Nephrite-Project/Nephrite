/*
 * NIST P-384: ECDSA and ECDH, for the keys of emulated firmware
 *
 * The curve is that of NIST SP 800-186, 3.2.1.4, and the signatures are those
 * of FIPS 186-5, 6.4.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/guest-random.h"
#include "crypto/p384.h"

#define CURVE_BITS 384
typedef P384Point CurvePoint;

#include "nist-curve.c.inc"

static Field fp = { .m = { {
    0x00000000ffffffffULL, 0xffffffff00000000ULL, 0xfffffffffffffffeULL,
    0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL,
} } };
static Field fn = { .m = { {
    0xecec196accc52973ULL, 0x581a0db248b0a77aULL, 0xc7634d81f4372ddfULL,
    0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL,
} } };
static const Num curve_b = { {
    0x2a85c8edd3ec2aefULL, 0xc656398d8a2ed19dULL, 0x0314088f5013875aULL,
    0x181d9c6efe814112ULL, 0x988e056be3f82d19ULL, 0xb3312fa7e23ee7e4ULL,
} };
static const CurvePoint curve_base = {
    .x = {
        0xaa, 0x87, 0xca, 0x22, 0xbe, 0x8b, 0x05, 0x37, 0x8e, 0xb1, 0xc7, 0x1e,
        0xf3, 0x20, 0xad, 0x74, 0x6e, 0x1d, 0x3b, 0x62, 0x8b, 0xa7, 0x9b, 0x98,
        0x59, 0xf7, 0x41, 0xe0, 0x82, 0x54, 0x2a, 0x38, 0x55, 0x02, 0xf2, 0x5d,
        0xbf, 0x55, 0x29, 0x6c, 0x3a, 0x54, 0x5e, 0x38, 0x72, 0x76, 0x0a, 0xb7,
    },
    .y = {
        0x36, 0x17, 0xde, 0x4a, 0x96, 0x26, 0x2c, 0x6f, 0x5d, 0x9e, 0x98, 0xbf,
        0x92, 0x92, 0xdc, 0x29, 0xf8, 0xf4, 0x1d, 0xbd, 0x28, 0x9a, 0x14, 0x7c,
        0xe9, 0xda, 0x31, 0x13, 0xb5, 0xf0, 0xb8, 0xc0, 0x0a, 0x60, 0xb1, 0xce,
        0x1d, 0x7e, 0x81, 0x9d, 0x7a, 0x43, 0x1d, 0x7c, 0x90, 0xea, 0x0e, 0x5f,
    },
};

void p384_private(const uint8_t seed[P384_BYTES], uint8_t d[P384_BYTES])
{
    curve_private(seed, d);
}

void p384_public(const uint8_t d[P384_BYTES], P384Point *q)
{
    curve_public(d, q);
}

void p384_sign(const uint8_t d[P384_BYTES], const uint8_t digest[P384_BYTES],
               uint8_t r[P384_BYTES], uint8_t s[P384_BYTES])
{
    Num z, key, x, t;
    Jacobian g;

    curve_init();
    point_load(&curve_base, &g);
    t = mod_reduce(&fn, num_load(digest));
    z = mod_enter(&fn, &t);
    t = num_load(d);
    key = mod_enter(&fn, &t);
    for (;;) {
        uint8_t seed[P384_BYTES];
        Jacobian p;
        Num k;

        qemu_guest_getrandom_nofail(seed, sizeof(seed));
        k = mod_reduce(&fn, num_load(seed));
        p = point_mul(&k, &g);
        if (!point_affine(&p, &x, NULL)) {
            continue;
        }
        x = mod_reduce(&fn, x);
        if (num_zero(&x)) {
            continue;
        }
        /* s = (z + r d) / k */
        t = mod_enter(&fn, &x);
        t = mod_mul(&fn, &t, &key);
        t = mod_add(&fn, &t, &z);
        k = mod_enter(&fn, &k);
        k = mod_inv(&fn, &k);
        t = mod_mul(&fn, &t, &k);
        if (num_zero(&t)) {
            continue;
        }
        t = mod_leave(&fn, &t);
        num_store(r, &x);
        num_store(s, &t);
        return;
    }
}

bool p384_verify(const P384Point *q, const uint8_t digest[P384_BYTES],
                 const uint8_t r[P384_BYTES], const uint8_t s[P384_BYTES])
{
    Num rn = num_load(r), sn = num_load(s), w, u1, u2, x, t;
    Jacobian g, p, a, b;

    curve_init();
    if (num_zero(&rn) || num_zero(&sn) || !num_less(&rn, &fn.m) ||
        !num_less(&sn, &fn.m) || !point_load(q, &p)) {
        return false;
    }
    point_load(&curve_base, &g);
    w = mod_enter(&fn, &sn);
    w = mod_inv(&fn, &w);
    /* A product with one factor in Montgomery form has left it. */
    t = mod_reduce(&fn, num_load(digest));
    u1 = mod_mul(&fn, &t, &w);
    u2 = mod_mul(&fn, &rn, &w);
    a = point_mul(&u1, &g);
    b = point_mul(&u2, &p);
    a = point_add(&a, &b);
    if (!point_affine(&a, &x, NULL)) {
        return false;
    }
    x = mod_reduce(&fn, x);
    return !memcmp(&x, &rn, sizeof(x));
}

bool p384_ecdh(const uint8_t d[P384_BYTES], const P384Point *q,
               uint8_t x[P384_BYTES])
{
    return curve_ecdh(d, q, x);
}
