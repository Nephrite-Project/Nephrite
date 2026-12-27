/*
 * Alternate Injection for SEV-SNP guests under TCG
 *
 * A vCPU at a VMPL that has it takes no event from the hypervisor, but from its
 * VMSA, where the software at a more privileged VMPL leaves them: the event to
 * inject in EVENTINJ, and a virtual interrupt or NMI in VINTR_CTRL. Section
 * numbers are of the AMD64 Architecture Programmer's Manual Volume 2, 24593
 * rev. 3.46.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "coco.h"
#include "accel/tcg/cpu-loop.h"
#include "sev.h"
#include "svm.h"
#include "tcg/helper-tcg.h"

/* VINTR_CTRL's bits beyond those of the VMCB's field (15.36.16). */
#define VINTR_INT_SHADOW        (1ULL << 10)
#define VINTR_VECTOR_SHIFT      32
/* EVENTINJ's V, in all of its 64 bits. */
#define EVENTINJ_V              (1ULL << 31)
/* What VMRUN takes from there, and what #VMEXIT writes back. */
#define VINTR_LOAD              (V_TPR_MASK | V_IRQ_MASK | V_GIF_MASK | \
                                 V_NMI_PENDING_MASK | V_NMI_BLOCKING_MASK | \
                                 V_NMI_ENABLE_MASK | V_INTR_PRIO_MASK | \
                                 V_IGN_TPR_MASK)
#define VINTR_SAVE              (V_TPR_MASK | V_IRQ_MASK | \
                                 V_NMI_PENDING_MASK | V_NMI_BLOCKING_MASK)

/* Virtual NMIs came after Family 19h Models 00h to 0Fh (PPR 55898). */
static bool vnmi_supported(CPUX86State *env)
{
    return x86_cpu_family(env->cpuid_version) != 0x19 ||
           x86_cpu_model(env->cpuid_version) >= 0x10;
}

const char *x86_alternate_illegal(const struct sev_es_save_area *v)
{
    uint64_t inj = le64_to_cpu(v->event_inj);
    unsigned int vector = inj & SVM_EVTINJ_VEC_MASK;

    if (!(inj & EVENTINJ_V)) {
        return NULL;
    }
    switch (inj & SVM_EVTINJ_TYPE_MASK) {
    case SVM_EVTINJ_TYPE_INTR:
    case SVM_EVTINJ_TYPE_NMI:
        return NULL;
    case SVM_EVTINJ_TYPE_EXEPT:
        /* 15.20, and 15.35.8 for vectors 3 and 4. */
        if (vector < 32 && (vector < EXCP02_NMI || vector > EXCP04_INTO)) {
            return NULL;
        }
        return "EVENTINJ has a vector that cannot be injected";
    default:
        return "EVENTINJ has a type that cannot be injected";
    }
}

void x86_alternate_load(CPUX86State *env, const struct sev_es_save_area *v)
{
    CPUState *cs = env_cpu(env);
    uint64_t ctrl = le64_to_cpu(v->vintr_ctrl);

    env->coco.alternate = env->coco.features & SVM_SEV_FEAT_ALTERNATE_INJ;
    if (!env->coco.alternate) {
        if (env->hflags2 & HF2_VINTR_MASK) {
            env->hflags2 &= ~HF2_VINTR_MASK;
            env->int_ctl = 0;
            cpu_reset_interrupt(cs, CPU_INTERRUPT_VIRQ);
        }
        return;
    }
    /* CR8 is V_TPR, which no APIC knows of. */
    env->hflags2 |= HF2_VINTR_MASK;
    env->int_ctl = ctrl & VINTR_LOAD;
    if (!vnmi_supported(env)) {
        env->int_ctl &= ~(V_NMI_PENDING_MASK | V_NMI_BLOCKING_MASK |
                          V_NMI_ENABLE_MASK);
    }
    env->svm_int_vector = ctrl >> VINTR_VECTOR_SHIFT & 0xff;
    if (ctrl & VINTR_INT_SHADOW) {
        env->hflags |= HF_INHIBIT_IRQ_MASK;
    }
    env->coco.inject = le64_to_cpu(v->event_inj);
    cpu_set_interrupt(cs, CPU_INTERRUPT_VIRQ);
}

void x86_alternate_save(CPUX86State *env, struct sev_es_save_area *v)
{
    uint64_t ctrl = le64_to_cpu(v->vintr_ctrl);

    if (!env->coco.alternate) {
        return;
    }
    ctrl &= ~(VINTR_SAVE | VINTR_INT_SHADOW);
    ctrl |= env->int_ctl & VINTR_SAVE;
    if (env->hflags & HF_INHIBIT_IRQ_MASK) {
        ctrl |= VINTR_INT_SHADOW;
    }
    v->vintr_ctrl = cpu_to_le64(ctrl);
    /* What was injected is no longer there to be. */
    v->event_inj = cpu_to_le64(env->coco.inject);
    env->coco.alternate = false;
}

static bool alternate_vnmi(const CPUX86State *env)
{
    return (env->int_ctl & V_NMI_ENABLE_MASK) &&
           (env->int_ctl & V_NMI_PENDING_MASK) &&
           !(env->int_ctl & V_NMI_BLOCKING_MASK) &&
           !(env->hflags & HF_INHIBIT_IRQ_MASK);
}

static bool alternate_virq(const CPUX86State *env)
{
    return ctl_has_irq((CPUX86State *)env) && x86_cpu_interrupts_enabled(env);
}

/* Whether something waits for the vCPU: REQUEST has the hypervisor's part. */
bool x86_alternate_pending(const CPUX86State *env, int request)
{
    return (env->coco.inject & EVENTINJ_V) || alternate_vnmi(env) ||
           alternate_virq(env) ||
           ((request & (CPU_INTERRUPT_HARD | CPU_INTERRUPT_NMI |
                        CPU_INTERRUPT_MCE)) && x86_snp_event_vmpl(env) >= 0);
}

/* EVENTINJ, before the first instruction and whatever blocks events (15.20). */
static void alternate_inject(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint64_t inj = env->coco.inject;
    unsigned int vector = inj & SVM_EVTINJ_VEC_MASK;

    env->coco.inject = 0;
    switch (inj & SVM_EVTINJ_TYPE_MASK) {
    case SVM_EVTINJ_TYPE_INTR:
        do_interrupt_x86_hardirq(env, vector, 1);
        break;
    case SVM_EVTINJ_TYPE_NMI:
        if (env->int_ctl & V_NMI_ENABLE_MASK) {
            env->int_ctl |= V_NMI_BLOCKING_MASK;
        }
        do_interrupt_x86_hardirq(env, EXCP02_NMI, 1);
        break;
    default:
        cs->exception_index = vector;
        env->error_code = inj >> 32;
        env->exception_is_int = 0;
        env->exception_next_eip = -1;
        cpu_loop_exit(cs);
    }
}

/* At an instruction boundary: whether the vCPU took an event. */
bool x86_alternate_event(CPUX86State *env, int request)
{
    if (env->coco.inject & EVENTINJ_V) {
        alternate_inject(env);
        return true;
    }
    if (request & (CPU_INTERRUPT_HARD | CPU_INTERRUPT_NMI |
                   CPU_INTERRUPT_MCE)) {
        int vmpl = x86_snp_event_vmpl(env);

        if (vmpl >= 0) {
            /*
             * The hypervisor runs the VMPL that can take it, which goes on
             * from where it asked for this one.
             */
            x86_snp_leave(env, vmpl, SVM_EXIT_INTR);
            return false;
        }
    }
    if (alternate_vnmi(env)) {
        env->int_ctl = (env->int_ctl & ~V_NMI_PENDING_MASK) |
                       V_NMI_BLOCKING_MASK;
        do_interrupt_x86_hardirq(env, EXCP02_NMI, 1);
        return true;
    }
    if (alternate_virq(env)) {
        env->int_ctl &= ~V_IRQ_MASK;
        do_interrupt_x86_hardirq(env, env->svm_int_vector & 0xff, 1);
        return true;
    }
    return false;
}
