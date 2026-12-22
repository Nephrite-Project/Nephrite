/*
 * A NIST curve over a prime field: the arithmetic of p384.c and p521.c
 *
 * The file that includes this defines CURVE_BITS, the size of the curve's
 * numbers, and CurvePoint, then gives the curve itself in fp, fn, curve_b, and
 * curve_base. Numbers modulo a prime are in Montgomery form, points in Jacobian
 * coordinates, with Z zero for the point at infinity.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/host-utils.h"

#define LIMBS DIV_ROUND_UP(CURVE_BITS, 64)
#define CURVE_BYTES DIV_ROUND_UP(CURVE_BITS, 8)

/* The least significant limb first. */
typedef struct Num {
    uint64_t l[LIMBS];
} Num;

typedef struct Field {
    Num m;
    /* -1 / m modulo 2^64, and R and R^2 modulo m, with R 2^(LIMBS * 64). */
    uint64_t inv;
    Num one;
    Num rr;
} Field;

typedef struct Jacobian {
    Num x, y, z;
} Jacobian;

/* The field's prime, and the order of the group. */
static Field fp, fn;
static const Num curve_b;
static const CurvePoint curve_base;

static Num num_load(const uint8_t *be)
{
    Num n = { { 0 } };

    for (int i = 0; i < CURVE_BYTES; i++) {
        n.l[i / 8] |= (uint64_t)be[CURVE_BYTES - 1 - i] << (i % 8 * 8);
    }
    return n;
}

static void num_store(uint8_t *be, const Num *n)
{
    for (int i = 0; i < CURVE_BYTES; i++) {
        be[CURVE_BYTES - 1 - i] = n->l[i / 8] >> (i % 8 * 8);
    }
}

static bool num_zero(const Num *n)
{
    uint64_t any = 0;

    for (int i = 0; i < LIMBS; i++) {
        any |= n->l[i];
    }
    return !any;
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

static bool num_add(Num *r, const Num *a, const Num *b)
{
    bool carry = false;

    for (int i = 0; i < LIMBS; i++) {
        r->l[i] = uadd64_carry(a->l[i], b->l[i], &carry);
    }
    return carry;
}

static bool num_sub(Num *r, const Num *a, const Num *b)
{
    bool borrow = false;

    for (int i = 0; i < LIMBS; i++) {
        r->l[i] = usub64_borrow(a->l[i], b->l[i], &borrow);
    }
    return borrow;
}

static Num mod_add(const Field *f, const Num *a, const Num *b)
{
    Num r;

    if (num_add(&r, a, b) || !num_less(&r, &f->m)) {
        num_sub(&r, &r, &f->m);
    }
    return r;
}

static Num mod_sub(const Field *f, const Num *a, const Num *b)
{
    Num r;

    if (num_sub(&r, a, b)) {
        num_add(&r, &r, &f->m);
    }
    return r;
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

/* A times B over R. */
static Num mod_mul(const Field *f, const Num *a, const Num *b)
{
    uint64_t t[LIMBS + 2] = { 0 };
    Num r;

    for (int i = 0; i < LIMBS; i++) {
        uint64_t c = 0, q;

        for (int j = 0; j < LIMBS; j++) {
            c = mul_add(&t[j], a->l[j], b->l[i], c);
        }
        t[LIMBS + 1] = uadd64_overflow(t[LIMBS], c, &t[LIMBS]);
        q = t[0] * f->inv;
        c = 0;
        for (int j = 0; j < LIMBS; j++) {
            c = mul_add(&t[j], q, f->m.l[j], c);
        }
        t[LIMBS + 1] += uadd64_overflow(t[LIMBS], c, &t[LIMBS]);
        memmove(t, t + 1, (LIMBS + 1) * sizeof(t[0]));
        t[LIMBS + 1] = 0;
    }
    memcpy(r.l, t, sizeof(r.l));
    if (t[LIMBS] || !num_less(&r, &f->m)) {
        num_sub(&r, &r, &f->m);
    }
    return r;
}

static Num mod_sqr(const Field *f, const Num *a)
{
    return mod_mul(f, a, a);
}

/* 1 / A, as A to the power of m - 2. */
static Num mod_inv(const Field *f, const Num *a)
{
    const Num two = { { 2 } };
    Num e, r = f->one;

    num_sub(&e, &f->m, &two);
    for (int i = LIMBS * 64 - 1; i >= 0; i--) {
        r = mod_sqr(f, &r);
        if (e.l[i / 64] >> (i % 64) & 1) {
            r = mod_mul(f, &r, a);
        }
    }
    return r;
}

static Num mod_enter(const Field *f, const Num *a)
{
    return mod_mul(f, a, &f->rr);
}

static Num mod_leave(const Field *f, const Num *a)
{
    const Num one = { { 1 } };

    return mod_mul(f, a, &one);
}

static Num mod_reduce(const Field *f, Num a)
{
    if (!num_less(&a, &f->m)) {
        num_sub(&a, &a, &f->m);
    }
    return a;
}

static void field_init(Field *f)
{
    Num r = { { 1 } };
    uint64_t inv = 1;

    if (f->inv) {
        return;
    }
    for (int i = 0; i < 6; i++) {
        inv *= 2 - f->m.l[0] * inv;
    }
    for (int i = 0; i < LIMBS * 64 * 2; i++) {
        if (i == LIMBS * 64) {
            f->one = r;
        }
        r = mod_add(f, &r, &r);
    }
    f->rr = r;
    f->inv = -inv;
}

static void curve_init(void)
{
    field_init(&fp);
    field_init(&fn);
}

static Jacobian point_double(const Jacobian *p)
{
    Num delta = mod_sqr(&fp, &p->z);
    Num gamma = mod_sqr(&fp, &p->y);
    Num beta = mod_mul(&fp, &p->x, &gamma);
    Num a = mod_sub(&fp, &p->x, &delta), b = mod_add(&fp, &p->x, &delta);
    Num alpha, beta4, t;
    Jacobian r;

    /* 3 (X - Z^2) (X + Z^2), as the curve's a is -3 */
    t = mod_mul(&fp, &a, &b);
    alpha = mod_add(&fp, &t, &t);
    alpha = mod_add(&fp, &alpha, &t);

    t = mod_add(&fp, &beta, &beta);
    beta4 = mod_add(&fp, &t, &t);
    t = mod_add(&fp, &beta4, &beta4);
    r.x = mod_sqr(&fp, &alpha);
    r.x = mod_sub(&fp, &r.x, &t);

    t = mod_add(&fp, &p->y, &p->z);
    t = mod_sqr(&fp, &t);
    t = mod_sub(&fp, &t, &gamma);
    r.z = mod_sub(&fp, &t, &delta);

    t = mod_sub(&fp, &beta4, &r.x);
    r.y = mod_mul(&fp, &alpha, &t);
    t = mod_sqr(&fp, &gamma);
    for (int i = 0; i < 3; i++) {
        t = mod_add(&fp, &t, &t);
    }
    r.y = mod_sub(&fp, &r.y, &t);
    return r;
}

static Jacobian point_add(const Jacobian *p, const Jacobian *q)
{
    Num z1, z2, u1, u2, s1, s2, h, r, h2, h3, v, t;
    Jacobian o;

    if (num_zero(&p->z)) {
        return *q;
    }
    if (num_zero(&q->z)) {
        return *p;
    }
    z1 = mod_sqr(&fp, &p->z);
    z2 = mod_sqr(&fp, &q->z);
    u1 = mod_mul(&fp, &p->x, &z2);
    u2 = mod_mul(&fp, &q->x, &z1);
    t = mod_mul(&fp, &z2, &q->z);
    s1 = mod_mul(&fp, &p->y, &t);
    t = mod_mul(&fp, &z1, &p->z);
    s2 = mod_mul(&fp, &q->y, &t);
    h = mod_sub(&fp, &u2, &u1);
    r = mod_sub(&fp, &s2, &s1);
    if (num_zero(&h)) {
        return num_zero(&r) ? point_double(p) : (Jacobian) { 0 };
    }
    h2 = mod_sqr(&fp, &h);
    h3 = mod_mul(&fp, &h2, &h);
    v = mod_mul(&fp, &u1, &h2);

    o.x = mod_sqr(&fp, &r);
    o.x = mod_sub(&fp, &o.x, &h3);
    o.x = mod_sub(&fp, &o.x, &v);
    o.x = mod_sub(&fp, &o.x, &v);
    t = mod_sub(&fp, &v, &o.x);
    o.y = mod_mul(&fp, &r, &t);
    t = mod_mul(&fp, &s1, &h3);
    o.y = mod_sub(&fp, &o.y, &t);
    o.z = mod_mul(&fp, &p->z, &q->z);
    o.z = mod_mul(&fp, &o.z, &h);
    return o;
}

static Jacobian point_mul(const Num *k, const Jacobian *p)
{
    Jacobian r = { 0 };

    for (int i = LIMBS * 64 - 1; i >= 0; i--) {
        r = point_double(&r);
        if (k->l[i / 64] >> (i % 64) & 1) {
            r = point_add(&r, p);
        }
    }
    return r;
}

/* False where the point is at infinity. */
static bool point_affine(const Jacobian *p, Num *x, Num *y)
{
    Num zi, zi2, t;

    if (num_zero(&p->z)) {
        return false;
    }
    zi = mod_inv(&fp, &p->z);
    zi2 = mod_sqr(&fp, &zi);
    t = mod_mul(&fp, &p->x, &zi2);
    *x = mod_leave(&fp, &t);
    if (y) {
        t = mod_mul(&fp, &zi2, &zi);
        t = mod_mul(&fp, &p->y, &t);
        *y = mod_leave(&fp, &t);
    }
    return true;
}

/* False where the point is not on the curve. */
static bool point_load(const CurvePoint *q, Jacobian *p)
{
    Num x = num_load(q->x), y = num_load(q->y), b, l, r;

    if (!num_less(&x, &fp.m) || !num_less(&y, &fp.m)) {
        return false;
    }
    p->x = mod_enter(&fp, &x);
    p->y = mod_enter(&fp, &y);
    p->z = fp.one;
    b = mod_enter(&fp, &curve_b);

    /* y^2 = x^3 - 3 x + b */
    l = mod_sqr(&fp, &p->y);
    r = mod_sqr(&fp, &p->x);
    for (int i = 0; i < 3; i++) {
        r = mod_sub(&fp, &r, &fp.one);
    }
    r = mod_mul(&fp, &r, &p->x);
    r = mod_add(&fp, &r, &b);
    return !memcmp(&l, &r, sizeof(l));
}

/* Reduces SEED, which has no bits past CURVE_BITS, to a private key. */
static void curve_private(const uint8_t *seed, uint8_t *d)
{
    Num k;

    curve_init();
    k = mod_reduce(&fn, num_load(seed));
    if (num_zero(&k)) {
        k.l[0] = 1;
    }
    num_store(d, &k);
}

static void curve_public(const uint8_t *d, CurvePoint *q)
{
    Num k = num_load(d), x, y;
    Jacobian g, p;

    curve_init();
    point_load(&curve_base, &g);
    p = point_mul(&k, &g);
    point_affine(&p, &x, &y);
    num_store(q->x, &x);
    num_store(q->y, &y);
}

static bool curve_ecdh(const uint8_t *d, const CurvePoint *q, uint8_t *x)
{
    Num k = num_load(d), n;
    Jacobian p;

    curve_init();
    if (!point_load(q, &p)) {
        return false;
    }
    p = point_mul(&k, &p);
    if (!point_affine(&p, &n, NULL)) {
        return false;
    }
    num_store(x, &n);
    return true;
}
