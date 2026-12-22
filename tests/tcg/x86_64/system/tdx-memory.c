/*
 * A TD's memory: what is private, what is shared, and what a TD must not do
 * with either (Intel TDX Module Base Architecture Specification 348549-009,
 * 9.10 and 11.15; Intel Trust Domain CPU Architectural Extensions
 * 343754-003, 3.2)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

#define RAM             0x2000000ULL    /* that nothing accepted yet */
#define LAPIC           0xfee00000ULL
#define MIB             0x100000ULL

#define PTE_P           (1ULL << 0)
#define PTE_W           (1ULL << 1)
#define PTE_PS          (1ULL << 7)
#define PF_P            (1 << 0)
#define PF_W            (1 << 1)
#define PF_RSVD         (1 << 3)
#define PF_ID           (1 << 4)

#define ALREADY_ACCEPTED        0x00000b0a00000000ULL
#define SIZE_MISMATCH           0xc0000b0b00000000ULL

static uint64_t table[512] __attribute__((aligned(4096)));

static uint64_t accept(uint64_t gpa, unsigned int level)
{
    struct tdcall_regs r = { .rax = TDG_MEM_PAGE_ACCEPT, .rcx = gpa | level };

    tdcall(&r);
    return r.rax;
}

static uint64_t map_gpa(uint64_t gpa, uint64_t size, uint64_t *next)
{
    struct tdcall_regs r;
    uint64_t ret = vmcall(VMCALL_MAP_GPA, gpa, size, 0, 0, &r);

    if (next) {
        *next = r.r11;
    }
    return ret;
}

static uint8_t load(uint64_t addr)
{
    uint8_t val = 0;

    TRY("movb (%1), %0", : "+q"(val) : "r"(addr));
    return val;
}

static void store(uint64_t addr, uint8_t val)
{
    TRY("movb %0, (%1)", : : "q"(val), "r"(addr) : "memory");
}

/* Calls code at ADDR, or goes on where that faults. */
static void call(uint64_t addr)
{
    trap.vector = -1;
    BARRIER();
    asm volatile("lea 1f(%%rip), %%rax\n\t"
                 "mov %%rax, %0\n\t"
                 "call *%1\n"
                 "1:" : "=m"(trap.next) : "r"(addr) : "rax", "memory");
    trap.next = 0;
}

static void flush(uint64_t addr)
{
    asm volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

static void acceptance(void)
{
    uint8_t *p = (uint8_t *)RAM;
    struct tdcall_regs r = { .rax = TDG_MEM_PAGE_ATTR_RD, .rcx = RAM + 8 };

    tdcall(&r);
    check("ATTR.RD of a pending page", r.rax, 0);
    check("its mapping", r.rcx, RAM | 1ULL << 62);

    check("ACCEPT, level 2", accept(RAM, 2), TDX_OPERAND_INVALID | OPERAND_RCX);
    check("ACCEPT, reserved bits", accept(RAM | 8, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
    check("ACCEPT, alignment", accept(RAM + 4096, 1),
          TDX_OPERAND_INVALID | OPERAND_RCX);
    check("ACCEPT, shared", accept(RAM | shared_bit, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
    check("ACCEPT, past the GPA width", accept(shared_bit << 1, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
#ifndef HUGE_PAGES
    /* KVM maps a TD's private memory by 4 KiB alone. */
    check("ACCEPT of 2 MiB", accept(RAM, 1), SIZE_MISMATCH | 1);
#else
    check("ACCEPT of 2 MiB", accept(RAM + 2 * MIB, 1), 0);
    check("a part of them", accept(RAM + 2 * MIB + 4096, 0),
          ALREADY_ACCEPTED | 1);
    check("them again", accept(RAM + 2 * MIB, 1), ALREADY_ACCEPTED | 1);
#endif
    check("ACCEPT", accept(RAM, 0), 0);
    check("ACCEPT again", accept(RAM, 0), ALREADY_ACCEPTED);
    check("ACCEPT of 2 MiB, some accepted", accept(RAM, 1), SIZE_MISMATCH | 1);
    check("an accepted page", p[0] | p[4095], 0);
    r = (struct tdcall_regs) { .rax = TDG_MEM_PAGE_ATTR_RD, .rcx = RAM };
    tdcall(&r);
    check("ATTR.RD", r.rcx, RAM);
}

static void conversion(void)
{
    /* volatile, as the host changes what is there */
    volatile uint8_t *private = (uint8_t *)RAM;
    /* volatile, as above */
    volatile uint8_t *shared = (uint8_t *)(SHARED_BASE + RAM);
    uint64_t next;

    *private = 0x5a;
    check("MapGPA, alignment", map_gpa(RAM + 1, 4096, &next),
          VMCALL_ALIGN_ERROR);
    check("where MapGPA failed", next, RAM + 1);
    check("MapGPA, no size", map_gpa(RAM, 0, NULL), VMCALL_INVALID_OPERAND);
    check("MapGPA past the shared bit", map_gpa(shared_bit - 4096, 8192, NULL),
          VMCALL_INVALID_OPERAND);
    check("MapGPA", map_gpa(RAM | shared_bit, 4096, NULL), 0);
    check("a page that became shared", *shared, 0);
    *shared = 0xa5;
    check("MapGPA back", map_gpa(RAM, 4096, NULL), 0);
    check("ACCEPT", accept(RAM, 0), 0);
    check("the page, private again", *private, 0);
}

/*
 * The host has the TD ask again for what is left where an interrupt waits
 * (KVM's tdx_complete_vmcall_map_gpa()).
 */
static unsigned int irqs;

static void irq(unsigned int vector)
{
    irqs++;
    wrmsr(0x80b, 0);
}

static void retry(void)
{
    uint64_t next = 0, start = (RAM + 16 * MIB) | shared_bit;

    irq_handler = irq;
    /* The host's local APIC has the spurious vector's register. */
    check("the APIC", vmcall(EXIT_WRMSR, 0x80f, 0x1ff, 0, 0, NULL), 0);
    wrmsr(0x83f, 0x40);
    check("MapGPA with an interrupt", map_gpa(start, 5 * MIB, &next),
          VMCALL_RETRY);
    check("where to go on", next, start + 2 * MIB);
    asm volatile("sti; nop; cli");
    check("the interrupt", irqs, 1);
    check("MapGPA goes on", map_gpa(next, 3 * MIB, NULL), 0);
    store(SHARED_BASE + RAM + 21 * MIB - 1, 1);
    check("the last page", trap.vector, -1);
}

static void shared_rules(void)
{
    uint64_t linear = RAM + 4 * MIB, *pde = &pd[linear >> 21], old = *pde;
    uint64_t cr3;

    /* No fetch from shared memory, whatever the page tables say. */
    check("MapGPA", map_gpa((RAM + 8 * MIB) | shared_bit, 4096, NULL), 0);
    store(SHARED_BASE + RAM + 8 * MIB, 0xc3);
    call(SHARED_BASE + RAM + 8 * MIB);
    check("a fetch from shared memory", trap.vector, VEC_PF);
    check("its error code", trap.error, PF_P | PF_ID);
    check("its CR2", trap.cr2, SHARED_BASE + RAM + 8 * MIB);

    /* No page table in shared memory, though the last level maps it. */
    for (int i = 0; i < 512; i++) {
        table[i] = (linear + i * 4096ULL) | shared_bit | PTE_P | PTE_W;
    }
    *pde = (uintptr_t)table | shared_bit | PTE_P | PTE_W;
    flush(linear);
    load(linear);
    check("a shared page table", trap.vector, VEC_PF);
    check("its error code", trap.error, PF_P | PF_RSVD);
    *pde = (uintptr_t)table | PTE_P | PTE_W;
    flush(linear);
    load(linear);
    check("a private page table", trap.vector, -1);

    /* Bits past the width of the guest's physical addresses. */
    *pde = linear | shared_bit << 1 | PTE_P | PTE_W | PTE_PS;
    if (shared_bit << 1 < 1ULL << 52) {
        flush(linear);
        load(linear);
        check("bits past GPAW", trap.vector, VEC_PF);
        check("their error code", trap.error, PF_P | PF_RSVD);
    }
    *pde = old;
    flush(linear);

    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    TRY("mov %0, %%cr3", : : "r"(cr3 | shared_bit) : "memory");
    check("a shared CR3", trap.vector, VEC_GP);
}

static void devices(void)
{
    /* No device answers but by the host. */
    load(SHARED_BASE + LAPIC);
    check_ve("a load from a device", EXIT_EPT, VE_ARCH);
    check("its qualification", trap.ve.rdx, 0x181);
    check("its linear address", trap.ve.r8, SHARED_BASE + LAPIC);
    check("its address", trap.ve.r9, LAPIC | shared_bit);
    store(SHARED_BASE + LAPIC, 0);
    check_ve("a store to a device", EXIT_EPT, VE_ARCH);
    check("its qualification", trap.ve.rdx, 0x182);
}

int main(void)
{
#ifdef PENDING_VE
    /* The first access to a page says that it is pending. */
    load(RAM + 0x123);
    check_ve("a pending page", EXIT_EPT, VE_PENDING);
    check("its address", trap.ve.r9, RAM + 0x123);
    check("its linear address", trap.ve.r8, RAM + 0x123);
    check("ACCEPT", accept(RAM, 0), 0);
    load(RAM + 0x123);
    check("the page", trap.vector, -1);
    return 0;
#endif
    acceptance();
    conversion();
    retry();
    shared_rules();
    devices();
    return 0;
}
