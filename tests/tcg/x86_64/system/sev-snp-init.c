/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * An AP whose VMSA the hypervisor is to use at the next INIT and SIPI (SEV-ES
 * Guest-Hypervisor Communication Block Standardization, 56421 rev. 2.04,
 * 4.3.2), and which then holds for another SIPI (4.3.1).
 */
#include "sev-lib.h"

#define EXIT_AP_CREATION    0x80000013
#define AP_CREATE_ON_INIT   0

#define GHCB_MSR_HOLD       0x006
#define GHCB_MSR_HELD       0x007

#define APIC_ICR_LOW        0xfee00300ULL
#define APIC_ICR_HIGH       0xfee00310ULL
#define ICR_INIT            0x4500
#define ICR_SIPI            0x4608

/* CF, ZF, DF, and the bit that is always set. */
#define FLAGS               0x443

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint8_t ap_stack[4096] __attribute__((aligned(16)));
/* volatile, as the AP sets it */
static volatile uint32_t ap_state;
/* volatile, as the AP waits for it */
static volatile uint32_t ap_hold;
uint64_t ap_flags;
static uint64_t ap_held;

static void __attribute__((used, noreturn)) ap_main(void)
{
    ap_state = 1;
    while (!ap_hold) {
        asm volatile("pause");
    }
    ap_held = sev_msr_protocol(GHCB_MSR_HOLD);
    ap_state = 2;
    /* Flags that the next VMSA does not have. */
    asm volatile("stc; std; 1: hlt; jmp 1b" : : : "cc");
    __builtin_unreachable();
}

static void __attribute__((naked)) ap_entry(void)
{
    asm volatile("pushfq\n\t"
                 "popq ap_flags\n\t"
                 "cld\n\t"
                 "call ap_main");
}

static void ipi(uint32_t what)
{
    sev_mmio_write(APIC_ICR_HIGH, 4, 1U << 24);
    sev_mmio_write(APIC_ICR_LOW, 4, what);
}

static void create(uint64_t flags)
{
    ap_state = 0;
    sev_vmsa_init(vmsa, ap_entry, ap_stack + sizeof(ap_stack));
    vmsa[VMSA_RFLAGS] = flags;
    sev_check("RMPADJUST", sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);
    sev_check("an AP for the next INIT",
              (uint32_t)sev_event(EXIT_AP_CREATION,
                                  1ULL << 32 | AP_CREATE_ON_INIT,
                                  (uintptr_t)vmsa, vmsa[VMSA_FEATURES]), 0);
}

int main(void)
{
    sev_init();
    create(FLAGS);
    sev_check("it waits for INIT", sev_wait(&ap_state, 1), false);
    ipi(ICR_INIT);
    sev_check("it waits for a SIPI", sev_wait(&ap_state, 1), false);
    ipi(ICR_SIPI);
    sev_check("it runs", sev_wait(&ap_state, 1), true);
    sev_check("its flags", ap_flags, FLAGS);

    /* Its hold needs a SIPI of its own, and no hold keeps one for later. */
    ipi(ICR_INIT);
    ipi(ICR_SIPI);
    sev_check("a SIPI while it runs", sev_wait(&ap_state, 2), false);
    ap_hold = 1;
    sev_check("it holds", sev_wait(&ap_state, 2), false);
    ipi(ICR_INIT);
    ipi(ICR_SIPI);
    sev_check("it goes on after a SIPI", sev_wait(&ap_state, 2), true);
    sev_check("the hold's response", ap_held & 0xfff, GHCB_MSR_HELD);
    sev_check("its value", ap_held >> 12 != 0, true);

    /* Once more, with nothing left of what it ran before. */
    create(2);
    ipi(ICR_INIT);
    ipi(ICR_SIPI);
    sev_check("it runs again", sev_wait(&ap_state, 1), true);
    sev_check("its flags", ap_flags, 2);
    return sev_errors != 0;
}
