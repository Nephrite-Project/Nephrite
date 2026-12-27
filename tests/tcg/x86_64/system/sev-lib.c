/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests that run as bare SEV, SEV-ES, and SEV-SNP guests share: a
 * SEV-ES guest's output goes through its GHCB (SEV-ES Guest-Hypervisor
 * Communication Block Standardization, 56421 rev. 2.04).
 */
#include "sev-lib.h"

#define PORT_DEBUGCON       0xe9
#define PORT_EXIT           0xf4

#define GHCB_MSR_CPUID      0x004
#define GHCB_MSR_REG_GPA    0x012
#define GHCB_MSR_PSC        0x014
#define PSC_SHARED          (2ULL << 52)

#define EXIT_IOIO           0x7b
#define IOIO_SIZE_8         (1 << 4)

#define GHCB_RAX            (0x1f8 / 8)
#define GHCB_EXITCODE       (0x390 / 8)
#define GHCB_EXITINFO1      (0x398 / 8)
#define GHCB_EXITINFO2      (0x3a0 / 8)
#define GHCB_SCRATCH        (0x3a8 / 8)
#define GHCB_BITMAP         (0x3f0 / 8)
#define GHCB_BUFFER         0x800
#define EXIT_PSC            0x80000010

int sev_errors;
static uint64_t status;

/* volatile, as the hypervisor writes it */
static volatile uint64_t *ghcb(void)
{
    /* volatile, as above */
    return (volatile uint64_t *)(uintptr_t)SEV_GHCB;
}

static void ghcb_put(int field, uint64_t val)
{
    ghcb()[field] = val;
    ghcb()[GHCB_BITMAP + field / 64] |= 1ULL << (field % 64);
}

static void vmgexit(void)
{
    asm volatile("rep; vmmcall" : : : "memory");
}

uint64_t sev_msr_protocol(uint64_t request)
{
    uint64_t old = sev_rdmsr(MSR_SEV_GHCB), answer;

    sev_wrmsr(MSR_SEV_GHCB, request);
    vmgexit();
    answer = sev_rdmsr(MSR_SEV_GHCB);
    sev_wrmsr(MSR_SEV_GHCB, old);
    return answer;
}

static void ghcb_begin(uint64_t code, uint64_t info1, uint64_t info2)
{
    ghcb()[GHCB_BITMAP] = 0;
    ghcb()[GHCB_BITMAP + 1] = 0;
    ghcb_put(GHCB_EXITCODE, code);
    ghcb_put(GHCB_EXITINFO1, info1);
    ghcb_put(GHCB_EXITINFO2, info2);
}

uint64_t sev_event(uint64_t code, uint64_t info1, uint64_t info2,
                   uint64_t rax)
{
    ghcb_begin(code, info1, info2);
    ghcb_put(GHCB_RAX, rax);
    vmgexit();
    return ghcb()[GHCB_EXITINFO1];
}

uint64_t sev_page_state_entry(uint64_t entry)
{
    ghcb_begin(EXIT_PSC, 0, 0);
    ghcb_put(GHCB_SCRATCH, SEV_GHCB + GHCB_BUFFER);
    /* The first and last entry, both 0, and the entry (4.1.6). */
    ghcb()[GHCB_BUFFER / 8] = 0;
    ghcb()[GHCB_BUFFER / 8 + 1] = entry;
    vmgexit();
    return ghcb()[GHCB_EXITINFO2];
}

uint64_t sev_page_state(uint64_t gpa, bool huge, bool private)
{
    return sev_page_state_entry(gpa | (private ? 1ULL : 2ULL) << 52 |
                                (uint64_t)huge << 56);
}

uint32_t sev_cpuid(uint32_t leaf, int reg)
{
    /* SEV-SNP Firmware ABI, 56860 rev. 1.60, Tables 20 and 78. */
    const uint32_t *page = (const uint32_t *)(uintptr_t)SEV_CPUID;

    if (!(status & SEV_STATUS_SNP)) {
        return sev_msr_protocol((uint64_t)leaf << 32 | (uint64_t)reg << 30 |
                                GHCB_MSR_CPUID) >> 32;
    }
    for (uint32_t i = 0; i < page[0]; i++) {
        const uint32_t *entry = page + 4 + i * 12;

        if (entry[0] == leaf) {
            return entry[6 + reg];
        }
    }
    return 0;
}

void sev_map(uint64_t addr, bool private)
{
    sev_pt[addr >> 12] = (addr & ~0xfffULL) | (private ? SEV_C_BIT : 0) | 3;
    asm volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

static void out(uint16_t port, uint8_t val)
{
    if (status & SEV_STATUS_ES) {
        sev_event(EXIT_IOIO, (uint64_t)port << 16 | IOIO_SIZE_8, 0, val);
    } else {
        asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
    }
}

void __sys_outc(char c)
{
    out(PORT_DEBUGCON, c);
}

void sev_init(void)
{
    status = sev_rdmsr(MSR_SEV_STATUS);
    if (!(status & SEV_STATUS_ES)) {
        return;
    }
    if (status & SEV_STATUS_SNP) {
        /* The page has been private, but never validated. */
        sev_msr_protocol(SEV_GHCB | PSC_SHARED | GHCB_MSR_PSC);
        sev_msr_protocol(SEV_GHCB | GHCB_MSR_REG_GPA);
    }
    sev_map(SEV_GHCB, false);
    for (int i = 0; i < 512; i++) {
        ghcb()[i] = 0;
    }
    /* The protocol's version 2, in the upper word, and usage 0. */
    ghcb()[511] = 2ULL << 16;
    sev_wrmsr(MSR_SEV_GHCB, SEV_GHCB);
}

void sev_exit(int val)
{
    if (!val) {
        ml_printf("PASS\n");
    }
    out(PORT_EXIT, val);
    for (;;) {
        asm volatile("hlt");
    }
}

void sev_unexpected(void)
{
    ml_printf("exception %lx, error %lx, cr2 %lx, rip %lx\n", sev_exc.vector,
              sev_exc.error, sev_exc.cr2, sev_exc.rip);
    sev_exit(1);
}

void sev_check(const char *what, uint64_t got, uint64_t want)
{
    if (got != want) {
        ml_printf("FAIL %s: %lx, expected %lx\n", what, got, want);
        sev_errors++;
    } else {
        ml_printf("ok %s\n", what);
    }
}
