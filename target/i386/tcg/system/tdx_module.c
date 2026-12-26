/*
 * The TDX module, and KVM's part in running TDs, for TCG
 *
 * What a TD meets in place of a processor in VMX non-root operation: the
 * instructions, registers, and CPUID leaves that the Intel TDX module lets it
 * have, those that it makes #VE of, and TDCALL. Section and table numbers are
 * of the Intel TDX Module Base Architecture Specification 348549-008, and,
 * where said, of the Application Binary Interface Reference 348551-009 (ABI)
 * and the Guest-Host Communication Interface 1.5, 348552-007 (GHCI). Where
 * they leave a choice to the VMM, this does what Linux 7.3's KVM does.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <linux/kvm.h>
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "cpu.h"
#include "cpu-internal.h"
#include "coco.h"
#include "accel/tcg/confidential.h"
#include "accel/tcg/cpu-loop.h"
#include "crypto/hash.h"
#include "crypto/hmac.h"
#include "exec/cputlb.h"
#include "exec/helper-proto.h"
#include "exec/icount.h"
#include "exec/target_page.h"
#include "hw/core/boards.h"
#include "hw/i386/apic.h"
#include "hw/i386/apic_internal.h"
#include "kvm/tdx.h"
#include "svm.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "tcg/helper-tcg.h"
#include "tcg/insn-start-words.h"
#include "tcg/tdx-module.h"

#define SHA384 48
#define TDX_TSC_UNIT_KHZ 25000

#define VMX_EXIT_EPT_VIOLATION  48

#define MSR_IA32_POWER_CTL      0x1fc
#define MSR_IA32_DS_AREA        0x600

/* TD ATTRIBUTES (ABI, Table 3.3). */
#define TD_ATTR_DEBUG           (1ULL << 0)
#define TD_ATTR_SEPT_VE_DISABLE (1ULL << 28)
#define TD_ATTR_PKS             (1ULL << 30)
#define TD_ATTR_PERFMON         (1ULL << 63)

/*
 * XFAM: x87, SSE, AVX, AVX-512, PKRU, CET, user interrupts, AMX, and APX
 * (Table 11.9).
 */
#define TD_XFAM_FIXED1          0x3ULL
#define TD_XFAM                 0xe5ae7ULL
#define TD_XFAM_PKRU            (1ULL << 9)
#define TD_XFAM_CET             (3ULL << 11)
#define TD_XFAM_UINTR           (1ULL << 14)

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

/* TDG.VP.VMCALL's sub-functions (GHCI, Table 2-3), and their status. */
#define VMCALL_MAP_GPA                  0x10001
#define VMCALL_REPORT_FATAL_ERROR       0x10003
#define VMCALL_SUBFUNC_UNSUPPORTED      0x8000000000000003ULL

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

#define CONFIG_FLAGS_GPAW               (1ULL << 0)
#define CONFIG_FLAGS_FLEXIBLE_PENDING_VE (1ULL << 1)

#define TD_CTLS_PENDING_VE_DISABLE      (1ULL << 0)
#define TD_CTLS_ENUM_TOPOLOGY           (1ULL << 1)
#define TD_CTLS_VIRT_CPUID2             (1ULL << 2)
#define TD_CTLS_REDUCE_VE               (1ULL << 3)

/* TDX_FEATURES0: PENDING_EPT_VIOLATION_V2, TOPOLOGY_ENUM, and so on. */
#define TDX_FEATURES0                   (1ULL << 16 | 1ULL << 20 | \
                                         1ULL << 29 | 1ULL << 30)
#define TDX_MODULE_MAJOR                1
#define TDX_MODULE_MINOR                5

/* The TD's control structure, TDCS. */
static struct {
    bool finalized;
    uint64_t attributes;
    uint64_t xfam;
    uint64_t config_flags;
    uint64_t td_ctls;
    int gpaw;
    uint32_t tsc_khz;
    uint8_t mrconfigid[SHA384];
    uint8_t mrowner[SHA384];
    uint8_t mrownerconfig[SHA384];
    QCryptoHash *mrtd_ctx;
    uint8_t mrtd[SHA384];
    uint8_t rtmr[4][SHA384];
    QemuMutex lock;
} tdcs;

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

/*
 * #VE, with what TDG.VP.VEINFO.GET says of it (11.14). Where the TD has yet
 * to ask about the last one, the module injects #DF.
 */
static G_NORETURN void tdx_ve(CPUX86State *env, uint32_t reason, uint64_t qual,
                              uint64_t gla, uint64_t gpa, uintptr_t ra)
{
    X86CocoVE *ve = &env->coco.ve;

    if (ve->valid) {
        raise_exception_err_ra(env, EXCP08_DBLE, 0, ra);
    }
    *ve = (X86CocoVE) {
        .valid = true,
        .reason = reason,
        .qual = qual,
        .gla = gla,
        .gpa = gpa,
    };
    if (reason != VMX_EXIT_EPT_VIOLATION) {
        uint64_t data[INSN_START_WORDS];

        if (cpu_unwind_state_data(env_cpu(env), ra, data)) {
            ve->insn_len = data[2] & X86_PMU_INSN_LEN;
        }
    }
    raise_exception_ra(env, EXCP14_VE, ra);
}

/* An access to shared memory that is not there, as devices' is not. */
G_NORETURN void x86_tdx_mmio(CPUX86State *env, X86CocoAccess *a, vaddr linear,
                             uintptr_t ra)
{
    /* Intel SDM 325462-093 Vol. 3C, Table 30-7: with a linear address. */
    uint64_t qual = 1ULL << a->type | 1 << 7 | 1 << 8;

    if (a->type == MMU_INST_FETCH) {
        qual = 1 << 2 | 1 << 7 | 1 << 8;
    }
    tdx_ve(env, VMX_EXIT_EPT_VIOLATION, qual, linear,
           a->gpa | env->coco.s_bit, ra);
}

/* A private page that is pending: the TD may take it for #VE, or it ends. */
G_NORETURN void x86_tdx_pending(CPUX86State *env, X86CocoAccess *a,
                                vaddr linear, uintptr_t ra)
{
    bool ve = tdcs.config_flags & CONFIG_FLAGS_FLEXIBLE_PENDING_VE ?
              !(tdcs.td_ctls & TD_CTLS_PENDING_VE_DISABLE) :
              !(tdcs.attributes & TD_ATTR_SEPT_VE_DISABLE);

    if (ve) {
        tdx_ve(env, VMX_EXIT_EPT_VIOLATION, 1ULL << a->type | 1 << 7 | 1 << 8,
               linear, a->gpa, ra);
    }
    x86_coco_fatal(env, ra, "TDX: the TD accessed 0x%" HWADDR_PRIx
                   " before it accepted it", a->gpa);
}

/*
 * The CPUID leaves that the module leaves to the TD's #VE handler (11.11).
 * Its reduction of #VE has most of them read as 0 instead.
 */
static bool cpuid_paravirt(uint32_t leaf)
{
    switch (leaf) {
    case 0x2:
    case 0x5:
    case 0x6:
    case 0x9:
    case 0xb:
    case 0xf:
    case 0x10:
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x1a:
    case 0x1b:
    case 0x1f:
    case 0x20:
        return true;
    default:
        return leaf >= 0x80000009 || (leaf > 0x24 && leaf < 0x80000000);
    }
}

/*
 * CPUID: false where it is #VE. The module has values of its own for the
 * enumeration of TDX (Table 11.5) and the TSC's frequency.
 */
static bool tdx_cpuid(CPUX86State *env, uint32_t leaf, uint32_t subleaf,
                      uint32_t r[4])
{
    bool reduce = tdcs.td_ctls & TD_CTLS_REDUCE_VE;

    memset(r, 0, 4 * sizeof(r[0]));
    switch (leaf) {
    case 0x15:
        /* A crystal of 25 MHz, which the TSC's rate is a multiple of. */
        r[0] = 1;
        r[1] = tdcs.tsc_khz / TDX_TSC_UNIT_KHZ;
        r[2] = 25000000;
        return true;
    case 0x21:
        if (!subleaf) {
            r[1] = 0x65746e49;
            r[2] = 0x20202020;
            r[3] = 0x5844546c;
        }
        return true;
    case 0x2:
        if (tdcs.td_ctls & (TD_CTLS_VIRT_CPUID2 | TD_CTLS_REDUCE_VE)) {
            break;
        }
        return false;
    case 0xb:
    case 0x1f:
        if (tdcs.td_ctls & (TD_CTLS_ENUM_TOPOLOGY | TD_CTLS_REDUCE_VE)) {
            break;
        }
        return false;
    default:
        if (leaf >= 0x40000000 && leaf <= 0x4fffffff) {
            return false;
        }
        if (cpuid_paravirt(leaf)) {
            return reduce;
        }
        break;
    }
    cpu_x86_cpuid(env, leaf, subleaf, &r[0], &r[1], &r[2], &r[3]);
    if (leaf == 0) {
        /* Software looks for leaf 21H only where it is in the range (11.4). */
        r[0] = MAX(r[0], 0x21);
    } else if (leaf == 1) {
        r[2] |= CPUID_EXT_HYPERVISOR;
        if (reduce) {
            r[3] &= ~(CPUID_MCE | CPUID_MCA | CPUID_MTRR);
        }
    }
    return true;
}

typedef enum MSRAccess {
    MSR_NATIVE,
    MSR_VE,
    MSR_GP,
} MSRAccess;

/* What RDMSR and WRMSR find (11.10). */
static MSRAccess tdx_msr(CPUX86State *env, uint32_t msr, bool write)
{
    bool reduce = tdcs.td_ctls & TD_CTLS_REDUCE_VE;

    switch (msr) {
    case MSR_EFER:
    case MSR_PAT:
    case MSR_STAR:
    case MSR_LSTAR:
    case MSR_FMASK:
    case MSR_FSBASE:
    case MSR_GSBASE:
    case MSR_KERNELGSBASE:
    case MSR_TSC_AUX:
    case MSR_IA32_SYSENTER_CS:
    case MSR_IA32_SYSENTER_ESP:
    case MSR_IA32_SYSENTER_EIP:
    case MSR_IA32_SPEC_CTRL:
    case MSR_IA32_PRED_CMD:
    case MSR_IA32_FLUSH_CMD:
    case MSR_IA32_XSS:
    case MSR_IA32_XFD:
    case MSR_IA32_XFD_ERR:
    case MSR_IA32_DEBUGCTL:
    case MSR_IA32_DS_AREA:
        return MSR_NATIVE;
    case MSR_IA32_U_CET:
    case MSR_IA32_S_CET:
    case MSR_IA32_PL0_SSP:
    case MSR_IA32_PL1_SSP:
    case MSR_IA32_PL2_SSP:
    case MSR_IA32_PL3_SSP:
    case MSR_IA32_INT_SSP_TAB:
        return tdcs.xfam & TD_XFAM_CET ? MSR_NATIVE : MSR_GP;
    case MSR_IA32_UINTR_RR ... MSR_IA32_UINTR_TT:
        return tdcs.xfam & TD_XFAM_UINTR ? MSR_NATIVE : MSR_GP;
    case MSR_IA32_PKRS:
        return tdcs.attributes & TD_ATTR_PKS ? MSR_NATIVE : MSR_GP;
    case MSR_IA32_TSC:
    case MSR_IA32_APICBASE:
    case MSR_IA32_MISC_ENABLE:
        return write ? MSR_VE : MSR_NATIVE;
    case MSR_IA32_ARCH_CAPABILITIES:
        return write ? MSR_GP : MSR_NATIVE;
    /* The processor virtualises these registers of the local APIC. */
    case MSR_APIC_START + 0x08:     /* TPR */
    case MSR_APIC_START + 0x0a:     /* PPR */
    case MSR_APIC_START + 0x0b:     /* EOI */
    case MSR_APIC_START + 0x10 ... MSR_APIC_START + 0x27: /* ISR to IRR */
    case MSR_APIC_START + 0x3f:     /* SELF IPI */
        return MSR_NATIVE;
    case MSR_IA32_FEATURE_CONTROL:
        return reduce ? MSR_GP : MSR_VE;
    case MSR_IA32_VMX_BASIC ... MSR_IA32_VMX_VMFUNC:
        return MSR_GP;
    case MSR_MTRRcap:
    case MSR_MTRRdefType:
    case MSR_MTRRphysBase(0) ... MSR_MTRRphysMask(MSR_MTRRcap_VCNT):
        return reduce ? MSR_GP : MSR_VE;
    default:
        return MSR_VE;
    }
}

/* The MSRs that KVM reads and writes for TDG.VP.VMCALL. */
static bool vmcall_msr(uint32_t msr, bool write)
{
    switch (msr) {
    case MSR_IA32_APICBASE:
    case MSR_EFER:
    case MSR_IA32_FEATURE_CONTROL:
        return !write;
    case MSR_IA32_UCODE_REV:
    case MSR_IA32_ARCH_CAPABILITIES:
    case MSR_IA32_POWER_CTL:
    case MSR_PAT:
    case MSR_MTRRcap:
    case MSR_MTRRdefType:
    case MSR_MTRRphysBase(0) ... MSR_MTRRphysMask(MSR_MTRRcap_VCNT):
    case MSR_MTRRfix64K_00000:
    case MSR_MTRRfix16K_80000:
    case MSR_MTRRfix16K_A0000:
    case MSR_MTRRfix4K_C0000 ... MSR_MTRRfix4K_F8000:
    case MSR_IA32_TSCDEADLINE:
    case MSR_IA32_MISC_ENABLE:
    case MSR_PLATFORM_INFO:
    case MSR_MISC_FEATURES_ENABLES:
    case MSR_MCG_CAP:
    case MSR_MCG_STATUS:
    case MSR_MCG_CTL:
    case MSR_MCG_EXT_CTL:
    case MSR_MC0_CTL ... MSR_MC0_CTL + 4 * MCE_BANKS_DEF - 1:
    case MSR_APIC_START ... MSR_APIC_END:
        return true;
    default:
        return false;
    }
}

/*
 * The instructions and events that VMX takes from the TD, by the exit codes
 * that TCG's checks use, and the VM exits they are to the module.
 */
void x86_tdx_check_intercept(CPUX86State *env, uint32_t type, uint64_t param,
                             uintptr_t ra)
{
    uint64_t qual = 0;
    uint32_t reason;

    switch (type) {
    case SVM_EXIT_CPUID: {
        uint32_t r[4];

        if (!env->coco.cpuid_ve[!!(env->hflags & HF_CPL_MASK)] &&
            tdx_cpuid(env, env->regs[R_EAX], env->regs[R_ECX], r)) {
            return;
        }
        reason = VMX_EXIT_CPUID;
        break;
    }
    case SVM_EXIT_HLT:
        reason = VMX_EXIT_HLT;
        break;
    case SVM_EXIT_INVD:
        reason = VMX_EXIT_INVD;
        break;
    case SVM_EXIT_WBINVD:
        reason = VMX_EXIT_WBINVD;
        break;
    case SVM_EXIT_MWAIT:
    case SVM_EXIT_MWAIT_COND:
        reason = VMX_EXIT_MWAIT;
        break;
    case SVM_EXIT_MONITOR:
        reason = VMX_EXIT_MONITOR;
        break;
    case SVM_EXIT_RDPMC:
        if (tdcs.attributes & TD_ATTR_PERFMON) {
            return;
        }
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    case SVM_EXIT_RSM:
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    case SVM_EXIT_IOIO: {
        /* Intel SDM 325462-093 Vol. 3C, Table 30-5. */
        unsigned int size = param >> SVM_IOIO_SIZE_SHIFT & 7;

        qual = (size - 1) | (param & SVM_IOIO_TYPE_MASK ? 1 << 3 : 0) |
               (param & SVM_IOIO_STR_MASK ? 1 << 4 : 0) |
               (param & SVM_IOIO_REP_MASK ? 1 << 5 : 0) |
               (param & SVM_IOIO_IMM_MASK ? 1 << 6 : 0) |
               (param & 0xffff0000);
        reason = VMX_EXIT_IO;
        break;
    }
    case SVM_EXIT_MSR:
        switch (tdx_msr(env, env->regs[R_ECX], param)) {
        case MSR_NATIVE:
            return;
        case MSR_GP:
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        default:
            reason = param ? VMX_EXIT_WRMSR : VMX_EXIT_RDMSR;
            break;
        }
        break;
    default:
        return;
    }
    tdx_ve(env, reason, qual, 0, 0, ra);
}

/* CPUID, where it is not #VE. */
void x86_tdx_cpuid(CPUX86State *env)
{
    uint32_t r[4];

    tdx_cpuid(env, env->regs[R_EAX], env->regs[R_ECX], r);
    env->regs[R_EAX] = r[0];
    env->regs[R_EBX] = r[1];
    env->regs[R_ECX] = r[2];
    env->regs[R_EDX] = r[3];
}

/* VMCALL. */
G_NORETURN void x86_tdx_vmcall(CPUX86State *env, uintptr_t ra)
{
    tdx_ve(env, VMX_EXIT_VMCALL, 0, 0, 0, ra);
}

/*
 * MOV to CR0 and CR4 (11.9): the bits that the module holds on to. It lets
 * the value through to the architecture's own checks otherwise.
 */
void x86_tdx_check_cr(CPUX86State *env, int reg, uint64_t val, uintptr_t ra)
{
    bool ve = false;

    switch (reg) {
    case 0:
        ve = !(val & CR0_PE_MASK) || !(val & CR0_NE_MASK) ||
             (val & (CR0_CD_MASK | CR0_NW_MASK));
        break;
    case 4:
        if (!(val & CR4_MCE_MASK) != !(env->cr[4] & CR4_MCE_MASK)) {
            if (!(tdcs.td_ctls & TD_CTLS_REDUCE_VE)) {
                ve = true;
            } else if (val & CR4_MCE_MASK) {
                raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
            }
        }
        ve |= !!(val & (CR4_VMXE_MASK | CR4_SMXE_MASK));
        if (((val & CR4_PKE_MASK) && !(tdcs.xfam & TD_XFAM_PKRU)) ||
            ((val & CR4_CET_MASK) && !(tdcs.xfam & TD_XFAM_CET)) ||
            ((val & CR4_UINTR_MASK) && !(tdcs.xfam & TD_XFAM_UINTR)) ||
            ((val & CR4_PKS_MASK) && !(tdcs.attributes & TD_ATTR_PKS))) {
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        }
        break;
    default:
        return;
    }
    if (ve) {
        tdx_ve(env, VMX_EXIT_CR_ACCESS, reg, 0, 0, ra);
    }
}

/* WRMSR of IA32_EFER: LME and NXE stay set (Table 11.6). */
bool x86_tdx_efer_valid(uint64_t val)
{
    return (val & MSR_EFER_LME) && (val & MSR_EFER_NXE);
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

/*
 * MapGPA (GHCI, 3.2), with the hypervisor's checks of KVM's tdx_map_gpa().
 * Pages that become private are pending until the TD accepts them.
 */
static uint64_t vmcall_map_gpa(CPUX86State *env, uint64_t gpa, uint64_t size)
{
    CPUState *cs = env_cpu(env);
    uint64_t s = env->coco.s_bit, end = gpa + size;
    bool private = !(gpa & s);

    env->regs[R_R11] = gpa;
    if (end <= gpa || end > s * 2 || private != !((end - 1) & s)) {
        return TDG_VP_VMCALL_INVALID_OPERAND;
    }
    if ((gpa | size) & ~TARGET_PAGE_MASK) {
        return TDG_VP_VMCALL_ALIGN_ERROR;
    }
    gpa &= ~s;
    end = gpa + size;
    while (gpa < end) {
        uint64_t len = MIN(end - gpa, 2 * MiB - (gpa & (2 * MiB - 1)));
        TCGExclusive x;

        WITH_RCU_READ_LOCK_GUARD() {
            if (private && !coco_page_flags(gpa, NULL, NULL)) {
                env->regs[R_R11] = gpa;
                return TDG_VP_VMCALL_INVALID_OPERAND;
            }
        }
        x = tcg_exclusive_begin(cs);
        coco_convert(gpa, len, private, true);
        tcg_exclusive_end(cs, x);
        gpa += len;
    }
    return TDG_VP_VMCALL_SUCCESS;
}

/*
 * CPUID as KVM has it, whose user Nephrite plays: with KVM's identity but none
 * of its features, and the rates of the TSC and the APIC timer in kHz in leaf
 * 4000_0010h, from which OVMF learns the latter.
 */
static void vmcall_cpuid(CPUX86State *env, uint32_t leaf, uint32_t subleaf,
                         uint32_t c[4])
{
    switch (leaf) {
    case 0x40000000:
        c[0] = 0x40000010;
        memcpy(&c[1], "KVMKVMKVM\0\0\0", 12);
        break;
    case 0x40000001 ... 0x4000000f:
        memset(c, 0, 4 * sizeof(c[0]));
        break;
    case 0x40000010:
        memset(c, 0, 4 * sizeof(c[0]));
        c[0] = tdcs.tsc_khz;
        c[1] = NANOSECONDS_PER_SECOND / TDX_APIC_BUS_CYCLES_NS / 1000;
        break;
    default:
        cpu_x86_cpuid(env, leaf, subleaf, &c[0], &c[1], &c[2], &c[3]);
        break;
    }
}

/* What Nephrite answers KVM's exits with goes for TCG, too. */
static uint64_t vmcall_kvm_exit(CPUX86State *env, uint64_t leaf)
{
    X86CPU *cpu = env_archcpu(env);
    g_autofree struct kvm_run *run = g_new0(struct kvm_run, 1);
    uint64_t s = env->coco.s_bit, r12 = env->regs[R_R12], ret;

    bql_lock();
    switch (leaf) {
    case TDVMCALL_GET_TD_VM_CALL_INFO:
        ret = TDG_VP_VMCALL_SUCCESS;
        run->tdx.get_tdvmcall_info.leaf = r12;
        if (r12 == 1) {
            tdx_handle_get_tdvmcall_info(cpu, run);
        } else if (r12) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        env->regs[R_R11] = run->tdx.get_tdvmcall_info.r11;
        env->regs[R_R12] = run->tdx.get_tdvmcall_info.r12;
        env->regs[R_R13] = run->tdx.get_tdvmcall_info.r13;
        env->regs[R_R14] = run->tdx.get_tdvmcall_info.r14;
        break;
    case TDVMCALL_GET_QUOTE:
        if (!(r12 & s)) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        run->tdx.get_quote.gpa = r12 & ~s;
        run->tdx.get_quote.size = env->regs[R_R13];
        tdx_handle_get_quote(cpu, run);
        ret = run->tdx.get_quote.ret;
        break;
    default:
        run->tdx.setup_event_notify.vector = r12;
        tdx_handle_setup_event_notify_interrupt(cpu, run);
        ret = run->tdx.setup_event_notify.ret;
        break;
    }
    bql_unlock();
    return ret;
}

static G_NORETURN void vmcall_fatal(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    g_autofree struct kvm_run *run = g_new0(struct kvm_run, 1);

    for (int i = 0; i < 16; i++) {
        run->system_event.data[i] = env->regs[i];
    }
    bql_lock();
    if (tdx_handle_report_fatal_error(env_archcpu(env), run) < 0) {
        cpu_exit(cs);
    }
    bql_unlock();
    g_free(g_steal_pointer(&run));
    do_end_instruction(env);
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/*
 * TDG.VP.VMCALL (ABI, 5.6.26; GHCI, chapter 3). The TD's registers that RCX
 * names are the VMM's to read and to write; it needs no others.
 */
static void td_vmcall(CPUX86State *env)
{
    uint64_t *r = env->regs, r12 = r[R_R12], r13 = r[R_R13];
    uint64_t r14 = r[R_R14], r15 = r[R_R15], leaf = r[R_R11];
    uint64_t ret = TDG_VP_VMCALL_SUCCESS;
    bool halt = false;

    if (r[R_R10]) {
        /* A hypercall of KVM's own: TCG has none (KVM_ENOSYS). */
        r[R_R10] = -1000;
        return;
    }
    switch (leaf) {
    case VMX_EXIT_CPUID: {
        uint32_t c[4];

        vmcall_cpuid(env, r12, r13, c);
        r[R_R12] = c[0];
        r[R_R13] = c[1];
        r[R_R14] = c[2];
        r[R_R15] = c[3];
        break;
    }
    case VMX_EXIT_HLT:
        halt = true;
        break;
    case VMX_EXIT_IO: {
        uint8_t buf[8] = { 0 };

        if ((r12 != 1 && r12 != 2 && r12 != 4) || r13 > 1) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        stq_le_p(buf, r13 ? r15 : 0);
        address_space_rw(&address_space_io, (uint16_t)r14,
                         cpu_get_mem_attrs(env), buf, r12, r13);
        if (!r13) {
            r[R_R11] = ldq_le_p(buf);
        }
        break;
    }
    case VMX_EXIT_RDMSR:
        if (!vmcall_msr(r12, false) || !x86_cpu_rdmsr(env, r12, &r[R_R11])) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
        }
        break;
    case VMX_EXIT_WRMSR:
        if (!vmcall_msr(r12, true) || !x86_cpu_wrmsr(env, r12, r13)) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
        }
        break;
    case VMX_EXIT_EPT_VIOLATION: {
        /* #VE.RequestMMIO */
        uint64_t s = env->coco.s_bit;
        uint8_t buf[8] = { 0 };

        if (!is_power_of_2(r12) || r12 > 8 || r13 > 1 || !(r14 & s) ||
            !((r14 + r12 - 1) & s)) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        stq_le_p(buf, r13 ? r15 : 0);
        x86_coco_mmio(env, r14 & ~s, buf, r12, r13);
        if (!r13) {
            r[R_R11] = ldq_le_p(buf);
        }
        break;
    }
    case VMX_EXIT_WBINVD:
        break;
    case VMCALL_MAP_GPA:
        ret = vmcall_map_gpa(env, r12, r13);
        break;
    case VMCALL_REPORT_FATAL_ERROR:
        vmcall_fatal(env);
    case TDVMCALL_GET_TD_VM_CALL_INFO:
    case TDVMCALL_GET_QUOTE:
    case TDVMCALL_SETUP_EVENT_NOTIFY_INTERRUPT:
        ret = vmcall_kvm_exit(env, leaf);
        break;
    default:
        ret = VMCALL_SUBFUNC_UNSUPPORTED;
        break;
    }
    r[R_R10] = ret;
    if (halt) {
        CPUState *cs = env_cpu(env);

        /*
         * R12 says whether interrupts are blocked: where it is 0, they end
         * the wait even while RFLAGS.IF is clear.
         */
        env->mwait_halted = true;
        env->mwait_masked = !(r12 & 1);
        env->monitor_memory = false;
        do_end_instruction(env);
        cs->halted = 1;
        cs->exception_index = EXCP_HLT;
        cpu_loop_exit(cs);
    }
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
        td_vmcall(env);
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
