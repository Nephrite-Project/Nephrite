/*
 * What RDMSR and WRMSR do in a TD, by "TDX Module ABI Definitions" of
 * November 2026, msr_virtualization.csv, and for the local APIC, by Table 3.1
 * of the Intel TDX Module Interrupt Virtualization Architecture Specification
 * 366830-002, before and after the TD has the module reduce its #VEs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

enum {
    NATIVE,             /* no exception */
    VE,                 /* #VE(NON_CONFIG_PARAVIRT) */
    CVE,                /* #VE(CONFIG_PARAVIRT) */
    GP,
    SKIP,
};

static const struct {
    uint32_t msr;
    uint8_t rd, wr, reduced_rd, reduced_wr;
    uint64_t val;       /* to write */
} msrs[] = {
    { 0x1b, VE, VE, VE, VE },                   /* IA32_APIC_BASE */
    { 0x10, NATIVE, VE, NATIVE, VE },           /* the TSC */
    { 0x17, VE, CVE, VE, GP },
    { 0x1c, GP, GP, GP, GP },                   /* IA32_USER_MSR_CTL */
    { 0x33, CVE, CVE, GP, GP },
    { 0x3a, CVE, CVE, NATIVE, GP },             /* IA32_FEATURE_CONTROL */
    { 0x3b, CVE, CVE, GP, GP },                 /* IA32_TSC_ADJUST */
    { 0x48, NATIVE, NATIVE, NATIVE, NATIVE },
    { 0x79, CVE, CVE, GP, NATIVE },
    { 0x8b, CVE, CVE, NATIVE, NATIVE },         /* IA32_BIOS_SIGN_ID */
    { 0x8c, GP, GP, GP, GP },
    { 0xc1, GP, GP, GP, GP },                   /* IA32_PMC0 */
    { 0xce, CVE, CVE, NATIVE, GP },             /* MSR_PLATFORM_INFO */
    { 0xcf, CVE, GP, GP, GP },
    { 0xe7, CVE, CVE, GP, GP },
    { 0xfe, CVE, GP, GP, GP },                  /* IA32_MTRRCAP */
    { 0x10a, NATIVE, GP, NATIVE, GP },
    { 0x122, GP, GP, GP, GP },                  /* IA32_TSX_CTRL */
    { 0x140, CVE, CVE, NATIVE, NATIVE },
    { 0x174, NATIVE, NATIVE, NATIVE, NATIVE },
    { 0x179, CVE, GP, GP, GP },                 /* IA32_MCG_CAP */
    { 0x17a, CVE, CVE, GP, GP },
    { 0x186, GP, GP, GP, GP },
    { 0x1a0, NATIVE, CVE, NATIVE, SKIP },       /* IA32_MISC_ENABLE */
    { 0x1d9, NATIVE, NATIVE, NATIVE, NATIVE },
    { 0x200, CVE, CVE, GP, GP },                /* the MTRRs */
    { 0x250, CVE, CVE, GP, GP },
    { 0x277, NATIVE, SKIP, NATIVE, SKIP },
    { 0x280, CVE, CVE, GP, GP },
    { 0x2ff, CVE, CVE, GP, GP },
    { 0x345, NATIVE, GP, NATIVE, GP },          /* IA32_PERF_CAPABILITIES */
    { 0x38f, GP, GP, GP, GP },
    { 0x400, CVE, CVE, GP, GP },
    { 0x481, CVE, GP, GP, GP },
    { 0x560, GP, GP, GP, GP },
    /* IA32_DS_AREA, by Table 15.1 of 348549-009: CPUID.01H:EDX.DS is 1. */
    { 0x600, NATIVE, NATIVE, NATIVE, NATIVE },
    { 0x770, CVE, CVE, GP, GP },
    { 0x7ff, CVE, CVE, GP, GP },                /* in no table */
    /* The local APIC: IA32_X2APIC_*. */
    { 0x800, GP, GP, GP, GP },
    { 0x802, CVE, GP, NATIVE, GP },             /* its ID */
    { 0x803, VE, GP, VE, GP },
    { 0x808, NATIVE, NATIVE, NATIVE, NATIVE },  /* TPR */
    { 0x80a, NATIVE, GP, NATIVE, GP },          /* PPR */
    { 0x80b, NATIVE, NATIVE, NATIVE, NATIVE },  /* EOI */
    { 0x80d, VE, GP, VE, GP },                  /* LDR */
    { 0x80e, NATIVE, GP, NATIVE, GP },
    { 0x80f, VE, VE, VE, VE },                  /* SVR */
    { 0x810, NATIVE, GP, NATIVE, GP },          /* ISR */
    { 0x81f, NATIVE, GP, NATIVE, GP },
    { 0x827, NATIVE, GP, NATIVE, GP },
    { 0x828, VE, VE, VE, VE },                  /* ESR */
    { 0x829, GP, GP, GP, GP },
    { 0x82f, VE, VE, VE, VE },
    { 0x830, CVE, CVE, CVE, CVE },              /* ICR */
    { 0x831, GP, GP, GP, GP },
    { 0x832, VE, VE, VE, VE },                  /* the timer's LVT entry */
    { 0x838, VE, VE, VE, VE },
    { 0x839, VE, GP, VE, GP },                  /* the current count */
    { 0x83b, GP, GP, GP, GP },
    { 0x83e, VE, VE, VE, VE },
    { 0x83f, NATIVE, SKIP, NATIVE, SKIP },      /* self IPI */
    { 0x840, GP, GP, GP, GP },
    { 0x8ff, GP, GP, GP, GP },
    { 0x981, GP, GP, GP, GP },
    { 0xc81, GP, GP, GP, GP },
    { 0xd90, GP, GP, GP, GP },
    { 0xd93, GP, GP, GP, GP },                  /* IA32_PASID */
    { 0xda0, NATIVE, NATIVE, NATIVE, NATIVE },  /* IA32_XSS */
    { 0x2000, VE, VE, VE, VE },                 /* in no range */
    { 0x4b564d00, VE, VE, VE, VE },             /* KVM's */
    { 0xc0000080, NATIVE, NATIVE, NATIVE, NATIVE, 0xd01 },      /* EFER */
    { 0xc0000082, NATIVE, NATIVE, NATIVE, NATIVE },
    { 0xc0000083, VE, VE, VE, VE },             /* CSTAR */
    { 0xc0000100, NATIVE, NATIVE, NATIVE, NATIVE },
    { 0xc0000103, NATIVE, NATIVE, NATIVE, NATIVE },
    { 0xc0000104, CVE, CVE, GP, GP },
    { 0xc0002000, VE, VE, VE, VE },
};

static void expect(uint32_t msr, bool write, int want)
{
    uint32_t reason = write ? EXIT_WRMSR : EXIT_RDMSR;
    static const int vectors[] = { -1, VEC_VE, VEC_VE, VEC_GP };
    static const int categories[] = {
        [VE] = VE_NON_CONFIG_PARAVIRT, [CVE] = VE_CONFIG_PARAVIRT,
    };

    if (trap.vector != vectors[want]) {
        ml_printf("MSR %x, %s: ", msr, write ? "written" : "read");
        check("vector", trap.vector, vectors[want]);
    } else if (want == VE || want == CVE) {
        uint64_t info = (uint64_t)categories[want] << 32 | reason;

        if (trap.ve.rcx != info) {
            ml_printf("MSR %x: ", msr);
        }
        check("exit reason and category", trap.ve.rcx, info);
        check("instruction length", (uint32_t)trap.ve.r10, 2);
    } else {
        check("vector", 0, 0);
    }
}

static void all(bool reduced)
{
    uint64_t val;

    for (size_t i = 0; i < sizeof(msrs) / sizeof(msrs[0]); i++) {
        int rd = reduced ? msrs[i].reduced_rd : msrs[i].rd;
        int wr = reduced ? msrs[i].reduced_wr : msrs[i].wr;

        rdmsr(msrs[i].msr, &val);
        expect(msrs[i].msr, false, rd);
        if (wr != SKIP) {
            wrmsr(msrs[i].msr, msrs[i].val);
            expect(msrs[i].msr, true, wr);
        }
    }
}

int main(void)
{
    uint64_t val;

    all(false);

    /* EFER: no bit but SCE can change, LMA is ignored. */
    check("EFER, SCE cleared", wrmsr(0xc0000080, 0x900), -1);
    rdmsr(0xc0000080, &val);
    check("EFER without SCE", val, 0xd00);
    wrmsr(0xc0000080, 0xd01);
    wrmsr(0xc0000080, 0x501);
    check_ve("EFER, NXE cleared", EXIT_WRMSR, VE_UNSUPPORTED_FEATURE);
    wrmsr(0xc0000080, 0xc01);
    check_ve("EFER, LME cleared", EXIT_WRMSR, VE_UNSUPPORTED_FEATURE);
    wrmsr(0xc0000080, 0xd03);
    check_ve("EFER, a reserved bit", EXIT_WRMSR, VE_UNSUPPORTED_FEATURE);

    /* IA32_DEBUGCTL (348549-009, 15.1.2). */
    check("DEBUGCTL, a reserved bit", wrmsr(0x1d9, 1 << 3), VEC_GP);
    check("DEBUGCTL, FREEZE_WHILE_SMM", wrmsr(0x1d9, 1 << 14), VEC_GP);
    wrmsr(0x1d9, 1 << 6);
    check_ve("DEBUGCTL, BTM", EXIT_WRMSR, VE_UNSUPPORTED_FEATURE);
    check("DEBUGCTL, uncore PMI", wrmsr(0x1d9, 1 << 13), -1);
    rdmsr(0x1d9, &val);
    check("DEBUGCTL's uncore PMI", val, 0);

    /* What CPUID.(EAX=07H,ECX=2):EDX has for every TD. */
    check("SPEC_CTRL", wrmsr(0x48, 0x4ff), -1);
    rdmsr(0x48, &val);
    check("SPEC_CTRL", val, 0x4ff);
    wrmsr(0x48, 0);

    /* IA32_ARCH_CAPABILITIES (348549-009, Table 17.1). */
    rdmsr(0x10a, &val);
    check("ARCH_CAPABILITIES, fixed bits", val & 0xffffffff7fe6ff6f, 0x20f16b);
    rdmsr(0x345, &val);
    check("PERF_CAPABILITIES", val, 0);

    /* The self IPI with a vector that no interrupt has. */
    wrmsr(0x83f, 15);
    check_ve("self IPI of vector 15", EXIT_APIC_WRITE, VE_NON_CONFIG_PARAVIRT);
    check("self IPI's offset", trap.ve.rdx & 0xfff, 0x3f0);
    check("TPR's reserved bits", wrmsr(0x808, 0x100), VEC_GP);

    check("less #VE", vm_wr(MD_TD_CTLS, TD_CTLS_REDUCE_VE, TD_CTLS_REDUCE_VE),
          0);
    all(true);

    rdmsr(0x3a, &val);
    check("FEATURE_CONTROL", val, 1);
    rdmsr(0x8b, &val);
    check("BIOS_SIGN_ID", val, 0xffffffff);
    rdmsr(0x802, &val);
    check("x2APIC ID", val, 0);

    /* IA32_MISC_ENABLE's shadow (348551-009, Table 2.3). */
    rdmsr(0x1a0, &val);
    check("MISC_ENABLE, EST", val >> 16 & 1, 0);
    check("MISC_ENABLE, fast strings", wrmsr(0x1a0, val ^ 1), -1);
    check("MISC_ENABLE", (rdmsr(0x1a0, &val), val & 1), 0);
    wrmsr(0x1a0, val | 1);
    check("MISC_ENABLE, EST set", wrmsr(0x1a0, val | 1 << 16), VEC_GP);
    wrmsr(0x1a0, val | 1 << 22);
    check_ve("MISC_ENABLE, CPUID limit", EXIT_WRMSR, VE_UNSUPPORTED_FEATURE);
    check("MISC_ENABLE, XD disable", wrmsr(0x1a0, val | 1ULL << 34), VEC_GP);
    check("MISC_ENABLE, reserved", wrmsr(0x1a0, val | 2), VEC_GP);

    /* Features that the TD's #VE handler is to have after all. */
    check("MTRRs back", vm_wr(MD_FEATURE_PARAVIRT, 1 << 4, 1 << 4), 0);
    rdmsr(0xfe, &val);
    check_ve("MTRRCAP", EXIT_RDMSR, VE_CONFIG_PARAVIRT);
    check("MCG_CAP", rdmsr(0x179, &val), VEC_GP);
    return 0;
}
