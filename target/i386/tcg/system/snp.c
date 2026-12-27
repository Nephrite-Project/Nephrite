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

/* Of a segment's attributes in the VMSA, as a descriptor's bits 55:52. */
#define VMSA_ATTRIB_L           (1U << 9)
#define VMSA_ATTRIB_DB          (1U << 10)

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

static void vmsa_load_seg(CPUX86State *env, int reg, const struct vmcb_seg *s)
{
    cpu_x86_load_seg_cache(env, reg, le16_to_cpu(s->selector),
                           le64_to_cpu(s->base), le32_to_cpu(s->limit),
                           (le16_to_cpu(s->attrib) & 0xff) << 8 |
                           (le16_to_cpu(s->attrib) & 0xf00) << 12);
}

static void vmsa_load_table(SegmentCache *sc, const struct vmcb_seg *s)
{
    sc->selector = le16_to_cpu(s->selector);
    sc->base = le64_to_cpu(s->base);
    sc->limit = le32_to_cpu(s->limit);
    sc->flags = (le16_to_cpu(s->attrib) & 0xff) << 8 |
                (le16_to_cpu(s->attrib) & 0xf00) << 12;
}

/*
 * What VMRUN refuses the VMSA for with VMEXIT_INVALID (15.5.1), or NULL. The
 * conditions on the VMCB's control area are the hypervisor's to meet.
 */
static const char *vmsa_illegal(CPUX86State *env,
                                const struct sev_es_save_area *v)
{
    uint64_t efer = le64_to_cpu(v->efer), cr0 = le64_to_cpu(v->cr0);
    uint64_t cr3 = le64_to_cpu(v->cr3), cr4 = le64_to_cpu(v->cr4);
    uint64_t u_cet = le64_to_cpu(v->u_cet), s_cet = le64_to_cpu(v->s_cet);
    uint16_t cs = le16_to_cpu(v->cs.attrib);
    bool long_paging = (efer & MSR_EFER_LME) && (cr0 & CR0_PG_MASK);

    if (!(efer & MSR_EFER_SVME)) {
        return "EFER.SVME is clear";
    }
    if (efer & ~(x86_efer_writable(env) | MSR_EFER_LMA | MSR_EFER_SVME)) {
        return "a reserved bit of EFER is set";
    }
    if ((efer & (MSR_EFER_LMA | MSR_EFER_LME)) &&
        !(env->features[FEAT_8000_0001_EDX] & CPUID_EXT2_LM)) {
        return "EFER has long mode, which the processor lacks";
    }
    if (cr0 >> 32) {
        return "CR0[63:32] are not zero";
    }
    if ((cr0 & CR0_NW_MASK) && !(cr0 & CR0_CD_MASK)) {
        return "CR0.NW is set without CR0.CD";
    }
    if ((efer & MSR_EFER_LMA) &&
        (cr3 & ~env->coco.c_bit & (~0ULL << env_archcpu(env)->phys_bits))) {
        return "a reserved bit of CR3 is set";
    }
    if (cr4 & cr4_reserved_bits(env)) {
        return "a reserved bit of CR4 is set";
    }
    if (le64_to_cpu(v->dr6) >> 32) {
        return "DR6[63:32] are not zero";
    }
    if (le64_to_cpu(v->dr7) >> 32) {
        return "DR7[63:32] are not zero";
    }
    if (long_paging && !(cr4 & CR4_PAE_MASK)) {
        return "EFER.LME and CR0.PG are set without CR4.PAE";
    }
    if (long_paging && !(cr0 & CR0_PE_MASK)) {
        return "EFER.LME and CR0.PG are set without CR0.PE";
    }
    if (long_paging && (cs & VMSA_ATTRIB_L) && (cs & VMSA_ATTRIB_DB)) {
        return "CS.L and CS.D are both set in long mode";
    }
    if (!x86_cet_msr_valid(env, MSR_IA32_S_CET, s_cet)) {
        return "a reserved bit of S_CET is set";
    }
    if (!x86_cet_msr_valid(env, MSR_IA32_U_CET, u_cet)) {
        return "a reserved bit of U_CET is set";
    }
    if ((cr4 & CR4_CET_MASK) && !(cr0 & CR0_WP_MASK)) {
        return "CR4.CET is set without CR0.WP";
    }
    if ((cr4 & CR4_CET_MASK) && (u_cet & CET_SH_STK_EN) &&
        (le64_to_cpu(v->rflags) & VM_MASK)) {
        return "CR4.CET and U_CET.SH_STK_EN are set in virtual-8086 mode";
    }
    if (!(le64_to_cpu(v->xcr0) & 1)) {
        return "XCR0[0] is clear";
    }
    if ((x86_coco.features & SVM_SEV_FEAT_SECURE_AVIC) &&
        !x86_savic_ctl_valid(le64_to_cpu(v->secure_avic_ctl))) {
        return "SECURE_AVIC_CTL has a reserved bit or no page";
    }
    if (le64_to_cpu(v->sev_features) != x86_coco.features) {
        return "SEV_FEATURES are not those that the guest was launched with";
    }
    return NULL;
}

/* VMRUN of a VMSA that the guest wrote (Table B-4) and vmsa_illegal() took. */
static void vmsa_load(CPUX86State *env, const struct sev_es_save_area *v)
{
    uint64_t efer = le64_to_cpu(v->efer), cr0 = le64_to_cpu(v->cr0);
    uint64_t cr4 = le64_to_cpu(v->cr4);

    /* From a state without paging, so that long mode can be entered. */
    cpu_x86_update_cr0(env, CR0_ET_MASK);
    cpu_load_efer(env, efer & ~(uint64_t)MSR_EFER_SVME);
    env->cr[3] = le64_to_cpu(v->cr3);
    cpu_x86_update_cr4(env, cr4);
    cpu_x86_update_cr0(env, cr0);
    cpu_load_efer(env, efer & ~(uint64_t)MSR_EFER_SVME);

    vmsa_load_seg(env, R_ES, &v->es);
    vmsa_load_seg(env, R_CS, &v->cs);
    vmsa_load_seg(env, R_SS, &v->ss);
    vmsa_load_seg(env, R_DS, &v->ds);
    vmsa_load_seg(env, R_FS, &v->fs);
    vmsa_load_seg(env, R_GS, &v->gs);
    vmsa_load_table(&env->gdt, &v->gdtr);
    vmsa_load_table(&env->idt, &v->idtr);
    vmsa_load_table(&env->ldt, &v->ldtr);
    vmsa_load_table(&env->tr, &v->tr);

    env->eflags = le64_to_cpu(v->rflags) | 2;
    env->eip = le64_to_cpu(v->rip);
    env->dr[6] = le64_to_cpu(v->dr6);
    cpu_x86_update_dr7(env, le64_to_cpu(v->dr7));
    env->cr[2] = le64_to_cpu(v->cr2);
    env->pat = le64_to_cpu(v->g_pat);
    env->xcr0 = le64_to_cpu(v->xcr0);
    env->xss = le64_to_cpu(v->xss);
    env->star = le64_to_cpu(v->star);
    env->lstar = le64_to_cpu(v->lstar);
    env->cstar = le64_to_cpu(v->cstar);
    env->fmask = le64_to_cpu(v->sfmask);
    env->kernelgsbase = le64_to_cpu(v->kernel_gs_base);
    env->sysenter_cs = le64_to_cpu(v->sysenter_cs);
    env->sysenter_esp = le64_to_cpu(v->sysenter_esp);
    env->sysenter_eip = le64_to_cpu(v->sysenter_eip);
    env->tsc_aux = le32_to_cpu(v->tsc_aux);
    env->pkru = le32_to_cpu(v->pkru);
    env->spec_ctrl = le64_to_cpu(v->spec_ctrl);
    env->u_cet = le64_to_cpu(v->u_cet);
    env->s_cet = le64_to_cpu(v->s_cet);
    env->guest_ssp = le64_to_cpu(v->ssp);
    env->int_ssp_table = le64_to_cpu(v->isst_addr);
    /* Without Secure TSC, the processor runs the TSC by the VMCB alone. */
    if (le64_to_cpu(v->sev_features) & SVM_SEV_FEAT_SECURE_TSC) {
        env->coco.tsc_scale = le64_to_cpu(v->guest_tsc_scale);
        env->coco.tsc_offset = le64_to_cpu(v->guest_tsc_offset);
    }
    env->regs[R_EAX] = le64_to_cpu(v->rax);
    env->regs[R_ECX] = le64_to_cpu(v->rcx);
    env->regs[R_EDX] = le64_to_cpu(v->rdx);
    env->regs[R_EBX] = le64_to_cpu(v->rbx);
    env->regs[R_ESP] = le64_to_cpu(v->rsp);
    env->regs[R_EBP] = le64_to_cpu(v->rbp);
    env->regs[R_ESI] = le64_to_cpu(v->rsi);
    env->regs[R_EDI] = le64_to_cpu(v->rdi);
    env->regs[R_R8] = le64_to_cpu(v->r8);
    env->regs[R_R9] = le64_to_cpu(v->r9);
    env->regs[R_R10] = le64_to_cpu(v->r10);
    env->regs[R_R11] = le64_to_cpu(v->r11);
    env->regs[R_R12] = le64_to_cpu(v->r12);
    env->regs[R_R13] = le64_to_cpu(v->r13);
    env->regs[R_R14] = le64_to_cpu(v->r14);
    env->regs[R_R15] = le64_to_cpu(v->r15);

    cpu_set_fpuc(env, le16_to_cpu(v->x87_fcw));
    env->fpstt = le16_to_cpu(v->x87_fsw) >> 11 & 7;
    env->fpus = le16_to_cpu(v->x87_fsw) & ~0x3800;
    for (int i = 0; i < 8; i++) {
        /* The full tag word of FNSAVE: 3 is an empty register. */
        env->fptags[i] = (le16_to_cpu(v->x87_ftw) >> (i * 2) & 3) == 3;
    }
    cpu_set_mxcsr(env, le32_to_cpu(v->mxcsr));
    for (int i = 0; i < CPU_NB_REGS; i++) {
        memcpy(&env->xmm_regs[i].ZMM_X(0), v->fpreg_xmm + i * 16, 16);
        memcpy(&env->xmm_regs[i].ZMM_X(1), v->fpreg_ymm + i * 16, 16);
    }

    env->coco.vmpl = v->vmpl & 3;
    env->coco.features = le64_to_cpu(v->sev_features);
    if (env->coco.features & SVM_SEV_FEAT_SECURE_AVIC) {
        x86_savic_load(env, le64_to_cpu(v->secure_avic_ctl));
    }
    env->hflags2 |= HF2_GIF_MASK | HF2_VGIF_MASK;
    env->hflags2 &= ~HF2_NMI_MASK;
    env->hflags &= ~(HF_INHIBIT_IRQ_MASK | HF_RF_MASK);
    env->old_exception = -1;
    x86_update_hflags(env);
    tlb_flush(env_cpu(env));
}

/*
 * The hypervisor runs the vCPU from the VMSA at the guest-physical address,
 * or no longer, with -1.
 */
static void snp_run_vmsa(CPUState *cs, run_on_cpu_data data)
{
    CPUX86State *env = cpu_env(cs);
    hwaddr gpa = data.target_ptr;
    g_autofree struct sev_es_save_area *v = NULL;
    const char *why = NULL;
    uint32_t *flags;

    env->coco.hold = X86_COCO_HOLD_NONE;
    env->coco.started = true;
    if (gpa == -1) {
        env->coco.offline = true;
        cs->halted = 1;
        return;
    }
    v = g_new0(struct sev_es_save_area, 1);
    WITH_RCU_READ_LOCK_GUARD() {
        flags = coco_page_flags(gpa, NULL, NULL);
        if (!flags || !(*flags & COCO_PAGE_VMSA)) {
            /* Table 15-40. */
            why = "RMPADJUST did not make the page a VMSA";
        } else if (!coco_private_read(gpa, v, sizeof(*v))) {
            why = "the page is not private";
        } else {
            why = vmsa_illegal(env, v);
        }
    }
    if (why) {
        env->coco.offline = true;
        cs->halted = 1;
        x86_coco_stop(cs, "SEV-SNP: VMRUN refuses the VMSA at 0x%"
                      HWADDR_PRIx " of CPU %d: %s", gpa, cs->cpu_index, why);
        return;
    }
    vmsa_load(env, v);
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
