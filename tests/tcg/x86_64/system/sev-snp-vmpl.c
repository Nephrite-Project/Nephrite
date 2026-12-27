/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A vCPU at two VMPLs, as an SVSM and the guest that calls it are (58019 rev.
 * 1.01, Chapter 5): VMPL0 makes a VMSA for VMPL1, and each asks the hypervisor
 * for the other (SEV-ES Guest-Hypervisor Communication Block Standardization,
 * 56421 rev. 2.04, 4.1.9 and 4.1.14). VMPL_BREAK: 1 for a VMSA that VMPL0 has
 * marked as not to be run, 2 for an access that VMPL1 has no permission for.
 */
#include "sev-lib.h"

#define EXIT_AP_CREATION    0x80000013
#define AP_DESTROY          2
#define EXIT_RUN_VMPL       0x80000018
#define EXIT_FEATURES       0x8000fffd

#define GHCB_MSR_SEV_INFO   0x001
#define GHCB_MSR_REG_GPA    0x012
#define GHCB_MSR_RUN_VMPL   0x016
#define GHCB_MSR_RAN_VMPL   0x017
#define GHCB_MSR_UNREG      0x018

#define FT_APIC_IDS         (1 << 4)
#define FT_MULTI_VMPL       (1 << 5)
#define FT_UNREGISTER       (1 << 8)

#define MALFORMED           2
#define BAD_INPUT           5
#define BAD_EVENT           6

#define RMP_FAIL_PERMISSION 2

/* What VMPL1 calls VMPL0 with, and what it gets. */
#define CALL                0x1122334455667788ULL
#define ANSWER              0x99aabbccULL

#define GDT_PAGE            0xfffff000ULL
#define CPUID_RMPQUERY      (1 << 6)

#define STATUS_REG_PROT     (1 << 16)
#define STATUS_SAVIC        (1 << 18)
#define FEAT_SAVIC          (1 << 16)
#define MSR_SAVIC           0xc0010138
#define MSR_X2APIC_ID       0x802
#define VMSA_NONCE          (0x300 / 8)
/* The secrets page's VMSA_TWEAK_BITMAP (56860 rev. 1.60, Table 77). */
#define TWEAK_BITMAP        ((const uint64_t *)(SEV_SECRETS + 0x100))

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static bool reg_prot, savic;
/* VMPL0's Secure AVIC backing page, where it has one. */
static uint32_t apic[1024] __attribute__((aligned(4096)));
static uint64_t ap_vmsa[512] __attribute__((aligned(4096)));
static uint8_t secret[4096] __attribute__((aligned(4096)));
static uint8_t stack[8192] __attribute__((aligned(16)));
static uint8_t ap_stack[4096] __attribute__((aligned(16)));
/* volatile, as the AP sets it */
static volatile uint32_t ap_ran;

/*
 * A field of VMPL1's VMSA under VMSA register protection: XORed with the nonce
 * where the bitmap has it.
 */
static uint64_t vmsa_tweak(int field)
{
    return reg_prot && (TWEAK_BITMAP[field / 64] >> (field % 64) & 1) ?
           vmsa[VMSA_NONCE] : 0;
}

static uint64_t vmsa_get(int field)
{
    return vmsa[field] ^ vmsa_tweak(field);
}

static uint32_t run_vmpl(uint32_t vmpl)
{
    return sev_event(EXIT_RUN_VMPL, vmpl, 0, 0);
}

static void __attribute__((noreturn)) ap_main(void)
{
    ap_ran = sev_pvalidate(SEV_FREE, false, true) == UINT32_MAX ? 1 : 2;
    for (;;) {
        asm volatile("hlt");
    }
}

/* VMPL1, on the same vCPU, with a GHCB of its own. */
static void __attribute__((noreturn)) vmpl1_main(void)
{
    uint64_t rax = CALL, answer;

    /* The hypervisor has nothing of VMPL0's GHCB for it. */
    ap_ran = sev_rdmsr(MSR_SEV_GHCB) & 0xfff;
    sev_ghcb = SEV_FREE;
    sev_msr_protocol(SEV_FREE | GHCB_MSR_REG_GPA);
    sev_wrmsr(MSR_SEV_GHCB, SEV_FREE);
    sev_check("VMPL1: the GHCB MSR at first", ap_ran, GHCB_MSR_SEV_INFO);
    ap_ran = 0;

    sev_check("VMPL1: PVALIDATE", sev_pvalidate((uintptr_t)secret, false, true),
              UINT32_MAX);
    sev_check("its exception", sev_exc.vector, EXC_GP);
    sev_check("VMPL1: RMPADJUST for itself",
              sev_rmpadjust((uintptr_t)vmpl1_main, 1, RMP_RWX),
              RMP_FAIL_PERMISSION);
    sev_check("VMPL1: RMPADJUST for VMPL2",
              sev_rmpadjust((uintptr_t)stack & ~0xfffULL, 2, RMP_READ), 0);
    if (savic) {
        /* Its VMSA does not have VMPL0's Secure AVIC. */
        SEV_TRY("rdmsr", : "c"(MSR_X2APIC_ID) : "rax", "rdx");
        sev_check("VMPL1: a register of the x2APIC", sev_exc.error, 0x7c);
    }
#if defined(VMPL_BREAK) && VMPL_BREAK == 2
    asm volatile("movb secret, %%al" : : : "rax");
#endif

    /* The call: VMPL0 finds RAX in the VMSA, and leaves the answer there. */
    sev_wrmsr(MSR_SEV_GHCB, GHCB_MSR_RUN_VMPL);
    asm volatile("rep; vmmcall" : "+a"(rax) : : "memory");
    answer = sev_rdmsr(MSR_SEV_GHCB);
    sev_wrmsr(MSR_SEV_GHCB, SEV_FREE);
    sev_ghcb = SEV_FREE;
    sev_check("VMPL1: the answer in RAX", rax, ANSWER);
    sev_check("VMPL1: the MSR's response", answer, GHCB_MSR_RAN_VMPL);
    sev_check("VMPL1: a VMPL without a VMSA by the MSR",
              sev_msr_protocol(2ULL << 32 | GHCB_MSR_RUN_VMPL) >> 32 != 0,
              true);
    answer = sev_msr_protocol(GHCB_MSR_UNREG);
    sev_msr_protocol(SEV_FREE | GHCB_MSR_REG_GPA);
    sev_check("VMPL1: unregistering its GHCB", answer, SEV_FREE | 0x019);
    run_vmpl(0);
    for (;;) {
        asm volatile("hlt");
    }
}

/* Another vCPU starts at VMPL1, which the hypervisor is told is VMPL. */
static void create_ap(unsigned int vmpl)
{
    sev_vmsa_init(ap_vmsa, ap_main, ap_stack + sizeof(ap_stack));
    ap_vmsa[VMSA_VMPL] |= 1 << 16;
    sev_check("RMPADJUST for the AP's VMSA",
              sev_rmpadjust((uintptr_t)ap_vmsa, 1, RMP_VMSA), 0);
    sev_check("creating an AP at VMPL1", sev_ap_create(ap_vmsa, 1, vmpl), 0);
    sev_check("the AP", sev_wait(&ap_ran, 1), true);
}

int main(void)
{
    uint64_t features, nonce;

    sev_init();
    reg_prot = sev_rdmsr(MSR_SEV_STATUS) & STATUS_REG_PROT;
    sev_event(EXIT_FEATURES, 0, 0, 0);
    features = sev_event_info2();
    sev_vmsa_init(vmsa, vmpl1_main, stack + sizeof(stack));
    vmsa[VMSA_VMPL] |= 1 << 16;
    savic = sev_rdmsr(MSR_SEV_STATUS) & STATUS_SAVIC;
    if (savic) {
        vmsa[VMSA_FEATURES] &= ~(uint64_t)FEAT_SAVIC;
        apic[0x20 / 4] = 0x1234;
        sev_wrmsr(MSR_SAVIC, (uintptr_t)apic | 1);
    }
    if (reg_prot) {
        vmsa[VMSA_NONCE] = 0x5a5a123456789abcULL;
        for (int i = 0; i < 512; i++) {
            vmsa[i] ^= vmsa_tweak(i);
        }
        sev_check("the nonce is not XORed", vmsa[VMSA_NONCE],
                  0x5a5a123456789abcULL);
    }
    nonce = vmsa[VMSA_NONCE];
    sev_check("RMPADJUST for the VMSA",
              sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);

    /* VMPL1 gets the program, but for its own VMSAs and one page. */
    for (uint64_t page = 0x20000; page < 0x60000; page += 0x1000) {
        if (page != (uintptr_t)vmsa && page != (uintptr_t)ap_vmsa &&
            page != (uintptr_t)secret &&
            sev_rmpadjust(page, 1, RMP_RWX)) {
            sev_check("RMPADJUST for VMPL1", page, 0);
        }
    }
    sev_check("RMPADJUST for the GDT",
              sev_rmpadjust(GDT_PAGE, 1, RMP_READ), 0);
    if (!(features & FT_MULTI_VMPL)) {
        sev_check("a VMSA for VMPL1", sev_ap_create(vmsa, 0, 1), MALFORMED);
        sev_check("running VMPL1", run_vmpl(1), MALFORMED);
        sev_check("its reason", sev_event_info2(), BAD_EVENT);
        /* The hypervisor cannot see that the VMSA is one for VMPL1. */
        create_ap(0);
        return sev_errors != 0;
    }
    sev_check("the features", features & (FT_APIC_IDS | FT_UNREGISTER),
              FT_APIC_IDS | FT_UNREGISTER);

    sev_page_state(SEV_FREE, false, false);
    sev_map(SEV_FREE, false);

    sev_check("running VMPL1 without a VMSA", run_vmpl(1), MALFORMED);
    sev_check("its reason", sev_event_info2(), BAD_INPUT);
    sev_check("a VMPL that is none", run_vmpl(4), MALFORMED);
    sev_check("a VMSA for VMPL1", sev_ap_create(vmsa, 0, 1), 0);
    sev_check("a VMSA for VMPL4", sev_ap_create(vmsa, 0, 4), MALFORMED);
#if defined(VMPL_BREAK) && VMPL_BREAK == 1
    vmsa[VMSA_EFER] &= ~EFER_SVME;
#endif

    /* It runs until it calls, and this goes on after the VMGEXIT. */
    sev_check("running VMPL1", (run_vmpl(1), sev_ghcb = SEV_GHCB,
                                sev_event_info2()), 0);
    sev_check("RAX in its VMSA", vmsa_get(VMSA_RAX), CALL);
    sev_check("RAX as it is there", vmsa[VMSA_RAX] == CALL, !reg_prot);
    sev_check("a new nonce", vmsa[VMSA_NONCE] != nonce, reg_prot);
    sev_check("the exit code there", vmsa[VMSA_EXITCODE], 0x403);
    sev_check("the CPL there", vmsa[VMSA_VMPL] >> 24 & 0xff, 0);
    sev_check("RIP after a VMGEXIT there",
              *(uint32_t *)(vmsa_get(VMSA_RIP) - 4), 0xd9010ff3);
    sev_check("PCPU_ID there", vmsa[0x3d8 / 8] != 0, true);
    vmsa[VMSA_RAX] = ANSWER ^ vmsa_tweak(VMSA_RAX);
    run_vmpl(1);
    sev_ghcb = SEV_GHCB;
    if (savic) {
        sev_check("VMPL0's Secure AVIC", sev_rdmsr(MSR_X2APIC_ID), 0x1234);
    }
    /* Which needs no RAX, whatever the VMPL. */
    sev_check("removing VMPL2's VMSA",
              sev_event_bare(EXIT_AP_CREATION, 2 << 16 | AP_DESTROY, 0), 0);
    sev_check("back at VMPL0",
              sev_rmpadjust((uintptr_t)secret, 1, RMP_READ), 0);

    create_ap(1);
    return sev_errors != 0;
}
