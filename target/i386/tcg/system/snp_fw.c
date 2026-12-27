/*
 * AMD's SEV-SNP firmware, for TCG
 *
 * The launch of a SEV-SNP guest, as target/i386/sev.c asks KVM for it, and
 * the messages between the guest and the firmware: what the SEV Secure Nested
 * Paging Firmware ABI Specification, AMD 56860 rev. 1.58, defines, which its
 * section and table numbers below are of.
 *
 * An attestation report says that the guest runs on this emulator, not that
 * anything protects it: see sev_fw_chip_derive().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <linux/kvm.h>
#include <linux/psp-sev.h>
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "coco.h"
#include "accel/tcg/confidential.h"
#include "crypto/aes-gcm.h"
#include "crypto/hash.h"
#include "exec/target_page.h"
#include "hw/core/boards.h"
#include "hw/i386/x86.h"
#include "crypto/p384.h"
#include "sev.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "tcg/sev-fw.h"
#include "trace.h"

#define SHA384 48

/* TCB_VERSION of "Milan" and "Genoa" (Table 4), and of "Turin" (Table 3). */
#define SNP_SPL_BOOT_LOADER 4
#define SNP_SPL_TEE         0
#define SNP_SPL_SNP         24
#define SNP_SPL_MICROCODE   219

#define SNP_POLICY_ABI_MINOR(p) ((p) & 0xff)
#define SNP_POLICY_ABI_MAJOR(p) (((p) >> 8) & 0xff)
#define SNP_POLICY_SMT      (1ULL << 16)
#define SNP_POLICY_ONE      (1ULL << 17)
#define SNP_POLICY_RESERVED (~0ULL << 26)

/* Where KVM has the VMSAs that it launches a guest with. */
#define SNP_VMSA_GPA        0xfffffffff000ULL

/* Table 70. */
typedef struct QEMU_PACKED PageInfo {
    uint8_t digest_cur[SHA384];
    uint8_t contents[SHA384];
    uint16_t length;
    uint8_t page_type;
    uint8_t imi_page;
    uint32_t perms;
    uint64_t gpa;
} PageInfo;
QEMU_BUILD_BUG_ON(sizeof(PageInfo) != 0x70);

/* Table 75. */
typedef struct QEMU_PACKED IDBlock {
    uint8_t ld[SHA384];
    uint8_t family_id[16];
    uint8_t image_id[16];
    uint32_t version;
    uint32_t guest_svn;
    uint64_t policy;
} IDBlock;
QEMU_BUILD_BUG_ON(sizeof(IDBlock) != KVM_SEV_SNP_ID_BLOCK_SIZE);

/* Table 100. */
typedef struct QEMU_PACKED GuestMessage {
    uint8_t authtag[32];
    uint64_t seqno;
    uint64_t reserved_28;
    uint8_t algo;
    uint8_t hdr_version;
    uint16_t hdr_size;
    uint8_t type;
    uint8_t version;
    uint16_t size;
    uint32_t reserved_38;
    uint8_t vmpck;
    uint8_t reserved_3d[35];
    uint8_t payload[4000];
} GuestMessage;
QEMU_BUILD_BUG_ON(sizeof(GuestMessage) != 4096);
QEMU_BUILD_BUG_ON(offsetof(GuestMessage, payload) != 0x60);

enum {
    MSG_CPUID_REQ = 1,
    MSG_KEY_REQ = 3,
    MSG_REPORT_REQ = 5,
    MSG_TSC_INFO_REQ = 17,
};

/* Table 23. */
typedef struct QEMU_PACKED Report {
    uint32_t version;
    uint32_t guest_svn;
    uint64_t policy;
    uint8_t family_id[16];
    uint8_t image_id[16];
    uint32_t vmpl;
    uint32_t signature_algo;
    uint64_t current_tcb;
    uint64_t platform_info;
    uint32_t key_info;
    uint32_t reserved_4c;
    uint8_t report_data[64];
    uint8_t measurement[SHA384];
    uint8_t host_data[32];
    uint8_t id_key_digest[SHA384];
    uint8_t author_key_digest[SHA384];
    uint8_t report_id[32];
    uint8_t report_id_ma[32];
    uint64_t reported_tcb;
    uint8_t cpuid_fam_id;
    uint8_t cpuid_mod_id;
    uint8_t cpuid_step;
    uint8_t reserved_18b[21];
    uint8_t chip_id[64];
    uint64_t committed_tcb;
    uint8_t current_version[4];
    uint8_t committed_version[4];
    uint64_t launch_tcb;
    uint64_t launch_mit_vector;
    uint64_t current_mit_vector;
    uint8_t reserved_208[152];
    uint8_t signature[512];
} Report;
QEMU_BUILD_BUG_ON(offsetof(Report, chip_id) != 0x1a0);
QEMU_BUILD_BUG_ON(offsetof(Report, signature) != 0x2a0);
QEMU_BUILD_BUG_ON(sizeof(Report) != 0x4a0);

/* The guest context (Table 6). */
static struct {
    bool launched;
    uint64_t policy;
    uint8_t gosvw[16];
    uint8_t ld[SHA384];
    uint8_t vmpck[4][32];
    uint64_t msg_count[4];
    uint8_t host_data[32];
    IDBlock id_block;
    uint8_t id_key_digest[SHA384];
    bool author_key_en;
    uint8_t author_key_digest[SHA384];
    bool vcek_dis;
    uint8_t report_id[32];
} gctx;

static void sha384(const void *buf, size_t len, uint8_t digest[SHA384])
{
    size_t n = SHA384;

    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA384, buf, len, &digest, &n,
                       &error_abort);
}

static uint64_t snp_tcb(void)
{
    uint32_t fms = cpu_env(first_cpu)->cpuid_version;

    if (x86_cpu_family(fms) >= 0x1a) {
        return (uint64_t)SNP_SPL_MICROCODE << 56 | SNP_SPL_SNP << 24 |
               SNP_SPL_TEE << 16 | SNP_SPL_BOOT_LOADER << 8;
    }
    return (uint64_t)SNP_SPL_MICROCODE << 56 | (uint64_t)SNP_SPL_SNP << 48 |
           SNP_SPL_TEE << 8 | SNP_SPL_BOOT_LOADER;
}

static void snp_vcek(uint8_t d[P384_BYTES])
{
    uint64_t tcb = cpu_to_le64(snp_tcb());
    uint8_t seed[SHA384];

    sev_fw_chip_derive("VCEK", &tcb, sizeof(tcb), seed);
    p384_private(seed, d);
}

/* Numbers in signatures and keys are 72-byte little-endian (Chapter 10). */
static void le_number(uint8_t out[72], const uint8_t be[P384_BYTES])
{
    memset(out, 0, 72);
    for (int i = 0; i < P384_BYTES; i++) {
        out[i] = be[P384_BYTES - 1 - i];
    }
}

static void be_number(uint8_t be[P384_BYTES], const uint8_t *in)
{
    for (int i = 0; i < P384_BYTES; i++) {
        be[i] = in[P384_BYTES - 1 - i];
    }
}

/* Tables 141 and 142: SIG by the public key KEY over LEN bytes of DATA. */
static bool snp_verify(const uint8_t *key, const uint8_t *sig,
                       const void *data, size_t len)
{
    uint8_t digest[SHA384], r[P384_BYTES], s[P384_BYTES];
    P384Point q;

    if (ldl_le_p(key) != 2) {
        return false;
    }
    be_number(q.x, key + 0x04);
    be_number(q.y, key + 0x4c);
    be_number(r, sig);
    be_number(s, sig + 72);
    sha384(data, len, digest);
    return p384_verify(&q, digest, r, s);
}

/* The guest messages' IV is MSG_SEQNO, little-endian, and zeroes (8.26). */
static void snp_message_crypt(GuestMessage *m, uint64_t seqno, size_t len,
                              bool encrypt, uint8_t tag[AES_GCM_TAG])
{
    uint8_t iv[AES_GCM_IV] = { 0 };

    stq_le_p(iv, seqno);
    aes256_gcm(gctx.vmpck[m->vmpck], iv, sizeof(iv), &m->algo,
               offsetof(GuestMessage, payload) - offsetof(GuestMessage, algo),
               m->payload, len, encrypt, tag);
}

static char *hex_digest(const uint8_t digest[SHA384])
{
    GString *s = g_string_new(NULL);

    for (int i = 0; i < SHA384; i++) {
        g_string_append_printf(s, "%02x", digest[i]);
    }
    return g_string_free(s, false);
}

static void snp_measure(int type, uint64_t gpa, const void *contents)
{
    PageInfo info = {
        .length = cpu_to_le16(sizeof(info)),
        .page_type = type,
        .gpa = cpu_to_le64(gpa),
    };

    memcpy(info.digest_cur, gctx.ld, SHA384);
    if (contents) {
        sha384(contents, TARGET_PAGE_SIZE, info.contents);
    }
    sha384(&info, sizeof(info), gctx.ld);
    if (trace_event_get_state_backends(TRACE_SNP_FW_MEASURE)) {
        g_autofree char *c = hex_digest(info.contents);
        g_autofree char *d = hex_digest(gctx.ld);

        trace_snp_fw_measure(type, gpa, c, d);
    }
}

static int snp_launch_start(struct kvm_sev_snp_launch_start *start, int *error)
{
    uint64_t policy = start->policy;

    if ((policy & SNP_POLICY_RESERVED) || !(policy & SNP_POLICY_ONE) ||
        start->flags) {
        return -EINVAL;
    }
    if (SNP_POLICY_ABI_MAJOR(policy) > SEV_FW_API_MAJOR ||
        (SNP_POLICY_ABI_MAJOR(policy) == SEV_FW_API_MAJOR &&
         SNP_POLICY_ABI_MINOR(policy) > SEV_FW_API_MINOR) ||
        (current_machine->smp.threads > 1 && !(policy & SNP_POLICY_SMT))) {
        *error = SEV_RET_POLICY_FAILURE;
        return -EIO;
    }
    memset(&gctx, 0, sizeof(gctx));
    gctx.policy = policy;
    memcpy(gctx.gosvw, start->gosvw, sizeof(gctx.gosvw));
    qemu_guest_getrandom_nofail(gctx.vmpck, sizeof(gctx.vmpck));
    qemu_guest_getrandom_nofail(gctx.report_id, sizeof(gctx.report_id));
    return 0;
}

/* Table 71. */
static void snp_secrets(uint8_t *page)
{
    uint32_t factor;

    x86_coco_tsc_freq(&factor);
    memset(page, 0, TARGET_PAGE_SIZE);
    stl_le_p(page, 4);
    stl_le_p(page + 0x08, cpu_env(first_cpu)->cpuid_version);
    memcpy(page + 0x10, gctx.gosvw, sizeof(gctx.gosvw));
    memcpy(page + 0x20, gctx.vmpck, sizeof(gctx.vmpck));
    if (cpu_env(first_cpu)->features[FEAT_8000_001F_EAX] &
        CPUID_8000_001F_EAX_VMSA_REG_PROT) {
        x86_vmsa_tweak_bitmap(page + 0x100);
    }
    stl_le_p(page + 0x160, factor);
}

/* VMSA register protection: after the measurement (rev. 1.60, 8.18.2.2). */
static void snp_protect_vmsa(struct sev_es_save_area *v)
{
    if (le64_to_cpu(v->sev_features) & SVM_SEV_FEAT_VMSA_REG_PROT) {
        qemu_guest_getrandom_nofail(&v->reg_prot_nonce,
                                    sizeof(v->reg_prot_nonce));
        x86_vmsa_tweak(v);
    }
}

static int snp_launch_update(struct kvm_sev_snp_launch_update *u, int *error)
{
    if (((u->uaddr | u->len) & ~TARGET_PAGE_MASK) || u->flags) {
        return -EINVAL;
    }
    RCU_READ_LOCK_GUARD();
    while (u->len) {
        uint64_t gpa = u->gfn_start << TARGET_PAGE_BITS;
        const uint8_t *src = (const uint8_t *)(uintptr_t)u->uaddr;
        ram_addr_t offset;
        RAMBlock *rb;
        uint32_t *flags = coco_page_flags(gpa, &rb, &offset);
        uint8_t *page;

        if (!flags) {
            return -EINVAL;
        }
        if (*flags & COCO_PAGE_VALIDATED) {
            *error = SEV_RET_INVALID_PAGE_STATE;
            return -EIO;
        }
        page = rb->host + offset;
        switch (u->type) {
        case KVM_SEV_SNP_PAGE_TYPE_NORMAL:
            snp_measure(u->type, gpa, src);
            memmove(page, src, TARGET_PAGE_SIZE);
            break;
        case KVM_SEV_SNP_PAGE_TYPE_ZERO:
            snp_measure(u->type, gpa, NULL);
            memset(page, 0, TARGET_PAGE_SIZE);
            break;
        case KVM_SEV_SNP_PAGE_TYPE_UNMEASURED:
        case KVM_SEV_SNP_PAGE_TYPE_CPUID:
            snp_measure(u->type, gpa, NULL);
            memmove(page, src, TARGET_PAGE_SIZE);
            break;
        case KVM_SEV_SNP_PAGE_TYPE_SECRETS:
            snp_measure(u->type, gpa, NULL);
            snp_secrets(page);
            break;
        case SNP_PAGE_TYPE_VMSA:
            snp_measure(u->type, gpa, src);
            memmove(page, src, TARGET_PAGE_SIZE);
            snp_protect_vmsa((struct sev_es_save_area *)page);
            break;
        default:
            return -EINVAL;
        }
        ram_block_written(rb, offset, TARGET_PAGE_SIZE);
        *flags = COCO_PAGE_VALIDATED;
        if (u->type == SNP_PAGE_TYPE_VMSA) {
            *flags |= COCO_PAGE_VMSA;
        }
        u->gfn_start++;
        u->uaddr += TARGET_PAGE_SIZE;
        u->len -= TARGET_PAGE_SIZE;
    }
    return 0;
}

/* Whether the processor model has what the guest is launched with. */
static bool snp_processor_valid(CPUX86State *env)
{
    if (IS_AMD_CPU(env) && x86_cpu_family(env->cpuid_version) == 0x17) {
        error_report("SEV-SNP: the processor, of AMD Family 17h, has no "
                     "SEV-SNP, which came with EPYC-Milan");
        return false;
    }
    if ((x86_coco.features & SVM_SEV_FEAT_SECURE_TSC) &&
        !(env->features[FEAT_8000_001F_EAX] &
          CPUID_8000_001F_EAX_SECURE_TSC)) {
        error_report("SEV-SNP: secure-tsc=on needs a processor with Secure "
                     "TSC (snp-secure-tsc), as from EPYC-Genoa on");
        return false;
    }
    if ((x86_coco.features & SVM_SEV_FEAT_RESTRICTED_INJ) &&
        !(env->features[FEAT_8000_001F_EAX] &
          CPUID_8000_001F_EAX_RESTRICTED_INJ)) {
        error_report("SEV-SNP: restricted-injection=on needs a processor with "
                     "Restricted Injection (restricted-injection)");
        return false;
    }
    if ((x86_coco.features & SVM_SEV_FEAT_VMPL_SSS) &&
        !(env->features[FEAT_8000_001F_EAX] & CPUID_8000_001F_EAX_VMPL_SSS)) {
        error_report("SEV-SNP: vmpl-sss=on needs a processor with VMPL "
                     "supervisor shadow stacks (vmpl-sss), as from "
                     "EPYC-Genoa on");
        return false;
    }
    if ((x86_coco.features & SVM_SEV_FEAT_VMSA_REG_PROT) &&
        !(env->features[FEAT_8000_001F_EAX] &
          CPUID_8000_001F_EAX_VMSA_REG_PROT)) {
        error_report("SEV-SNP: vmsa-reg-prot=on needs a processor with VMSA "
                     "register protection (vmsa-reg-prot)");
        return false;
    }
    if ((x86_coco.vmpl_features & SVM_SEV_FEAT_ALTERNATE_INJ) &&
        !(env->features[FEAT_8000_001F_EAX] &
          CPUID_8000_001F_EAX_ALTERNATE_INJ)) {
        error_report("SEV-SNP: alternate-injection=on needs a processor with "
                     "Alternate Injection (alternate-injection)");
        return false;
    }
    if (x86_coco.vmpl_features && !x86_coco.multi_vmpl) {
        error_report("SEV-SNP: alternate-injection=on is for VMPL1 to VMPL3, "
                     "which need multi-vmpl=on");
        return false;
    }
    if ((x86_coco.features & SVM_SEV_FEAT_RESTRICTED_INJ) &&
        (x86_coco.features & SVM_SEV_FEAT_SECURE_AVIC)) {
        error_report("SEV-SNP: restricted-injection=on and secure-avic=on "
                     "exclude one another");
        return false;
    }
    if ((x86_coco.features & SVM_SEV_FEAT_SECURE_AVIC) &&
        !(env->features[FEAT_8000_001F_EAX] &
          CPUID_8000_001F_EAX_SECURE_AVIC)) {
        error_report("SEV-SNP: secure-avic=on needs a processor with Secure "
                     "AVIC (secure-avic), as EPYC-Venice");
        return false;
    }
    return true;
}

static uint64_t ram_top(void)
{
    const X86MachineState *x86ms = X86_MACHINE(current_machine);
    const DeviceMemoryState *dm = current_machine->device_memory;

    if (dm) {
        return dm->base + memory_region_size(&dm->mr);
    }
    return x86ms->above_4g_mem_size ?
           x86ms->above_4g_mem_start + x86ms->above_4g_mem_size :
           x86ms->below_4g_mem_size;
}

static int snp_launch_finish(struct kvm_sev_snp_launch_finish *f, int *error)
{
    CPUState *cs;

    /* The machine has all of its memory by now. */
    x86_coco.ram_top = ram_top();
    if (f->flags || !snp_processor_valid(cpu_env(first_cpu))) {
        return -EINVAL;
    }
    CPU_FOREACH(cs) {
        g_autofree uint8_t *page = NULL;
        hwaddr gpa;

        if (sev_launch_vmsa_gpa(cs->cpu_index, &gpa)) {
            /* The launch had those that there are, and no others. */
            x86_snp_launch(cpu_env(cs), gpa);
            continue;
        }
        page = g_malloc0(TARGET_PAGE_SIZE);
        sev_fw_build_vmsa(cpu_env(cs), (struct sev_es_save_area *)page);
        snp_measure(SNP_PAGE_TYPE_VMSA, SNP_VMSA_GPA, page);
    }
    if (f->id_block_en) {
        const IDBlock *id = (const IDBlock *)(uintptr_t)f->id_block_uaddr;
        const struct sev_snp_id_authentication *auth =
            (const void *)(uintptr_t)f->id_auth_uaddr;

        if (memcmp(id->ld, gctx.ld, SHA384)) {
            *error = SEV_RET_BAD_MEASUREMENT;
            return -EIO;
        }
        if (le64_to_cpu(id->policy) != gctx.policy) {
            *error = SEV_RET_POLICY_FAILURE;
            return -EIO;
        }
        if (le32_to_cpu(id->version) != 1 ||
            le32_to_cpu(auth->id_key_alg) != 1 ||
            (f->auth_key_en && le32_to_cpu(auth->auth_key_algo) != 1)) {
            *error = SEV_RET_INVALID_PARAM;
            return -EIO;
        }
        if (!snp_verify(auth->id_key, auth->id_block_sig, id, sizeof(*id)) ||
            (f->auth_key_en &&
             !snp_verify(auth->author_key, auth->id_key_sig, auth->id_key,
                         sizeof(auth->id_key)))) {
            *error = SEV_RET_BAD_SIGNATURE;
            return -EIO;
        }
        gctx.id_block = *id;
        sha384(auth->id_key, sizeof(auth->id_key), gctx.id_key_digest);
        if (f->auth_key_en) {
            gctx.author_key_en = true;
            sha384(auth->author_key, sizeof(auth->author_key),
                   gctx.author_key_digest);
        }
    }
    gctx.vcek_dis = f->vcek_disabled;
    memcpy(gctx.host_data, f->host_data, sizeof(gctx.host_data));
    gctx.launched = true;
    if (x86_coco.strict) {
        coco_private_withdraw();
    }
    tcg_private_ram_seal(true);
    return 0;
}

int snp_fw_command(int cmd, void *data, int *error)
{
    switch (cmd) {
    case KVM_SEV_SNP_LAUNCH_START:
        return snp_launch_start(data, error);
    case KVM_SEV_SNP_LAUNCH_UPDATE:
        return snp_launch_update(data, error);
    default:
        return snp_launch_finish(data, error);
    }
}

/* 7.3: a report for the VMPL, with the guest's REPORT_DATA, signed. */
static void snp_report(Report *r, const uint8_t *report_data, uint32_t vmpl)
{
    uint32_t fms = cpu_env(first_cpu)->cpuid_version;
    static const uint8_t version[4] = {
        SEV_FW_API_BUILD, SEV_FW_API_MINOR, SEV_FW_API_MAJOR, 0
    };
    uint64_t tcb = cpu_to_le64(snp_tcb());
    uint8_t d[P384_BYTES], digest[SHA384], rn[P384_BYTES], sn[P384_BYTES];
    uint8_t id[SHA384];

    memset(r, 0, sizeof(*r));
    r->version = cpu_to_le32(5);
    r->guest_svn = gctx.id_block.guest_svn;
    r->policy = cpu_to_le64(gctx.policy);
    memcpy(r->family_id, gctx.id_block.family_id, sizeof(r->family_id));
    memcpy(r->image_id, gctx.id_block.image_id, sizeof(r->image_id));
    r->vmpl = cpu_to_le32(vmpl);
    r->signature_algo = cpu_to_le32(1);
    r->current_tcb = r->reported_tcb = r->committed_tcb = tcb;
    r->launch_tcb = tcb;
    /* PLATFORM_INFO (Table 24): ALIAS_CHECK_COMPLETE, ECC_EN, and SMT_EN. */
    r->platform_info = cpu_to_le64(1 << 5 | 1 << 2 |
                                   (current_machine->smp.threads > 1));
    r->key_info = cpu_to_le32(gctx.author_key_en);
    memcpy(r->report_data, report_data, sizeof(r->report_data));
    memcpy(r->measurement, gctx.ld, SHA384);
    memcpy(r->host_data, gctx.host_data, sizeof(r->host_data));
    memcpy(r->id_key_digest, gctx.id_key_digest, SHA384);
    memcpy(r->author_key_digest, gctx.author_key_digest, SHA384);
    memcpy(r->report_id, gctx.report_id, sizeof(r->report_id));
    memset(r->report_id_ma, 0xff, sizeof(r->report_id_ma));
    r->cpuid_fam_id = x86_cpu_family(fms);
    r->cpuid_mod_id = x86_cpu_model(fms);
    r->cpuid_step = x86_cpu_stepping(fms);
    sev_fw_chip_derive("CHIP_ID", NULL, 0, id);
    memcpy(r->chip_id, id, sizeof(id));
    memcpy(r->current_version, version, sizeof(version));
    memcpy(r->committed_version, version, sizeof(version));

    snp_vcek(d);
    sha384(r, offsetof(Report, signature), digest);
    p384_sign(d, digest, rn, sn);
    le_number(r->signature, rn);
    le_number(r->signature + 72, sn);
}

/* 7.2: MSG_KEY_REQ's fields (Table 19), mixed as Table 18 says. */
static uint32_t snp_derive_key(const uint8_t *req, unsigned int vmpck,
                               uint8_t key[32])
{
    struct QEMU_PACKED {
        uint32_t vmpl;
        uint8_t host_data[32];
        uint8_t owner[SHA384];
        uint64_t field_select;
        uint64_t tcb;
        uint32_t svn;
        uint8_t measurement[SHA384];
        uint8_t family_id[16];
        uint8_t image_id[16];
        uint64_t policy;
        uint64_t mit_vector;
    } mix = { 0 };
    uint32_t root = ldl_le_p(req), vmpl = ldl_le_p(req + 0x10);
    uint32_t svn = ldl_le_p(req + 0x14), key_sel = extract32(root, 1, 2);
    uint64_t select = ldq_le_p(req + 0x08), tcb = ldq_le_p(req + 0x18);
    uint8_t out[SHA384];

    if ((root & ~7u) || ldl_le_p(req + 4) || (select & ~0x7fULL) ||
        vmpl < vmpck || vmpl > 3 || key_sel == 3 ||
        svn > le32_to_cpu(gctx.id_block.guest_svn) || tcb > snp_tcb()) {
        return SEV_RET_INVALID_PARAM;
    }
    /* Neither a VLEK nor a migration agent's VMRK is there. */
    if ((root & 1) || key_sel == 2 || gctx.vcek_dis) {
        return SEV_RET_INVALID_KEY;
    }
    mix.vmpl = cpu_to_le32(vmpl);
    memcpy(mix.host_data, gctx.host_data, sizeof(mix.host_data));
    memcpy(mix.owner, gctx.author_key_en ? gctx.author_key_digest
                                         : gctx.id_key_digest, SHA384);
    mix.field_select = cpu_to_le64(select);
    if (select & 1 << 0) {
        mix.policy = cpu_to_le64(gctx.policy);
    }
    if (select & 1 << 1) {
        memcpy(mix.image_id, gctx.id_block.image_id, sizeof(mix.image_id));
    }
    if (select & 1 << 2) {
        memcpy(mix.family_id, gctx.id_block.family_id, sizeof(mix.family_id));
    }
    if (select & 1 << 3) {
        memcpy(mix.measurement, gctx.ld, SHA384);
    }
    if (select & 1 << 4) {
        mix.svn = cpu_to_le32(svn);
    }
    if (select & 1 << 5) {
        mix.tcb = cpu_to_le64(tcb);
    }
    sev_fw_chip_derive("guest key", &mix, sizeof(mix), out);
    memcpy(key, out, 32);
    return 0;
}

/* Answers the message in place, or returns the firmware's status. */
static uint32_t snp_message(GuestMessage *m)
{
    unsigned int vmpck = m->vmpck;
    g_autofree uint8_t *req = g_memdup2(m->payload, sizeof(m->payload));
    unsigned int size = le16_to_cpu(m->size);
    uint8_t *rsp = m->payload;
    unsigned int len;
    uint32_t factor;

    memset(rsp, 0, sizeof(m->payload));
    switch (m->type) {
    case MSG_CPUID_REQ: {
        uint32_t count = ldl_le_p(req);

        /* The firmware here finds no fault with the hypervisor's values. */
        if (m->version != 1 || size < 16 || count > 64 ||
            size < 16 + count * 48) {
            return SEV_RET_INVALID_PARAM;
        }
        len = 16 + 64 * 48;
        memcpy(rsp, req, 16 + count * 48);
        stl_le_p(rsp, 0);
        stl_le_p(rsp + 4, count);
        break;
    }
    case MSG_KEY_REQ:
        if (m->version < 1 || m->version > 2 ||
            size < (m->version == 1 ? 0x20 : 0x28)) {
            return SEV_RET_INVALID_PARAM;
        }
        len = 0x40;
        stl_le_p(rsp, snp_derive_key(req, vmpck, rsp + 0x20));
        break;
    case MSG_REPORT_REQ: {
        uint32_t vmpl = ldl_le_p(req + 0x40);
        uint32_t key_sel = ldl_le_p(req + 0x44) & 3;

        if (m->version != 1 || size < 0x60) {
            return SEV_RET_INVALID_PARAM;
        }
        len = 0x20 + sizeof(Report);
        if (vmpl < vmpck || vmpl > 3 || key_sel == 3) {
            stl_le_p(rsp, SEV_RET_INVALID_PARAM);
        } else if (key_sel == 2 || gctx.vcek_dis) {
            stl_le_p(rsp, SEV_RET_INVALID_KEY);
        } else {
            stl_le_p(rsp + 4, sizeof(Report));
            snp_report((Report *)(rsp + 0x20), req, vmpl);
        }
        break;
    }
    case MSG_TSC_INFO_REQ:
        if (m->version != 1 || size < 0x80) {
            return SEV_RET_INVALID_PARAM;
        }
        len = 0x80;
        x86_coco_tsc_freq(&factor);
        stq_le_p(rsp + 0x08, x86_coco.tsc_khz
                             ? x86_coco_tsc_scale(x86_coco.tsc_khz)
                             : 1ULL << 32);
        stl_le_p(rsp + 0x18, factor);
        break;
    default:
        return SEV_RET_INVALID_PARAM;
    }
    m->type++;
    m->version = 1;
    m->size = cpu_to_le16(len);
    return 0;
}

/* SNP_GUEST_REQUEST (8.26): the firmware's status. */
uint64_t x86_snp_guest_request(hwaddr req, hwaddr resp)
{
    g_autofree GuestMessage *m = g_new0(GuestMessage, 1);
    uint8_t tag[16];
    uint64_t *count;
    uint32_t status;
    uint64_t seqno;
    size_t size;

    /* The hypervisor gives the firmware its own addresses of the pages. */
    req = x86_coco_vtom_gpa(req);
    resp = x86_coco_vtom_gpa(resp);
    if (address_space_read(&address_space_memory, req, MEMTXATTRS_UNSPECIFIED,
                           m, sizeof(*m))) {
        return SEV_RET_INVALID_ADDRESS;
    }
    size = le16_to_cpu(m->size);
    if (m->algo != 1 || m->vmpck > 3 || size > sizeof(m->payload) ||
        m->reserved_28 || m->reserved_38) {
        return SEV_RET_INVALID_PARAM;
    }
    seqno = le64_to_cpu(m->seqno);
    snp_message_crypt(m, seqno, size, false, tag);
    if (memcmp(tag, m->authtag, sizeof(tag))) {
        return SEV_RET_BAD_MEASUREMENT;
    }
    count = &gctx.msg_count[m->vmpck];
    if (seqno != *count + 1 || *count >= UINT64_MAX - 2) {
        return SEV_RET_AEAD_OFLOW;
    }
    if (m->hdr_version != 1 ||
        le16_to_cpu(m->hdr_size) != offsetof(GuestMessage, payload)) {
        return SEV_RET_INVALID_PARAM;
    }
    status = snp_message(m);
    if (status) {
        return status;
    }
    m->seqno = cpu_to_le64(seqno + 1);
    size = le16_to_cpu(m->size);
    memset(m->authtag, 0, sizeof(m->authtag));
    snp_message_crypt(m, seqno + 1, size, true, m->authtag);
    if (address_space_write(&address_space_memory, resp,
                            MEMTXATTRS_UNSPECIFIED, m,
                            offsetof(GuestMessage, payload) + size)) {
        return SEV_RET_INVALID_ADDRESS;
    }
    *count += 2;
    return 0;
}
