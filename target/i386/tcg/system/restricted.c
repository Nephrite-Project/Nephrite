/*
 * Restricted Injection for SEV-SNP guests under TCG
 *
 * The hypervisor injects nothing but #HV into such a guest (AMD64 Architecture
 * Programmer's Manual Volume 2, 24593 rev. 3.46, 15.36.16), which finds in a
 * page that it shares, the doorbell page, what it is for: SEV-ES
 * Guest-Hypervisor Communication Block Standardization, 56421 rev. 2.04,
 * Chapter 5, which section numbers are of.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "cpu.h"
#include "coco.h"
#include "hw/i386/apic.h"
#include "svm.h"
#include "tcg/helper-tcg.h"

/* PendingEvent, a word in little-endian order (5.2). */
#define DOORBELL_VECTOR         0
#define DOORBELL_NMI            (1 << 8)
#define DOORBELL_MC             (1 << 9)
#define DOORBELL_NO_SIGNAL      (1 << 15)
/* NoEoiRequired. */
#define DOORBELL_NO_EOI         2

#define DOORBELL_REQUESTS       (CPU_INTERRUPT_HARD | CPU_INTERRUPT_NMI | \
                                 CPU_INTERRUPT_MCE)

/* The page in the host's memory, within an RCU read-side critical section. */
static uint8_t *doorbell_page(CPUX86State *env, hwaddr gpa)
{
    ram_addr_t offset;
    bool writable;
    RAMBlock *rb;

    if (!gpa) {
        return NULL;
    }
    gpa = x86_coco_vtom_gpa(gpa);
    rb = coco_ram_block(gpa, &offset, &writable);
    if (!rb || !writable || coco_page_private(gpa)) {
        qemu_log_mask(LOG_GUEST_ERROR, "SEV-SNP: the doorbell page at 0x%"
                      HWADDR_PRIx " of CPU %d is not shared any more\n", gpa,
                      env_cpu(env)->cpu_index);
        return NULL;
    }
    return rb->host + offset;
}

/*
 * What the guest did to the page since the hypervisor last looked: took the
 * vector there, which is in service then, and ended an interrupt by clearing
 * NoEoiRequired.
 */
static void doorbell_sync(CPUX86State *env, uint8_t *page)
{
    X86CocoDoorbell *d = &env->coco.doorbell;
    APICCommonState *apic = env_archcpu(env)->apic_state;

    if (d->vector && !qatomic_read(&page[DOORBELL_VECTOR])) {
        apic_acknowledge(apic, d->vector);
        d->vector = 0;
    }
    if (d->no_eoi && !d->vector && !qatomic_read(&page[DOORBELL_NO_EOI])) {
        d->no_eoi = false;
        apic_write_eoi(apic);
    }
}

void x86_doorbell_sync(CPUX86State *env, bool eoi)
{
    uint8_t *page;

    if (!env->coco.doorbell.gpa) {
        return;
    }
    BQL_LOCK_GUARD();
    RCU_READ_LOCK_GUARD();
    page = doorbell_page(env, env->coco.doorbell.gpa);
    if (page) {
        doorbell_sync(env, page);
        if (eoi && env->coco.doorbell.no_eoi) {
            /* It writes the EOI register although it need not. */
            env->coco.doorbell.no_eoi = false;
            qatomic_set(&page[DOORBELL_NO_EOI], 0);
        }
    }
}

/* The interrupts that wait, by 5.5.1: whether the guest has to hear of one. */
static bool doorbell_present(CPUX86State *env, uint8_t *page)
{
    X86CocoDoorbell *d = &env->coco.doorbell;
    APICCommonState *apic = env_archcpu(env)->apic_state;
    bool in_service;
    int waiting, next;

    next = apic_next_vector(apic, &waiting, &in_service);
    if (next < 0 && waiting && d->no_eoi) {
        /* The hypervisor has to know when the one in service ends. */
        d->no_eoi = false;
        if (!qatomic_xchg(&page[DOORBELL_NO_EOI], 0)) {
            apic_write_eoi(apic);
            next = apic_next_vector(apic, &waiting, &in_service);
        }
    }
    if (next < 0) {
        if (!waiting && in_service && !d->no_eoi) {
            d->no_eoi = true;
            qatomic_set(&page[DOORBELL_NO_EOI], 1);
        }
        return false;
    }
    d->no_eoi = waiting == 1;
    qatomic_set(&page[DOORBELL_NO_EOI], d->no_eoi);
    d->vector = next;
    return !qatomic_xchg(&page[DOORBELL_VECTOR], next);
}

/*
 * The hypervisor looks at what it has for the vCPU, at an instruction
 * boundary: whether it injected #HV, which nothing in the guest can block.
 */
bool x86_doorbell_ring(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t request = qatomic_read(&cs->interrupt_request);
    uint16_t event = 0;
    bool signal = false;
    uint8_t *page;

    cpu_reset_interrupt(cs, DOORBELL_REQUESTS);
    WITH_RCU_READ_LOCK_GUARD() {
        page = doorbell_page(env, env->coco.doorbell.gpa);
        if (!page) {
            return false;
        }
        doorbell_sync(env, page);
        if (request & CPU_INTERRUPT_NMI) {
            event |= DOORBELL_NMI;
        }
        if (request & CPU_INTERRUPT_MCE) {
            event |= DOORBELL_MC;
        }
        if (event) {
            qatomic_or((uint16_t *)page, cpu_to_le16(event));
            signal = true;
        }
        signal |= doorbell_present(env, page);
        /* The APIC asks again for what it was that it has just been given. */
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
        if (signal) {
            uint16_t old = qatomic_fetch_or((uint16_t *)page,
                                            cpu_to_le16(DOORBELL_NO_SIGNAL));

            signal = !(le16_to_cpu(old) & DOORBELL_NO_SIGNAL);
        }
    }
    if (signal) {
        do_interrupt_all(env_archcpu(env), EXCP1C_HV, 0, 0, 0, 0);
    }
    return signal;
}

/* Whether HLT comes with an event that the guest has yet to take (5.3). */
bool x86_doorbell_waiting(CPUX86State *env)
{
    uint8_t *page;

    if (!env->coco.doorbell.gpa) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    page = doorbell_page(env, env->coco.doorbell.gpa);
    return page && (qatomic_read((uint16_t *)page) &
                    cpu_to_le16((uint16_t)~DOORBELL_NO_SIGNAL));
}

bool x86_doorbell_event(CPUX86State *env, const X86CocoVMPL *v)
{
    bool in_service;
    uint16_t event;
    uint8_t *page;
    int waiting;

    RCU_READ_LOCK_GUARD();
    page = doorbell_page(env, v->doorbell.gpa);
    if (!page) {
        return false;
    }
    event = le16_to_cpu(qatomic_read((uint16_t *)page));
    if (event & DOORBELL_NO_SIGNAL) {
        return false;
    }
    return (v->pending & CPU_INTERRUPT_NMI) ||
           (!(event & 0xff) &&
            apic_next_vector(v->apic, &waiting, &in_service) >= 0);
}

/* 4.1.10: false where the hypervisor does not take the page. */
bool x86_doorbell_set(CPUX86State *env, hwaddr gpa)
{
    hwaddr plain = x86_coco_vtom_gpa(gpa);
    bool writable;

    WITH_RCU_READ_LOCK_GUARD() {
        ram_addr_t offset;

        if (!gpa || (gpa & ~TARGET_PAGE_MASK) ||
            !coco_ram_block(plain, &offset, &writable) || !writable) {
            return false;
        }
    }
    if (coco_page_private(plain)) {
        /* It may take it from the guest (5.4.1). */
        x86_coco_implicit_convert(env, plain, false, "a doorbell page", 0);
    }
    env->coco.doorbell = (X86CocoDoorbell) { .gpa = gpa };
    return true;
}
