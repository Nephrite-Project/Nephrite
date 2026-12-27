/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A SEV-SNP guest that starts an AP from a VMSA of its own (SEV-ES
 * Guest-Hypervisor Communication Block Standardization, 56421 rev. 2.04,
 * 4.1.9), and what the AP finds of it (AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.46, Table B-4). VMSA_BREAK, where it is defined,
 * spoils the VMSA in a way that VMRUN refuses (15.5.1).
 */
#include "sev-lib.h"

#define MIB2                (2ULL << 20)

#define MSR_LBR_FROM        0x1db
#define MSR_FS_BASE         0xc0000100
#define MSR_PL0_SSP         0x6a4

#define FLAG_CF             (1 << 0)
#define FLAG_ZF             (1 << 6)
#define FLAG_DF             (1 << 10)
#define FLAGS               (FLAG_CF | FLAG_ZF | FLAG_DF)

#define STATUS_DEBUG_SWAP   (1 << 7)

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint8_t ap_stack[4096] __attribute__((aligned(16)));
/* volatile, as the AP sets it */
static volatile uint32_t ap_ran;
/* volatile, as the AP waits for it */
static volatile uint32_t ap_halt;

/* What the AP starts with, and what it reads then. */
uint64_t ap_flags;
uint8_t ap_fxsave[512] __attribute__((aligned(16)));
static bool shstk;
static uint64_t ap_cs, ap_fs_base, ap_pl0_ssp, ap_lbr_from, ap_dr0;

static void __attribute__((used)) ap_main(void)
{
    asm volatile("movq %%cs, %0" : "=r"(ap_cs));
    ap_fs_base = sev_rdmsr(MSR_FS_BASE);
    if (shstk) {
        ap_pl0_ssp = sev_rdmsr(MSR_PL0_SSP);
    }
    ap_lbr_from = sev_rdmsr(MSR_LBR_FROM);
    asm volatile("movq %%dr0, %0" : "=r"(ap_dr0));
    ap_ran = 1;
    while (!ap_halt) {
        asm volatile("pause");
    }
    for (;;) {
        asm volatile("hlt");
    }
}

static void __attribute__((naked)) ap_entry(void)
{
    asm volatile("pushfq\n\t"
                 "popq ap_flags\n\t"
                 "cld\n\t"
                 "fxsave64 ap_fxsave\n\t"
                 "call ap_main");
}

/* RMPADJUST of the VMSA, until it returns WANT, or has not for long. */
static uint32_t adjust_until(uint32_t perm, uint32_t want)
{
    uint32_t ret = -1;

    for (int i = 0; i < 1000000 && ret != want; i++) {
        ret = sev_rmpadjust((uintptr_t)vmsa, 1, perm);
    }
    return ret;
}

/*
 * Whether the vCPU has left the VMSA it ran from as soon as the hypervisor has
 * said that it took it away (4.1.9), or gave it another, time and again.
 */
static bool stops_at_once(void)
{
    static uint64_t vmsas[2][512] __attribute__((aligned(4096)));
    bool ok = true;

    ap_halt = 0;
    for (int i = 0; i < 4000 && ok; i++) {
        uint64_t *old = vmsas[i & 1], *new = vmsas[~i & 1];

        if (!i) {
            sev_vmsa_init(old, ap_entry, ap_stack + sizeof(ap_stack));
            ap_ran = 0;
            ok = !sev_rmpadjust((uintptr_t)old, 1, RMP_VMSA) &&
                 !sev_ap_create(old, 1, 0) && sev_wait(&ap_ran, 1);
        }
        sev_vmsa_init(new, ap_entry, ap_stack + sizeof(ap_stack));
        ok = ok && !sev_rmpadjust((uintptr_t)new, 1, RMP_VMSA);
        if (i & 2) {
            ok = ok && !sev_ap_destroy(1, 0) &&
                 !sev_rmpadjust((uintptr_t)old, 1, 0);
        }
        ap_ran = 0;
        ok = ok && !sev_ap_create(new, 1, 0);
        if (!(i & 2)) {
            ok = ok && !sev_rmpadjust((uintptr_t)old, 1, 0);
        }
        ok = ok && sev_wait(&ap_ran, 1);
    }
    return ok;
}

int main(void)
{
    /* volatile, to be read as the AP wrote it */
    const volatile uint64_t *fx = (const volatile uint64_t *)ap_fxsave;
    bool debug_swap;

    sev_init();
    shstk = sev_cpuid(7, 2) & 1 << 7;
    debug_swap = sev_rdmsr(MSR_SEV_STATUS) & STATUS_DEBUG_SWAP;
    sev_vmsa_init(vmsa, ap_entry, ap_stack + sizeof(ap_stack));
    vmsa[VMSA_RFLAGS] |= FLAGS;
    /* The CPL is the VMSA's own, 0, not that of SS, which says 3. */
    sev_vmsa_segment(vmsa, VMSA_SS, 16, 0xcf3);
    vmsa[VMSA_FS + 1] = 0x1200000000005000;
    vmsa[VMSA_PL0_SSP] = 0x7008;
    vmsa[VMSA_BR_FROM] = 0x8888;
    vmsa[VMSA_DR0] = 0x9999;
    /* ST(0) and ST(1) are physical registers 6 and 7, the only valid ones. */
    vmsa[VMSA_MXCSR] = 0x1f80 | 0x0fffULL << 32 | 0x3000ULL << 48;
    vmsa[VMSA_X87] = 0xc000000000000000;
    vmsa[VMSA_X87 + 1] = 0x4000 | 0x1111ULL << 16;
    vmsa[VMSA_X87 + 2] = 0x3fff8000;
    vmsa[VMSA_XMM + 2] = 0x5555666677778888;
#ifdef VMSA_BREAK
    VMSA_BREAK;
#endif

    /* RMPADJUST makes the page a VMSA, for VMPL1 without permissions. */
    sev_check("RMPADJUST", sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);
    sev_check("creating the AP", sev_ap_create(vmsa, 1, 0), 0);
    sev_check("the AP", sev_wait(&ap_ran, 1), true);
    sev_check("its flags", ap_flags, FLAGS | 2);
    sev_check("its CPL", ap_cs & 3, 0);
    sev_check("its FS base", ap_fs_base, 0x5000);
    sev_check("its PL0_SSP", ap_pl0_ssp, shstk ? 0x7008 : 0);
    sev_check("its last branch", ap_lbr_from, 0x8888);
    sev_check("its DR0", ap_dr0, debug_swap ? 0x9999 : 0);
    sev_check("its x87 status and control", (uint32_t)fx[0], 0x3000037f);
    sev_check("its x87 tags", fx[0] >> 32 & 0xff, 0xc0);
    sev_check("its ST(0)", fx[4], 0xc000000000000000);
    sev_check("its ST(0)'s exponent", (uint16_t)fx[5], 0x4000);
    sev_check("its ST(1)", fx[6], 0x8000000000001111);
    sev_check("its XMM1", fx[22], 0x5555666677778888);

    /* It is in use while the AP runs, but not while that is in HLT (15.36.12). */
    sev_check("RMPADJUST while the AP runs", adjust_until(RMP_VMSA, 3), 3);
    ap_halt = 1;
    sev_check("RMPADJUST once it halts", adjust_until(0, 0), 0);
    sev_check("RMPADJUST once it is stopped", stops_at_once(), true);

    /*
     * KVM takes no VMSA that a 2 MiB page starts with, for AMD's erratum
     * 1467 (56683 rev. 1.08, 57095 rev. 1.05).
     */
    sev_check("taking 2 MiB's first page", sev_page_state(MIB2, false, true),
              0);
    sev_check("validating it", sev_pvalidate(MIB2, false, true), 0);
    sev_check("a VMSA there", sev_rmpadjust(MIB2, 1, RMP_VMSA), 0);
    sev_vmsa_init((uint64_t *)MIB2, ap_entry, ap_stack);
    sev_check("creating the AP from it", sev_ap_create((uint64_t *)MIB2, 1, 0),
              2);
    return sev_errors != 0;
}
