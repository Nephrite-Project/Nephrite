/*
 * AMD's SEV firmware, and KVM's part in launching guests, for TCG
 *
 * target/i386/sev.c launches a guest through KVM, which has the AMD Secure
 * Processor's firmware do most of the work. This file answers both for a
 * guest that TCG runs: SEV's and SEV-ES's commands as the Secure Encrypted
 * Virtualization API, AMD 55766 rev. 3.24, defines them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <linux/kvm.h>
#include <linux/psp-sev.h>
#include "qemu/cutils.h"
#include "qemu/guest-random.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "coco.h"
#include "crypto/aes.h"
#include "crypto/hash.h"
#include "crypto/hmac.h"
#include "exec/target_page.h"
#include "kvm/cpuid.h"
#include "crypto/p384.h"
#include "sev.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "tcg/sev-fw.h"

/* PLATFORM_STATUS: guests run. */
#define SEV_PLATFORM_WORKING 2

/*
 * A SEV certificate (Appendix C.1). The keys are ECDSA and ECDH ones on
 * P-384, whose numbers are 72-byte little-endian, and signatures cover what is
 * before the first of them.
 */
typedef struct QEMU_PACKED SevSignature {
    uint32_t usage;
    uint32_t algo;
    uint8_t r[72];
    uint8_t s[72];
    uint8_t reserved[368];
} SevSignature;

typedef struct QEMU_PACKED SevCert {
    uint32_t version;
    uint8_t api_major;
    uint8_t api_minor;
    uint8_t reserved_6[2];
    uint32_t usage;
    uint32_t algo;
    uint32_t curve;
    uint8_t qx[72];
    uint8_t qy[72];
    uint8_t reserved_a4[880];
    SevSignature sig[2];
} SevCert;
QEMU_BUILD_BUG_ON(sizeof(SevCert) != 0x824);
QEMU_BUILD_BUG_ON(offsetof(SevCert, sig) != 0x414);

#define SEV_USAGE_INVALID   0x1000
#define SEV_USAGE_OCA       0x1001
#define SEV_USAGE_PEK       0x1002
#define SEV_USAGE_PDH       0x1003
#define SEV_USAGE_CEK       0x1004
#define SEV_ALGO_ECDSA      0x002
#define SEV_ALGO_ECDH       0x003
#define SEV_CURVE_P384      2

/* LAUNCH_START's session: the guest owner's keys (Table 45). */
typedef struct QEMU_PACKED SevSession {
    uint8_t nonce[16];
    uint8_t wrap_tk[32];
    uint8_t wrap_iv[16];
    uint8_t wrap_mac[32];
    uint8_t policy_mac[32];
} SevSession;

/* LAUNCH_SECRET's packet header (Table 55). */
typedef struct QEMU_PACKED SevPacket {
    uint32_t flags;
    uint8_t iv[16];
    uint8_t mac[32];
} SevPacket;

/* ATTESTATION's report (Table 60). */
typedef struct QEMU_PACKED SevReport {
    uint8_t mnonce[16];
    uint8_t digest[32];
    uint32_t policy;
    uint32_t sig_usage;
    uint32_t sig_algo;
    uint32_t reserved;
    uint8_t r[72];
    uint8_t s[72];
} SevReport;

/* LAUNCH_MEASURE's output (Table 52): the HMAC and the nonce it covers. */
typedef struct QEMU_PACKED SevMeasurement {
    uint8_t measure[32];
    uint8_t mnonce[16];
} SevMeasurement;

typedef struct SevFw {
    bool snp;
    bool es;
    uint32_t policy;
    uint64_t vmsa_features;
    /* GCTX: the transport keys and the launch digest. */
    uint8_t tek[16];
    uint8_t tik[16];
    QCryptoHash *ld;
    uint8_t digest[32];
    SevMeasurement measurement;
    bool measured;
} SevFw;

static SevFw fw;

/*
 * What LAUNCH_UPDATE_DATA took from flash, which a reset leaves as it was: a
 * new guest is launched from it again.
 */
typedef struct SevFlash {
    uint8_t *host;
    uint32_t len;
} SevFlash;

static GArray *flash;

bool sev_fw_init(bool snp, bool es, int cbitpos, Error **errp)
{
    fw.snp = snp;
    fw.es = es;
    fw.vmsa_features = 0;
    x86_coco_init(snp ? X86_COCO_SEV_SNP : es ? X86_COCO_SEV_ES : X86_COCO_SEV,
                  1ULL << cbitpos, 0);
    return true;
}

void sev_fw_add_ram(RAMBlock *rb)
{
    coco_sev_ram_add(rb);
}

void sev_fw_add_private_ram(RAMBlock *rb)
{
    coco_private_ram_add(rb);
}

int sev_fw_set_tsc_khz(uint32_t tsc_khz)
{
    x86_coco.tsc_khz = tsc_khz;
    return 0;
}

void sev_fw_set_virtual_tom(uint64_t vtom)
{
    x86_coco.vtom = vtom;
}

void sev_fw_set_multi_vmpl(bool on, uint64_t features, int device_vmpl)
{
    x86_coco.multi_vmpl = on;
    x86_coco.vmpl_features = features;
    x86_coco.device_vmpl = device_vmpl;
}

void sev_fw_set_implicit_conversion(bool on)
{
    x86_coco.strict = !on;
}

void sev_fw_set_page_state_debug(bool on)
{
    x86_coco.page_state_debug = on;
}

int sev_fw_get_cpuid(CPUState *cs, struct kvm_cpuid2 *cpuid)
{
    g_autofree struct kvm_cpuid_entry2 *entries =
        g_new0(struct kvm_cpuid_entry2, KVM_MAX_CPUID_ENTRIES);
    uint32_t n = kvm_x86_build_cpuid(cpu_env(cs), entries, 0);

    if (fw.vmsa_features & SVM_SEV_FEAT_SECURE_AVIC) {
        /* The hypervisor's leaves, which these guests go by. */
        for (uint32_t leaf = 0x40000000; leaf <= 0x40000001; leaf++) {
            struct kvm_cpuid_entry2 *c = &entries[n++];

            assert(n <= KVM_MAX_CPUID_ENTRIES);
            c->function = leaf;
            cpu_x86_cpuid(cpu_env(cs), leaf, 0, &c->eax, &c->ebx, &c->ecx,
                          &c->edx);
        }
    }
    if (n > cpuid->nent) {
        return -E2BIG;
    }
    memcpy(cpuid->entries, entries, n * sizeof(*entries));
    cpuid->nent = n;
    return 0;
}

static void sev_ld_update(const void *data, size_t len)
{
    qcrypto_hash_update(fw.ld, data, len, &error_abort);
}

static void sev_update_data(RAMBlock *rb, ram_addr_t offset, uint8_t *host,
                            uint32_t len)
{
    sev_ld_update(host, len);
    coco_sev_encrypt(rb, offset, len);
}

static void sha256(const void *buf, size_t len, uint8_t digest[32])
{
    size_t n = 32;

    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, buf, len, &digest, &n,
                       &error_abort);
}

static void hmac_sha256(const uint8_t *key, size_t key_len,
                        const struct iovec *iov, int niov, uint8_t mac[32])
{
    g_autoptr(QCryptoHmac) hmac = qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA256,
                                                   key, key_len, &error_abort);
    size_t n = 32;

    qcrypto_hmac_bytesv(hmac, iov, niov, &mac, &n, &error_abort);
}

/* The KDF of NIST SP 800-108, in counter mode with HMAC-SHA-256. */
static void sev_kdf(const uint8_t *key, size_t key_len, const char *label,
                    const uint8_t *context, size_t context_len, uint8_t *out,
                    size_t len)
{
    uint32_t i = cpu_to_le32(1), bits = cpu_to_le32(len * 8);
    const uint8_t zero = 0;
    struct iovec iov[] = {
        { &i, sizeof(i) },
        { (void *)label, strlen(label) },
        { (void *)&zero, 1 },
        { (void *)context, context_len },
        { &bits, sizeof(bits) },
    };
    uint8_t block[32];

    g_assert(len <= sizeof(block));
    hmac_sha256(key, key_len, iov, ARRAY_SIZE(iov), block);
    memcpy(out, block, len);
}

static void aes128_ctr(const uint8_t key[16], const uint8_t iv[16],
                       uint8_t *buf, size_t len)
{
    uint8_t ctr[16], stream[16];
    AES_KEY aes;

    AES_set_encrypt_key(key, 128, &aes);
    memcpy(ctr, iv, sizeof(ctr));
    for (size_t i = 0; i < len; i++) {
        if (i % 16 == 0) {
            AES_encrypt(ctr, stream, &aes);
            for (int j = 15; j >= 0 && !++ctr[j]; j--) {
                /* the carry */
            }
        }
        buf[i] ^= stream[i % 16];
    }
}

static void le_number(uint8_t out[72], const uint8_t be[P384_BYTES])
{
    memset(out, 0, 72);
    for (int i = 0; i < P384_BYTES; i++) {
        out[i] = be[P384_BYTES - 1 - i];
    }
}

static void be_number(uint8_t be[P384_BYTES], const uint8_t in[72])
{
    for (int i = 0; i < P384_BYTES; i++) {
        be[i] = in[P384_BYTES - 1 - i];
    }
}

/*
 * A constant stands for the chip's secret, so that anyone can derive its
 * keys: what they sign shows that software can obtain and check it.
 */
void sev_fw_chip_derive(const char *label, const void *data, size_t len,
                        uint8_t out[48])
{
    static const uint8_t secret[] = "Nephrite's emulated AMD chip";
    g_autoptr(QCryptoHmac) hmac = qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA384,
                                                   secret, sizeof(secret),
                                                   &error_abort);
    struct iovec iov[] = {
        { (void *)label, strlen(label) + 1 },
        { (void *)data, len },
    };
    size_t n = 48;

    qcrypto_hmac_bytesv(hmac, iov, ARRAY_SIZE(iov), &out, &n, &error_abort);
}

/* The platform's keys, by the usages that their certificates have. */
static void sev_key(uint32_t usage, uint8_t d[P384_BYTES])
{
    uint8_t seed[48];

    usage = cpu_to_le32(usage);
    sev_fw_chip_derive("SEV", &usage, sizeof(usage), seed);
    p384_private(seed, d);
}

/* ECDSA with SHA-256, whose digest is the number's lower part. */
static void sev_sign(uint32_t usage, const void *buf, size_t len,
                     uint8_t r[72], uint8_t s[72])
{
    uint8_t d[P384_BYTES], digest[P384_BYTES] = { 0 };
    uint8_t rn[P384_BYTES], sn[P384_BYTES];

    sev_key(usage, d);
    sha256(buf, len, digest + 16);
    p384_sign(d, digest, rn, sn);
    le_number(r, rn);
    le_number(s, sn);
}

static void sev_cert(uint32_t usage, uint32_t signer1, uint32_t signer2,
                     SevCert *c)
{
    const uint32_t signer[] = { signer1, signer2 };
    uint8_t d[P384_BYTES];
    P384Point q;

    memset(c, 0, sizeof(*c));
    c->version = cpu_to_le32(1);
    if (usage == SEV_USAGE_PEK) {
        c->api_major = SEV_FW_API_MAJOR;
        c->api_minor = SEV_FW_API_MINOR;
    }
    c->usage = cpu_to_le32(usage);
    c->algo = cpu_to_le32(usage == SEV_USAGE_PDH ? SEV_ALGO_ECDH
                                                 : SEV_ALGO_ECDSA);
    c->curve = cpu_to_le32(SEV_CURVE_P384);
    sev_key(usage, d);
    p384_public(d, &q);
    le_number(c->qx, q.x);
    le_number(c->qy, q.y);
    for (int i = 0; i < ARRAY_SIZE(signer); i++) {
        c->sig[i].usage = cpu_to_le32(signer[i]);
        if (signer[i] != SEV_USAGE_INVALID) {
            c->sig[i].algo = cpu_to_le32(SEV_ALGO_ECDSA);
            sev_sign(signer[i], c, offsetof(SevCert, sig), c->sig[i].r,
                     c->sig[i].s);
        }
    }
}

/*
 * PDH_CERT_EXPORT: the PDH, which the PEK signs, and the chain: the PEK, which
 * the OCA and the CEK sign, the OCA, which signs itself, and the CEK, which no
 * AMD key signs here.
 */
static int sev_pdh_cert_export(struct sev_user_data_pdh_cert_export *e,
                               int *error)
{
    SevCert c;
    uint8_t *chain;

    if (e->pdh_cert_len < sizeof(c) || e->cert_chain_len < 3 * sizeof(c)) {
        e->pdh_cert_len = sizeof(c);
        e->cert_chain_len = 3 * sizeof(c);
        *error = SEV_RET_INVALID_LEN;
        return -EIO;
    }
    sev_cert(SEV_USAGE_PDH, SEV_USAGE_PEK, SEV_USAGE_INVALID, &c);
    memcpy((void *)(uintptr_t)e->pdh_cert_address, &c, sizeof(c));
    chain = (uint8_t *)(uintptr_t)e->cert_chain_address;
    sev_cert(SEV_USAGE_PEK, SEV_USAGE_OCA, SEV_USAGE_CEK, &c);
    memcpy(chain, &c, sizeof(c));
    sev_cert(SEV_USAGE_OCA, SEV_USAGE_OCA, SEV_USAGE_INVALID, &c);
    memcpy(chain + sizeof(c), &c, sizeof(c));
    sev_cert(SEV_USAGE_CEK, SEV_USAGE_INVALID, SEV_USAGE_INVALID, &c);
    memcpy(chain + 2 * sizeof(c), &c, sizeof(c));
    e->pdh_cert_len = sizeof(c);
    e->cert_chain_len = 3 * sizeof(c);
    return 0;
}

static int sev_get_id2(struct sev_user_data_get_id2 *id2, int *error)
{
    uint8_t id[48], full[64] = { 0 };

    if (id2->length < sizeof(full)) {
        id2->length = sizeof(full);
        *error = SEV_RET_INVALID_LEN;
        return -EIO;
    }
    /* As the CHIP_ID of SEV-SNP's attestation reports. */
    sev_fw_chip_derive("CHIP_ID", NULL, 0, id);
    memcpy(full, id, sizeof(id));
    memcpy((void *)(uintptr_t)id2->address, full, sizeof(full));
    id2->length = sizeof(full);
    return 0;
}

/*
 * The transport keys that the guest owner wrapped with a key they share with
 * the platform's PDH.
 */
static int sev_session(const struct kvm_sev_launch_start *start, int *error)
{
    const SevCert *owner = (const SevCert *)(uintptr_t)start->dh_uaddr;
    const SevSession *s = (const SevSession *)(uintptr_t)start->session_uaddr;
    uint8_t d[P384_BYTES], z[P384_BYTES], master[16], kek[16], kik[16];
    uint8_t tk[32], mac[32];
    uint32_t policy = cpu_to_le32(start->policy);
    struct iovec iov = { (void *)s->wrap_tk, sizeof(s->wrap_tk) };
    P384Point q;

    if (start->dh_len < sizeof(*owner) || start->session_len < sizeof(*s)) {
        *error = SEV_RET_INVALID_LEN;
        return -EIO;
    }
    be_number(q.x, owner->qx);
    be_number(q.y, owner->qy);
    sev_key(SEV_USAGE_PDH, d);
    if (le32_to_cpu(owner->curve) != SEV_CURVE_P384 || !p384_ecdh(d, &q, z)) {
        *error = SEV_RET_INVALID_CERTIFICATE;
        return -EIO;
    }
    sev_kdf(z, sizeof(z), "sev-master-secret", s->nonce, sizeof(s->nonce),
            master, sizeof(master));
    sev_kdf(master, sizeof(master), "sev-kek", NULL, 0, kek, sizeof(kek));
    sev_kdf(master, sizeof(master), "sev-kik", NULL, 0, kik, sizeof(kik));
    hmac_sha256(kik, sizeof(kik), &iov, 1, mac);
    if (memcmp(mac, s->wrap_mac, sizeof(mac))) {
        *error = SEV_RET_BAD_MEASUREMENT;
        return -EIO;
    }
    memcpy(tk, s->wrap_tk, sizeof(tk));
    aes128_ctr(kek, s->wrap_iv, tk, sizeof(tk));
    memcpy(fw.tek, tk, sizeof(fw.tek));
    memcpy(fw.tik, tk + sizeof(fw.tek), sizeof(fw.tik));
    iov = (struct iovec) { &policy, sizeof(policy) };
    hmac_sha256(fw.tik, sizeof(fw.tik), &iov, 1, mac);
    if (memcmp(mac, s->policy_mac, sizeof(mac))) {
        *error = SEV_RET_BAD_MEASUREMENT;
        return -EIO;
    }
    return 0;
}

static int sev_launch_start(struct kvm_sev_launch_start *start, int *error)
{
    /* The API version that the policy asks for at least. */
    if (((start->policy >> 16 & 0xff) << 8 | start->policy >> 24) >
        (SEV_FW_API_MAJOR << 8 | SEV_FW_API_MINOR)) {
        *error = SEV_RET_POLICY_FAILURE;
        return -EIO;
    }
    fw.policy = start->policy;
    if (start->dh_uaddr) {
        int ret = sev_session(start, error);

        if (ret) {
            return ret;
        }
    } else {
        /* Without an owner, there are no keys to share: they are 0. */
        memset(fw.tek, 0, sizeof(fw.tek));
        memset(fw.tik, 0, sizeof(fw.tik));
    }
    if (fw.ld) {
        qcrypto_hash_free(fw.ld);
    }
    fw.ld = qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA256, &error_abort);
    fw.measured = false;
    coco_sev_new_key();
    start->handle = 1;
    RCU_READ_LOCK_GUARD();
    for (guint i = 0; flash && i < flash->len; i++) {
        SevFlash *f = &g_array_index(flash, SevFlash, i);
        ram_addr_t offset;
        RAMBlock *rb = qemu_ram_block_from_host(f->host, false, &offset);

        sev_update_data(rb, offset, f->host, f->len);
    }
    return 0;
}

/* The memory is encrypted in place, and measured as it was. */
static int sev_launch_update_data(struct kvm_sev_launch_update_data *update,
                                  int *error)
{
    uint8_t *host = (uint8_t *)(uintptr_t)update->uaddr;
    ram_addr_t offset;
    RAMBlock *rb;

    if (update->uaddr & 15 || update->len & 15) {
        *error = update->len & 15 ? SEV_RET_INVALID_LEN
                                  : SEV_RET_INVALID_ADDRESS;
        return -EIO;
    }
    RCU_READ_LOCK_GUARD();
    rb = qemu_ram_block_from_host(host, false, &offset);
    if (!rb) {
        *error = SEV_RET_INVALID_ADDRESS;
        return -EFAULT;
    }
    if (memory_region_is_romd(rb->mr) || rb->mr->readonly) {
        SevFlash f = { host, update->len };

        if (!flash) {
            flash = g_array_new(false, false, sizeof(SevFlash));
        }
        g_array_append_val(flash, f);
    }
    sev_update_data(rb, offset, host, update->len);
    return 0;
}

static void vmsa_seg(struct vmcb_seg *seg, const SegmentCache *sc)
{
    seg->selector = sc->selector;
    seg->attrib = ((sc->flags >> 8) & 0xff) | ((sc->flags >> 12) & 0xf00);
    seg->limit = sc->limit;
    seg->base = sc->base;
}

/*
 * The VMSA that KVM makes of a vCPU's registers at launch, which the launch
 * digest covers: with EFER.SVME and CR4.MCE, which it keeps set in every
 * guest, and CR0 without the CD and NW that caching ignores.
 */
void sev_fw_build_vmsa(CPUX86State *env, struct sev_es_save_area *vmsa)
{
    memset(vmsa, 0, sizeof(*vmsa));
    vmsa_seg(&vmsa->es, &env->segs[R_ES]);
    vmsa_seg(&vmsa->cs, &env->segs[R_CS]);
    vmsa_seg(&vmsa->ss, &env->segs[R_SS]);
    vmsa_seg(&vmsa->ds, &env->segs[R_DS]);
    vmsa_seg(&vmsa->fs, &env->segs[R_FS]);
    vmsa_seg(&vmsa->gs, &env->segs[R_GS]);
    vmsa_seg(&vmsa->ldtr, &env->ldt);
    vmsa_seg(&vmsa->tr, &env->tr);
    vmsa->gdtr.base = env->gdt.base;
    vmsa->gdtr.limit = env->gdt.limit;
    vmsa->idtr.base = env->idt.base;
    vmsa->idtr.limit = env->idt.limit;
    vmsa->efer = env->efer | MSR_EFER_SVME;
    vmsa->cr4 = env->cr[4] | CR4_MCE_MASK;
    vmsa->cr3 = env->cr[3];
    vmsa->cr0 = env->cr[0] & ~(uint64_t)(CR0_CD_MASK | CR0_NW_MASK);
    vmsa->dr7 = env->dr[7];
    vmsa->dr6 = env->dr[6];
    vmsa->rflags = env->eflags | 2;
    vmsa->rip = env->eip;
    vmsa->g_pat = env->pat;
    vmsa->rax = env->regs[R_EAX];
    vmsa->rcx = env->regs[R_ECX];
    vmsa->rdx = env->regs[R_EDX];
    vmsa->rbx = env->regs[R_EBX];
    vmsa->rsp = env->regs[R_ESP];
    vmsa->rbp = env->regs[R_EBP];
    vmsa->rsi = env->regs[R_ESI];
    vmsa->rdi = env->regs[R_EDI];
    vmsa->r8 = env->regs[R_R8];
    vmsa->r9 = env->regs[R_R9];
    vmsa->r10 = env->regs[R_R10];
    vmsa->r11 = env->regs[R_R11];
    vmsa->r12 = env->regs[R_R12];
    vmsa->r13 = env->regs[R_R13];
    vmsa->r14 = env->regs[R_R14];
    vmsa->r15 = env->regs[R_R15];
    vmsa->sev_features = fw.vmsa_features;
    vmsa->virtual_tom = x86_coco.vtom;
    vmsa->xcr0 = env->xcr0;
    vmsa->mxcsr = env->mxcsr;
    vmsa->x87_fcw = env->fpuc;
}

static int sev_launch_update_vmsa(void)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        g_autofree uint8_t *page = g_malloc0(TARGET_PAGE_SIZE);

        sev_fw_build_vmsa(cpu_env(cs), (struct sev_es_save_area *)page);
        sev_ld_update(page, TARGET_PAGE_SIZE);
    }
    return 0;
}

static int sev_launch_measure(struct kvm_sev_launch_measure *m, int *error)
{
    if (m->len < sizeof(fw.measurement)) {
        m->len = sizeof(fw.measurement);
        *error = SEV_RET_INVALID_LEN;
        return -EIO;
    }
    if (!fw.measured) {
        g_autoptr(QCryptoHmac) hmac = NULL;
        const uint8_t head[4] = {
            0x04, SEV_FW_API_MAJOR, SEV_FW_API_MINOR, SEV_FW_API_BUILD
        };
        uint32_t policy = cpu_to_le32(fw.policy);
        struct iovec iov[] = {
            { (void *)head, sizeof(head) },
            { &policy, sizeof(policy) },
            { fw.digest, sizeof(fw.digest) },
            { fw.measurement.mnonce, sizeof(fw.measurement.mnonce) },
        };
        uint8_t *digest = fw.digest, *measure = fw.measurement.measure;
        size_t len = sizeof(fw.digest);

        qcrypto_hash_finalize_bytes(fw.ld, &digest, &len, &error_abort);
        qemu_guest_getrandom_nofail(fw.measurement.mnonce,
                                    sizeof(fw.measurement.mnonce));
        hmac = qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA256, fw.tik,
                                sizeof(fw.tik), &error_abort);
        len = sizeof(fw.measurement.measure);
        qcrypto_hmac_bytesv(hmac, iov, ARRAY_SIZE(iov), &measure, &len,
                            &error_abort);
        fw.measured = true;
    }
    memcpy((void *)(uintptr_t)m->uaddr, &fw.measurement,
           sizeof(fw.measurement));
    m->len = sizeof(fw.measurement);
    return 0;
}

/* LAUNCH_SECRET: the owner's secret goes into the guest's memory. */
static int sev_launch_secret(struct kvm_sev_launch_secret *l, int *error)
{
    const SevPacket *h = (const SevPacket *)(uintptr_t)l->hdr_uaddr;
    uint8_t *host = (uint8_t *)(uintptr_t)l->guest_uaddr;
    uint32_t guest_len = cpu_to_le32(l->guest_len);
    uint32_t trans_len = cpu_to_le32(l->trans_len);
    const uint8_t context = 0x01;
    g_autofree uint8_t *plain = NULL;
    uint8_t mac[32];
    ram_addr_t offset;
    RAMBlock *rb;

    if (l->hdr_len < sizeof(*h) || l->guest_len != l->trans_len ||
        (l->guest_len & 15) || !l->guest_len || l->guest_len > 16 * KiB) {
        *error = SEV_RET_INVALID_LEN;
        return -EIO;
    }
    if ((uintptr_t)host & 15) {
        *error = SEV_RET_INVALID_ADDRESS;
        return -EIO;
    }
    {
        struct iovec iov[] = {
            { (void *)&context, 1 },
            { (void *)&h->flags, sizeof(h->flags) },
            { (void *)h->iv, sizeof(h->iv) },
            { &guest_len, sizeof(guest_len) },
            { &trans_len, sizeof(trans_len) },
            { (void *)(uintptr_t)l->trans_uaddr, l->trans_len },
            { fw.measurement.measure, sizeof(fw.measurement.measure) },
        };

        hmac_sha256(fw.tik, sizeof(fw.tik), iov, ARRAY_SIZE(iov), mac);
    }
    if (memcmp(mac, h->mac, sizeof(mac))) {
        *error = SEV_RET_BAD_MEASUREMENT;
        return -EIO;
    }
    plain = g_memdup2((void *)(uintptr_t)l->trans_uaddr, l->trans_len);
    aes128_ctr(fw.tek, h->iv, plain, l->trans_len);
    /* The compressed flag says that the secret is, which none here is. */
    if (le32_to_cpu(h->flags) & 1) {
        *error = SEV_RET_UNSUPPORTED;
        return -EIO;
    }
    RCU_READ_LOCK_GUARD();
    rb = qemu_ram_block_from_host(host, false, &offset);
    if (!rb) {
        *error = SEV_RET_INVALID_ADDRESS;
        return -EFAULT;
    }
    memcpy(host, plain, l->guest_len);
    coco_sev_encrypt(rb, offset, l->guest_len);
    return 0;
}

static int sev_attestation(struct kvm_sev_attestation_report *a, int *error)
{
    SevReport r = {
        .policy = cpu_to_le32(fw.policy),
        .sig_usage = cpu_to_le32(SEV_USAGE_PEK),
        .sig_algo = cpu_to_le32(SEV_ALGO_ECDSA),
    };

    if (a->len < sizeof(r)) {
        a->len = sizeof(r);
        *error = SEV_RET_INVALID_LEN;
        return -EIO;
    }
    memcpy(r.mnonce, a->mnonce, sizeof(r.mnonce));
    memcpy(r.digest, fw.digest, sizeof(r.digest));
    sev_sign(SEV_USAGE_PEK, &r, offsetof(SevReport, sig_usage), r.r, r.s);
    memcpy((void *)(uintptr_t)a->uaddr, &r, sizeof(r));
    a->len = sizeof(r);
    return 0;
}

int sev_fw_guest_command(int cmd, void *data, int *error)
{
    int unused;

    error = error ?: &unused;
    *error = SEV_RET_SUCCESS;
    switch (cmd) {
    case KVM_SEV_INIT:
    case KVM_SEV_ES_INIT:
        return 0;
    case KVM_SEV_INIT2:
        fw.vmsa_features = ((struct kvm_sev_init *)data)->vmsa_features |
                           (fw.snp ? SVM_SEV_FEAT_SNP_ACTIVE : 0);
        x86_coco.features = fw.vmsa_features;
        return 0;
    case KVM_SEV_LAUNCH_START:
        return sev_launch_start(data, error);
    case KVM_SEV_LAUNCH_UPDATE_DATA:
        return sev_launch_update_data(data, error);
    case KVM_SEV_LAUNCH_UPDATE_VMSA:
        return sev_launch_update_vmsa();
    case KVM_SEV_LAUNCH_SECRET:
        return sev_launch_secret(data, error);
    case KVM_SEV_GET_ATTESTATION_REPORT:
        return sev_attestation(data, error);
    case KVM_SEV_LAUNCH_MEASURE:
        return sev_launch_measure(data, error);
    case KVM_SEV_SNP_LAUNCH_START:
    case KVM_SEV_SNP_LAUNCH_UPDATE:
    case KVM_SEV_SNP_LAUNCH_FINISH:
        return snp_fw_command(cmd, data, error);
    case KVM_SEV_LAUNCH_FINISH:
        return 0;
    default:
        *error = SEV_RET_INVALID_COMMAND;
        return -EINVAL;
    }
}

int sev_fw_platform_command(int cmd, void *data, int *error)
{
    int unused;

    error = error ?: &unused;
    *error = SEV_RET_SUCCESS;
    switch (cmd) {
    case SEV_PLATFORM_STATUS: {
        struct sev_user_data_status *status = data;

        *status = (struct sev_user_data_status) {
            .api_major = SEV_FW_API_MAJOR,
            .api_minor = SEV_FW_API_MINOR,
            .build = SEV_FW_API_BUILD,
            .state = SEV_PLATFORM_WORKING,
            .flags = SEV_STATUS_FLAGS_CONFIG_ES,
            .guest_count = 1,
        };
        return 0;
    }
    case SEV_PDH_CERT_EXPORT:
        return sev_pdh_cert_export(data, error);
    case SEV_GET_ID2:
        return sev_get_id2(data, error);
    default:
        *error = SEV_RET_INVALID_COMMAND;
        return -EINVAL;
    }
}
