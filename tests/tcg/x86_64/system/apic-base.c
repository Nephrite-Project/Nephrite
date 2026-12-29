/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The local APIC's registers can be moved to any page below MAXPHYADDR (Intel
 * SDM 325462-093 Vol. 3A, 13.4.4 and 13.4.5), and the bits of IA32_APIC_BASE
 * from there on are reserved.  This runs with 46 bits of physical address.
 */
#include <stdint.h>
#include <minilib.h>

#define MSR_APIC_BASE 0x1b
#define APIC_BASE_FLAGS 0xfff

#define APIC_PAGE 0xfee00000ULL
#define HIGH_PAGE 0x480000000ULL
#define APIC_TPR 0x80

#define PAGE_ADDRESS 0xffffffffff000ULL
/* Present, writable, write-through, uncached, and of 1 GiB */
#define PDPTE_DEVICE 0x9b

#define VECTOR_GP 13

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint16_t attributes;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
};

static struct idt_entry idt[VECTOR_GP + 1];
uint32_t gp_count;

/* Counts a #GP, and goes on after the WRMSR that raised it */
asm(".pushsection .text\n"
    "gp_handler:\n"
    "    add $8, %rsp\n"
    "    addq $2, (%rsp)\n"
    "    incl gp_count(%rip)\n"
    "    iretq\n"
    ".popsection\n");

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;

    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t)hi << 32 | lo;
}

static void wrmsr(uint32_t msr, uint64_t val)
{
    asm volatile("wrmsr" : : "c"(msr), "a"((uint32_t)val),
                 "d"((uint32_t)(val >> 32)) : "memory");
}

static void catch_gp(void)
{
    uintptr_t handler;
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) idtr = { sizeof(idt) - 1, (uintptr_t)idt };
    uint16_t cs;

    asm("lea gp_handler(%%rip), %0" : "=r"(handler));
    asm("mov %%cs, %0" : "=r"(cs));
    idt[VECTOR_GP] = (struct idt_entry) {
        .offset_low = handler,
        .selector = cs,
        .attributes = 0x8e00,
        .offset_mid = handler >> 16,
        .offset_high = handler >> 32,
    };
    asm volatile("lidt %0" : : "m"(idtr));
}

static void map_high_page(void)
{
    uint64_t cr3;
    uint64_t *pml4, *pdpt;

    asm("mov %%cr3, %0" : "=r"(cr3));
    pml4 = (uint64_t *)(uintptr_t)(cr3 & PAGE_ADDRESS);
    pdpt = (uint64_t *)(uintptr_t)(pml4[0] & PAGE_ADDRESS);
    pdpt[HIGH_PAGE >> 30] = HIGH_PAGE | PDPTE_DEVICE;
    asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

/* volatile, as the registers are a device's */
static volatile uint32_t *tpr_at(uint64_t page)
{
    /* volatile, as above */
    return (volatile uint32_t *)(uintptr_t)(page + APIC_TPR);
}

static int check(const char *what, uint64_t got, uint64_t want)
{
    ml_printf("%s: %lx, expected %lx\n", what, got, want);
    return got != want;
}

int main(void)
{
    uint64_t flags = rdmsr(MSR_APIC_BASE) & APIC_BASE_FLAGS;
    int errors = 0;

    catch_gp();
    map_high_page();
    *tpr_at(APIC_PAGE) = 0x20;

    wrmsr(MSR_APIC_BASE, HIGH_PAGE | flags);
    errors += check("#GP for a base above 4 GiB", gp_count, 0);
    errors += check("IA32_APIC_BASE", rdmsr(MSR_APIC_BASE), HIGH_PAGE | flags);
    errors += check("TPR at the new base", *tpr_at(HIGH_PAGE), 0x20);
    *tpr_at(HIGH_PAGE) = 0x30;
    *tpr_at(APIC_PAGE) = 0x40;
    errors += check("TPR after writes to both", *tpr_at(HIGH_PAGE), 0x30);

    wrmsr(MSR_APIC_BASE, 1ULL << 46 | flags);
    errors += check("#GP for a base from MAXPHYADDR on", gp_count, 1);
    errors += check("IA32_APIC_BASE after that", rdmsr(MSR_APIC_BASE),
                    HIGH_PAGE | flags);

    wrmsr(MSR_APIC_BASE, APIC_PAGE | flags);
    errors += check("TPR back at the default base", *tpr_at(APIC_PAGE), 0x30);

    return errors != 0;
}
