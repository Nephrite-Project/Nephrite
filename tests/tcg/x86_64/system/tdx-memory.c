/*
 * A TD's memory: what is private, what is shared, and what a TD must not do
 * with either (Intel TDX Module Base Architecture Specification 348549-009,
 * 9.10 and 11.15)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

#define RAM             0x2000000ULL    /* that nothing accepted yet */
#define LAPIC           0xfee00000ULL
#define MIB             0x100000ULL

#define ALREADY_ACCEPTED        0x00000b0a00000000ULL
#define SIZE_MISMATCH           0xc0000b0b00000000ULL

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
    check("ACCEPT", accept(RAM, 0), 0);
    check("ACCEPT again", accept(RAM, 0), ALREADY_ACCEPTED);
    check("ACCEPT of 2 MiB, some accepted", accept(RAM, 1), SIZE_MISMATCH | 1);
    check("ACCEPT of 2 MiB", accept(RAM + 2 * MIB, 1), 0);
    check("a part of them", accept(RAM + 2 * MIB + 4096, 0),
          ALREADY_ACCEPTED | 1);
    check("them again", accept(RAM + 2 * MIB, 1), ALREADY_ACCEPTED | 1);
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
    devices();
    return 0;
}
