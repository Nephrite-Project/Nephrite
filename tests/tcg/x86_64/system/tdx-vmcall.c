/*
 * TDG.VP.VMCALL: the registers that it passes on (Intel TDX Module
 * Application Binary Interface Reference Specification 348551-009, 5.6.26),
 * and what the host answers, which is what Linux 7.3's KVM does, by the
 * Guest-Host Communication Interface 348552-007
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

/* The second vCPU counts for as long as it runs; volatile, as both use it. */
static volatile unsigned int alive;

void main_ap(unsigned int index)
{
    if (index != 1) {
        return;
    }
    for (;;) {
        alive++;
        asm volatile("pause");
    }
}

static void registers(void)
{
    static const uint64_t reserved[] = {
        1 << 0, 1 << 1, 1 << 4, 1 << 5, 1ULL << 32, 1ULL << 63,
    };
    struct tdcall_regs r;

    for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
        r = (struct tdcall_regs) {
            .rcx = 0xfc00 | reserved[i], .r11 = EXIT_CPUID,
        };
        tdcall(&r);
        if (!check("a reserved register", r.rax,
                   TDX_OPERAND_INVALID | OPERAND_RCX)) {
            ml_printf("  of RCX %lx\n", reserved[i]);
        }
        check("its R11", r.r11, EXIT_CPUID);
    }

    /* A register that is not passed on is 0 to the host, and stays. */
    r = (struct tdcall_regs) {
        .rcx = 0x0c00, .rdx = 1, .rbx = 2, .rbp = 3, .rsi = 4, .rdi = 5,
        .r8 = 6, .r9 = 7, .r11 = EXIT_CPUID, .r12 = 1, .r13 = 9, .r14 = 10,
        .r15 = 11,
    };
    tdcall(&r);
    check("CPUID, not passed on", r.rax, 0);
    check("RCX", r.rcx, 0x0c00);
    check("R12", r.r12, 1);
    check("R13", r.r13, 9);
    check("R14", r.r14, 10);
    check("R15", r.r15, 11);
    check("RBP", r.rbp, 3);
    r.rcx = 0xfc00;
    r.r12 = 0x40000000;
    r.r13 = 0;
    r.r11 = EXIT_CPUID;
    r.r10 = 0;
    tdcall(&r);
    check("CPUID, passed on", r.r13, 0x4b4d564b);       /* "KVMK" */
    /* The return code is a register like the others. */
    r = (struct tdcall_regs) { .rcx = 0x0800, .r10 = 0x55, .r11 = 0x12345 };
    tdcall(&r);
    check("R10, not passed on", r.r10, 0x55);
}

static void leaves(void)
{
    struct tdcall_regs r;

    check("Instruction.WBINVD", vmcall(EXIT_WBINVD, 0, 0, 0, 0, NULL),
          VMCALL_UNSUPPORTED);
    check("Instruction.PCONFIG", vmcall(65, 0, 0, 0, 0, NULL),
          VMCALL_UNSUPPORTED);
    check("Service", vmcall(0x10005, 0, 0, 0, 0, NULL), VMCALL_UNSUPPORTED);
    check("GetTdVmCallInfo", vmcall(0x10000, 1, 0, 0, 0, &r), 0);
    check("its sub-functions", r.r11, 2);
    check("its instructions", r.r12, 0);
    check("GetTdVmCallInfo 2", vmcall(0x10000, 2, 0, 0, 0, NULL),
          VMCALL_INVALID_OPERAND);
    check("the notification's vector", vmcall(0x10004, 31, 0, 0, 0, NULL),
          VMCALL_INVALID_OPERAND);
    check("IO of 8 bytes", vmcall(EXIT_IO, 8, 0, 0x80, 0, NULL),
          VMCALL_INVALID_OPERAND);
    check("IO, direction 2", vmcall(EXIT_IO, 1, 2, 0x80, 0, NULL),
          VMCALL_INVALID_OPERAND);
    check("MMIO, private", vmcall(EXIT_EPT, 4, 0, 0xfed00000, 0, NULL),
          VMCALL_INVALID_OPERAND);
    check("MMIO of 3 bytes", vmcall(EXIT_EPT, 3, 0, 0xfed00000 | shared_bit,
                                    0, NULL), VMCALL_INVALID_OPERAND);
    check("MMIO", vmcall(EXIT_EPT, 4, 0, 0xfed00000 | shared_bit, 0, &r), 0);
}

static void msrs(void)
{
    /* IA32_APIC_BASE, EFER, the MTRRs' default, the x2APIC's version, LVT. */
    static const uint32_t rd[] = {
        0x1b, 0x3a, 0x8b, 0xce, 0xfe, 0x10a, 0x1a0, 0x200, 0x277, 0x2ff,
        0xc0000080, 0x802, 0x803, 0x80f, 0x832, 0x838, 0x839, 0x83e,
    };
    /* What the processor virtualises, or KVM does not know of a TD. */
    static const uint32_t no_rd[] = {
        0x10, 0x48, 0x174, 0x808, 0x80a, 0x80b, 0x810, 0x827, 0x83a, 0x83f,
        0xda0, 0xc0000081, 0xc0000100,
    };
    static const uint32_t no_wr[] = { 0x1b, 0x3a, 0xc0000080, 0x808, 0x80b };
    struct tdcall_regs r;

    for (size_t i = 0; i < sizeof(rd) / sizeof(rd[0]); i++) {
        if (!check("RDMSR", vmcall(EXIT_RDMSR, rd[i], 0, 0, 0, NULL), 0)) {
            ml_printf("  of %x\n", rd[i]);
        }
    }
    for (size_t i = 0; i < sizeof(no_rd) / sizeof(no_rd[0]); i++) {
        if (!check("RDMSR", vmcall(EXIT_RDMSR, no_rd[i], 0, 0, 0, NULL),
                   VMCALL_INVALID_OPERAND)) {
            ml_printf("  of %x\n", no_rd[i]);
        }
    }
    for (size_t i = 0; i < sizeof(no_wr) / sizeof(no_wr[0]); i++) {
        if (!check("WRMSR", vmcall(EXIT_WRMSR, no_wr[i], 0, 0, 0, NULL),
                   VMCALL_INVALID_OPERAND)) {
            ml_printf("  of %x\n", no_wr[i]);
        }
    }
    /* The APIC is in x2APIC mode, which nothing can change. */
    vmcall(EXIT_RDMSR, 0x1b, 0, 0, 0, &r);
    check("IA32_APIC_BASE", r.r11, 0xfee00d00);
}

static unsigned int irqs, last_irq;

static void irq(unsigned int vector)
{
    irqs++;
    last_irq = vector;
    wrmsr(0x80b, 0);
}

/* Takes the interrupts that wait: how many. */
static unsigned int take_irqs(void)
{
    irqs = 0;
    asm volatile("sti; nop; nop; cli" : : : "memory");
    return irqs;
}

/*
 * The processor delivers no interrupt of a vector below 31 to a TD (Intel
 * Trust Domain CPU Architectural Extensions 343754-003, 3.2).
 */
static void low_vectors(void)
{
    uint64_t irr;

    irq_handler = irq;
    wrmsr(0x83f, 30);
    rdmsr(0x820, &irr);
    check("vector 30 in the IRR", irr, 1 << 30);
    check("vector 30", take_irqs(), 0);
    wrmsr(0x83f, 31);
    check("vector 31", take_irqs(), 1);
    check("the vector", last_irq, 31);
    check("vector 30 later", take_irqs(), 0);
}

#define IOAPIC          0xfec00000ULL
#define IOAPIC_EOI      0x40
#define HPET            0xfed00000ULL
#define HPET_CONFIG     0x010
#define HPET_STATUS     0x020
#define HPET_COUNTER    0x0f0
#define HPET_T0_CONFIG  0x100
#define HPET_T0_COMPARE 0x108
#define PIN             16
#define VECTOR          0x50

static uint32_t mmio_read(uint64_t addr)
{
    struct tdcall_regs r;

    vmcall(EXIT_EPT, 4, 0, addr | shared_bit, 0, &r);
    return r.r11;
}

static void mmio_write(uint64_t addr, uint32_t val)
{
    vmcall(EXIT_EPT, 4, 1, addr | shared_bit, val, NULL);
}

static uint32_t ioapic_read(uint32_t reg)
{
    mmio_write(IOAPIC, reg);
    return mmio_read(IOAPIC + 0x10);
}

static void ioapic_write(uint32_t reg, uint32_t val)
{
    mmio_write(IOAPIC, reg);
    mmio_write(IOAPIC + 0x10, val);
}

/* Has the HPET raise its line, until its status is cleared. */
static void hpet_raise(void)
{
    mmio_write(HPET + HPET_T0_COMPARE,
               mmio_read(HPET + HPET_COUNTER) + 100000);
    for (unsigned int i = 0; i < 10000000; i++) {
        if (mmio_read(HPET + HPET_STATUS) & 1) {
            return;
        }
    }
    check("the HPET", 0, 1);
}

/*
 * KVM does not learn of a TD's EOIs, so a level-triggered pin of the I/O APIC
 * interrupts once, and again after a write to the I/O APIC's EOI register.
 */
static void level_triggered(void)
{
    uint64_t tmr;

    ioapic_write(0x11 + 2 * PIN, 0);
    ioapic_write(0x10 + 2 * PIN, 1 << 15 | VECTOR);
    mmio_write(HPET + HPET_T0_CONFIG, PIN << 9 | 1 << 2 | 1 << 1);
    mmio_write(HPET + HPET_CONFIG, 1);

    hpet_raise();
    check("a level-triggered interrupt", take_irqs(), 1);
    check("the vector", last_irq, VECTOR);
    rdmsr(0x818 + VECTOR / 32, &tmr);
    check("the TMR", tmr, 0);
    check("the Remote IRR", ioapic_read(0x10 + 2 * PIN) >> 14 & 1, 1);
    mmio_write(HPET + HPET_STATUS, 1);

    hpet_raise();
    check("another one", take_irqs(), 0);
    mmio_write(IOAPIC + IOAPIC_EOI, VECTOR);
    check("another one after the I/O APIC's EOI", take_irqs(), 1);
    ioapic_write(0x10 + 2 * PIN, 1 << 16);
    mmio_write(HPET + HPET_CONFIG, 0);
}

static unsigned int nmis;

static void nmi(unsigned int vector)
{
    nmis += vector == VEC_NMI;
}

/* The module holds an NMI while a #VE's information waits to be read. */
static void held_nmi(void)
{
    struct tdcall_regs r = { .rax = TDG_VP_VEINFO_GET };

    irq_handler = nmi;
    trap_keep_ve = true;
    TRY("hlt");
    check("an NMI", vmcall(EXIT_WRMSR, 0x830, 0x4400, 0, 0, NULL), 0);
    for (unsigned int i = 0; i < 1000; i++) {
        asm volatile("pause");
    }
    BARRIER();
    check("the NMI before VEINFO.GET", nmis, 0);
    tdcall(&r);
    asm volatile("pause");
    BARRIER();
    check("the NMI after VEINFO.GET", nmis, 1);
    trap_keep_ve = false;
}

/* A TD's vCPUs get no INIT and no SMI: the second one goes on as it was. */
static void ipis(void)
{
    static const uint32_t icr[] = { 0x4500, 0x4601, 0x4200 };

    for (size_t i = 0; i < sizeof(icr) / sizeof(icr[0]); i++) {
        unsigned int before;
        bool runs = false;

        check("an IPI", vmcall(EXIT_WRMSR, 0x830, 1ULL << 32 | icr[i], 0, 0,
                               NULL), 0);
        for (unsigned int j = 0; j < 1000; j++) {
            asm volatile("pause");
        }
        before = alive;
        for (unsigned int j = 0; j < 100000000 && !runs; j++) {
            runs = alive - before > 1000;
            asm volatile("pause");
        }
        if (!check("the second vCPU", runs, true)) {
            ml_printf("  after ICR %x\n", icr[i]);
        }
    }
}

int main(void)
{
    registers();
    leaves();
    msrs();
    /* The host's local APIC has the spurious vector's register. */
    check("the APIC", vmcall(EXIT_WRMSR, 0x80f, 0x1ff, 0, 0, NULL), 0);
    low_vectors();
    level_triggered();
    held_nmi();
    if (ncpus > 1) {
        ipis();
    }
    return 0;
}
