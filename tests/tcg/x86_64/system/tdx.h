/*
 * What the tests that run as a TD share
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TESTS_TCG_X86_64_TDX_H
#define TESTS_TCG_X86_64_TDX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <minilib.h>

/* The first 4 GiB as shared memory; where they are private is at 0. */
#define SHARED_BASE     0x8000000000ULL

#define VEC_DB  1
#define VEC_NMI 2
#define VEC_UD  6
#define VEC_DF  8
#define VEC_GP  13
#define VEC_PF  14
#define VEC_VE  20

/* Exit reasons, and the categories of a #VE. */
#define EXIT_CPUID      10
#define EXIT_HLT        12
#define EXIT_INVD       13
#define EXIT_VMCALL     18
#define EXIT_CR         28
#define EXIT_IO         30
#define EXIT_RDMSR      31
#define EXIT_WRMSR      32
#define EXIT_EPT        48
#define EXIT_WBINVD     54
#define EXIT_APIC_WRITE 56

#define VE_ARCH                 0x00
#define VE_PENDING              0x01
#define VE_CONFIG_PARAVIRT      0x10
#define VE_NON_CONFIG_PARAVIRT  0x11
#define VE_UNSUPPORTED_FEATURE  0x80

/* TDCALL's leaves. */
#define TDG_VP_VMCALL           0
#define TDG_VP_INFO             1
#define TDG_MR_RTMR_EXTEND      2
#define TDG_VP_VEINFO_GET       3
#define TDG_MR_REPORT           4
#define TDG_VP_CPUIDVE_SET      5
#define TDG_MEM_PAGE_ACCEPT     6
#define TDG_VM_RD               7
#define TDG_VM_WR               8
#define TDG_VP_RD               9
#define TDG_VP_WR               10
#define TDG_SYS_RD              11
#define TDG_SYS_RDALL           12
#define TDG_MR_VERIFYREPORT     22
#define TDG_MEM_PAGE_ATTR_RD    23
#define TDG_MEM_PAGE_ATTR_WR    24
#define TDG_VP_ENTER            25
#define TDG_VP_INVEPT           26
#define TDG_VP_INVGLA           27

#define TDX_OPERAND_INVALID     0xc000010000000000ULL
#define OPERAND_RAX             0
#define OPERAND_RCX             1
#define OPERAND_RDX             2

/* Metadata fields. */
#define MD_CONFIG_FLAGS         0x9110000300000016ULL
#define MD_TD_CTLS              0x9110000300000017ULL
#define MD_FEATURE_PARAVIRT     0x9110000300000022ULL
#define TD_CTLS_ENUM_TOPOLOGY   (1ULL << 1)
#define TD_CTLS_VIRT_CPUID2     (1ULL << 2)
#define TD_CTLS_REDUCE_VE       (1ULL << 3)

/* TDG.VP.VMCALL's sub-functions, and what they return. */
#define VMCALL_MAP_GPA          0x10001
#define VMCALL_RETRY            1
#define VMCALL_INVALID_OPERAND  0x8000000000000000ULL
#define VMCALL_ALIGN_ERROR      0x8000000000000002ULL
#define VMCALL_UNSUPPORTED      0x8000000000000003ULL

struct tdcall_regs {
    uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
};

/* The last exception, with what the module says of a #VE. */
struct trap {
    int vector;                 /* -1: none */
    uint64_t error;
    uint64_t cr2;
    uint64_t rip;
    uint64_t next;              /* after a call that may not get far, or 0 */
    struct tdcall_regs ve;
};

extern struct trap trap;
extern uint64_t shared_bit;
extern unsigned int ncpus;
/* Leaves a #VE's information for the test to ask for. */
extern bool trap_keep_ve;
/* A test's own handler of NMIs and of the interrupts from 32 on. */
extern void (*irq_handler)(unsigned int vector);

#define BARRIER() asm volatile("" : : : "memory")

/* Runs INSN, which may fault: trap tells. */
#define TRY(insn, ...)                                                      \
    do {                                                                    \
        trap.vector = -1;                                                   \
        BARRIER();                                                          \
        asm volatile("1: " insn "\n2:\n"                                    \
                     ".pushsection .fixups, \"a\"\n"                        \
                     ".quad 1b, 2b\n"                                       \
                     ".popsection" __VA_ARGS__);                            \
        BARRIER();                                                          \
    } while (0)

void tdcall(struct tdcall_regs *regs);
/* A sub-function of the GHCI's, with its return code. */
uint64_t vmcall(uint64_t leaf, uint64_t r12, uint64_t r13, uint64_t r14,
                uint64_t r15, struct tdcall_regs *regs);

/* The vector of the exception, or -1. */
int rdmsr(uint32_t msr, uint64_t *val);
int wrmsr(uint32_t msr, uint64_t val);
int cpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4]);

uint64_t vm_rd(uint64_t field, uint64_t *val);
uint64_t vm_wr(uint64_t field, uint64_t val, uint64_t mask);

/* Counts a check, and prints it where it fails. */
bool check(const char *what, uint64_t got, uint64_t want);
/* That the last thing tried raised a #VE, by its exit reason and category. */
bool check_ve(const char *what, uint32_t reason, uint32_t category);

/* tdx-boot.S: the page directories of the first 4 GiB, and the stubs. */
extern uint64_t pd[], pd_shared[];
extern const char stubs[][16];

/* The instructions that may fault, and where to go on then: tdx.ld. */
struct fixup {
    uint64_t insn, next;
};

extern const struct fixup fixups_start[], fixups_end[];

/* What tdx-boot.S calls. */
struct frame;
void tdx_start(unsigned int index, uint64_t gpaw);
void trap_handler(struct frame *f);

/* The tests, on vCPU 0; the return value is the number of failures. */
int main(void);
/* The other vCPUs run this, which most tests leave empty. */
void main_ap(unsigned int index);

#endif
