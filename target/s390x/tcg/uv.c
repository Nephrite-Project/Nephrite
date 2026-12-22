/*
 * The Ultravisor of s390x Protected Virtualization, as TCG emulates it
 *
 * IBM documents the Ultravisor's interfaces by the code that uses them: the
 * calls, by Linux (arch/s390/include/asm/uv.h), and the images and requests
 * that are encrypted for it, by s390-tools (rust/pv, rust/pv_core, and, before
 * version 2.35, genprotimg). Return codes are theirs too; where they name none,
 * a general one of Linux's UVC_RC_* stands in.
 *
 * The host key comes from a constant, for anyone to know: an image that runs
 * here, and an attestation from here, show that software can make and check
 * them, and say nothing about who can read the guest.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "cpu.h"
#include "s390x-internal.h"
#include "tcg_s390x.h"
#include "cpacf.h"
#include "uv.h"
#include "accel/tcg/confidential.h"
#include "crypto/aes-gcm.h"
#include "crypto/aes-xts.h"
#include "crypto/hash.h"
#include "crypto/hmac.h"
#include "crypto/p521.h"
#include "exec/helper-proto.h"
#include "exec/target_page.h"
#include "hw/core/boards.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/ramblock.h"

#define UVC_CMD_QUI                     0x0001
#define UVC_CMD_SET_SEC_CONF_PARAMS     0x0300
#define UVC_CMD_UNPACK_IMG              0x0301
#define UVC_CMD_VERIFY_IMG              0x0302
#define UVC_CMD_SET_SHARED_ACCESS       0x1000
#define UVC_CMD_REMOVE_SHARED_ACCESS    0x1001
#define UVC_CMD_RETR_ATTEST             0x1020
#define UVC_CMD_ADD_SECRET              0x1031
#define UVC_CMD_LIST_SECRETS            0x1033
#define UVC_CMD_LOCK_SECRETS            0x1034
#define UVC_CMD_RETR_SECRET             0x1035

/* The bits of the calls in what UVC_CMD_QUI gives. */
#define BIT_UVC_CMD_QUI                     0
#define BIT_UVC_CMD_SET_SHARED_ACCESS       8
#define BIT_UVC_CMD_REMOVE_SHARED_ACCESS    9
#define BIT_UVC_CMD_RETR_ATTEST             28
#define BIT_UVC_CMD_ADD_SECRET              29
#define BIT_UVC_CMD_LIST_SECRETS            30
#define BIT_UVC_CMD_LOCK_SECRETS            31
#define BIT_UVC_CMD_RETR_SECRET             33

#define UVC_RC_EXECUTED         0x0001
#define UVC_RC_INV_CMD          0x0002
#define UVC_RC_INV_STATE        0x0003
#define UVC_RC_INV_LEN          0x0005
#define UVC_RC_MORE_DATA        0x0100

#define UVC_SHARE_RC_ADDRESS    0x0101

#define UVC_SSC_RC_HOST_KEY     0x0108

#define UVC_ATT_RC_TOKEN        0x0101
#define UVC_ATT_RC_USER_DATA    0x0102
#define UVC_ATT_RC_REQ_ACCESS   0x0103
#define UVC_ATT_RC_MEAS_ACCESS  0x0104
#define UVC_ATT_RC_ADD_ACCESS   0x0105
#define UVC_ATT_RC_VERSION      0x0106
#define UVC_ATT_RC_REQ_LEN      0x0107
#define UVC_ATT_RC_KEY_SLOTS    0x0108
#define UVC_ATT_RC_ENCRYPTED    0x0109
#define UVC_ATT_RC_FLAGS        0x010a
#define UVC_ATT_RC_ALGORITHM    0x010b
#define UVC_ATT_RC_DECRYPT      0x010c
#define UVC_ATT_RC_MEAS_LEN     0x010d
#define UVC_ATT_RC_ADD_LEN      0x010e

#define UVC_SECRET_RC_DENIED    0x0101
#define UVC_SECRET_RC_LOCKED    0x0102
#define UVC_SECRET_RC_ACCESS    0x0103
#define UVC_SECRET_RC_VERSION   0x0104
#define UVC_SECRET_RC_REQ_LEN   0x0105
#define UVC_SECRET_RC_KEY_SLOTS 0x0106
#define UVC_SECRET_RC_FLAGS     0x0107
#define UVC_SECRET_RC_DECRYPT   0x0108
#define UVC_SECRET_RC_TYPE      0x0109
#define UVC_SECRET_RC_LEN       0x010a
#define UVC_SECRET_RC_FULL      0x010b
#define UVC_SECRET_RC_ADD       0x010c

#define UVC_RETR_RC_ACCESS      0x0103
#define UVC_RETR_RC_BUF_SMALL   0x0109
#define UVC_RETR_RC_EMPTY       0x010f
#define UVC_RETR_RC_INDEX       0x0110
#define UVC_RETR_RC_SECRET      0x0111

#define UV_VERSION_1            0x0100
#define UV_BIT(nr)              (1ULL << (63 - (nr)))

/* The header's plaintext control flags. */
#define UV_PCF_DUMP             UV_BIT(34)
#define UV_PCF_NO_DECRYPTION    UV_BIT(35)
#define UV_PCF_PCKMO_DEA        UV_BIT(56)
#define UV_PCF_PCKMO_AES        UV_BIT(57)
#define UV_PCF_PCKMO_ECC        UV_BIT(58)
#define UV_PCF_KNOWN            (UV_PCF_DUMP | UV_PCF_NO_DECRYPTION | \
                                 UV_PCF_PCKMO_DEA | UV_PCF_PCKMO_AES | \
                                 UV_PCF_PCKMO_ECC)
/* Its secret one: requests need the extension secret that the CCK makes. */
#define UV_SCF_CCK_EXTENSION    UV_BIT(1)

#define UV_ATT_NONCE            UV_BIT(1)
#define UV_ATT_IMAGE_KEY_HASH   UV_BIT(2)
#define UV_ATT_ATT_KEY_HASH     UV_BIT(3)
#define UV_ATT_SECRETS_HASH     UV_BIT(4)
#define UV_ATT_KNOWN            (UV_ATT_NONCE | UV_ATT_IMAGE_KEY_HASH | \
                                 UV_ATT_ATT_KEY_HASH | UV_ATT_SECRETS_HASH)
#define UV_ATT_HMAC_SHA512      1

#define UV_ADD_SECRET_NO_DUMP   UV_BIT(0)

#define UV_SECRET_NULL          0x01
#define UV_SECRET_ASSOCIATION   0x02
#define UV_SECRET_PLAIN         0x03
#define UV_SECRET_AES_128       0x04
#define UV_SECRET_AES_192       0x05
#define UV_SECRET_AES_256       0x06
#define UV_SECRET_UPDATE_CCK    0x16

#define SHA256_LEN              32
#define SHA512_LEN              64
#define PAGE                    TARGET_PAGE_SIZE

/* Coordinates of P-521, with zeroes before them. */
typedef struct QEMU_PACKED UVPublicKey {
    uint8_t x[80];
    uint8_t y[80];
} UVPublicKey;

typedef struct QEMU_PACKED UVKeySlot {
    uint8_t key_hash[SHA256_LEN];
    uint8_t wrapped_key[32];
    uint8_t tag[AES_GCM_TAG];
} UVKeySlot;

#define SE_MAGIC        0x49424d5365634578ULL /* IBMSecEx */
#define SE_HEADER_MAX   (2 * 4096)

typedef struct QEMU_PACKED SEHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t size;
    uint8_t iv[AES_GCM_IV];
    uint32_t reserved1;
    uint64_t key_slots;
    uint64_t encrypted_size;
    uint64_t pages;
    uint64_t pcf;
    UVPublicKey customer_key;
    uint8_t pld[SHA512_LEN];
    uint8_t ald[SHA512_LEN];
    uint8_t tld[SHA512_LEN];
    UVKeySlot slots[];
} SEHeader;
QEMU_BUILD_BUG_ON(sizeof(SEHeader) != 0x1a0);

typedef struct QEMU_PACKED SEEncrypted {
    uint8_t cck[32];
    uint8_t image_key[64];
    uint64_t psw_mask;
    uint64_t psw_addr;
    uint64_t scf;
    uint32_t items;
    uint32_t reserved;
} SEEncrypted;
QEMU_BUILD_BUG_ON(sizeof(SEEncrypted) != 128);

/* What requests that are encrypted for the Ultravisor begin with. */
typedef struct QEMU_PACKED UVRequest {
    uint8_t magic[8];
    uint32_t version;
    uint32_t size;
    uint8_t iv[AES_GCM_IV];
    uint8_t reserved1[11];
    uint8_t key_slots;
    uint32_t reserved2;
    uint32_t encrypted_size;
} UVRequest;
QEMU_BUILD_BUG_ON(sizeof(UVRequest) != 48);

typedef struct QEMU_PACKED UVAttestRequest {
    UVRequest h;
    uint64_t flags;
    uint32_t algorithm;
    uint32_t reserved;
    UVPublicKey customer_key;
    UVKeySlot slots[];
} UVAttestRequest;

/* What tells one start of one image from others. */
typedef struct QEMU_PACKED UVBootTags {
    uint8_t pld[SHA512_LEN];
    uint8_t ald[SHA512_LEN];
    uint8_t tld[SHA512_LEN];
    uint8_t tag[AES_GCM_TAG];
} UVBootTags;

typedef struct QEMU_PACKED UVAddSecretRequest {
    UVRequest h;
    uint64_t flags;
    UVBootTags boot;
    uint8_t config_uid[16];
    uint8_t user_data[256];
    uint8_t user_data2[256];
    UVPublicKey customer_key;
    UVKeySlot slots[];
} UVAddSecretRequest;
QEMU_BUILD_BUG_ON(offsetof(UVAddSecretRequest, user_data) != 0x118);

/* After the key slots; a UV_SECRET_NULL has no ID there. */
typedef struct QEMU_PACKED UVSecretHeader {
    uint16_t reserved0;
    uint16_t type;
    uint32_t size;
    uint64_t reserved8;
    uint8_t id[32];
} UVSecretHeader;

typedef struct QEMU_PACKED UVSecretItem {
    uint16_t index;
    uint16_t type;
    uint32_t size;
    uint64_t reserved;
    uint8_t id[32];
} UVSecretItem;

#define SECRETS_PER_LIST 85

typedef struct QEMU_PACKED UVSecretList {
    uint16_t stored;
    uint16_t total;
    uint16_t next;
    uint8_t reserved[10];
    UVSecretItem items[SECRETS_PER_LIST];
} UVSecretList;
QEMU_BUILD_BUG_ON(sizeof(UVSecretList) != 4096);

#define MAX_SECRETS     256
#define SECRET_MAX      8192
#define ADD_SECRET_MAX  (sizeof(UVAddSecretRequest) + \
                         UINT8_MAX * sizeof(UVKeySlot) + \
                         sizeof(UVSecretHeader) + SECRET_MAX + 32 + \
                         AES_GCM_TAG)

typedef struct UVSecret {
    uint16_t type;
    uint32_t size;
    uint8_t id[32];
    uint8_t *data;
} UVSecret;

/* The Ultravisor calls' control blocks. */
typedef struct QEMU_PACKED UVCBHeader {
    uint16_t len;
    uint16_t cmd;
    uint16_t rc;
    uint16_t rrc;
} UVCBHeader;

typedef struct QEMU_PACKED UVCBQuery {
    UVCBHeader h;
    uint64_t reserved08;
    uint64_t calls[4];
    uint64_t reserved30[2];
    uint64_t host[13];              /* 0040h to 00a8h: hosts' sizes */
    uint64_t reserveda8;
    uint64_t se_header_versions;
    uint64_t se_header_pcf;
    uint64_t reservedc0[4];
    uint64_t att_versions;
    uint64_t att_flags;
    uint64_t reservedf0;
    uint64_t add_secret_versions;
    uint64_t add_secret_flags;
    uint64_t secret_types;
    uint16_t max_assoc_secrets;
    uint16_t max_retr_secrets;
    uint8_t reserved114[12];
} UVCBQuery;
QEMU_BUILD_BUG_ON(offsetof(UVCBQuery, reserveda8) != 0xa8);
QEMU_BUILD_BUG_ON(offsetof(UVCBQuery, att_versions) != 0xe0);
QEMU_BUILD_BUG_ON(sizeof(UVCBQuery) != 0x120);

#define UVCB_QUERY_MIN  0xa8

typedef struct QEMU_PACKED UVCBShare {
    UVCBHeader h;
    uint64_t reserved08[3];
    uint64_t addr;
    uint64_t reserved28;
} UVCBShare;

typedef struct QEMU_PACKED UVCBAttest {
    UVCBHeader h;
    uint64_t reserved08[2];
    uint64_t request;
    uint64_t token;
    uint8_t reserved28[6];
    uint16_t user_len;
    uint8_t user[256];
    uint32_t reserved130[3];
    uint32_t meas_len;
    uint64_t meas;
    uint8_t config_uid[16];
    uint32_t reserved158;
    uint32_t add_len;
    uint64_t add;
    uint64_t reserved168[4];
} UVCBAttest;
QEMU_BUILD_BUG_ON(offsetof(UVCBAttest, add) != 0x160);

/* UVC_CMD_ADD_SECRET, _LIST_SECRETS, _LOCK_SECRETS, and _RETR_SECRET. */
typedef struct QEMU_PACKED UVCBSecret {
    UVCBHeader h;
    uint64_t reserved08[2];
    uint16_t retr_index;
    uint16_t reserved1a;
    uint16_t retr_size_high;
    uint16_t list_start;            /* The low half of a retrieval's size. */
    uint64_t addr;
    uint64_t reserved28[4];
} UVCBSecret;
QEMU_BUILD_BUG_ON(sizeof(UVCBSecret) != 0x48);

typedef union UVCB {
    UVCBHeader h;
    UVCBQuery query;
    UVCBShare share;
    UVCBAttest attest;
    UVCBSecret secret;
} UVCB;

static struct {
    MemoryRegion *ram;
    uint64_t size;

    uint8_t host_key[P521_BYTES];
    uint8_t host_key_hash[SHA256_LEN];

    /* The guest's, from here to the end. */
    struct {} guest;

    uint64_t pcf;
    uint64_t scf;
    uint64_t pages;
    UVBootTags boot;
    uint8_t cck[32];
    AES_KEY image_key;
    AES_KEY image_tweak_key;
    uint64_t psw_mask;
    uint64_t psw_addr;
    bool psw_pending;
    bool header_set;

    QCryptoHash *pld;
    QCryptoHash *ald;
    QCryptoHash *tld;
    uint64_t unpacked_pages;
    unsigned long *unpacked;

    /* The guest runs, and its memory is its own. */
    bool sealed;

    uint8_t config_uid[16];
    UVSecret secrets[MAX_SECRETS];
    unsigned int secret_count;
    bool secrets_locked;
    /* The requests' tags, in their order. */
    GByteArray *secret_tags;
    bool extension_set;
    uint8_t extension[32];
} uv;

static void sha256(const void *data, size_t len, uint8_t digest[SHA256_LEN])
{
    size_t size = SHA256_LEN;

    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, data, len, &digest, &size,
                       &error_abort);
}

static void hmac_sha512(const void *key, size_t key_len, const void *data,
                        size_t len, uint8_t digest[SHA512_LEN])
{
    g_autoptr(QCryptoHmac) hmac =
        qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA512, key, key_len, &error_abort);
    size_t size = SHA512_LEN;

    qcrypto_hmac_bytes(hmac, data, len, &digest, &size, &error_abort);
}

/* The host key, as scripts/s390x-emulated-hkd.py has it. */
static void uv_host_key_init(void)
{
    static const char platform[] = "Nephrite's emulated IBM Z";
    static const char name[] = "Host Key";
    uint8_t seed[P521_BYTES] = { 0 };
    UVPublicKey coordinates = { 0 };
    P521Point q;

    hmac_sha512(platform, strlen(platform), name, strlen(name),
                seed + P521_BYTES - SHA512_LEN);
    p521_private(seed, uv.host_key);
    p521_public(uv.host_key, &q);
    memcpy(coordinates.x + sizeof(coordinates.x) - P521_BYTES, q.x,
           P521_BYTES);
    memcpy(coordinates.y + sizeof(coordinates.y) - P521_BYTES, q.y,
           P521_BYTES);
    sha256(&coordinates, sizeof(coordinates), uv.host_key_hash);
}

/*
 * The key that one of COUNT slots holds for this machine: false where none
 * does.
 */
static bool uv_key_slots_open(const UVKeySlot *slots, uint64_t count,
                              const UVPublicKey *customer, uint8_t key[32])
{
    static const uint8_t iv[AES_GCM_IV];
    uint8_t x[P521_BYTES + 4] = { 0 }, exchange[SHA256_LEN];
    uint8_t tag[AES_GCM_TAG];
    P521Point q;

    if (!buffer_is_zero(customer->x, sizeof(customer->x) - P521_BYTES) ||
        !buffer_is_zero(customer->y, sizeof(customer->y) - P521_BYTES)) {
        return false;
    }
    memcpy(q.x, customer->x + sizeof(customer->x) - P521_BYTES, P521_BYTES);
    memcpy(q.y, customer->y + sizeof(customer->y) - P521_BYTES, P521_BYTES);
    if (!p521_ecdh(uv.host_key, &q, x)) {
        return false;
    }
    /* The key derivation of ANSI X9.63, for its first block. */
    x[P521_BYTES + 3] = 1;
    sha256(x, sizeof(x), exchange);

    for (uint64_t i = 0; i < count; i++) {
        if (memcmp(slots[i].key_hash, uv.host_key_hash, SHA256_LEN)) {
            continue;
        }
        memcpy(key, slots[i].wrapped_key, 32);
        aes256_gcm(exchange, iv, sizeof(iv), NULL, 0, key, 32, false, tag);
        if (!memcmp(tag, slots[i].tag, sizeof(tag))) {
            return true;
        }
    }
    return false;
}

void s390_uv_access(CPUS390XState *env, hwaddr addr, uintptr_t ra)
{
    if (uv.sealed) {
        tcg_exported_ram_access(env_cpu(env), addr, ra);
    }
}

/* A guest's end leaves nothing of it but its shared pages' contents. */
static void uv_guest_free(void)
{
    for (unsigned int i = 0; i < uv.secret_count; i++) {
        g_free(uv.secrets[i].data);
    }
    if (uv.secret_tags) {
        g_byte_array_free(uv.secret_tags, true);
    }
    g_free(uv.unpacked);
    qcrypto_hash_free(uv.pld);
    qcrypto_hash_free(uv.ald);
    qcrypto_hash_free(uv.tld);
    memset(&uv.guest, 0, (char *)(&uv + 1) - (char *)&uv.guest);
}

int s390_uv_enable(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    if (!uv.ram) {
        uv.ram = ms->ram;
        uv.size = memory_region_size(ms->ram);
        uv_host_key_init();
        tcg_exported_ram_init(ms->ram->ram_block, 0);
    }
    uv.unpacked = bitmap_new(uv.size >> TARGET_PAGE_BITS);
    uv.pld = qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA512, &error_abort);
    uv.ald = qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA512, &error_abort);
    uv.tld = qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA512, &error_abort);
    uv.secret_tags = g_byte_array_new();
    qemu_guest_getrandom_nofail(uv.config_uid, sizeof(uv.config_uid));
    tcg_exported_ram_reset();
    return 0;
}

void s390_uv_disable(void)
{
    /* What became the guest's own is cleared before the host has it. */
    if (uv.sealed) {
        ram_block_guard_set(uv.ram->ram_block, 0, uv.size, false);
        tcg_clear_ram(uv.ram, NULL, true);
    } else {
        tcg_clear_ram(uv.ram, uv.unpacked, true);
    }
    uv_guest_free();
}

static int uv_respond(struct S390PVResponse *resp, uint16_t rc)
{
    resp->rc = rc;
    if (rc == UVC_RC_EXECUTED) {
        return 0;
    }
    error_report("The Ultravisor's call 0x%x failed: rc 0x%x", resp->cmd, rc);
    return -EINVAL;
}

int s390_uv_set_sec_parms(const void *header, uint64_t length,
                          struct S390PVResponse *resp)
{
    const SEHeader *h = header;
    uint8_t key[32], tag[AES_GCM_TAG];
    uint64_t slots, encrypted, aad;
    g_autofree uint8_t *data = NULL;
    const SEEncrypted *e;

    resp->cmd = UVC_CMD_SET_SEC_CONF_PARAMS;
    resp->rrc = 0;
    if (uv.header_set) {
        return uv_respond(resp, UVC_RC_INV_STATE);
    }
    if (length < sizeof(*h) || length > SE_HEADER_MAX ||
        be64_to_cpu(h->magic) != SE_MAGIC ||
        be32_to_cpu(h->version) != UV_VERSION_1 ||
        be32_to_cpu(h->size) != length) {
        return uv_respond(resp, UVC_RC_INV_LEN);
    }
    slots = be64_to_cpu(h->key_slots);
    encrypted = be64_to_cpu(h->encrypted_size);
    if (!slots || slots > SE_HEADER_MAX / sizeof(UVKeySlot) ||
        encrypted < sizeof(*e) || encrypted > length ||
        sizeof(*h) + slots * sizeof(UVKeySlot) + encrypted + AES_GCM_TAG !=
        length || (be64_to_cpu(h->pcf) & ~UV_PCF_KNOWN)) {
        return uv_respond(resp, UVC_RC_INV_LEN);
    }
    if (!uv_key_slots_open(h->slots, slots, &h->customer_key, key)) {
        return uv_respond(resp, UVC_SSC_RC_HOST_KEY);
    }
    aad = length - AES_GCM_TAG - encrypted;
    data = g_memdup2(header + aad, encrypted);
    aes256_gcm(key, h->iv, sizeof(h->iv), header, aad, data, encrypted, false,
               tag);
    if (memcmp(tag, header + length - AES_GCM_TAG, sizeof(tag))) {
        return uv_respond(resp, UVC_SSC_RC_HOST_KEY);
    }

    e = (const SEEncrypted *)data;
    uv.pcf = be64_to_cpu(h->pcf);
    uv.scf = be64_to_cpu(e->scf);
    uv.pages = be64_to_cpu(h->pages);
    memcpy(&uv.boot, h->pld, 3 * SHA512_LEN);
    memcpy(uv.boot.tag, tag, sizeof(tag));
    memcpy(uv.cck, e->cck, sizeof(uv.cck));
    AES_set_decrypt_key(e->image_key, 256, &uv.image_key);
    AES_set_encrypt_key(e->image_key + 32, 256, &uv.image_tweak_key);
    uv.psw_mask = be64_to_cpu(e->psw_mask);
    uv.psw_addr = be64_to_cpu(e->psw_addr);
    uv.header_set = true;
    return uv_respond(resp, UVC_RC_EXECUTED);
}

int s390_uv_unpack(uint64_t addr, uint64_t size, uint64_t tweak,
                   struct S390PVResponse *resp)
{
    resp->cmd = UVC_CMD_UNPACK_IMG;
    resp->rrc = 0;
    if (!uv.header_set || uv.sealed) {
        return uv_respond(resp, UVC_RC_INV_STATE);
    }
    if ((addr | size) & ~TARGET_PAGE_MASK || addr > uv.size ||
        size > uv.size - addr) {
        return uv_respond(resp, UVC_RC_INV_LEN);
    }
    for (uint64_t offset = 0; offset < size; offset += PAGE, addr += PAGE) {
        uint64_t be_addr = cpu_to_be64(addr);
        uint64_t be_number[2] = { cpu_to_be64(tweak), cpu_to_be64(offset) };
        uint8_t data[4096];

        if (test_and_set_bit(addr >> TARGET_PAGE_BITS, uv.unpacked)) {
            return uv_respond(resp, UVC_RC_INV_STATE);
        }
        address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                           data, sizeof(data));
        qcrypto_hash_update(uv.pld, data, sizeof(data), &error_abort);
        qcrypto_hash_update(uv.ald, &be_addr, sizeof(be_addr), &error_abort);
        qcrypto_hash_update(uv.tld, be_number, sizeof(be_number),
                            &error_abort);
        uv.unpacked_pages++;
        if (!(uv.pcf & UV_PCF_NO_DECRYPTION)) {
            aes_xts(&uv.image_key, &uv.image_tweak_key,
                    (const uint8_t *)be_number, data, sizeof(data), false);
            address_space_write(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, data, sizeof(data));
        }
    }
    return uv_respond(resp, UVC_RC_EXECUTED);
}

static bool uv_digest_is(QCryptoHash *hash, const uint8_t want[SHA512_LEN])
{
    uint8_t digest[SHA512_LEN], *p = digest;
    size_t len = sizeof(digest);

    qcrypto_hash_finalize_bytes(hash, &p, &len, &error_abort);
    return !memcmp(digest, want, sizeof(digest));
}

int s390_uv_verify(struct S390PVResponse *resp)
{
    resp->cmd = UVC_CMD_VERIFY_IMG;
    resp->rrc = 0;
    if (!uv.header_set || uv.sealed) {
        return uv_respond(resp, UVC_RC_INV_STATE);
    }
    if (uv.unpacked_pages != uv.pages || !uv_digest_is(uv.pld, uv.boot.pld) ||
        !uv_digest_is(uv.ald, uv.boot.ald) ||
        !uv_digest_is(uv.tld, uv.boot.tld)) {
        return uv_respond(resp, UVC_RC_INV_STATE);
    }
    /* The guest finds zeroes in every page that the image has not. */
    tcg_clear_ram(uv.ram, uv.unpacked, false);
    ram_block_guard_set(uv.ram->ram_block, 0, uv.size, true);
    uv.psw_pending = true;
    uv.sealed = true;
    return uv_respond(resp, UVC_RC_EXECUTED);
}

void s390_uv_unshare_all(void)
{
    ram_block_guard_set(uv.ram->ram_block, 0, uv.size, true);
}

void s390_uv_load_psw(CPUS390XState *env)
{
    uint64_t psw;

    if (uv.psw_pending) {
        uv.psw_pending = false;
        s390_cpu_set_psw(env, uv.psw_mask, uv.psw_addr);
        return;
    }
    /* Resets that keep the memory start at its PSW, as without protection. */
    psw = address_space_ldq_be(env_cpu(env)->as, 0, s390_cpu_memattrs(),
                               NULL);
    env->psw.mask = (psw & PSW_MASK_SHORT_CTRL) ^ PSW_MASK_SHORTPSW;
    env->psw.addr = psw & PSW_MASK_SHORT_ADDR;
}

bool s390_uv_pckmo_aes(void)
{
    return uv.pcf & UV_PCF_PCKMO_AES;
}

/* The guest's memory at the logical address ADDR: false where there is none. */
static bool uv_guest_rw(CPUS390XState *env, uint64_t addr, void *buf,
                        size_t len, bool write)
{
    uint64_t asc = env->psw.mask & PSW_MASK_ASC;

    while (len) {
        size_t n = MIN(len, PAGE - (addr & ~TARGET_PAGE_MASK));
        uint64_t tec;
        hwaddr abs;
        int prot;

        if (mmu_translate(env, addr & TARGET_PAGE_MASK,
                          write ? MMU_DATA_STORE : MMU_DATA_LOAD, asc, &abs,
                          &prot, &tec) ||
            address_space_rw(env_cpu(env)->as,
                             abs | (addr & ~TARGET_PAGE_MASK),
                             s390_cpu_memattrs(), buf, n, write)) {
            return false;
        }
        addr += n;
        buf += n;
        len -= n;
    }
    return true;
}

static uint16_t uv_query(UVCB *cb)
{
    static const uint8_t calls[] = {
        BIT_UVC_CMD_QUI, BIT_UVC_CMD_SET_SHARED_ACCESS,
        BIT_UVC_CMD_REMOVE_SHARED_ACCESS, BIT_UVC_CMD_RETR_ATTEST,
        BIT_UVC_CMD_ADD_SECRET, BIT_UVC_CMD_LIST_SECRETS,
        BIT_UVC_CMD_LOCK_SECRETS, BIT_UVC_CMD_RETR_SECRET,
    };
    UVCBQuery *q = &cb->query;
    uint64_t installed = 0;

    memset(&q->h + 1, 0, sizeof(*q) - sizeof(q->h));
    for (int i = 0; i < ARRAY_SIZE(calls); i++) {
        installed |= UV_BIT(calls[i]);
    }
    q->calls[0] = cpu_to_be64(installed);
    /* Bit n of the versions is for version (n + 1) * 100h. */
    q->se_header_versions = cpu_to_be64(UV_BIT(0));
    q->se_header_pcf = cpu_to_be64(UV_PCF_KNOWN);
    q->att_versions = cpu_to_be64(UV_BIT(0));
    q->att_flags = cpu_to_be64(UV_ATT_KNOWN);
    q->add_secret_versions = cpu_to_be64(UV_BIT(0));
    q->add_secret_flags = cpu_to_be64(UV_ADD_SECRET_NO_DUMP);
    q->secret_types = cpu_to_be64(UV_BIT(UV_SECRET_NULL) |
                                  UV_BIT(UV_SECRET_ASSOCIATION) |
                                  UV_BIT(UV_SECRET_PLAIN) |
                                  UV_BIT(UV_SECRET_AES_128) |
                                  UV_BIT(UV_SECRET_AES_192) |
                                  UV_BIT(UV_SECRET_AES_256) |
                                  UV_BIT(UV_SECRET_UPDATE_CCK));
    q->max_assoc_secrets = cpu_to_be16(MAX_SECRETS);
    q->max_retr_secrets = cpu_to_be16(MAX_SECRETS);
    return be16_to_cpu(q->h.len) < sizeof(*q) ? UVC_RC_MORE_DATA
                                              : UVC_RC_EXECUTED;
}

static uint16_t uv_share(UVCB *cb, bool share)
{
    uint64_t addr = be64_to_cpu(cb->share.addr);

    if (addr & ~TARGET_PAGE_MASK || addr >= uv.size) {
        return UVC_SHARE_RC_ADDRESS;
    }
    /* Its contents stay. */
    ram_block_guard_set(uv.ram->ram_block, addr, PAGE, !share);
    return UVC_RC_EXECUTED;
}

/*
 * The request at ADDR, with its encrypted part decrypted, whose offset is at
 * ENCRYPTED then, or NULL. The caller has read its header, to H, and checked
 * its sizes; CUSTOMER_KEY is where the key and, after it, the slots are.
 */
static uint8_t *uv_request_open(CPUS390XState *env, uint64_t addr,
                                const UVRequest *h, size_t customer_key,
                                size_t *encrypted, bool *access)
{
    size_t size = be32_to_cpu(h->size), len = be32_to_cpu(h->encrypted_size);
    size_t aad = size - AES_GCM_TAG - len;
    g_autofree uint8_t *data = g_malloc(size);
    const UVPublicKey *customer = (const void *)(data + customer_key);
    uint8_t key[32], tag[AES_GCM_TAG];

    *access = uv_guest_rw(env, addr, data, size, false);
    if (!*access) {
        return NULL;
    }
    /* Another vCPU may have changed it meanwhile. */
    memcpy(data, h, sizeof(*h));
    if (!uv_key_slots_open((const void *)(customer + 1), h->key_slots,
                           customer, key)) {
        return NULL;
    }
    aes256_gcm(key, h->iv, sizeof(h->iv), data, aad, data + aad, len, false,
               tag);
    if (memcmp(tag, data + size - AES_GCM_TAG, sizeof(tag))) {
        return NULL;
    }
    *encrypted = aad;
    return g_steal_pointer(&data);
}

/* A hash of the requests that added secrets, and of whether more may come. */
static void uv_secrets_hash(uint8_t digest[SHA512_LEN])
{
    g_autoptr(QCryptoHash) hash =
        qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA512, &error_abort);
    uint8_t locked = uv.secrets_locked;
    size_t len = SHA512_LEN;

    qcrypto_hash_update(hash, uv.secret_tags->data, uv.secret_tags->len,
                        &error_abort);
    qcrypto_hash_update(hash, &locked, 1, &error_abort);
    qcrypto_hash_finalize_bytes(hash, &digest, &len, &error_abort);
}

static uint16_t uv_attest(CPUS390XState *env, UVCB *cb)
{
    UVCBAttest *a = &cb->attest;
    uint16_t user_len = be16_to_cpu(a->user_len);
    uint64_t addr = be64_to_cpu(a->request), flags;
    uint32_t size, encrypted_size, add_len = 0;
    uint8_t add[2 * SHA256_LEN + SHA512_LEN], digest[SHA512_LEN];
    g_autofree uint8_t *data = NULL;
    g_autoptr(GByteArray) items = NULL;
    const uint8_t *secret;
    size_t encrypted;
    UVAttestRequest r;
    uint32_t be_add_len;
    bool access;

    if (a->token) {
        return UVC_ATT_RC_TOKEN;
    }
    if (user_len > sizeof(a->user)) {
        return UVC_ATT_RC_USER_DATA;
    }
    if (!uv_guest_rw(env, addr, &r, sizeof(r), false)) {
        return UVC_ATT_RC_REQ_ACCESS;
    }
    if (!buffer_is_zero(r.h.magic, sizeof(r.h.magic)) ||
        be32_to_cpu(r.h.version) != UV_VERSION_1) {
        return UVC_ATT_RC_VERSION;
    }
    if (!r.h.key_slots) {
        return UVC_ATT_RC_KEY_SLOTS;
    }
    flags = be64_to_cpu(r.flags);
    if (flags & ~UV_ATT_KNOWN) {
        return UVC_ATT_RC_FLAGS;
    }
    if (be32_to_cpu(r.algorithm) != UV_ATT_HMAC_SHA512) {
        return UVC_ATT_RC_ALGORITHM;
    }
    encrypted_size = be32_to_cpu(r.h.encrypted_size);
    if (encrypted_size != SHA512_LEN + (flags & UV_ATT_NONCE ? 16 : 0)) {
        return UVC_ATT_RC_ENCRYPTED;
    }
    size = be32_to_cpu(r.h.size);
    if (size != sizeof(r) + r.h.key_slots * sizeof(UVKeySlot) +
                encrypted_size + AES_GCM_TAG) {
        return UVC_ATT_RC_REQ_LEN;
    }
    if (be32_to_cpu(a->meas_len) < SHA512_LEN) {
        return UVC_ATT_RC_MEAS_LEN;
    }
    if (flags & UV_ATT_IMAGE_KEY_HASH) {
        memcpy(add + add_len, uv.host_key_hash, SHA256_LEN);
        add_len += SHA256_LEN;
    }
    if (flags & UV_ATT_ATT_KEY_HASH) {
        memcpy(add + add_len, uv.host_key_hash, SHA256_LEN);
        add_len += SHA256_LEN;
    }
    if (flags & UV_ATT_SECRETS_HASH) {
        uv_secrets_hash(add + add_len);
        add_len += SHA512_LEN;
    }
    if (be32_to_cpu(a->add_len) < add_len) {
        return UVC_ATT_RC_ADD_LEN;
    }
    data = uv_request_open(env, addr, &r.h,
                           offsetof(UVAttestRequest, customer_key),
                           &encrypted, &access);
    if (!data) {
        return access ? UVC_ATT_RC_DECRYPT : UVC_ATT_RC_REQ_ACCESS;
    }
    secret = data + encrypted;

    be_add_len = cpu_to_be32(add_len);
    items = g_byte_array_new();
    g_byte_array_append(items, (uint8_t *)&uv.boot, sizeof(uv.boot));
    g_byte_array_append(items, uv.config_uid, sizeof(uv.config_uid));
    g_byte_array_append(items, (uint8_t *)&a->user_len, 2);
    g_byte_array_append(items, (const uint8_t *)"\0", 2);
    g_byte_array_append(items, (uint8_t *)&be_add_len, 4);
    g_byte_array_append(items, a->user, user_len);
    if (flags & UV_ATT_NONCE) {
        g_byte_array_append(items, secret + SHA512_LEN, 16);
    }
    g_byte_array_append(items, add, add_len);
    hmac_sha512(secret, SHA512_LEN, items->data, items->len, digest);

    if (!uv_guest_rw(env, be64_to_cpu(a->meas), digest, sizeof(digest),
                     true)) {
        return UVC_ATT_RC_MEAS_ACCESS;
    }
    if (!uv_guest_rw(env, be64_to_cpu(a->add), add, add_len, true)) {
        return UVC_ATT_RC_ADD_ACCESS;
    }
    memcpy(a->config_uid, uv.config_uid, sizeof(a->config_uid));
    a->add_len = be_add_len;
    return UVC_RC_EXECUTED;
}

/* HKDF (RFC 5869) with SHA-512, up to one digest long. */
static void uv_extension_secret(uint8_t secret[32])
{
    static const char info[] = "IBM Z Ultravisor Add-Secret\1";
    uint8_t prk[SHA512_LEN], okm[SHA512_LEN];

    hmac_sha512(uv.boot.tag, sizeof(uv.boot.tag), uv.cck, sizeof(uv.cck), prk);
    hmac_sha512(prk, sizeof(prk), info, strlen(info), okm);
    memcpy(secret, okm, 32);
}

static bool uv_secret_size_valid(uint16_t type, uint32_t size)
{
    switch (type) {
    case UV_SECRET_NULL:
        return !size;
    case UV_SECRET_ASSOCIATION:
    case UV_SECRET_UPDATE_CCK:
    case UV_SECRET_AES_256:
        return size == 32;
    case UV_SECRET_AES_128:
        return size == 16;
    case UV_SECRET_AES_192:
        return size == 24;
    case UV_SECRET_PLAIN:
        return size && size <= SECRET_MAX && size % 16 == 0;
    default:
        g_assert_not_reached();
    }
}

static uint16_t uv_add_secret(CPUS390XState *env, UVCB *cb)
{
    static const uint8_t magic[6] = "asrcbM";
    uint64_t addr = be64_to_cpu(cb->secret.addr);
    g_autofree UVAddSecretRequest *r = g_new(UVAddSecretRequest, 1);
    g_autofree uint8_t *data = NULL;
    uint32_t size, encrypted_size, slots, secret_size;
    const UVSecretHeader *secret;
    uint8_t extension[32];
    size_t encrypted, meta;
    uint16_t type;
    bool access;

    if (!uv_guest_rw(env, addr, r, sizeof(*r), false)) {
        return UVC_SECRET_RC_ACCESS;
    }
    if (uv.secrets_locked) {
        return UVC_SECRET_RC_LOCKED;
    }
    if (memcmp(r->h.magic, magic, sizeof(magic)) ||
        be32_to_cpu(r->h.version) != UV_VERSION_1) {
        return UVC_SECRET_RC_VERSION;
    }
    if (!r->h.key_slots) {
        return UVC_SECRET_RC_KEY_SLOTS;
    }
    if (be64_to_cpu(r->flags) & ~UV_ADD_SECRET_NO_DUMP) {
        return UVC_SECRET_RC_FLAGS;
    }
    /* What is between the slots and the encrypted part is a secret's header. */
    size = be32_to_cpu(r->h.size);
    encrypted_size = be32_to_cpu(r->h.encrypted_size);
    slots = sizeof(*r) + r->h.key_slots * sizeof(UVKeySlot);
    if (size > ADD_SECRET_MAX || encrypted_size < sizeof(extension) ||
        encrypted_size > size ||
        size - encrypted_size < slots + AES_GCM_TAG) {
        return UVC_SECRET_RC_REQ_LEN;
    }
    meta = size - encrypted_size - AES_GCM_TAG - slots;
    if (meta != sizeof(*secret) && meta != offsetof(UVSecretHeader, id)) {
        return UVC_SECRET_RC_REQ_LEN;
    }
    data = uv_request_open(env, addr, &r->h,
                           offsetof(UVAddSecretRequest, customer_key),
                           &encrypted, &access);
    if (!data) {
        return access ? UVC_SECRET_RC_DECRYPT : UVC_SECRET_RC_ACCESS;
    }
    memcpy(r, data, sizeof(*r));

    secret = (const UVSecretHeader *)(data + slots);
    type = be16_to_cpu(secret->type);
    secret_size = be32_to_cpu(secret->size);
    if (type != UV_SECRET_UPDATE_CCK &&
        (type < UV_SECRET_NULL || type > UV_SECRET_AES_256)) {
        return UVC_SECRET_RC_TYPE;
    }
    if ((meta == sizeof(*secret)) != (type != UV_SECRET_NULL)) {
        return UVC_SECRET_RC_REQ_LEN;
    }
    if (!uv_secret_size_valid(type, secret_size) ||
        encrypted_size != secret_size + sizeof(extension)) {
        return UVC_SECRET_RC_LEN;
    }
    if (memcmp(&r->boot, &uv.boot, sizeof(uv.boot)) ||
        (!buffer_is_zero(r->config_uid, sizeof(r->config_uid)) &&
         memcmp(r->config_uid, uv.config_uid, sizeof(uv.config_uid)))) {
        return UVC_SECRET_RC_ADD;
    }
    /* It is the same for all requests, the first of which may choose it. */
    memcpy(extension, data + encrypted + secret_size, sizeof(extension));
    if (!uv.extension_set) {
        if (uv.scf & UV_SCF_CCK_EXTENSION) {
            uv_extension_secret(uv.extension);
        } else {
            memcpy(uv.extension, extension, sizeof(extension));
        }
    }
    if (memcmp(extension, uv.extension, sizeof(extension))) {
        return UVC_SECRET_RC_ADD;
    }
    if (type == UV_SECRET_UPDATE_CCK) {
        memcpy(uv.cck, data + encrypted, sizeof(uv.cck));
        if (uv.scf & UV_SCF_CCK_EXTENSION) {
            uv_extension_secret(uv.extension);
        }
    } else if (type != UV_SECRET_NULL) {
        UVSecret *s = &uv.secrets[uv.secret_count];

        if (uv.secret_count == MAX_SECRETS) {
            return UVC_SECRET_RC_FULL;
        }
        s->type = type;
        s->size = secret_size;
        memcpy(s->id, secret->id, sizeof(s->id));
        s->data = g_memdup2(data + encrypted, secret_size);
        uv.secret_count++;
    }
    uv.extension_set = true;
    g_byte_array_append(uv.secret_tags, data + size - AES_GCM_TAG,
                        AES_GCM_TAG);
    return UVC_RC_EXECUTED;
}

static uint16_t uv_list_secrets(CPUS390XState *env, UVCB *cb)
{
    unsigned int first = be16_to_cpu(cb->secret.list_start), i;
    g_autofree UVSecretList *list = g_new0(UVSecretList, 1);

    for (i = 0; i < SECRETS_PER_LIST && first + i < uv.secret_count; i++) {
        const UVSecret *s = &uv.secrets[first + i];

        list->items[i].index = cpu_to_be16(first + i);
        list->items[i].type = cpu_to_be16(s->type);
        list->items[i].size = cpu_to_be32(s->size);
        memcpy(list->items[i].id, s->id, sizeof(s->id));
    }
    list->stored = cpu_to_be16(i);
    list->total = cpu_to_be16(uv.secret_count);
    if (first + i < uv.secret_count) {
        list->next = cpu_to_be16(first + i);
    }
    if (!uv_guest_rw(env, be64_to_cpu(cb->secret.addr), list, sizeof(*list),
                     true)) {
        return UVC_SECRET_RC_ACCESS;
    }
    return list->next ? UVC_RC_MORE_DATA : UVC_RC_EXECUTED;
}

static uint16_t uv_lock_secrets(void)
{
    if (uv.secrets_locked) {
        return UVC_SECRET_RC_LOCKED;
    }
    uv.secrets_locked = true;
    return UVC_RC_EXECUTED;
}

static uint16_t uv_retrieve_secret(CPUS390XState *env, UVCB *cb)
{
    unsigned int index = be16_to_cpu(cb->secret.retr_index);
    uint32_t room = be16_to_cpu(cb->secret.retr_size_high) << 16 |
                    be16_to_cpu(cb->secret.list_start);
    g_autofree uint8_t *data = NULL;
    const UVSecret *s;
    uint32_t size;

    if (!uv.secret_count) {
        return UVC_RETR_RC_EMPTY;
    }
    if (index >= uv.secret_count) {
        return UVC_RETR_RC_INDEX;
    }
    s = &uv.secrets[index];
    if (s->type == UV_SECRET_ASSOCIATION) {
        return UVC_RETR_RC_SECRET;
    }
    /* AES keys come as protected ones, for CPACF. */
    size = s->size + (s->type == UV_SECRET_PLAIN ? 0 : CPACF_WKVP_LEN);
    if (room < size) {
        return UVC_RETR_RC_BUF_SMALL;
    }
    data = g_malloc(size);
    memcpy(data, s->data, s->size);
    if (s->type != UV_SECRET_PLAIN) {
        cpacf_aes_protect_key(data, s->size);
    }
    if (!uv_guest_rw(env, be64_to_cpu(cb->secret.addr), data, size, true)) {
        return UVC_RETR_RC_ACCESS;
    }
    return UVC_RC_EXECUTED;
}

static size_t uvcb_size(uint16_t cmd)
{
    switch (cmd) {
    case UVC_CMD_QUI:
        return UVCB_QUERY_MIN;
    case UVC_CMD_SET_SHARED_ACCESS:
    case UVC_CMD_REMOVE_SHARED_ACCESS:
        return sizeof(UVCBShare);
    case UVC_CMD_RETR_ATTEST:
        return sizeof(UVCBAttest);
    case UVC_CMD_LOCK_SECRETS:
        /* Linux's struct uv_cb_nodata. */
        return 0x40;
    default:
        return sizeof(UVCBSecret);
    }
}

/* ULTRAVISOR CALL, which only protected guests have here. */
uint32_t HELPER(uvc)(CPUS390XState *env, uint64_t r1, uint64_t r2)
{
    S390CPU *cpu = env_archcpu(env);
    uintptr_t ra = GETPC();
    UVCB cb = { 0 };
    uint16_t cmd, len, rc;
    size_t size;

    if (!s390_is_pv()) {
        tcg_s390_program_interrupt(env, PGM_OPERATION, ra);
    }
    if (env->psw.mask & PSW_MASK_PSTATE) {
        tcg_s390_program_interrupt(env, PGM_PRIVILEGED, ra);
    }
    if (r2 & 7) {
        tcg_s390_program_interrupt(env, PGM_SPECIFICATION, ra);
    }
    if (s390_cpu_virt_mem_read(cpu, r2, 0, &cb.h, sizeof(cb.h))) {
        s390_cpu_virt_mem_handle_exc(cpu, ra);
    }
    len = be16_to_cpu(cb.h.len);
    cmd = be16_to_cpu(cb.h.cmd);
    size = MIN(len, sizeof(cb));

    switch (cmd) {
    case UVC_CMD_QUI:
    case UVC_CMD_SET_SHARED_ACCESS:
    case UVC_CMD_REMOVE_SHARED_ACCESS:
    case UVC_CMD_RETR_ATTEST:
    case UVC_CMD_ADD_SECRET:
    case UVC_CMD_LIST_SECRETS:
    case UVC_CMD_LOCK_SECRETS:
    case UVC_CMD_RETR_SECRET:
        if (len >= uvcb_size(cmd)) {
            break;
        }
        rc = UVC_RC_INV_LEN;
        size = sizeof(cb.h);
        goto respond;
    default:
        rc = UVC_RC_INV_CMD;
        size = sizeof(cb.h);
        goto respond;
    }
    if (s390_cpu_virt_mem_read(cpu, r2, 0, &cb, size)) {
        s390_cpu_virt_mem_handle_exc(cpu, ra);
    }
    cb.h.len = cpu_to_be16(len);

    bql_lock();
    switch (cmd) {
    case UVC_CMD_QUI:
        rc = uv_query(&cb);
        break;
    case UVC_CMD_SET_SHARED_ACCESS:
    case UVC_CMD_REMOVE_SHARED_ACCESS:
        rc = uv_share(&cb, cmd == UVC_CMD_SET_SHARED_ACCESS);
        break;
    case UVC_CMD_RETR_ATTEST:
        rc = uv_attest(env, &cb);
        break;
    case UVC_CMD_ADD_SECRET:
        rc = uv_add_secret(env, &cb);
        break;
    case UVC_CMD_LIST_SECRETS:
        rc = uv_list_secrets(env, &cb);
        break;
    case UVC_CMD_LOCK_SECRETS:
        rc = uv_lock_secrets();
        break;
    case UVC_CMD_RETR_SECRET:
        rc = uv_retrieve_secret(env, &cb);
        break;
    default:
        g_assert_not_reached();
    }
    bql_unlock();

respond:
    cb.h.rc = cpu_to_be16(rc);
    cb.h.rrc = 0;
    if (s390_cpu_virt_mem_write(cpu, r2, 0, &cb, size)) {
        s390_cpu_virt_mem_handle_exc(cpu, ra);
    }
    return rc == UVC_RC_EXECUTED ? 0 : 1;
}
