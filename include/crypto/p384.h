/*
 * NIST P-384: ECDSA and ECDH, for the keys of emulated firmware
 *
 * None of it runs in constant time, so none of it is for real secrets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QCRYPTO_P384_H
#define QCRYPTO_P384_H

#define P384_BYTES 48

/* Numbers are big-endian. */
typedef struct P384Point {
    uint8_t x[P384_BYTES];
    uint8_t y[P384_BYTES];
} P384Point;

/* Reduces SEED to a private key. */
void p384_private(const uint8_t seed[P384_BYTES], uint8_t d[P384_BYTES]);
void p384_public(const uint8_t d[P384_BYTES], P384Point *q);
/* Signs a SHA-384 digest with the private key D. */
void p384_sign(const uint8_t d[P384_BYTES], const uint8_t digest[P384_BYTES],
               uint8_t r[P384_BYTES], uint8_t s[P384_BYTES]);
bool p384_verify(const P384Point *q, const uint8_t digest[P384_BYTES],
                 const uint8_t r[P384_BYTES], const uint8_t s[P384_BYTES]);
/* The x coordinate of D times Q: false where Q is not on the curve. */
bool p384_ecdh(const uint8_t d[P384_BYTES], const P384Point *q,
               uint8_t x[P384_BYTES]);

#endif
