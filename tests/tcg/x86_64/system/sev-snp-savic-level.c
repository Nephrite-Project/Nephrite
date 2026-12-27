/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A level-triggered interrupt under Secure AVIC, from the HPET by the I/O
 * APIC: the hypervisor's APIC has it in service until the guest writes EOI
 * there as well, by its GHCB, which it does for the vectors that its backing
 * page's TMR has (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev.
 * 3.46, 15.36.21.6 and Table 15-22).
 */
#include "sev-lib.h"

#define MSR_SAVIC           0xc0010138
#define MSR_X2APIC_EOI      0x80b
#define MSR_X2APIC_SVR      0x80f

#define IOAPIC              0xfec00000ULL
#define HPET                0xfed00000ULL
#define HPET_CONFIG         (HPET + 0x010)
#define HPET_STATUS         (HPET + 0x020)
#define HPET_COUNTER        (HPET + 0x0f0)
#define HPET_T0_CONFIG      (HPET + 0x100)
#define HPET_T0_COMPARATOR  (HPET + 0x108)

#define PIN                 20
#define VECTOR              31
#define IRR                 (0x200 / 4)
#define ALLOWED_IRR         (0x204 / 4)
#define ISR                 (0x100 / 4)
#define TMR                 (0x180 / 4)

/* volatile, as the processor writes it */
static volatile uint32_t apic[1024] __attribute__((aligned(4096)));

static void ioapic_write(uint32_t reg, uint32_t val)
{
    sev_mmio_write(IOAPIC, 4, reg);
    sev_mmio_write(IOAPIC + 0x10, 4, val);
}

/* Takes the interrupt if there is one: whether there was. */
static bool take(void)
{
    sev_wait(&apic[IRR], 1U << VECTOR);
    SEV_TRY("sti; nop; nop; nop", : : "memory");
    asm volatile("cli");
    return sev_exc.vector == VECTOR;
}

int main(void)
{
    sev_init();
    sev_msr_event(MSR_X2APIC_SVR, 0x1ff);
    apic[0xf0 / 4] = 0x1ff;
    apic[ALLOWED_IRR] = 1U << VECTOR;
    apic[TMR] = 1U << VECTOR;
    sev_wrmsr(MSR_SAVIC, (uintptr_t)apic | 1);

    ioapic_write(0x10 + 2 * PIN + 1, 0);
    ioapic_write(0x10 + 2 * PIN, 1 << 15 | VECTOR);
    /* Timer 0: level-triggered, on the pin, as soon as the counter runs. */
    sev_mmio_write(HPET_CONFIG, 4, 0);
    sev_mmio_write(HPET_COUNTER, 8, 0);
    sev_mmio_write(HPET_T0_CONFIG, 4, PIN << 9 | 1 << 2 | 1 << 1);
    sev_mmio_write(HPET_T0_COMPARATOR, 8, 1000);
    sev_mmio_write(HPET_CONFIG, 4, 1);

    sev_check("the interrupt", take(), true);
    sev_check("in service", apic[ISR], 1U << VECTOR);

    /* The line is still up, but the hypervisor's APIC has seen no EOI. */
    SEV_TRY("wrmsr", : "c"(MSR_X2APIC_EOI), "a"(0), "d"(0) : "memory");
    sev_check("EOI of a vector in TMR", sev_exc.vector, EXC_VC);
    sev_check("its error code", sev_exc.error, 0x402);
    apic[ISR] = 0;
    sev_check("no interrupt before the hypervisor's EOI", take(), false);
    sev_msr_event(MSR_X2APIC_EOI, 0);
    sev_check("the interrupt again after it", take(), true);

    /* The line goes down before EOI: nothing comes any more. */
    sev_mmio_write(HPET_STATUS, 4, 1);
    apic[ISR] = 0;
    sev_msr_event(MSR_X2APIC_EOI, 0);
    sev_check("no interrupt once the line is down", take(), false);
    return sev_errors != 0;
}
