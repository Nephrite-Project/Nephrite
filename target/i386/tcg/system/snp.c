/*
 * SEV-SNP guests under TCG: the RMP's instructions, and vCPUs that the guest
 * creates
 *
 * The RMP is what coco_mem.c keeps of each page: guarded pages are assigned
 * to the guest. Section and table numbers are of the AMD64 Architecture
 * Programmer's Manual Volume 2, 24593 rev. 3.46.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "cpu.h"
#include "coco.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/cputlb.h"
#include "exec/helper-proto.h"
#include "exec/target_page.h"
#include "hw/i386/apic.h"
#include "sev.h"
#include "svm.h"
#include "tcg/helper-tcg.h"

/* What the instructions return in EAX (24594 rev. 3.39, PVALIDATE). */
#define RMP_SUCCESS             0
#define RMP_FAIL_INPUT          1
#define RMP_FAIL_PERMISSION     2
#define RMP_FAIL_SIZEMISMATCH   6

/* EAX, and OF, SF, ZF, AF, and PF by it. */
static void rmp_result(CPUX86State *env, uint32_t code, int cf)
{
    uint32_t flags = cpu_cc_compute_all(env);

    flags &= ~(CC_O | CC_S | CC_Z | CC_A | CC_P);
    flags |= (code ? 0 : CC_Z) | (ctpop8(code) & 1 ? 0 : CC_P);
    if (cf >= 0) {
        flags = (flags & ~CC_C) | (cf ? CC_C : 0);
    }
    CC_SRC = flags;
    CC_OP = CC_OP_EFLAGS;
    env->regs[R_EAX] = code;
}

/*
 * The RMP entries of the page at rAX: NULL with the code returned where the
 * operands do not fit them. A page that is not the guest's becomes so, and a
 * 2 MiB one that a 4 KiB operand is in is smashed: KVM's answers to the
 * nested page faults of either. RMPQUERY, which only READS, has no size that
 * could mismatch.
 */
static uint32_t *rmp_operand(CPUX86State *env, const char *insn, bool huge,
                             bool reads, hwaddr *gpa, uintptr_t ra)
{
    target_ulong va = env->regs[R_EAX] & TARGET_PAGE_MASK;
    uint32_t *flags;
    bool priv;

    if (!(env->hflags & HF_CS64_MASK)) {
        va = (uint32_t)va;
    }
    if (huge && (va & (2 * MiB - 1))) {
        rmp_result(env, RMP_FAIL_INPUT, -1);
        return NULL;
    }
    *gpa = x86_coco_translate(env, va, &priv, ra) & TARGET_PAGE_MASK;
    if (!priv) {
        /* The effective C-bit has to be 1. */
        env->cr[2] = va;
        raise_exception_err_ra(env, EXCP0E_PAGE, PG_ERROR_P_MASK, ra);
    }
    if (huge && (*gpa & (2 * MiB - 1))) {
        rmp_result(env, RMP_FAIL_INPUT, -1);
        return NULL;
    }
    flags = coco_page_flags(*gpa, NULL, NULL);
    if (!flags) {
        x86_coco_fatal(env, ra, "SEV-SNP: the guest took 0x%" HWADDR_PRIx
                       ", which is no memory, for private memory", *gpa);
    }
    if (!coco_page_private(*gpa)) {
        x86_coco_implicit_convert(env, *gpa, true, insn, ra);
    }
    if (!huge && !reads && (*flags & COCO_PAGE_2M)) {
        coco_smash(*gpa);
    }
    return flags;
}

void HELPER(pvalidate)(CPUX86State *env)
{
    uintptr_t ra = GETPC();
    bool huge = env->regs[R_ECX] & 1, validate = env->regs[R_EDX] & 1;
    bool changed;
    uint32_t *flags;
    hwaddr gpa;

    if (env->coco.type != X86_COCO_SEV_SNP) {
        /* Nothing changed, which CF says. */
        rmp_result(env, RMP_SUCCESS, 1);
        return;
    }
    if (env->coco.vmpl) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
    RCU_READ_LOCK_GUARD();
    flags = rmp_operand(env, "PVALIDATE", huge, false, &gpa, ra);
    if (!flags) {
        return;
    }
    if (huge && !(*flags & COCO_PAGE_2M)) {
        rmp_result(env, RMP_FAIL_SIZEMISMATCH, -1);
        return;
    }
    changed = !(*flags & COCO_PAGE_VALIDATED) == validate;
    if (changed) {
        for (int i = 0; i < (huge ? 512 : 1); i++) {
            if (validate) {
                qatomic_or(&flags[i], COCO_PAGE_VALIDATED);
            } else {
                qatomic_and(&flags[i], ~COCO_PAGE_VALIDATED);
            }
        }
        if (!validate) {
            tlb_flush(env_cpu(env));
        }
    }
    rmp_result(env, RMP_SUCCESS, !changed);
}

/* An access to the entry of a page that is not validated is #VC. */
static void rmp_validated(CPUX86State *env, uint32_t flags, uintptr_t ra)
{
    if (!(flags & COCO_PAGE_VALIDATED)) {
        env->cr[2] = env->regs[R_EAX] & TARGET_PAGE_MASK;
        raise_exception_err_ra(env, EXCP1D_VC, SVM_VMEXIT_NOT_VALIDATED, ra);
    }
}

void HELPER(rmpadjust)(CPUX86State *env)
{
    uintptr_t ra = GETPC();
    bool huge = env->regs[R_ECX] & 1;
    uint64_t rdx = env->regs[R_EDX];
    unsigned int vmpl = rdx & 0xff, perm = extract64(rdx, 8, 8);
    uint32_t *flags, own;
    hwaddr gpa;

    if (huge && (env->regs[R_EAX] & (2 * MiB - 1) & TARGET_PAGE_MASK)) {
        rmp_result(env, RMP_FAIL_INPUT, -1);
        return;
    }
    if (vmpl <= env->coco.vmpl || vmpl > 3) {
        rmp_result(env, RMP_FAIL_PERMISSION, -1);
        return;
    }
    if ((perm && !(perm & COCO_PERM_READ)) || (perm & ~COCO_PERM_ALL) ||
        ((perm & COCO_PERM_SSS) &&
         (perm & (COCO_PERM_EXEC_USER | COCO_PERM_EXEC_SUPER))) ||
        ((perm & COCO_PERM_EXEC_SUPER) && !(perm & COCO_PERM_EXEC_USER))) {
        rmp_result(env, RMP_FAIL_INPUT, -1);
        return;
    }
    RCU_READ_LOCK_GUARD();
    flags = rmp_operand(env, "RMPADJUST", huge, false, &gpa, ra);
    if (!flags) {
        return;
    }
    rmp_validated(env, *flags, ra);
    if (huge && !(*flags & COCO_PAGE_2M)) {
        rmp_result(env, RMP_FAIL_SIZEMISMATCH, -1);
        return;
    }
    own = env->coco.vmpl ? *flags >> COCO_PAGE_PERM_SHIFT(env->coco.vmpl)
                         : COCO_PERM_ALL;
    if (perm & ~own) {
        rmp_result(env, RMP_FAIL_PERMISSION, -1);
        return;
    }
    for (int i = 0; i < (huge ? 512 : 1); i++) {
        uint32_t old = qatomic_read(&flags[i]), new;

        for (;;) {
            uint32_t seen;

            new = old & ~(0xffU << COCO_PAGE_PERM_SHIFT(vmpl));
            new |= perm << COCO_PAGE_PERM_SHIFT(vmpl);
            if (!env->coco.vmpl) {
                new = (new & ~COCO_PAGE_VMSA) |
                      (rdx & 1 << 16 ? COCO_PAGE_VMSA : 0);
            }
            seen = qatomic_cmpxchg(&flags[i], old, new);
            if (seen == old) {
                break;
            }
            old = seen;
        }
    }
    rmp_result(env, RMP_SUCCESS, -1);
}

void HELPER(rmpquery)(CPUX86State *env)
{
    uintptr_t ra = GETPC();
    unsigned int vmpl = env->regs[R_EDX] & 0xff;
    uint64_t rdx;
    uint32_t *flags;
    hwaddr gpa;

    if (vmpl <= env->coco.vmpl || vmpl > 3) {
        rmp_result(env, RMP_FAIL_PERMISSION, -1);
        return;
    }
    RCU_READ_LOCK_GUARD();
    flags = rmp_operand(env, "RMPQUERY", false, true, &gpa, ra);
    if (!flags) {
        return;
    }
    rmp_validated(env, *flags, ra);
    rdx = vmpl | (*flags >> COCO_PAGE_PERM_SHIFT(vmpl) & 0xff) << 8;
    if (!env->coco.vmpl) {
        rdx |= *flags & COCO_PAGE_VMSA ? 1 << 16 : 0;
    }
    env->regs[R_EDX] = rdx;
    env->regs[R_ECX] = !!(*flags & COCO_PAGE_2M);
    rmp_result(env, RMP_SUCCESS, -1);
}

/*
 * The hypervisor runs the vCPU from the VMSA at the guest-physical address,
 * or no longer, with -1.
 */
static void snp_run_vmsa(CPUState *cs, run_on_cpu_data data)
{
    CPUX86State *env = cpu_env(cs);
    hwaddr gpa = data.target_ptr;
    g_autofree uint8_t *page = NULL;
    struct sev_es_save_area *v;
    const char *why = NULL;
    uint32_t *flags;

    env->coco.hold = X86_COCO_HOLD_NONE;
    env->coco.started = true;
    if (gpa == -1) {
        env->coco.offline = true;
        cs->halted = 1;
        return;
    }
    page = g_malloc(TARGET_PAGE_SIZE);
    v = (struct sev_es_save_area *)page;
    WITH_RCU_READ_LOCK_GUARD() {
        flags = coco_page_flags(gpa, NULL, NULL);
        if (!flags || !(*flags & COCO_PAGE_VMSA)) {
            /* Table 15-40. */
            why = "RMPADJUST did not make the page a VMSA";
        } else if (!coco_private_read(gpa, page, TARGET_PAGE_SIZE)) {
            why = "the page is not private";
        } else {
            why = x86_vmsa_illegal(env, v);
        }
    }
    if (why) {
        env->coco.offline = true;
        cs->halted = 1;
        x86_coco_stop(cs, "SEV-SNP: VMRUN refuses the VMSA at 0x%"
                      HWADDR_PRIx " of CPU %d: %s", gpa, cs->cpu_index, why);
        return;
    }
    x86_vmsa_load(env, v);
    env->coco.offline = false;
    env->coco.wait_sipi = false;
    cs->halted = 0;
}

/* INIT, which an AP that was created for it waits for. */
void x86_snp_init_ipi(CPUX86State *env)
{
    if (env->coco.vmsa_pending) {
        env->coco.vmsa_pending = false;
        snp_run_vmsa(env_cpu(env),
                     RUN_ON_CPU_TARGET_PTR(env->coco.vmsa_gpa));
    }
}

static void snp_defer_vmsa(CPUState *cs, run_on_cpu_data data)
{
    CPUX86State *env = cpu_env(cs);

    env->coco.vmsa_gpa = data.target_ptr;
    env->coco.vmsa_pending = true;
}

/*
 * SNP AP Creation (SEV-ES Guest-Hypervisor Communication Block
 * Standardization, 56421 rev. 2.04, 4.1.9), with the checks of Linux 7.3's
 * KVM: false where the request is not valid.
 */
bool x86_snp_ap_creation(CPUX86State *env, uint64_t info1, hwaddr vmsa,
                         uint64_t features)
{
    CPUState *cs = cpu_by_arch_id(info1 >> 32);
    uint32_t request = info1;

    if (!cs) {
        return false;
    }
    switch (request) {
    case 0:
    case 1:
        if (features != x86_coco.features || (vmsa & ~TARGET_PAGE_MASK) ||
            !(vmsa & (2 * MiB - 1))) {
            return false;
        }
        break;
    case 2:
        vmsa = -1;
        break;
    default:
        return false;
    }
    /* Without the BQL, a vCPU about to sleep could miss the kick. */
    BQL_LOCK_GUARD();
    async_run_on_cpu(cs, request ? snp_run_vmsa : snp_defer_vmsa,
                     RUN_ON_CPU_TARGET_PTR(vmsa));
    return true;
}
