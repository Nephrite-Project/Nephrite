/*
 * Tests of the RSA code that emulated firmware uses
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "crypto/rsa-oaep.h"

/* Made with Python's cryptography: a key, and "Rail Splitter" for it. */
static const char modulus_hex[] =
    "d0156b1c4c9f6aa495047a93dc09d1088b49b43f084169ed78dc57fb711c1494"
    "d29765a9f2e082728bd175438efeab479191e05daace09f5e5ed736b5af694db"
    "d57efc6b77bc0748f96f1cee262e86acce6db35f1fc00ea9e3aa67c4a410227f"
    "e8dd787e10f4f5781834bb11dfd7c521828515635750efe25c14c05d3f17e277"
    "a151160b1b0c2db22a8b14302b122bed705feef10f71fc395ccccd075a8bbb65"
    "c164e0d3e56e365f130cc9e76fbda6dbb1826742c57de55bb01b18f7fd7b7dfe"
    "a15e0fe35d6688130f4eaa5695fbec54de3c5effffff9c6b95ccc02d1b67c820"
    "5304c50b608dc71179cb4ca087b76d3c55729fd05c0ee433b3de91de15b547c7";
static const char exponent_hex[] =
    "3e9ff39894c6f5c58ac3ca506dccd68887c32ae83d87d26592165eb4621a5d67"
    "5cea0bc2d64213807dec102ac1028c7201b1b1a0ff22fb84722ac0adf2b67b9e"
    "9de695f9921398edb1846b649141376f12c199566babd5bdf3b2f98009108211"
    "94f7f2a79e5adaf5c5f338c9ec607807d9cc4bdf960bd9e67a68146cfbec284f"
    "e5810c60f20b67c863765d9c1e960ef23fbb9b0e6d3ad4f1ea6c68395eb660fe"
    "993cdb945e772b87bb761e942e2d9586a69e2d97022ff8fb9a8bd3b81654365a"
    "30308d19f7d086e07acc678163069825be899275c765d7adc4a66f61fa0e78dc"
    "9855e75823fe7b5259dada358b04e4fcc371e1ec7bbd73c386e6f1bf23252661";
static const char cipher_hex[] =
    "711b0f2e234acde3faca2ed1a0c8b9e6095cc086db63d8e7b741e27734cb5cab"
    "1a96620b4b7206885854260813b9083182c500813b4393b584123ae14b48bbcc"
    "e132d41757402d2c299939132175eb957a7d66c7f9f0bcf31c79236ba8258ed9"
    "c8284dc3c8373cd175c669751b40aa4c2579e5f9774d0967d5b71580fdec6601"
    "065bdd687be4ab7b2ccf25ebef60dadd145a13b07799accf616335c2f131d0bc"
    "53100a8d8daca88aafd65c70b4d619a3b643b7c254c2f1ce315de7b44284cb9b"
    "113416c9bb6e9965d97e8bc1e6430170e4befcbdc81c1060033ac4fba2babd7a"
    "455d4bf1117a44e64fa81a3241e0b97f81d79c057cca8d9ac04db9c8cd6eadb5";

static void number(uint8_t out[RSA2048_BYTES], const char *hex)
{
    for (int i = 0; i < RSA2048_BYTES; i++) {
        out[i] = g_ascii_xdigit_value(hex[i * 2]) << 4 |
                 g_ascii_xdigit_value(hex[i * 2 + 1]);
    }
}

static void test_decrypt(void)
{
    static const char want[] = "Rail Splitter";
    uint8_t n[RSA2048_BYTES], d[RSA2048_BYTES], in[RSA2048_BYTES];
    uint8_t out[RSA2048_OAEP_MAX];
    size_t len;

    number(n, modulus_hex);
    number(d, exponent_hex);
    number(in, cipher_hex);
    g_assert_true(rsa2048_oaep_decrypt(n, d, in, out, &len));
    g_assert_cmpmem(out, len, want, strlen(want));

    in[RSA2048_BYTES - 1] ^= 1;
    g_assert_false(rsa2048_oaep_decrypt(n, d, in, out, &len));
    /* Not below the modulus. */
    memset(in, 0xff, sizeof(in));
    g_assert_false(rsa2048_oaep_decrypt(n, d, in, out, &len));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/crypto/rsa-oaep/decrypt", test_decrypt);
    return g_test_run();
}
