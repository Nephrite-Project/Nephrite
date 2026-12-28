/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The local APIC that each VMPL of a vCPU has, and what the hypervisor runs by
 * them, which the documents leave to it: docs/system/i386/confidential-tcg.rst
 * says what it does here. VMPL0 has Restricted Injection or not, and VMPL1 has
 * not. DEVICE_VMPL is the one that the user has a device's interrupt go to:
 * without it, that is VMPL0 until VMPL1 enables its APIC.
 */
#include "sev-lib.h"

#ifdef DEVICE_VMPL
#define FIRST_DEVICE_VMPL   DEVICE_VMPL
#else
#define FIRST_DEVICE_VMPL   0
#define DEVICE_VMPL         1
#endif

#define EXIT_IOIO           0x7b
#define EXIT_MSR            0x7c
#define EXIT_AP_CREATION    0x80000013
#define EXIT_DOORBELL       0x80000014

#define GHCB_MSR_REG_GPA    0x012
#define GHCB_MSR_RUN_VMPL   0x016

#define FEAT_RESTRICTED     (1 << 3)

/* Shared pages: the GHCB of VMPL1, the doorbell page, and the APs' GHCB. */
#define VMPL1_GHCB          SEV_FREE
#define DOORBELL            (SEV_FREE + 0x1000)
#define AP_GHCB             (SEV_FREE + 0x2000)

#define MSR_APIC_BASE       0x1b
#define MSR_X2APIC          0x800
#define APIC                0xfee00000ULL
#define APIC_EOI            0x0b0
#define APIC_SVR            0x0f0
#define APIC_ICR            0x300
#define APIC_ICR_HIGH       0x310
#define APIC_LVT_TIMER      0x320
#define APIC_TIMER_INITIAL  0x380
#define APIC_TIMER_DIVIDE   0x3e0
#define ICR_SELF            (1 << 18)
#define ICR_INIT            0x4500
#define ICR_SIPI            0x4608

#define IOAPIC              0xfec00000ULL
/* The I/O APIC's pin that the PIT is at. */
#define IOAPIC_PIT          2

/* About 1 ms of the APIC's timer. */
#define MS                  1000000

/* The vectors that the IDT has a gate for and no exception does. */
#define VECTOR_A            31
#define VECTOR_B            27

/* What VMPL0 tells VMPL1 to do for a while longer, by STOP. */
#define SPIN_ON             2

/* What VMPL1 calls VMPL0 for. */
enum { READY = 0x100, SPUN, WOKEN, INTERRUPTED, DEVICE, DONE };

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint64_t ap_vmsa[512] __attribute__((aligned(4096)));
static uint64_t ap0_vmsa[512] __attribute__((aligned(4096)));
static uint8_t stack[8192] __attribute__((aligned(16)));
static uint8_t ap_stack[4096] __attribute__((aligned(16)));
static uint8_t ap0_stack[4096] __attribute__((aligned(16)));

static bool restricted;
/* volatile, as another VMPL or vCPU writes them */
static volatile uint32_t spinning, stop, woken, ap_state, ap0_wakes;
/* volatile, as the hypervisor writes it */
static volatile uint16_t *const doorbell = (uint16_t *)DOORBELL;

static uint64_t get_cr8(void)
{
    uint64_t val;

    asm volatile("movq %%cr8, %0" : "=r"(val));
    return val;
}

static void set_cr8(uint64_t val)
{
    asm volatile("movq %0, %%cr8" : : "r"(val));
}

static uint64_t rdmsr_event(uint32_t msr)
{
    uint64_t regs[4] = { 0, 0, msr, 0 };

    sev_event_regs(EXIT_MSR, 0, 0, regs);
    return regs[3] << 32 | (uint32_t)regs[0];
}

/* VMPL1 has its APIC in xAPIC mode, and VMPL0 where it is not restricted. */
static uint32_t apic_read(uint32_t reg)
{
    return sev_mmio_read(APIC + reg, 4);
}

static void apic_write(uint32_t reg, uint32_t val)
{
    sev_mmio_write(APIC + reg, 4, val);
}

static void apic_timer(uint8_t vector, uint32_t count)
{
    apic_write(APIC_LVT_TIMER, vector);
    apic_write(APIC_TIMER_DIVIDE, 0xb);
    apic_write(APIC_TIMER_INITIAL, count);
}

/* VMPL0's APIC, by either interface. */
static void vmpl0_write(uint32_t reg, uint32_t val)
{
    if (restricted) {
        sev_msr_event(MSR_X2APIC + (reg >> 4), val);
    } else {
        apic_write(reg, val);
    }
}

static void vmpl0_timer(uint8_t vector, uint32_t count)
{
    vmpl0_write(APIC_LVT_TIMER, vector);
    vmpl0_write(APIC_TIMER_DIVIDE, 0xb);
    vmpl0_write(APIC_TIMER_INITIAL, count);
}

/* What VMPL0 finds in its doorbell page, whose interrupt it ends. */
static uint8_t vmpl0_take(void)
{
    uint8_t vector = __atomic_exchange_n(doorbell, 0, __ATOMIC_SEQ_CST);

    if (vector) {
        vmpl0_write(APIC_EOI, 0);
    }
    return vector;
}

/* The vector of what INSN is interrupted by, with IF set for it alone. */
#define INTERRUPT(insn)                                 \
    ({                                                  \
        SEV_TRY("sti; " insn, : : "memory");            \
        asm volatile("cli");                            \
        sev_exc.vector;                                 \
    })

/* An SVSM's way to another VMPL and back, each of which has its GHCB. */
static void run(unsigned int vmpl)
{
    uint64_t ghcb = sev_ghcb;

    sev_ghcb = vmpl ? VMPL1_GHCB : SEV_GHCB;
    asm volatile("" : : : "memory");
    sev_msr_protocol((uint64_t)vmpl << 32 | GHCB_MSR_RUN_VMPL);
    sev_ghcb = ghcb;
}

static void call(uint64_t what)
{
    sev_wrmsr(MSR_SEV_GHCB, GHCB_MSR_RUN_VMPL);
    sev_ghcb = SEV_GHCB;
    asm volatile("rep; vmmcall" : "+a"(what) : : "memory");
    sev_ghcb = VMPL1_GHCB;
    sev_wrmsr(MSR_SEV_GHCB, VMPL1_GHCB);
}

/* VMPL1 runs until it calls, whatever comes for VMPL0 meanwhile. */
static void run_until(const char *what, uint64_t reason)
{
    do {
        run(1);
    } while (vmsa[VMSA_EXITCODE] != 0x403);
    sev_check(what, vmsa[VMSA_RAX], reason);
}

static void use_ghcb(uint64_t gpa)
{
    sev_msr_protocol(gpa | GHCB_MSR_REG_GPA);
    sev_wrmsr(MSR_SEV_GHCB, gpa);
}

static void __attribute__((noreturn)) halt(void)
{
    for (;;) {
        asm volatile("hlt");
    }
}

static void ap_ipi(uint32_t icr)
{
    apic_write(APIC_ICR_HIGH, 1U << 24);
    apic_write(APIC_ICR, icr);
}

/* With the features of the caller, who may not reach the VMSA itself. */
static uint64_t ap_create(uint64_t *page, unsigned int vmpl, bool on_init)
{
    uint64_t features = sev_rdmsr(MSR_SEV_STATUS) >> 2;

    if (vmpl) {
        features &= ~(uint64_t)FEAT_RESTRICTED;
    }
    return (uint32_t)sev_event(EXIT_AP_CREATION,
                               1ULL << 32 | vmpl << 16 | !on_init,
                               (uintptr_t)page, features);
}

static void __attribute__((noreturn)) vmpl1_main(void)
{
    use_ghcb(VMPL1_GHCB);

    /* Nothing of VMPL0's APIC is here. */
    sev_check("VMPL1: CR8", get_cr8(), 0);
    set_cr8(9);
    sev_check("VMPL1: IA32_APIC_BASE", rdmsr_event(MSR_APIC_BASE),
              APIC | 0x900);
    sev_check("VMPL1: SVR", apic_read(APIC_SVR), 0xff);
    apic_write(APIC_SVR, 0x1ff);
    set_cr8(0);
    apic_write(APIC_ICR, ICR_SELF | VECTOR_A);
    sev_check("VMPL1: an IPI for itself", INTERRUPT("nop; nop; nop"),
              VECTOR_A);
    apic_write(APIC_EOI, 0);
    call(READY);

    /* An event of VMPL0's comes in between, or not. */
    spinning = 1;
    while (!stop) {
        asm volatile("pause");
    }
    if (stop == SPIN_ON) {
        sev_wait(&stop, 0);
    }
    call(SPUN);

    /* One also comes in this HLT, which only VMPL1's own timer ends. */
    apic_timer(VECTOR_A, 200 * MS);
    sev_check("VMPL1: what ends HLT", INTERRUPT("hlt"), VECTOR_A);
    woken = 1;
    apic_write(APIC_EOI, 0);
    call(WOKEN);

    /* Its interrupt does not come while VMPL0 runs, but right after it. */
    apic_timer(VECTOR_A, MS);
    sev_wrmsr(MSR_SEV_GHCB, GHCB_MSR_RUN_VMPL);
    sev_ghcb = SEV_GHCB;
    SEV_TRY("sti; rep; vmmcall; nop", : "a"(INTERRUPTED) : "memory");
    asm volatile("cli");
    sev_ghcb = VMPL1_GHCB;
    sev_wrmsr(MSR_SEV_GHCB, VMPL1_GHCB);
    sev_check("VMPL1: its timer after the call", sev_exc.vector, VECTOR_A);
    apic_write(APIC_EOI, 0);

    /* VMPL0 has set a device up, or else the timer ends it. */
    call(DEVICE);
    apic_timer(VECTOR_A, 200 * MS);
    sev_check("VMPL1: a device's interrupt", INTERRUPT("hlt"),
              DEVICE_VMPL ? VECTOR_B : VECTOR_A);
    apic_write(APIC_TIMER_INITIAL, 0);
    apic_write(APIC_EOI, 0);

    /* An AP of VMPL1's, by its own APIC's INIT and SIPI. */
    sev_check("VMPL1: an AP for the next INIT", ap_create(ap_vmsa, 1, true),
              0);
    ap_ipi(ICR_INIT);
    sev_check("VMPL1: it waits for a SIPI", sev_wait(&ap_state, 1), false);
    ap_ipi(ICR_SIPI);
    sev_check("VMPL1: it runs", sev_wait(&ap_state, 1), true);
    call(DONE);
    ap_ipi(VECTOR_B);
    sev_check("VMPL1: an IPI for it", sev_wait(&ap_state, VECTOR_B), true);
    call(DONE);
    halt();
}

/* The other vCPU's VMPL1, and what it is interrupted by. */
static void __attribute__((noreturn)) ap_main(void)
{
    sev_ghcb = AP_GHCB;
    use_ghcb(AP_GHCB);
    apic_write(APIC_SVR, 0x1ff);
    sev_ghcb = VMPL1_GHCB;
    asm volatile("movq $1f, sev_fixup\n\t"
                 "movl $1, %0\n\t"
                 "sti\n"
                 "2:\thlt\n\t"
                 "jmp 2b\n"
                 "1:\tcli" : "=m"(ap_state) : : "memory");
    ap_state = sev_exc.vector;
    halt();
}

/* Its VMPL0, which halts, and VMPL1 once more. */
static void __attribute__((noreturn)) ap0_main(void)
{
    ap_state = 1;
    for (;;) {
        asm volatile("hlt");
        ap0_wakes++;
    }
}

static void __attribute__((noreturn)) ap1_main(void)
{
    ap_state = 2;
    halt();
}

static void make_vmsa(uint64_t *page, void (*entry)(void), void *stack_top,
                      unsigned int vmpl)
{
    sev_vmsa_init(page, entry, stack_top);
    page[VMSA_VMPL] |= vmpl << 16;
    if (vmpl) {
        page[VMSA_FEATURES] &= ~(uint64_t)FEAT_RESTRICTED;
    }
    sev_check("RMPADJUST for a VMSA",
              sev_rmpadjust((uintptr_t)page, 1, RMP_VMSA), 0);
}

/* The PIT's interrupt, once, by the I/O APIC to vCPU 0, edge-triggered. */
static void start_device(void)
{
    static const uint8_t pit[][2] = {
        { 0x43, 0x30 }, { 0x40, 0 }, { 0x40, 4 },
    };

    sev_mmio_write(IOAPIC, 4, 0x11 + 2 * IOAPIC_PIT);
    sev_mmio_write(IOAPIC + 0x10, 4, 0);
    sev_mmio_write(IOAPIC, 4, 0x10 + 2 * IOAPIC_PIT);
    sev_mmio_write(IOAPIC + 0x10, 4, VECTOR_B);
    for (int i = 0; i < 3; i++) {
        sev_event(EXIT_IOIO, (uint64_t)pit[i][0] << 16 | 1 << 4, 0,
                  pit[i][1]);
    }
}

/* An interrupt for VMPL0 that takes a while, or none. */
static uint8_t vmpl0_wait(void)
{
    for (int i = 0; i < 1000000 && !(uint8_t)*doorbell; i++) {
        asm volatile("pause");
    }
    return vmpl0_take();
}

/* VMPL0 without Restricted Injection is interrupted as IF has it. */
static void check_masked(void)
{
    vmpl0_timer(VECTOR_B, MS);
    stop = SPIN_ON;
    sev_exc.vector = -1;
    run_until("VMPL1 runs on while VMPL0 has IF clear", SPUN);
    sev_check("no interrupt for VMPL0", sev_exc.vector, -1);
    sev_check("the one that waited", INTERRUPT("nop; nop; nop"), VECTOR_B);
    vmpl0_write(APIC_EOI, 0);
}

int main(void)
{
    uint32_t hv_count;

    sev_init();
    restricted = sev_rdmsr(MSR_SEV_STATUS) & FEAT_RESTRICTED << 2;
    for (uint64_t page = SEV_FREE; page <= AP_GHCB; page += 0x1000) {
        sev_page_state(page, false, false);
        sev_map(page, false);
        for (int i = 0; i < 512; i++) {
            ((uint64_t *)page)[i] = 0;
        }
    }
    /* The GHCBs' protocol version. */
    ((uint64_t *)VMPL1_GHCB)[511] = 2ULL << 16;
    ((uint64_t *)AP_GHCB)[511] = 2ULL << 16;

    for (uint64_t page = 0x20000; page < 0x60000; page += 0x1000) {
        if (page != (uintptr_t)vmsa && page != (uintptr_t)ap_vmsa &&
            page != (uintptr_t)ap0_vmsa &&
            sev_rmpadjust(page, 1, RMP_RWX)) {
            sev_check("RMPADJUST for VMPL1", page, 0);
        }
    }
    sev_rmpadjust(0xfffff000, 1, RMP_READ);
    make_vmsa(vmsa, vmpl1_main, stack + sizeof(stack), 1);
    make_vmsa(ap_vmsa, ap_main, ap_stack + sizeof(ap_stack), 1);
    make_vmsa(ap0_vmsa, ap0_main, ap0_stack + sizeof(ap0_stack), 0);
    sev_check("a VMSA for VMPL1", sev_ap_create(vmsa, 0, 1), 0);

    if (restricted) {
        sev_event(EXIT_DOORBELL, 1, DOORBELL, 0);
    }
    vmpl0_write(APIC_SVR, 0x1ff);
    if (restricted && !FIRST_DEVICE_VMPL) {
        start_device();
        sev_check("a device's interrupt before VMPL1 has an APIC",
                  vmpl0_wait(), VECTOR_B);
    }
    set_cr8(5);
    run_until("VMPL1 is ready", READY);
    sev_check("CR8 is still VMPL0's", get_cr8(), 5);
    set_cr8(0);

    if (restricted) {
        sev_check("the IPI at VMPL1 was not for VMPL0", *doorbell, 0);
        hv_count = sev_hv_count;
        vmpl0_timer(VECTOR_B, 20 * MS);
        run(1);
        sev_check("VMPL1 was running", spinning, 1);
        sev_check("its exit code", vmsa[VMSA_EXITCODE], 0x60);
        sev_check("one #HV", sev_hv_count, hv_count + 1);
        sev_check("the timer of VMPL0", vmpl0_take(), VECTOR_B);
        stop = 1;
        run_until("VMPL1 goes on", SPUN);

        vmpl0_timer(VECTOR_B, 20 * MS);
        run(1);
        sev_check("its exit code in HLT", vmsa[VMSA_EXITCODE], 0x78);
        sev_check("the timer of VMPL0 in it", vmpl0_take(), VECTOR_B);
        sev_check("VMPL1 is still in HLT", woken, 0);
    } else {
        SEV_TRY("nop", : : "memory");
        vmpl0_timer(VECTOR_B, 20 * MS);
        sev_ghcb = VMPL1_GHCB;
        sev_wrmsr(MSR_SEV_GHCB, 1ULL << 32 | GHCB_MSR_RUN_VMPL);
        SEV_TRY("sti; rep; vmmcall; nop", : : "memory");
        asm volatile("cli");
        sev_ghcb = SEV_GHCB;
        sev_wrmsr(MSR_SEV_GHCB, SEV_GHCB);
        sev_check("VMPL1 was running", spinning, 1);
        sev_check("the timer of VMPL0", sev_exc.vector, VECTOR_B);
        vmpl0_write(APIC_EOI, 0);
        check_masked();
    }
    run_until("VMPL1 is woken", WOKEN);
    sev_check("by its timer", woken, 1);

    run_until("VMPL1 calls with a timer", INTERRUPTED);
    sev_exc.vector = -1;
    sev_check("VMPL0 runs meanwhile", sev_wait(&stop, 0), false);
    sev_check("without VMPL1's interrupt", sev_exc.vector, -1);
    run_until("VMPL1 waits for a device", DEVICE);
    start_device();
    run_until("VMPL1 has an AP", DONE);
    if (restricted) {
        sev_check("a device's interrupt at VMPL0", vmpl0_take(),
                  DEVICE_VMPL ? 0 : VECTOR_B);
        sev_msr_event(MSR_X2APIC + (APIC_ICR >> 4), 1ULL << 32 | VECTOR_A);
        sev_check("no IPI from VMPL0 for it", sev_wait(&ap_state, VECTOR_A),
                  false);
    }
    run_until("VMPL1 is done", DONE);

    /* The AP's VMPL0 hears of a VMSA for VMPL1, and halts again. */
    ap_state = 0;
    sev_check("a VMSA for the AP's VMPL0", ap_create(ap0_vmsa, 0, false), 0);
    sev_check("it runs", sev_wait(&ap_state, 1), true);
    sev_wait(&ap0_wakes, 1);
    ap0_wakes = 0;
    make_vmsa(ap_vmsa, ap1_main, ap_stack + sizeof(ap_stack), 1);
    sev_check("one for its VMPL1", ap_create(ap_vmsa, 1, false), 0);
    sev_check("that runs", sev_wait(&ap_state, 2), true);
    sev_check("after VMPL0's HLT ended", ap0_wakes, 1);
    return sev_errors != 0;
}
