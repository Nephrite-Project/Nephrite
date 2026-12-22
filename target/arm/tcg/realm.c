/*
 * Realms of Arm's Confidential Compute Architecture under TCG
 *
 * What a Realm meets in place of a hypervisor: the Realm Management Monitor
 * (RMM) with its Realm Services Interface (RSI), and the host behind it, as
 * the Realm Management Monitor specification, DEN0137 1.0-rel0, has them,
 * which section numbers are of. Where it leaves a choice to the host, this
 * does what KVM and its user do.
 *
 * The keys that sign attestation tokens come from a constant, for anyone to
 * know: a token shows that software can obtain and check one, and says
 * nothing about who can read the Realm.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/base64.h"
#include "qemu/bitmap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/qapi-types-qom.h"
#include "qapi/qapi-type-infos-qom.h"
#include "qom/object_interfaces.h"
#include "cpu.h"
#include "internals.h"
#include "realm.h"
#include "accel/tcg/confidential.h"
#include "accel/tcg/cpu-loop.h"
#include "crypto/hash.h"
#include "crypto/hmac.h"
#include "crypto/p384.h"
#include "exec/target_page.h"
#include "hw/arm/realm.h"
#include "hw/core/loader.h"
#include "hw/core/resettable.h"
#include "system/address-spaces.h"
#include "system/confidential-guest-support.h"
#include "system/cpus.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/tcg.h"
#include "target/arm/kvm-consts.h"

#define GRANULE_BITS 12
#define GRANULE_SIZE (1ULL << GRANULE_BITS)

/* The RSI's functions (B5.3) and what they return (B5.4.1). */
#define RSI_VERSION             0xC4000190
#define RSI_FEATURES            0xC4000191
#define RSI_MEASUREMENT_READ    0xC4000192
#define RSI_MEASUREMENT_EXTEND  0xC4000193
#define RSI_TOKEN_INIT          0xC4000194
#define RSI_TOKEN_CONTINUE      0xC4000195
#define RSI_REALM_CONFIG        0xC4000196
#define RSI_IPA_STATE_SET       0xC4000197
#define RSI_IPA_STATE_GET       0xC4000198
#define RSI_HOST_CALL           0xC4000199

#define RSI_SUCCESS             0
#define RSI_ERROR_INPUT         1
#define RSI_ERROR_STATE         2
#define RSI_INCOMPLETE          3

#define RSI_ACCEPT              0
#define RSI_REJECT              1

/* Major version 1, minor version 0. */
#define RSI_ABI_VERSION         (1 << 16)

/* SMC Calling Convention, DEN0028 1.6. */
#define SMCCC_VERSION           0x80000000
#define SMCCC_NOT_SUPPORTED     (-1)
#define SMCCC_VERSION_1_2       0x10002

/* RsiRipas (B5.4.7). */
enum {
    RIPAS_EMPTY = 0,
    RIPAS_RAM = 1,
    RIPAS_DESTROYED = 2,
};

#define MEASUREMENTS            5
#define MEASUREMENT_SIZE        64
#define RPV_SIZE                64
#define CHALLENGE_SIZE          64
/* RSI_TOKEN_INIT's upper bound: no token here comes near it. */
#define TOKEN_MAX               4096

/* A vCPU's Realm Execution Context: its attestation token under way. */
typedef struct RealmRec {
    uint8_t *token;
    size_t token_len;
    size_t token_done;
} RealmRec;

struct RmeGuest {
    ConfidentialGuestSupport parent_obj;

    ResettableState reset_state;
    char *personalization_value;
    RmeGuestMeasurementAlgorithm measurement_algorithm;
};

OBJECT_DECLARE_SIMPLE_TYPE(RmeGuest, RME_GUEST)

bool arm_realm;

static struct {
    /* The RAM, all that has memory of the Realm's own, and where it is. */
    RAMBlock *ram;
    hwaddr base;
    uint64_t size;
    /* The bits of an intermediate physical address (IPA), its last the one */
    int ipa_bits;
    /* that has the address be an Unprotected one. */
    hwaddr unprotected;
    /* RIPAS_* of each granule. */
    uint8_t *ripas;
    uint8_t rpv[RPV_SIZE];
    QCryptoHashAlgo hash;
    /* The initial measurement (RIM), and the extensible ones (REM). */
    uint8_t measurements[MEASUREMENTS][MEASUREMENT_SIZE];
    RealmRec *recs;
} realm;

static size_t realm_hash_size(void)
{
    return qcrypto_hash_digest_len(realm.hash);
}

/* The digest, with zeroes behind it. */
static void realm_hash(const void *buf, size_t len,
                       uint8_t out[MEASUREMENT_SIZE])
{
    size_t n = realm_hash_size();

    memset(out, 0, MEASUREMENT_SIZE);
    qcrypto_hash_bytes(realm.hash, buf, len, &out, &n, &error_abort);
}

/*
 * Memory
 */

/* The granule of RAM at a Protected IPA: false where there is none. */
static bool realm_ram(hwaddr ipa, ram_addr_t *offset)
{
    if (ipa < realm.base || ipa - realm.base >= realm.size) {
        return false;
    }
    *offset = (ipa - realm.base) & ~(GRANULE_SIZE - 1);
    return true;
}

static uint8_t *realm_ripas(ram_addr_t offset)
{
    return &realm.ripas[offset >> GRANULE_BITS];
}

/* What a run of granules held is gone. */
static void realm_wipe(ram_addr_t offset, size_t len)
{
    size_t host_page = qemu_real_host_page_size();

    if (realm.ram->fd >= 0 || realm.ram->page_size != host_page ||
        !QEMU_IS_ALIGNED(offset | len, host_page) ||
        ram_block_discard_range(realm.ram, offset, len)) {
        memset(realm.ram->host + offset, 0, len);
    }
    ram_block_written(realm.ram, offset, len);
}

/*
 * The granules from OFFSET on change their state, those that do not have it
 * yet, with all other vCPUs out of guest code. The host has memory of its own
 * at the addresses of those that are not RAM to the Realm.
 */
static void realm_set_ripas(ram_addr_t offset, size_t len, uint8_t ripas)
{
    ram_addr_t end = offset + len, run;

    while (offset < end) {
        if (*realm_ripas(offset) == ripas) {
            offset += GRANULE_SIZE;
            continue;
        }
        run = offset;
        do {
            *realm_ripas(offset) = ripas;
            offset += GRANULE_SIZE;
        } while (offset < end && *realm_ripas(offset) != ripas);
        realm_wipe(run, offset - run);
        ram_block_guard_set(realm.ram, run, offset - run, ripas == RIPAS_RAM);
    }
    tcg_exclusive_flush_tlbs();
}

static G_NORETURN void realm_stop(CPUState *cs, uint64_t ipa)
{
    bool locked = bql_locked();

    error_report("The Realm accessed 0x%" PRIx64 ", whose contents an access "
                 "to it as Unprotected memory destroyed", ipa);
    if (!locked) {
        bql_lock();
    }
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_INTERNAL_ERROR);
    cpu_stop_current();
    if (!locked) {
        bql_unlock();
    }
    cpu_loop_exit(cs);
}

/* The Realm takes a Synchronous External Abort (A5.2.7). */
static bool realm_abort(ARMMMUFaultInfo *fi)
{
    fi->type = ARMFault_SyncExternal;
    fi->ea = true;
    return false;
}

bool arm_realm_translate(CPUARMState *env, GetPhysAddrResult *result,
                         MMUAccessType access_type, bool debug,
                         ARMMMUFaultInfo *fi)
{
    CPUState *cs = env_cpu(env);
    hwaddr ipa = result->f.phys_addr;
    ram_addr_t offset;

    if (ipa >> realm.ipa_bits) {
        /* At the level of the descriptor that the address is of (A5.2.8). */
        fi->type = ARMFault_AddressSize;
        fi->level = result->f.lg_page_size >= 39 ? 0 :
                    3 - (result->f.lg_page_size - GRANULE_BITS) / 9;
        return false;
    }

    if (ipa & realm.unprotected) {
        if (access_type == MMU_INST_FETCH) {
            return realm_abort(fi);
        }
        ipa &= ~realm.unprotected;
        result->f.phys_addr = ipa;
        result->f.prot &= ~PAGE_EXEC;
        if (!debug && realm_ram(ipa, &offset) &&
            *realm_ripas(offset) == RIPAS_RAM) {
            /*
             * The host has the Realm's memory there: the fault that KVM gives
             * to its user takes it away for the host's to be reached.
             */
            TCGExclusive x = tcg_exclusive_begin(cs);

            realm_set_ripas(offset, GRANULE_SIZE, RIPAS_DESTROYED);
            tcg_exclusive_end(cs, x);
        }
        return true;
    }

    if (!realm_ram(ipa, &offset)) {
        return realm_abort(fi);
    }
    switch (*realm_ripas(offset)) {
    case RIPAS_RAM:
        result->f.attrs.confidential = 1;
        return true;
    case RIPAS_DESTROYED:
        if (!debug) {
            /* The host has nothing to go on with (A5.2.3). */
            realm_stop(cs, ipa);
        }
        return false;
    default:
        return realm_abort(fi);
    }
}

/* The RMM reaches the Realm's memory: false where it is not RAM. */
static bool realm_rw(hwaddr ipa, void *buf, size_t len, bool write)
{
    ram_addr_t offset, skip = ipa & (GRANULE_SIZE - 1);

    g_assert(skip + len <= GRANULE_SIZE);
    if (!realm_ram(ipa, &offset) || *realm_ripas(offset) != RIPAS_RAM) {
        return false;
    }
    if (write) {
        memcpy(realm.ram->host + offset + skip, buf, len);
        ram_block_written(realm.ram, offset + skip, len);
    } else {
        memcpy(buf, realm.ram->host + offset + skip, len);
    }
    return true;
}

/*
 * Attestation tokens (A7.2): CBOR (RFC 8949) in COSE_Sign1 (RFC 9052)
 */

static void cbor_head(GByteArray *b, unsigned int major, uint64_t n)
{
    uint8_t head[9];
    unsigned int len;

    if (n < 24) {
        head[0] = major << 5 | n;
        len = 1;
    } else if (n <= UINT8_MAX) {
        head[0] = major << 5 | 24;
        head[1] = n;
        len = 2;
    } else if (n <= UINT16_MAX) {
        head[0] = major << 5 | 25;
        stw_be_p(head + 1, n);
        len = 3;
    } else {
        head[0] = major << 5 | 26;
        stl_be_p(head + 1, n);
        len = 5;
    }
    g_byte_array_append(b, head, len);
}

static void cbor_int(GByteArray *b, int64_t n)
{
    cbor_head(b, n < 0, n < 0 ? -1 - n : n);
}

static void cbor_bytes(GByteArray *b, const void *buf, size_t len)
{
    cbor_head(b, 2, len);
    g_byte_array_append(b, buf, len);
}

static void cbor_text(GByteArray *b, const char *s)
{
    cbor_head(b, 3, strlen(s));
    g_byte_array_append(b, (const uint8_t *)s, strlen(s));
}

#define cbor_array(b, n) cbor_head(b, 4, n)
#define cbor_map(b, n)   cbor_head(b, 5, n)
#define cbor_tag(b, n)   cbor_head(b, 6, n)

static void platform_derive(const char *label, uint8_t out[48])
{
    static const uint8_t secret[] = "Nephrite's emulated CCA platform";
    g_autoptr(QCryptoHmac) hmac = qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA384,
                                                   secret, sizeof(secret),
                                                   &error_abort);
    size_t n = 48;

    qcrypto_hmac_bytes(hmac, label, strlen(label), &out, &n, &error_abort);
}

static void platform_key(const char *label, uint8_t d[P384_BYTES])
{
    uint8_t seed[48];

    platform_derive(label, seed);
    p384_private(seed, d);
}

/* A COSE_Key of the public key, an EC2 one on P-384 for ES384. */
static GByteArray *cose_key(const uint8_t d[P384_BYTES])
{
    GByteArray *b = g_byte_array_new();
    P384Point q;

    p384_public(d, &q);
    cbor_map(b, 5);
    cbor_int(b, 1);
    cbor_int(b, 2);
    cbor_int(b, 3);
    cbor_int(b, -35);
    cbor_int(b, -1);
    cbor_int(b, 2);
    cbor_int(b, -2);
    cbor_bytes(b, q.x, sizeof(q.x));
    cbor_int(b, -3);
    cbor_bytes(b, q.y, sizeof(q.y));
    return b;
}

/* Appends PAYLOAD as a byte string of a COSE_Sign1 that D signed. */
static void cose_sign(GByteArray *out, const uint8_t d[P384_BYTES],
                      const GByteArray *payload)
{
    /* The algorithm: ES384. */
    static const uint8_t protected[] = { 0xa1, 0x01, 0x38, 0x22 };
    g_autoptr(GByteArray) sig = g_byte_array_new();
    g_autoptr(GByteArray) cose = g_byte_array_new();
    uint8_t digest[P384_BYTES], rs[2 * P384_BYTES], *p = digest;
    size_t n = sizeof(digest);

    cbor_array(sig, 4);
    cbor_text(sig, "Signature1");
    cbor_bytes(sig, protected, sizeof(protected));
    cbor_bytes(sig, "", 0);
    cbor_bytes(sig, payload->data, payload->len);
    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA384, sig->data, sig->len, &p, &n,
                       &error_abort);
    p384_sign(d, digest, rs, rs + P384_BYTES);

    cbor_tag(cose, 18);
    cbor_array(cose, 4);
    cbor_bytes(cose, protected, sizeof(protected));
    cbor_map(cose, 0);
    cbor_bytes(cose, payload->data, payload->len);
    cbor_bytes(cose, rs, sizeof(rs));
    cbor_bytes(out, cose->data, cose->len);
}

/* The claims about the platform, for the Realm token that KEY signs. */
static GByteArray *platform_claims(const GByteArray *key)
{
    GByteArray *b = g_byte_array_new();
    uint8_t id[48], digest[32], instance[33] = { 1 }, *p = digest;
    size_t n = sizeof(digest);

    cbor_map(b, 8);
    cbor_int(b, 265);
    cbor_text(b, "tag:arm.com,2023:cca_platform#1.0.0");
    cbor_int(b, 10);
    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, key->data, key->len, &p, &n,
                       &error_abort);
    cbor_bytes(b, digest, sizeof(digest));
    cbor_int(b, 2396);
    platform_derive("implementation ID", id);
    cbor_bytes(b, id, 32);
    cbor_int(b, 256);
    platform_derive("instance ID", id);
    memcpy(instance + 1, id, 32);
    cbor_bytes(b, instance, sizeof(instance));
    cbor_int(b, 2401);
    cbor_bytes(b, "\0\0\0\0", 4);
    /* The lifecycle state: secured. */
    cbor_int(b, 2395);
    cbor_int(b, 0x3000);
    cbor_int(b, 2399);
    cbor_array(b, 1);
    cbor_map(b, 5);
    cbor_int(b, 1);
    cbor_text(b, "RMM");
    cbor_int(b, 2);
    platform_derive("RMM", id);
    cbor_bytes(b, id, 32);
    cbor_int(b, 4);
    cbor_text(b, "Nephrite, for testing only");
    cbor_int(b, 5);
    platform_derive("signer", id);
    cbor_bytes(b, id, 32);
    cbor_int(b, 6);
    cbor_text(b, "sha-256");
    cbor_int(b, 2402);
    cbor_text(b, "sha-256");
    return b;
}

static GByteArray *realm_claims(const uint8_t challenge[CHALLENGE_SIZE],
                                const GByteArray *key)
{
    GByteArray *b = g_byte_array_new();

    cbor_map(b, 8);
    cbor_int(b, 265);
    cbor_text(b, "tag:arm.com,2023:realm#1.0.0");
    cbor_int(b, 10);
    cbor_bytes(b, challenge, CHALLENGE_SIZE);
    cbor_int(b, 44235);
    cbor_bytes(b, realm.rpv, sizeof(realm.rpv));
    cbor_int(b, 44238);
    cbor_bytes(b, realm.measurements[0], realm_hash_size());
    cbor_int(b, 44239);
    cbor_array(b, MEASUREMENTS - 1);
    for (int i = 1; i < MEASUREMENTS; i++) {
        cbor_bytes(b, realm.measurements[i], realm_hash_size());
    }
    cbor_int(b, 44236);
    cbor_text(b, realm.hash == QCRYPTO_HASH_ALGO_SHA256 ? "sha-256"
                                                        : "sha-512");
    cbor_int(b, 44237);
    cbor_bytes(b, key->data, key->len);
    cbor_int(b, 44240);
    cbor_text(b, "sha-256");
    return b;
}

static void realm_token(RealmRec *rec, const uint8_t challenge[CHALLENGE_SIZE])
{
    GByteArray *b = g_byte_array_new();
    g_autoptr(GByteArray) key = NULL;
    g_autoptr(GByteArray) claims = NULL;
    g_autoptr(GByteArray) platform = NULL;
    uint8_t d[P384_BYTES];

    platform_key("Realm Attestation Key", d);
    key = cose_key(d);
    claims = realm_claims(challenge, key);
    platform = platform_claims(key);
    cbor_tag(b, 399);
    cbor_map(b, 2);
    cbor_int(b, 44241);
    cose_sign(b, d, claims);
    platform_key("Initial Attestation Key", d);
    cbor_int(b, 44234);
    cose_sign(b, d, platform);

    g_assert(b->len <= TOKEN_MAX);
    g_free(rec->token);
    rec->token_len = b->len;
    rec->token_done = 0;
    rec->token = g_byte_array_free(b, false);
}

/*
 * The Realm Services Interface
 */

/* The most significant bit of an IPA makes it an Unprotected one. */
static bool ipa_protected(uint64_t ipa)
{
    return ipa < realm.unprotected;
}

static bool granule_aligned(uint64_t ipa)
{
    return !(ipa & (GRANULE_SIZE - 1));
}

static uint64_t rsi_measurement_read(uint64_t *x)
{
    uint64_t index = x[1];

    memset(&x[1], 0, MEASUREMENT_SIZE);
    if (index >= MEASUREMENTS) {
        return RSI_ERROR_INPUT;
    }
    for (int i = 0; i < MEASUREMENT_SIZE / 8; i++) {
        x[1 + i] = ldq_le_p(realm.measurements[index] + i * 8);
    }
    return RSI_SUCCESS;
}

static uint64_t rsi_measurement_extend(const uint64_t *x)
{
    uint8_t buf[2 * MEASUREMENT_SIZE] = { 0 }, value[MEASUREMENT_SIZE];
    uint64_t index = x[1], size = x[2];
    size_t n = realm_hash_size();

    if (index < 1 || index >= MEASUREMENTS || size > MEASUREMENT_SIZE) {
        return RSI_ERROR_INPUT;
    }
    /* The old value and the new one, as wide as the hash makes them. */
    for (int i = 0; i < MEASUREMENT_SIZE / 8; i++) {
        stq_le_p(value + i * 8, x[3 + i]);
    }
    memcpy(buf, realm.measurements[index], n);
    memcpy(buf + n, value, size);
    realm_hash(buf, n + size, realm.measurements[index]);
    return RSI_SUCCESS;
}

static uint64_t rsi_token_continue(RealmRec *rec, uint64_t *x)
{
    uint64_t ipa = x[1], offset = x[2], size = x[3];
    size_t n;

    x[1] = 0;
    if (!granule_aligned(ipa) || !ipa_protected(ipa) ||
        offset >= GRANULE_SIZE || size > GRANULE_SIZE - offset) {
        return RSI_ERROR_INPUT;
    }
    if (!rec->token) {
        return RSI_ERROR_STATE;
    }
    n = MIN(size, rec->token_len - rec->token_done);
    if (!realm_rw(ipa + offset, rec->token + rec->token_done, n, true)) {
        return RSI_ERROR_INPUT;
    }
    rec->token_done += n;
    x[1] = n;
    if (rec->token_done < rec->token_len) {
        return RSI_INCOMPLETE;
    }
    g_clear_pointer(&rec->token, g_free);
    return RSI_SUCCESS;
}

static uint64_t rsi_realm_config(uint64_t ipa)
{
    g_autofree uint8_t *config = g_malloc0(GRANULE_SIZE);

    if (!granule_aligned(ipa) || !ipa_protected(ipa)) {
        return RSI_ERROR_INPUT;
    }
    stq_le_p(config, realm.ipa_bits);
    config[0x8] = realm.hash == QCRYPTO_HASH_ALGO_SHA512;
    memcpy(config + 0x200, realm.rpv, sizeof(realm.rpv));
    return realm_rw(ipa, config, GRANULE_SIZE, true) ? RSI_SUCCESS
                                                     : RSI_ERROR_INPUT;
}

static bool ipa_range_valid(uint64_t base, uint64_t top)
{
    return granule_aligned(base | top) && top > base &&
           top <= realm.unprotected;
}

static uint64_t rsi_ipa_state_get(uint64_t *x)
{
    uint64_t base = x[1], top = x[2], ipa;
    ram_addr_t offset;
    uint8_t ripas;

    x[1] = x[2] = 0;
    if (!ipa_range_valid(base, top)) {
        return RSI_ERROR_INPUT;
    }
    if (!realm_ram(base, &offset)) {
        /* Nothing is there up to the RAM, if that comes at all. */
        x[1] = base < realm.base ? MIN(top, realm.base) : top;
        x[2] = RIPAS_EMPTY;
        return RSI_SUCCESS;
    }
    ripas = *realm_ripas(offset);
    for (ipa = base + GRANULE_SIZE; ipa < top; ipa += GRANULE_SIZE) {
        if (!realm_ram(ipa, &offset) || *realm_ripas(offset) != ripas) {
            break;
        }
    }
    x[1] = ipa;
    x[2] = ripas;
    return RSI_SUCCESS;
}

/* The host grants what its memory allows for (A5.4). */
static uint64_t rsi_ipa_state_set(CPUState *cs, uint64_t *x)
{
    uint64_t base = x[1], top = x[2], flags = x[4], end;
    uint8_t ripas = x[3];
    ram_addr_t offset, last;
    TCGExclusive excl;

    x[1] = x[2] = 0;
    if (!ipa_range_valid(base, top) ||
        (ripas != RIPAS_EMPTY && ripas != RIPAS_RAM)) {
        return RSI_ERROR_INPUT;
    }
    if (!realm_ram(base, &offset)) {
        /* No RAM can be there, and empty it is. */
        x[1] = ripas == RIPAS_RAM ? base :
               base < realm.base ? MIN(top, realm.base) : top;
        x[2] = ripas == RIPAS_RAM ? RSI_REJECT : RSI_ACCEPT;
        return RSI_SUCCESS;
    }
    end = MIN(top, realm.base + realm.size);
    last = offset + (end - base);
    if (!(flags & 1)) {
        /* Not past what the host destroyed. */
        ram_addr_t i = offset;

        while (i < last && *realm_ripas(i) != RIPAS_DESTROYED) {
            i += GRANULE_SIZE;
        }
        last = i;
    }
    excl = tcg_exclusive_begin(cs);
    realm_set_ripas(offset, last - offset, ripas);
    tcg_exclusive_end(cs, excl);
    x[1] = base + (last - offset);
    x[2] = RSI_ACCEPT;
    return RSI_SUCCESS;
}

/* A hypercall (A4.5): the host has none, as TCG has without a Realm. */
static uint64_t rsi_host_call(uint64_t ipa)
{
    uint8_t result[8];

    if ((ipa & 0xff) || !ipa_protected(ipa)) {
        return RSI_ERROR_INPUT;
    }
    stq_le_p(result, SMCCC_NOT_SUPPORTED);
    return realm_rw(ipa + 8, result, sizeof(result), true) ? RSI_SUCCESS
                                                           : RSI_ERROR_INPUT;
}

/* The PSCI functions that the RMM has (B6.3). */
static bool realm_psci(uint32_t fid)
{
    switch (fid) {
    case QEMU_PSCI_0_2_FN_PSCI_VERSION:
    case QEMU_PSCI_0_2_FN_CPU_OFF:
    case QEMU_PSCI_0_2_FN_SYSTEM_OFF:
    case QEMU_PSCI_0_2_FN_SYSTEM_RESET:
    case QEMU_PSCI_1_0_FN_PSCI_FEATURES:
    case QEMU_PSCI_0_2_FN64_CPU_SUSPEND:
    case QEMU_PSCI_0_2_FN64_CPU_ON:
    case QEMU_PSCI_0_2_FN64_AFFINITY_INFO:
        return true;
    default:
        return false;
    }
}

bool arm_realm_smc(ARMCPU *cpu)
{
    CPUState *cs = CPU(cpu);
    uint64_t *x = cpu->env.xregs;
    RealmRec *rec = &realm.recs[cs->cpu_index];

    switch (x[0]) {
    case SMCCC_VERSION:
        x[0] = SMCCC_VERSION_1_2;
        return true;
    case RSI_VERSION:
        x[0] = x[1] == RSI_ABI_VERSION ? RSI_SUCCESS : RSI_ERROR_INPUT;
        x[1] = x[2] = RSI_ABI_VERSION;
        return true;
    case RSI_FEATURES:
        x[0] = RSI_SUCCESS;
        x[1] = 0;
        return true;
    case RSI_MEASUREMENT_READ:
        x[0] = rsi_measurement_read(x);
        return true;
    case RSI_MEASUREMENT_EXTEND:
        x[0] = rsi_measurement_extend(x);
        return true;
    case RSI_TOKEN_INIT: {
        uint8_t challenge[CHALLENGE_SIZE];

        for (int i = 0; i < CHALLENGE_SIZE / 8; i++) {
            stq_le_p(challenge + i * 8, x[1 + i]);
        }
        realm_token(rec, challenge);
        x[0] = RSI_SUCCESS;
        x[1] = TOKEN_MAX;
        return true;
    }
    case RSI_TOKEN_CONTINUE:
        x[0] = rsi_token_continue(rec, x);
        return true;
    case RSI_REALM_CONFIG:
        x[0] = rsi_realm_config(x[1]);
        return true;
    case RSI_IPA_STATE_SET:
        x[0] = rsi_ipa_state_set(cs, x);
        return true;
    case RSI_IPA_STATE_GET:
        x[0] = rsi_ipa_state_get(x);
        return true;
    case RSI_HOST_CALL:
        x[0] = rsi_host_call(x[1]);
        return true;
    case QEMU_PSCI_1_0_FN_PSCI_FEATURES:
        x[0] = (uint32_t)x[1] == SMCCC_VERSION || realm_psci(x[1])
               ? 0 : QEMU_PSCI_RET_NOT_SUPPORTED;
        return true;
    case QEMU_PSCI_0_2_FN64_CPU_ON:
        if (!ipa_protected(x[2])) {
            x[0] = QEMU_PSCI_RET_INVALID_ADDRESS;
            return true;
        }
        return false;
    case QEMU_PSCI_0_2_FN64_AFFINITY_INFO:
        /* A Realm can only ask about one REC (B6.3.1.2). */
        if ((uint32_t)x[2]) {
            x[0] = QEMU_PSCI_RET_INVALID_PARAMS;
            return true;
        }
        return false;
    default:
        if (realm_psci(x[0])) {
            return false;
        }
        qemu_log_mask(LOG_GUEST_ERROR, "Realm: SMC with function 0x%" PRIx64
                      ", which the RMM does not have\n", x[0]);
        x[0] = SMCCC_NOT_SUPPORTED;
        return true;
    }
}

/*
 * The launch
 */

/* The descriptors that the initial measurement goes over (C1.11 to C1.13). */
static void rim_extend(uint8_t desc[256], uint8_t type)
{
    desc[0] = type;
    stq_le_p(desc + 0x8, 256);
    memcpy(desc + 0x10, realm.measurements[0], MEASUREMENT_SIZE);
    realm_hash(desc, 256, realm.measurements[0]);
}

/* RMI_REALM_CREATE's parameters (B4.3.9.4). */
static void rim_init(void)
{
    g_autofree uint8_t *params = g_malloc0(GRANULE_SIZE);
    ARMCPU *cpu = ARM_CPU(first_cpu);
    bool sve = cpu_isar_feature(aa64_sve, cpu);
    bool pmu = arm_feature(&cpu->env, ARM_FEATURE_PMU);

    stq_le_p(params, sve << 1 | pmu << 2);
    params[0x8] = realm.ipa_bits;
    params[0x10] = sve ? cpu->sve_max_vq - 1 : 0;
    params[0x18] = arm_num_brps(cpu) - 1;
    params[0x20] = arm_num_wrps(cpu) - 1;
    params[0x28] = pmu ? pmu_num_counters(&cpu->env) : 0;
    params[0x30] = realm.hash == QCRYPTO_HASH_ALGO_SHA512;
    realm_hash(params, GRANULE_SIZE, realm.measurements[0]);
}

/* RMI_RTT_INIT_RIPAS, for an entry of the translation table (B4.3.18.4). */
static void rim_ripas(hwaddr base, hwaddr top)
{
    uint8_t desc[256] = { 0 };

    stq_le_p(desc + 0x50, base);
    stq_le_p(desc + 0x58, top);
    rim_extend(desc, 2);
}

/* RMI_DATA_CREATE, with the contents measured (B4.3.1.4). */
static void rim_data(ram_addr_t offset)
{
    uint8_t desc[256] = { 0 };

    stq_le_p(desc + 0x50, realm.base + offset);
    stq_le_p(desc + 0x58, 1);
    realm_hash(realm.ram->host + offset, GRANULE_SIZE, desc + 0x60);
    rim_extend(desc, 0);
}

/* RMI_REC_CREATE: only vCPUs that run at first count (B4.3.12.4). */
static void rim_rec(ARMCPU *cpu)
{
    g_autofree uint8_t *params = g_malloc0(GRANULE_SIZE);
    uint8_t desc[256] = { 0 };

    if (cpu->power_state == PSCI_OFF) {
        return;
    }
    stq_le_p(params, 1);
    stq_le_p(params + 0x200, cpu->env.pc);
    for (int i = 0; i < 8; i++) {
        stq_le_p(params + 0x300 + i * 8, cpu->env.xregs[i]);
    }
    realm_hash(params, GRANULE_SIZE, desc + 0x50);
    rim_extend(desc, 1);
}

static void realm_mark_image(void *opaque, hwaddr addr, size_t len)
{
    unsigned long *image = opaque;
    hwaddr first = MAX(addr, realm.base) & ~(GRANULE_SIZE - 1);
    hwaddr end = MIN(addr + len, realm.base + realm.size);

    for (hwaddr ipa = first; ipa < end; ipa += GRANULE_SIZE) {
        set_bit((ipa - realm.base) >> GRANULE_BITS, image);
    }
}

/*
 * All of the Realm's RAM is that to it from the start, which Linux expects
 * (Documentation/arch/arm64/arm-cca.rst), and holds what the reset loaded,
 * granule by granule from the lowest one on. KVM gives the RAM its state in
 * 2 MiB entries of the translation table.
 */
static void realm_launch(void)
{
    unsigned long granules = realm.size >> GRANULE_BITS, i;
    g_autofree unsigned long *image = bitmap_new(granules);
    hwaddr top = realm.base + realm.size;
    CPUState *cs;

    rim_init();
    for (hwaddr ipa = realm.base; ipa < top; ipa += 2 * MiB) {
        rim_ripas(ipa, MIN(ipa + 2 * MiB, top));
    }
    rom_for_each(realm_mark_image, image);
    for (i = find_first_bit(image, granules); i < granules;
         i = find_next_bit(image, granules, i + 1)) {
        rim_data((ram_addr_t)i << GRANULE_BITS);
    }
    CPU_FOREACH(cs) {
        rim_rec(ARM_CPU(cs));
    }
    memset(realm.ripas, RIPAS_RAM, granules);
    ram_block_guard_set(realm.ram, 0, realm.size, true);
    tcg_exclusive_flush_tlbs();
    tcg_private_ram_seal(true);
}

/* Before the reset loads the image again: nothing of the last Realm stays. */
static void rme_guest_reset_enter(Object *obj, ResetType type)
{
    if (!realm.ram) {
        return;
    }
    tcg_private_ram_seal(false);
    realm_set_ripas(0, realm.size, RIPAS_EMPTY);
    memset(realm.measurements, 0, sizeof(realm.measurements));
    for (int i = 0; i < current_machine->smp.max_cpus; i++) {
        g_clear_pointer(&realm.recs[i].token, g_free);
    }
}

static void rme_guest_reset_exit(Object *obj, ResetType type)
{
    if (realm.ram) {
        realm_launch();
    }
}

bool arm_machine_is_realm(MachineState *ms)
{
    return ms->cgs && object_dynamic_cast(OBJECT(ms->cgs), TYPE_RME_GUEST);
}

void arm_realm_init(MachineState *ms, hwaddr base, hwaddr highest, int pa_bits)
{
    RmeGuest *guest = RME_GUEST(ms->cgs);
    MemoryRegion *alias = g_new(MemoryRegion, 1);

    if (!tcg_enabled()) {
        error_report("rme-guest needs TCG");
        exit(1);
    }
    if (!memory_region_is_ram(ms->ram) || !ms->ram->ram_block) {
        error_report("A Realm's RAM has to come from one memory backend");
        exit(1);
    }
    if (ms->maxram_size > ms->ram_size) {
        error_report("A Realm's memory cannot be hotplugged");
        exit(1);
    }
    realm.ram = ms->ram->ram_block;
    realm.base = base;
    realm.size = ms->ram_size;
    realm.ipa_bits = 64 - clz64(highest) + 1;
    realm.unprotected = 1ULL << (realm.ipa_bits - 1);
    if (realm.ipa_bits > pa_bits) {
        error_report("A Realm on this machine needs %d-bit addresses, and "
                     "the CPU has %d-bit ones: try highmem=off",
                     realm.ipa_bits, pa_bits);
        exit(1);
    }
    realm.ripas = g_malloc0(realm.size >> GRANULE_BITS);
    realm.recs = g_new0(RealmRec, ms->smp.max_cpus);
    if (guest->personalization_value) {
        size_t len;
        g_autofree uint8_t *rpv =
            qbase64_decode(guest->personalization_value, -1, &len,
                           &error_fatal);

        if (len > RPV_SIZE) {
            error_report("personalization-value is longer than 64 bytes");
            exit(1);
        }
        memcpy(realm.rpv, rpv, len);
    }
    realm.hash = guest->measurement_algorithm ==
                 RME_GUEST_MEASUREMENT_ALGORITHM_SHA256
                 ? QCRYPTO_HASH_ALGO_SHA256 : QCRYPTO_HASH_ALGO_SHA512;
    tcg_private_ram_init(realm.ram);

    /* Devices are given the memory that the Realm shares by its own IPAs. */
    memory_region_init_alias(alias, OBJECT(ms), "realm-unprotected", ms->ram,
                             0, realm.size);
    memory_region_add_subregion(get_system_memory(), realm.unprotected + base,
                                alias);
    arm_realm = true;
    qemu_register_resettable(OBJECT(guest));
}

static int rme_guest_tcg_init(ConfidentialGuestSupport *cgs, Error **errp)
{
    /* The machine goes on with it: arm_realm_init(). */
    cgs->ready = true;
    return 0;
}

static int rme_guest_kvm_init(ConfidentialGuestSupport *cgs, Error **errp)
{
    error_setg(errp, "rme-guest needs TCG");
    return -1;
}

static char *rme_guest_get_rpv(Object *obj, Error **errp)
{
    return g_strdup(RME_GUEST(obj)->personalization_value);
}

static void rme_guest_set_rpv(Object *obj, const char *value, Error **errp)
{
    RmeGuest *guest = RME_GUEST(obj);

    g_free(guest->personalization_value);
    guest->personalization_value = g_strdup(value);
}

static int rme_guest_get_algorithm(Object *obj, Error **errp)
{
    return RME_GUEST(obj)->measurement_algorithm;
}

static void rme_guest_set_algorithm(Object *obj, int value, Error **errp)
{
    RME_GUEST(obj)->measurement_algorithm = value;
}

static ResettableState *rme_guest_reset_state(Object *obj)
{
    return &RME_GUEST(obj)->reset_state;
}

OBJECT_DEFINE_SIMPLE_TYPE_WITH_INTERFACES(RmeGuest, rme_guest, RME_GUEST,
                                          CONFIDENTIAL_GUEST_SUPPORT,
                                          { TYPE_USER_CREATABLE },
                                          { TYPE_RESETTABLE_INTERFACE }, { })

static void rme_guest_class_init(ObjectClass *oc, const void *data)
{
    ConfidentialGuestSupportClass *klass = CONFIDENTIAL_GUEST_SUPPORT_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    klass->kvm_init = rme_guest_kvm_init;
    klass->tcg_init = rme_guest_tcg_init;
    rc->phases.enter = rme_guest_reset_enter;
    /* What the other resets load and set is all there by then. */
    rc->phases.exit = rme_guest_reset_exit;
    rc->get_state = rme_guest_reset_state;

    object_class_property_add_str(oc, "personalization-value",
                                  rme_guest_get_rpv, rme_guest_set_rpv);
    object_class_property_set_description(oc, "personalization-value",
        "Realm Personalization Value (up to 64 bytes, encoded with base64)");
    object_class_property_add_enum(oc, "measurement-algorithm",
                                   "RmeGuestMeasurementAlgorithm",
                                   &RmeGuestMeasurementAlgorithm_type_info,
                                   rme_guest_get_algorithm,
                                   rme_guest_set_algorithm);
    object_class_property_set_description(oc, "measurement-algorithm",
        "Hash algorithm of the Realm's measurements");
}

static void rme_guest_init(Object *obj)
{
    RME_GUEST(obj)->measurement_algorithm =
        RME_GUEST_MEASUREMENT_ALGORITHM_SHA512;
}

static void rme_guest_finalize(Object *obj)
{
    g_free(RME_GUEST(obj)->personalization_value);
}
