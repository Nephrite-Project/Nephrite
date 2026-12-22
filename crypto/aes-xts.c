/*
 * XTS (IEEE 1619) with AES, for the pages that emulated firmware encrypts
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "crypto/aes-xts.h"

void aes_xts(const AES_KEY *key, const AES_KEY *tweak_key,
             const uint8_t number[AES_BLOCK_SIZE], uint8_t *data, size_t len,
             bool encrypt)
{
    uint8_t t[AES_BLOCK_SIZE];

    assert(len % AES_BLOCK_SIZE == 0);
    AES_encrypt(number, t, tweak_key);
    for (size_t i = 0; i < len; i += AES_BLOCK_SIZE) {
        uint64_t lo = ldq_le_p(t), hi = ldq_le_p(t + 8);
        uint8_t block[AES_BLOCK_SIZE];

        for (int k = 0; k < AES_BLOCK_SIZE; k++) {
            block[k] = data[i + k] ^ t[k];
        }
        if (encrypt) {
            AES_encrypt(block, block, key);
        } else {
            AES_decrypt(block, block, key);
        }
        for (int k = 0; k < AES_BLOCK_SIZE; k++) {
            data[i + k] = block[k] ^ t[k];
        }
        stq_le_p(t, lo << 1 ^ (hi >> 63 ? 0x87 : 0));
        stq_le_p(t + 8, hi << 1 | lo >> 63);
    }
}
