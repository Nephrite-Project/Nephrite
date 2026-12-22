/*
 * Tests of the P-384 code that emulated firmware signs with
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "crypto/p384.h"

/* RFC 6979, A.2.6: the key, and the signature of "sample" with SHA-384. */
static const char key[] =
    "6b9d3dad2e1b8c1c05b19875b6659f4de23c3b667bf297ba"
    "9aa47740787137d896d5724e4c70a825f872c9ea60d2edf5";
static const char public_x[] =
    "ec3a4e415b4e19a4568618029f427fa5da9a8bc4ae92e02e"
    "06aae5286b300c64def8f0ea9055866064a254515480bc13";
static const char public_y[] =
    "8015d9b72d7d57244ea8ef9ac0c621896708a59367f9dfb9"
    "f54ca84b3f1c9db1288b231c3ae0d4fe7344fd2533264720";
static const char signature_r[] =
    "94edbb92a5ecb8aad4736e56c691916b3f88140666ce9fa7"
    "3d64c4ea95ad133c81a648152e44acf96e36dd1e80fabe46";
static const char signature_s[] =
    "99ef4aeb15f178cea1fe40db2603138f130e740a19624526"
    "203b6351d0a3a94fa329c145786e679e7b82c71a38628ac8";

static void number(uint8_t out[P384_BYTES], const char *hex)
{
    for (int i = 0; i < P384_BYTES; i++) {
        out[i] = g_ascii_xdigit_value(hex[i * 2]) << 4 |
                 g_ascii_xdigit_value(hex[i * 2 + 1]);
    }
}

static void digest(uint8_t out[P384_BYTES], const char *message)
{
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA384);
    gsize len = P384_BYTES;

    g_checksum_update(sum, (const guchar *)message, -1);
    g_checksum_get_digest(sum, out, &len);
}

static void test_public(void)
{
    uint8_t d[P384_BYTES], x[P384_BYTES], y[P384_BYTES];
    P384Point q;

    number(d, key);
    number(x, public_x);
    number(y, public_y);
    p384_public(d, &q);
    g_assert_cmpmem(q.x, P384_BYTES, x, P384_BYTES);
    g_assert_cmpmem(q.y, P384_BYTES, y, P384_BYTES);
}

static void test_verify(void)
{
    uint8_t hash[P384_BYTES], r[P384_BYTES], s[P384_BYTES];
    P384Point q;

    number(q.x, public_x);
    number(q.y, public_y);
    number(r, signature_r);
    number(s, signature_s);
    digest(hash, "sample");
    g_assert_true(p384_verify(&q, hash, r, s));

    r[P384_BYTES - 1] ^= 1;
    g_assert_false(p384_verify(&q, hash, r, s));
    r[P384_BYTES - 1] ^= 1;
    hash[0] ^= 0x80;
    g_assert_false(p384_verify(&q, hash, r, s));
    hash[0] ^= 0x80;
    /* A point that is not on the curve. */
    q.y[P384_BYTES - 1] ^= 1;
    g_assert_false(p384_verify(&q, hash, r, s));
    q.y[P384_BYTES - 1] ^= 1;
    memset(r, 0, sizeof(r));
    g_assert_false(p384_verify(&q, hash, r, s));
}

static void test_sign(void)
{
    uint8_t d[P384_BYTES], hash[P384_BYTES], r[P384_BYTES], s[P384_BYTES];
    P384Point q;

    number(d, key);
    p384_public(d, &q);
    for (int i = 0; i < 4; i++) {
        digest(hash, i & 1 ? "test" : "sample");
        p384_sign(d, hash, r, s);
        g_assert_true(p384_verify(&q, hash, r, s));
    }
}

static void test_ecdh(void)
{
    uint8_t a[P384_BYTES], b[P384_BYTES], ab[P384_BYTES], ba[P384_BYTES];
    P384Point qa, qb;

    number(a, key);
    /* Any seed makes a private key. */
    memset(ab, 0xff, sizeof(ab));
    p384_private(ab, b);
    p384_public(a, &qa);
    p384_public(b, &qb);
    g_assert_true(p384_ecdh(a, &qb, ab));
    g_assert_true(p384_ecdh(b, &qa, ba));
    g_assert_cmpmem(ab, P384_BYTES, ba, P384_BYTES);

    qb.x[0] ^= 1;
    g_assert_false(p384_ecdh(a, &qb, ab));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/crypto/p384/public", test_public);
    g_test_add_func("/crypto/p384/verify", test_verify);
    g_test_add_func("/crypto/p384/sign", test_sign);
    g_test_add_func("/crypto/p384/ecdh", test_ecdh);
    return g_test_run();
}
