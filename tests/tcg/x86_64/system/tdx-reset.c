/*
 * A reset launches the TD anew, and the TSC of each TD starts from 0 (Intel
 * TDX Module Base Architecture Specification 348549-009, 11.17.1)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

/* A byte of the RTC's memory, which outlives a reset. */
#define CMOS_BYTE       0x70
#define CMOS_MAGIC      0xa5

static uint64_t rdtsc(void)
{
    uint32_t lo, hi;

    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static uint8_t cmos_read(void)
{
    struct tdcall_regs r;

    vmcall(EXIT_IO, 1, 1, 0x70, CMOS_BYTE, NULL);
    vmcall(EXIT_IO, 1, 0, 0x71, 0, &r);
    return r.r11;
}

static void cmos_write(uint8_t val)
{
    vmcall(EXIT_IO, 1, 1, 0x70, CMOS_BYTE, NULL);
    vmcall(EXIT_IO, 1, 1, 0x71, val, NULL);
}

int main(void)
{
    uint64_t start = rdtsc(), second;
    uint32_t r[4];

    check("CPUID leaf 15H", cpuid(0x15, 0, r), -1);
    second = (uint64_t)r[1] * r[2];
    if (cmos_read() != CMOS_MAGIC) {
        cmos_write(CMOS_MAGIC);
        while (rdtsc() < second) {
            asm volatile("pause");
        }
        vmcall(EXIT_IO, 1, 1, 0xcf9, 6, NULL);
        for (;;) {
            asm volatile("pause");
        }
    }
    check("the TSC starts anew", start < second, true);
    return 0;
}
