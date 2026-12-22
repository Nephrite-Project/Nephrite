/*
 * Tests of the GCM code that emulated firmware uses
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "crypto/aes-gcm.h"

/* The GCM specification's test cases 16 and 18 (McGrew, Viega, 2005). */
static const char key_hex[] =
    "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308";
static const char aad_hex[] = "feedfacedeadbeeffeedfacedeadbeefabaddad2";
static const char plain_hex[] =
    "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
    "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39";

static const struct {
    const char *iv;
    const char *cipher;
    const char *tag;
} cases[] = {
    {
        "cafebabefacedbaddecaf888",
        "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
        "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
        "76fc6ece0f4e1768cddf8853bb2d551b",
    },
    {
        "9313225df88406e555909c5aff5269aa6a7a9538534f7da1e4c303d2a318a728"
        "c3c0c95156809539fcf0e2429a6b525416aedbf5a0de6a57a637b39b",
        "5a8def2f0c9e53f1f75d7853659e2a20eeb2b22aafde6419a058ab4f6f746bf4"
        "0fc0c3b780f244452da3ebf1c5d82cdea2418997200ef82e44ae7e3f",
        "a44a8266ee1c8eb0c8b5d4cf5ae9f19a",
    },
};

static size_t bytes(uint8_t *out, const char *hex)
{
    size_t len = strlen(hex) / 2;

    for (size_t i = 0; i < len; i++) {
        out[i] = g_ascii_xdigit_value(hex[i * 2]) << 4 |
                 g_ascii_xdigit_value(hex[i * 2 + 1]);
    }
    return len;
}

static void test_vectors(void)
{
    uint8_t key[32], iv[60], aad[20], plain[60], cipher[60], data[60];
    uint8_t want[AES_GCM_TAG], tag[AES_GCM_TAG];

    g_assert_cmpint(bytes(key, key_hex), ==, sizeof(key));
    g_assert_cmpint(bytes(aad, aad_hex), ==, sizeof(aad));
    g_assert_cmpint(bytes(plain, plain_hex), ==, sizeof(plain));

    for (int i = 0; i < ARRAY_SIZE(cases); i++) {
        size_t iv_len = bytes(iv, cases[i].iv);

        g_assert_cmpint(bytes(cipher, cases[i].cipher), ==, sizeof(cipher));
        g_assert_cmpint(bytes(want, cases[i].tag), ==, sizeof(want));

        memcpy(data, plain, sizeof(data));
        aes256_gcm(key, iv, iv_len, aad, sizeof(aad), data, sizeof(data),
                   true, tag);
        g_assert_cmpmem(data, sizeof(data), cipher, sizeof(cipher));
        g_assert_cmpmem(tag, sizeof(tag), want, sizeof(want));

        aes256_gcm(key, iv, iv_len, aad, sizeof(aad), data, sizeof(data),
                   false, tag);
        g_assert_cmpmem(data, sizeof(data), plain, sizeof(plain));
        g_assert_cmpmem(tag, sizeof(tag), want, sizeof(want));

        /* Another AAD, another tag. */
        aad[0] ^= 1;
        memcpy(data, cipher, sizeof(data));
        aes256_gcm(key, iv, iv_len, aad, sizeof(aad), data, sizeof(data),
                   false, tag);
        g_assert_cmpint(memcmp(tag, want, sizeof(tag)), !=, 0);
        aad[0] ^= 1;
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/crypto/aes-gcm/vectors", test_vectors);
    return g_test_run();
}
