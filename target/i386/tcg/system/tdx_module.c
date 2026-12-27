/*
 * The TDX module, and KVM's part in running TDs, for TCG
 *
 * How a TD is launched, and TDCALL; tdx_virt.c has what a TD meets in place of
 * a processor, and tdx_host.c the hypervisor. Section and table numbers are
 * of the Intel TDX Module Base Architecture Specification 348549-008, and,
 * where said, of the Application Binary Interface Reference 348551-009 (ABI)
 * and the Guest-Host Communication Interface 1.5, 348552-007 (GHCI). Where
 * they leave a choice to the VMM, this does what Linux 7.3's KVM does.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <linux/kvm.h>
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "cpu-internal.h"
#include "accel/tcg/confidential.h"
#include "crypto/hash.h"
#include "crypto/hmac.h"
#include "exec/cputlb.h"
#include "exec/helper-proto.h"
#include "exec/target_page.h"
#include "hw/core/boards.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "tcg/helper-tcg.h"
#include "tcg/tdx-module.h"
#include "tdx_internal.h"

/* The leaves of TDCALL (ABI, Table 5.269). */
enum {
    TDG_VP_VMCALL = 0,
    TDG_VP_INFO = 1,
    TDG_MR_RTMR_EXTEND = 2,
    TDG_VP_VEINFO_GET = 3,
    TDG_MR_REPORT = 4,
    TDG_VP_CPUIDVE_SET = 5,
    TDG_MEM_PAGE_ACCEPT = 6,
    TDG_VM_RD = 7,
    TDG_VM_WR = 8,
    TDG_VP_RD = 9,
    TDG_VP_WR = 10,
    TDG_SYS_RD = 11,
    TDG_MR_VERIFYREPORT = 22,
};

/* Its status codes; an operand's number goes into the lower half. */
#define TDX_SUCCESS                     0ULL
#define TDX_OPERAND_INVALID             0xc000010000000000ULL
#define TDX_NO_VE_INFO                  0xc000070400000000ULL
#define TDX_PAGE_ALREADY_ACCEPTED       0x00000b0a00000000ULL
#define TDX_PAGE_SIZE_MISMATCH          0xc0000b0b00000000ULL
#define TDX_METADATA_FIELD_ID_INCORRECT 0xc0000c0000000000ULL
#define TDX_METADATA_FIELD_NOT_WRITABLE 0xc0000c0100000000ULL
#define TDX_METADATA_FIELD_NOT_READABLE 0xc0000c0200000000ULL
#define TDX_INVALID_REPORTMACSTRUCT     0xc0000e0000000000ULL
#define OPERAND_RAX                     0
#define OPERAND_RCX                     1
#define OPERAND_RDX                     2
#define OPERAND_R8                      8

/* Metadata fields (ABI, 3.10), without the parts that reads ignore. */
#define FIELD_MASK                      0xbf0000ff00ffffffULL
#define MD_FIELD(id)                       ((id) & FIELD_MASK)
#define MD_ATTRIBUTES                   0x1110000300000000ULL
#define MD_XFAM                         0x1110000300000001ULL
#define MD_CONFIG_FLAGS                 0x1110000300000016ULL
#define MD_TD_CTLS                      0x1110000300000017ULL
#define MD_NOTIFY_ENABLES               0x9100000000000010ULL
#define MD_TOPOLOGY_ENUM_CONFIGURED     0x9100000000000019ULL
#define MD_SYS_FEATURES0                0x0a00000300000008ULL
#define MD_SYS_VENDOR_ID                0x0800000200000000ULL
#define MD_SYS_MINOR_VERSION            0x0800000100000003ULL
#define MD_SYS_MAJOR_VERSION            0x0800000100000004ULL

/* TDX_FEATURES0: PENDING_EPT_VIOLATION_V2, TOPOLOGY_ENUM, and so on. */
#define TDX_FEATURES0                   (1ULL << 16 | 1ULL << 20 | \
                                         1ULL << 29 | 1ULL << 30)
#define TDX_MODULE_MAJOR                1
#define TDX_MODULE_MINOR                5

TDCS tdcs;

/* Table 3.48 to Table 3.53 of the ABI: a TDREPORT_STRUCT, version 0. */
typedef struct QEMU_PACKED TDReport {
    struct QEMU_PACKED {
        uint8_t type;
        uint8_t subtype;
        uint8_t version;
        uint8_t reserved_3[13];
        uint8_t cpusvn[16];
        uint8_t tee_tcb_info_hash[SHA384];
        uint8_t tee_info_hash[SHA384];
        uint8_t reportdata[64];
        uint8_t reserved_c0[32];
        uint8_t mac[32];
    } mac;
    struct QEMU_PACKED {
        uint64_t valid;
        uint8_t svn[16];
        uint8_t mrseam[SHA384];
        uint8_t mrsignerseam[SHA384];
        uint64_t attributes;
        uint8_t svn2[16];
        uint8_t reserved_90[95];
    } tcb;
    uint8_t reserved_1ef[17];
    struct QEMU_PACKED {
        uint64_t attributes;
        uint64_t xfam;
        uint8_t mrtd[SHA384];
        uint8_t mrconfigid[SHA384];
        uint8_t mrowner[SHA384];
        uint8_t mrownerconfig[SHA384];
        uint8_t rtmr[4][SHA384];
        uint8_t servtd_hash[SHA384];
        uint8_t reserved_1c0[64];
    } td;
} TDReport;
QEMU_BUILD_BUG_ON(sizeof(TDReport) != 1024);

static void sha384(const void *buf, size_t len, uint8_t digest[SHA384])
{
    size_t n = SHA384;

    qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA384, buf, len, &digest, &n,
                       &error_abort);
}

/*
 * The processor's MAC of a report, with a key that is the same for all of
 * these emulated processors.
 */
static void report_mac(const TDReport *r, uint8_t mac[32])
{
    static const uint8_t key[] = "Nephrite's emulated TDX platform";
    size_t n = 32;

    qcrypto_hmac_bytes(qcrypto_hmac_new(QCRYPTO_HASH_ALGO_SHA256, key,
                                        sizeof(key), &error_abort),
                       (const char *)&r->mac, offsetof(TDReport, mac.mac),
                       &mac, &n, &error_abort);
}

/* Memory that the TD names with the shared bit, or without for its own. */
static bool td_rw(CPUX86State *env, uint64_t gpa, void *buf, size_t len,
                  bool write)
{
    uint64_t s = env->coco.s_bit;

    if (gpa & s) {
        return address_space_rw(&address_space_memory, gpa & ~s,
                                MEMTXATTRS_UNSPECIFIED, buf, len, write) ==
               MEMTX_OK;
    }
    return write ? coco_private_write(gpa, buf, len)
                 : coco_private_read(gpa, buf, len);
}

static uint64_t td_page_accept(CPUX86State *env, uint64_t rcx, uintptr_t ra)
{
    unsigned int level = rcx & 7;
    uint64_t gpa = rcx & 0xffffffffff000ULL;
    uint64_t size = level ? 2 * MiB : TARGET_PAGE_SIZE;
    uint64_t accepted = 0;
    RAMBlock *rb;
    ram_addr_t offset;
    uint32_t *flags;

    if (level > 1 || (rcx & ~(7ULL | 0xffffffffff000ULL)) ||
        (gpa & (size - 1)) || (gpa & env->coco.s_bit)) {
        return TDX_OPERAND_INVALID | OPERAND_RCX;
    }
    RCU_READ_LOCK_GUARD();
    for (uint64_t o = 0; o < size; o += TARGET_PAGE_SIZE) {
        flags = coco_page_flags(gpa + o, &rb, &offset);
        if (!flags) {
            if (level) {
                return TDX_PAGE_SIZE_MISMATCH;
            }
            x86_coco_fatal(env, ra, "TDX: the TD accepted 0x%" PRIx64
                           ", which is no memory", gpa + o);
        }
        if (!coco_page_private(gpa + o)) {
            if (level) {
                return TDX_PAGE_SIZE_MISMATCH;
            }
            x86_coco_implicit_convert(env, gpa, true);
        }
        if (qatomic_read(flags) & COCO_PAGE_VALIDATED) {
            accepted += TARGET_PAGE_SIZE;
        }
    }
    if (accepted) {
        /* A part that was accepted on its own is mapped at a lower level. */
        return accepted < size ? TDX_PAGE_SIZE_MISMATCH
                               : TDX_PAGE_ALREADY_ACCEPTED | level;
    }
    for (uint64_t o = 0; o < size; o += TARGET_PAGE_SIZE) {
        flags = coco_page_flags(gpa + o, &rb, &offset);
        memset(rb->host + offset, 0, TARGET_PAGE_SIZE);
        ram_block_written(rb, offset, TARGET_PAGE_SIZE);
        qatomic_set(flags, COCO_PAGE_VALIDATED);
    }
    return TDX_SUCCESS;
}

static uint64_t td_report(CPUX86State *env)
{
    uint64_t out = env->regs[R_ECX], in = env->regs[R_EDX];
    g_autofree TDReport *r = g_new0(TDReport, 1);

    if (out & 1023) {
        return TDX_OPERAND_INVALID | OPERAND_RCX;
    }
    if ((in & 63) || !td_rw(env, in, r->mac.reportdata, 64, false)) {
        return TDX_OPERAND_INVALID | OPERAND_RDX;
    }
    if (env->regs[R_R8]) {
        return TDX_OPERAND_INVALID | OPERAND_R8;
    }
    r->mac.type = 0x81;
    memset(r->mac.cpusvn, 1, 2);
    r->tcb.valid = cpu_to_le64(0x301ff);
    r->tcb.svn[0] = r->tcb.svn2[0] = TDX_MODULE_MINOR;
    r->tcb.svn[1] = r->tcb.svn2[1] = TDX_MODULE_MAJOR;
    sha384("Nephrite's emulated TDX module", 30, r->tcb.mrseam);
    r->td.attributes = cpu_to_le64(tdcs.attributes);
    r->td.xfam = cpu_to_le64(tdcs.xfam);
    memcpy(r->td.mrtd, tdcs.mrtd, SHA384);
    memcpy(r->td.mrconfigid, tdcs.mrconfigid, SHA384);
    memcpy(r->td.mrowner, tdcs.mrowner, SHA384);
    memcpy(r->td.mrownerconfig, tdcs.mrownerconfig, SHA384);
    WITH_QEMU_LOCK_GUARD(&tdcs.lock) {
        memcpy(r->td.rtmr, tdcs.rtmr, sizeof(r->td.rtmr));
    }
    sha384(&r->tcb, sizeof(r->tcb), r->mac.tee_tcb_info_hash);
    sha384(&r->td, sizeof(r->td), r->mac.tee_info_hash);
    report_mac(r, r->mac.mac);
    return td_rw(env, out, r, sizeof(*r), true) ? TDX_SUCCESS
                                                : TDX_OPERAND_INVALID |
                                                  OPERAND_RCX;
}

/* Of the REPORTMACSTRUCT alone, as the processor checks it. */
static uint64_t td_verify_report(CPUX86State *env)
{
    g_autofree TDReport *r = g_new0(TDReport, 1);
    uint8_t mac[32];

    if ((env->regs[R_ECX] & 255) ||
        !td_rw(env, env->regs[R_ECX], &r->mac, sizeof(r->mac), false)) {
        return TDX_OPERAND_INVALID | OPERAND_RCX;
    }
    report_mac(r, mac);
    return memcmp(mac, r->mac.mac, sizeof(mac)) ? TDX_INVALID_REPORTMACSTRUCT
                                                : TDX_SUCCESS;
}

static uint64_t td_rtmr_extend(CPUX86State *env)
{
    uint64_t index = env->regs[R_EDX];
    uint8_t buf[2 * SHA384];

    if ((env->regs[R_ECX] & 63) ||
        !td_rw(env, env->regs[R_ECX], buf + SHA384, SHA384, false)) {
        return TDX_OPERAND_INVALID | OPERAND_RCX;
    }
    if (index > 3) {
        return TDX_OPERAND_INVALID | OPERAND_RDX;
    }
    WITH_QEMU_LOCK_GUARD(&tdcs.lock) {
        memcpy(buf, tdcs.rtmr[index], SHA384);
        sha384(buf, sizeof(buf), tdcs.rtmr[index]);
    }
    return TDX_SUCCESS;
}

static uint64_t td_vm_rd(CPUX86State *env)
{
    uint64_t *val = &env->regs[R_R8];

    *val = 0;
    if (env->regs[R_ECX]) {
        return TDX_OPERAND_INVALID | OPERAND_RCX;
    }
    switch (MD_FIELD(env->regs[R_EDX])) {
    case MD_FIELD(MD_ATTRIBUTES):
        *val = tdcs.attributes;
        break;
    case MD_FIELD(MD_XFAM):
        *val = tdcs.xfam;
        break;
    case MD_FIELD(MD_CONFIG_FLAGS):
        *val = tdcs.config_flags;
        break;
    case MD_FIELD(MD_TD_CTLS):
        *val = qatomic_read(&tdcs.td_ctls);
        break;
    case MD_FIELD(MD_NOTIFY_ENABLES):
        break;
    case MD_FIELD(MD_TOPOLOGY_ENUM_CONFIGURED):
        *val = 1;
        break;
    default:
        return TDX_METADATA_FIELD_NOT_READABLE | OPERAND_RDX;
    }
    return TDX_SUCCESS;
}

static uint64_t td_vm_wr(CPUX86State *env)
{
    uint64_t val = env->regs[R_R8], mask = env->regs[R_R9], old;

    if (env->regs[R_ECX]) {
        return TDX_OPERAND_INVALID | OPERAND_RCX;
    }
    switch (MD_FIELD(env->regs[R_EDX])) {
    case MD_FIELD(MD_TD_CTLS):
        if (!(tdcs.config_flags & CONFIG_FLAGS_FLEXIBLE_PENDING_VE)) {
            mask &= ~TD_CTLS_PENDING_VE_DISABLE;
        }
        mask &= TD_CTLS_PENDING_VE_DISABLE | TD_CTLS_ENUM_TOPOLOGY |
                TD_CTLS_VIRT_CPUID2 | TD_CTLS_REDUCE_VE;
        old = qatomic_read(&tdcs.td_ctls);
        qatomic_set(&tdcs.td_ctls, (old & ~mask) | (val & mask));
        env->regs[R_R8] = old;
        return TDX_SUCCESS;
    case MD_FIELD(MD_NOTIFY_ENABLES):
        /* Of single-stepping defences, which nothing here sets off. */
        env->regs[R_R8] = 0;
        return TDX_SUCCESS;
    default:
        env->regs[R_R8] = 0;
        return TDX_METADATA_FIELD_NOT_WRITABLE | OPERAND_RDX;
    }
}

static uint64_t td_sys_rd(CPUX86State *env)
{
    uint64_t *val = &env->regs[R_R8];

    *val = 0;
    switch (MD_FIELD(env->regs[R_EDX])) {
    case MD_FIELD(MD_SYS_FEATURES0):
        *val = TDX_FEATURES0;
        break;
    case MD_FIELD(MD_SYS_VENDOR_ID):
        *val = 0x8086;
        break;
    case MD_FIELD(MD_SYS_MAJOR_VERSION):
        *val = TDX_MODULE_MAJOR;
        break;
    case MD_FIELD(MD_SYS_MINOR_VERSION):
        *val = TDX_MODULE_MINOR;
        break;
    default:
        return TDX_METADATA_FIELD_NOT_READABLE | OPERAND_RDX;
    }
    return TDX_SUCCESS;
}

static uint64_t td_veinfo(CPUX86State *env, unsigned int version)
{
    X86CocoVE *ve = &env->coco.ve;

    if (version > 1) {
        return TDX_OPERAND_INVALID | OPERAND_RAX;
    }
    if (!ve->valid) {
        env->regs[R_ECX] = env->regs[R_EDX] = env->regs[R_R8] = 0;
        env->regs[R_R9] = env->regs[R_R10] = 0;
        return TDX_NO_VE_INFO;
    }
    env->regs[R_ECX] = ve->reason;
    env->regs[R_EDX] = ve->qual;
    env->regs[R_R8] = ve->gla;
    env->regs[R_R9] = ve->gpa;
    env->regs[R_R10] = ve->insn_len;
    ve->valid = false;
    return TDX_SUCCESS;
}

void HELPER(tdcall)(CPUX86State *env, uint32_t insn_len)
{
    uintptr_t ra = GETPC();
    uint64_t *r = env->regs, rax = r[R_EAX], ret;
    unsigned int leaf = rax & 0xffff, version = rax >> 16 & 0xff;

    /* 5.6.1.3 of the ABI. */
    if ((env->hflags & HF_CPL_MASK) || !(env->hflags & HF_CS64_MASK)) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
    if (rax >> 24 ||
        (version && leaf != TDG_VP_VEINFO_GET && leaf != TDG_VM_RD)) {
        ret = TDX_OPERAND_INVALID | OPERAND_RAX;
        goto out;
    }
    switch (leaf) {
    case TDG_VP_VMCALL:
        /* RAX, RCX, and RSP are never passed on, nor are reserved bits. */
        if (r[R_ECX] & (0xffffffff00000000ULL | 1 << R_EAX | 1 << R_ECX |
                        1 << R_ESP)) {
            ret = TDX_OPERAND_INVALID | OPERAND_RCX;
            break;
        }
        r[R_EAX] = TDX_SUCCESS;
        env->eip += insn_len;
        tdx_vmcall(env);
        do_end_instruction(env);
        return;
    case TDG_VP_INFO:
        r[R_ECX] = tdcs.gpaw;
        r[R_EDX] = tdcs.attributes;
        r[R_R8] = current_machine->smp.cpus |
                  (uint64_t)current_machine->smp.max_cpus << 32;
        r[R_R9] = env_cpu(env)->cpu_index;
        r[R_R10] = 1;
        r[R_R11] = 0;
        ret = TDX_SUCCESS;
        break;
    case TDG_MR_RTMR_EXTEND:
        ret = td_rtmr_extend(env);
        break;
    case TDG_VP_VEINFO_GET:
        ret = td_veinfo(env, version);
        break;
    case TDG_MR_REPORT:
        ret = td_report(env);
        break;
    case TDG_VP_CPUIDVE_SET:
        env->coco.cpuid_ve[0] = r[R_ECX] & 1;
        env->coco.cpuid_ve[1] = r[R_ECX] >> 1 & 1;
        ret = TDX_SUCCESS;
        break;
    case TDG_MEM_PAGE_ACCEPT:
        ret = td_page_accept(env, r[R_ECX], ra);
        break;
    case TDG_VM_RD:
        ret = td_vm_rd(env);
        break;
    case TDG_VM_WR:
        ret = td_vm_wr(env);
        break;
    case TDG_VP_RD:
        r[R_R8] = 0;
        ret = TDX_METADATA_FIELD_NOT_READABLE | OPERAND_RDX;
        break;
    case TDG_VP_WR:
        r[R_R8] = 0;
        ret = TDX_METADATA_FIELD_NOT_WRITABLE | OPERAND_RDX;
        break;
    case TDG_SYS_RD:
        ret = td_sys_rd(env);
        break;
    case TDG_MR_VERIFYREPORT:
        ret = td_verify_report(env);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "TDCALL: leaf %u is not there\n", leaf);
        ret = TDX_OPERAND_INVALID | OPERAND_RAX;
        break;
    }
out:
    r[R_EAX] = ret;
    env->eip += insn_len;
    do_end_instruction(env);
}

static int tdx_capabilities(struct kvm_tdx_capabilities *caps)
{
    uint32_t n = 0, max = caps->cpuid.nent;

    memset(caps, 0, sizeof(*caps));
    caps->supported_attrs = TD_ATTR_SEPT_VE_DISABLE | TD_ATTR_PKS |
                            TD_ATTR_PERFMON;
    caps->supported_xfam = TD_XFAM;
    /* SetupEventNotifyInterrupt goes to the user of KVM, as GetQuote does. */
    caps->user_tdvmcallinfo_1_r11 = 1 << 1;

    /* Whatever TCG has, a TD can have. */
    for (FeatureWord w = 0; w < FEATURE_WORDS; w++) {
        FeatureWordInfo *f = &feature_word_info[w];
        struct kvm_cpuid_entry2 *e;
        uint32_t i, *reg;

        if (f->type != CPUID_FEATURE_WORD) {
            continue;
        }
        for (i = 0; i < n; i++) {
            if (caps->cpuid.entries[i].function == f->cpuid.eax &&
                caps->cpuid.entries[i].index == f->cpuid.ecx) {
                break;
            }
        }
        if (i == max) {
            return -E2BIG;
        }
        e = &caps->cpuid.entries[i];
        if (i == n) {
            *e = (struct kvm_cpuid_entry2) {
                .function = f->cpuid.eax,
                .index = f->cpuid.ecx,
                .flags = f->cpuid.needs_ecx ? KVM_CPUID_FLAG_SIGNIFCANT_INDEX
                                            : 0,
            };
            n++;
        }
        reg = f->cpuid.reg == R_EAX ? &e->eax : f->cpuid.reg == R_EBX ? &e->ebx
              : f->cpuid.reg == R_ECX ? &e->ecx : &e->edx;
        *reg = f->tcg_features;
    }
    if (n == max) {
        return -E2BIG;
    }
    /* The address widths, GPAW in bits 23 to 16 among them. */
    for (uint32_t i = 0; i < n; i++) {
        if (caps->cpuid.entries[i].function == 0x80000008) {
            caps->cpuid.entries[i].eax = -1;
        }
    }
    caps->cpuid.nent = n;
    return 0;
}

static int tdx_init_vm(struct kvm_tdx_init_vm *init)
{
    if ((init->xfam & TD_XFAM_FIXED1) != TD_XFAM_FIXED1 ||
        (init->xfam & ~TD_XFAM)) {
        return -EINVAL;
    }
    tdcs.attributes = init->attributes;
    tdcs.xfam = init->xfam;
    memcpy(tdcs.mrconfigid, init->mrconfigid, SHA384);
    memcpy(tdcs.mrowner, init->mrowner, SHA384);
    memcpy(tdcs.mrownerconfig, init->mrownerconfig, SHA384);
    memset(tdcs.rtmr, 0, sizeof(tdcs.rtmr));
    tdcs.td_ctls = 0;
    tdcs.gpaw = 48;
    for (uint32_t i = 0; i < init->cpuid.nent; i++) {
        if (init->cpuid.entries[i].function == 0x80000008 &&
            (init->cpuid.entries[i].eax >> 16 & 0xff) == 52) {
            tdcs.gpaw = 52;
        }
    }
    tdcs.config_flags = CONFIG_FLAGS_FLEXIBLE_PENDING_VE |
                        (tdcs.gpaw == 52 ? CONFIG_FLAGS_GPAW : 0);
    if (tdcs.attributes & TD_ATTR_SEPT_VE_DISABLE) {
        tdcs.td_ctls |= TD_CTLS_PENDING_VE_DISABLE;
    }
    /*
     * TSC_FREQUENCY is in units of 25 MHz (Table 3.26): without one to have,
     * the TD's TSC runs at the multiple nearest to TCG's.
     */
    tdcs.tsc_khz = x86_coco.tsc_khz;
    if (!tdcs.tsc_khz) {
        uint32_t units = (x86_coco_tsc_khz() + TDX_TSC_UNIT_KHZ / 2) /
                         TDX_TSC_UNIT_KHZ;

        tdcs.tsc_khz = MAX(units, 4) * TDX_TSC_UNIT_KHZ;
    }
    tdcs.finalized = false;
    if (tdcs.mrtd_ctx) {
        qcrypto_hash_free(tdcs.mrtd_ctx);
    }
    tdcs.mrtd_ctx = qcrypto_hash_new(QCRYPTO_HASH_ALGO_SHA384, &error_abort);
    return 0;
}

static void vcpu_seg(CPUX86State *env, int reg, uint32_t flags)
{
    cpu_x86_load_seg_cache(env, reg, 0, 0, 0xffffffff, flags);
}

/* TDH.VP.INIT: the state that a vCPU starts in (11.3), all of them at once. */
static int tdx_init_vcpu(CPUState *cs, uint64_t rcx)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    const uint32_t data = DESC_G_MASK | DESC_B_MASK | DESC_P_MASK |
                          DESC_S_MASK | DESC_W_MASK | DESC_A_MASK;

    env->coco.s_bit = x86_coco.s_bit = 1ULL << (tdcs.gpaw - 1);
    env->coco.tsc_scale = x86_coco_tsc_scale(tdcs.tsc_khz);
    memset(env->regs, 0, sizeof(env->regs));
    env->regs[R_EBX] = tdcs.gpaw;
    env->regs[R_ECX] = env->regs[R_R8] = rcx;
    env->regs[R_ESI] = cs->cpu_index;
    env->regs[R_EDX] = env->cpuid_version;
    env->eip = 0xfffffff0;
    env->eflags = 2;
    env->efer = MSR_EFER_LME | MSR_EFER_NXE | MSR_EFER_SCE;
    cpu_x86_update_cr4(env, CR4_MCE_MASK);
    cpu_x86_update_cr0(env, CR0_PE_MASK | CR0_NE_MASK | CR0_ET_MASK);
    cpu_x86_load_seg_cache(env, R_CS, 0, 0, 0xffffffff,
                           DESC_G_MASK | DESC_B_MASK | DESC_P_MASK |
                           DESC_S_MASK | DESC_CS_MASK | DESC_R_MASK |
                           DESC_A_MASK);
    vcpu_seg(env, R_DS, data);
    vcpu_seg(env, R_ES, data);
    vcpu_seg(env, R_FS, data);
    vcpu_seg(env, R_GS, data);
    vcpu_seg(env, R_SS, data);
    env->gdt.base = env->idt.base = 0;
    env->gdt.limit = 0xffff;
    env->idt.limit = 0;
    env->ldt = (SegmentCache) { .limit = 0xffff, .flags = 0x8200 };
    env->tr = (SegmentCache) { .limit = 0xffff, .flags = 0x8b00 };
    env->xcr0 = 1;
    x86_update_hflags(env);

    memset(&env->coco.ve, 0, sizeof(env->coco.ve));
    env->coco.cpuid_ve[0] = env->coco.cpuid_ve[1] = false;
    env->coco.wait_sipi = false;
    cs->halted = 0;
    tlb_flush(cs);
    return 0;
}

/* TDH.MEM.PAGE.ADD, and TDH.MR.EXTEND where the page is to be measured. */
static int tdx_init_mem_region(struct kvm_tdx_init_mem_region *region,
                               uint32_t flags)
{
    if (((region->source_addr | region->gpa) & ~TARGET_PAGE_MASK) ||
        !region->source_addr || !region->nr_pages || tdcs.finalized) {
        return -EINVAL;
    }
    RCU_READ_LOCK_GUARD();
    for (; region->nr_pages; region->nr_pages--) {
        const uint8_t *src = (const uint8_t *)(uintptr_t)region->source_addr;
        ram_addr_t offset;
        RAMBlock *rb;
        uint32_t *page = coco_page_flags(region->gpa, &rb, &offset);
        uint8_t buf[128] = "MEM.PAGE.ADD";

        if (!page || (*page & COCO_PAGE_VALIDATED)) {
            return -EIO;
        }
        stq_le_p(buf + 16, region->gpa);
        qcrypto_hash_update(tdcs.mrtd_ctx, (char *)buf, sizeof(buf),
                            &error_abort);
        memmove(rb->host + offset, src, TARGET_PAGE_SIZE);
        ram_block_written(rb, offset, TARGET_PAGE_SIZE);
        *page = COCO_PAGE_VALIDATED;
        for (int o = 0; (flags & KVM_TDX_MEASURE_MEMORY_REGION) &&
                        o < TARGET_PAGE_SIZE; o += 256) {
            memset(buf, 0, sizeof(buf));
            memcpy(buf, "MR.EXTEND", 9);
            stq_le_p(buf + 16, region->gpa + o);
            qcrypto_hash_update(tdcs.mrtd_ctx, (char *)buf, sizeof(buf),
                                &error_abort);
            qcrypto_hash_update(tdcs.mrtd_ctx,
                                (char *)rb->host + offset + o, 256,
                                &error_abort);
        }
        region->source_addr += TARGET_PAGE_SIZE;
        region->gpa += TARGET_PAGE_SIZE;
    }
    return 0;
}

static int tdx_finalize(void)
{
    uint8_t *mrtd = tdcs.mrtd;
    size_t n = SHA384;

    qcrypto_hash_finalize_bytes(tdcs.mrtd_ctx, &mrtd, &n, &error_abort);
    tdcs.finalized = true;
    tcg_private_ram_seal(true);
    return 0;
}

int tdx_module_command(CPUState *cs, int cmd, uint32_t flags, void *data)
{
    switch (cmd) {
    case KVM_TDX_CAPABILITIES:
        if (x86_coco.type != X86_COCO_TDX) {
            qemu_mutex_init(&tdcs.lock);
            /* The shared bit follows with KVM_TDX_INIT_VM. */
            x86_coco_init(X86_COCO_TDX, 0, 1ULL << 47);
        }
        return tdx_capabilities(data);
    case KVM_TDX_INIT_VM:
        return tdx_init_vm(data);
    case KVM_TDX_INIT_VCPU:
        return tdx_init_vcpu(cs, (uintptr_t)data);
    case KVM_TDX_INIT_MEM_REGION:
        return tdx_init_mem_region(data, flags);
    case KVM_TDX_FINALIZE_VM:
        return tdx_finalize();
    default:
        return -EINVAL;
    }
}

void tdx_module_restart(void)
{
    x86_coco_init(X86_COCO_TDX, 0, x86_coco.s_bit);
}

void tdx_module_add_private_ram(RAMBlock *rb)
{
    coco_private_ram_add(rb);
}

int tdx_module_set_tsc_khz(uint32_t khz)
{
    x86_coco.tsc_khz = khz;
    return 0;
}
