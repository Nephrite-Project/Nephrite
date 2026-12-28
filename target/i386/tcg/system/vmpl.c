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

/* A request for another vCPU, which that one carries out. */
typedef struct APCreation {
    uint32_t request;
    CPUState *cs;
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

/* #VMEXIT: the VMSA gets the registers of the VMPL that ran. */
static const char *vmpl_leave(CPUState *cs, uint64_t exit_code)
{
    CPUX86State *env = cpu_env(cs);
    unsigned int vmpl = env->coco.slot;
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];
    g_autofree uint8_t *page = g_malloc0(TARGET_PAGE_SIZE);
    struct sev_es_save_area *s = (struct sev_es_save_area *)page;
    const char *why;

    v->ghcb = env->coco.ghcb;
    v->ghcb_registered = env->coco.ghcb_registered;
    v->doorbell = env->coco.doorbell;
    v->nmi_masked = env->hflags2 & HF2_NMI_MASK;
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

/* VMRUN at VMPL: false where the guest has marked the VMSA as busy. */
static bool vmpl_enter(CPUState *cs, unsigned int vmpl)
{
    CPUX86State *env = cpu_env(cs);
    X86CocoVMPL *v = &env->coco.vmpls[vmpl];
    g_autofree uint8_t *page = g_malloc(TARGET_PAGE_SIZE);
    struct sev_es_save_area *s = (struct sev_es_save_area *)page;
    const char *why = vmsa_access(env, vmpl, page, false);

    if (!why && ((v->features & SVM_SEV_FEAT_ALTERNATE_INJ) ||
                 (env->features[FEAT_8000_001F_EAX] &
                  CPUID_8000_001F_EAX_SECURE_AVIC)) &&
        (le64_to_cpu(s->vintr_ctrl) & VINTR_BUSY)) {
        qemu_log_mask(LOG_GUEST_ERROR, "SEV-SNP: the VMSA of CPU %d's VMPL%u "
                      "is busy\n", cs->cpu_index, vmpl);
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
    env->coco.slot = vmpl;
    if (env->coco.vmpl != vmpl) {
        /* The processor goes by the VMSA, which no hypervisor can read. */
        qemu_log_mask(LOG_GUEST_ERROR, "SEV-SNP: the VMSA for VMPL%u of CPU "
                      "%d is one of VMPL%u\n", vmpl, cs->cpu_index,
                      env->coco.vmpl);
    }
    env->hflags2 |= v->nmi_masked ? HF2_NMI_MASK : 0;
    env->coco.ghcb = v->ghcb;
    env->coco.ghcb_registered = v->ghcb_registered;
    env->coco.doorbell = v->doorbell;
    env->coco.hold = X86_COCO_HOLD_NONE;
    env->coco.offline = false;
    env->coco.started = true;
    env->coco.wait_sipi = false;
    cs->halted = 0;
    /* What waits in the APIC is a request, or not, by how this VMPL has it. */
    apic_poll_irq(env_archcpu(env)->apic_state);
    return true;
}

/* Where the new one is busy, the VMPL that ran goes on, and may ask again. */
static void vmpl_switch(CPUState *cs, unsigned int vmpl, uint64_t exit_code)
{
    unsigned int old = cpu_env(cs)->coco.slot;
    const char *why = vmpl_leave(cs, exit_code);

    if (why) {
        vmpl_refused(cs, old, why);
    } else if (!vmpl_enter(cs, vmpl)) {
        vmpl_enter(cs, old);
    }
}

/* The VMPL is in bits 1:0, and the exit code from bit 2 on. */
static void vmpl_switch_work(CPUState *cs, run_on_cpu_data data)
{
    vmpl_switch(cs, data.host_int & 3, data.host_int >> 2);
}

void x86_snp_leave(CPUX86State *env, unsigned int vmpl, uint64_t exit_code)
{
    async_run_on_cpu(env_cpu(env), vmpl_switch_work,
                     RUN_ON_CPU_HOST_INT(exit_code << 2 | vmpl));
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

/* The VMSA that was to wait for an INIT is the one of its VMPL now. */
static void vmpl_take_pending(CPUX86State *env)
{
    X86CocoVMPL *v = &env->coco.vmpls[env->coco.vmsa_vmpl];

    env->coco.vmsa_pending = false;
    v->vmsa = env->coco.vmsa_gpa;
    v->features = env->coco.vmsa_features;
    v->nmi_masked = false;
}

/*
 * SNP Run VMPL: false where the vCPU has no VMSA for VMPL. The vCPU goes on
 * there once it has left the VMGEXIT, before any interrupt, and comes back
 * after the instruction when another VMPL asks for this one.
 */
bool x86_snp_run_vmpl(CPUX86State *env, uint64_t vmpl)
{
    if (vmpl > 3) {
        return false;
    }
    if (env->coco.vmsa_pending && env->coco.vmsa_vmpl == vmpl) {
        /* It need not wait for the INIT that it was created for. */
        vmpl_take_pending(env);
    }
    if (!env->coco.vmpls[vmpl].vmsa) {
        return false;
    }
    if (vmpl != env->coco.slot) {
        env->coco.leaving = true;
        x86_snp_leave(env, vmpl, SVM_VMEXIT_VMGEXIT);
    }
    return true;
}

/* The GHCB is the VMPL's own, as is its doorbell page (2.3.2). */
static void vmpl_reset(CPUX86State *env, unsigned int vmpl)
{
    env->coco.vmpls[vmpl] = (X86CocoVMPL) {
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

/* The vCPU takes the VMSA, and runs it unless it is at another VMPL. */
static void vmpl_create(CPUState *cs, const APCreation *c, bool self)
{
    CPUX86State *env = cpu_env(cs);
    X86CocoVMPL *v = &env->coco.vmpls[c->vmpl];
    bool current = c->vmpl == env->coco.slot;

    v->vmsa = c->vmsa;
    v->features = c->features;
    v->nmi_masked = false;
    if (current || env->coco.offline) {
        if (current) {
            /* These go on with the vCPU, whatever it ran. */
            v->ghcb = env->coco.ghcb;
            v->ghcb_registered = env->coco.ghcb_registered;
            v->doorbell = env->coco.doorbell;
        }
        if (!vmpl_enter(cs, c->vmpl)) {
            vmpl_offline(cs);
        }
    } else if (!self) {
        vmpl_switch(cs, c->vmpl, SVM_EXIT_INTR);
    }
}

/* The request on the vCPU that it is for. */
static void vmpl_request(CPUState *cs, APCreation *c, bool self)
{
    CPUX86State *env = cpu_env(cs);

    switch (c->request) {
    case 0:
        env->coco.vmsa_pending = true;
        env->coco.vmsa_gpa = c->vmsa;
        env->coco.vmsa_vmpl = c->vmpl;
        env->coco.vmsa_features = c->features;
        break;
    case 1:
        vmpl_create(cs, c, self);
        break;
    default:
        env->coco.vmpls[c->vmpl].vmsa = 0;
        if (c->vmpl == env->coco.slot) {
            env->coco.started = true;
            env->coco.hold = X86_COCO_HOLD_NONE;
            vmpl_offline(cs);
        }
        break;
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
    if (env->coco.vmsa_pending) {
        APCreation c = {
            .request = 1,
            .vmpl = env->coco.vmsa_vmpl,
            .vmsa = env->coco.vmsa_gpa,
            .features = env->coco.vmsa_features,
        };

        env->coco.vmsa_pending = false;
        vmpl_create(env_cpu(env), &c, false);
        /* The SIPI that goes with the INIT starts it, and ends no hold. */
        env->coco.started = false;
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
    c = g_new(APCreation, 1);
    *c = (APCreation) {
        .request = request,
        .cs = cs,
        .vmpl = vmpl,
        .vmsa = vmsa,
        .features = features,
    };
    /* Without the BQL, a vCPU about to sleep could miss the kick. */
    BQL_LOCK_GUARD();
    if (cs == env_cpu(env)) {
        async_run_on_cpu(cs, vmpl_request_self, RUN_ON_CPU_HOST_PTR(c));
    } else {
        env->coco.leaving = true;
        async_safe_run_on_cpu(env_cpu(env), vmpl_request_stop,
                              RUN_ON_CPU_HOST_PTR(c));
    }
    return true;
}
