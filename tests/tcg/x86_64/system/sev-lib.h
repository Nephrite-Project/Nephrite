/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests that run as bare SEV, SEV-ES, and SEV-SNP guests share.
 */
#ifndef SEV_LIB_H
#define SEV_LIB_H

#include <stdbool.h>
#include <stdint.h>
#include <minilib.h>

#define SEV_C_BIT           (1ULL << 51)

#define MSR_SEV_GHCB        0xc0010130
#define MSR_SEV_STATUS      0xc0010131
#define SEV_STATUS_ES       (1 << 1)
#define SEV_STATUS_SNP      (1 << 2)

#define EXC_UD              6
#define EXC_GP              13
#define EXC_PF              14
#define EXC_VC              29
#define VC_NOT_VALIDATED    0x404

/* The secrets and CPUID pages, and the first page that nothing uses. */
#define SEV_SECRETS         0x60000
#define SEV_CPUID           0x61000
#define SEV_GHCB            0x62000
#define SEV_FREE            0x63000

typedef struct SevException {
    uint64_t vector;
    uint64_t error;
    uint64_t cr2;
    uint64_t rip;
} SevException;

/* The last exception, and where to go on after the next one. */
extern SevException sev_exc;
extern uint64_t sev_fixup;
/* The first 2 MiB's page table. */
extern uint64_t sev_pt[512];

/*
 * Runs INSN, whose exception, if it has one, is in sev_exc after it, with the
 * vector -1 for none.
 */
#define SEV_TRY(insn, ...)                                      \
    do {                                                        \
        sev_exc.vector = -1;                                    \
        asm volatile("" : : : "memory");                        \
        asm volatile("movq $1f, sev_fixup\n\t" insn "\n1:\n\t"   \
                     "movq $0, sev_fixup" : __VA_ARGS__);       \
        /* The handler wrote sev_exc. */                        \
        asm volatile("" : : : "memory");                        \
    } while (0)

static inline uint64_t sev_rdmsr(uint32_t msr)
{
    uint32_t lo, hi;

    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static inline void sev_wrmsr(uint32_t msr, uint64_t val)
{
    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)val),
                 "d"((uint32_t)(val >> 32)) : "memory");
}

/* Before anything is printed. */
void sev_init(void);
void sev_exit(int status) __attribute__((noreturn));
/* sev-boot.S calls it for an exception that nothing expected. */
void sev_unexpected(void);

/* The GHCB MSR protocol: what the hypervisor answers REQUEST with. */
uint64_t sev_msr_protocol(uint64_t request);
/* An event by the GHCB, whose RAX is given: its SW_EXITINFO1 after it. */
uint64_t sev_event(uint64_t code, uint64_t info1, uint64_t info2,
                   uint64_t rax);

/*
 * A page state change of the 4 KiB or, where HUGE, 2 MiB at GPA by the GHCB:
 * its SW_EXITINFO2, 0 for success.
 */
uint64_t sev_page_state(uint64_t gpa, bool huge, bool private);
/* The same for an entry of the caller's. */
uint64_t sev_page_state_entry(uint64_t entry);

/*
 * Register REG, 0 to 3 for EAX to EDX, of a CPUID leaf without subleaves:
 * from the CPUID page of SEV-SNP guests, or by the MSR protocol.
 */
uint32_t sev_cpuid(uint32_t leaf, int reg);

/* Maps the page at ADDR, in the first 2 MiB, with the C-bit or without. */
void sev_map(uint64_t addr, bool private);

/* Prints and counts a value that is not what it has to be. */
extern int sev_errors;
void sev_check(const char *what, uint64_t got, uint64_t want);

#endif
