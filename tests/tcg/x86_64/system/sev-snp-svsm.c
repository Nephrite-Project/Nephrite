/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * How an SVSM starts its guest: the software at VMPL0, which has Restricted
 * Injection, makes a VMSA for VMPL2, which has not, in the form that waits for
 * an INIT, and asks for that VMPL (SEV-ES Guest-Hypervisor Communication Block
 * Standardization, 56421 rev. 2.04, 4.1.9 and 4.1.14).
 */
#include "sev-lib.h"

#define EXIT_AP_CREATION    0x80000013
#define AP_CREATE_ON_INIT   0
#define EXIT_RUN_VMPL       0x80000018

#define GHCB_MSR_RUN_VMPL   0x016

#define FEAT_RESTRICTED     (1 << 3)

#define MALFORMED           2
#define BAD_INPUT           5
#define BAD_EVENT           6

static uint64_t vmsas[2][512] __attribute__((aligned(4096)));
static uint8_t stacks[2][4096] __attribute__((aligned(16)));
/* volatile, as VMPL2 writes it */
static volatile uint32_t ran;

static void __attribute__((noreturn)) call(uint32_t what)
{
    ran = what;
    sev_wrmsr(MSR_SEV_GHCB, GHCB_MSR_RUN_VMPL);
    asm volatile("rep; vmmcall" : : : "memory");
    for (;;) {
        asm volatile("hlt");
    }
}

static void __attribute__((noreturn)) first_main(void)
{
    call(1);
}

static void __attribute__((noreturn)) second_main(void)
{
    call(2);
}

static uint32_t create(int which, void (*entry)(void), uint64_t features)
{
    uint64_t *vmsa = vmsas[which];

    sev_vmsa_init(vmsa, entry, stacks[which] + sizeof(stacks[which]));
    vmsa[VMSA_VMPL] |= 2 << 16;
    vmsa[VMSA_FEATURES] = features;
    sev_check("RMPADJUST", sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);
    return sev_event(EXIT_AP_CREATION, 2 << 16 | AP_CREATE_ON_INIT,
                     (uintptr_t)vmsa, features);
}

static uint32_t run_vmpl2(void)
{
    ran = 0;
    return sev_event(EXIT_RUN_VMPL, 2, 0, 0);
}

int main(void)
{
    uint64_t features;

    sev_init();
    features = sev_rdmsr(MSR_SEV_STATUS) >> 2;
    sev_check("Restricted Injection", features & FEAT_RESTRICTED,
              FEAT_RESTRICTED);
    for (uint64_t page = 0x20000; page < 0x60000; page += 0x1000) {
        if (page != (uintptr_t)vmsas[0] && page != (uintptr_t)vmsas[1]) {
            sev_rmpadjust(page, 2, RMP_RWX);
        }
    }

    sev_check("a VMSA that no INIT comes to", create(0, first_main, features),
              MALFORMED);
    sev_check("its reason", sev_event_info2(), BAD_EVENT);
    sev_check("VMPL2 without a VMSA", run_vmpl2(), MALFORMED);
    sev_check("its reason", sev_event_info2(), BAD_INPUT);

    features &= ~(uint64_t)FEAT_RESTRICTED;
    sev_check("a VMSA for VMPL2", create(0, first_main, features), 0);
    sev_check("it waits", ran, 0);
    sev_check("running it", run_vmpl2(), 0);
    sev_check("it ran", ran, 1);
    sev_check("another one", create(1, second_main, features), 0);
    sev_check("running that", run_vmpl2(), 0);
    sev_check("it ran", ran, 2);
    return sev_errors != 0;
}
