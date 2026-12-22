/*
 * RSAES-OAEP decryption with 2048-bit keys, SHA-256, and no label, for the
 * keys of emulated firmware
 *
 * It does not run in constant time, so it is not for real secrets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QCRYPTO_RSA_OAEP_H
#define QCRYPTO_RSA_OAEP_H

#define RSA2048_BYTES 256
#define RSA2048_OAEP_MAX (RSA2048_BYTES - 2 * 32 - 2)

/*
 * Decrypts IN with the modulus N and the private exponent D, all big-endian.
 * False where it is not a message for that key.
 */
bool rsa2048_oaep_decrypt(const uint8_t n[RSA2048_BYTES],
                          const uint8_t d[RSA2048_BYTES],
                          const uint8_t in[RSA2048_BYTES],
                          uint8_t out[RSA2048_OAEP_MAX], size_t *len);

#endif
