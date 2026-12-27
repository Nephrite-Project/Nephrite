/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Secure AVIC: its control MSR, and what the processor does with the x2APIC's
 * registers before and after it is enabled (AMD64 Architecture Programmer's
 * Manual Volume 2, 24593 rev. 3.46, 15.36.21 and Table 15-22).
 */
#include "sev-lib.h"

#define MSR_SAVIC           0xc0010138
#define SAVIC_EN            1

#define STATUS_SAVIC        (1 << 18)

#define MSR_X2APIC_ID       0x802
#define MSR_X2APIC_TPR      0x808
#define MSR_X2APIC_APR      0x809
#define MSR_X2APIC_SVR      0x80f
#define MSR_X2APIC_ICR      0x830
#define MSR_X2APIC_SELF_IPI 0x83f

#define VC_MSR              0x7c
#define VC_INCOMPLETE_IPI   0x401
#define VC_NOACCEL          0x402

/* volatile, as the processor writes it */
static volatile uint32_t apic[1024] __attribute__((aligned(4096)));

static uint64_t read_msr(uint32_t msr)
{
    uint32_t lo, hi;

    SEV_TRY("rdmsr", "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static void write_msr(uint32_t msr, uint64_t val)
{
    SEV_TRY("wrmsr", : "c"(msr), "a"((uint32_t)val),
            "d"((uint32_t)(val >> 32)) : "memory");
}

/* Whether the last exception came after the WRMSR that made it. */
static bool trapped(void)
{
    const uint8_t *before = (const uint8_t *)(uintptr_t)(sev_exc.rip - 2);

    return before[0] == 0x0f && before[1] == 0x30;
}

int main(void)
{
    uint64_t page = (uintptr_t)apic, cr8;

    sev_init();
    sev_check("SEV_STATUS",
              sev_rdmsr(MSR_SEV_STATUS) & STATUS_SAVIC, STATUS_SAVIC);

    /* Selected, but not enabled: the x2APIC is the hypervisor's. */
    sev_check("the control MSR", read_msr(MSR_SAVIC), 0);
    read_msr(MSR_X2APIC_ID);
    sev_check("a register before it is enabled", sev_exc.vector, EXC_VC);
    sev_check("its error code", sev_exc.error, VC_MSR);
    write_msr(MSR_SAVIC, page | 1 << 2);
    sev_check("a reserved bit", sev_exc.vector, EXC_GP);
    write_msr(MSR_SAVIC, 1ULL << 52 | page);
    sev_check("a reserved bit of the pointer", sev_exc.vector, EXC_GP);
    write_msr(MSR_SAVIC, 1ULL << 45 | SAVIC_EN);
    sev_check("a page that is none", sev_exc.vector, EXC_GP);

    write_msr(MSR_SAVIC, page | SAVIC_EN);
    sev_check("enabling it", sev_exc.vector, -1);
    sev_check("the control MSR's value", read_msr(MSR_SAVIC), page | SAVIC_EN);

    /* Allowed, and accelerated. */
    apic[0x20 / 4] = 0x1234;
    sev_check("ID, from the page", read_msr(MSR_X2APIC_ID), 0x1234);
    write_msr(MSR_X2APIC_TPR, 0x20);
    sev_check("TPR's exception", sev_exc.vector, -1);
    sev_check("TPR in the page", apic[0x80 / 4], 0x20);
    asm volatile("movq %%cr8, %0" : "=r"(cr8));
    sev_check("CR8", cr8, 2);

    /* A fault leaves the page, a trap comes after the write. */
    read_msr(MSR_X2APIC_APR);
    sev_check("APR", sev_exc.vector, EXC_VC);
    sev_check("its error code", sev_exc.error, VC_NOACCEL);
    write_msr(MSR_X2APIC_SVR, 0x1ff);
    sev_check("SVR", sev_exc.vector, EXC_VC);
    sev_check("its error code", sev_exc.error, VC_NOACCEL);
    sev_check("SVR in the page", apic[0xf0 / 4], 0x1ff);
    sev_check("SVR's #VC after the instruction", trapped(), true);

    /* Interrupts to itself are the processor's, others the hypervisor's. */
    write_msr(MSR_X2APIC_SELF_IPI, 0x41);
    sev_check("SELF_IPI's exception", sev_exc.vector, -1);
    sev_check("its IRR bit", apic[0x220 / 4], 1 << 1);
    write_msr(MSR_X2APIC_ICR, 1 << 18 | 0x42);
    sev_check("ICR to self", sev_exc.vector, -1);
    sev_check("its IRR bit", apic[0x220 / 4], 3 << 1);
    write_msr(MSR_X2APIC_ICR, 1ULL << 32 | 0x43);
    sev_check("ICR to another", sev_exc.vector, EXC_VC);
    sev_check("its error code", sev_exc.error, VC_INCOMPLETE_IPI);
    sev_check("ICR's #VC after the instruction", trapped(), true);
    return sev_errors != 0;
}
