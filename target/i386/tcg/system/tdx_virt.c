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
#include "exec/cpu-common.h"
#include "cpu.h"
#include "cpu-internal.h"
#include "svm.h"
#include "tcg/helper-tcg.h"
#include "tcg/insn-start-words.h"
#include "tdx_internal.h"

/*
 * #VE, with what TDG.VP.VEINFO.GET says of it (11.14). Where the TD has yet
 * to ask about the last one, the module injects #DF.
 */
static G_NORETURN void tdx_ve_info(CPUX86State *env, uint8_t category,
                                   uint32_t reason, uint64_t qual,
                                   uint64_t gla, uint64_t gpa, uint32_t info,
                                   uintptr_t ra)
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
        .insn_info = info,
    };
    if (reason != VMX_EXIT_EPT_VIOLATION) {
        uint64_t data[INSN_START_WORDS];

        if (cpu_unwind_state_data(env_cpu(env), ra, data)) {
            ve->insn_len = data[2] & X86_PMU_INSN_LEN;
        }
    }
    raise_exception_ra(env, EXCP14_VE, ra);
}

static G_NORETURN void tdx_ve(CPUX86State *env, uint8_t category,
                              uint32_t reason, uint64_t qual, uint64_t gla,
                              uint64_t gpa, uintptr_t ra)
{
    tdx_ve_info(env, category, reason, qual, gla, gpa, 0, ra);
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
 * A CPU feature that the TD can have the module virtualise as absent instead
 * of leaving it to the TD's #VE handler (ABI, Table 4.6): whether its virtual
 * CPUID bit is set. Without TD_CTLS.REDUCE_VE, some features are always there.
 */
static bool tdx_feature(CPUX86State *env, FeatureWord w, uint32_t bit,
                        int ctl, bool fixed)
{
    if (!(tdcs.td_ctls & TD_CTLS_REDUCE_VE)) {
        return fixed || (env->features[w] & bit);
    }
    return (tdcs.paravirt_ctls >> ctl & 1) && (env->features[w] & bit);
}

static const struct {
    FeatureWord w;
    uint32_t bit;
    bool fixed;
} paravirt_features[PARAVIRT_NUM] = {
    [PARAVIRT_CORE_CAPABILITIES] = {
        FEAT_7_0_EDX, CPUID_7_0_EDX_CORE_CAPABILITY, true
    },
    [PARAVIRT_DCA] = { FEAT_1_ECX, CPUID_EXT_DCA },
    [PARAVIRT_EST] = { FEAT_1_ECX, CPUID_EXT_EST },
    [PARAVIRT_MCA] = { FEAT_1_EDX, CPUID_MCA, true },
    [PARAVIRT_MTRR] = { FEAT_1_EDX, CPUID_MTRR, true },
    [PARAVIRT_PCONFIG] = { FEAT_7_0_EDX, 1U << 18 },
    [PARAVIRT_RDT_A] = { FEAT_7_0_EBX, 1U << 15 },
    [PARAVIRT_RDT_M] = { FEAT_7_0_EBX, 1U << 12 },
    [PARAVIRT_ACPI] = { FEAT_1_EDX, CPUID_ACPI },
    [PARAVIRT_TM2] = { FEAT_1_ECX, CPUID_EXT_TM2 },
    [PARAVIRT_TME] = { FEAT_7_0_ECX, 1U << 13 },
    [PARAVIRT_TSC_DEADLINE] = { FEAT_1_ECX, CPUID_EXT_TSC_DEADLINE_TIMER },
};

static bool paravirt_feature(CPUX86State *env, int ctl)
{
    return tdx_feature(env, paravirt_features[ctl].w,
                       paravirt_features[ctl].bit, ctl,
                       paravirt_features[ctl].fixed);
}

/* CR4.MCE and CPUID.01H:EDX.MCE go with the control of the MCA. */
static bool mce_feature(CPUX86State *env)
{
    return tdx_feature(env, FEAT_1_EDX, CPUID_MCE, PARAVIRT_MCA, true);
}

/*
 * How the module virtualises each CPUID leaf that it knows (Intel's "TDX
 * Module ABI Definitions" of November 2026, cpuid_virtualization.csv): the
 * bits that the host or the processor has a say in, and what the others are.
 * The leaves of which all bits are 0 follow in cpuid_zero[].
 */
#define ALL_BITS        0xffffffff

static const struct {
    uint32_t leaf;
    uint32_t first;     /* sub-leaf */
    uint32_t last;
    uint32_t free[4];
    uint32_t fixed[4];
} cpuid_table[] = {
    { 0x0, 0, UINT32_MAX, { 0 }, { 0x29, 0x756e6547, 0x6c65746e, 0x49656e69 } },
    { 0x1, 0, UINT32_MAX, { 0x0fff3fff, 0xffff0000, 0x39045d88, 0xb8445080 },
      { 0, 0x800, 0xc6faa217, 0x07a9ab7f } },
    { 0x2, 0, UINT32_MAX, { 0 }, { 0x00feff01, 0, 0, 0 } },
    { 0x4, 0, 3, { 0xffffc3ff, 0xfffff000, ALL_BITS, 0x7 }, { 0, 0x3f } },
    { 0x5, 0, UINT32_MAX, { 0xffff, 0xffff, 0x3, ALL_BITS } },
    { 0x6, 0, UINT32_MAX, { 0 }, { 0x4 } },
    { 0x7, 0, 0, { 0, 0xde2b9b38, 0x82c17fff, 0x43dd413c },
      { 0x2, 0x219424c1, 0x19000000, 0xbc000400 } },
    /* EAX, EBX, and EDX; of ECX, MTT (11.22) and DOITMNI (Table 17.2). */
    { 0x7, 1, 1, { 0x84ae1dff, 0xd0000000, 0x440, 0x002bcd3e } },
    { 0x7, 2, 2, { 0, 0, 0, 0x28 }, { 0, 0, 0, 0x17 } },
    { 0xa, 0, UINT32_MAX, { ALL_BITS, ALL_BITS, ALL_BITS, 0x9fff } },
    { 0xb, 0, 1, { 0x1f, 0xffff, 0xffff, ALL_BITS } },
    { 0xb, 2, 2, { 0, 0, 0xff, ALL_BITS } },
    { 0xd, 0, 0, { 0x000e02e4, ALL_BITS, ALL_BITS, 0 }, { 0x3 } },
    { 0xd, 1, 1, { 0x10, ALL_BITS, 0xd900, 0 }, { 0xf } },
    { 0xd, 2, 0x13, { ALL_BITS, ALL_BITS, ALL_BITS, 0 } },
    { 0x14, 0, 0, { ALL_BITS, 0x1ff, 0x8000000f, 0 } },
    { 0x14, 1, 1, { 0xffff0007, ALL_BITS, 0, 0 } },
    { 0x18, 0, 8, { ALL_BITS, ALL_BITS, ALL_BITS, ALL_BITS } },
    { 0x1c, 0, UINT32_MAX, { ALL_BITS, ALL_BITS, ALL_BITS, ALL_BITS } },
    { 0x1d, 0, 1, { ALL_BITS, ALL_BITS, ALL_BITS, ALL_BITS } },
    { 0x1e, 0, 0, { ALL_BITS, ALL_BITS, ALL_BITS, ALL_BITS } },
    { 0x1e, 1, 1, { 0x19f, 0, 0, 0 } },
    { 0x1f, 0, 5, { 0x1f, 0xffff, 0xffff, ALL_BITS } },
    { 0x21, 0, 0, { 0 }, { 0, 0x65746e49, 0x20202020, 0x5844546c } },
    { 0x23, 0, 0, { 0x3f, ALL_BITS, 0, 0 } },
    { 0x23, 1, 2, { ALL_BITS, ALL_BITS, 0, 0 } },
    { 0x23, 3, 3, { ALL_BITS, 0, 0, 0 } },
    { 0x23, 4, 4, { 0, ALL_BITS, 0, 0 } },
    { 0x23, 5, 5, { ALL_BITS, ALL_BITS, ALL_BITS, ALL_BITS } },
    { 0x24, 0, 0, { ALL_BITS, 0x000700ff, 0, 0 } },
    { 0x80000000, 0, UINT32_MAX, { 0 }, { 0x80000008 } },
    { 0x80000001, 0, UINT32_MAX, { 0, 0, 0, 0x800 },
      { 0, 0, 0x121, 0x2c100000 } },
    { 0x80000002, 0, UINT32_MAX, { 0 },
      { 0x65746e49, 0x4454206c, 0x20202058 } },
    { 0x80000006, 0, UINT32_MAX, { 0, 0, 0xffff0000, 0 }, { 0, 0, 0x7040, 0 } },
    { 0x80000007, 0, UINT32_MAX, { 0 }, { 0, 0, 0, 0x100 } },
    { 0x80000008, 0, UINT32_MAX, { 0xffff, 0x200, 0, 0 } },
};

static const struct {
    uint32_t leaf;
    uint32_t last;      /* sub-leaf */
} cpuid_zero[] = {
    { 0x3, UINT32_MAX }, { 0x4, 4 }, { 0x8, UINT32_MAX }, { 0x9, UINT32_MAX },
    { 0xc, UINT32_MAX }, { 0xe, UINT32_MAX }, { 0xf, 1 }, { 0x10, 3 },
    { 0x11, UINT32_MAX }, { 0x12, UINT32_MAX }, { 0x13, UINT32_MAX },
    { 0x16, UINT32_MAX }, { 0x17, 3 }, { 0x19, UINT32_MAX },
    { 0x1a, UINT32_MAX }, { 0x1b, 1 }, { 0x20, UINT32_MAX },
    { 0x21, UINT32_MAX }, { 0x22, UINT32_MAX }, { 0x24, 1 },
    { 0x25, UINT32_MAX }, { 0x26, UINT32_MAX }, { 0x27, UINT32_MAX },
    { 0x28, UINT32_MAX }, { 0x29, 0 }, { 0x80000003, UINT32_MAX },
    { 0x80000004, UINT32_MAX }, { 0x80000005, UINT32_MAX },
};

/*
 * The leaves that are #VE(CONFIG_PARAVIRT) unless the TD asks for values.
 * Intel's table has the values alone; the module's specifications of its 1.0
 * releases listed these.
 */
static bool cpuid_paravirt(CPUX86State *env, uint32_t leaf)
{
    bool reduce = tdcs.td_ctls & TD_CTLS_REDUCE_VE;

    switch (leaf) {
    case 0x2:
        return !(tdcs.td_ctls & (TD_CTLS_VIRT_CPUID2 | TD_CTLS_REDUCE_VE));
    case 0xb:
    case 0x1f:
        return !(tdcs.td_ctls & (TD_CTLS_ENUM_TOPOLOGY | TD_CTLS_REDUCE_VE));
    case 0x9:
        /* Direct cache access (ABI, Table 4.6). */
        return !reduce || paravirt_feature(env, PARAVIRT_DCA);
    case 0x5:
    case 0x6:
    case 0xf:
    case 0x10:
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x1a:
    case 0x1b:
    case 0x20:
        return !reduce;
    default:
        return false;
    }
}

/* CPUID: 0, or the category of the #VE that it is (11.11). */
static int tdx_cpuid(CPUX86State *env, uint32_t leaf, uint32_t subleaf,
                     uint32_t r[4])
{
    static const struct {
        int reg;
        uint32_t leaf;
    } paravirt_regs[PARAVIRT_NUM] = {
        [PARAVIRT_CORE_CAPABILITIES] = { 3, 7 },
        [PARAVIRT_DCA] = { 2, 1 },
        [PARAVIRT_EST] = { 2, 1 },
        [PARAVIRT_MCA] = { 3, 1 },
        [PARAVIRT_MTRR] = { 3, 1 },
        [PARAVIRT_PCONFIG] = { 3, 7 },
        [PARAVIRT_RDT_A] = { 1, 7 },
        [PARAVIRT_RDT_M] = { 1, 7 },
        [PARAVIRT_ACPI] = { 3, 1 },
        [PARAVIRT_TM2] = { 2, 1 },
        [PARAVIRT_TME] = { 2, 7 },
        [PARAVIRT_TSC_DEADLINE] = { 2, 1 },
    };
    const uint32_t *free = NULL, *fixed = NULL;

    memset(r, 0, 4 * sizeof(r[0]));
    if (cpuid_paravirt(env, leaf)) {
        return VE_CONFIG_PARAVIRT;
    }
    for (int i = 0; i < ARRAY_SIZE(cpuid_table); i++) {
        if (cpuid_table[i].leaf == leaf && subleaf >= cpuid_table[i].first &&
            subleaf <= cpuid_table[i].last) {
            free = cpuid_table[i].free;
            fixed = cpuid_table[i].fixed;
            break;
        }
    }
    if (!free) {
        for (int i = 0; i < ARRAY_SIZE(cpuid_zero); i++) {
            if (cpuid_zero[i].leaf == leaf && subleaf <= cpuid_zero[i].last) {
                return 0;
            }
        }
        if (leaf == 0x15) {
            /* A crystal of 25 MHz, which the TSC's rate is a multiple of. */
            r[0] = 1;
            r[1] = tdcs.tsc_khz / TDX_TSC_UNIT_KHZ;
            r[2] = 25000000;
            return 0;
        }
        /*
         * The range for hypervisors, and all that the module does not know,
         * whatever the TD has it reduce.
         */
        return VE_NON_CONFIG_PARAVIRT;
    }

    cpu_x86_cpuid(env, leaf, subleaf, &r[0], &r[1], &r[2], &r[3]);
    for (int i = 0; i < 4; i++) {
        r[i] = (r[i] & free[i]) | fixed[i];
    }
    if (leaf == 1) {
        if (!(tdcs.td_ctls & (TD_CTLS_ENUM_TOPOLOGY | TD_CTLS_REDUCE_VE))) {
            r[1] = (r[1] & 0x00ffffff) | (uint32_t)env_cpu(env)->cpu_index
                   << 24;
        }
        r[3] = mce_feature(env) ? r[3] | CPUID_MCE : r[3] & ~CPUID_MCE;
    }
    if (leaf == 1 || (leaf == 7 && !subleaf)) {
        for (int i = 0; i < PARAVIRT_NUM; i++) {
            uint32_t bit = paravirt_features[i].bit;

            if (paravirt_regs[i].leaf == leaf) {
                uint32_t *reg = &r[paravirt_regs[i].reg];

                *reg = paravirt_feature(env, i) ? *reg | bit : *reg & ~bit;
            }
        }
    }
    return 0;
}

/*
 * RDMSR and WRMSR (11.10): what the module does with each MSR, by Intel's
 * "TDX Module ABI Definitions" of November 2026, msr_virtualization.csv.
 */
typedef enum MSRRule {
    /* What no line has: #GP(0) with TD_CTLS.REDUCE_VE, else #VE. */
    R_REDUCE = 0,
    R_NATIVE,
    R_VE,               /* #VE(NON_CONFIG_PARAVIRT) */
    R_GP,
    R_SPECIAL,          /* see tdx_msr_special() */
    /* #GP(0) where the TD lacks the feature, else #VE(CONFIG_PARAVIRT). */
    R_PARAVIRT,
    R_CORE_CAPABILITIES = R_PARAVIRT + PARAVIRT_CORE_CAPABILITIES,
    R_DCA = R_PARAVIRT + PARAVIRT_DCA,
    R_EST = R_PARAVIRT + PARAVIRT_EST,
    R_MCA = R_PARAVIRT + PARAVIRT_MCA,
    R_MTRR = R_PARAVIRT + PARAVIRT_MTRR,
    R_PCONFIG = R_PARAVIRT + PARAVIRT_PCONFIG,
    R_RDT_A = R_PARAVIRT + PARAVIRT_RDT_A,
    R_RDT_M = R_PARAVIRT + PARAVIRT_RDT_M,
    R_ACPI = R_PARAVIRT + PARAVIRT_ACPI,
    R_TM2 = R_PARAVIRT + PARAVIRT_TM2,
    R_TME = R_PARAVIRT + PARAVIRT_TME,
    R_TSC_DEADLINE = R_PARAVIRT + PARAVIRT_TSC_DEADLINE,
    /* #GP(0) where the TD lacks the feature, else native. */
    R_PERFMON = R_PARAVIRT + PARAVIRT_NUM,
    R_PEBS,
    R_ARCH_PEBS,
    R_USER_MSR,
    R_WAITPKG,
    R_TSX,
    R_XFD,
    R_FRED,
    R_CET,
    R_PL0_SSP,
    R_PKS,
    R_UINTR,
    R_PT,
    R_LBR,
} MSRRule;

static const struct {
    uint32_t first;
    uint32_t last;
    uint8_t rd;         /* MSRRule */
    uint8_t wr;
} msr_table[] = {
    { 0x000, 0x001, R_VE, R_VE },       /* IA32_P5_MC_* */
    { 0x006, 0x006, R_VE, R_VE },       /* IA32_MONITOR_FILTER_SIZE */
    { MSR_IA32_TSC, MSR_IA32_TSC, R_NATIVE, R_VE },
    { 0x017, 0x017, R_VE, R_REDUCE },   /* IA32_PLATFORM_ID */
    { MSR_IA32_APICBASE, MSR_IA32_APICBASE, R_VE, R_VE },
    { 0x01c, 0x01c, R_USER_MSR, R_USER_MSR },
    { 0x033, 0x033, R_CORE_CAPABILITIES, R_CORE_CAPABILITIES },
    { 0x034, 0x034, R_SPECIAL, R_SPECIAL }, /* MSR_SMI_COUNT */
    { MSR_IA32_FEATURE_CONTROL, MSR_IA32_FEATURE_CONTROL,
      R_SPECIAL, R_REDUCE },
    { MSR_IA32_SPEC_CTRL, MSR_IA32_PRED_CMD, R_NATIVE, R_NATIVE },
    { 0x04e, 0x04e, R_SPECIAL, R_REDUCE },  /* IA32_PPIN_CTL */
    { 0x079, 0x079, R_REDUCE, R_SPECIAL },  /* IA32_BIOS_UPDT_TRIG */
    { 0x087, 0x087, R_PCONFIG, R_PCONFIG },
    { MSR_IA32_UCODE_REV, MSR_IA32_UCODE_REV, R_SPECIAL, R_SPECIAL },
    { 0x08c, 0x08f, R_GP, R_GP },       /* IA32_SGXLEPUBKEYHASH */
    { 0x098, 0x09b, R_GP, R_GP },       /* MSR_WBINVDP and so on */
    { MSR_IA32_SMBASE, MSR_IA32_SMBASE, R_GP, R_GP },
    { 0x0bc, 0x0bc, R_NATIVE, R_VE },   /* IA32_MISC_PACKAGE_CTLS */
    { 0x0bd, 0x0bd, R_SPECIAL, R_NATIVE }, /* IA32_XAPIC_DISABLE_STATUS */
    { 0x0c1, 0x0c8, R_PERFMON, R_PERFMON },
    { MSR_PLATFORM_INFO, MSR_PLATFORM_INFO, R_SPECIAL, R_REDUCE },
    { 0x0cf, 0x0cf, R_CORE_CAPABILITIES, R_GP },
    { MSR_IA32_UMWAIT_CONTROL, MSR_IA32_UMWAIT_CONTROL,
      R_WAITPKG, R_WAITPKG },
    { 0x0ed, 0x0f0, R_CORE_CAPABILITIES, R_CORE_CAPABILITIES },
    { MSR_MTRRcap, MSR_MTRRcap, R_MTRR, R_GP },
    { MSR_IA32_ARCH_CAPABILITIES, MSR_IA32_ARCH_CAPABILITIES,
      R_SPECIAL, R_NATIVE },
    { MSR_IA32_FLUSH_CMD, MSR_IA32_FLUSH_CMD, R_NATIVE, R_NATIVE },
    { MSR_IA32_TSX_CTRL, MSR_IA32_TSX_CTRL, R_TSX, R_TSX },
    { MSR_MISC_FEATURES_ENABLES, MSR_MISC_FEATURES_ENABLES,
      R_SPECIAL, R_SPECIAL },
    { MSR_IA32_SYSENTER_CS, MSR_IA32_SYSENTER_EIP, R_NATIVE, R_NATIVE },
    { MSR_MCG_CAP, MSR_MCG_CAP, R_MCA, R_GP },
    { MSR_MCG_STATUS, MSR_MCG_CTL, R_MCA, R_MCA },
    { 0x186, 0x18d, R_PERFMON, R_PERFMON },
    { 0x195, 0x195, R_GP, R_GP },       /* IA32_OVERCLOCKING_STATUS */
    { 0x198, 0x199, R_EST, R_EST },
    { 0x19a, 0x19c, R_ACPI, R_ACPI },
    { 0x19d, 0x19d, R_TM2, R_TM2 },
    { MSR_IA32_MISC_ENABLE, MSR_IA32_MISC_ENABLE, R_SPECIAL, R_SPECIAL },
    { 0x1a6, 0x1a7, R_PERFMON, R_PERFMON },
    { MSR_IA32_XFD, MSR_IA32_XFD_ERR, R_XFD, R_XFD },
    { 0x1cc, 0x1d4, R_FRED, R_FRED },
    { MSR_IA32_DEBUGCTL, MSR_IA32_DEBUGCTL, R_SPECIAL, R_SPECIAL },
    { 0x1f2, 0x1f3, R_MTRR, R_MTRR },   /* the SMRRs */
    { 0x1f6, 0x1f7, R_MTRR, R_MTRR },
    { 0x1f8, 0x1fa, R_DCA, R_DCA },
    { MSR_MTRRphysBase(0), MSR_MTRRphysMask(9), R_MTRR, R_MTRR },
    { MSR_MTRRfix64K_00000, MSR_MTRRfix64K_00000, R_MTRR, R_MTRR },
    { MSR_MTRRfix16K_80000, MSR_MTRRfix16K_A0000, R_MTRR, R_MTRR },
    { MSR_MTRRfix4K_C0000, MSR_MTRRfix4K_F8000, R_MTRR, R_MTRR },
    { 0x276, 0x276, R_GP, R_GP },       /* MSR_SLAM_ENABLE */
    { MSR_PAT, MSR_PAT, R_NATIVE, R_NATIVE },
    { 0x280, 0x29f, R_MCA, R_MCA },     /* IA32_MCi_CTL2 */
    { 0x2a0, 0x2a7, R_MTRR, R_MTRR },   /* the PRMRRs */
    { 0x2c0, 0x2c1, R_MTRR, R_MTRR },
    { MSR_MTRRdefType, MSR_MTRRdefType, R_MTRR, R_MTRR },
    { 0x309, 0x310, R_PERFMON, R_PERFMON },
    { 0x329, 0x329, R_GP, R_GP },       /* IA32_PERF_METRICS */
    { MSR_IA32_PERF_CAPABILITIES, MSR_IA32_PERF_CAPABILITIES,
      R_SPECIAL, R_PERFMON },
    { 0x38d, 0x392, R_PERFMON, R_PERFMON },
    { 0x3e0, 0x3e3, R_PERFMON, R_PERFMON },
    { 0x3f1, 0x3f2, R_PEBS, R_PEBS },
    { 0x3f4, 0x3f5, R_ARCH_PEBS, R_ARCH_PEBS },
    { 0x3f6, 0x3f7, R_PEBS, R_PEBS },
    { MSR_MC0_CTL, 0x473, R_MCA, R_MCA },
    /*
     * With support for L2 VMs, the module has the VMX capabilities that it
     * gives to them here, for TDs that look past CPUID.
     */
    { MSR_IA32_VMX_BASIC, MSR_IA32_VMX_BASIC, R_SPECIAL, R_GP },
    { 0x481, 0x484, R_REDUCE, R_GP },
    { MSR_IA32_VMX_MISC, MSR_IA32_VMX_MISC, R_SPECIAL, R_GP },
    { 0x486, 0x48b, R_REDUCE, R_GP },
    { MSR_IA32_VMX_EPT_VPID_CAP, MSR_IA32_VMX_EPT_VPID_CAP,
      R_SPECIAL, R_GP },
    { 0x48d, 0x490, R_REDUCE, R_GP },
    { MSR_IA32_VMX_VMFUNC, MSR_IA32_VMX_VMFUNC, R_SPECIAL, R_GP },
    { 0x492, 0x493, R_REDUCE, R_GP },
    { 0x4c1, 0x4c8, R_PERFMON, R_PERFMON },
    { MSR_MCG_EXT_CTL, MSR_MCG_EXT_CTL, R_MCA, R_MCA },
    { 0x500, 0x500, R_GP, R_GP },       /* IA32_SGX_SVN_STATUS */
    { 0x550, 0x550, R_GP, R_GP },       /* MSR_SEAM_SAI_MODE */
    { 0x560, 0x561, R_PT, R_PT },
    { 0x570, 0x572, R_PT, R_PT },
    { 0x580, 0x587, R_PT, R_PT },
    /*
     * IA32_DS_AREA is the processor's where CPUID.01H:EDX.DS is 1 (Table 15.1),
     * as it is without architectural PEBS, though Intel's table has it as an
     * MSR that no TD has.
     */
    { 0x600, 0x600, R_NATIVE, R_NATIVE },
    { MSR_IA32_U_CET, MSR_IA32_U_CET, R_CET, R_CET },
    { MSR_IA32_S_CET, MSR_IA32_S_CET, R_CET, R_CET },
    { MSR_IA32_PL0_SSP, MSR_IA32_PL0_SSP, R_PL0_SSP, R_PL0_SSP },
    { MSR_IA32_PL1_SSP, MSR_IA32_INT_SSP_TAB, R_CET, R_CET },
    { MSR_IA32_TSCDEADLINE, MSR_IA32_TSCDEADLINE,
      R_TSC_DEADLINE, R_TSC_DEADLINE },
    { MSR_IA32_PKRS, MSR_IA32_PKRS, R_PKS, R_PKS },
    /*
     * The local APIC, which is in x2APIC mode for good. The processor
     * virtualises the registers that are native here, and refuses to write
     * those that are read-only (Intel TDX Module Interrupt Virtualization
     * Architecture Specification 366830-002, Table 3.1).
     */
    { 0x800, 0x801, R_GP, R_GP },
    { 0x802, 0x802, R_SPECIAL, R_GP },  /* its ID */
    { 0x803, 0x803, R_VE, R_GP },       /* the version */
    { 0x804, 0x807, R_GP, R_GP },
    { 0x808, 0x808, R_NATIVE, R_NATIVE }, /* TPR */
    { 0x809, 0x809, R_SPECIAL, R_GP },
    { 0x80a, 0x80a, R_NATIVE, R_GP },   /* PPR */
    { 0x80b, 0x80b, R_SPECIAL, R_NATIVE }, /* EOI */
    { 0x80c, 0x80c, R_SPECIAL, R_GP },
    { 0x80d, 0x80d, R_VE, R_GP },       /* LDR */
    { 0x80e, 0x80e, R_SPECIAL, R_GP },
    { 0x80f, 0x80f, R_VE, R_VE },       /* SVR */
    { 0x810, 0x827, R_NATIVE, R_GP },   /* ISR, TMR, and IRR */
    { 0x828, 0x828, R_VE, R_VE },       /* ESR */
    { 0x829, 0x82e, R_GP, R_GP },
    { 0x82f, 0x82f, R_VE, R_VE },       /* the CMCI's LVT entry */
    { 0x830, 0x830, R_SPECIAL, R_SPECIAL }, /* ICR */
    { 0x831, 0x831, R_GP, R_GP },
    { 0x832, 0x838, R_VE, R_VE },       /* the LVT, the timer's count */
    { 0x839, 0x839, R_VE, R_GP },       /* what is left of it */
    { 0x83a, 0x83a, R_VE, R_VE },
    { 0x83b, 0x83d, R_GP, R_GP },
    { 0x83e, 0x83e, R_VE, R_VE },       /* the timer's divisor */
    { 0x83f, 0x83f, R_SPECIAL, R_SPECIAL }, /* the self IPI */
    { 0x840, 0x8ff, R_GP, R_GP },
    { 0x981, 0x984, R_TME, R_TME },
    { MSR_IA32_UINTR_RR, MSR_IA32_UINTR_TT, R_UINTR, R_UINTR },
    { 0x9fd, 0x9fd, R_GP, R_GP },       /* TSX_STORE_ADDRESS */
    { 0xc80, 0xc80, R_GP, R_REDUCE },   /* IA32_DEBUG_INTERFACE */
    { 0xc81, 0xc82, R_RDT_A, R_RDT_A },
    { 0xc8d, 0xc8f, R_RDT_M, R_RDT_M },
    { 0xc90, 0xd8f, R_RDT_A, R_RDT_A },
    { MSR_IA32_BNDCFGS, MSR_IA32_BNDCFGS, R_GP, R_GP },
    { 0xd93, 0xd93, R_GP, R_GP },       /* IA32_PASID */
    { MSR_IA32_XSS, MSR_IA32_XSS, R_NATIVE, R_NATIVE },
    { 0x1200, 0x12ff, R_LBR, R_LBR },
    { 0x14ce, 0x14cf, R_LBR, R_LBR },
    { 0x1500, 0x16ff, R_LBR, R_LBR },
    { 0x1b01, 0x1b01, R_NATIVE, R_NATIVE }, /* IA32_UARCH_MISC_CTL */
    { MSR_EFER, MSR_EFER, R_NATIVE, R_SPECIAL },
    { MSR_STAR, MSR_LSTAR, R_NATIVE, R_NATIVE },
    { MSR_CSTAR, MSR_CSTAR, R_VE, R_VE },
    { MSR_FMASK, MSR_FMASK, R_NATIVE, R_NATIVE },
    { MSR_FSBASE, MSR_TSC_AUX, R_NATIVE, R_NATIVE },
};

/* IA32_PMC_GPx_* and IA32_PMC_FXx_*, four MSRs for each counter. */
static MSRRule perfmon_msr(uint32_t msr)
{
    bool fixed = msr >= 0x1980;

    if (msr >= (fixed ? 0x199c : 0x1920)) {
        return R_REDUCE;
    }
    switch (msr & 3) {
    case 0:
        return R_PERFMON;
    case 1:
        return fixed ? R_REDUCE : R_PERFMON;
    case 2:
        return R_GP;
    default:
        return R_ARCH_PEBS;
    }
}

static MSRRule msr_rule(uint32_t msr, bool write)
{
    if (msr > 0x1fff && !(msr >= 0xc0000000 && msr <= 0xc0001fff)) {
        return R_VE;
    }
    for (int lo = 0, hi = ARRAY_SIZE(msr_table); lo < hi;) {
        int mid = (lo + hi) / 2;

        if (msr < msr_table[mid].first) {
            hi = mid;
        } else if (msr > msr_table[mid].last) {
            lo = mid + 1;
        } else {
            return write ? msr_table[mid].wr : msr_table[mid].rd;
        }
    }
    if (msr >= 0x1900 && msr <= 0x199f && !(msr >= 0x1928 && msr < 0x1980)) {
        return perfmon_msr(msr);
    }
    return R_REDUCE;
}

/* Whether the TD has what the native MSRs of the rule belong to. */
static bool msr_native(CPUX86State *env, MSRRule rule)
{
    switch (rule) {
    case R_PERFMON:
    case R_PEBS:
        return tdcs.attributes & TD_ATTR_PERFMON;
    case R_USER_MSR:
        return env->features[FEAT_7_1_EDX] & CPUID_7_1_EDX_USER_MSR;
    case R_WAITPKG:
        return env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_WAITPKG;
    case R_TSX:
        return env->features[FEAT_7_0_EBX] & CPUID_7_0_EBX_RTM;
    case R_XFD:
        return env->features[FEAT_XSAVE] & CPUID_XSAVE_XFD;
    case R_FRED:
        return env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_FRED;
    case R_CET:
        return tdcs.xfam & TD_XFAM_CET;
    case R_PL0_SSP:
        return (tdcs.xfam & TD_XFAM_CET) ||
               (env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_FRED);
    case R_PKS:
        return tdcs.attributes & TD_ATTR_PKS;
    case R_UINTR:
        return tdcs.xfam & TD_XFAM_UINTR;
    case R_PT:
        return tdcs.xfam & TD_XFAM_PT;
    case R_LBR:
        return tdcs.xfam & TD_XFAM_LBR;
    default:
        /* PEBS by CPUID leaf 23H, which this module lacks. */
        return false;
    }
}

static G_NORETURN void msr_ve(CPUX86State *env, int category, bool write,
                              uintptr_t ra)
{
    tdx_ve(env, category, write ? VMX_EXIT_WRMSR : VMX_EXIT_RDMSR, 0, 0, 0,
           ra);
}

/* False where the MSR is native; what only #GP(0) can be raises that. */
static bool msr_check(CPUX86State *env, MSRRule rule, bool write, uintptr_t ra)
{
    switch (rule) {
    case R_NATIVE:
        return false;
    case R_SPECIAL:
        return true;
    case R_VE:
        msr_ve(env, VE_NON_CONFIG_PARAVIRT, write, ra);
    case R_REDUCE:
        if (!(tdcs.td_ctls & TD_CTLS_REDUCE_VE)) {
            msr_ve(env, VE_CONFIG_PARAVIRT, write, ra);
        }
        break;
    case R_PARAVIRT ... R_PARAVIRT + PARAVIRT_NUM - 1:
        if (paravirt_feature(env, rule - R_PARAVIRT)) {
            msr_ve(env, VE_CONFIG_PARAVIRT, write, ra);
        }
        break;
    default:
        if (msr_native(env, rule)) {
            return false;
        }
        break;
    }
    raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
}

/* IA32_ARCH_CAPABILITIES (Table 17.1), without what the host allows. */
#define TD_ARCH_CAPABILITIES    0x20f16bULL
#define TD_ARCH_CAPABILITIES_CONFIG                                 \
    (MSR_ARCH_CAP_SSB_NO | 1ULL << 19 | MSR_ARCH_CAP_BHI_NO |       \
     MSR_ARCH_CAP_PBRSB_NO)

/* IA32_MISC_ENABLE (ABI, Table 2.3). */
#define MISC_ENABLE_FAST_STRINGS        (1ULL << 0)
#define MISC_ENABLE_TCC                 (1ULL << 3)
#define MISC_ENABLE_PERFMON             (1ULL << 7)
#define MISC_ENABLE_BTS_UNAVAILABLE     (1ULL << 11)
#define MISC_ENABLE_PEBS_UNAVAILABLE    (1ULL << 12)
#define MISC_ENABLE_EST                 (1ULL << 16)
#define MISC_ENABLE_LIMIT_CPUID         (1ULL << 22)
#define MISC_ENABLE_XTPR_DISABLE        (1ULL << 23)

#define DEBUGCTL_TR                     (1ULL << 6)
#define DEBUGCTL_BTS                    (1ULL << 7)
#define DEBUGCTL_UNCORE_PMI             (1ULL << 13)
#define DEBUGCTL_FREEZE_WHILE_SMM       (1ULL << 14)
#define DEBUGCTL_RTM                    (1ULL << 15)
#define DEBUGCTL_RESERVED               (~0xffffULL | 7 << 3)

/*
 * The features that every TD has are the processor's, too, whatever its model
 * is without them: the bits of its registers go by these.
 */
static void fixed_features(CPUX86State *env)
{
    static const struct {
        uint32_t leaf;
        uint32_t subleaf;
        FeatureWord words[4];
    } words[] = {
        { 0x1, 0, { FEATURE_WORDS, FEATURE_WORDS, FEAT_1_ECX, FEAT_1_EDX } },
        { 0x7, 0, { FEATURE_WORDS, FEAT_7_0_EBX, FEAT_7_0_ECX,
                    FEAT_7_0_EDX } },
        { 0x7, 2, { FEATURE_WORDS, FEATURE_WORDS, FEATURE_WORDS,
                    FEAT_7_2_EDX } },
        { 0xd, 1, { FEAT_XSAVE, FEATURE_WORDS, FEATURE_WORDS,
                    FEATURE_WORDS } },
        { 0x80000001, 0, { FEATURE_WORDS, FEATURE_WORDS, FEAT_8000_0001_ECX,
                           FEAT_8000_0001_EDX } },
        { 0x80000007, 0, { FEATURE_WORDS, FEATURE_WORDS, FEATURE_WORDS,
                           FEAT_8000_0007_EDX } },
    };

    for (int i = 0; i < ARRAY_SIZE(words); i++) {
        for (int j = 0; j < ARRAY_SIZE(cpuid_table); j++) {
            if (cpuid_table[j].leaf != words[i].leaf ||
                cpuid_table[j].first != words[i].subleaf) {
                continue;
            }
            for (int reg = 0; reg < 4; reg++) {
                if (words[i].words[reg] != FEATURE_WORDS) {
                    env->features[words[i].words[reg]] |=
                        cpuid_table[j].fixed[reg];
                }
            }
        }
    }
}

void tdx_virt_vcpu_init(CPUX86State *env)
{
    fixed_features(env);
    env->coco.misc_enable = MISC_ENABLE_FAST_STRINGS |
        (tdcs.attributes & TD_ATTR_PERFMON ? MISC_ENABLE_PERFMON
                                           : MISC_ENABLE_PEBS_UNAVAILABLE) |
        (env->features[FEAT_1_ECX] & CPUID_EXT_MONITOR
         ? MSR_IA32_MISC_ENABLE_MWAIT : 0);
    env->coco.smi_count = 0;
    env->coco.self_ipi = 0;
    memset(&env->coco.ve, 0, sizeof(env->coco.ve));
    env->coco.cpuid_ve[0] = env->coco.cpuid_ve[1] = false;
}

/* Whether RDMSR is done, with the value in VAL. */
bool x86_tdx_rdmsr(CPUX86State *env, uint32_t msr, uint64_t *val, uintptr_t ra)
{
    bool reduce = tdcs.td_ctls & TD_CTLS_REDUCE_VE;

    if (!msr_check(env, msr_rule(msr, false), false, ra)) {
        return false;
    }
    switch (msr) {
    case MSR_IA32_ARCH_CAPABILITIES:
        *val = TD_ARCH_CAPABILITIES |
               (env->features[FEAT_ARCH_CAPABILITIES] &
                TD_ARCH_CAPABILITIES_CONFIG) |
               (msr_native(env, R_TSX) ? MSR_ARCH_CAP_TSX_CTRL_MSR : 0);
        return true;
    case MSR_IA32_DEBUGCTL:
        *val = env->debugctl & ~DEBUGCTL_UNCORE_PMI;
        return true;
    case MSR_IA32_MISC_ENABLE:
        *val = env->coco.misc_enable;
        return true;
    case MSR_IA32_PERF_CAPABILITIES:
        *val = 0;
        return !(tdcs.attributes & TD_ATTR_PERFMON);
    case 0x0bd:
        *val = 1;       /* LEGACY_XAPIC_DISABLED */
        return true;
    case MSR_IA32_VMX_BASIC:
        *val = 7ULL << 54 |
               (uint64_t)!!(env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_FRED)
               << 58;
        return true;
    case MSR_IA32_VMX_MISC:
        *val = 7 << 5 | 1 << 14 | 4 << 16 | 1 << 29 | 1 << 30;
        return true;
    case MSR_IA32_VMX_EPT_VPID_CAP:
        *val = 1 | 1 << 16 | 1 << 17 | 1 << 22 |
               (tdcs.xfam & TD_XFAM_CET ? 1 << 23 : 0);
        return true;
    case MSR_IA32_VMX_VMFUNC:
        *val = 0;
        return true;
    case MSR_APIC_START + 0x02:
        if (tdcs.td_ctls & (TD_CTLS_ENUM_TOPOLOGY | TD_CTLS_REDUCE_VE)) {
            *val = env_archcpu(env)->apic_id;
            return true;
        }
        msr_ve(env, VE_CONFIG_PARAVIRT, false, ra);
    case MSR_APIC_START + 0x09:
    case MSR_APIC_START + 0x0b:
    case MSR_APIC_START + 0x0c:
    case MSR_APIC_START + 0x0e:
        /* The virtual-APIC page, where no register is that holds a value. */
        *val = 0;
        return true;
    case MSR_APIC_START + 0x3f:
        *val = env->coco.self_ipi;
        return true;
    case MSR_APIC_START + 0x30:
        /* KVM configures no IPI virtualisation. */
        msr_ve(env, VE_CONFIG_PARAVIRT, false, ra);
    default:
        break;
    }
    if (!reduce) {
        msr_ve(env, VE_CONFIG_PARAVIRT, false, ra);
    }
    switch (msr) {
    case 0x034:
        *val = env->coco.smi_count;
        break;
    case MSR_IA32_FEATURE_CONTROL:
    case 0x04e:
        *val = 1;       /* locked */
        break;
    case MSR_IA32_UCODE_REV:
        *val = 0xffffffff;
        break;
    default:
        *val = 0;
        break;
    }
    return true;
}

static void write_misc_enable(CPUX86State *env, uint64_t val, uintptr_t ra)
{
    const uint64_t rw = MISC_ENABLE_FAST_STRINGS | MISC_ENABLE_TCC |
                        MISC_ENABLE_EST | MISC_ENABLE_XTPR_DISABLE;
    const uint64_t ignored = MISC_ENABLE_PERFMON |
                             MISC_ENABLE_BTS_UNAVAILABLE |
                             MISC_ENABLE_PEBS_UNAVAILABLE;
    uint64_t old = env->coco.misc_enable;

    if ((val & ~(rw | ignored | MSR_IA32_MISC_ENABLE_MWAIT |
                 MISC_ENABLE_LIMIT_CPUID)) ||
        ((val & MISC_ENABLE_EST) && !paravirt_feature(env, PARAVIRT_EST)) ||
        ((val & MISC_ENABLE_XTPR_DISABLE) &&
         !(env->features[FEAT_1_ECX] & (1U << 14)))) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
    if (((val ^ old) & MSR_IA32_MISC_ENABLE_MWAIT) ||
        (val & MISC_ENABLE_LIMIT_CPUID)) {
        msr_ve(env, VE_UNSUPPORTED_FEATURE, true, ra);
    }
    env->coco.misc_enable = (old & ~rw) | (val & rw);
}

/*
 * The self IPI: a vector below 16 is an APIC-write exit, which follows the
 * instruction (Intel SDM 325462-093 Vol. 3C, 32.1.5).
 */
static bool write_self_ipi(CPUX86State *env, uint64_t val, uintptr_t ra)
{
    if (val >> 8) {
        return false;
    }
    env->coco.self_ipi = val;
    if (val < 16) {
        uint64_t data[INSN_START_WORDS];
        CPUState *cs = env_cpu(env);

        cpu_unwind_state_data(cs, ra, data);
        cpu_restore_state(cs, ra);
        env->eip += data[2] & X86_PMU_INSN_LEN;
        tdx_ve(env, VE_NON_CONFIG_PARAVIRT, VMX_EXIT_APIC_WRITE, 0x3f0, 0, 0,
               0);
    }
    return false;
}

/* Whether WRMSR is done; what the processor takes instead goes to VAL. */
bool x86_tdx_wrmsr(CPUX86State *env, uint32_t msr, uint64_t *val, uintptr_t ra)
{
    if (!msr_check(env, msr_rule(msr, true), true, ra)) {
        return false;
    }
    switch (msr) {
    case MSR_EFER: {
        uint64_t change = (*val ^ env->efer) & ~(uint64_t)MSR_EFER_LMA;

        if (change & ~(uint64_t)MSR_EFER_SCE) {
            msr_ve(env, VE_UNSUPPORTED_FEATURE, true, ra);
        }
        *val = env->efer ^ change;
        return !change;
    }
    case MSR_IA32_DEBUGCTL:
        if ((*val & (DEBUGCTL_RESERVED | DEBUGCTL_FREEZE_WHILE_SMM)) ||
            ((*val & DEBUGCTL_RTM) && !msr_native(env, R_TSX))) {
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        }
        if ((*val & (DEBUGCTL_TR | DEBUGCTL_BTS)) == DEBUGCTL_TR) {
            msr_ve(env, VE_UNSUPPORTED_FEATURE, true, ra);
        }
        /* The CPU ignores the LBRs' bit, and the module the uncore PMI's. */
        *val &= ~(DEBUGCTL_UNCORE_PMI | DEBUGCTL_LBR);
        return false;
    case MSR_APIC_START + 0x30:
        msr_ve(env, VE_CONFIG_PARAVIRT, true, ra);
    case MSR_APIC_START + 0x3f:
        return write_self_ipi(env, *val, ra);
    default:
        break;
    }
    if (!(tdcs.td_ctls & TD_CTLS_REDUCE_VE)) {
        msr_ve(env, VE_CONFIG_PARAVIRT, true, ra);
    }
    switch (msr) {
    case 0x034:
        env->coco.smi_count = *val;
        break;
    case MSR_IA32_MISC_ENABLE:
        write_misc_enable(env, *val, ra);
        break;
    case MSR_MISC_FEATURES_ENABLES:
        if (*val) {
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        }
        break;
    default:
        /* Microcode updates are for the host. */
        break;
    }
    return true;
}

/* The linear address of an INS's or OUTS's operand, by SVM's EXITINFO1. */
static uint64_t string_io_gla(CPUX86State *env, uint64_t param)
{
    bool in = param & SVM_IOIO_TYPE_MASK;
    int seg = in ? R_ES : param >> SVM_IOIO_SEG_SHIFT & 7;
    uint64_t offset = env->regs[in ? R_EDI : R_ESI];
    bool long_mode = env->hflags & HF_CS64_MASK;

    if (param >> SVM_IOIO_ASIZE_SHIFT & 1) {
        offset = (uint16_t)offset;
    } else if (param >> SVM_IOIO_ASIZE_SHIFT & 2) {
        offset = (uint32_t)offset;
    }
    if (!long_mode || seg == R_FS || seg == R_GS) {
        offset += env->segs[seg].base;
    }
    return long_mode ? offset : (uint32_t)offset;
}

/*
 * The instruction information of an INS or OUTS: its address size, and an
 * OUTS's segment (Intel SDM 325462-093 Vol. 3C, 30.2.5).
 */
static uint32_t string_io_info(uint64_t param)
{
    uint32_t info = (param >> SVM_IOIO_ASIZE_SHIFT & 7) >> 1 << 7;

    if (!(param & SVM_IOIO_TYPE_MASK)) {
        info |= (param >> SVM_IOIO_SEG_SHIFT & 7) << 15;
    }
    return info;
}

/*
 * The instructions and events that VMX takes from the TD, by the exit codes
 * that TCG's checks use, and the VM exits they are to the module.
 */
void x86_tdx_check_intercept(CPUX86State *env, uint32_t type, uint64_t param,
                             uintptr_t ra)
{
    int category = VE_NON_CONFIG_PARAVIRT;
    uint64_t qual = 0, gla = 0;
    uint32_t reason, info = 0;

    switch (type) {
    case SVM_EXIT_CPUID: {
        uint32_t r[4];

        category = env->coco.cpuid_ve[!!(env->hflags & HF_CPL_MASK)]
                   ? VE_CONFIG_PARAVIRT
                   : tdx_cpuid(env, env->regs[R_EAX], env->regs[R_ECX], r);
        if (!category) {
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
        if (param & SVM_IOIO_STR_MASK) {
            gla = string_io_gla(env, param);
            info = string_io_info(param);
        }
        reason = VMX_EXIT_IO;
        break;
    }
    default:
        return;
    }
    tdx_ve_info(env, category, reason, qual, gla, 0, info, ra);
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

/*
 * The module lets the host know of a task switch, which cannot get past one
 * (11.28.2): KVM has no handler for it, and Nephrite stops the VM.
 */
G_NORETURN void x86_tdx_task_switch(CPUX86State *env, uintptr_t ra)
{
    x86_coco_fatal(env, ra, "TDX: the TD made a task switch, which TDs "
                   "cannot");
}

/* VMCALL. */
G_NORETURN void x86_tdx_vmcall(CPUX86State *env, uintptr_t ra)
{
    tdx_ve(env, VE_NON_CONFIG_PARAVIRT, VMX_EXIT_VMCALL, 0, 0, 0, ra);
}

/*
 * The general-purpose register that the MOV to a control register at EIP
 * takes its value from, for the exit qualification, which the translator does
 * not keep: [prefixes] 0F 22 /r.
 */
static unsigned int mov_cr_gpr(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    vaddr pc = env->segs[R_CS].base + env->eip;
    uint8_t byte, rex = 0;

    for (int i = 0; i < 13; i++) {
        if (cpu_memory_rw_debug(cs, pc + i, &byte, 1, false)) {
            break;
        }
        if (byte == 0x0f) {
            if (cpu_memory_rw_debug(cs, pc + i + 2, &byte, 1, false)) {
                break;
            }
            return (byte & 7) | (rex & 1) << 3;
        }
        rex = (env->hflags & HF_CS64_MASK) && (byte & 0xf0) == 0x40 ? byte : 0;
    }
    return 0;
}

/*
 * MOV to CR0 and CR4 (11.9), of a value that the architecture allows: the
 * bits that the module holds on to.
 */
void x86_tdx_check_cr(CPUX86State *env, int reg, uint64_t val, uintptr_t ra)
{
    int category = 0;

    switch (reg) {
    case 0:
        if (!(val & CR0_PE_MASK) || !(val & CR0_NE_MASK) ||
            (val & (CR0_CD_MASK | CR0_NW_MASK))) {
            category = VE_UNSUPPORTED_FEATURE;
        }
        break;
    case 4:
        if (((val & CR4_PKE_MASK) && !(tdcs.xfam & TD_XFAM_PKRU)) ||
            ((val & CR4_CET_MASK) && !(tdcs.xfam & TD_XFAM_CET)) ||
            ((val & CR4_UINTR_MASK) && !(tdcs.xfam & TD_XFAM_UINTR)) ||
            ((val & CR4_PKS_MASK) && !(tdcs.attributes & TD_ATTR_PKS))) {
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        }
        if (val & (CR4_VMXE_MASK | CR4_SMXE_MASK)) {
            category = VE_UNSUPPORTED_FEATURE;
        } else if (!((val ^ env->cr[4]) & CR4_MCE_MASK)) {
            break;
        } else if (!(tdcs.td_ctls & TD_CTLS_REDUCE_VE)) {
            category = VE_CONFIG_PARAVIRT;
        } else if ((val & CR4_MCE_MASK) && !mce_feature(env)) {
            /* The TD may clear it, but not set it again. */
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        }
        break;
    default:
        return;
    }
    if (category) {
        /* Intel SDM 325462-093 Vol. 3C, Table 30-3. */
        cpu_restore_state(env_cpu(env), ra);
        tdx_ve(env, category, VMX_EXIT_CR_ACCESS, reg | mov_cr_gpr(env) << 8,
               0, 0, ra);
    }
}
