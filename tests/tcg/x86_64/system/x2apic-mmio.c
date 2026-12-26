/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * In x2APIC mode, the local APIC's page acts as if the APIC were disabled:
 * a write reaches no register, and a read gives no register's value (Intel
 * SDM 325462-093 Vol. 3A, Table 13-7).
 */
#include <stdint.h>
#include <minilib.h>

#define MSR_APIC_BASE 0x1b
#define APIC_BASE_EXTD (1 << 10)
#define MSR_X2APIC_TPR 0x808

#define APIC_PAGE 0xfee00000
#define APIC_TPR 0x80

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;

    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static void wrmsr(uint32_t msr, uint64_t val)
{
    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)val),
                 "d"((uint32_t)(val >> 32)));
}

/* volatile, as the registers are a device's */
static volatile uint32_t *apic_register(uint32_t reg)
{
    /* volatile, as above */
    return (volatile uint32_t *)(uintptr_t)(APIC_PAGE + reg);
}

static int check(const char *what, uint64_t got, uint64_t want)
{
    ml_printf("%s: %lx, expected %lx\n", what, got, want);
    return got != want;
}

int main(void)
{
    int errors = 0;

    *apic_register(APIC_TPR) = 0x20;
    errors += check("xAPIC mode, TPR", *apic_register(APIC_TPR), 0x20);

    wrmsr(MSR_APIC_BASE, rdmsr(MSR_APIC_BASE) | APIC_BASE_EXTD);
    wrmsr(MSR_X2APIC_TPR, 0x30);
    *apic_register(APIC_TPR) = 0x40;
    errors += check("x2APIC mode, TPR after a write to the page",
                    rdmsr(MSR_X2APIC_TPR), 0x30);
    errors += check("x2APIC mode, the page's TPR",
                    *apic_register(APIC_TPR), 0xffffffff);

    return errors != 0;
}
