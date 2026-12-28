/*
 * SEV-SNP guests under TCG: the VMSAs that a vCPU runs from
 *
 * The hypervisor's part in SNP AP Creation and, for a guest with several
 * VMPLs, in SNP Run VMPL (SEV-ES Guest-Hypervisor Communication Block
 * Standardization, 56421 rev. 2.04, 4.1.9 and 4.1.14). A vCPU has a VMSA for
 * each VMPL that it runs at, of which it runs one at a time: that one's
 * registers are in CPUX86State, the others' in their pages.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/units.h"
#include "cpu.h"
#include "coco.h"
#include "exec/target_page.h"
#include "hw/i386/apic.h"
#include "sev.h"
#include "svm.h"
#include "tcg/helper-tcg.h"

/*
 * The VMSA that the guest was launched with, where no page of its has it: KVM
 * has it outside of the guest's memory.
 */
#define VMSA_LAUNCHED   (-1ULL)
/*
 * VINTR_CTRL's BUSY, which holds VMRUN off: under Alternate Injection, and on a
 * processor with Secure AVIC for any guest (15.36.16 and 15.36.21.2).
 */
#define VINTR_BUSY      (1ULL << 63)

/* The bits of interrupt_request that are a VMPL's rather than the vCPU's. */
#define VMPL_REQUESTS   (CPU_INTERRUPT_HARD | CPU_INTERRUPT_NMI | \
                         CPU_INTERRUPT_SMI | CPU_INTERRUPT_INIT | \
                         CPU_INTERRUPT_SIPI)

/* A request for a vCPU, which that one carries out: to run the VMSA, or not. */
typedef struct APCreation {
    CPUState *cs;
    bool create;
    uint8_t vmpl;
    uint64_t vmsa;
    uint64_t features;
} APCreation;

/* The VMSA of VMPL, read or written, or why it cannot be. */
static const char *vmsa_access(CPUX86State *env, unsigned int vmpl,
                               uint8_t *page, bool write)
{
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];
    uint32_t *flags;

    if (v->vmsa == VMSA_LAUNCHED) {
        if (!env->coco.launched) {
            env->coco.launched = g_malloc0(TARGET_PAGE_SIZE);
        }
        memcpy(write ? env->coco.launched : page,
               write ? page : env->coco.launched, TARGET_PAGE_SIZE);
        return NULL;
    }
    RCU_READ_LOCK_GUARD();
    flags = coco_page_flags(v->vmsa, NULL, NULL);
    if (!flags || !(*flags & COCO_PAGE_VMSA)) {
        /* Table 15-40 of AMD64 APM Volume 2, 24593 rev. 3.46. */
        return "RMPADJUST did not make the page a VMSA";
    }
    if (!(write ? coco_private_write(v->vmsa, page, TARGET_PAGE_SIZE)
                : coco_private_read(v->vmsa, page, TARGET_PAGE_SIZE))) {
        return "the page is not private";
    }
    return NULL;
}

/*
 * The processor marks the VMSA as in use between VMRUN and #VMEXIT (15.36.12),
 * which is while a vCPU is in cpu_exec() here. The answer can be outdated at
 * once, as there.
 */
bool x86_snp_vmsa_in_use(hwaddr gpa, hwaddr size)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        const X86CocoVCPU *c = &cpu_env(cs)->coco;

        if (qatomic_read(&cs->running) && !c->offline &&
            c->vmpls[c->slot].vmsa - gpa < size) {
            return true;
        }
    }
    return false;
}

/* The vCPU has nothing to run until the guest gives it a VMSA. */
static void vmpl_offline(CPUState *cs)
{
    cpu_env(cs)->coco.offline = true;
    cs->halted = 1;
}

static void vmpl_refused(CPUState *cs, unsigned int vmpl, const char *why)
{
    uint64_t vmsa = cpu_env(cs)->coco.vmpls[vmpl].vmsa;

    vmpl_offline(cs);
    if (vmsa == VMSA_LAUNCHED) {
        x86_coco_stop(cs, "SEV-SNP: VMRUN refuses the launch's VMSA of CPU "
                      "%d: %s", cs->cpu_index, why);
    } else {
        x86_coco_stop(cs, "SEV-SNP: VMRUN refuses the VMSA at 0x%" PRIx64
                      " of CPU %d: %s", vmsa, cs->cpu_index, why);
    }
}

/*
 * What the hypervisor keeps of the VMPL that ran, next to its VMSA. Its APIC
 * goes on by itself.
 */
static void vmpl_park(CPUState *cs)
{
    CPUX86State *env = cpu_env(cs);
    X86CocoVMPL *v = &env->coco.vmpls[env->coco.slot];

    x86_doorbell_sync(env, false);
    v->ghcb = env->coco.ghcb;
    v->ghcb_registered = env->coco.ghcb_registered;
    v->doorbell = env->coco.doorbell;
    v->hold = env->coco.hold;
    v->wait_sipi = env->coco.wait_sipi;
    v->started = env->coco.started;
    v->sipi_early = env->coco.sipi_early;
    v->savic = env->coco.savic;
    v->halted = cs->halted;
    v->nmi_masked = env->hflags2 & HF2_NMI_MASK;
    v->irq_masked = !x86_cpu_interrupts_enabled(env);
    v->nmi_second = env->nmi_second;
    v->nmi_source = qatomic_xchg(&env->nmi_source, 0);
    v->pending = qatomic_read(&cs->interrupt_request) & VMPL_REQUESTS;
    if (!v->wait_sipi && !(v->pending & CPU_INTERRUPT_INIT)) {
        v->pending &= ~CPU_INTERRUPT_SIPI;
    }
    cpu_reset_interrupt(cs, VMPL_REQUESTS);
}

/* The same, back to where the vCPU goes by it. */
static void vmpl_unpark(CPUState *cs, unsigned int vmpl)
{
    CPUX86State *env = cpu_env(cs);
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];

    env->coco.slot = vmpl;
    env->coco.ghcb = v->ghcb;
    env->coco.ghcb_registered = v->ghcb_registered;
    env->coco.doorbell = v->doorbell;
    env->coco.hold = v->hold;
    env->coco.wait_sipi = v->wait_sipi;
    env->coco.started = v->started;
    env->coco.sipi_early = v->sipi_early;
    env->hflags2 |= v->nmi_masked ? HF2_NMI_MASK : 0;
    env->nmi_second = v->nmi_second;
    qatomic_set(&env->nmi_source, v->nmi_source);
    cs->halted = v->halted;
    x86_eff_freq_halt(env, cs->halted);
    cpu_set_interrupt(cs, v->pending);
    v->pending = 0;
    v->start = false;
    v->announced = false;
    /* What waits in the APIC is a request, or not, by how this VMPL has it. */
    apic_select(v->apic);
}

/* #VMEXIT: the VMSA gets the registers of the VMPL that ran, if it has one. */
static const char *vmpl_leave(CPUState *cs, uint64_t exit_code)
{
    CPUX86State *env = cpu_env(cs);
    unsigned int vmpl = env->coco.slot;
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];
    g_autofree uint8_t *page = g_malloc0(TARGET_PAGE_SIZE);
    struct sev_es_save_area *s = (struct sev_es_save_area *)page;
    const char *why;

    vmpl_park(cs);
    if (!v->vmsa) {
        return NULL;
    }
    if (v->vmsa == VMSA_LAUNCHED && !env->coco.launched) {
        /* What it was launched with, but for the registers, as saved now. */
        s->sev_features = cpu_to_le64(env->coco.features);
    } else {
        why = vmsa_access(env, vmpl, page, false);
        if (why) {
            return why;
        }
        x86_vmsa_tweak(s);
    }
    x86_vmsa_save(env, s, exit_code);
    x86_vmsa_tweak(s);
    return vmsa_access(env, vmpl, page, true);
}

/* The VMPL starts from the VMSA, once it is run. */
static void vmpl_take(X86CocoVMPL *v, uint64_t vmsa, uint64_t features)
{
    v->vmsa = vmsa;
    v->features = features;
    v->init_vmsa = 0;
    v->hold = X86_COCO_HOLD_NONE;
    v->wait_sipi = false;
    v->started = true;
    v->sipi_early = false;
    v->halted = false;
    v->nmi_masked = false;
    v->nmi_second = false;
    v->irq_masked = true;
    if (features & (SVM_SEV_FEAT_RESTRICTED_INJ | SVM_SEV_FEAT_SECURE_AVIC)) {
        /* It has no other mode, as x86_coco_cpu_after_reset() says. */
        cpu_set_apic_base(v->apic, cpu_get_apic_base(v->apic) |
                                   MSR_IA32_APICBASE_EXTD);
    }
}

/* The INIT that waits for the VMPL brings the VMSA that was made for it. */
static void vmpl_take_init(X86CocoVMPL *v)
{
    if ((v->pending & CPU_INTERRUPT_INIT) && v->init_vmsa) {
        vmpl_take(v, v->init_vmsa, v->init_features);
        /* The SIPI that goes with the INIT starts it, and ends no hold. */
        v->started = false;
    }
}

/* VMRUN at VMPL: false where the guest has marked the VMSA as busy. */
static bool vmpl_enter(CPUState *cs, unsigned int vmpl)
{
    CPUX86State *env = cpu_env(cs);
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];
    g_autofree uint8_t *page = g_malloc(TARGET_PAGE_SIZE);
    struct sev_es_save_area *s = (struct sev_es_save_area *)page;
    const char *why;

    vmpl_take_init(v);
    why = vmsa_access(env, vmpl, page, false);
    if (!why && ((v->features & SVM_SEV_FEAT_ALTERNATE_INJ) ||
                 (env->features[FEAT_8000_001F_EAX] &
                  CPUID_8000_001F_EAX_SECURE_AVIC)) &&
        (le64_to_cpu(s->vintr_ctrl) & VINTR_BUSY)) {
        qemu_log_mask(LOG_GUEST_ERROR, "SEV-SNP: the VMSA of CPU %d's VMPL%u "
                      "is busy\n", cs->cpu_index, vmpl);
        v->start = false;
        v->announced = false;
        return false;
    }
    if (!why) {
        x86_vmsa_tweak(s);
        why = x86_vmsa_illegal(env, s, v->features);
    }
    if (why) {
        vmpl_refused(cs, vmpl, why);
        return true;
    }
    if (v->vmsa != VMSA_LAUNCHED && !s->pcpu_id) {
        /* The TLB is flushed, which the guest can wait for (15.36.15). */
        s->pcpu_id = cpu_to_le64(cs->cpu_index + 1);
        coco_private_write(v->vmsa + offsetof(struct sev_es_save_area,
                                              pcpu_id),
                           &s->pcpu_id, sizeof(s->pcpu_id));
    }
    x86_vmsa_load(env, s);
    if (env->coco.vmpl != vmpl) {
        /* The processor goes by the VMSA, which no hypervisor can read. */
        qemu_log_mask(LOG_GUEST_ERROR, "SEV-SNP: the VMSA for VMPL%u of CPU "
                      "%d is one of VMPL%u\n", vmpl, cs->cpu_index,
                      env->coco.vmpl);
    }
    env->coco.offline = false;
    vmpl_unpark(cs, vmpl);
    return true;
}

/* VMRUN of the VMPL that ran, or nothing where it has no VMSA any more. */
static void vmpl_again(CPUState *cs, unsigned int vmpl)
{
    if (!cpu_env(cs)->coco.vmpls[vmpl].vmsa || !vmpl_enter(cs, vmpl)) {
        vmpl_unpark(cs, vmpl);
        vmpl_offline(cs);
    }
}

/* Where the new one is busy, the VMPL that ran goes on, and may ask again. */
static void vmpl_switch(CPUState *cs, unsigned int vmpl, uint64_t exit_code)
{
    unsigned int old = cpu_env(cs)->coco.slot;
    const char *why = vmpl_leave(cs, exit_code);

    if (why) {
        vmpl_refused(cs, old, why);
    } else if (!vmpl_enter(cs, vmpl)) {
        vmpl_again(cs, old);
    }
}

/* Whether a SIPI came that starts the VMPL, which does not run now. */
static bool vmpl_has_sipi(CPUState *cs, const X86CocoVMPL *v)
{
    bool init = (v->pending & CPU_INTERRUPT_INIT) && v->init_vmsa;

    return (v->pending & CPU_INTERRUPT_SIPI) && (init || v->vmsa) &&
           !((init ? v->init_features : v->features) &
             SVM_SEV_FEAT_RESTRICTED_INJ) && !cpu_is_bsp(X86_CPU(cs));
}

/*
 * Whether the hypervisor has something for the VMPL, which does not run now,
 * that it could inject right away. Of RFLAGS, it learns IF at an exit.
 */
static bool vmpl_has_event(CPUState *cs, const X86CocoVMPL *v)
{
    if (v->start || vmpl_has_sipi(cs, v)) {
        return true;
    }
    if (!v->vmsa || v->wait_sipi || (v->pending & CPU_INTERRUPT_INIT) ||
        (v->features & SVM_SEV_FEAT_ALTERNATE_INJ)) {
        return false;
    }
    if (v->features & SVM_SEV_FEAT_RESTRICTED_INJ) {
        return x86_doorbell_event(cpu_env(cs), v);
    }
    if ((v->features & SVM_SEV_FEAT_SECURE_AVIC) && !v->savic) {
        return false;
    }
    if ((v->pending & CPU_INTERRUPT_NMI) && !v->nmi_masked) {
        return true;
    }
    /* Under Secure AVIC, IF only holds what the guest has already. */
    return (v->savic || !v->irq_masked) && apic_has_interrupt(v->apic);
}

int x86_snp_event_vmpl(const CPUX86State *env)
{
    for (int i = 0; i < ARRAY_SIZE(env->coco.vmpls); i++) {
        const X86CocoVMPL *v = &env->coco.vmpls[i];

        if (i != env->coco.slot && v->vmsa &&
            !(v->features & SVM_SEV_FEAT_ALTERNATE_INJ)) {
            return i;
        }
    }
    return -1;
}

/*
 * The VMPL that the hypervisor runs now, which the documents leave to it: the
 * one that runs, but for one that is more privileged and has an event to take,
 * and, while the vCPU has nothing else to do, for one that was started. What
 * else a less privileged one has waits until it is asked for.
 *
 * One that was started makes the vCPU runnable, as 4.1.9 has it, and so ends
 * the HLT of a more privileged one, for the software there to see what it has
 * to run now, as an SVSM does. The hypervisor runs it by itself once that one
 * halts again, or where nothing runs there. WAKE is whether to end the HLT.
 */
static unsigned int vmpl_next(CPUState *cs, bool *wake)
{
    CPUX86State *env = cpu_env(cs);
    unsigned int slot = env->coco.slot;
    bool waits = env->coco.offline || env->coco.wait_sipi ||
                 env->coco.hold != X86_COCO_HOLD_NONE;

    *wake = false;
    for (int i = 0; i < slot; i++) {
        if (vmpl_has_event(cs, &env->coco.vmpls[i])) {
            return i;
        }
    }
    if (env->coco.alternate && cpu_test_interrupt(cs, CPU_INTERRUPT_MCE) &&
        x86_snp_event_vmpl(env) >= 0) {
        return x86_snp_event_vmpl(env);
    }
    if (cs->halted && !cpu_has_work(cs)) {
        for (int i = slot + 1; i < ARRAY_SIZE(env->coco.vmpls); i++) {
            const X86CocoVMPL *v = &env->coco.vmpls[i];

            if (v->start || vmpl_has_sipi(cs, v)) {
                if (v->announced || waits) {
                    return i;
                }
                *wake = true;
            }
        }
    }
    return slot;
}

static void vmpl_schedule(CPUState *cs)
{
    CPUX86State *env = cpu_env(cs);
    uint64_t exit_code = SVM_EXIT_INTR;
    unsigned int vmpl;
    bool wake;

    vmpl = vmpl_next(cs, &wake);
    if (wake) {
        for (int i = env->coco.slot + 1; i < ARRAY_SIZE(env->coco.vmpls); i++) {
            X86CocoVMPL *v = &env->coco.vmpls[i];

            v->announced = v->start || vmpl_has_sipi(cs, v);
        }
        cs->halted = 0;
        x86_eff_freq_halt(env, false);
    }
    if (vmpl == env->coco.slot) {
        return;
    }
    if (env->coco.hold != X86_COCO_HOLD_NONE) {
        exit_code = SVM_VMEXIT_VMGEXIT;
    } else if (cs->halted && !env->coco.wait_sipi) {
        exit_code = SVM_EXIT_HLT;
    }
    vmpl_switch(cs, vmpl, exit_code);
}

static void vmpl_schedule_work(CPUState *cs, run_on_cpu_data data)
{
    vmpl_schedule(cs);
}

/* Under the BQL, as those have it who give a VMPL something to run for. */
void x86_snp_poll(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    bool wake;

    if (vmpl_next(cs, &wake) != env->coco.slot || wake) {
        async_run_on_cpu(cs, vmpl_schedule_work, RUN_ON_CPU_NULL);
    }
}

static void vmpl_run_work(CPUState *cs, run_on_cpu_data data)
{
    CPUX86State *env = cpu_env(cs);
    unsigned int vmpl = data.host_int;
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];

    if (!v->vmsa) {
        return;
    }
    if (vmpl < env->coco.slot) {
        /* A call, which ends whatever the more privileged one waits in. */
        v->halted = false;
        v->hold = X86_COCO_HOLD_NONE;
        v->wait_sipi = false;
        v->started = true;
    }
    vmpl_switch(cs, vmpl, SVM_VMEXIT_VMGEXIT);
    vmpl_schedule(cs);
}

/*
 * SNP Run VMPL: false where the vCPU has no VMSA for VMPL. The vCPU goes on
 * there once it has left the VMGEXIT, before any interrupt, and comes back
 * after the instruction when another VMPL asks for this one, or when an event
 * comes that this one takes before that VMPL.
 */
bool x86_snp_run_vmpl(CPUX86State *env, uint64_t vmpl)
{
    X86CocoVMPL *v = &env->coco.vmpls[vmpl & 3];

    BQL_LOCK_GUARD();
    if (vmpl > 3 || (!v->vmsa && !v->init_vmsa)) {
        return false;
    }
    if (vmpl != env->coco.slot) {
        if (v->init_vmsa) {
            /* It need not wait for the INIT that it was created for. */
            vmpl_take(v, v->init_vmsa, v->init_features);
            v->pending &= ~(CPU_INTERRUPT_INIT | CPU_INTERRUPT_SIPI);
        }
        env->coco.leaving = true;
        async_run_on_cpu(env_cpu(env), vmpl_run_work,
                         RUN_ON_CPU_HOST_INT(vmpl));
    }
    return true;
}

/* The GHCB is the VMPL's own, as is its doorbell page (2.3.2). */
static void vmpl_reset(CPUX86State *env, unsigned int vmpl)
{
    env->coco.vmpls[vmpl] = (X86CocoVMPL) {
        .apic = env->coco.vmpls[vmpl].apic,
        .ghcb = env->coco.ghcb_initial,
        .ghcb_registered = -1,
    };
}

void x86_snp_reset(CPUX86State *env)
{
    /* What the MSR holds before the guest writes it. */
    env->coco.ghcb_initial = env->coco.ghcb;
    for (int i = 0; i < ARRAY_SIZE(env->coco.vmpls); i++) {
        vmpl_reset(env, i);
    }
    g_free(env->coco.launched);
    env->coco.launched = NULL;
    env_archcpu(env)->apic_state = env->coco.vmpls[0].apic;
    if (cpu_is_bsp(env_archcpu(env))) {
        /* Once for the guest, and not for a vCPU that is added later. */
        apic_set_device_vmpl(x86_coco.device_vmpl);
    }
    env->coco.vmpls[0].vmsa = VMSA_LAUNCHED;
    env->coco.vmpls[0].features = x86_coco.features;
}

void x86_snp_launch(CPUX86State *env, hwaddr gpa)
{
    env->coco.vmpls[0].vmsa = gpa;
    if (!gpa) {
        vmpl_offline(env_cpu(env));
    }
}

/*
 * The vCPU takes the VMSA, and runs it at once where it is at that VMPL or
 * nothing holds the VMPL back; one that the vCPU made for itself waits until
 * it asks.
 */
static void vmpl_create(CPUState *cs, unsigned int vmpl, uint64_t vmsa,
                        uint64_t features, bool self)
{
    CPUX86State *env = cpu_env(cs);
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];
    bool current = vmpl == env->coco.slot;

    if (current) {
        /* The GHCB and the like go on with the VMPL, whatever it ran. */
        vmpl_park(cs);
    }
    vmpl_take(v, vmsa, features);
    v->pending &= ~(CPU_INTERRUPT_INIT | CPU_INTERRUPT_SIPI);
    if (current) {
        vmpl_again(cs, vmpl);
    } else {
        v->start = !self;
        v->announced = false;
        vmpl_schedule(cs);
    }
}

/* The request on the vCPU that it is for. */
static void vmpl_request(CPUState *cs, APCreation *c, bool self)
{
    CPUX86State *env = cpu_env(cs);
    X86CocoVMPL *v = &env->coco.vmpls[c->vmpl];

    if (c->create) {
        vmpl_create(cs, c->vmpl, c->vmsa, c->features, self);
        return;
    }
    v->vmsa = 0;
    v->init_vmsa = 0;
    v->start = false;
    if (c->vmpl == env->coco.slot) {
        env->coco.started = true;
        env->coco.hold = X86_COCO_HOLD_NONE;
        vmpl_offline(cs);
        vmpl_schedule(cs);
    }
}

static void vmpl_request_other(CPUState *cs, run_on_cpu_data data)
{
    g_autofree APCreation *c = data.host_ptr;

    vmpl_request(cs, c, false);
}

static void vmpl_request_self(CPUState *cs, run_on_cpu_data data)
{
    g_autofree APCreation *c = data.host_ptr;

    vmpl_request(cs, c, true);
}

/*
 * While no vCPU runs, on the one that asks: once that goes on, the other one
 * must not run from the VMSA that it had any more (56421 rev. 2.04, 4.1.9),
 * and the guest can change the page.
 */
static void vmpl_request_stop(CPUState *cs, run_on_cpu_data data)
{
    APCreation *c = data.host_ptr;
    X86CocoVCPU *coco = &cpu_env(c->cs)->coco;

    BQL_LOCK_GUARD();
    coco->vmpls[c->vmpl].vmsa = 0;
    if (coco->slot == c->vmpl) {
        vmpl_offline(c->cs);
    }
    async_run_on_cpu(c->cs, vmpl_request_other, data);
}

/* INIT, which an AP that was created for it waits for. */
void x86_snp_init_ipi(CPUX86State *env)
{
    X86CocoVMPL *v = &env->coco.vmpls[env->coco.slot];
    CPUState *cs = env_cpu(env);

    if (v->init_vmsa) {
        /* As for a VMPL that does not run, with a SIPI that came already. */
        cpu_set_interrupt(cs, CPU_INTERRUPT_INIT);
        vmpl_park(cs);
        vmpl_take_init(v);
        vmpl_again(cs, env->coco.slot);
        cpu_reset_interrupt(cs, CPU_INTERRUPT_INIT);
    }
}

/*
 * The features that a VMSA for VMPL can have: as with Linux 7.3's KVM, those
 * of the launch, and no others at VMPL0. A lesser VMPL need not have them all,
 * as the software at VMPL0 may take the hypervisor's events for it.
 */
static bool vmpl_features_valid(unsigned int vmpl, uint64_t features)
{
    if (!vmpl) {
        return features == x86_coco.features;
    }
    return (features & SVM_SEV_FEAT_SNP_ACTIVE) &&
           !(features & ~(x86_coco.features | x86_coco.vmpl_features));
}

/*
 * SNP AP Creation, with the checks of Linux 7.3's KVM: false where the request
 * is not valid.
 */
bool x86_snp_ap_creation(CPUX86State *env, uint64_t info1, hwaddr vmsa,
                         uint64_t features)
{
    CPUState *cs = cpu_by_arch_id(info1 >> 32);
    unsigned int vmpl = extract64(info1, 16, 4);
    uint32_t request = info1 & 0xffff;
    APCreation *c;

    if (!cs || request > 2 || extract64(info1, 20, 12) ||
        vmpl > (x86_coco.multi_vmpl ? 3 : 0)) {
        return false;
    }
    /* The 2 MiB are for AMD's erratum 1467 (57095 rev. 1.05). */
    if (request < 2 && (!vmpl_features_valid(vmpl, features) ||
                        (vmsa & ~TARGET_PAGE_MASK) ||
                        !(vmsa & (2 * MiB - 1)))) {
        return false;
    }
    /* Without the BQL, a vCPU about to sleep could miss the kick. */
    BQL_LOCK_GUARD();
    if (!request) {
        /* The INIT may come at once, but one that came before did nothing. */
        X86CocoVMPL *v = &cpu_env(cs)->coco.vmpls[vmpl];

        if (!v->vmsa) {
            v->pending &= ~(CPU_INTERRUPT_INIT | CPU_INTERRUPT_SIPI);
        }
        v->init_vmsa = vmsa;
        v->init_features = features;
        return true;
    }
    c = g_new(APCreation, 1);
    *c = (APCreation) {
        .cs = cs,
        .create = request == 1,
        .vmpl = vmpl,
        .vmsa = vmsa,
        .features = features,
    };
    if (cs == env_cpu(env)) {
        async_run_on_cpu(cs, vmpl_request_self, RUN_ON_CPU_HOST_PTR(c));
    } else {
        env->coco.leaving = true;
        async_safe_run_on_cpu(env_cpu(env), vmpl_request_stop,
                              RUN_ON_CPU_HOST_PTR(c));
    }
    return true;
}
