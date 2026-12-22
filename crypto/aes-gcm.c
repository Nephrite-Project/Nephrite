/*
 * GCM (NIST SP 800-38D) with AES-256, for the messages that guests exchange
 * with emulated firmware
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "crypto/aes.h"
#include "crypto/aes-gcm.h"

static void gcm_mul(uint8_t x[16], const uint8_t h[16])
{
    uint64_t zh = 0, zl = 0, vh = ldq_be_p(h), vl = ldq_be_p(h + 8);

    for (int i = 0; i < 128; i++) {
        uint64_t lsb = vl & 1;

        if (x[i / 8] & (0x80 >> (i % 8))) {
            zh ^= vh;
            zl ^= vl;
        }
        vl = vl >> 1 | vh << 63;
        vh = vh >> 1 ^ (lsb ? 0xe1ULL << 56 : 0);
    }
    stq_be_p(x, zh);
    stq_be_p(x + 8, zl);
}

static void gcm_hash(uint8_t y[16], const uint8_t h[16], const uint8_t *buf,
                     size_t len)
{
    while (len) {
        size_t n = MIN(len, 16);

        for (size_t i = 0; i < n; i++) {
            y[i] ^= buf[i];
        }
        gcm_mul(y, h);
        buf += n;
        len -= n;
    }
}

void aes256_gcm(const uint8_t key[32], const uint8_t *iv, size_t iv_len,
                const void *aad, size_t aad_len, void *data, size_t len,
                bool encrypt, uint8_t tag[AES_GCM_TAG])
{
    uint8_t h[16] = { 0 }, ctr[16] = { 0 }, y[16] = { 0 }, lens[16];
    uint8_t stream[16], *buf = data;
    uint32_t first;
    AES_KEY aes;

    AES_set_encrypt_key(key, 256, &aes);
    AES_encrypt(h, h, &aes);
    if (iv_len == AES_GCM_IV) {
        memcpy(ctr, iv, AES_GCM_IV);
        ctr[15] = 1;
    } else {
        gcm_hash(ctr, h, iv, iv_len);
        stq_be_p(lens, 0);
        stq_be_p(lens + 8, iv_len * 8);
        gcm_hash(ctr, h, lens, sizeof(lens));
    }
    first = ldl_be_p(ctr + 12);
    AES_encrypt(ctr, tag, &aes);

    gcm_hash(y, h, aad, aad_len);
    if (!encrypt) {
        gcm_hash(y, h, buf, len);
    }
    for (size_t i = 0; i < len; i++) {
        if (i % 16 == 0) {
            stl_be_p(ctr + 12, first + 1 + i / 16);
            AES_encrypt(ctr, stream, &aes);
        }
        buf[i] ^= stream[i % 16];
    }
    if (encrypt) {
        gcm_hash(y, h, buf, len);
    }
    stq_be_p(lens, aad_len * 8);
    stq_be_p(lens + 8, len * 8);
    gcm_hash(y, h, lens, sizeof(lens));
    for (int i = 0; i < 16; i++) {
        tag[i] ^= y[i];
    }
}
