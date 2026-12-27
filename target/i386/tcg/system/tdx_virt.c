/*
 * What a TD meets in place of a processor, for TCG
 *
 * The instructions, registers, and CPUID leaves that the Intel TDX module lets
 * a TD have, and those that it makes exceptions of. Section and table numbers
 * are of the Intel TDX Module Base Architecture Specification 348549-009, and,
 * where said, of the Application Binary Interface Reference 348551-009 (ABI).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "accel/tcg/cpu-loop.h"
#include "cpu.h"
#include "cpu-internal.h"
#include "svm.h"
#include "tcg/helper-tcg.h"
#include "tcg/insn-start-words.h"
#include "tdx_internal.h"

#define MSR_IA32_DS_AREA        0x600

/*
 * #VE, with what TDG.VP.VEINFO.GET says of it (11.14). Where the TD has yet
 * to ask about the last one, the module injects #DF.
 */
static G_NORETURN void tdx_ve(CPUX86State *env, uint8_t category,
                              uint32_t reason, uint64_t qual, uint64_t gla,
                              uint64_t gpa, uintptr_t ra)
{
    X86CocoVE *ve = &env->coco.ve;

    if (ve->valid) {
        raise_exception_err_ra(env, EXCP08_DBLE, 0, ra);
    }
    *ve = (X86CocoVE) {
        .valid = true,
        .category = category,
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
    tdx_ve(env, VE_ARCH, VMX_EXIT_EPT_VIOLATION, qual, linear,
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
        tdx_ve(env, VE_PENDING, VMX_EXIT_EPT_VIOLATION,
               1ULL << a->type | 1 << 7 | 1 << 8, linear, a->gpa, ra);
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

/*
 * The instructions and events that VMX takes from the TD, by the exit codes
 * that TCG's checks use, and the VM exits they are to the module.
 */
void x86_tdx_check_intercept(CPUX86State *env, uint32_t type, uint64_t param,
                             uintptr_t ra)
{
    int category = VE_CONFIG_PARAVIRT;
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
        category = VE_NON_CONFIG_PARAVIRT;
        reason = VMX_EXIT_HLT;
        break;
    case SVM_EXIT_INVD:
        category = VE_NON_CONFIG_PARAVIRT;
        reason = VMX_EXIT_INVD;
        break;
    case SVM_EXIT_WBINVD:
        category = VE_NON_CONFIG_PARAVIRT;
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
        category = VE_NON_CONFIG_PARAVIRT;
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
    tdx_ve(env, category, reason, qual, 0, 0, ra);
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
    tdx_ve(env, VE_NON_CONFIG_PARAVIRT, VMX_EXIT_VMCALL, 0, 0, 0, ra);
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
        tdx_ve(env, VE_UNSUPPORTED_FEATURE, VMX_EXIT_CR_ACCESS, reg, 0, 0,
               ra);
    }
}

/* WRMSR of IA32_EFER: LME and NXE stay set (Table 11.6). */
bool x86_tdx_efer_valid(uint64_t val)
{
    return (val & MSR_EFER_LME) && (val & MSR_EFER_NXE);
}
