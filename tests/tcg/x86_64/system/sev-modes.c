/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A SEV or SEV-ES guest's memory out of long mode (AMD64 Architecture
 * Programmer's Manual Volume 2, 24593 rev. 3.46, 15.34.4 and 15.34.5): all
 * accesses are private without paging and in 32-bit paging without PAE, whose
 * entries have no C-bit, while legacy PAE paging has it.
 */
#include "sev-lib.h"

#define SECRET              0x12345678

static uint32_t page[1024] __attribute__((aligned(4096)));
/* For PAE: PAGE is at its address with the C-bit, 2 MiB above it without. */
uint64_t modes_pdpt[4] __attribute__((aligned(4096)));
static uint64_t pae_pd[512] __attribute__((aligned(4096)));
static uint64_t pae_pt[512] __attribute__((aligned(4096)));
/* For 32-bit paging: 4 MiB pages. */
uint32_t modes_pd[1024] __attribute__((aligned(4096)));

/* What is at PAGE without paging, by PAE's two views, and by 32-bit paging. */
uint32_t modes_seen[4], modes_addr;
static uint64_t cr3;

/* Leaves long mode, looks at MODES_ADDR in each mode, and comes back. */
static void __attribute__((noinline)) modes_look(void)
{
    asm volatile("pushq $1f\n\t"
                 "movl $8, 4(%%rsp)\n\t"
                 "movq %%rsp, %%r8\n\t"
                 "ljmpl *(%%rsp)\n\t"
                 ".code32\n"
                 "1:\n\t"
                 "movl modes_addr, %%esi\n\t"
                 /* Without paging, and then without long mode. */
                 "movl %%cr0, %%eax\n\t"
                 "andl $0x7fffffff, %%eax\n\t"
                 "movl %%eax, %%cr0\n\t"
                 "movl $0xc0000080, %%ecx\n\t"
                 "rdmsr\n\t"
                 "andl $~0x100, %%eax\n\t"
                 "wrmsr\n\t"
                 "movl (%%esi), %%eax\n\t"
                 "movl %%eax, modes_seen\n\t"
                 /* PAE. */
                 "movl $modes_pdpt, %%eax\n\t"
                 "movl %%eax, %%cr3\n\t"
                 "movl %%cr0, %%eax\n\t"
                 "orl $0x80000000, %%eax\n\t"
                 "movl %%eax, %%cr0\n\t"
                 "movl (%%esi), %%eax\n\t"
                 "movl %%eax, modes_seen + 4\n\t"
                 "movl 0x200000(%%esi), %%eax\n\t"
                 "movl %%eax, modes_seen + 8\n\t"
                 "movl %%cr0, %%eax\n\t"
                 "andl $0x7fffffff, %%eax\n\t"
                 "movl %%eax, %%cr0\n\t"
                 /* 32-bit paging with 4 MiB pages. */
                 "movl %%cr4, %%edi\n\t"
                 "movl %%edi, %%eax\n\t"
                 "andl $~0x20, %%eax\n\t"
                 "orl $0x10, %%eax\n\t"
                 "movl %%eax, %%cr4\n\t"
                 "movl $modes_pd, %%eax\n\t"
                 "movl %%eax, %%cr3\n\t"
                 "movl %%cr0, %%eax\n\t"
                 "orl $0x80000000, %%eax\n\t"
                 "movl %%eax, %%cr0\n\t"
                 "movl (%%esi), %%eax\n\t"
                 "movl %%eax, modes_seen + 12\n\t"
                 /* Back. */
                 "movl %%cr0, %%eax\n\t"
                 "andl $0x7fffffff, %%eax\n\t"
                 "movl %%eax, %%cr0\n\t"
                 "movl %%edi, %%cr4\n\t"
                 "movl %%ebx, %%cr3\n\t"
                 "movl $0xc0000080, %%ecx\n\t"
                 "rdmsr\n\t"
                 "orl $0x100, %%eax\n\t"
                 "wrmsr\n\t"
                 "movl %%cr0, %%eax\n\t"
                 "orl $0x80000000, %%eax\n\t"
                 "movl %%eax, %%cr0\n\t"
                 "ljmpl $24, $2f\n\t"
                 ".code64\n"
                 "2:\n\t"
                 "addq $8, %%rsp"
                 : : "b"(cr3)
                 : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
                   "memory", "cc");
}

int main(void)
{
    uint32_t cipher;

    sev_init();
    asm volatile("movq %%cr3, %0" : "=r"(cr3));
    page[0] = SECRET;
    modes_addr = (uintptr_t)page;
    modes_pdpt[0] = (uintptr_t)pae_pd | SEV_C_BIT | 1;
    pae_pd[0] = (uintptr_t)pae_pt | SEV_C_BIT | 3;
    pae_pd[1] = 0x83;
    for (uint64_t i = 0; i < 512; i++) {
        pae_pt[i] = i << 12 | SEV_C_BIT | 3;
    }
    modes_pd[0] = 0x83;

    /* The ciphertext, as long mode has it without the C-bit. */
    sev_map((uintptr_t)page, false);
    /* volatile, to be read again */
    cipher = *(volatile uint32_t *)page;
    sev_map((uintptr_t)page, true);
    sev_check("ciphertext in long mode", cipher != SECRET, true);

    modes_look();
    sev_check("without paging", modes_seen[0], SECRET);
    sev_check("PAE paging with the C-bit", modes_seen[1], SECRET);
    sev_check("PAE paging without it", modes_seen[2], cipher);
    sev_check("32-bit paging", modes_seen[3], SECRET);
    return sev_errors != 0;
}
