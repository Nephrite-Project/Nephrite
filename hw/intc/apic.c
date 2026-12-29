/*
 *  APIC support
 *
 *  Copyright (c) 2004-2005 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/thread.h"
#include "qemu/error-report.h"
#include "hw/i386/apic_internal.h"
#include "hw/i386/apic.h"
#include "hw/intc/ioapic.h"
#include "hw/intc/i8259.h"
#include "hw/intc/kvm_irqcount.h"
#include "hw/pci/msi.h"
#include "qemu/host-utils.h"
#include "system/kvm.h"
#include "system/tcg.h"
#include "exec/cputlb.h"
#include "system/mshv.h"
#include "system/physmem.h"
#include "trace.h"
#include "hw/i386/apic-msidef.h"
#include "exec/cpu-common.h"
#include "qapi/error.h"
#include "qom/object.h"

#define SYNC_FROM_VAPIC                 0x1
#define SYNC_TO_VAPIC                   0x2
#define SYNC_ISR_IRR_TO_VAPIC           0x4

/*
 * The local APICs by APIC ID, and for a SEV-SNP guest whose vCPUs run at
 * several VMPLs, by VMPL first: each has an APIC of its own there.
 */
static APICCommonState **local_apics[APIC_VMPL_NB];
/*
 * The VMPL whose APICs take the interrupts of devices, and whether the user
 * chose it.
 */
static unsigned int device_vmpl;
static bool device_vmpl_fixed;
static uint32_t max_apics;
static uint32_t max_apic_words;

#define TYPE_APIC "apic"
/*This is reusing the APICCommonState typedef from APIC_COMMON */
DECLARE_INSTANCE_CHECKER(APICCommonState, APIC,
                         TYPE_APIC)

static void apic_set_irq(APICCommonState *s, int vector_num, int trigger_mode);
static void apic_update_irq(APICCommonState *s);
static void apic_get_delivery_bitmask(APICCommonState **apics,
                                      uint32_t *deliver_bitmask,
                                      uint32_t dest, uint8_t dest_mode);

void apic_set_max_apic_id(uint32_t max_apic_id)
{
    int word_size = 32;

    /* round up the max apic id to next multiple of words */
    max_apics = (max_apic_id + word_size - 1) & ~(word_size - 1);

    for (int i = 0; i < APIC_VMPL_NB; i++) {
        local_apics[i] = g_new0(APICCommonState *, max_apics);
    }
    max_apic_words = max_apics >> 5;
}


/* Find first bit starting from msb */
static int apic_fls_bit(uint32_t value)
{
    return 31 - clz32(value);
}

/* Find first bit starting from lsb */
static int apic_ffs_bit(uint32_t value)
{
    return ctz32(value);
}

static inline void apic_reset_bit(uint32_t *tab, int index)
{
    int i, mask;
    i = index >> 5;
    mask = 1 << (index & 0x1f);
    tab[i] &= ~mask;
}

/* return -1 if no bit is set */
static int get_highest_priority_int(uint32_t *tab)
{
    int i;
    for (i = 7; i >= 0; i--) {
        if (tab[i] != 0) {
            return i * 32 + apic_fls_bit(tab[i]);
        }
    }
    return -1;
}

/*
 * AMD's extended APIC space: its feature register, which reports the
 * extended LVT entries, specific EOIs, and the interrupt enable registers
 * (no switch to 4-bit APIC IDs: they stay 8-bit), and its control register
 * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.45, 16.3.5
 * and 16.3.6). APIC version bit 31 reports the space.
 */
#define APIC_VERSION_EXT_SPACE  (1U << 31)

static bool apic_ext_space(APICCommonState *s)
{
    return s->cpu->env.features[FEAT_8000_0001_ECX] & CPUID_EXT3_EXTAPIC;
}

uint32_t apic_get_ext_feature(APICCommonState *s)
{
    return s->cpu->extapic_lvts << 16 | APIC_EXT_FEATURE_SEOI |
           APIC_EXT_FEATURE_IER;
}

/* Whether index is one of the extended LVT entries that the CPU has. */
static bool apic_eilvt_valid(APICCommonState *s, int index)
{
    return apic_ext_space(s) && index - 0x50 < s->cpu->extapic_lvts;
}

/*
 * The requests that take part in prioritization: with the interrupt enable
 * registers on, those they enable (AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.45, 16.7.2).
 */
static int apic_highest_irr(APICCommonState *s)
{
    uint32_t irr[8];
    int i;

    if (!(s->ext_ctrl & APIC_EXT_CTRL_IER)) {
        return get_highest_priority_int(s->irr);
    }
    for (i = 0; i < 8; i++) {
        irr[i] = s->irr[i] & s->ier[i];
    }
    return get_highest_priority_int(irr);
}

static void apic_sync_vapic(APICCommonState *s, int sync_type)
{
    VAPICState vapic_state;
    size_t length;
    off_t start;
    int vector;

    if (!s->vapic_paddr) {
        return;
    }
    if (sync_type & SYNC_FROM_VAPIC) {
        physical_memory_read(s->vapic_paddr, &vapic_state,
                                 sizeof(vapic_state));
        s->tpr = vapic_state.tpr;
    }
    if (sync_type & (SYNC_TO_VAPIC | SYNC_ISR_IRR_TO_VAPIC)) {
        start = offsetof(VAPICState, isr);
        length = offsetof(VAPICState, enabled) - offsetof(VAPICState, isr);

        if (sync_type & SYNC_TO_VAPIC) {
            assert(qemu_cpu_is_self(CPU(s->cpu)));

            vapic_state.tpr = s->tpr;
            vapic_state.enabled = 1;
            start = 0;
            length = sizeof(VAPICState);
        }

        vector = get_highest_priority_int(s->isr);
        if (vector < 0) {
            vector = 0;
        }
        vapic_state.isr = vector & 0xf0;

        vapic_state.zero = 0;

        vector = get_highest_priority_int(s->irr);
        if (vector < 0) {
            vector = 0;
        }
        vapic_state.irr = vector & 0xff;

        address_space_write_rom(&address_space_memory,
                                s->vapic_paddr + start,
                                MEMTXATTRS_UNSPECIFIED,
                                ((void *)&vapic_state) + start, length);
    }
}

static void apic_vapic_base_update(APICCommonState *s)
{
    apic_sync_vapic(s, SYNC_TO_VAPIC);
}

/* Whether the CPU runs at the APIC's VMPL, as it always does without VMPLs. */
static bool apic_running(APICCommonState *s)
{
    return s->cpu->apic_state == s;
}

/*
 * A request to the APIC's CPU. Where that runs at another VMPL, the request
 * waits, and the CPU sees whether it has to go to the APIC's VMPL for it.
 */
static void apic_interrupt(APICCommonState *s, int mask)
{
    if (!apic_running(s)) {
        X86CocoVMPL *v = &s->cpu->env.coco.vmpls[s->vmpl];

        if (mask == CPU_INTERRUPT_INIT) {
            v->pending &= ~CPU_INTERRUPT_SIPI;
        } else if (mask == CPU_INTERRUPT_SIPI && !v->wait_sipi &&
                   !(v->pending & CPU_INTERRUPT_INIT)) {
            return;
        }
        v->pending |= mask;
        mask = CPU_INTERRUPT_POLL;
    }
    cpu_interrupt(CPU(s->cpu), mask);
}

/*
 * Delivery of an NMI is not immediate here, so, as Linux 7.3's KVM does,
 * two may be pending while NMIs are not blocked: one taken at once, the
 * other latched behind it.
 */
static void apic_raise_nmi(APICCommonState *s, int vector)
{
    X86CPU *cpu = s->cpu;
    CPUState *cs = CPU(cpu);

    if (!apic_running(s)) {
        X86CocoVMPL *v = &cpu->env.coco.vmpls[s->vmpl];

        v->nmi_source |= x86_nmi_source_bit(vector);
        if ((v->pending & CPU_INTERRUPT_NMI) && !v->nmi_masked) {
            v->nmi_second = true;
        }
        apic_interrupt(s, CPU_INTERRUPT_NMI);
        return;
    }
    x86_cpu_nmi_source(cpu, vector);
    if ((cs->interrupt_request & CPU_INTERRUPT_NMI) &&
        !(cpu->env.hflags2 & HF2_NMI_MASK)) {
        cpu->env.nmi_second = true;
    }
    cpu_interrupt(cs, CPU_INTERRUPT_NMI);
}

static void apic_local_deliver(APICCommonState *s, int vector);

/*
 * An APIC error, which the ESR shows from its next write: the first since the
 * last write, or the reset, raises the error interrupt where the LVT error
 * entry lets one through (Intel SDM 325462-093 Vol. 3A, 13.5.3).
 */
static void apic_error(APICCommonState *s, uint32_t error)
{
    s->esr_pending |= error;
    if (!s->error_disarmed && !(s->lvt[APIC_LVT_ERROR] & APIC_LVT_MASKED)) {
        s->error_disarmed = true;
        apic_local_deliver(s, APIC_LVT_ERROR);
    }
}

static void apic_local_deliver(APICCommonState *s, int vector)
{
    uint32_t lvt = s->lvt[vector];
    int trigger_mode;

    trace_apic_local_deliver(vector, (lvt >> 8) & 7);

    if (lvt & APIC_LVT_MASKED)
        return;

    switch ((lvt >> 8) & 7) {
    case APIC_DM_SMI:
        apic_interrupt(s, CPU_INTERRUPT_SMI);
        break;

    case APIC_DM_NMI:
        apic_raise_nmi(s, lvt & 0xff);
        break;

    case APIC_DM_EXTINT:
        apic_interrupt(s, CPU_INTERRUPT_HARD);
        break;

    case APIC_DM_FIXED:
        trigger_mode = APIC_TRIGGER_EDGE;
        /*
         * Only LINT0 is level-sensitive, and its Remote IRR flag holds the
         * pin back from the vector's acceptance to its EOI (Intel SDM
         * 325462-093 Vol. 3A, 13.5.1).
         */
        if (vector == APIC_LVT_LINT0 && (lvt & APIC_LVT_LEVEL_TRIGGER)) {
            if (lvt & APIC_LVT_REMOTE_IRR) {
                break;
            }
            s->lvt[APIC_LVT_LINT0] |= APIC_LVT_REMOTE_IRR;
            trigger_mode = APIC_TRIGGER_LEVEL;
        }
        apic_set_irq(s, lvt & 0xff, trigger_mode);
    }
}

/*
 * A performance monitoring counter's overflow interrupt, through the LVT
 * performance counter entry, which MASK has the delivery mask, as Intel
 * processors do (Intel SDM 325462-093 Vol. 3A, 13.5.1).
 */
void apic_deliver_pmi(APICCommonState *s, bool mask)
{
    if (!(s->lvt[APIC_LVT_PERFORM] & APIC_LVT_MASKED)) {
        apic_local_deliver(s, APIC_LVT_PERFORM);
        if (mask) {
            s->lvt[APIC_LVT_PERFORM] |= APIC_LVT_MASKED;
        }
    }
}

/*
 * The 8259's output at LINT0. A fixed vector it requested stays requested
 * when the output falls, as Remote IRR holds the pin until the vector's EOI.
 */
void apic_deliver_pic_intr(APICCommonState *s, int level)
{
    if (level) {
        apic_local_deliver(s, APIC_LVT_LINT0);
    } else if (((s->lvt[APIC_LVT_LINT0] >> 8) & 7) == APIC_DM_EXTINT) {
        apic_update_irq(s);
    }
}

static void apic_external_nmi(APICCommonState *s)
{
    apic_local_deliver(s, APIC_LVT_LINT1);
}

#define foreach_apic(apics, apic, deliver_bitmask, code) \
{\
    int __i, __j;\
    for (__i = 0; __i < max_apic_words; __i++) {\
        uint32_t __mask = deliver_bitmask[__i];\
        if (__mask) {\
            for (__j = 0; __j < 32; __j++) {\
                if (__mask & (1U << __j)) {\
                    apic = (apics)[__i * 32 + __j];\
                    if (apic) {\
                        code;\
                    }\
                }\
            }\
        }\
    }\
}

/* To those of APICS, a VMPL's, that the bitmask has. */
static void apic_bus_deliver(APICCommonState **apics,
                             const uint32_t *deliver_bitmask,
                             uint8_t delivery_mode, uint8_t vector_num,
                             uint8_t trigger_mode)
{
    APICCommonState *apic_iter;

    switch (delivery_mode) {
        case APIC_DM_LOWPRI:
            /* XXX: search for focus processor, arbitration */
            {
                int i, d;
                d = -1;
                for (i = 0; i < max_apic_words; i++) {
                    if (deliver_bitmask[i]) {
                        d = i * 32 + apic_ffs_bit(deliver_bitmask[i]);
                        break;
                    }
                }
                if (d >= 0) {
                    apic_iter = apics[d];
                    if (apic_iter) {
                        apic_set_irq(apic_iter, vector_num, trigger_mode);
                    }
                }
            }
            return;

        case APIC_DM_FIXED:
            break;

        case APIC_DM_SMI:
            foreach_apic(apics, apic_iter, deliver_bitmask,
                apic_interrupt(apic_iter, CPU_INTERRUPT_SMI)
            );
            return;

        case APIC_DM_NMI:
            foreach_apic(apics, apic_iter, deliver_bitmask,
                apic_raise_nmi(apic_iter, vector_num)
            );
            return;

        case APIC_DM_INIT:
            /* normal INIT IPI sent to processors */
            foreach_apic(apics, apic_iter, deliver_bitmask,
                         apic_interrupt(apic_iter, CPU_INTERRUPT_INIT)
            );
            return;

        case APIC_DM_EXTINT:
            /* handled in I/O APIC code */
            break;

        default:
            return;
    }

    foreach_apic(apics, apic_iter, deliver_bitmask,
                 apic_set_irq(apic_iter, vector_num, trigger_mode) );
}

static void apic_deliver_irq(unsigned int vmpl, uint32_t dest,
                             uint8_t dest_mode, uint8_t delivery_mode,
                             uint8_t vector_num, uint8_t trigger_mode)
{
    APICCommonState **apics = local_apics[vmpl];
    g_autofree uint32_t *deliver_bitmask = g_new(uint32_t, max_apic_words);

    trace_apic_deliver_irq(dest, dest_mode, delivery_mode, vector_num,
                           trigger_mode);

    apic_get_delivery_bitmask(apics, deliver_bitmask, dest, dest_mode);
    apic_bus_deliver(apics, deliver_bitmask, delivery_mode, vector_num,
                     trigger_mode);
}

bool is_x2apic_mode(APICCommonState *s)
{
    return s->apicbase & MSR_IA32_APICBASE_EXTD;
}

static int apic_set_base_check(APICCommonState *s, uint64_t val)
{
    /* The base ends at MAXPHYADDR (Intel SDM 325462-093 Vol. 3A, 13.4.4). */
    if (val >> s->cpu->phys_bits) {
        return -1;
    }

    /*
     * An APIC that firmware locked in x2APIC mode stays in it (Intel SDM
     * 325462-093 Vol. 4, Table 2-2, IA32_XAPIC_DISABLE_STATUS).
     */
    if (s->cpu->x2apic_locked &&
        (!(val & MSR_IA32_APICBASE_ENABLE) ||
         !(val & MSR_IA32_APICBASE_EXTD))) {
        return -1;
    }

    /* Enable x2apic when x2apic is not supported by CPU */
    if (!cpu_has_x2apic_feature(&s->cpu->env) &&
        val & MSR_IA32_APICBASE_EXTD) {
        return -1;
    }

    /*
     * Transition into invalid state
     * (s->apicbase & MSR_IA32_APICBASE_ENABLE == 0) &&
     * (s->apicbase & MSR_IA32_APICBASE_EXTD) == 1
     */
    if (!(val & MSR_IA32_APICBASE_ENABLE) &&
        (val & MSR_IA32_APICBASE_EXTD)) {
        return -1;
    }

    /* Invalid transition from disabled mode to x2APIC */
    if (!(s->apicbase & MSR_IA32_APICBASE_ENABLE) &&
        !(s->apicbase & MSR_IA32_APICBASE_EXTD) &&
        (val & MSR_IA32_APICBASE_ENABLE) &&
        (val & MSR_IA32_APICBASE_EXTD)) {
        return -1;
    }

    /* Invalid transition from x2APIC to xAPIC */
    if ((s->apicbase & MSR_IA32_APICBASE_ENABLE) &&
        (s->apicbase & MSR_IA32_APICBASE_EXTD) &&
        (val & MSR_IA32_APICBASE_ENABLE) &&
        !(val & MSR_IA32_APICBASE_EXTD)) {
        return -1;
    }

    return 0;
}

/*
 * TCG: the CPU sees its registers wherever software moved them (Intel SDM
 * 325462-093 Vol. 3A, 13.4.5), other CPUs theirs; the page is in the TLB.
 */
static void apic_moved_update(APICCommonState *s)
{
    CPUX86State *env = &s->cpu->env;
    hwaddr base = s->apicbase & MSR_IA32_APICBASE_BASE;
    bool moved = (s->apicbase & MSR_IA32_APICBASE_ENABLE) &&
                 !(s->apicbase & MSR_IA32_APICBASE_EXTD) &&
                 base != APIC_DEFAULT_ADDRESS;

    if (!tcg_enabled() || !apic_running(s) ||
        (moved == env->apic_moved && base == env->apic_moved_base)) {
        return;
    }
    env->apic_moved = moved;
    env->apic_moved_base = base;
    tlb_flush(CPU(s->cpu));
}

/* CPUID has the APIC while it is enabled. */
static void apic_feature_update(APICCommonState *s)
{
    if (!apic_running(s)) {
        return;
    }
    if (s->apicbase & MSR_IA32_APICBASE_ENABLE) {
        cpu_set_apic_feature(&s->cpu->env);
    } else {
        cpu_clear_apic_feature(&s->cpu->env);
    }
}

static int apic_set_base(APICCommonState *s, uint64_t val)
{
    if (apic_set_base_check(s, val) < 0) {
        return -1;
    }

    s->apicbase = (val & MSR_IA32_APICBASE_BASE) |
        (s->apicbase & (MSR_IA32_APICBASE_BSP | MSR_IA32_APICBASE_ENABLE));
    if (!(val & MSR_IA32_APICBASE_ENABLE)) {
        s->apicbase &= ~MSR_IA32_APICBASE_ENABLE;
        apic_feature_update(s);
        s->spurious_vec &= ~APIC_SV_ENABLE;
    }

    /* Transition from disabled mode to xAPIC */
    if (!(s->apicbase & MSR_IA32_APICBASE_ENABLE) &&
        (val & MSR_IA32_APICBASE_ENABLE)) {
        s->apicbase |= MSR_IA32_APICBASE_ENABLE;
        apic_feature_update(s);
    }

    /* Transition from xAPIC to x2APIC */
    if (cpu_has_x2apic_feature(&s->cpu->env) &&
        !(s->apicbase & MSR_IA32_APICBASE_EXTD) &&
        (val & MSR_IA32_APICBASE_EXTD)) {
        s->apicbase |= MSR_IA32_APICBASE_EXTD;

        s->log_dest = ((s->initial_apic_id & 0xffff0) << 16) |
                      (1 << (s->initial_apic_id & 0xf));
    }

    apic_moved_update(s);
    return 0;
}

static void apic_set_tpr(APICCommonState *s, uint8_t val)
{
    /* Updates from cr8 are ignored while the VAPIC is active */
    if (!s->vapic_paddr) {
        s->tpr = val << 4;
        apic_update_irq(s);
    }
}

int apic_get_highest_priority_irr(APICCommonState *s)
{
    if (!s) {
        /* no interrupts */
        return -1;
    }
    return get_highest_priority_int(s->irr);
}

static uint8_t apic_get_tpr(APICCommonState *s)
{
    apic_sync_vapic(s, SYNC_FROM_VAPIC);
    return s->tpr >> 4;
}

int apic_get_ppr(APICCommonState *s)
{
    int tpr, isrv, ppr;

    tpr = (s->tpr >> 4);
    isrv = get_highest_priority_int(s->isr);
    if (isrv < 0)
        isrv = 0;
    isrv >>= 4;
    if (tpr >= isrv)
        ppr = s->tpr;
    else
        ppr = isrv << 4;
    return ppr;
}

static bool apic_in_td(APICCommonState *s)
{
    return s->cpu->env.coco.type == X86_COCO_TDX;
}

static int apic_get_arb_pri(APICCommonState *s)
{
    /* XXX: arbitration */
    return 0;
}


/*
 * <0 - low prio interrupt,
 * 0  - no interrupt,
 * >0 - interrupt number
 */
static int apic_irq_pending(APICCommonState *s)
{
    int irrv, ppr;

    if (!(s->spurious_vec & APIC_SV_ENABLE)) {
        return 0;
    }

    irrv = apic_highest_irr(s);
    /*
     * In a TD, the vectors below 31 stay requested for good (Intel Trust
     * Domain CPU Architectural Extensions 343754-003, 3.2).
     */
    if (irrv < (apic_in_td(s) ? 31 : 0)) {
        return 0;
    }
    ppr = apic_get_ppr(s);
    if (ppr && (irrv & 0xf0) <= (ppr & 0xf0)) {
        return -1;
    }

    return irrv;
}

/* signal the CPU if an irq is pending */
static void apic_update_irq(APICCommonState *s)
{
    CPUState *cpu;

    cpu = CPU(s->cpu);
    if (!qemu_cpu_is_self(cpu) || !apic_running(s)) {
        cpu_interrupt(cpu, CPU_INTERRUPT_POLL);
    } else if (apic_irq_pending(s) > 0 ||
               (s->cpu->env.coco.doorbell.gpa && apic_highest_irr(s) >= 0)) {
        cpu_interrupt(cpu, CPU_INTERRUPT_HARD);
    } else if (!apic_extint_open(s) || !pic_get_output(isa_pic)) {
        cpu_reset_interrupt(cpu, CPU_INTERRUPT_HARD);
    }
}

void apic_poll_irq(APICCommonState *s)
{
    apic_sync_vapic(s, SYNC_FROM_VAPIC);
    apic_update_irq(s);
}

bool apic_has_interrupt(APICCommonState *s)
{
    return apic_irq_pending(s) > 0 ||
           (apic_extint_open(s) && pic_get_output(isa_pic));
}

void apic_select(APICCommonState *s)
{
    s->cpu->apic_state = s;
    apic_feature_update(s);
    apic_moved_update(s);
    apic_poll_irq(s);
    if (apic_has_interrupt(s)) {
        /* The 8259's may have come for another VMPL first. */
        cpu_interrupt(CPU(s->cpu), CPU_INTERRUPT_HARD);
    }
}

void apic_set_device_vmpl(int vmpl)
{
    device_vmpl = MAX(vmpl, 0);
    device_vmpl_fixed = vmpl >= 0;
}

/*
 * The software at S's VMPL enables its APIC. Devices know no VMPL, but they are
 * an operating system's as a rule, which is less privileged than an SVSM that
 * has an APIC as well. With Alternate Injection, it is not this APIC that
 * interrupts it.
 */
static void apic_guess_device_vmpl(APICCommonState *s)
{
    if (!device_vmpl_fixed && s->vmpl > device_vmpl &&
        !s->cpu->env.coco.alternate) {
        device_vmpl = s->vmpl;
    }
}

APICCommonState *apic_for_devices(APICCommonState *s)
{
    if (!s || s->vmpl == device_vmpl) {
        return s;
    }
    return local_apics[device_vmpl][s->initial_apic_id];
}

static void apic_set_irq(APICCommonState *s, int vector_num, int trigger_mode)
{
    /*
     * A vector of 0 to 15 is an error and never reaches the IRR (Intel SDM
     * 325462-093 Vol. 3A, 13.5.3).
     */
    if (vector_num < 16) {
        apic_error(s, APIC_ESR_RECV_ILLEGAL_VECT);
        return;
    }
    if (vector_num < 31 && apic_in_td(s)) {
        qemu_log_mask(LOG_GUEST_ERROR, "apic: no TD is ever interrupted by "
                      "vector %d\n", vector_num);
    }
    kvm_report_irq_delivered(!apic_get_bit(s->irr, vector_num));

    apic_set_bit(s->irr, vector_num);
    /*
     * KVM has no way into the TMR of a TD, nor does it learn of the TD's EOIs
     * (kvm_arch.has_protected_eoi), so none of them gets to the I/O APIC.
     */
    if (trigger_mode && !apic_in_td(s)) {
        apic_set_bit(s->tmr, vector_num);
    } else {
        apic_reset_bit(s->tmr, vector_num);
    }
    if (s->vapic_paddr) {
        apic_sync_vapic(s, SYNC_ISR_IRR_TO_VAPIC);
        /*
         * The vcpu thread needs to see the new IRR before we pull its current
         * TPR value. That way, if we miss a lowering of the TRP, the guest
         * has the chance to notice the new IRR and poll for IRQs on its own.
         */
        smp_wmb();
        apic_sync_vapic(s, SYNC_FROM_VAPIC);
    }
    apic_update_irq(s);
}

static bool apic_check_pic(APICCommonState *s);

/*
 * The EOI of LINT0's level-triggered vector clears its Remote IRR flag, after
 * which the 8259's output, still asserted, requests the vector again (Intel
 * SDM 325462-093 Vol. 3A, 13.5.1).
 */
static void apic_lint0_eoi(APICCommonState *s, int vector)
{
    uint32_t lvt = s->lvt[APIC_LVT_LINT0];

    if ((lvt & APIC_LVT_REMOTE_IRR) && (lvt & 0xff) == vector) {
        s->lvt[APIC_LVT_LINT0] &= ~APIC_LVT_REMOTE_IRR;
        apic_check_pic(s);
    }
}

static void apic_eoi(APICCommonState *s)
{
    int isrv;
    isrv = get_highest_priority_int(s->isr);
    if (isrv < 0)
        return;
    apic_reset_bit(s->isr, isrv);
    if (!(s->spurious_vec & APIC_SV_DIRECTED_IO) && apic_get_bit(s->tmr, isrv)) {
        ioapic_eoi_broadcast(isrv);
    }
    apic_lint0_eoi(s, isrv);
    apic_sync_vapic(s, SYNC_FROM_VAPIC | SYNC_TO_VAPIC);
    apic_update_irq(s);
}

/*
 * A specific EOI ends the interrupt of the vector written, in service or
 * not, as an EOI does the highest one (AMD64 Architecture Programmer's
 * Manual Volume 2, 24593 rev. 3.45, 16.7.1).
 */
static void apic_specific_eoi(APICCommonState *s, int vector)
{
    if (!apic_get_bit(s->isr, vector)) {
        return;
    }
    apic_reset_bit(s->isr, vector);
    if (!(s->spurious_vec & APIC_SV_DIRECTED_IO) &&
        apic_get_bit(s->tmr, vector)) {
        ioapic_eoi_broadcast(vector);
    }
    apic_lint0_eoi(s, vector);
    apic_sync_vapic(s, SYNC_FROM_VAPIC | SYNC_TO_VAPIC);
    apic_update_irq(s);
}

/*
 * A write to the EOI register by the processor itself, as VMX's
 * posted-interrupt processing makes (Intel SDM 325462-093 Vol. 3C, 32.6).
 */
void apic_write_eoi(APICCommonState *s)
{
    apic_eoi(s);
}

void apic_take_requests(APICCommonState *s, uint32_t irr[8])
{
    for (int i = 0; i < 8; i++) {
        irr[i] = s->irr[i];
        s->irr[i] = 0;
        s->isr[i] |= irr[i] & s->tmr[i];
    }
    apic_update_irq(s);
}

int apic_next_vector(APICCommonState *s, int *waiting, bool *in_service)
{
    int irrv = get_highest_priority_int(s->irr);
    int isrv = get_highest_priority_int(s->isr);

    *waiting = 0;
    *in_service = isrv >= 0;
    if (!(s->spurious_vec & APIC_SV_ENABLE)) {
        return -1;
    }
    for (int i = 0; i < 8; i++) {
        *waiting += ctpop32(s->irr[i]);
    }
    return irrv >> 4 > isrv >> 4 ? irrv : -1;
}

void apic_acknowledge(APICCommonState *s, int vector)
{
    if (apic_get_bit(s->irr, vector)) {
        apic_reset_bit(s->irr, vector);
        apic_set_bit(s->isr, vector);
        apic_update_irq(s);
    }
}

/*
 * The vector of the last start-up IPI, which VMX's SIPI VM exits report
 * (Intel SDM 325462-093 Vol. 3C, 30.2.1).
 */
int apic_get_sipi_vector(APICCommonState *s)
{
    return s->sipi_vector;
}

/*
 * A fixed, edge-triggered IPI to a physical destination, as VMX's IPI
 * virtualization sends its notifications (Intel SDM 325462-093 Vol. 3C,
 * 32.1.6.2).
 */
void apic_send_fixed_ipi(uint32_t dest, uint8_t vector)
{
    apic_deliver_irq(0, dest, APIC_DESTMODE_PHYSICAL, APIC_DM_FIXED, vector,
                     APIC_TRIGGER_EDGE);
}

static bool apic_match_dest(APICCommonState *apic, uint32_t dest)
{
    if (is_x2apic_mode(apic)) {
        return apic->initial_apic_id == dest;
    } else {
        return apic->id == (uint8_t)dest;
    }
}

static void apic_find_dest(APICCommonState **apics, uint32_t *deliver_bitmask,
                           uint32_t dest)
{
    APICCommonState *apic = NULL;
    int i;

    for (i = 0; i < max_apics; i++) {
        apic = apics[i];
        if (apic && apic_match_dest(apic, dest)) {
            apic_set_bit(deliver_bitmask, i);
        }
    }
}

/*
 * Deliver interrupt to x2APIC CPUs if it is x2APIC broadcast.
 * Otherwise, deliver interrupt to xAPIC CPUs if it is xAPIC
 * broadcast.
 */
static void apic_get_broadcast_bitmask(APICCommonState **apics,
                                       uint32_t *deliver_bitmask,
                                       bool is_x2apic_broadcast)
{
    int i;
    APICCommonState *apic_iter;

    for (i = 0; i < max_apics; i++) {
        apic_iter = apics[i];
        if (apic_iter) {
            bool apic_in_x2apic = is_x2apic_mode(apic_iter);

            if (is_x2apic_broadcast && apic_in_x2apic) {
                apic_set_bit(deliver_bitmask, i);
            } else if (!is_x2apic_broadcast && !apic_in_x2apic) {
                apic_set_bit(deliver_bitmask, i);
            }
        }
    }
}

static void apic_get_delivery_bitmask(APICCommonState **apics,
                                      uint32_t *deliver_bitmask,
                                      uint32_t dest, uint8_t dest_mode)
{
    APICCommonState *apic;
    int i;

    memset(deliver_bitmask, 0x00, max_apic_words * sizeof(uint32_t));

    /*
     * x2APIC broadcast is delivered to all x2APIC CPUs regardless of
     * destination mode. In case the destination mode is physical, it is
     * broadcasted to all xAPIC CPUs too. Otherwise, if the destination
     * mode is logical, we need to continue checking if xAPIC CPUs accepts
     * the interrupt.
     */
    if (dest == 0xffffffff) {
        if (dest_mode == APIC_DESTMODE_PHYSICAL) {
            memset(deliver_bitmask, 0xff, max_apic_words * sizeof(uint32_t));
            return;
        } else {
            apic_get_broadcast_bitmask(apics, deliver_bitmask, true);
        }
    }

    if (dest_mode == APIC_DESTMODE_PHYSICAL) {
        apic_find_dest(apics, deliver_bitmask, dest);
        /* Any APIC in xAPIC mode will interpret 0xFF as broadcast */
        if (dest == 0xff) {
            apic_get_broadcast_bitmask(apics, deliver_bitmask, false);
        }
    } else {
        /* XXX: logical mode */
        for (i = 0; i < max_apics; i++) {
            apic = apics[i];
            if (apic) {
                /* x2APIC logical mode */
                if (apic->apicbase & MSR_IA32_APICBASE_EXTD) {
                    if ((dest >> 16) == (apic->extended_log_dest >> 16) &&
                        (dest & apic->extended_log_dest & 0xffff)) {
                        apic_set_bit(deliver_bitmask, i);
                    }
                    continue;
                }

                /* xAPIC logical mode */
                dest = (uint8_t)dest;
                if (apic->dest_mode == APIC_DESTMODE_LOGICAL_FLAT) {
                    if (dest & apic->log_dest) {
                        apic_set_bit(deliver_bitmask, i);
                    }
                } else if (apic->dest_mode == APIC_DESTMODE_LOGICAL_CLUSTER) {
                    /*
                     * In cluster model of xAPIC logical mode IPI, 4 higher
                     * bits are used as cluster address, 4 lower bits are
                     * the bitmask for local APICs in the cluster. The IPI
                     * is delivered to an APIC if the cluster address
                     * matches and the APIC's address bit in the cluster is
                     * set in bitmask of destination ID in IPI.
                     *
                     * The cluster address ranges from 0 - 14, the cluster
                     * address 15 (0xf) is the broadcast address to all
                     * clusters.
                     */
                    if ((dest & 0xf0) == 0xf0 ||
                        (dest & 0xf0) == (apic->log_dest & 0xf0)) {
                        if (dest & apic->log_dest & 0x0f) {
                            apic_set_bit(deliver_bitmask, i);
                        }
                    }
               }
            }
        }
    }
}

static void apic_startup(APICCommonState *s, int vector_num)
{
    s->sipi_vector = vector_num;
    apic_interrupt(s, CPU_INTERRUPT_SIPI);
}

void apic_sipi(APICCommonState *s)
{
    if (!s->wait_for_sipi)
        return;
    cpu_x86_load_seg_cache_sipi(s->cpu, s->sipi_vector);
    s->wait_for_sipi = 0;
}

static void apic_deliver(APICCommonState *s, uint32_t dest, uint8_t dest_mode,
                         uint8_t delivery_mode, uint8_t vector_num,
                         uint8_t trigger_mode, uint8_t dest_shorthand)
{
    /* Those of the sender's VMPL, if there are several. */
    APICCommonState **apics = local_apics[s->vmpl];
    APICCommonState *apic_iter;
    uint32_t deliver_bitmask_size = max_apic_words * sizeof(uint32_t);
    g_autofree uint32_t *deliver_bitmask = g_new(uint32_t, max_apic_words);

    /*
     * Sending a vector of 0 to 15 is an error of the sender's, as well as
     * of its targets' (Intel SDM 325462-093 Vol. 3A, 13.5.3).
     */
    if ((delivery_mode == APIC_DM_FIXED || delivery_mode == APIC_DM_LOWPRI) &&
        vector_num < 16) {
        apic_error(s, APIC_ESR_SEND_ILLEGAL_VECT);
    }

    switch (dest_shorthand) {
    case 0:
        apic_get_delivery_bitmask(apics, deliver_bitmask, dest, dest_mode);
        break;
    case 1:
        memset(deliver_bitmask, 0x00, deliver_bitmask_size);
        /*
         * The self and all-but-self cases do not use apic_match_dest() and
         * directly fill in deliver_bitmask; the bitmask's indexes in turn
         * map to local_apics[] slots which are never changed even if the
         * xAPIC id is modified.  So use s->initial_apic_id instead of s->id.
         */
        apic_set_bit(deliver_bitmask, s->initial_apic_id);
        break;
    case 2:
        memset(deliver_bitmask, 0xff, deliver_bitmask_size);
        break;
    case 3:
        memset(deliver_bitmask, 0xff, deliver_bitmask_size);
        apic_reset_bit(deliver_bitmask, s->initial_apic_id);
        break;
    }

    switch (delivery_mode) {
        case APIC_DM_INIT:
            {
                int trig_mode = (s->icr[0] >> 15) & 1;
                int level = (s->icr[0] >> 14) & 1;
                if (level == 0 && trig_mode == 1) {
                    foreach_apic(apics, apic_iter, deliver_bitmask,
                                 apic_iter->arb_id = apic_iter->id );
                    return;
                }
            }
            break;

        case APIC_DM_SIPI:
            foreach_apic(apics, apic_iter, deliver_bitmask,
                         apic_startup(apic_iter, vector_num) );
            return;
    }

    apic_bus_deliver(apics, deliver_bitmask, delivery_mode, vector_num,
                     trigger_mode);
}

static bool apic_check_pic(APICCommonState *s)
{
    if (!apic_accept_pic_intr(s) || !pic_get_output(isa_pic)) {
        return false;
    }
    apic_deliver_pic_intr(s, 1);
    return true;
}

int apic_get_interrupt(APICCommonState *s)
{
    int intno;

    /* if the APIC is installed or enabled, we let the 8259 handle the
       IRQs */
    if (!s)
        return -1;
    if (!(s->spurious_vec & APIC_SV_ENABLE))
        return -1;

    apic_sync_vapic(s, SYNC_FROM_VAPIC);
    intno = apic_irq_pending(s);

    /* if there is an interrupt from the 8259, let the caller handle
     * that first since ExtINT interrupts ignore the priority.
     */
    if (intno == 0 ||
        (apic_extint_open(s) && pic_get_output(isa_pic) && apic_check_pic(s))) {
        apic_sync_vapic(s, SYNC_TO_VAPIC);
        return -1;
    } else if (intno < 0) {
        apic_sync_vapic(s, SYNC_TO_VAPIC);
        return s->spurious_vec & 0xff;
    }
    apic_reset_bit(s->irr, intno);
    apic_set_bit(s->isr, intno);
    apic_sync_vapic(s, SYNC_TO_VAPIC);

    apic_update_irq(s);

    return intno;
}

int apic_accept_pic_intr(APICCommonState *s)
{
    uint32_t lvt0;

    if (!s)
        return -1;
    if (s->vmpl != device_vmpl) {
        return 0;
    }

    lvt0 = s->lvt[APIC_LVT_LINT0];

    if ((s->apicbase & MSR_IA32_APICBASE_ENABLE) == 0 ||
        (lvt0 & APIC_LVT_MASKED) == 0)
        return isa_pic != NULL;

    return 0;
}

/*
 * Whether the processor acknowledges the 8259 for its interrupts: where LINT0
 * takes them in ExtINT mode, or as the INTR pin of a globally disabled local
 * APIC, or of a processor without one; in fixed mode, LINT0 delivers its own
 * vector (Intel SDM 325462-093 Vol. 3A, 7.3.1 and 13.5.1).
 */
bool apic_extint_open(APICCommonState *s)
{
    uint32_t lvt0;

    if (!s) {
        return true;
    }
    if (s->vmpl != device_vmpl) {
        return false;
    }
    lvt0 = s->lvt[APIC_LVT_LINT0];
    if ((s->apicbase & MSR_IA32_APICBASE_ENABLE) == 0) {
        return isa_pic != NULL;
    }
    return !(lvt0 & APIC_LVT_MASKED) && ((lvt0 >> 8) & 7) == APIC_DM_EXTINT &&
           isa_pic != NULL;
}

/*
 * TSC-deadline mode, where the timer fires once the TSC reaches
 * IA32_TSC_DEADLINE, which it then clears; the initial count is ignored,
 * the current count reads 0, and entering or leaving the mode disarms the
 * timer (Intel SDM 325462-093 Vol. 3A, 13.5.4.1).
 */
static bool apic_lvtt_tsc_deadline(APICCommonState *s)
{
    return (s->lvt[APIC_LVT_TIMER] & (3 << APIC_LVT_TIMER_SHIFT)) ==
           APIC_LVT_TIMER_TSCDEADLINE &&
           (s->cpu->env.features[FEAT_1_ECX] & CPUID_EXT_TSC_DEADLINE_TIMER);
}

/* The CPU's IA32_TSC_DEADLINE, of which each VMPL above 0 has its own. */
static uint64_t *apic_deadline(APICCommonState *s)
{
    return s->vmpl ? &s->tsc_deadline : &s->cpu->env.tsc_deadline;
}

/* The processor's TSC, not the one an SVM guest sees. */
static uint64_t apic_tsc(APICCommonState *s)
{
    return cpu_get_tsc(&s->cpu->env) + s->cpu->env.tsc_written_delta;
}

static void apic_tsc_deadline_update(APICCommonState *s)
{
    uint64_t deadline = *apic_deadline(s);
    uint64_t tsc;

    s->timer_expiry = -1;
    if (!deadline) {
        timer_del(s->timer);
        return;
    }
    tsc = apic_tsc(s);
    s->next_time = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                   (deadline > tsc ? cpu_tsc_ticks_ns(&s->cpu->env, deadline - tsc) : 0);
    s->timer_expiry = s->next_time;
    timer_mod(s->timer, s->next_time);
}

static void apic_timer_update(APICCommonState *s, int64_t current_time)
{
    if (apic_lvtt_tsc_deadline(s)) {
        apic_tsc_deadline_update(s);
    } else if (apic_next_timer(s, current_time)) {
        timer_mod(s->timer, s->next_time);
    } else {
        timer_del(s->timer);
    }
}

static void apic_timer(void *opaque)
{
    APICCommonState *s = opaque;

    if (apic_lvtt_tsc_deadline(s)) {
        if (!*apic_deadline(s) ||
            apic_tsc(s) < *apic_deadline(s)) {
            apic_tsc_deadline_update(s);
            return;
        }
        *apic_deadline(s) = 0;
        s->timer_expiry = -1;
        apic_local_deliver(s, APIC_LVT_TIMER);
        return;
    }
    apic_local_deliver(s, APIC_LVT_TIMER);
    apic_timer_update(s, s->next_time);
}

uint64_t apic_get_tsc_deadline(APICCommonState *s)
{
    return apic_lvtt_tsc_deadline(s) ? *apic_deadline(s) : 0;
}

void apic_set_tsc_deadline(APICCommonState *s, uint64_t deadline)
{
    if (!apic_lvtt_tsc_deadline(s)) {
        return;
    }
    /* A deadline the TSC has reached fires as the write completes. */
    if (deadline && apic_tsc(s) >= deadline) {
        *apic_deadline(s) = 0;
        s->timer_expiry = -1;
        timer_del(s->timer);
        apic_local_deliver(s, APIC_LVT_TIMER);
        return;
    }
    *apic_deadline(s) = deadline;
    apic_tsc_deadline_update(s);
}

/* A write of the TSC moves the time a deadline comes at. */
void apic_tsc_changed(APICCommonState *s)
{
    uint32_t id = s->initial_apic_id;

    for (int i = 0; i < APIC_VMPL_NB; i++) {
        s = local_apics[i][id];
        if (s && apic_lvtt_tsc_deadline(s)) {
            apic_tsc_deadline_update(s);
        }
    }
}

static int apic_register_read(APICCommonState *s, int index, uint64_t *value)
{
    uint32_t val;
    int ret = 0;

    switch(index) {
    case 0x02: /* id */
        if (is_x2apic_mode(s)) {
            val = s->initial_apic_id;
        } else {
            val = s->id << 24;
        }
        break;
    case 0x03: /* version */
        val = s->version | ((APIC_LVT_NB - 1) << 16) |
              (apic_ext_space(s) ? APIC_VERSION_EXT_SPACE : 0);
        break;
    case 0x08:
        apic_sync_vapic(s, SYNC_FROM_VAPIC);
        if (apic_report_tpr_access) {
            cpu_report_tpr_access(&s->cpu->env, TPR_ACCESS_READ);
        }
        val = s->tpr;
        break;
    case 0x09:
        val = apic_get_arb_pri(s);
        break;
    case 0x0a:
        /* ppr */
        val = apic_get_ppr(s);
        break;
    case 0x0b:
        val = 0;
        break;
    case 0x0d:
        if (is_x2apic_mode(s)) {
            val = s->extended_log_dest;
        } else {
            val = s->log_dest << 24;
        }
        break;
    case 0x0e:
        if (is_x2apic_mode(s)) {
            val = 0;
            ret = -1;
        } else {
            val = (s->dest_mode << 28) | 0xfffffff;
        }
        break;
    case 0x0f:
        val = s->spurious_vec;
        break;
    case 0x10 ... 0x17:
        val = s->isr[index & 7];
        break;
    case 0x18 ... 0x1f:
        val = s->tmr[index & 7];
        break;
    case 0x20 ... 0x27:
        val = s->irr[index & 7];
        break;
    case 0x28:
        val = s->esr;
        break;
    case 0x30:
    case 0x31:
        val = s->icr[index & 1];
        break;
    case 0x32 ... 0x37:
        val = s->lvt[index - 0x32];
        break;
    case 0x38:
        val = s->initial_count;
        break;
    case 0x39:
        val = apic_lvtt_tsc_deadline(s) ? 0 : apic_get_current_count(s);
        break;
    case 0x3e:
        val = s->divide_conf;
        break;
    case 0x40:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        val = apic_get_ext_feature(s);
        break;
    case 0x41:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        val = s->ext_ctrl;
        break;
    case 0x42:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        val = 0;
        break;
    case 0x48 ... 0x4f:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        val = s->ier[index & 7];
        break;
    case 0x50 ... 0x50 + APIC_EILVT_NB - 1:
        if (!apic_eilvt_valid(s, index)) {
            goto illegal;
        }
        val = s->eilvt[index - 0x50];
        break;
    default:
    illegal:
        apic_error(s, APIC_ESR_ILLEGAL_ADDRESS);
        val = 0;
        ret = -1;
        break;
    }

    trace_apic_register_read(index, val);
    *value = val;
    return ret;
}

static uint64_t apic_mem_read(void *opaque, hwaddr addr, unsigned size)
{
    APICCommonState *s = cpu_get_current_apic();
    uint64_t val;
    int index;

    if (size < 4) {
        return 0;
    }

    if (!s) {
        return -1;
    }

    /* if the xAPIC is disabled, return early. */
    if (!(s->apicbase & MSR_IA32_APICBASE_ENABLE)) {
        return 0xffffffff;
    }

    if (is_x2apic_mode(s)) {
        return 0xffffffff;
    }

    index = (addr >> 4) & 0xff;
    apic_register_read(s, index, &val);

    return val;
}

/*
 * The registers of x2APIC mode, by MSR address from 800h, as Intel SDM
 * 325462-093 Vol. 3A, Table 13-6 lists them, but the LVT CMCI register,
 * which this local APIC lacks: accesses to the others, reads of the
 * write-only ones, and writes of the read-only ones raise #GP.
 */
static bool x2apic_register_exists(APICCommonState *s, int index)
{
    switch (index) {
    case 0x02 ... 0x03:
    case 0x08:
    case 0x0a ... 0x0b:
    case 0x0d:
    case 0x0f ... 0x28:
    case 0x30:
    case 0x32 ... 0x39:
    case 0x3e ... 0x3f:
        return true;
    /*
     * AMD's extended space (AMD64 Architecture Programmer's Manual Volume
     * 2, 24593 rev. 3.45, Table 16-6).
     */
    case 0x40 ... 0x42:
    case 0x48 ... 0x4f:
        return apic_ext_space(s);
    case 0x50 ... 0x50 + APIC_EILVT_NB - 1:
        return apic_eilvt_valid(s, index);
    }
    return false;
}

static bool x2apic_register_read_only(int index)
{
    switch (index) {
    case 0x02 ... 0x03:
    case 0x0a:
    case 0x0d:
    case 0x10 ... 0x27:
    case 0x39:
    case 0x40:
        return true;
    }
    return false;
}

int apic_msr_read(APICCommonState *s, int index, uint64_t *val)
{
    if (!s) {
        return -1;
    }

    if (!is_x2apic_mode(s)) {
        return -1;
    }

    /* EOI and SELF IPI are write-only. */
    if (!x2apic_register_exists(s, index) || index == 0x0b || index == 0x3f) {
        return -1;
    }

    return apic_register_read(s, index, val);
}

static void apic_send_msi(MSIMessage *msi)
{
    uint64_t addr = msi->address;
    uint32_t data = msi->data;
    uint32_t dest = (addr & MSI_ADDR_DEST_ID_MASK) >> MSI_ADDR_DEST_ID_SHIFT;
    /*
     * The higher 3 bytes of destination id is stored in higher word of
     * msi address. See x86_iommu_irq_to_msi_message()
     */
    dest = dest | (addr >> 32);
    uint8_t vector = (data & MSI_DATA_VECTOR_MASK) >> MSI_DATA_VECTOR_SHIFT;
    uint8_t dest_mode = (addr >> MSI_ADDR_DEST_MODE_SHIFT) & 0x1;
    uint8_t trigger_mode = (data >> MSI_DATA_TRIGGER_SHIFT) & 0x1;
    uint8_t delivery = (data >> MSI_DATA_DELIVERY_MODE_SHIFT) & 0x7;
    /* XXX: Ignore redirection hint. */
#ifdef CONFIG_MSHV
    if (mshv_enabled()) {
        mshv_request_interrupt(mshv_state, delivery, vector, dest,
                               dest_mode, trigger_mode);
        return;
    }
#endif
    apic_deliver_irq(device_vmpl, dest, dest_mode, delivery, vector,
                     trigger_mode);
}

static int apic_register_write(APICCommonState *s, int index, uint64_t val)
{
    trace_apic_register_write(index, val);

    switch(index) {
    case 0x02:
        if (is_x2apic_mode(s)) {
            return -1;
        }

        s->id = (val >> 24);
        break;
    case 0x03:
        break;
    case 0x08:
        if (apic_report_tpr_access) {
            cpu_report_tpr_access(&s->cpu->env, TPR_ACCESS_WRITE);
        }
        s->tpr = val;
        apic_sync_vapic(s, SYNC_TO_VAPIC);
        apic_update_irq(s);
        break;
    case 0x09:
    case 0x0a:
        break;
    case 0x0b: /* EOI */
        apic_eoi(s);
        break;
    case 0x0d:
        if (is_x2apic_mode(s)) {
            return -1;
        }

        s->log_dest = val >> 24;
        break;
    case 0x0e:
        if (is_x2apic_mode(s)) {
            return -1;
        }

        s->dest_mode = val >> 28;
        break;
    case 0x0f:
        s->spurious_vec = val & 0x1ff;
        if (s->spurious_vec & APIC_SV_ENABLE) {
            apic_guess_device_vmpl(s);
        }
        apic_update_irq(s);
        break;
    case 0x10 ... 0x17:
    case 0x18 ... 0x1f:
    case 0x20 ... 0x27:
        break;
    case 0x28:
        /*
         * A write shows the errors since the last one and rearms the error
         * interrupt (Intel SDM 325462-093 Vol. 3A, 13.5.3).
         */
        s->esr = s->esr_pending;
        s->esr_pending = 0;
        s->error_disarmed = false;
        break;
    case 0x30: {
        uint32_t dest;

        s->icr[0] = val;
        if (is_x2apic_mode(s)) {
            s->icr[1] = val >> 32;
            dest = s->icr[1];
        } else {
            dest = (s->icr[1] >> 24) & 0xff;
        }

        apic_deliver(s, dest, (s->icr[0] >> 11) & 1,
                     (s->icr[0] >> 8) & 7, (s->icr[0] & 0xff),
                     (s->icr[0] >> 15) & 1, (s->icr[0] >> 18) & 3);
        break;
    }
    case 0x31:
        if (is_x2apic_mode(s)) {
            return -1;
        }

        s->icr[1] = val;
        break;
    case 0x32 ... 0x37:
        {
            int n = index - 0x32;
            bool deadline = apic_lvtt_tsc_deadline(s);
            uint32_t count = 0;
            bool mode_change = n == APIC_LVT_TIMER && !deadline &&
                ((s->lvt[n] ^ val) & APIC_LVT_TIMER_PERIODIC);

            if (mode_change) {
                count = apic_get_current_count(s);
            }
            /*
             * Remote IRR is read-only (Intel SDM 325462-093 Vol. 3A,
             * 13.5.1).
             */
            if (n == APIC_LVT_LINT0 || n == APIC_LVT_LINT1) {
                val = (val & ~APIC_LVT_REMOTE_IRR) |
                      (s->lvt[n] & APIC_LVT_REMOTE_IRR);
            }
            s->lvt[n] = val;
            if (n == APIC_LVT_TIMER) {
                int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

                if (deadline != apic_lvtt_tsc_deadline(s)) {
                    s->initial_count = 0;
                    *apic_deadline(s) = 0;
                } else if (mode_change) {
                    /*
                     * A change between one-shot and periodic does not start
                     * the timer (Intel SDM 325462-093 Vol. 3A, 13.5.4): the
                     * count goes on from where it is, and stays at 0.
                     */
                    if (count) {
                        s->initial_count_load_time = now -
                            ((int64_t)(s->initial_count - count) <<
                             s->count_shift) * s->cycle_ns;
                    } else {
                        s->timer_stopped = true;
                    }
                }
                apic_timer_update(s, now);
            } else if (n == APIC_LVT_LINT0 && apic_check_pic(s)) {
                apic_update_irq(s);
            }
        }
        break;
    case 0x38:
        if (apic_lvtt_tsc_deadline(s)) {
            break;
        }
        s->initial_count = val;
        s->initial_count_load_time = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->timer_stopped = false;
        apic_timer_update(s, s->initial_count_load_time);
        break;
    case 0x39:
        break;
    case 0x3e:
        {
            int v;
            s->divide_conf = val & 0xb;
            v = (s->divide_conf & 3) | ((s->divide_conf >> 1) & 4);
            s->count_shift = (v + 1) & 7;
        }
        break;
    case 0x3f: {
        int vector = val & 0xff;

        if (!is_x2apic_mode(s)) {
            return -1;
        }

        /*
         * Self IPI is identical to IPI with
         * - Destination shorthand: 1 (Self)
         * - Trigger mode: 0 (Edge)
         * - Delivery mode: 0 (Fixed)
         */
        apic_deliver(s, 0, 0, APIC_DM_FIXED, vector, 0, 1);

        break;
    }
    case 0x40:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        break;
    case 0x41:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        s->ext_ctrl = val & (APIC_EXT_CTRL_IER | APIC_EXT_CTRL_SEOI);
        apic_update_irq(s);
        break;
    case 0x42:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        if (s->ext_ctrl & APIC_EXT_CTRL_SEOI) {
            apic_specific_eoi(s, val & 0xff);
        }
        break;
    case 0x48 ... 0x4f:
        if (!apic_ext_space(s)) {
            goto illegal;
        }
        /* The control register enables writes (bits 15:0 are reserved). */
        if (s->ext_ctrl & APIC_EXT_CTRL_IER) {
            s->ier[index & 7] = index == 0x48 ? val | 0xffff : val;
            apic_update_irq(s);
        }
        break;
    case 0x50 ... 0x50 + APIC_EILVT_NB - 1:
        if (!apic_eilvt_valid(s, index)) {
            goto illegal;
        }
        /* The vector, message type, and mask. */
        s->eilvt[index - 0x50] = val & (APIC_LVT_MASKED | 0x7ff);
        break;
    default:
    illegal:
        apic_error(s, APIC_ESR_ILLEGAL_ADDRESS);
        return -1;
    }

    return 0;
}

/*
 * The ICR writes that SENDUIPI sends its notification with (Intel SDM
 * 325462-093 Vol. 3C, 32.7): NDST[15:8] to ICR_HI and then the vector to
 * ICR_LO in xAPIC mode, the ICR as WRMSR to 830H writes it in x2APIC mode.
 */
void apic_send_user_ipi(APICCommonState *s, uint32_t ndst, uint8_t vector)
{
    if (is_x2apic_mode(s)) {
        apic_register_write(s, 0x30, (uint64_t)ndst << 32 | vector);
    } else {
        apic_register_write(s, 0x31, (ndst >> 8 & 0xff) << 24);
        apic_register_write(s, 0x30, vector);
    }
}

static void apic_mem_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    APICCommonState *s = cpu_get_current_apic();
    int index = (addr >> 4) & 0xff;

    if (size < 4) {
        return;
    }

    if (addr > 0xfff || !index) {
        /*
         * MSI and MMIO APIC are at the same memory location,
         * but actually not on the global bus: MSI is on PCI bus
         * APIC is connected directly to the CPU.
         * Mapping them on the global bus happens to work because
         * MSI registers are reserved in APIC MMIO and vice versa.
         */
        MSIMessage msi = { .address = addr, .data = val };
        apic_send_msi(&msi);
        return;
    }

    if (!s) {
        return;
    }

    /*
     * The registers are not there while the APIC is disabled, nor in x2APIC
     * mode (Intel SDM 325462-093 Vol. 3A, 13.4.3 and Table 13-7).
     */
    if (!(s->apicbase & MSR_IA32_APICBASE_ENABLE) || is_x2apic_mode(s)) {
        return;
    }

    apic_register_write(s, index, val);
}

int apic_msr_write(APICCommonState *s, int index, uint64_t val)
{
    if (!s) {
        return -1;
    }

    if (!is_x2apic_mode(s)) {
        return -1;
    }

    if (!x2apic_register_exists(s, index) ||
        x2apic_register_read_only(index)) {
        return -1;
    }
    /*
     * Bits 63:32 are reserved but in the ICR, as are TPR bits 31:8 and
     * SELF IPI's (the vector alone), and EOI and ESR take only 0.
     */
    if ((index != 0x30 && (val >> 32)) ||
        ((index == 0x08 || index == 0x3f) && (val & ~0xffULL)) ||
        ((index == 0x0b || index == 0x28) && val)) {
        return -1;
    }

    return apic_register_write(s, index, val);
}

static void apic_pre_save(APICCommonState *s)
{
    apic_sync_vapic(s, SYNC_FROM_VAPIC);
}

static void apic_post_load(APICCommonState *s)
{
    if (s->timer_expiry != -1) {
        timer_mod(s->timer, s->timer_expiry);
    } else {
        timer_del(s->timer);
    }
    apic_moved_update(s);
}

static const MemoryRegionOps apic_io_ops = {
    .read = apic_mem_read,
    .write = apic_mem_write,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void apic_realize(DeviceState *dev, Error **errp)
{
    APICCommonState *s = APIC(dev);

    if (s->cpu->extapic_lvts > APIC_EILVT_NB) {
        error_setg(errp, "extapic-lvts must be at most %d", APIC_EILVT_NB);
        return;
    }
    if (kvm_enabled()) {
        warn_report("Userspace local APIC is deprecated for KVM.");
        warn_report("Do not use kernel-irqchip except for the -M isapc machine type.");
    }

    memory_region_init_io(&s->io_memory, OBJECT(s), &apic_io_ops, s, "apic-msi",
                          APIC_SPACE_SIZE);

    /*
     * apic-msi's apic_mem_write can call into ioapic_eoi_broadcast, which can
     * write back to apic-msi. As such mark the apic-msi region re-entrancy
     * safe.
     */
    s->io_memory.disable_reentrancy_guard = true;

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, apic_timer, s);

    /*
     * The --machine none does not call apic_set_max_apic_id before creating
     * apic, so we need to call it here and set it to 1 which is the max cpus
     * in machine none.
     */
    if (!local_apics[0]) {
        apic_set_max_apic_id(1);
    }
    local_apics[s->vmpl][s->initial_apic_id] = s;

    msi_nonbroken = true;
}

static void apic_unrealize(DeviceState *dev)
{
    APICCommonState *s = APIC(dev);

    timer_free(s->timer);
    local_apics[s->vmpl][s->initial_apic_id] = NULL;
}

static void apic_class_init(ObjectClass *klass, const void *data)
{
    APICCommonClass *k = APIC_COMMON_CLASS(klass);

    k->realize = apic_realize;
    k->unrealize = apic_unrealize;
    k->set_base = apic_set_base;
    k->set_tpr = apic_set_tpr;
    k->get_tpr = apic_get_tpr;
    k->vapic_base_update = apic_vapic_base_update;
    k->external_nmi = apic_external_nmi;
    k->pre_save = apic_pre_save;
    k->post_load = apic_post_load;
    k->send_msi = apic_send_msi;
}

static const TypeInfo apic_info = {
    .name          = TYPE_APIC,
    .instance_size = sizeof(APICCommonState),
    .parent        = TYPE_APIC_COMMON,
    .class_init    = apic_class_init,
};

static void apic_register_types(void)
{
    type_register_static(&apic_info);
}

type_init(apic_register_types)
