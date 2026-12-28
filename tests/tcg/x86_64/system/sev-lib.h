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
#define MSR_SEV_VTOM        0xc0010135
#define SEV_STATUS_ES       (1 << 1)
#define SEV_STATUS_SNP      (1 << 2)
#define SEV_STATUS_VTOM     (1 << 3)

#define EXC_UD              6
#define EXC_GP              13
#define EXC_PF              14
#define EXC_VC              29
#define VC_NOT_VALIDATED    0x404

/* The secrets and CPUID pages, and the first page that nothing uses. */
#define SEV_SECRETS         0x60000
#define SEV_CPUID           0x61000
#define SEV_GHCB            0x62000
/* Where it is with virtual TOM, above which only shared memory is. */
#define SEV_GHCB_VTOM       (5ULL << 30)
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
/* How many #HV came. */
/* volatile, as they come at any time */
extern volatile uint32_t sev_hv_count;
/* The page table for each GiB, and that of the first 2 MiB. */
extern uint64_t sev_pdpt[512];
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

/* The address of the GHCB. */
extern uint64_t sev_ghcb;
/* Before anything is printed. */
void sev_init(void);
/* Tells the hypervisor the GHCB's address with this bit from then on. */
void sev_mark_ghcb(uint64_t bit);
void sev_exit(int status) __attribute__((noreturn));
/* sev-boot.S calls it for an exception that nothing expected. */
void sev_unexpected(void);

/* The GHCB MSR protocol: what the hypervisor answers REQUEST with. */
uint64_t sev_msr_protocol(uint64_t request);
/* An event by the GHCB, whose RAX is given: its SW_EXITINFO1 after it. */
uint64_t sev_event(uint64_t code, uint64_t info1, uint64_t info2,
                   uint64_t rax);

/* An event without any register. */
uint64_t sev_event_bare(uint64_t code, uint64_t info1, uint64_t info2);
/* The hypervisor's accesses to a device and to an MSR for the guest. */
uint64_t sev_mmio_read(uint64_t gpa, int len);
void sev_mmio_write(uint64_t gpa, int len, uint64_t val);
void sev_msr_event(uint32_t msr, uint64_t val);
/* An event with all of RAX to RDX in REGS, in both directions. */
uint64_t sev_event_regs(uint64_t code, uint64_t info1, uint64_t info2,
                        uint64_t regs[4]);
/* SW_EXITINFO2 of the last of these events. */
uint64_t sev_event_info2(void);

/*
 * A page state change of the 4 KiB or, where HUGE, 2 MiB at GPA by the GHCB:
 * its SW_EXITINFO2, 0 for success.
 */
uint64_t sev_page_state(uint64_t gpa, bool huge, bool private);
/* The same for an entry of the caller's. */
uint64_t sev_page_state_entry(uint64_t entry);
/*
 * One request for the page state changes of COUNT entries, from *CUR on. The
 * hypervisor updates all of them: its SW_EXITINFO2.
 */
uint64_t sev_page_state_entries(uint64_t *entries, unsigned int count,
                                uint16_t *cur);

/*
 * Register REG, 0 to 3 for EAX to EDX, of a CPUID leaf without subleaves:
 * from the CPUID page of SEV-SNP guests, or by the MSR protocol.
 */
uint32_t sev_cpuid(uint32_t leaf, int reg);

/* Maps the page at ADDR, in the first 2 MiB, with the C-bit or without. */
void sev_map(uint64_t addr, bool private);

/* The VMSA's fields, by quadword (AMD64 APM Volume 2, Table B-4). */
#define VMSA_ES             (0x000 / 8)
#define VMSA_CS             (0x010 / 8)
#define VMSA_SS             (0x020 / 8)
#define VMSA_DS             (0x030 / 8)
#define VMSA_FS             (0x040 / 8)
#define VMSA_TR             (0x090 / 8)
#define VMSA_PL0_SSP        (0x0a0 / 8)
#define VMSA_U_CET          (0x0c0 / 8)
#define VMSA_VMPL           (0x0c8 / 8)     /* bits 23:16; the CPL's 31:24 */
#define VMSA_EFER           (0x0d0 / 8)
#define VMSA_CR4            (0x148 / 8)
#define VMSA_CR3            (0x150 / 8)
#define VMSA_CR0            (0x158 / 8)
#define VMSA_DR7            (0x160 / 8)
#define VMSA_DR6            (0x168 / 8)
#define VMSA_RFLAGS         (0x170 / 8)
#define VMSA_RIP            (0x178 / 8)
#define VMSA_DR0            (0x180 / 8)
#define VMSA_RSP            (0x1d8 / 8)
#define VMSA_G_PAT          (0x268 / 8)
#define VMSA_BR_FROM        (0x278 / 8)
#define VMSA_RAX            (0x1f8 / 8)
#define VMSA_FEATURES       (0x3b0 / 8)
#define VMSA_VINTR_CTRL     (0x3b8 / 8)
#define VMSA_EXITCODE       (0x3c0 / 8)
#define VMSA_EVENTINJ       (0x3e0 / 8)
#define VMSA_XCR0           (0x3e8 / 8)
#define VMSA_MXCSR          (0x408 / 8)
#define VMSA_X87            (0x420 / 8)
#define VMSA_XMM            (0x470 / 8)

#define EFER_LME            (1 << 8)
#define EFER_LMA            (1 << 10)
#define EFER_SVME           (1 << 12)

/* RMPADJUST's permissions. */
#define RMP_READ            (1 << 0)
#define RMP_WRITE           (1 << 1)
#define RMP_USER            (1 << 2)
#define RMP_SUPER           (1 << 3)
#define RMP_SSS             (1 << 4)
#define RMP_RWX             (RMP_READ | RMP_WRITE | RMP_USER | RMP_SUPER)
#define RMP_VMSA            (1 << 16)

/*
 * A VMSA for ENTRY to start with, in the caller's address space, with the
 * features that the caller has: a segment is SELECTOR and ATTRIB.
 */
void sev_vmsa_init(uint64_t *vmsa, void (*entry)(void), void *stack_top);
void sev_vmsa_segment(uint64_t *vmsa, int field, uint16_t selector,
                      uint16_t attrib);
/* RMPADJUST of a 4 KiB page, whose code it returns; -1 for an exception. */
uint32_t sev_rmpadjust(uint64_t addr, unsigned int vmpl, uint32_t perm);
/* PVALIDATE of one: its code, or -1; whether it changed nothing in CF. */
uint32_t sev_pvalidate(uint64_t addr, bool huge, bool validate);
/*
 * SNP AP Creation (56421 rev. 2.04, 4.1.9) of the VMSA for the vCPU with the
 * APIC ID and its VMPL, right now: SW_EXITINFO1, 0 for success.
 */
uint32_t sev_ap_create(uint64_t *vmsa, uint32_t apic_id, unsigned int vmpl);
/* The same for the vCPU to run from no VMSA at VMPL any more. */
uint32_t sev_ap_destroy(uint32_t apic_id, unsigned int vmpl);
/* Waits for a while for *FLAG to be VAL. */
/* volatile, as another vCPU writes it */
bool sev_wait(const volatile uint32_t *flag, uint32_t val);

/* Prints and counts a value that is not what it has to be. */
extern int sev_errors;
void sev_check(const char *what, uint64_t got, uint64_t want);

#endif
