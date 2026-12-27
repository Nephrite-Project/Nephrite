/*
 * The VMSA: what VMRUN loads of a SEV-SNP guest's vCPU, for TCG
 *
 * Section and table numbers are of the AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.46.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/guest-random.h"
#include "cpu.h"
#include "coco.h"
#include "exec/cputlb.h"
#include "sev.h"
#include "svm.h"
#include "tcg/helper-tcg.h"

/* Of a segment's attributes in the VMSA, as a descriptor's bits 55:52. */
#define VMSA_ATTRIB_L           (1U << 9)
#define VMSA_ATTRIB_DB          (1U << 10)

/* What struct sev_es_save_area ends before (Table B-4). */
#define VMSA_FRED_RSP0          0x8b8
#define VMSA_FPREG_K            0x980
#define VMSA_FPREG_ZMMHI        0x9c0
#define VMSA_FPREG_HIZMM        0xbc0

/* When a field is the vCPU's. */
typedef enum VMSAWhen {
    VMSA_ALWAYS,
    VMSA_DEBUG_SWAP,
    VMSA_SECURE_TSC,
    VMSA_FRED,
} VMSAWhen;

/* A field that a register of the vCPU is as it is. */
typedef struct VMSAField {
    uint16_t vmsa;
    uint8_t vmsa_size;
    uint8_t size;
    uint32_t reg;
    VMSAWhen when;
    /* A linear address, which VMRUN sign-extends. */
    bool address;
} VMSAField;

#define FLD(v, r, w, a) {                                               \
        .vmsa = offsetof(struct sev_es_save_area, v),                   \
        .vmsa_size = sizeof_field(struct sev_es_save_area, v),          \
        .size = sizeof_field(CPUX86State, r),                           \
        .reg = offsetof(CPUX86State, r),                                \
        .when = w,                                                      \
        .address = a,                                                   \
    }
#define VAL(v, r) FLD(v, r, VMSA_ALWAYS, false)
#define ADDR(v, r) FLD(v, r, VMSA_ALWAYS, true)
#define FRD(n, r, a) {                                                  \
        .vmsa = VMSA_FRED_RSP0 + 8 * (n),                               \
        .vmsa_size = 8,                                                 \
        .size = sizeof_field(CPUX86State, r),                           \
        .reg = offsetof(CPUX86State, r),                                \
        .when = VMSA_FRED,                                              \
        .address = a,                                                   \
    }

static const VMSAField vmsa_fields[] = {
    ADDR(vmpl0_ssp, pl0_ssp),
    ADDR(vmpl1_ssp, pl1_ssp),
    ADDR(vmpl2_ssp, pl2_ssp),
    ADDR(vmpl3_ssp, pl3_ssp),
    VAL(u_cet, u_cet),
    VAL(s_cet, s_cet),
    ADDR(ssp, guest_ssp),
    ADDR(isst_addr, int_ssp_table),
    VAL(xss, xss),
    VAL(xcr0, xcr0),
    VAL(dr6, dr[6]),
    FLD(dr0, dr[0], VMSA_DEBUG_SWAP, false),
    FLD(dr1, dr[1], VMSA_DEBUG_SWAP, false),
    FLD(dr2, dr[2], VMSA_DEBUG_SWAP, false),
    FLD(dr3, dr[3], VMSA_DEBUG_SWAP, false),
    FLD(dr0_addr_mask, dr_addr_mask[0], VMSA_DEBUG_SWAP, false),
    FLD(dr1_addr_mask, dr_addr_mask[1], VMSA_DEBUG_SWAP, false),
    FLD(dr2_addr_mask, dr_addr_mask[2], VMSA_DEBUG_SWAP, false),
    FLD(dr3_addr_mask, dr_addr_mask[3], VMSA_DEBUG_SWAP, false),
    VAL(rip, eip),
    VAL(rax, regs[R_EAX]),
    VAL(rcx, regs[R_ECX]),
    VAL(rdx, regs[R_EDX]),
    VAL(rbx, regs[R_EBX]),
    VAL(rsp, regs[R_ESP]),
    VAL(rbp, regs[R_EBP]),
    VAL(rsi, regs[R_ESI]),
    VAL(rdi, regs[R_EDI]),
    VAL(r8, regs[R_R8]),
    VAL(r9, regs[R_R9]),
    VAL(r10, regs[R_R10]),
    VAL(r11, regs[R_R11]),
    VAL(r12, regs[R_R12]),
    VAL(r13, regs[R_R13]),
    VAL(r14, regs[R_R14]),
    VAL(r15, regs[R_R15]),
    VAL(star, star),
    VAL(lstar, lstar),
    VAL(cstar, cstar),
    VAL(sfmask, fmask),
    ADDR(kernel_gs_base, kernelgsbase),
    VAL(sysenter_cs, sysenter_cs),
    VAL(sysenter_esp, sysenter_esp),
    VAL(sysenter_eip, sysenter_eip),
    VAL(cr2, cr[2]),
    VAL(g_pat, pat),
    VAL(br_from, lbr_from),
    VAL(br_to, lbr_to),
    VAL(last_excp_from, lbr_int_from),
    VAL(last_excp_to, lbr_int_to),
    VAL(spec_ctrl, spec_ctrl),
    VAL(pkru, pkru),
    VAL(tsc_aux, tsc_aux),
    /* Without Secure TSC, the processor runs the TSC by the VMCB alone. */
    FLD(guest_tsc_scale, coco.tsc_scale, VMSA_SECURE_TSC, false),
    FLD(guest_tsc_offset, coco.tsc_offset, VMSA_SECURE_TSC, false),
    VAL(x87_dp, fpdp),
    VAL(x87_fop, fpop),
    VAL(x87_ds, fpds),
    VAL(x87_cs, fpcs),
    VAL(x87_rip, fpip),
    FRD(0, fred_rsp0, true),
    FRD(1, fred_rsp1, true),
    FRD(2, fred_rsp2, true),
    FRD(3, fred_rsp3, true),
    FRD(4, fred_stklvls, false),
    FRD(5, fred_ssp1, true),
    FRD(6, fred_ssp2, true),
    FRD(7, fred_ssp3, true),
    FRD(8, fred_config, true),
};

/*
 * VMSA register protection (15.36.17.4): the quadwords that REG_PROT_NONCE is
 * XORed into. AMD leaves them to the processor, of which the guest learns by
 * the secrets page's VMSA_TWEAK_BITMAP (56860 rev. 1.60, 8.18.2.2 and Table
 * 77). Here, they are those of RIP, CR2, and the general and vector registers.
 */
#define TWEAKED(first, last) {                                          \
        offsetof(struct sev_es_save_area, first),                       \
        endof(struct sev_es_save_area, last),                           \
    }

static const struct {
    uint16_t start;
    uint16_t end;
} vmsa_tweaked[] = {
    TWEAKED(rip, rip),
    TWEAKED(rsp, rsp),
    TWEAKED(rax, rax),
    TWEAKED(cr2, cr2),
    TWEAKED(rcx, rbx),
    TWEAKED(rbp, r15),
    TWEAKED(fpreg_xmm, fpreg_ymm),
};

void x86_vmsa_tweak_bitmap(uint8_t bitmap[64])
{
    memset(bitmap, 0, 64);
    for (int i = 0; i < ARRAY_SIZE(vmsa_tweaked); i++) {
        for (int k = vmsa_tweaked[i].start; k < vmsa_tweaked[i].end; k += 8) {
            bitmap[k / 64] |= 1 << (k / 8 % 8);
        }
    }
}

void x86_vmsa_tweak(struct sev_es_save_area *v)
{
    uint8_t *page = (uint8_t *)v;
    uint64_t nonce = le64_to_cpu(v->reg_prot_nonce);

    if (!(le64_to_cpu(v->sev_features) & SVM_SEV_FEAT_VMSA_REG_PROT)) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(vmsa_tweaked); i++) {
        for (int k = vmsa_tweaked[i].start; k < vmsa_tweaked[i].end; k += 8) {
            stq_le_p(page + k, ldq_le_p(page + k) ^ nonce);
        }
    }
}

static void vmsa_save_seg(struct vmcb_seg *s, const SegmentCache *sc)
{
    s->selector = cpu_to_le16(sc->selector);
    s->attrib = cpu_to_le16((sc->flags >> 8 & 0xff) |
                            (sc->flags >> 12 & 0xf00));
    s->limit = cpu_to_le32(sc->limit);
    s->base = cpu_to_le64(sc->base);
}

static bool vmsa_field_used(CPUX86State *env, const VMSAField *f,
                            uint64_t features)
{
    switch (f->when) {
    case VMSA_DEBUG_SWAP:
        return features & SVM_SEV_FEAT_DEBUG_SWAP;
    case VMSA_SECURE_TSC:
        return features & SVM_SEV_FEAT_SECURE_TSC;
    case VMSA_FRED:
        return env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_FRED;
    default:
        return true;
    }
}

static void vmsa_load_table(CPUX86State *env, SegmentCache *sc,
                            const struct vmcb_seg *s)
{
    sc->selector = le16_to_cpu(s->selector);
    sc->base = x86_la_adjust(env, le64_to_cpu(s->base));
    sc->limit = le32_to_cpu(s->limit);
    sc->flags = (le16_to_cpu(s->attrib) & 0xff) << 8 |
                (le16_to_cpu(s->attrib) & 0xf00) << 12;
}

static void vmsa_load_seg(CPUX86State *env, int reg, const struct vmcb_seg *s,
                          int dpl)
{
    SegmentCache sc;

    vmsa_load_table(env, &sc, s);
    if (dpl >= 0) {
        sc.flags = (sc.flags & ~DESC_DPL_MASK) | dpl << DESC_DPL_SHIFT;
    }
    cpu_x86_load_seg_cache(env, reg, sc.selector, sc.base, sc.limit, sc.flags);
}

/*
 * What VMRUN refuses the VMSA for with VMEXIT_INVALID (15.5.1), or NULL. The
 * conditions on the VMCB's control area are the hypervisor's to meet.
 */
const char *x86_vmsa_illegal(CPUX86State *env,
                             const struct sev_es_save_area *v,
                             uint64_t allowed)
{
    uint64_t efer = le64_to_cpu(v->efer), cr0 = le64_to_cpu(v->cr0);
    uint64_t cr3 = le64_to_cpu(v->cr3), cr4 = le64_to_cpu(v->cr4);
    uint64_t u_cet = le64_to_cpu(v->u_cet), s_cet = le64_to_cpu(v->s_cet);
    uint64_t features = le64_to_cpu(v->sev_features);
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
    if ((features & SVM_SEV_FEAT_RESTRICTED_INJ) &&
        (features & SVM_SEV_FEAT_SECURE_AVIC)) {
        /* 15.36.16 and 15.36.21. */
        return "SEV_FEATURES has Restricted Injection and Secure AVIC";
    }
    if ((features & SVM_SEV_FEAT_ALTERNATE_INJ) &&
        (features & (SVM_SEV_FEAT_RESTRICTED_INJ |
                     SVM_SEV_FEAT_SECURE_AVIC))) {
        return "SEV_FEATURES has Alternate Injection and another way for "
               "interrupts";
    }
    if (features & SVM_SEV_FEAT_ALTERNATE_INJ) {
        const char *why = x86_alternate_illegal(v);

        if (why) {
            return why;
        }
    }
    if (!(le64_to_cpu(v->xcr0) & 1)) {
        return "XCR0[0] is clear";
    }
    if ((x86_coco.features & SVM_SEV_FEAT_SECURE_AVIC) &&
        !x86_savic_ctl_valid(le64_to_cpu(v->secure_avic_ctl))) {
        return "SECURE_AVIC_CTL has a reserved bit or no page";
    }
    if (features != allowed) {
        return "SEV_FEATURES are not those that the guest was launched with "
               "or gave with the VMSA";
    }
    return NULL;
}

/* The x87 registers and the vector registers, by type C of Table B-4. */
static void vmsa_save_fpu(CPUX86State *env, struct sev_es_save_area *v)
{
    uint8_t *page = (uint8_t *)v;
    uint16_t ftw = 0;

    for (int i = 0; i < 8; i++) {
        const floatx80 *st = &env->fpregs[(env->fpstt + i) & 7].d;
        int exp = env->fpregs[i].d.high & 0x7fff;
        uint64_t mant = env->fpregs[i].d.low;

        stq_le_p(v->fpreg_x87 + i * 10, st->low);
        stw_le_p(v->fpreg_x87 + i * 10 + 8, st->high);
        /* Empty, zero, special, or valid, as FNSAVE has them. */
        if (env->fptags[i]) {
            ftw |= 3 << (i * 2);
        } else if (!exp && !mant) {
            ftw |= 1 << (i * 2);
        } else if (!exp || exp == 0x7fff || !(mant >> 63)) {
            ftw |= 2 << (i * 2);
        }
    }
    v->x87_ftw = cpu_to_le16(ftw);
    v->x87_fsw = cpu_to_le16((env->fpus & ~0x3800) |
                             (env->fpstt & 7) << 11);
    v->x87_fcw = cpu_to_le16(env->fpuc);
    update_mxcsr_from_sse_status(env);
    v->mxcsr = cpu_to_le32(env->mxcsr);
    for (int i = 0; i < CPU_NB_REGS; i++) {
        const ZMMReg *r = &env->xmm_regs[i];

        for (int j = 0; j < 2; j++) {
            stq_le_p(v->fpreg_xmm + i * 16 + j * 8, r->ZMM_Q(j));
            stq_le_p(v->fpreg_ymm + i * 16 + j * 8, r->ZMM_Q(2 + j));
        }
        for (int j = 0; j < 4; j++) {
            stq_le_p(page + VMSA_FPREG_ZMMHI + i * 32 + j * 8,
                     r->ZMM_Q(4 + j));
        }
        for (int j = 0; j < 8; j++) {
            stq_le_p(page + VMSA_FPREG_HIZMM + i * 64 + j * 8,
                     env->xmm_regs[CPU_NB_REGS + i].ZMM_Q(j));
        }
    }
    for (int i = 0; i < NB_OPMASK_REGS; i++) {
        stq_le_p(page + VMSA_FPREG_K + i * 8, env->opmask_regs[i]);
    }
}

static void vmsa_load_fpu(CPUX86State *env, const struct sev_es_save_area *v)
{
    const uint8_t *page = (const uint8_t *)v;
    uint16_t ftw = le16_to_cpu(v->x87_ftw), fsw = le16_to_cpu(v->x87_fsw);

    cpu_set_fpuc(env, le16_to_cpu(v->x87_fcw));
    env->fpstt = fsw >> 11 & 7;
    env->fpus = fsw & ~0x3800;
    for (int i = 0; i < 8; i++) {
        /* In the order of the stack, but for FNSAVE's tags: 3 is empty. */
        floatx80 *st = &env->fpregs[(env->fpstt + i) & 7].d;

        st->low = ldq_le_p(v->fpreg_x87 + i * 10);
        st->high = lduw_le_p(v->fpreg_x87 + i * 10 + 8);
        env->fptags[i] = (ftw >> (i * 2) & 3) == 3;
    }
    cpu_set_mxcsr(env, le32_to_cpu(v->mxcsr));
    for (int i = 0; i < CPU_NB_REGS; i++) {
        ZMMReg *r = &env->xmm_regs[i];

        for (int j = 0; j < 2; j++) {
            r->ZMM_Q(j) = ldq_le_p(v->fpreg_xmm + i * 16 + j * 8);
            r->ZMM_Q(2 + j) = ldq_le_p(v->fpreg_ymm + i * 16 + j * 8);
        }
        for (int j = 0; j < 4; j++) {
            r->ZMM_Q(4 + j) = ldq_le_p(page + VMSA_FPREG_ZMMHI + i * 32 +
                                       j * 8);
        }
        for (int j = 0; j < 8; j++) {
            env->xmm_regs[CPU_NB_REGS + i].ZMM_Q(j) =
                ldq_le_p(page + VMSA_FPREG_HIZMM + i * 64 + j * 8);
        }
    }
    for (int i = 0; i < NB_OPMASK_REGS; i++) {
        env->opmask_regs[i] = ldq_le_p(page + VMSA_FPREG_K + i * 8);
    }
}

/*
 * VMRUN of the page V, which x86_vmsa_illegal() has nothing against, on the
 * vCPU's thread.
 */
void x86_vmsa_load(CPUX86State *env, const struct sev_es_save_area *v)
{
    const uint8_t *page = (const uint8_t *)v;
    uint64_t efer = le64_to_cpu(v->efer) & ~(uint64_t)MSR_EFER_SVME;
    uint64_t cr0 = le64_to_cpu(v->cr0), rflags = le64_to_cpu(v->rflags) | 2;
    uint64_t features = le64_to_cpu(v->sev_features);
    int cpl = v->cpl & 3;

    /* From a state without paging, so that long mode can be entered. */
    cpu_x86_update_cr0(env, CR0_ET_MASK);
    cpu_load_efer(env, efer);
    env->cr[3] = le64_to_cpu(v->cr3);
    cpu_x86_update_cr4(env, le64_to_cpu(v->cr4));
    cpu_x86_update_cr0(env, cr0);
    cpu_load_efer(env, efer);

    /* The CPL is the VMSA's, whatever SS says, but where the mode gives it. */
    if (!(cr0 & CR0_PE_MASK)) {
        cpl = 0;
    } else if (rflags & VM_MASK) {
        cpl = 3;
    }
    vmsa_load_seg(env, R_ES, &v->es, -1);
    vmsa_load_seg(env, R_CS, &v->cs, -1);
    vmsa_load_seg(env, R_SS, &v->ss, cpl);
    vmsa_load_seg(env, R_DS, &v->ds, -1);
    vmsa_load_seg(env, R_FS, &v->fs, -1);
    vmsa_load_seg(env, R_GS, &v->gs, -1);
    vmsa_load_table(env, &env->gdt, &v->gdtr);
    vmsa_load_table(env, &env->idt, &v->idtr);
    vmsa_load_table(env, &env->ldt, &v->ldtr);
    vmsa_load_table(env, &env->tr, &v->tr);

    /* The breakpoints of the old DR7 go before their addresses do. */
    cpu_x86_update_dr7(env, DR7_FIXED_1);
    for (int i = 0; i < ARRAY_SIZE(vmsa_fields); i++) {
        const VMSAField *f = &vmsa_fields[i];
        uint64_t val = ldn_le_p(page + f->vmsa, f->vmsa_size);

        if (vmsa_field_used(env, f, features)) {
            stn_he_p((char *)env + f->reg, f->size,
                     f->address ? x86_la_adjust(env, val) : val);
        }
    }
    cpu_x86_update_dr7(env, le64_to_cpu(v->dr7));
    env->debugctl = le64_to_cpu(v->dbgctl) & x86_debugctl_bits(env);
    if (env->debugctl & DEBUGCTL_BLD) {
        x86_bus_lock_watch(env);
    }
    if (env_archcpu(env)->eflags_in_tcg) {
        /* At INIT, which comes within cpu_exec(). */
        cpu_load_eflags(env, rflags, ~(CC_O | CC_S | CC_Z | CC_A | CC_P |
                                       CC_C | DF_MASK));
    } else {
        env->eflags = rflags;
    }
    vmsa_load_fpu(env, v);

    env->coco.vmpl = v->vmpl & 3;
    env->coco.features = features;
    env->coco.vtom_on = features & SVM_SEV_FEAT_VTOM;
    env->coco.vtom = le64_to_cpu(v->virtual_tom) & X86_COCO_VTOM_MASK;
    /* A VMSA without the feature ends that of the VMPL that ran before. */
    x86_savic_load(env, features & SVM_SEV_FEAT_SECURE_AVIC ?
                        le64_to_cpu(v->secure_avic_ctl) : 0);
    env->hflags2 |= HF2_GIF_MASK | HF2_VGIF_MASK;
    env->hflags2 &= ~HF2_NMI_MASK;
    env->hflags &= ~(HF_INHIBIT_IRQ_MASK | HF_RF_MASK);
    x86_alternate_load(env, v);
    env->old_exception = -1;
    x86_update_hflags(env);
    tlb_flush(env_cpu(env));
}

/*
 * What an automatic exit with the exit code writes to the page V, which holds
 * what VMRUN found there, on the vCPU's thread.
 */
void x86_vmsa_save(CPUX86State *env, struct sev_es_save_area *v,
                   uint64_t exit_code)
{
    uint8_t *page = (uint8_t *)v;

    vmsa_save_seg(&v->es, &env->segs[R_ES]);
    vmsa_save_seg(&v->cs, &env->segs[R_CS]);
    vmsa_save_seg(&v->ss, &env->segs[R_SS]);
    vmsa_save_seg(&v->ds, &env->segs[R_DS]);
    vmsa_save_seg(&v->fs, &env->segs[R_FS]);
    vmsa_save_seg(&v->gs, &env->segs[R_GS]);
    vmsa_save_seg(&v->gdtr, &env->gdt);
    vmsa_save_seg(&v->idtr, &env->idt);
    vmsa_save_seg(&v->ldtr, &env->ldt);
    vmsa_save_seg(&v->tr, &env->tr);
    v->cpl = env->hflags & HF_CPL_MASK;
    v->efer = cpu_to_le64(env->efer | MSR_EFER_SVME);
    v->cr0 = cpu_to_le64(env->cr[0]);
    v->cr3 = cpu_to_le64(env->cr[3]);
    v->cr4 = cpu_to_le64(env->cr[4]);
    v->dr7 = cpu_to_le64(env->dr[7]);
    v->rflags = cpu_to_le64((env_archcpu(env)->eflags_in_tcg ?
                             cpu_compute_eflags(env) : env->eflags) | 2);
    v->dbgctl = cpu_to_le64(env->debugctl);
    for (int i = 0; i < ARRAY_SIZE(vmsa_fields); i++) {
        const VMSAField *f = &vmsa_fields[i];

        if (vmsa_field_used(env, f, env->coco.features)) {
            stn_le_p(page + f->vmsa, f->vmsa_size,
                     ldn_he_p((char *)env + f->reg, f->size));
        }
    }
    vmsa_save_fpu(env, v);
    if (env->coco.vtom_on) {
        v->virtual_tom = cpu_to_le64(env->coco.vtom);
    }
    if (env->coco.features & SVM_SEV_FEAT_SECURE_AVIC) {
        v->secure_avic_ctl = cpu_to_le64(env->coco.savic_ctl);
    }
    x86_alternate_save(env, v);
    /* 15.36.9: every automatic exit has these, not reflected #VCs alone. */
    v->guest_exit_code = cpu_to_le64(exit_code);
    v->guest_exit_info_1 = 0;
    v->guest_exit_info_2 = 0;
    v->guest_exit_int_info = 0;
    v->guest_nrip = cpu_to_le64(env->eip);
    if (env->coco.features & SVM_SEV_FEAT_VMSA_REG_PROT) {
        qemu_guest_getrandom_nofail(&v->reg_prot_nonce,
                                    sizeof(v->reg_prot_nonce));
    }
}
