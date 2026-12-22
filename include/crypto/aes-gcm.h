/*
 * GCM with AES-256, for the messages that guests exchange with emulated
 * firmware
 *
 * It does not run in constant time, so it is not for real secrets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QCRYPTO_AES_GCM_H
#define QCRYPTO_AES_GCM_H

/* What an IV usually has. */
#define AES_GCM_IV 12
#define AES_GCM_TAG 16

/*
 * Encrypts or decrypts the LEN bytes at DATA in place. TAG is what the
 * ciphertext and the AAD have; who decrypts compares it.
 */
void aes256_gcm(const uint8_t key[32], const uint8_t *iv, size_t iv_len,
                const void *aad, size_t aad_len, void *data, size_t len,
                bool encrypt, uint8_t tag[AES_GCM_TAG]);

#endif
