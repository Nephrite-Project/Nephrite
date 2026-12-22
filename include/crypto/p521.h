/*
 * NIST P-521: ECDH, for the keys of emulated firmware
 *
 * None of it runs in constant time, so none of it is for real secrets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QCRYPTO_P521_H
#define QCRYPTO_P521_H

#define P521_BYTES 66

/* Numbers are big-endian. */
typedef struct P521Point {
    uint8_t x[P521_BYTES];
    uint8_t y[P521_BYTES];
} P521Point;

/* Reduces SEED to a private key. */
void p521_private(const uint8_t seed[P521_BYTES], uint8_t d[P521_BYTES]);
void p521_public(const uint8_t d[P521_BYTES], P521Point *q);
/* The x coordinate of D times Q: false where Q is not on the curve. */
bool p521_ecdh(const uint8_t d[P521_BYTES], const P521Point *q,
               uint8_t x[P521_BYTES]);

#endif
