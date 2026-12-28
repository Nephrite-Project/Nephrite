/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What a guest under a paravisor finds: CPUID that says so, EFER.NXE that a TD
 * cannot clear (354807-007US, Table 23.2), no MTRRs, and devices also at
 * addresses with the bit that marks shared memory, but for those that the
 * paravisor emulates. With PRIVATE_ACCESS, it reads its own memory at such an
 * address, which stops it.
 */
#include <stdbool.h>
#include <stdint.h>
#include <minilib.h>

#define MSR_MTRRCAP 0xfe
#define MSR_MTRR_PHYS_BASE0 0x200
#define MSR_MTRR_DEF_TYPE 0x2ff
#define MSR_EFER 0xc0000080
#define EFER_NXE (1 << 11)
#define EFER_SVME (1 << 12)

#define SHARED_BIT 47
#define PAGE_1G 0x40000000ULL
/* What PML4's second entry maps, which is the test's. */
#define WINDOW (1ULL << 39)

#define HPET 0xfed00000
#define IO_APIC 0xfec00000

static uint64_t window_pdpt[512] __attribute__((aligned(4096)));
static struct {
    uint16_t offset0, selector, flags, offset1;
    uint32_t offset2, zero;
} idt[32];

/* In a #GP(0) handler: the instruction's length is 2, as WRMSR's is. */
extern char gp_entry[];
asm(".text\n"
    "gp_entry:\n"
    "    addq $8, %rsp\n"
    "    addq $2, (%rsp)\n"
    "    incl gp_count(%rip)\n"
    "    iretq\n");
int gp_count;

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;

    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

/* Whether it raised #GP. */
static bool wrmsr(uint32_t msr, uint64_t val)
{
    int before = gp_count;

    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)val),
                 "d"((uint32_t)(val >> 32)) : "memory");
    return gp_count != before;
}

static int check(const char *what, uint64_t got, uint64_t want)
{
    ml_printf("%s: %lx, expected %lx\n", what, got, want);
    return got != want;
}

static int check_cpuid(uint32_t leaf, uint32_t want_eax, uint32_t want_ebx)
{
    uint32_t eax, ebx, ecx, edx;

    asm volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                 : "a"(leaf), "c"(0));
    return check("CPUID EAX", eax, want_eax) |
           check("CPUID EBX", ebx, want_ebx);
}

static void set_up(void)
{
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) idtr = { sizeof(idt) - 1, (uintptr_t)idt };
    uint64_t handler = (uintptr_t)gp_entry;
    uint64_t *pml4;

    idt[13].offset0 = handler;
    idt[13].selector = 8;
    idt[13].flags = 0x8e00;
    idt[13].offset1 = handler >> 16;
    idt[13].offset2 = handler >> 32;
    asm volatile("lidt %0" : : "m"(idtr));

    asm volatile("mov %%cr3, %0" : "=r"(pml4));
    for (uint64_t i = 0; i < 4; i++) {
        window_pdpt[i] = 1ULL << SHARED_BIT | i * PAGE_1G | 0x83;
    }
    pml4[1] = (uintptr_t)window_pdpt | 3;
    asm volatile("mov %0, %%cr3" : : "r"(pml4) : "memory");
}

/* volatile, as the memory may be a device's */
static uint32_t read_at(uint64_t address)
{
    /* volatile, as above */
    return *(volatile uint32_t *)address;
}

int main(void)
{
    int errors = 0;
    uint64_t efer;

    set_up();
#ifdef PRIVATE_ACCESS
    ml_printf("own memory: %x\n", read_at(WINDOW + (uintptr_t)window_pdpt));
    return 1;
#endif

    errors += check_cpuid(0x40000000, 0x4000000c, 0x7263694d);
    errors += check_cpuid(0x40000001, 0x31237648, 0);
    errors += check_cpuid(0x40000003, 0, 1 << 22);
#ifdef TDX
    errors += check_cpuid(0x4000000c, 1, SHARED_BIT << 6 | 1 << 5 | 3);
#else
    errors += check_cpuid(0x4000000c, 1, SHARED_BIT << 6 | 1 << 5 | 2);
#endif

    efer = rdmsr(MSR_EFER);
#ifdef TDX
    errors += check("EFER.NXE, before", !!(efer & EFER_NXE), 1);
    errors += check("#GP without NXE", wrmsr(MSR_EFER, efer & ~EFER_NXE), 1);
    errors += check("EFER, after", rdmsr(MSR_EFER), efer);
#else
    errors += check("EFER.SVME", !!(efer & EFER_SVME), 1);
    errors += check("#GP without SVME",
                    wrmsr(MSR_EFER, (efer & ~EFER_SVME) | EFER_NXE), 0);
    errors += check("EFER, after", rdmsr(MSR_EFER), efer | EFER_NXE);
#endif

    errors += check("MTRRcap", rdmsr(MSR_MTRRCAP), 0x400);
    errors += check("#GP, MTRRphysBase0", wrmsr(MSR_MTRR_PHYS_BASE0, 6), 0);
    errors += check("MTRRphysBase0", rdmsr(MSR_MTRR_PHYS_BASE0), 0);
    errors += check("#GP, MTRRdefType", wrmsr(MSR_MTRR_DEF_TYPE, 0xc06), 0);
    errors += check("MTRRdefType", rdmsr(MSR_MTRR_DEF_TYPE), 0);

    errors += check("HPET", read_at(WINDOW + HPET), read_at(HPET));
    errors += check("HPET is there", read_at(HPET) >> 16, 0x8086);
    errors += check("I/O APIC, private", read_at(IO_APIC), 0);
    errors += check("I/O APIC, shared", read_at(WINDOW + IO_APIC), 0xffffffff);

    return errors != 0;
}
