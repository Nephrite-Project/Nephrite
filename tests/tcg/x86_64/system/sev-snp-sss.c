/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * VMPL supervisor shadow stacks (AMD64 Architecture Programmer's Manual Volume
 * 2, 24593 rev. 3.46, 15.36.7): VMPL1 starts with one, in a page that VMPL0
 * permits it for. SSS_BREAK is for a page that has no such permission.
 */
#include "sev-lib.h"

#define EXIT_RUN_VMPL       0x80000018
#define GHCB_MSR_RUN_VMPL   0x016

#define CPUID_VMPL_SSS      (1 << 7)
#define STATUS_VMPL_SSS     (1 << 10)

#define CR4_CET             (1 << 23)
#define SH_STK_EN           (1 << 0)
#define WR_SHSTK_EN         (1 << 1)
#define VMSA_S_CET          (0x1e0 / 8)
#define VMSA_SSP            (0x1e8 / 8)

#define RMP_FAIL_INPUT      1
#define PF_ERROR            (1 << 0 | 1 << 1 | 1 << 3 | 1 << 6)

/* Shadow stack pages are dirty, but not writable. */
#define SHADOW(page)        ((uint64_t)(uintptr_t)(page) | 0x41)

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint64_t shadow[512] __attribute__((aligned(4096)));
static uint64_t other[512] __attribute__((aligned(4096)));
static uint8_t stack[8192] __attribute__((aligned(16)));

static struct {
    uint64_t wrss, shared, shared_error, done;
} seen;

static void wrss(uint64_t addr)
{
    SEV_TRY("wrssq %1, (%0)", : "r"(addr), "r"(0x1234ULL) : "memory");
}

/* Every call here has its return address on the shadow stack too. */
static void __attribute__((noreturn)) vmpl1_main(void)
{
    wrss((uintptr_t)shadow);
    seen.wrss = sev_exc.vector;
    wrss(SEV_FREE);
    seen.shared = sev_exc.vector;
    seen.shared_error = sev_exc.error;
#ifdef SSS_BREAK
    wrss((uintptr_t)other);
#endif
    seen.done = 1;
    sev_wrmsr(MSR_SEV_GHCB, GHCB_MSR_RUN_VMPL);
    for (;;) {
        asm volatile("rep; vmmcall" : : : "memory");
    }
}

int main(void)
{
    bool sss;

    sev_init();
    sss = sev_cpuid(0x8000001f, 0) & CPUID_VMPL_SSS;
    sev_check("SSS with an execute permission",
              sev_rmpadjust((uintptr_t)shadow, 1, RMP_RWX | RMP_SSS),
              RMP_FAIL_INPUT);
    sev_check("SSS",
              sev_rmpadjust((uintptr_t)shadow, 1,
                            RMP_READ | RMP_WRITE | RMP_SSS),
              sss ? 0 : RMP_FAIL_INPUT);
    if (!(sev_rdmsr(MSR_SEV_STATUS) & STATUS_VMPL_SSS)) {
        return sev_errors != 0;
    }

    sev_vmsa_init(vmsa, vmpl1_main, stack + sizeof(stack));
    vmsa[VMSA_VMPL] |= 1 << 16;
    vmsa[VMSA_CR4] |= CR4_CET;
    vmsa[VMSA_S_CET] = SH_STK_EN | WR_SHSTK_EN;
    vmsa[VMSA_SSP] = (uintptr_t)shadow + sizeof(shadow);
    for (uint64_t page = 0x20000; page < 0x60000; page += 0x1000) {
        if (page != (uintptr_t)vmsa && page != (uintptr_t)shadow) {
            sev_rmpadjust(page, 1, page == (uintptr_t)other ?
                                   RMP_READ | RMP_WRITE : RMP_RWX);
        }
    }
    sev_rmpadjust(0xfffff000, 1, RMP_READ);
    sev_page_state(SEV_FREE, false, false);
    sev_pt[(uintptr_t)shadow >> 12] = SHADOW(shadow) | SEV_C_BIT;
    sev_pt[(uintptr_t)other >> 12] = SHADOW(other) | SEV_C_BIT;
    sev_pt[SEV_FREE >> 12] = SHADOW(SEV_FREE);
    asm volatile("movq %%cr3, %%rax; movq %%rax, %%cr3" : : : "rax", "memory");

    sev_check("RMPADJUST", sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);
    sev_check("a VMSA for VMPL1", sev_ap_create(vmsa, 0, 1), 0);
    sev_event(EXIT_RUN_VMPL, 1, 0, 0);
    sev_check("VMPL1 with a shadow stack", seen.done, 1);
    sev_check("WRSS to a page with the permission", seen.wrss, -1);
    sev_check("what it wrote", shadow[0], 0x1234);
    sev_check("a shadow stack that is shared", seen.shared, EXC_PF);
    sev_check("its error code", seen.shared_error, PF_ERROR);
    return sev_errors != 0;
}
