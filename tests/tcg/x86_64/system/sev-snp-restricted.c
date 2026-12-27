/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Restricted Injection (AMD64 Architecture Programmer's Manual Volume 2, 24593
 * rev. 3.46, 15.36.16): the doorbell page and what the hypervisor does with it
 * (SEV-ES Guest-Hypervisor Communication Block Standardization, 56421 rev.
 * 2.04, 4.1.10 to 4.1.13 and Chapter 5).
 */
#include "sev-lib.h"

#define EXIT_RESET_HOLD     0x80000004
#define EXIT_AP_CREATION    0x80000013
#define EXIT_DOORBELL       0x80000014
#define EXIT_HV_IPI         0x80000015
#define EXIT_HV_TIMER       0x80000016
#define EXIT_APIC_IDS       0x80000017
#define EXIT_FEATURES       0x8000fffd

#define DOORBELL_PREFERRED  0
#define DOORBELL_SET        1
#define DOORBELL_QUERY      2
#define DOORBELL_CLEAR      3

#define PENDING_NMI         (1 << 8)
#define NO_SIGNAL           (1 << 15)

#define MSR_X2APIC_EOI      0x80b
#define MSR_X2APIC_SVR      0x80f

#define IPI_SELF            (1 << 18)
#define IPI_NMI             (4 << 8)
#define LVT_MASKED          (1 << 16)

/* SW_EXITINFO1 for an exception and for a malformed request. */
#define EXCEPTION           1
#define MALFORMED           2
#define EVENT_GP            0x8000030d
#define BAD_EVENT           6

/* volatile, as the hypervisor writes them */
static volatile uint16_t *const pending = (uint16_t *)SEV_FREE;
/* volatile, for the same reason */
static volatile uint8_t *const no_eoi = (uint8_t *)SEV_FREE + 2;

static uint64_t doorbell(uint64_t what, uint64_t gpa)
{
    return sev_event(EXIT_DOORBELL, what, gpa, 0);
}

static void ipi(uint64_t icr)
{
    sev_event(EXIT_HV_IPI, icr, 0, 0);
}

static uint16_t take(void)
{
    return __atomic_exchange_n(pending, 0, __ATOMIC_SEQ_CST);
}

static uint8_t end(void)
{
    return __atomic_exchange_n(no_eoi, 0, __ATOMIC_SEQ_CST);
}

static void check_hv(const char *what, uint32_t count)
{
    sev_check(what, sev_hv_count, count);
}

int main(void)
{
    uint64_t regs[4] = { 0 };
    /* volatile, as the hypervisor writes it */
    const volatile uint32_t *ids = (const volatile uint32_t *)(SEV_FREE +
                                                               0x1000);

    sev_init();
    sev_event(EXIT_FEATURES, 0, 0, 0);
    if (!(sev_event_info2() & 1 << 2)) {
        /* Not there: none of the events is known. */
        sev_check("the features", sev_event_info2(), 3);
        sev_check("the doorbell page", doorbell(DOORBELL_QUERY, 0), MALFORMED);
        sev_check("its reason", sev_event_info2(), BAD_EVENT);
        ipi(IPI_SELF | 0x41);
        sev_check("the IPI's reason", sev_event_info2(), BAD_EVENT);
        return sev_errors != 0;
    }
    sev_check("the features", sev_event_info2() & 0x1f, 0x1f);
    sev_check("SEV_STATUS", sev_rdmsr(MSR_SEV_STATUS) & 1 << 5, 1 << 5);

    /* What an APIC with INIT and SIPI would be needed for. */
    sev_check("AP reset hold", sev_event(EXIT_RESET_HOLD, 0, 0, 0), MALFORMED);
    sev_check("its reason", sev_event_info2(), BAD_EVENT);
    sev_check("AP creation at INIT",
              sev_event(EXIT_AP_CREATION, 1ULL << 32, SEV_FREE,
                        sev_rdmsr(MSR_SEV_STATUS) >> 2), MALFORMED);
    sev_check("its reason", sev_event_info2(), BAD_EVENT);

    /* The doorbell page. */
    doorbell(DOORBELL_PREFERRED, 0);
    sev_check("no page is preferred", sev_event_info2(), -1);
    doorbell(DOORBELL_QUERY, 0);
    sev_check("no page is set", sev_event_info2(), 0);
    sev_check("a page that is not aligned",
              doorbell(DOORBELL_SET, SEV_FREE + 8), EXCEPTION);
    sev_check("its exception", sev_event_info2(), EVENT_GP);
    sev_check("a page that is none", doorbell(DOORBELL_SET, 1ULL << 40),
              EXCEPTION);
    sev_page_state(SEV_FREE, false, false);
    sev_map(SEV_FREE, false);
    sev_check("a shared page", doorbell(DOORBELL_SET, SEV_FREE), 0);
    sev_check("its address", sev_event_info2(), SEV_FREE);
    doorbell(DOORBELL_QUERY, 0);
    sev_check("the page that is set", sev_event_info2(), SEV_FREE);

    /* One interrupt, with interrupts disabled: #HV comes all the same. */
    sev_msr_event(MSR_X2APIC_SVR, 0x1ff);
    ipi(IPI_SELF | 0x41);
    check_hv("#HV for an IPI", 1);
    sev_check("PendingEvent", *pending, NO_SIGNAL | 0x41);
    sev_check("NoEoiRequired", *no_eoi, 1);
    /* A higher one takes its place, without another signal. */
    ipi(IPI_SELF | 0x51);
    check_hv("no #HV for a vector that replaces one", 1);
    sev_check("PendingEvent", take(), NO_SIGNAL | 0x51);
    sev_check("NoEoiRequired with two", end(), 0);
    ipi(IPI_SELF | 0x31);
    check_hv("no #HV before the EOI", 1);
    sev_msr_event(MSR_X2APIC_EOI, 0);
    check_hv("#HV for the next one", 2);
    sev_check("PendingEvent", take(), NO_SIGNAL | 0x41);
    sev_check("NoEoiRequired with another", end(), 0);
    sev_msr_event(MSR_X2APIC_EOI, 0);
    sev_check("the last one", take(), NO_SIGNAL | 0x31);
    /* This one's EOI is the byte alone. */
    sev_check("NoEoiRequired for it", end(), 1);
    check_hv("#HV for each of them", 3);
    ipi(IPI_SELF | 0x21);
    sev_check("a lower one after it", take(), NO_SIGNAL | 0x21);
    check_hv("its #HV", 4);
    /* A lower one that waits makes the EOI explicit. */
    sev_check("NoEoiRequired in service", *no_eoi, 1);
    ipi(IPI_SELF | 0x20);
    sev_check("NoEoiRequired with one that waits", *no_eoi, 0);
    sev_check("nothing is presented", *pending, 0);
    sev_msr_event(MSR_X2APIC_EOI, 0);
    sev_check("the one that waited", take(), NO_SIGNAL | 0x20);
    end();

    /* An NMI, and a signal that the guest has yet to allow again. */
    ipi(IPI_SELF | IPI_NMI);
    sev_check("an NMI", *pending, NO_SIGNAL | PENDING_NMI);
    check_hv("its #HV", 6);
    ipi(IPI_SELF | IPI_NMI);
    check_hv("no #HV under NoFurtherSignal", 6);
    /* HLT does not wait for what the guest has not taken yet. */
    asm volatile("hlt");
    sev_check("HLT with an event", take(), NO_SIGNAL | PENDING_NMI);

    /* The timer, which also ends HLT. */
    regs[0] = 0x61;
    regs[1] = 0xb;
    regs[2] = 0x4000000;
    sev_check("#HV Timer", sev_event_regs(EXIT_HV_TIMER, 0, 7, regs), 0);
    regs[0] = 0;
    sev_check("reading it", sev_event_regs(EXIT_HV_TIMER, 1, 0xf, regs), 0);
    sev_check("its LVT entry", regs[0], 0x61);
    sev_check("its count", regs[3] && regs[3] <= 0x4000000, true);
    while (!*pending) {
        asm volatile("hlt");
    }
    sev_check("its interrupt", take(), NO_SIGNAL | 0x61);
    check_hv("its #HV", 7);
    end();
    sev_check("a register that is none",
              sev_event_regs(EXIT_HV_TIMER, 0, 8, regs), MALFORMED);
    regs[0] = LVT_MASKED;
    sev_event_regs(EXIT_HV_TIMER, 0, 1, regs);

    /* The APIC IDs, first without room for them. */
    regs[0] = 0;
    sev_event_regs(EXIT_APIC_IDS, SEV_FREE + 0x1000, 0, regs);
    sev_check("pages for the APIC IDs", regs[0], 1);
    sev_page_state(SEV_FREE + 0x1000, false, false);
    sev_map(SEV_FREE + 0x1000, false);
    sev_event_regs(EXIT_APIC_IDS, SEV_FREE + 0x1000, 0, regs);
    sev_check("APIC IDs", ids[0], 2);
    sev_check("the second", ids[2], 1);

    doorbell(DOORBELL_CLEAR, 0);
    ipi(IPI_SELF | 0x41);
    sev_check("no page, no events", *pending, 0);
    SEV_TRY("sti; nop; nop; cli", : : "memory");
    sev_check("nor an interrupt", sev_exc.vector, -1);
    return sev_errors != 0;
}
