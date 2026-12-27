/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Alternate Injection (AMD64 Architecture Programmer's Manual Volume 2, 24593
 * rev. 3.46, 15.36.16): VMPL0 injects events into VMPL1 by its VMSA, and gets
 * the hypervisor's events itself, by its doorbell page. ALT_BREAK spoils
 * VMPL1's VMSA for VMRUN: 1 with an event that cannot be injected, 2 with
 * Restricted Injection as well.
 */
#include "sev-lib.h"

#define EXIT_DOORBELL       0x80000014
#define EXIT_HV_TIMER       0x80000016
#define EXIT_RUN_VMPL       0x80000018

#define GHCB_MSR_RUN_VMPL   0x016

#define FEAT_SNP            (1 << 0)
#define FEAT_RESTRICTED     (1 << 3)
#define FEAT_ALTERNATE      (1 << 4)

#define INJECT_V            (1ULL << 31)
#define INJECT_EV           (1ULL << 11)
#define INJECT_EXCEPTION    (3ULL << 8)
#define INJECT_SOFT         (4ULL << 8)

#define V_IRQ               (1ULL << 8)
#define V_NMI               (1ULL << 11)
#define V_NMI_MASK          (1ULL << 12)
#define V_PRIO(prio)        ((uint64_t)(prio) << 16)
#define V_NMI_ENABLE        (1ULL << 26)
#define V_VECTOR(vector)    ((uint64_t)(vector) << 32)
#define V_BUSY              (1ULL << 63)

#define MSR_X2APIC_SVR      0x80f
#define MSR_X2APIC_EOI      0x80b
#define MSR_X2APIC_TPR      0x808

/* The vectors that the IDT has a gate for and no exception does. */
#define VECTOR_A            31
#define VECTOR_B            27

/* What VMPL1 asks for. */
enum { DONE, IRQ, NMI, NMI_MASKED, FAULT, WAIT };

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint8_t stack[8192] __attribute__((aligned(16)));

/* What VMPL1 saw, which VMPL0 prints. */
static struct {
    uint64_t first, irq_masked, irq_tpr, irq, irq_again;
    uint64_t nmi, nmi_masked, fault, fault_error, msr;
} seen;
/* volatile, as both VMPLs look at it */
static volatile uint32_t running, stop;

static uint64_t call(uint64_t what)
{
    sev_wrmsr(MSR_SEV_GHCB, GHCB_MSR_RUN_VMPL);
    asm volatile("rep; vmmcall" : "+a"(what) : : "memory");
    return what;
}

static void set_cr8(uint64_t val)
{
    asm volatile("movq %0, %%cr8" : : "r"(val));
}

static uint64_t open_interrupts(void)
{
    SEV_TRY("sti; nop; nop; nop", : : "memory");
    asm volatile("cli");
    return sev_exc.vector;
}

static void __attribute__((noreturn)) vmpl1_main(void)
{
    /* EVENTINJ comes before the first instruction, though IF is clear. */
    seen.first = sev_exc.vector;

    set_cr8(2);
    call(IRQ);
    SEV_TRY("nop", : : "memory");
    seen.irq_masked = sev_exc.vector;
    seen.irq_tpr = open_interrupts();
    set_cr8(1);
    seen.irq = open_interrupts();
    seen.irq_again = open_interrupts();
    set_cr8(0);

    /* It is taken after the VMGEXIT, and blocks others until IRET. */
    SEV_TRY("wrmsr; rep; vmmcall",
            : "a"(GHCB_MSR_RUN_VMPL), "d"(0), "c"(MSR_SEV_GHCB) : "memory");
    seen.nmi = sev_exc.vector;
    call(NMI_MASKED);
    SEV_TRY("wrmsr; rep; vmmcall",
            : "a"(GHCB_MSR_RUN_VMPL), "d"(0), "c"(MSR_SEV_GHCB) : "memory");
    seen.fault = sev_exc.vector;
    seen.fault_error = sev_exc.error;

    /* The x2APIC's MSRs are always the hypervisor's. */
    SEV_TRY("rdmsr", : "c"(MSR_X2APIC_TPR) : "rax", "rdx");
    seen.msr = sev_exc.error;

    /* The hypervisor's timer takes the vCPU away from here. */
    call(WAIT);
    running = 1;
    while (!stop) {
        asm volatile("pause");
    }
    call(DONE);
    for (;;) {
        asm volatile("hlt");
    }
}

static void run(void)
{
    sev_event(EXIT_RUN_VMPL, 1, 0, 0);
}

int main(void)
{
    /* volatile, as the hypervisor writes it */
    volatile uint16_t *pending = (volatile uint16_t *)SEV_FREE;
    uint64_t regs[4] = { 0x61, 0xb, 0x1000000, 0 };
    bool vnmi;

    sev_init();
    /* Virtual NMIs came with RMPQUERY. */
    vnmi = sev_cpuid(0x8000001f, 0) & 1 << 6;
    sev_page_state(SEV_FREE, false, false);
    sev_map(SEV_FREE, false);
    sev_event(EXIT_DOORBELL, 1, SEV_FREE, 0);
    sev_msr_event(MSR_X2APIC_SVR, 0x1ff);

    sev_vmsa_init(vmsa, vmpl1_main, stack + sizeof(stack));
    vmsa[VMSA_VMPL] |= 1 << 16;
    vmsa[VMSA_FEATURES] = FEAT_SNP | FEAT_ALTERNATE;
    vmsa[VMSA_EVENTINJ] = INJECT_V | VECTOR_A;
#if defined(ALT_BREAK) && ALT_BREAK == 1
    vmsa[VMSA_EVENTINJ] = INJECT_V | INJECT_SOFT | VECTOR_A;
#elif defined(ALT_BREAK) && ALT_BREAK == 2
    vmsa[VMSA_FEATURES] |= FEAT_RESTRICTED;
#endif
    for (uint64_t page = 0x20000; page < 0x60000; page += 0x1000) {
        if (page != (uintptr_t)vmsa) {
            sev_rmpadjust(page, 1, RMP_RWX);
        }
    }
    sev_rmpadjust(0xfffff000, 1, RMP_READ);
    sev_check("RMPADJUST", sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);
    if (sev_ap_create(vmsa, 0, 1)) {
        ml_printf("Alternate Injection is not allowed\n");
        return 1;
    }

    /* A VMSA that is busy does not run, and this goes on at once. */
    vmsa[VMSA_VINTR_CTRL] = V_BUSY;
    run();
    sev_check("a busy VMSA", vmsa[VMSA_EXITCODE], 0);
    vmsa[VMSA_VINTR_CTRL] = 0;

    /* The event's handler returns to where the fixup says. */
    sev_exc.vector = -1;
    sev_fixup = (uintptr_t)vmpl1_main;
    run();
    sev_check("EVENTINJ", seen.first, VECTOR_A);
    sev_check("it is no longer valid", vmsa[VMSA_EVENTINJ] & INJECT_V, 0);
    sev_check("VMPL1 asks for an interrupt", vmsa[VMSA_RAX], IRQ);
    sev_check("V_TPR", vmsa[VMSA_VINTR_CTRL] & 0xf, 2);
    vmsa[VMSA_VINTR_CTRL] |= V_IRQ | V_PRIO(2) | V_VECTOR(VECTOR_B);

    run();
    sev_check("V_IRQ with IF clear", seen.irq_masked, -1);
    sev_check("V_IRQ below V_TPR", seen.irq_tpr, -1);
    sev_check("V_IRQ", seen.irq, VECTOR_B);
    sev_check("once", seen.irq_again, -1);
    sev_check("V_IRQ is no longer set", vmsa[VMSA_VINTR_CTRL] & V_IRQ, 0);
    vmsa[VMSA_VINTR_CTRL] |= V_NMI | V_NMI_ENABLE;

    run();
    /* A processor without virtual NMIs leaves it. */
    sev_check("V_NMI", seen.nmi, vnmi ? 2 : -1);
    sev_check("V_NMI after it",
              vmsa[VMSA_VINTR_CTRL] & (V_NMI | V_NMI_MASK), 0);
    vmsa[VMSA_VINTR_CTRL] &= ~V_NMI_ENABLE;

    run();
    vmsa[VMSA_EVENTINJ] = INJECT_V | INJECT_EV | INJECT_EXCEPTION | EXC_GP |
                          0x1234ULL << 32;
    run();
    sev_check("an exception", seen.fault, EXC_GP);
    sev_check("its error code", seen.fault_error, 0x1234);
    sev_check("an MSR of the x2APIC", seen.msr, 0x7c);

    /* The hypervisor's own events reach VMPL0, whatever runs. */
    sev_event_regs(EXIT_HV_TIMER, 0, 7, regs);
    while (!*pending) {
        run();
    }
    sev_check("VMPL1 ran", running, 1);
    sev_check("#HV at VMPL0", sev_hv_count, 1);
    sev_check("its reason", __atomic_exchange_n(pending, 0, __ATOMIC_SEQ_CST),
              1 << 15 | 0x61);
    sev_check("the exit code of VMPL1", vmsa[VMSA_EXITCODE], 0x60);
    regs[0] = 1 << 16;
    sev_event_regs(EXIT_HV_TIMER, 0, 1, regs);
    sev_msr_event(MSR_X2APIC_EOI, 0);
    stop = 1;
    run();
    sev_check("VMPL1 goes on after it", vmsa[VMSA_RAX], DONE);
    return sev_errors != 0;
}
