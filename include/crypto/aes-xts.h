/*
 * XTS with AES, for the pages that emulated firmware encrypts
 *
 * It does not run in constant time, so it is not for real secrets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QCRYPTO_AES_XTS_H
#define QCRYPTO_AES_XTS_H

#include "crypto/aes.h"

/*
 * Encrypts or decrypts the data unit with NUMBER, of LEN bytes, whole blocks,
 * in place. KEY is for the direction, TWEAK_KEY always for encryption.
 */
void aes_xts(const AES_KEY *key, const AES_KEY *tweak_key,
             const uint8_t number[AES_BLOCK_SIZE], uint8_t *data, size_t len,
             bool encrypt);

#endif
