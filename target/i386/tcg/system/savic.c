/*
 * Secure AVIC for SEV-SNP guests under TCG
 *
 * The guest has its APIC's registers in a page of its own memory, which the
 * processor reads and writes as x2AVIC does the backing page (avic.c), and
 * the hypervisor can only ask for interrupts, of which the guest says which
 * it allows. Section numbers are of the AMD64 Architecture Programmer's
 * Manual Volume 2, 24593 rev. 3.46.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/rcu.h"
#include "cpu.h"
#include "coco.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/target_page.h"
#include "hw/i386/apic.h"
#include "svm.h"
#include "tcg/helper-tcg.h"

/* MSR C001_0138h and the VMSA's SECURE_AVIC_CTL (15.36.21.3). */
#define SAVIC_EN            (1ULL << 0)
#define SAVIC_ALLOWED_NMI   (1ULL << 1)
#define SAVIC_PAGE          MAKE_64BIT_MASK(12, 40)
#define SAVIC_CTL           (SAVIC_EN | SAVIC_ALLOWED_NMI | SAVIC_PAGE)

/* What Secure AVIC adds to the backing page (15.36.21.2). */
#define SAVIC_IRR           0x200
#define SAVIC_ALLOWED_IRR   0x204
#define SAVIC_NMI_REQ       0x278

bool x86_savic_ctl_valid(uint64_t ctl)
{
    if (ctl & ~SAVIC_CTL) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    return !(ctl & SAVIC_EN) || coco_page_flags(ctl & SAVIC_PAGE, NULL, NULL);
}

void x86_savic_load(CPUX86State *env, uint64_t ctl)
{
    env->coco.savic_ctl = ctl;
    env->coco.savic = ctl & SAVIC_EN;
    env->svm_avic = env->svm_x2avic = env->coco.savic;
    env->svm_avic_backing = ctl & SAVIC_PAGE;
    if (env->coco.savic) {
        svm_avic_request(env);
    }
}

/*
 * The register at REG of the backing page, in the guest's memory. The
 * processor's access to it cannot be restarted: one that is not validated is
 * #VC(NOT_RESTARTABLE) (15.36.21.4).
 */
uint32_t *x86_savic_register(CPUX86State *env, unsigned int reg, uintptr_t ra)
{
    hwaddr gpa = env->svm_avic_backing;
    ram_addr_t offset;
    uint32_t *flags;
    RAMBlock *rb;

    RCU_READ_LOCK_GUARD();
    flags = coco_page_flags(gpa, &rb, &offset);
    if (!flags || !coco_page_private(gpa)) {
        x86_coco_fatal(env, ra, "SEV-SNP: the Secure AVIC backing page at 0x%"
                       HWADDR_PRIx " of CPU %d is not private", gpa,
                       env_cpu(env)->cpu_index);
    }
    if (!(*flags & COCO_PAGE_VALIDATED)) {
        raise_exception_err_ra(env, EXCP1D_VC, SVM_VMEXIT_NOT_RESTARTABLE, ra);
    }
    return (uint32_t *)(rb->host + offset + reg);
}

/* An access that Secure AVIC leaves to the guest: #VC, after it for a TRAP. */
G_NORETURN void x86_savic_exit(CPUX86State *env, uint64_t code, bool trap,
                               uintptr_t ra)
{
    if (trap) {
        cpu_restore_state(env_cpu(env), ra);
        x86_pmu_restored_retired(env);
        env->eip = svm_next_rip(env);
        ra = 0;
    }
    raise_exception_err_ra(env, EXCP1D_VC, code, ra);
}

/*
 * The hypervisor runs the vCPU again with the interrupts that its APIC has
 * for the guest as RequestedIRR: those that the guest allows get into the
 * backing page, the others are lost.
 */
void x86_savic_enter(CPUX86State *env)
{
    uint32_t requested[8];

    apic_take_requests(env_archcpu(env)->apic_state, requested);
    for (int i = 0; i < 8; i++) {
        if (requested[i]) {
            uint32_t allowed = le32_to_cpu(qatomic_read(
                x86_savic_register(env, SAVIC_ALLOWED_IRR + i * 0x10, 0)));

            qatomic_or(x86_savic_register(env, SAVIC_IRR + i * 0x10, 0),
                       cpu_to_le32(requested[i] & allowed));
        }
    }
    if (le32_to_cpu(qatomic_read(x86_savic_register(env, SAVIC_NMI_REQ, 0))) &
        1) {
        cpu_set_interrupt(env_cpu(env), CPU_INTERRUPT_NMI);
    }
    svm_avic_request(env);
}

/* Whether an NMI is the guest's own (NmiReq) or one that it allows. */
bool x86_savic_take_nmi(CPUX86State *env)
{
    uint32_t bit = cpu_to_le32(1);
    uint32_t old = qatomic_fetch_and(x86_savic_register(env, SAVIC_NMI_REQ, 0),
                                     ~bit);

    return (old & bit) || (env->coco.savic_ctl & SAVIC_ALLOWED_NMI);
}
