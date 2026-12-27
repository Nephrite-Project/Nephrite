/*
 * What the tests that run as a TD share
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

struct trap trap;
uint64_t shared_bit;
unsigned int ncpus;
bool trap_keep_ve;
void (*irq_handler)(unsigned int vector);

static unsigned int checks, failures;

struct frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t vector, error;
    uint64_t rip, cs, rflags, rsp, ss;
};

struct gate {
    uint16_t offset0, selector, type, offset1;
    uint32_t offset2, reserved;
};

static struct gate idt[256];

uint64_t vmcall(uint64_t leaf, uint64_t r12, uint64_t r13, uint64_t r14,
                uint64_t r15, struct tdcall_regs *regs)
{
    struct tdcall_regs own;

    regs = regs ?: &own;
    *regs = (struct tdcall_regs) {
        .rcx = 0xfc00,          /* R10 to R15 */
        .r11 = leaf,
        .r12 = r12,
        .r13 = r13,
        .r14 = r14,
        .r15 = r15,
    };
    tdcall(regs);
    return regs->r10;
}

void __sys_outc(char c)
{
    vmcall(EXIT_IO, 1, 1, 0xe9, (uint8_t)c, NULL);
}

static void done(int status)
{
    if (status) {
        vmcall(EXIT_IO, 2, 1, 0xf4, status, NULL);      /* isa-debug-exit */
    }
    /*
     * ACPI's S5, by the PM1 control register, once the ICH9 decodes its
     * ports at 600H: a reset, which a triple fault is, never ends the test.
     */
    vmcall(EXIT_IO, 4, 1, 0xcf8, 0x8000f840, NULL);
    vmcall(EXIT_IO, 4, 1, 0xcfc, 0x601, NULL);
    vmcall(EXIT_IO, 4, 1, 0xcf8, 0x8000f844, NULL);
    vmcall(EXIT_IO, 1, 1, 0xcfc, 0x80, NULL);
    vmcall(EXIT_IO, 2, 1, 0x604, 0x2000, NULL);
    for (;;) {
        asm volatile("pause");
    }
}

void trap_handler(struct frame *f)
{
    if (f->vector >= 32 || f->vector == VEC_NMI) {
        irq_handler(f->vector);
        return;
    }
    trap.vector = f->vector;
    trap.error = f->error;
    trap.rip = f->rip;
    asm volatile("mov %%cr2, %0" : "=r"(trap.cr2));
    trap.ve = (struct tdcall_regs) { .rax = TDG_VP_VEINFO_GET | 1 << 16 };
    if (f->vector == VEC_VE && !trap_keep_ve) {
        tdcall(&trap.ve);
    }
    /* The target of a call cannot be fetched: back to after the call. */
    if (trap.next && f->rip == trap.cr2) {
        f->rip = trap.next;
        f->rsp += 8;
        return;
    }
    for (const struct fixup *x = fixups_start; x < fixups_end; x++) {
        if (f->rip == x->insn || f->rip == x->next) {
            f->rip = x->next;
            return;
        }
    }
    ml_printf("Unexpected exception %ld, error %lx, RIP %lx, CR2 %lx\n",
              f->vector, f->error, f->rip, trap.cr2);
    done(2);
}

int rdmsr(uint32_t msr, uint64_t *val)
{
    uint32_t lo = 0, hi = 0;

    TRY("rdmsr", : "+a"(lo), "+d"(hi) : "c"(msr) : "memory");
    *val = (uint64_t)hi << 32 | lo;
    return trap.vector;
}

int wrmsr(uint32_t msr, uint64_t val)
{
    TRY("wrmsr", : : "c"(msr), "a"((uint32_t)val), "d"((uint32_t)(val >> 32))
        : "memory");
    return trap.vector;
}

int cpuid(uint32_t leaf, uint32_t subleaf, uint32_t r[4])
{
    r[0] = leaf;
    r[2] = subleaf;
    TRY("cpuid", : "+a"(r[0]), "=b"(r[1]), "+c"(r[2]), "=d"(r[3]) : :
        "memory");
    return trap.vector;
}

uint64_t vm_rd(uint64_t field, uint64_t *val)
{
    struct tdcall_regs r = { .rax = TDG_VM_RD, .rdx = field };

    tdcall(&r);
    *val = r.r8;
    return r.rax;
}

uint64_t vm_wr(uint64_t field, uint64_t val, uint64_t mask)
{
    struct tdcall_regs r = {
        .rax = TDG_VM_WR, .rdx = field, .r8 = val, .r9 = mask,
    };

    tdcall(&r);
    return r.rax;
}

bool check(const char *what, uint64_t got, uint64_t want)
{
    checks++;
    if (got == want) {
        return true;
    }
    failures++;
    ml_printf("FAIL %s: %lx, expected %lx\n", what, got, want);
    return false;
}

bool check_ve(const char *what, uint32_t reason, uint32_t category)
{
    if (!check(what, trap.vector, VEC_VE)) {
        return false;
    }
    return check(what, trap.ve.rcx, (uint64_t)category << 32 | reason);
}

__attribute__((weak)) void main_ap(unsigned int index)
{
}

void tdx_start(unsigned int index, uint64_t gpaw)
{
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) idtr = { sizeof(idt) - 1, (uintptr_t)idt };
    struct tdcall_regs info = { .rax = TDG_VP_INFO };

    if (!index) {
        for (int i = 0; i < 256; i++) {
            uint64_t stub = (uintptr_t)stubs[i];

            idt[i] = (struct gate) {
                .offset0 = stub,
                .selector = 0x18,
                .type = 0x8e00,
                .offset1 = stub >> 16,
                .offset2 = stub >> 32,
            };
        }
        shared_bit = 1ULL << (gpaw - 1);
        tdcall(&info);
        ncpus = (uint32_t)info.r8;
    }
    asm volatile("lidt %0" : : "m"(idtr));
    if (index) {
        main_ap(index);
        return;
    }
    main();
    ml_printf("%d checks, %d failed\n", checks, failures);
    done(failures ? 1 : 0);
}
