/*
 * Tests of the XTS code that emulated firmware uses
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "crypto/aes-xts.h"

/*
 * Made with Python's cryptography: the bytes from 80h on, by the key of the
 * bytes from 0 on, as the data unit whose number is the bytes from f0h on.
 */
static const uint8_t cipher[48] = {
    0x95, 0x1b, 0x57, 0x5f, 0x7e, 0x7c, 0xe1, 0x4b, 0x25, 0x65, 0x78, 0xb0,
    0x7d, 0x02, 0xee, 0x28, 0x37, 0x91, 0xe2, 0x01, 0xeb, 0x42, 0xb6, 0xe9,
    0xec, 0xd2, 0x51, 0x84, 0x84, 0x27, 0x1a, 0xb4, 0x24, 0x36, 0x7f, 0xec,
    0xff, 0xfb, 0x7f, 0x91, 0x5f, 0x6a, 0x78, 0x1e, 0xce, 0xe1, 0x2e, 0x67,
};

static void test_vector(void)
{
    uint8_t key[64], number[AES_BLOCK_SIZE], plain[48], data[48];
    AES_KEY encrypt, decrypt, tweak;

    for (int i = 0; i < sizeof(key); i++) {
        key[i] = i;
    }
    for (int i = 0; i < sizeof(number); i++) {
        number[i] = 0xf0 + i;
    }
    for (int i = 0; i < sizeof(plain); i++) {
        plain[i] = 0x80 + i;
    }
    AES_set_encrypt_key(key, 256, &encrypt);
    AES_set_decrypt_key(key, 256, &decrypt);
    AES_set_encrypt_key(key + 32, 256, &tweak);

    memcpy(data, plain, sizeof(data));
    aes_xts(&encrypt, &tweak, number, data, sizeof(data), true);
    g_assert_cmpmem(data, sizeof(data), cipher, sizeof(cipher));
    aes_xts(&decrypt, &tweak, number, data, sizeof(data), false);
    g_assert_cmpmem(data, sizeof(data), plain, sizeof(plain));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/crypto/aes-xts/vector", test_vector);
    return g_test_run();
}
