/*
 * Tests of the P-521 code that emulated firmware agrees on keys with
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "crypto/p521.h"

/* RFC 6979, A.2.7 */
static const char key[] =
    "00fad06daa62ba3b25d2fb40133da757205de67f5bb0018fee8c86e1b68c7e75ca"
    "a896eb32f1f47c70855836a6d16fcc1466f6d8fbec67db89ec0c08b0e996b83538";
static const char public_x[] =
    "01894550d0785932e00eaa23b694f213f8c3121f86dc97a04e5a7167db4e5bcd37"
    "1123d46e45db6b5d5370a7f20fb633155d38ffa16d2bd761dcac474b9a2f5023a4";
static const char public_y[] =
    "00493101c962cd4d2fddf782285e64584139c2f91b47f87ff82354d6630f746a28"
    "a0db25741b5b34a828008b22acc23f924faafbd4d33f81ea66956dfeaa2bfdfcf5";

static void number(uint8_t out[P521_BYTES], const char *hex)
{
    for (int i = 0; i < P521_BYTES; i++) {
        out[i] = g_ascii_xdigit_value(hex[i * 2]) << 4 |
                 g_ascii_xdigit_value(hex[i * 2 + 1]);
    }
}

static void test_public(void)
{
    uint8_t d[P521_BYTES], x[P521_BYTES], y[P521_BYTES];
    P521Point q;

    number(d, key);
    number(x, public_x);
    number(y, public_y);
    p521_public(d, &q);
    g_assert_cmpmem(q.x, P521_BYTES, x, P521_BYTES);
    g_assert_cmpmem(q.y, P521_BYTES, y, P521_BYTES);
}

static void test_ecdh(void)
{
    uint8_t a[P521_BYTES], b[P521_BYTES], ab[P521_BYTES], ba[P521_BYTES];
    P521Point qa, qb;

    number(a, key);
    /* Any seed makes a private key. */
    memset(ab, 0xff, sizeof(ab));
    p521_private(ab, b);
    p521_public(a, &qa);
    p521_public(b, &qb);
    g_assert_true(p521_ecdh(a, &qb, ab));
    g_assert_true(p521_ecdh(b, &qa, ba));
    g_assert_cmpmem(ab, P521_BYTES, ba, P521_BYTES);

    qb.y[P521_BYTES - 1] ^= 1;
    g_assert_false(p521_ecdh(a, &qb, ab));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/crypto/p521/public", test_public);
    g_test_add_func("/crypto/p521/ecdh", test_ecdh);
    return g_test_run();
}
