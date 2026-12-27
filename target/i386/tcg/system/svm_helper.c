/*
 *  x86 SVM helpers (system only)
 *
 *  Copyright (c) 2003 Fabrice Bellard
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
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/cputlb.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/cpu-loop.h"
#include "system/runstate.h"
#include "tcg/helper-tcg.h"
#include "coco.h"

/*
 * The VMCB, the host save area, and the I/O and MSR permission maps: through
 * the vCPU's TLB with the physical MMU index, as svm_load_seg() reads them,
 * rather than an address space lookup at every access, which each VMRUN and
 * #VMEXIT, with a hundred or so, and each I/O or MSR access in guest mode
 * would pay.
 */
static inline uint64_t svm_ldq(CPUX86State *env, hwaddr addr)
{
    return cpu_ldq_le_mmuidx_ra(env, addr, MMU_PHYS_IDX, 0);
}

static inline uint32_t svm_ldl(CPUX86State *env, hwaddr addr)
{
    return cpu_ldl_le_mmuidx_ra(env, addr, MMU_PHYS_IDX, 0);
}

static inline uint32_t svm_lduw(CPUX86State *env, hwaddr addr)
{
    return cpu_lduw_le_mmuidx_ra(env, addr, MMU_PHYS_IDX, 0);
}

static inline uint32_t svm_ldub(CPUX86State *env, hwaddr addr)
{
    return cpu_ldub_mmuidx_ra(env, addr, MMU_PHYS_IDX, 0);
}

static inline void svm_stq(CPUX86State *env, hwaddr addr, uint64_t val)
{
    cpu_stq_le_mmuidx_ra(env, addr, val, MMU_PHYS_IDX, 0);
}

static inline void svm_stl(CPUX86State *env, hwaddr addr, uint32_t val)
{
    cpu_stl_le_mmuidx_ra(env, addr, val, MMU_PHYS_IDX, 0);
}

static inline void svm_stw(CPUX86State *env, hwaddr addr, uint32_t val)
{
    cpu_stw_le_mmuidx_ra(env, addr, val, MMU_PHYS_IDX, 0);
}

static inline void svm_stb(CPUX86State *env, hwaddr addr, uint32_t val)
{
    cpu_stb_mmuidx_ra(env, addr, val, MMU_PHYS_IDX, 0);
}


/* Secure Virtual Machine helpers */

/* Sets GIF; an INIT that the clear GIF held is pending again. */
static void svm_set_gif(CPUX86State *env)
{
    env->hflags2 |= HF2_GIF_MASK;
    if (env->svm_init_held) {
        env->svm_init_held = false;
        cpu_set_interrupt(env_cpu(env), CPU_INTERRUPT_INIT);
    }
}

static void svm_save_seg(CPUX86State *env, int mmu_idx, hwaddr addr,
                         const SegmentCache *sc)
{
    cpu_stw_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, selector),
                      sc->selector, mmu_idx, 0);
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, base),
                      sc->base, mmu_idx, 0);
    cpu_stl_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, limit),
                      sc->limit, mmu_idx, 0);
    cpu_stw_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, attrib),
                      ((sc->flags >> 8) & 0xff)
                      | ((sc->flags >> 12) & 0x0f00),
                      mmu_idx, 0);
}

/*
 * VMRUN and VMLOAD canonicalizes (i.e., sign-extend to bit 63) all base
 * addresses in the segment registers that have been loaded.
 */
static inline void svm_canonicalization(CPUX86State *env, target_ulong *seg_base)
{
    uint16_t shift_amt = 64 - cpu_x86_virtual_addr_width(env);
    *seg_base = (((int64_t) *seg_base) << shift_amt) >> shift_amt;
}

static void svm_load_seg(CPUX86State *env, int mmu_idx, hwaddr addr,
                         SegmentCache *sc)
{
    unsigned int flags;

    sc->selector =
        cpu_lduw_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, selector),
                           mmu_idx, 0);
    sc->base =
        cpu_ldq_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, base),
                          mmu_idx, 0);
    sc->limit =
        cpu_ldl_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, limit),
                          mmu_idx, 0);
    flags =
        cpu_lduw_le_mmuidx_ra(env, addr + offsetof(struct vmcb_seg, attrib),
                           mmu_idx, 0);
    sc->flags = ((flags & 0xff) << 8) | ((flags & 0x0f00) << 12);

    svm_canonicalization(env, &sc->base);
}

static void svm_load_seg_cache(CPUX86State *env, int mmu_idx,
                               hwaddr addr, int seg_reg)
{
    SegmentCache sc;

    svm_load_seg(env, mmu_idx, addr, &sc);
    cpu_x86_load_seg_cache(env, seg_reg, sc.selector,
                           sc.base, sc.limit, sc.flags);
}

/* The segment registers of the VMCB's SEG group. */
static const struct {
    X86Seg reg;
    size_t offset;
} svm_cached_segs[] = {
    { R_ES, offsetof(struct vmcb, save.es) },
    { R_CS, offsetof(struct vmcb, save.cs) },
    { R_SS, offsetof(struct vmcb, save.ss) },
    { R_DS, offsetof(struct vmcb, save.ds) },
};

/*
 * The VMCB Clean field of the VMCB being run: its set bits let VMRUN take
 * those groups of guest state from the processor's cache of the VMCB last
 * run, if that is this one.
 */
static uint32_t svm_clean_bits(CPUX86State *env)
{
    SVMStateCache *c = &env->svm_cache;

    if (!(env->features[FEAT_SVM] & CPUID_SVM_VMCBCLEAN) ||
        !c->valid || c->vmcb != env->vm_vmcb) {
        return 0;
    }
    return x86_ldl_phys(env_cpu(env),
                        env->vm_vmcb + offsetof(struct vmcb, control.clean));
}

/*
 * Whether an intercepted PAUSE has a filter threshold, whose cycles guest
 * mode then counts (svm_pause_exits).
 */
static bool svm_pause_threshold(CPUX86State *env)
{
    return (env->intercept & (1ULL << (SVM_EXIT_PAUSE - SVM_EXIT_INTR))) &&
           (env->features[FEAT_SVM] & CPUID_SVM_PAUSEFILTER) &&
           (env->features[FEAT_SVM] & CPUID_SVM_PFTHRESHOLD) &&
           env->svm_pause_filter_thresh;
}

/*
 * With shadow stacks, VMRUN and #VMEXIT switch S_CET, SSP, and ISST_ADDR,
 * sign-extending the shadow-stack pointers, and VMRUN fails for an S_CET
 * with reserved bits set (AMD64 Architecture Programmer's Manual Volume 2,
 * 24593 rev. 3.45, 15.5.1 and Table B-2).
 */
static void svm_save_cet(CPUX86State *env, hwaddr addr)
{

    svm_stq(env, addr + offsetof(struct vmcb, save.s_cet), env->s_cet);
    svm_stq(env, addr + offsetof(struct vmcb, save.ssp), env->guest_ssp);
#ifdef TARGET_X86_64
    svm_stq(env, addr + offsetof(struct vmcb, save.isst_addr),
                 env->int_ssp_table);
#endif
}

static bool svm_load_cet(CPUX86State *env, hwaddr addr)
{
    uint64_t s_cet = svm_ldq(env, addr + offsetof(struct vmcb, save.s_cet));
    int i;

    if (!x86_cet_msr_valid(env, MSR_IA32_S_CET, s_cet)) {
        return false;
    }
    env->s_cet = s_cet;
    env->guest_ssp = x86_la_adjust(env, svm_ldq(env, addr +
                                   offsetof(struct vmcb, save.ssp)));
#ifdef TARGET_X86_64
    env->int_ssp_table = x86_la_adjust(env, svm_ldq(env, addr +
                                       offsetof(struct vmcb, save.isst_addr)));
#endif
    for (i = 0; i < 4; i++) {
        *x86_pl_ssp(env, i) = x86_la_adjust(env, *x86_pl_ssp(env, i));
    }
    return true;
}

/*
 * The FRED MSRs that FRED virtualization switches, with their reserved bits,
 * the addresses among them made canonical; IA32_FRED_RSP0 is the
 * hypervisor's to switch, and IA32_PL0_SSP has no place in the VMCB (AMD64
 * FRED Virtualization 69191 rev. 1.10; AMD64 Architecture Programmer's
 * Manual Volume 2, 24593 rev. 3.46, Table B-2).
 */
#ifdef TARGET_X86_64
static const struct {
    size_t vmcb;
    size_t env;
    uint64_t reserved;
    bool address;
} svm_fred_msrs[] = {
    { offsetof(struct vmcb, save.fred_rsp1),
      offsetof(CPUX86State, fred_rsp1), 0x3f, true },
    { offsetof(struct vmcb, save.fred_rsp2),
      offsetof(CPUX86State, fred_rsp2), 0x3f, true },
    { offsetof(struct vmcb, save.fred_rsp3),
      offsetof(CPUX86State, fred_rsp3), 0x3f, true },
    { offsetof(struct vmcb, save.fred_stklvls),
      offsetof(CPUX86State, fred_stklvls), 0, false },
    { offsetof(struct vmcb, save.fred_ssp1),
      offsetof(CPUX86State, fred_ssp1), 7, true },
    { offsetof(struct vmcb, save.fred_ssp2),
      offsetof(CPUX86State, fred_ssp2), 7, true },
    { offsetof(struct vmcb, save.fred_ssp3),
      offsetof(CPUX86State, fred_ssp3), 7, true },
    { offsetof(struct vmcb, save.fred_config),
      offsetof(CPUX86State, fred_config), FRED_CONFIG_RESERVED, true },
};

static uint64_t *svm_fred_msr(CPUX86State *env, int i)
{
    return (uint64_t *)((char *)env + svm_fred_msrs[i].env);
}

/* FRED virtualization, which VMCB offset 0B8h enables. */
static bool svm_fred_virt_enabled(CPUX86State *env, uint64_t virt_ext)
{
    return (env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_FRED) &&
           (virt_ext & FRED_VIRT_ENABLE_MASK);
}

static void svm_save_fred(CPUX86State *env, hwaddr addr)
{
    for (int i = 0; i < ARRAY_SIZE(svm_fred_msrs); i++) {
        x86_stq_phys(env_cpu(env), addr + svm_fred_msrs[i].vmcb,
                     *svm_fred_msr(env, i));
    }
}

/* Loads the FRED MSRs from the save area at ADDR, unless one is invalid. */
static bool svm_load_fred(CPUX86State *env, hwaddr addr)
{
    uint64_t val[ARRAY_SIZE(svm_fred_msrs)];

    for (int i = 0; i < ARRAY_SIZE(svm_fred_msrs); i++) {
        val[i] = x86_ldq_phys(env_cpu(env), addr + svm_fred_msrs[i].vmcb);
        if (val[i] & svm_fred_msrs[i].reserved) {
            return false;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(svm_fred_msrs); i++) {
        *svm_fred_msr(env, i) = svm_fred_msrs[i].address ?
                                x86_la_adjust(env, val[i]) : val[i];
    }
    return true;
}
#else
static bool svm_fred_virt_enabled(CPUX86State *env, uint64_t virt_ext)
{
    return false;
}

static void svm_save_fred(CPUX86State *env, hwaddr addr)
{
}

static bool svm_load_fred(CPUX86State *env, hwaddr addr)
{
    return true;
}
#endif

/*
 * A FRED guest runs at ring 0 in 64-bit mode or at ring 3 with IOPL 0, as
 * its CPL and SS.DPL both say (AMD64 FRED Virtualization 69191 rev. 1.10).
 */
static bool svm_fred_ring_valid(CPUX86State *env, int ring)
{
    switch (ring) {
    case 0:
        return env->segs[R_CS].flags & DESC_L_MASK;
    case 3:
        return !(env->eflags & IOPL_MASK);
    default:
        return false;
    }
}

/*
 * DebugCtl and the last branch MSRs, as LBR virtualization swaps them with
 * those of the save area at ADDR (AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.45, 15.23.1).
 */
static void svm_store_lbr(CPUX86State *env, hwaddr addr)
{

    svm_stq(env, addr + offsetof(struct vmcb, save.dbgctl), env->debugctl);
    svm_stq(env, addr + offsetof(struct vmcb, save.br_from),
                 env->lbr_from);
    svm_stq(env, addr + offsetof(struct vmcb, save.br_to), env->lbr_to);
    svm_stq(env, addr + offsetof(struct vmcb, save.last_excp_from),
                 env->lbr_int_from);
    svm_stq(env, addr + offsetof(struct vmcb, save.last_excp_to),
                 env->lbr_int_to);
}

/*
 * The PMC registers that PMC virtualization switches, between the
 * processor and the state save area at ADDR: a VMCB's, or the host save
 * area's for the host's (AMD64 Architecture Programmer's Manual Volume 2,
 * 24593 rev. 3.46, 15.39 and Table B-2).
 */
static void svm_pmc_read(CPUX86State *env, hwaddr addr, uint64_t *regs)
{

    for (int i = 0; i < 12; i++) {
        regs[i] = svm_ldq(env, addr + offsetof(struct vmcb,
                                                   save.perf_ctl_ctr[i]));
    }
    regs[12] = svm_ldq(env, addr + offsetof(struct vmcb,
                                                save.instr_retired_ctr));
    regs[13] = svm_ldq(env, addr + offsetof(struct vmcb,
                                                save.perf_ctr_global_sts));
    regs[14] = svm_ldq(env, addr + offsetof(struct vmcb,
                                                save.perf_ctr_global_ctl));
}

static void svm_pmc_write(CPUX86State *env, hwaddr addr,
                          const uint64_t *regs)
{

    for (int i = 0; i < 12; i++) {
        svm_stq(env, addr + offsetof(struct vmcb, save.perf_ctl_ctr[i]),
                     regs[i]);
    }
    svm_stq(env, addr + offsetof(struct vmcb, save.instr_retired_ctr),
                 regs[12]);
    svm_stq(env, addr + offsetof(struct vmcb, save.perf_ctr_global_sts),
                 regs[13]);
    svm_stq(env, addr + offsetof(struct vmcb, save.perf_ctr_global_ctl),
                 regs[14]);
}

static void svm_load_lbr(CPUX86State *env, hwaddr addr)
{

    env->debugctl = svm_ldq(env, addr + offsetof(struct vmcb,
                                                     save.dbgctl)) &
                    x86_debugctl_bits(env);
    if (env->debugctl & DEBUGCTL_BLD) {
        x86_bus_lock_watch(env);
    }
    env->lbr_from = svm_ldq(env, addr + offsetof(struct vmcb,
                                                     save.br_from));
    env->lbr_to = svm_ldq(env, addr + offsetof(struct vmcb, save.br_to));
    env->lbr_int_from = svm_ldq(env, addr + offsetof(struct vmcb,
                                                         save.last_excp_from));
    env->lbr_int_to = svm_ldq(env, addr + offsetof(struct vmcb,
                                                       save.last_excp_to));
}

/*
 * AVIC, which needs nested paging, and x2AVIC, which needs AVIC, with
 * their pointers in the physical address width and a physical APIC ID
 * table of up to 256 entries for xAVIC, 512 for x2AVIC, else VMRUN fails
 * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.45,
 * 15.29.4).
 */
static void svm_vmrun_avic(CPUX86State *env, SVMStateCache *c,
                           uint32_t clean, uintptr_t retaddr)
{
    uint64_t high = ~MAKE_64BIT_MASK(0, env_archcpu(env)->phys_bits);

    env->svm_avic = (env->features[FEAT_SVM] & CPUID_SVM_AVIC) &&
                    (env->int_ctl & AVIC_ENABLE_MASK);
    env->svm_x2avic = (env->features[FEAT_SVM] & CPUID_SVM_X2AVIC) &&
                      (env->int_ctl & X2AVIC_ENABLE_MASK);
    if (env->svm_x2avic && !env->svm_avic) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, retaddr);
    }
    /*
     * The processor may cache the group at any VMRUN, AVIC on or not, so
     * a VMM that wrote it before turning AVIC on leaves it clean.
     */
    if (!(clean & SVM_CLEAN_AVIC)) {
        c->avic_vapic_bar =
            svm_ldq(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.avic_vapic_bar));
        c->avic_backing_page =
            svm_ldq(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.avic_backing_page));
        c->avic_logical_id =
            svm_ldq(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.avic_logical_id));
        c->avic_physical_id =
            svm_ldq(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.avic_physical_id));
    }
    if (!env->svm_avic) {
        return;
    }
    env->svm_avic_bar = c->avic_vapic_bar & ~0xfffULL;
    env->svm_avic_backing = c->avic_backing_page & ~0xfffULL;
    env->svm_avic_logical = c->avic_logical_id & ~0xfffULL;
    env->svm_avic_physical = c->avic_physical_id & ~0xfffULL;
    env->svm_avic_max_index = c->avic_physical_id & 0xfff;
    /*
     * x2AVIC_EXT lets the physical APIC ID table take up to eight pages,
     * as many as the index's bits 11:9 say (AMD64 Architecture Programmer's
     * Manual Volume 2, 24593 rev. 3.46, 15.29.4.3 and 15.29.5.2).
     */
    if (!(env->hflags2 & HF2_NPT_MASK) ||
        ((env->svm_avic_bar | env->svm_avic_backing | env->svm_avic_logical |
          env->svm_avic_physical) & high) ||
        (!(env->svm_x2avic &&
           (env->features[FEAT_8000_000A_ECX] & CPUID_SVM_ECX_X2AVIC_EXT)) &&
         env->svm_avic_max_index > (env->svm_x2avic ? 511 : 255))) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, retaddr);
    }
}

/* The guest's DebugCtl and last branch MSRs, which the cache now holds. */
static void svm_cache_lbr(CPUX86State *env, SVMStateCache *c)
{
    c->dbgctl = env->debugctl;
    c->br_from = env->lbr_from;
    c->br_to = env->lbr_to;
    c->last_excp_from = env->lbr_int_from;
    c->last_excp_to = env->lbr_int_to;
}

/* A segment as #VMEXIT stores it and VMRUN would load it back. */
static void svm_cache_seg(CPUX86State *env, SegmentCache *dst,
                          const SegmentCache *src)
{
    unsigned int attrib = ((src->flags >> 8) & 0xff) |
                          ((src->flags >> 12) & 0x0f00);

    dst->selector = (uint16_t)src->selector;
    dst->base = src->base;
    svm_canonicalization(env, &dst->base);
    dst->limit = src->limit;
    dst->flags = ((attrib & 0xff) << 8) | ((attrib & 0x0f00) << 12);
}

/*
 * The CR4 bits that change what the TLB entries made under them hold, as
 * the processor applies them at each access instead.
 */
#define SVM_TLB_CR4_BITS \
    (CR4_SMEP_MASK | CR4_SMAP_MASK | CR4_LA57_MASK | CR4_PKE_MASK | \
     CR4_PKS_MASK)

/*
 * The guest's translations outlive #VMEXIT and VMRUN, tagged with its
 * ASID, until TLB_CONTROL or the guest drops them (AMD64 Architecture
 * Programmer's Manual Volume 2, 24593 rev. 3.45, 15.16.1). Guest mode's
 * MMU indexes hold those of one ASID, made under one CR4 protection,
 * nested paging mode, and xAVIC vAPIC base, as their entries hold what
 * those decided.
 */
static X86GuestTLBTag svm_tlb_tag(CPUX86State *env, uint32_t asid)
{
    X86GuestTLBTag tag = {
        .id = asid,
        .apic = env->svm_avic && !env->svm_x2avic ? env->svm_avic_bar
                                                  : (hwaddr)-1,
        .cr4 = env->cr[4] & SVM_TLB_CR4_BITS,
        .pg_mode = env->nested_pg_mode,
    };

    return tag;
}

static void svm_vmrun_tlb(CPUX86State *env, uint32_t asid)
{
    CPUState *cs = env_cpu(env);
    uint8_t tlb_ctl = svm_ldub(env, env->vm_vmcb +
                                    offsetof(struct vmcb, control.tlb_ctl));
    X86GuestTLBTag tag = svm_tlb_tag(env, asid);
    bool flush = false;

    switch (tlb_ctl) {
    case TLB_CONTROL_DO_NOTHING:
        break;
    case TLB_CONTROL_FLUSH_ASID:
    case TLB_CONTROL_FLUSH_ASID_LOCAL:
        if (env->features[FEAT_SVM] & CPUID_SVM_FLUSHASID) {
            flush = true;
            break;
        }
        /* fall through */
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "VMRUN: reserved TLB_CONTROL 0x%02x\n",
                      tlb_ctl);
        /* fall through */
    case TLB_CONTROL_FLUSH_ALL_ASID:
        tlb_flush(cs);
        x86_guest_tlb_forget(env);
        break;
    }
    x86_guest_tlb_enter(env, &tag, flush);
}

static inline bool is_efer_invalid_state (CPUX86State *env)
{
    if (!(env->efer & MSR_EFER_SVME)) {
        return true;
    }

    if (env->efer & ~(x86_efer_writable(env) | MSR_EFER_LMA)) {
        return true;
    }

    if ((env->efer & (MSR_EFER_LMA | MSR_EFER_LME)) &&
            !(env->features[FEAT_8000_0001_EDX] & CPUID_EXT2_LM)) {
        return true;
    }

    if ((env->efer & MSR_EFER_LME) && (env->cr[0] & CR0_PG_MASK)
                                && !(env->cr[4] & CR4_PAE_MASK)) {
        return true;
    }

    if ((env->efer & MSR_EFER_LME) && (env->cr[0] & CR0_PG_MASK)
                                && !(env->cr[0] & CR0_PE_MASK)) {
        return true;
    }

    if ((env->efer & MSR_EFER_LME) && (env->cr[0] & CR0_PG_MASK)
                                && (env->cr[4] & CR4_PAE_MASK)
                                && (env->segs[R_CS].flags & DESC_L_MASK)
                                && (env->segs[R_CS].flags & DESC_B_MASK)) {
        return true;
    }

    return false;
}

static inline bool virtual_gif_enabled(CPUX86State *env)
{
    if (likely(env->hflags & HF_GUEST_MASK)) {
        return (env->features[FEAT_SVM] & CPUID_SVM_VGIF)
                    && (env->int_ctl & V_GIF_ENABLED_MASK);
    }
    return false;
}

/*
 * Whether VMLOAD or VMSAVE, run in guest mode without its intercept, takes
 * RAX as a guest physical address, as VMSAVE and VMLOAD virtualization has
 * it where enabled, rather than as a host physical one. Enabled, it needs
 * nested paging and a hypervisor in 64-bit mode, else the instruction exits
 * as if intercepted (AMD64 Architecture Programmer's Manual Volume 2, 24593
 * rev. 3.45, 15.33.1).
 */
static bool virtual_vm_load_save_enabled(CPUX86State *env, uint64_t exit_code,
                                         uintptr_t retaddr)
{
    uint64_t lbr_ctl, host_efer;
    uint16_t host_cs_attrib;

    if (likely(!(env->hflags & HF_GUEST_MASK)) ||
        !(env->features[FEAT_SVM] & CPUID_SVM_V_VMSAVE_VMLOAD)) {
        return false;
    }
    lbr_ctl = svm_ldq(env, env->vm_vmcb +
                           offsetof(struct vmcb, control.lbr_ctl));
    if (!(lbr_ctl & V_VMLOAD_VMSAVE_ENABLED_MASK)) {
        return false;
    }
    host_efer = svm_ldq(env, env->vm_hsave +
                             offsetof(struct vmcb, save.efer));
    host_cs_attrib = svm_lduw(env, env->vm_hsave +
                                   offsetof(struct vmcb, save.cs.attrib));
    if (!(env->hflags2 & HF2_NPT_MASK) || !(host_efer & MSR_EFER_LMA) ||
        !(host_cs_attrib & (DESC_L_MASK >> 12))) {
        cpu_vmexit(env, exit_code, 0, retaddr);
    }
    return true;
}

static inline bool virtual_gif_set(CPUX86State *env)
{
    return !virtual_gif_enabled(env) || (env->int_ctl & V_GIF_MASK);
}

void HELPER(vmrun)(CPUX86State *env, int aflag, int next_eip_addend)
{
    CPUState *cs = env_cpu(env);
    X86CPU *cpu = env_archcpu(env);
    target_ulong addr;
    uint64_t nested_ctl;
    uint32_t event_inj;
    uint32_t asid;
    uint64_t new_cr0;
    uint64_t new_cr3;
    uint64_t new_cr4;
    uint64_t new_dr6;
    uint64_t new_dr7;
    SVMStateCache *c = &env->svm_cache;
    uint32_t clean;

    if (aflag == 2) {
        addr = env->regs[R_EAX];
    } else {
        addr = (uint32_t)env->regs[R_EAX];
    }

    /* Exceptions are checked before the intercept.  */
    if (addr & (0xfff | ((~0ULL) << env_archcpu(env)->phys_bits))) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, GETPC());
    }

    cpu_svm_check_intercept_param(env, SVM_EXIT_VMRUN, 0, GETPC());

    qemu_log_mask(CPU_LOG_TB_IN_ASM, "vmrun! " TARGET_FMT_lx "\n", addr);

    env->vm_vmcb = addr;
    env->db_movss = 0;

    /* save the current CPU state in the hsave page */
    svm_stq(env, env->vm_hsave + offsetof(struct vmcb, save.gdtr.base),
             env->gdt.base);
    svm_stl(env, env->vm_hsave + offsetof(struct vmcb, save.gdtr.limit),
             env->gdt.limit);

    svm_stq(env, env->vm_hsave + offsetof(struct vmcb, save.idtr.base),
             env->idt.base);
    svm_stl(env, env->vm_hsave + offsetof(struct vmcb, save.idtr.limit),
             env->idt.limit);

    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.cr0), env->cr[0]);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.cr2), env->cr[2]);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.cr3), env->cr[3]);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.cr4), env->cr[4]);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.dr6), env->dr[6]);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.dr7), env->dr[7]);

    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.efer), env->efer);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.rflags),
             cpu_compute_eflags(env));

    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_hsave + offsetof(struct vmcb, save.es),
                 &env->segs[R_ES]);
    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_hsave + offsetof(struct vmcb, save.cs),
                 &env->segs[R_CS]);
    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_hsave + offsetof(struct vmcb, save.ss),
                 &env->segs[R_SS]);
    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_hsave + offsetof(struct vmcb, save.ds),
                 &env->segs[R_DS]);

    svm_stq(env, env->vm_hsave + offsetof(struct vmcb, save.rip),
             env->eip + next_eip_addend);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.rsp), env->regs[R_ESP]);
    svm_stq(env,
             env->vm_hsave + offsetof(struct vmcb, save.rax), env->regs[R_EAX]);
    if (x86_has_shstk(env)) {
        svm_save_cet(env, env->vm_hsave);
    }
    env->svm_fred_virt =
        svm_fred_virt_enabled(env, svm_ldq(env, env->vm_vmcb +
                                                offsetof(struct vmcb,
                                                         control.lbr_ctl)));
    if (env->svm_fred_virt) {
        svm_save_fred(env, env->vm_hsave);
    }

    clean = svm_clean_bits(env);
    c->valid = false;

    /* load the interception bitmaps so we do not need to access the
       vmcb in svm mode */
    if (!(clean & SVM_CLEAN_I)) {
        c->intercept = svm_ldq(env, env->vm_vmcb +
                                    offsetof(struct vmcb, control.intercept));
        c->intercept_vec5 =
            svm_ldl(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.intercept_vec5));
        c->intercept_cr_read =
            svm_lduw(env, env->vm_vmcb +
                          offsetof(struct vmcb, control.intercept_cr_read));
        c->intercept_cr_write =
            svm_lduw(env, env->vm_vmcb +
                          offsetof(struct vmcb, control.intercept_cr_write));
        c->intercept_dr_read =
            svm_lduw(env, env->vm_vmcb +
                          offsetof(struct vmcb, control.intercept_dr_read));
        c->intercept_dr_write =
            svm_lduw(env, env->vm_vmcb +
                          offsetof(struct vmcb, control.intercept_dr_write));
        c->intercept_exceptions =
            svm_ldl(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.intercept_exceptions));
        c->tsc_offset = svm_ldq(env, env->vm_vmcb +
                                     offsetof(struct vmcb, control.tsc_offset));
        c->pause_filter_thresh =
            svm_lduw(env, env->vm_vmcb +
                          offsetof(struct vmcb, control.pause_filter_thresh));
        c->pause_filter_count =
            svm_lduw(env, env->vm_vmcb +
                          offsetof(struct vmcb, control.pause_filter_count));
    }
    env->svm_pause_filter_thresh = c->pause_filter_thresh;
    env->svm_pause_filter_count = c->pause_filter_count;
    env->svm_pause_count = c->pause_filter_count;
    env->svm_last_pause = env->svm_pause_cycles;
    env->intercept = c->intercept;
    env->intercept_vec5 = c->intercept_vec5;
    /*
     * With V_SPEC_CTRL, the guest's IA32_SPEC_CTRL comes from the VMCB and
     * the host's waits aside (AMD64 Architecture Programmer's Manual Volume
     * 2, 24593 rev. 3.46, 15.37.1); TCG does not speculate, so that their OR
     * has nothing to control.
     */
    if (env->features[FEAT_SVM] & CPUID_SVM_V_SPEC_CTRL) {
        env->svm_host_spec_ctrl = env->spec_ctrl;
        env->spec_ctrl = svm_ldq(env, env->vm_vmcb +
                                      offsetof(struct vmcb, save.spec_ctrl));
    }
    /*
     * The bus lock threshold count, which the processor keeps while the
     * guest runs (AMD64 Architecture Programmer's Manual Volume 2, 24593
     * rev. 3.46, 15.14.5).
     */
    if (env->features[FEAT_SVM] & CPUID_SVM_BUS_LOCK_THRESHOLD) {
        env->svm_bus_lock_counter =
            svm_lduw(env, env->vm_vmcb +
                          offsetof(struct vmcb, control.bus_lock_counter));
        if (env->intercept_vec5 &
            (1 << (SVM_EXIT_BUSLOCK - SVM_EXIT_INVLPGB))) {
            x86_bus_lock_watch(env);
        }
    } else {
        env->intercept_vec5 &= ~(1 << (SVM_EXIT_BUSLOCK - SVM_EXIT_INVLPGB));
    }
    env->intercept_cr_read = c->intercept_cr_read;
    env->intercept_cr_write = c->intercept_cr_write;
    env->intercept_dr_read = c->intercept_dr_read;
    env->intercept_dr_write = c->intercept_dr_write;
    env->intercept_exceptions = c->intercept_exceptions;

    /* The guest's interrupt shadow, as STI's, which FRED tells apart. */
    env->hflags &= ~HF_INHIBIT_IRQ_MASK;
    env->shadow_movss = false;
    if (svm_ldl(env, env->vm_vmcb +
                offsetof(struct vmcb, control.int_state)) &
                 SVM_INTERRUPT_SHADOW_MASK) {
        env->hflags |= HF_INHIBIT_IRQ_MASK;
    }

    nested_ctl = svm_ldq(env, env->vm_vmcb + offsetof(struct vmcb,
                                                          control.nested_ctl));
    if (!(clean & SVM_CLEAN_ASID)) {
        c->asid = svm_ldl(env, env->vm_vmcb +
                               offsetof(struct vmcb, control.asid));
    }
    asid = c->asid;

    if (!(clean & SVM_CLEAN_IOPM)) {
        c->msrpm_base_pa =
            svm_ldq(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.msrpm_base_pa));
        c->iopm_base_pa =
            svm_ldq(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.iopm_base_pa));
    }
    env->svm_msrpm_base = c->msrpm_base_pa & ~0xfffULL;
    env->svm_iopm_base = c->iopm_base_pa & ~0xfffULL;

    if (env->svm_msrpm_base >= (1ull << cpu->phys_bits) - SVM_MSRPM_SIZE) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }

    if (env->svm_iopm_base >= (1ull << cpu->phys_bits) - SVM_IOPM_SIZE) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }

    env->nested_pg_mode = 0;
    env->svm_gaat = false;

    if (!cpu_svm_has_intercept(env, SVM_EXIT_VMRUN)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    if (asid == 0) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }

    if (!(clean & SVM_CLEAN_NP)) {
        c->nested_cr3 = svm_ldq(env, env->vm_vmcb +
                                     offsetof(struct vmcb, control.nested_cr3));
        c->g_pat = svm_ldq(env, env->vm_vmcb +
                                offsetof(struct vmcb, save.g_pat));
    }
    if (nested_ctl & SVM_NPT_ENABLED) {
        /*
         * The guest gets a PAT of its own, G_PAT, whose memory types VMRUN
         * checks (AMD64 Architecture Programmer's Manual Volume 2, 24593
         * rev. 3.46, 15.25.4).
         */
        if (!x86_pat_valid(c->g_pat)) {
            cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
        }
        env->svm_gpat = c->g_pat;
        env->nested_cr3 = c->nested_cr3;
        env->hflags2 |= HF2_NPT_MASK;

        env->nested_pg_mode = get_pg_mode(env) & PG_MODE_SVM_MASK;
        if (env->cr[4] & CR4_SMEP_MASK) {
            env->nested_pg_mode |= PG_MODE_NESTED_SMEP;
        }
        if ((nested_ctl & SVM_NPT_GMET) &&
            (env->features[FEAT_SVM] & CPUID_SVM_GMET)) {
            env->nested_pg_mode |= PG_MODE_GMET;
        }
        if ((nested_ctl & SVM_NPT_ROGPT) &&
            (env->features[FEAT_SVM] & CPUID_SVM_ROGPT)) {
            env->nested_pg_mode |= PG_MODE_ROGPT;
        }
        if ((nested_ctl & SVM_NPT_PML) &&
            (env->features[FEAT_8000_000A_ECX] & CPUID_SVM_ECX_PML)) {
            env->nested_pg_mode |= PG_MODE_PML;
        }
        /*
         * SSSCheck applies with a host in PAE paging and EFER.NXE, and is
         * silently ignored otherwise; without nested paging, VMRUN fails
         * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev.
         * 3.46, 15.25.15).
         */
        if ((nested_ctl & SVM_NPT_SSS) &&
            (env->features[FEAT_SVM] & CPUID_SVM_SSSCHECK) &&
            (env->nested_pg_mode & PG_MODE_PAE) &&
            (env->nested_pg_mode & PG_MODE_NXE)) {
            env->nested_pg_mode |= PG_MODE_SSS;
        }
    } else if ((nested_ctl & SVM_NPT_SSS) &&
               (env->features[FEAT_SVM] & CPUID_SVM_SSSCHECK)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    /*
     * Paging-Write and Verify Paging-Write need nested paging and a 64-bit
     * host (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev.
     * 3.46, 15.25.6.2 and 15.25.6.3).
     */
    if ((nested_ctl & SVM_NPT_PW) &&
        (env->features[FEAT_8000_000A_ECX] & CPUID_SVM_ECX_PW)) {
        if (!(nested_ctl & SVM_NPT_ENABLED) ||
            !(env->nested_pg_mode & PG_MODE_LMA)) {
            cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
        }
        env->nested_pg_mode |= PG_MODE_PW;
    }
    if ((nested_ctl & SVM_NPT_VPW) &&
        (env->features[FEAT_8000_000A_ECX] & CPUID_SVM_ECX_VPW)) {
        if (!(nested_ctl & SVM_NPT_ENABLED) ||
            !(env->nested_pg_mode & PG_MODE_LMA)) {
            cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
        }
        env->nested_pg_mode |= PG_MODE_VPW;
    }
    /*
     * GAAT, which needs nested paging, a 64-bit host, and GAATP's bits
     * 63:52 clear (AMD64 Architecture Programmer's Manual Volume 2, 24593
     * rev. 3.46, 15.40.3 and Appendix B).
     */
    if ((nested_ctl & SVM_NPT_GAAT) &&
        (env->features[FEAT_8000_000A_ECX] & CPUID_SVM_ECX_GAAT)) {
        env->svm_gaatp = svm_ldq(env, env->vm_vmcb +
                                      offsetof(struct vmcb, control.gaatp));
        env->svm_gaat_prefix =
            svm_ldl(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.gaat_prefix_width)) &
            0x3f;
        if (!(nested_ctl & SVM_NPT_ENABLED) ||
            !(env->nested_pg_mode & PG_MODE_LMA) ||
            (env->svm_gaatp >> 52)) {
            cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
        }
        env->svm_gaat = true;
    }
    /*
     * Without TlbiCtl, guests may always run INVLPGB and TLBSYNC (AMD64
     * Architecture Programmer's Manual Volume 2, 24593 rev. 3.45, Table B-1).
     */
    env->svm_tlbi_enabled = !(env->features[FEAT_SVM] & CPUID_SVM_TLBICTL) ||
                            (nested_ctl & SVM_NPT_TLBI);

    /* enable intercepts */
    env->hflags |= HF_GUEST_MASK;
    if (svm_pause_threshold(env)) {
        env->hflags |= HF_PAUSE_COUNT_MASK;
    }

    env->tsc_offset = c->tsc_offset;

    if (!(clean & SVM_CLEAN_CRX)) {
        c->cr0 = svm_ldq(env, env->vm_vmcb +
                              offsetof(struct vmcb, save.cr0));
        c->cr3 = svm_ldq(env, env->vm_vmcb +
                              offsetof(struct vmcb, save.cr3));
        c->cr4 = svm_ldq(env, env->vm_vmcb +
                              offsetof(struct vmcb, save.cr4));
        c->efer = svm_ldq(env, env->vm_vmcb +
                               offsetof(struct vmcb, save.efer));
    }
    new_cr0 = c->cr0;
    if (new_cr0 & SVM_CR0_RESERVED_MASK) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    if ((new_cr0 & CR0_NW_MASK) && !(new_cr0 & CR0_CD_MASK)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    new_cr3 = c->cr3;
    if ((env->efer & MSR_EFER_LMA) &&
            (new_cr3 & ((~0ULL) << cpu->phys_bits))) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    new_cr4 = c->cr4;
    if (new_cr4 & cr4_reserved_bits(env)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    /* clear exit_info_2 so we behave like the real hardware */
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, control.exit_info_2), 0);

    env->svm_loading_crs = true;
    cpu_x86_update_cr0(env, new_cr0);
    cpu_x86_update_cr4(env, new_cr4);
    cpu_x86_update_cr3(env, new_cr3);
    env->svm_loading_crs = false;
    if (!(clean & SVM_CLEAN_CR2)) {
        c->cr2 = svm_ldq(env, env->vm_vmcb +
                              offsetof(struct vmcb, save.cr2));
    }
    env->cr[2] = c->cr2;
    if (!(clean & SVM_CLEAN_TPR)) {
        c->int_ctl = svm_ldl(env, env->vm_vmcb +
                                  offsetof(struct vmcb, control.int_ctl));
        c->int_vector = svm_ldl(env, env->vm_vmcb +
                                     offsetof(struct vmcb, control.int_vector));
    }
    env->int_ctl = c->int_ctl;
    env->svm_int_vector = c->int_vector;
    /*
     * Virtual NMIs need the NMI intercept (AMD64 Architecture Programmer's
     * Manual Volume 2, 24593 rev. 3.45, 15.21.10).
     */
    if (svm_vnmi_enabled(env) && !cpu_svm_has_intercept(env, SVM_EXIT_NMI)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    svm_vmrun_avic(env, c, clean, GETPC());
    env->hflags2 &= ~(HF2_HIF_MASK | HF2_VINTR_MASK);
    if (env->int_ctl & V_INTR_MASKING_MASK) {
        env->hflags2 |= HF2_VINTR_MASK;
        if (env->eflags & IF_MASK) {
            env->hflags2 |= HF2_HIF_MASK;
        }
    }

    cpu_load_efer(env, c->efer);
    env->eflags = 0;
    cpu_load_eflags(env, svm_ldq(env,
                                  env->vm_vmcb + offsetof(struct vmcb,
                                                          save.rflags)),
                    ~(CC_O | CC_S | CC_Z | CC_A | CC_P | CC_C | DF_MASK));

    for (int i = 0; i < ARRAY_SIZE(svm_cached_segs); i++) {
        SegmentCache *sc = &c->segs[i];

        if (!(clean & SVM_CLEAN_SEG)) {
            svm_load_seg(env, MMU_PHYS_IDX,
                         env->vm_vmcb + svm_cached_segs[i].offset, sc);
        }
        cpu_x86_load_seg_cache(env, svm_cached_segs[i].reg, sc->selector,
                               sc->base, sc->limit, sc->flags);
    }
    if (!(clean & SVM_CLEAN_DT)) {
        svm_load_seg(env, MMU_PHYS_IDX,
                     env->vm_vmcb + offsetof(struct vmcb, save.idtr), &c->idt);
        svm_load_seg(env, MMU_PHYS_IDX,
                     env->vm_vmcb + offsetof(struct vmcb, save.gdtr), &c->gdt);
    }
    env->idt = c->idt;
    env->gdt = c->gdt;

    env->eip = svm_ldq(env,
                        env->vm_vmcb + offsetof(struct vmcb, save.rip));

    env->regs[R_ESP] = svm_ldq(env,
                                env->vm_vmcb + offsetof(struct vmcb, save.rsp));
    env->regs[R_EAX] = svm_ldq(env,
                                env->vm_vmcb + offsetof(struct vmcb, save.rax));
    if (x86_has_shstk(env) && !svm_load_cet(env, env->vm_vmcb)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    if ((env->cr[4] & CR4_CET_MASK) &&
        (!(env->cr[0] & CR0_WP_MASK) ||
         ((env->eflags & VM_MASK) && (env->u_cet & CET_SH_STK_EN)))) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    if (env->svm_fred_virt && !svm_load_fred(env, env->vm_vmcb)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    if ((env->cr[4] & CR4_FRED_MASK) &&
        (!svm_fred_ring_valid(env, svm_ldub(env, env->vm_vmcb +
                                                 offsetof(struct vmcb,
                                                          save.cpl))) ||
         !svm_fred_ring_valid(env, (env->segs[R_SS].flags >> DESC_DPL_SHIFT) &
                                   3))) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }

    if (!(clean & SVM_CLEAN_DRX)) {
        c->dr7 = svm_ldq(env, env->vm_vmcb +
                              offsetof(struct vmcb, save.dr7));
        c->dr6 = svm_ldq(env, env->vm_vmcb +
                              offsetof(struct vmcb, save.dr6));
    }
    new_dr7 = c->dr7;
    new_dr6 = c->dr6;

#ifdef TARGET_X86_64
    if (new_dr7 & DR_RESERVED_MASK) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    if (new_dr6 & DR_RESERVED_MASK) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
#endif

    cpu_x86_update_dr7(env, new_dr7);
    env->dr[6] = new_dr6;

    if (is_efer_invalid_state(env)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }
    /*
     * A guest with PAE paging gets, without nested paging, the PDPEs at its
     * CR3 for the PDPTE registers, where reserved bits make VMRUN fail (AMD64
     * Architecture Programmer's Manual Volume 2, 24593 rev. 3.45, 15.5.1).
     */
    if (!(env->hflags2 & HF2_NPT_MASK) &&
        x86_pae_paging(env->cr[0], env->cr[4], env->efer) &&
        !x86_load_pdptes(env)) {
        cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
    }

    if ((env->features[FEAT_SVM] & CPUID_SVM_LBRV) &&
        (svm_ldq(env, env->vm_vmcb + offsetof(struct vmcb,
                                                  control.lbr_ctl)) &
         LBR_CTL_ENABLE_MASK)) {
        svm_store_lbr(env, env->vm_hsave);
        if ((clean & SVM_CLEAN_LBR) && c->lbr_virt) {
            /* Watching for bus locks started when DebugCtl was loaded. */
            env->debugctl = c->dbgctl;
            env->lbr_from = c->br_from;
            env->lbr_to = c->br_to;
            env->lbr_int_from = c->last_excp_from;
            env->lbr_int_to = c->last_excp_to;
        } else {
            svm_load_lbr(env, env->vm_vmcb);
            svm_cache_lbr(env, c);
        }
        env->svm_lbr_virt = true;
    }
    c->lbr_virt = env->svm_lbr_virt;

    /*
     * PMC virtualization: the guest's PMC registers from the VMCB, the
     * host's to the host save area; under guest PMC event filtering, the
     * guest's enabled counters must count allowed events, else
     * VMEXIT_INVALID_PMC (AMD64 Architecture Programmer's Manual Volume 2,
     * 24593 rev. 3.46, 15.39 and 15.39.1).
     */
    if ((env->features[FEAT_SVM] & CPUID_SVM_PMCVIRT) &&
        x86_pmu_enabled(env) &&
        (svm_ldq(env, env->vm_vmcb + offsetof(struct vmcb,
                                                  control.lbr_ctl)) &
         PMC_VIRT_ENABLE_MASK)) {
        uint64_t virt_ext = svm_ldq(env, env->vm_vmcb +
                                         offsetof(struct vmcb,
                                                  control.lbr_ctl));
        uint64_t guest[15], host[15];

        svm_pmc_read(env, env->vm_vmcb, guest);
        env->svm_pmc_filter =
            (env->features[FEAT_8000_000A_ECX] &
             CPUID_SVM_ECX_GUEST_PMC_FILTER) &&
            (virt_ext & PMC_FILTER_ENABLE_MASK);
        if (env->svm_pmc_filter) {
            for (int i = 0; i < 6; i++) {
                env->svm_pmc_allowed[i] =
                    svm_ldq(env, env->vm_vmcb +
                                 offsetof(struct vmcb,
                                          control.allowed_perf_ctl[i]));
            }
            env->svm_pmc_allowed_mask =
                svm_ldq(env, env->vm_vmcb +
                             offsetof(struct vmcb,
                                      control.allowed_perf_ctl_mask));
            if (!x86_pmu_amd_allowed(env, guest)) {
                env->svm_pmc_filter = false;
                cpu_vmexit(env, SVM_EXIT_INVALID_PMC, 0, GETPC());
            }
        }
        x86_pmu_amd_get(env, host);
        svm_pmc_write(env, env->vm_hsave, host);
        x86_pmu_amd_set(env, guest);
        env->svm_pmc_virt = true;
    }

    /* The guest state just loaded is what the processor now caches. */
    c->vmcb = env->vm_vmcb;
    c->valid = true;

    svm_vmrun_tlb(env, asid);

    svm_set_gif(env);

    /* AVIC looks at the backing page upon entry into the guest. */
    if (env->svm_avic) {
        svm_avic_request(env);
    } else if (ctl_has_irq(env)) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VIRQ);
    }
    if (svm_vnmi_enabled(env) && (env->int_ctl & V_NMI_PENDING_MASK)) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VNMI);
    }

    if (virtual_gif_set(env)) {
        env->hflags2 |= HF2_VGIF_MASK;
    }

    /* maybe we need to inject an event */
    event_inj = svm_ldl(env, env->vm_vmcb + offsetof(struct vmcb,
                                                 control.event_inj));
    if (event_inj & SVM_EVTINJ_VALID) {
        uint8_t vector = event_inj & SVM_EVTINJ_VEC_MASK;
        uint32_t type = event_inj & SVM_EVTINJ_TYPE_MASK;
        bool fred = env->cr[4] & CR4_FRED_MASK;
        uint16_t valid_err = event_inj & SVM_EVTINJ_VALID_ERR;
        uint32_t event_inj_err = svm_ldl(env, env->vm_vmcb +
                                          offsetof(struct vmcb,
                                                   control.event_inj_err));

        /*
         * With NRIPS, software interrupts and the traps of INT3 and INTO
         * return to the next RIP the VMCB gives (AMD64 Architecture
         * Programmer's Manual Volume 2, 24593 rev. 3.45, 15.20); without
         * it, to the guest's RIP.
         */
        target_ulong next_eip = env->eip;

        if (env->features[FEAT_SVM] & CPUID_SVM_NRIPSAVE) {
            next_eip = svm_ldq(env, env->vm_vmcb +
                                    offsetof(struct vmcb, control.next_rip));
        }
        env->svm_event_injected = true;
        env->svm_event_data = 0;
        /*
         * For a FRED guest, INT1 and SYSCALL have vector 1, and only
         * exceptions error codes and the nested-exception bit; the event
         * data comes from EVENTINJDATA, INT3 and INTO save the type of
         * software exceptions, and other exceptions the guest's interrupt
         * shadow, as STI's (AMD64 FRED Virtualization 69191 rev. 1.10).
         */
        if (fred) {
            if (((type == SVM_EVTINJ_TYPE_INT1 ||
                  type == SVM_EVTINJ_TYPE_SYSCALL) && vector != 1) ||
                ((event_inj & (SVM_EVTINJ_VALID_ERR | SVM_EVTINJ_NESTED)) &&
                 type != SVM_EVTINJ_TYPE_EXEPT)) {
                cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
            }
            env->svm_event_data =
                svm_ldq(env, env->vm_vmcb +
                             offsetof(struct vmcb, control.event_inj_data));
            env->vmx.fred_inject = true;
            env->vmx.fred_inject_data = env->svm_event_data;
            env->vmx.fred_inject_sti = type == SVM_EVTINJ_TYPE_EXEPT &&
                                       vector != EXCP03_INT3 &&
                                       vector != EXCP04_INTO &&
                                       (env->hflags & HF_INHIBIT_IRQ_MASK);
            env->fred_nested = event_inj & SVM_EVTINJ_NESTED;
        }

        qemu_log_mask(CPU_LOG_TB_IN_ASM, "Injecting(%#hx): ", valid_err);
        /* FIXME: need to implement valid_err */
        switch (type) {
        case SVM_EVTINJ_TYPE_INTR:
            cs->exception_index = vector;
            env->error_code = event_inj_err;
            env->exception_is_int = 0;
            env->exception_next_eip = -1;
            qemu_log_mask(CPU_LOG_TB_IN_ASM, "INTR");
            /* XXX: is it always correct? */
            do_interrupt_x86_hardirq(env, vector, 1);
            /*
             * Delivered: an exception index left set would be delivered
             * again, as an exception, at the vCPU's next kick.
             */
            cs->exception_index = -1;
            break;
        case SVM_EVTINJ_TYPE_NMI:
            /* An injected NMI blocks virtual ones, as a virtual NMI does. */
            if (svm_vnmi_enabled(env)) {
                env->int_ctl |= V_NMI_BLOCKING_MASK;
            }
            cs->exception_index = EXCP02_NMI;
            env->error_code = event_inj_err;
            env->exception_is_int = 0;
            env->exception_next_eip = env->eip;
            env->vmx.soft_exception = X86_EVENT_NMI;
            qemu_log_mask(CPU_LOG_TB_IN_ASM, "NMI");
            cpu_loop_exit(cs);
            break;
        case SVM_EVTINJ_TYPE_EXEPT:
            if (vector == EXCP02_NMI || vector >= 31)  {
                cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
            }
            cs->exception_index = vector;
            env->error_code = event_inj_err;
            /*
             * Vectors 3 and 4 are the traps of INT3 and INTO, with their
             * privilege checks.
             */
            if (vector == EXCP03_INT3 || vector == EXCP04_INTO) {
                env->exception_is_int = 1;
                env->exception_next_eip = next_eip;
                env->vmx.soft_exception = X86_EVENT_SW_EXCEPTION;
            } else {
                env->exception_is_int = 0;
                env->exception_next_eip = -1;
            }
            /*
             * Injected events are delivered as events that occur in the
             * guest (AMD64 Architecture Programmer's Manual Volume 2, 24593
             * rev. 3.46, 15.20): an exception in the delivery of an injected
             * one makes a double fault as it would of a raised one.
             */
            x86_exception_in_delivery(env, vector);
            qemu_log_mask(CPU_LOG_TB_IN_ASM, "EXEPT");
            cpu_loop_exit(cs);
            break;
        case SVM_EVTINJ_TYPE_SOFT:
            cs->exception_index = vector;
            env->error_code = event_inj_err;
            env->exception_is_int = 1;
            env->exception_next_eip = next_eip;
            qemu_log_mask(CPU_LOG_TB_IN_ASM, "SOFT");
            cpu_loop_exit(cs);
            break;
        case SVM_EVTINJ_TYPE_INT1:
        case SVM_EVTINJ_TYPE_SYSCALL:
            if (!fred) {
                cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
            }
            cs->exception_index = vector;
            env->error_code = 0;
            env->exception_is_int = 1;
            env->exception_next_eip = next_eip;
            env->vmx.soft_exception = type == SVM_EVTINJ_TYPE_INT1 ?
                                      X86_EVENT_PRIV_SW_EXCEPTION :
                                      X86_EVENT_OTHER;
            qemu_log_mask(CPU_LOG_TB_IN_ASM, "FRED");
            cpu_loop_exit(cs);
            break;
        default:
            cpu_vmexit(env, SVM_EXIT_ERR, 0, GETPC());
            break;
        }
        qemu_log_mask(CPU_LOG_TB_IN_ASM, " %#x %#x\n", cs->exception_index,
                      env->error_code);
    }
}

void HELPER(vmmcall)(CPUX86State *env)
{
    cpu_svm_check_intercept_param(env, SVM_EXIT_VMMCALL, 0, GETPC());
    raise_exception_ra(env, EXCP06_ILLOP, GETPC());
}

void HELPER(vmload)(CPUX86State *env, int aflag)
{
    int mmu_idx = MMU_PHYS_IDX;
    target_ulong addr;

    if (aflag == 2) {
        addr = env->regs[R_EAX];
    } else {
        addr = (uint32_t)env->regs[R_EAX];
    }

    /* Exceptions are checked before the intercept.  */
    if (addr & (0xfff | ((~0ULL) << env_archcpu(env)->phys_bits))) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, GETPC());
    }

    cpu_svm_check_intercept_param(env, SVM_EXIT_VMLOAD, 0, GETPC());

    if (virtual_vm_load_save_enabled(env, SVM_EXIT_VMLOAD, GETPC())) {
        mmu_idx = mmu_index_nested(x86_guest_set(env), false);
    }

    svm_load_seg_cache(env, mmu_idx,
                       addr + offsetof(struct vmcb, save.fs), R_FS);
    svm_load_seg_cache(env, mmu_idx,
                       addr + offsetof(struct vmcb, save.gs), R_GS);
    svm_load_seg(env, mmu_idx,
                 addr + offsetof(struct vmcb, save.tr), &env->tr);
    svm_load_seg(env, mmu_idx,
                 addr + offsetof(struct vmcb, save.ldtr), &env->ldt);

#ifdef TARGET_X86_64
    env->kernelgsbase =
        cpu_ldq_le_mmuidx_ra(env,
                             addr + offsetof(struct vmcb, save.kernel_gs_base),
                             mmu_idx, 0);
    env->lstar =
        cpu_ldq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.lstar),
                             mmu_idx, 0);
    env->cstar =
        cpu_ldq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.cstar),
                             mmu_idx, 0);
    env->fmask =
        cpu_ldq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.sfmask),
                             mmu_idx, 0);
    svm_canonicalization(env, &env->kernelgsbase);
#endif
    env->star =
        cpu_ldq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.star),
                             mmu_idx, 0);
    env->sysenter_cs =
        cpu_ldq_le_mmuidx_ra(env,
                             addr + offsetof(struct vmcb, save.sysenter_cs),
                             mmu_idx, 0);
    env->sysenter_esp =
        cpu_ldq_le_mmuidx_ra(env,
                             addr + offsetof(struct vmcb, save.sysenter_esp),
                             mmu_idx, 0);
    env->sysenter_eip =
        cpu_ldq_le_mmuidx_ra(env,
                             addr + offsetof(struct vmcb, save.sysenter_eip),
                             mmu_idx, 0);
}

void HELPER(vmsave)(CPUX86State *env, int aflag)
{
    int mmu_idx = MMU_PHYS_IDX;
    target_ulong addr;

    if (aflag == 2) {
        addr = env->regs[R_EAX];
    } else {
        addr = (uint32_t)env->regs[R_EAX];
    }

    /* Exceptions are checked before the intercept.  */
    if (addr & (0xfff | ((~0ULL) << env_archcpu(env)->phys_bits))) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, GETPC());
    }

    cpu_svm_check_intercept_param(env, SVM_EXIT_VMSAVE, 0, GETPC());

    if (virtual_vm_load_save_enabled(env, SVM_EXIT_VMSAVE, GETPC())) {
        mmu_idx = mmu_index_nested(x86_guest_set(env), false);
    }

    svm_save_seg(env, mmu_idx, addr + offsetof(struct vmcb, save.fs),
                 &env->segs[R_FS]);
    svm_save_seg(env, mmu_idx, addr + offsetof(struct vmcb, save.gs),
                 &env->segs[R_GS]);
    svm_save_seg(env, mmu_idx, addr + offsetof(struct vmcb, save.tr),
                 &env->tr);
    svm_save_seg(env, mmu_idx, addr + offsetof(struct vmcb, save.ldtr),
                 &env->ldt);

#ifdef TARGET_X86_64
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.kernel_gs_base),
                      env->kernelgsbase, mmu_idx, 0);
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.lstar),
                      env->lstar, mmu_idx, 0);
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.cstar),
                      env->cstar, mmu_idx, 0);
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.sfmask),
                      env->fmask, mmu_idx, 0);
#endif
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.star),
                      env->star, mmu_idx, 0);
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.sysenter_cs),
                      env->sysenter_cs, mmu_idx, 0);
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.sysenter_esp),
                      env->sysenter_esp, mmu_idx, 0);
    cpu_stq_le_mmuidx_ra(env, addr + offsetof(struct vmcb, save.sysenter_eip),
                      env->sysenter_eip, mmu_idx, 0);
}

/*
 * The SVM instructions' #UD without EFER.SVME, but for STGI and SKINIT
 * where the processor has SKINIT or SVM-Lock, comes before the #GP outside
 * CPL 0 of those that have one (AMD64 Architecture Programmer's Manual
 * Volume 3, 24594 rev. 3.39, VMRUN, VMLOAD, VMSAVE, CLGI, STGI, SKINIT,
 * INVLPGA, VMMCALL). Bit 0 of FLAGS asks for CPL 0, bit 1 lets SKINIT and
 * SVM-Lock do. EFER.SVME is always set in a SEV-ES guest (24593 rev. 3.46,
 * 3.1.7).
 */
void HELPER(svm_allowed)(CPUX86State *env, uint32_t flags)
{
    bool skinit = (flags & 2) &&
                  ((env->features[FEAT_8000_0001_ECX] & CPUID_EXT3_SKINIT) ||
                   (env->features[FEAT_SVM] & CPUID_SVM_SVMLOCK));

    if (!(env->efer & MSR_EFER_SVME) && !x86_coco_is_sev_es(env) && !skinit) {
        raise_exception_ra(env, EXCP06_ILLOP, GETPC());
    }
    if ((flags & 1) && (env->hflags & HF_CPL_MASK)) {
        raise_exception_ra(env, EXCP0D_GPF, GETPC());
    }
}

void HELPER(stgi)(CPUX86State *env)
{
    cpu_svm_check_intercept_param(env, SVM_EXIT_STGI, 0, GETPC());

    if (virtual_gif_enabled(env)) {
        env->int_ctl |= V_GIF_MASK;
        env->hflags2 |= HF2_VGIF_MASK;
    } else {
        svm_set_gif(env);
    }
}

void HELPER(clgi)(CPUX86State *env)
{
    cpu_svm_check_intercept_param(env, SVM_EXIT_CLGI, 0, GETPC());

    if (virtual_gif_enabled(env)) {
        env->int_ctl &= ~V_GIF_MASK;
        env->hflags2 &= ~HF2_VGIF_MASK;
    } else {
        env->hflags2 &= ~HF2_GIF_MASK;
    }
}

bool cpu_svm_has_intercept(CPUX86State *env, uint32_t type)
{
    if (env->vmx.nonroot) {
        return false;
    }
    switch (type) {
    case SVM_EXIT_READ_CR0 ... SVM_EXIT_READ_CR0 + 8:
        if (env->intercept_cr_read & (1 << (type - SVM_EXIT_READ_CR0))) {
            return true;
        }
        break;
    case SVM_EXIT_WRITE_CR0 ... SVM_EXIT_WRITE_CR0 + 8:
        if (env->intercept_cr_write & (1 << (type - SVM_EXIT_WRITE_CR0))) {
            return true;
        }
        break;
    case SVM_EXIT_READ_DR0 ... SVM_EXIT_READ_DR0 + 7:
        if (env->intercept_dr_read & (1 << (type - SVM_EXIT_READ_DR0))) {
            return true;
        }
        break;
    case SVM_EXIT_WRITE_DR0 ... SVM_EXIT_WRITE_DR0 + 7:
        if (env->intercept_dr_write & (1 << (type - SVM_EXIT_WRITE_DR0))) {
            return true;
        }
        break;
    case SVM_EXIT_EXCP_BASE ... SVM_EXIT_EXCP_BASE + 31:
        if (env->intercept_exceptions & (1 << (type - SVM_EXIT_EXCP_BASE))) {
            return true;
        }
        break;
    case SVM_EXIT_INVLPGB ... SVM_EXIT_IDLE_HLT:
        if (env->intercept_vec5 & (1 << (type - SVM_EXIT_INVLPGB))) {
            return true;
        }
        break;
    default:
        if (env->intercept & (1ULL << (type - SVM_EXIT_INTR))) {
            return true;
        }
        break;
    }
    return false;
}

/*
 * Whether an intercepted PAUSE exits, by the PAUSE filter: VMRUN loads its
 * count, which each PAUSE lowers, exiting where it reaches zero; with a
 * threshold, a PAUSE more cycles than that after the last one reloads the
 * count first, and the exit comes where it falls below zero (AMD64
 * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.14.4).
 * The cycles are the instructions that guest mode retires, one a cycle as
 * for the PMU (pmu.c), which its TBs count while HF_PAUSE_COUNT is set.
 */
static bool svm_pause_exits(CPUX86State *env)
{
    if (!(env->features[FEAT_SVM] & CPUID_SVM_PAUSEFILTER)) {
        return true;
    }
    if (!svm_pause_threshold(env)) {
        return --env->svm_pause_count <= 0;
    }
    if (env->svm_pause_cycles - env->svm_last_pause >
        env->svm_pause_filter_thresh) {
        env->svm_pause_count = env->svm_pause_filter_count;
    }
    env->svm_last_pause = env->svm_pause_cycles;
    return --env->svm_pause_count < 0;
}

void cpu_svm_check_intercept_param(CPUX86State *env, uint32_t type,
                                   uint64_t param, uintptr_t retaddr)
{
    if (unlikely(env->coco.type >= X86_COCO_SEV_ES)) {
        x86_coco_check_intercept(env, type, param, retaddr);
        return;
    }
    if (likely(!(env->hflags & HF_GUEST_MASK))) {
        return;
    }
    if (env->vmx.nonroot) {
        x86_vmx_check_intercept(env, type, param, retaddr);
        return;
    }

    if (!cpu_svm_has_intercept(env, type)) {
        return;
    }

    if (type == SVM_EXIT_MSR) {
        uint64_t addr = env->svm_msrpm_base;
        uint32_t t0, t1;

        switch ((uint32_t)env->regs[R_ECX]) {
        case 0 ... 0x1fff:
            t0 = (env->regs[R_ECX] * 2) % 8;
            t1 = (env->regs[R_ECX] * 2) / 8;
            break;
        case 0xc0000000 ... 0xc0001fff:
            t0 = (8192 + env->regs[R_ECX] - 0xc0000000) * 2;
            t1 = (t0 / 8);
            t0 %= 8;
            break;
        case 0xc0010000 ... 0xc0011fff:
            t0 = (16384 + env->regs[R_ECX] - 0xc0010000) * 2;
            t1 = (t0 / 8);
            t0 %= 8;
            break;
        default:
            cpu_vmexit(env, type, param, retaddr);
            t0 = 0;
            t1 = 0;
            break;
        }
        if (svm_ldub(env, addr + t1) & ((1 << param) << t0)) {
            cpu_vmexit(env, type, param, retaddr);
        }
        return;
    }

    if (type == SVM_EXIT_PAUSE && !svm_pause_exits(env)) {
        return;
    }

    /*
     * An intercepted #DB of a FRED guest gives its event data in EXITINFO2
     * (AMD64 FRED Virtualization 69191 rev. 1.10).
     */
    if (type == SVM_EXIT_EXCP_BASE + EXCP01_DB &&
        (env->cr[4] & CR4_FRED_MASK)) {
        svm_stq(env, env->vm_vmcb +
                     offsetof(struct vmcb, control.exit_info_2),
                     env->db_event);
    }
    cpu_vmexit(env, type, param, retaddr);
}

/*
 * With decode assists, info is EXITINFO1 of the instruction's intercept: for
 * MOV to or from a CR, the GPR number and bit 63, for MOV to or from a DR the
 * GPR number, and for INVLPG the linear address (AMD64 Architecture
 * Programmer's Manual Volume 2, 24593 rev. 3.45, 15.8). write_crN takes it
 * for the selective CR0 write intercept.
 */
void HELPER(svm_check_intercept)(CPUX86State *env, uint32_t type,
                                 uint64_t info)
{
    if (!(env->features[FEAT_SVM] & CPUID_SVM_DECODEASSIST) &&
        !env->vmx.nonroot) {
        info = 0;
    }
    env->svm_decode_info = info;
    cpu_svm_check_intercept_param(env, type, info, GETPC());
}

/*
 * The intercept of a descriptor-table instruction of TYPE: VMX's
 * descriptor-table exits report INFO and EII, the instruction information
 * and the extended one, and DISP, the displacement.
 */
void HELPER(desc_intercept)(CPUX86State *env, uint32_t type, uint32_t info,
                            uint64_t eii, target_ulong disp)
{
    if (env->vmx.nonroot) {
        x86_vmx_desc_exit(env, type, info, eii, disp, GETPC());
    } else {
        cpu_svm_check_intercept_param(env, type, 0, GETPC());
    }
}

/*
 * MOV to a CR and MOV DR take SVM's intercept after their other exception
 * checks (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.45,
 * Table 15-7), through x86_svm_late_intercept(), but VMX's MOV-DR exit
 * before those and the privilege check (Intel SDM 325462-093 Vol. 3C,
 * 28.1.3). The decode-assist information waits for either.
 */
void HELPER(mov_crdr_intercept)(CPUX86State *env, uint32_t type,
                                uint64_t info)
{
    if (!(env->features[FEAT_SVM] & CPUID_SVM_DECODEASSIST) &&
        !env->vmx.nonroot) {
        info = 0;
    }
    env->svm_decode_info = info;
    if (env->vmx.nonroot && type >= SVM_EXIT_READ_DR0) {
        cpu_svm_check_intercept_param(env, type, info, GETPC());
    }
}

void x86_svm_late_intercept(CPUX86State *env, uint32_t type, uintptr_t ra)
{
    if (!env->vmx.nonroot) {
        cpu_svm_check_intercept_param(env, type, env->svm_decode_info, ra);
    }
}

/*
 * #VMEXIT(SMI) for an SMI that the guest intercepts: EXITINFO1 gives an
 * external source, as the machine's SMIs all are, and for an SMI that came
 * right after an I/O instruction the instruction in its upper half, with
 * the effective segment as the IOIO intercept gives it, and EXITINFO2 the
 * instruction's RIP (AMD64 Architecture Programmer's Manual Volume 2,
 * 24593 rev. 3.46, 15.13.3 and Figure 15-3).
 */
void cpu_svm_check_smi_intercept(CPUX86State *env)
{
    const struct X86IOSMI *io = &env->io_smi;
    uint64_t info1 = 1;

    if (!(env->hflags & HF_GUEST_MASK) ||
        !cpu_svm_has_intercept(env, SVM_EXIT_SMI)) {
        return;
    }
    if (io->valid) {
        info1 |= (uint64_t)((io->info & IO_SMI_DWORD) | IO_SMI_VALID |
                            io->port << 16) << 32;
        if ((io->info & IO_SMI_STR) &&
            (env->features[FEAT_SVM] & CPUID_SVM_DECODEASSIST)) {
            info1 |= (io->info >> IO_SMI_SEG_SHIFT & 7) << SVM_IOIO_SEG_SHIFT;
        }
    }
    x86_stq_phys(env_cpu(env),
                 env->vm_vmcb + offsetof(struct vmcb, control.exit_info_2),
                 io->valid ? io->rip : 0);
    cpu_vmexit(env, SVM_EXIT_SMI, info1, 0);
}

void HELPER(svm_check_io)(CPUX86State *env, uint32_t port, uint32_t param,
                         uint32_t next_eip_addend)
{
    if (env->vmx.nonroot) {
        x86_vmx_check_io(env, port, param, GETPC());
        return;
    }
    if (env->coco.type >= X86_COCO_SEV_ES) {
        x86_coco_check_intercept(env, SVM_EXIT_IOIO, param | port << 16,
                                 GETPC());
        return;
    }
    if (env->coco.type == X86_COCO_SEV) {
        /*
         * KVM cannot read a SEV guest's instructions, which it would need to
         * for INS and OUTS (svm_check_emulate_instruction() in Linux 7.3).
         */
        if (param & SVM_IOIO_STR_MASK) {
            qemu_log_mask(LOG_GUEST_ERROR, "SEV: the hypervisor cannot "
                          "emulate string I/O with port 0x%x\n", port);
            raise_exception_ra(env, EXCP06_ILLOP, GETPC());
        }
        return;
    }
    param &= ~SVM_IOIO_IMM_MASK;
    if (!(env->features[FEAT_SVM] & CPUID_SVM_DECODEASSIST)) {
        param &= ~(7 << SVM_IOIO_SEG_SHIFT);
    }
    if (env->intercept & (1ULL << (SVM_EXIT_IOIO - SVM_EXIT_INTR))) {
        uint64_t addr = env->svm_iopm_base;
        uint16_t mask = (1 << ((param >> 4) & 7)) - 1;

        if (svm_lduw(env, addr + port / 8) & (mask << (port & 7))) {
            /* next env->eip */
            svm_stq(env,
                     env->vm_vmcb + offsetof(struct vmcb, control.exit_info_2),
                     env->eip + next_eip_addend);
            cpu_vmexit(env, SVM_EXIT_IOIO, param | (port << 16), GETPC());
        }
    }
}

/*
 * The intercepts that save the next sequential RIP: those of instructions,
 * MSR and IOIO accesses, and the exceptions INT3, INTO, and BOUND raise
 * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.45, 15.7.1).
 */
static bool svm_exit_saves_next_rip(uint64_t exit_code)
{
    switch (exit_code) {
    case SVM_EXIT_READ_CR0 ... SVM_EXIT_WRITE_DR0 + 15:
    case SVM_EXIT_EXCP_BASE + EXCP03_INT3:
    case SVM_EXIT_EXCP_BASE + EXCP04_INTO:
    case SVM_EXIT_EXCP_BASE + EXCP05_BOUND:
    case SVM_EXIT_CR0_SEL_WRITE ... SVM_EXIT_MSR:
    case SVM_EXIT_VMRUN ... SVM_EXIT_RDPRU:
    case SVM_EXIT_INVLPGB ... SVM_EXIT_TLBSYNC:
    case SVM_EXIT_IDLE_HLT:
        return true;
    default:
        return false;
    }
}

/*
 * The RIP a trap after the current instruction would push. EIP advances
 * from one instruction boundary to the next in a 16-bit code segment too
 * (Intel SDM 325462-093 Vol. 1, 3.5), only control transfers of 16-bit
 * operand size clearing its upper half (Vol. 2A, JMP), and outside 64-bit
 * mode it is 32 bits wide.
 */
target_ulong svm_next_rip(CPUX86State *env)
{
    target_ulong next = env->eip + env->svm_insn_len;

    if (env->hflags & HF_CS64_MASK) {
        return next;
    }
    return (uint32_t)next;
}

void cpu_vmexit(CPUX86State *env, uint64_t exit_code, uint64_t exit_info_1,
                uintptr_t retaddr)
{
    CPUState *cs = env_cpu(env);

    /*
     * A failed VMRUN returns to the host after VMRUN without having run the
     * guest, whose state in the VMCB stays as the host wrote it: restoring
     * the state of VMRUN's own TB would make the host's RIP the guest's.
     */
    if (exit_code != SVM_EXIT_ERR) {
        cpu_restore_state(cs, retaddr);
    }

    if (env->features[FEAT_SVM] & CPUID_SVM_NRIPSAVE) {
        svm_stq(env,
                     env->vm_vmcb + offsetof(struct vmcb, control.next_rip),
                     svm_exit_saves_next_rip(exit_code) ?
                     svm_next_rip(env) : 0);
    }

    /*
     * Decode assists: the instruction bytes of nested and intercepted page
     * faults; all other intercepts clear their count.
     */
    if (env->features[FEAT_SVM] & CPUID_SVM_DECODEASSIST) {
        bool page_fault = exit_code == SVM_EXIT_NPF ||
                          exit_code == SVM_EXIT_EXCP_BASE + EXCP0E_PAGE;
        uint8_t count = page_fault && env->svm_insn_bytes_valid ?
                        env->svm_insn_fetched : 0;

        svm_stb(env, env->vm_vmcb + offsetof(struct vmcb, control.insn_len),
                     count);
        for (int i = 0; i < count; i++) {
            svm_stb(env, env->vm_vmcb +
                         offsetof(struct vmcb, control.insn_bytes) + i,
                         env->svm_insn_bytes[i]);
        }
        env->svm_insn_bytes_valid = false;
    }

    qemu_log_mask(CPU_LOG_TB_IN_ASM, "vmexit(%08x, %016" PRIx64 ", %016"
                  PRIx64 ", " TARGET_FMT_lx ")!\n",
                  (uint32_t)exit_code, exit_info_1,
                  svm_ldq(env, env->vm_vmcb + offsetof(struct vmcb,
                                                   control.exit_info_2)),
                  env->eip);

    cs->exception_index = EXCP_VMEXIT;
    svm_stq(env, env->vm_vmcb + offsetof(struct vmcb, control.exit_code),
             exit_code);

    svm_stq(env, env->vm_vmcb + offsetof(struct vmcb,
                                             control.exit_info_1), exit_info_1);

    /* remove any pending exception */
    env->old_exception = -1;
    env->fred_nested = false;
    env->vmx.fred_inject = false;
    cpu_loop_exit(cs);
}

void do_vmexit(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    bool vmrun_failed = svm_ldq(env, env->vm_vmcb +
                                     offsetof(struct vmcb, control.exit_code))
                        == (uint64_t)SVM_EXIT_ERR;
    bool npt = env->hflags2 & HF2_NPT_MASK;

    /* MOV SS's held #DB stays with the side the switch leaves. */
    env->db_movss = 0;
    env->svm_event_injected = false;
    env->hflags2 &= ~HF2_NPT_MASK;
    if (vmrun_failed) {
        env->svm_cache.valid = false;
        env->hflags &= ~HF_INHIBIT_IRQ_MASK;
        goto load_host;
    }

    if (env->hflags & HF_INHIBIT_IRQ_MASK) {
        svm_stl(env,
                 env->vm_vmcb + offsetof(struct vmcb, control.int_state),
                 SVM_INTERRUPT_SHADOW_MASK);
        env->hflags &= ~HF_INHIBIT_IRQ_MASK;
    } else {
        svm_stl(env,
                 env->vm_vmcb + offsetof(struct vmcb, control.int_state), 0);
    }

    /* Save the VM state in the vmcb */
    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_vmcb + offsetof(struct vmcb, save.es),
                 &env->segs[R_ES]);
    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_vmcb + offsetof(struct vmcb, save.cs),
                 &env->segs[R_CS]);
    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_vmcb + offsetof(struct vmcb, save.ss),
                 &env->segs[R_SS]);
    svm_save_seg(env, MMU_PHYS_IDX,
                 env->vm_vmcb + offsetof(struct vmcb, save.ds),
                 &env->segs[R_DS]);

    svm_stq(env, env->vm_vmcb + offsetof(struct vmcb, save.gdtr.base),
             env->gdt.base);
    svm_stl(env, env->vm_vmcb + offsetof(struct vmcb, save.gdtr.limit),
             env->gdt.limit);

    svm_stq(env, env->vm_vmcb + offsetof(struct vmcb, save.idtr.base),
             env->idt.base);
    svm_stl(env, env->vm_vmcb + offsetof(struct vmcb, save.idtr.limit),
             env->idt.limit);

    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.efer), env->efer);
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.cr0), env->cr[0]);
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.cr2), env->cr[2]);
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.cr3), env->cr[3]);
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.cr4), env->cr[4]);
    /* With nested paging, G_PAT is part of the guest's paging state. */
    if (npt) {
        svm_stq(env, env->vm_vmcb + offsetof(struct vmcb, save.g_pat),
                     env->svm_gpat);
    }
    /* A #VMEXIT during a virtual NMI's delivery saves it unblocked. */
    if (svm_vnmi_enabled(env)) {
        uint32_t event_inj = svm_ldl(env, env->vm_vmcb +
                                          offsetof(struct vmcb,
                                                   control.event_inj));

        if ((event_inj & SVM_EVTINJ_VALID) &&
            (event_inj & SVM_EVTINJ_TYPE_MASK) == SVM_EVTINJ_TYPE_NMI) {
            env->int_ctl &= ~V_NMI_BLOCKING_MASK;
        }
    }
    svm_stl(env,
             env->vm_vmcb + offsetof(struct vmcb, control.int_ctl), env->int_ctl);
    /* #VMEXIT saves the guest's IA32_SPEC_CTRL, as V_SPEC_CTRL has it. */
    if (env->features[FEAT_SVM] & CPUID_SVM_V_SPEC_CTRL) {
        svm_stq(env, env->vm_vmcb + offsetof(struct vmcb, save.spec_ctrl),
                     env->spec_ctrl);
        env->spec_ctrl = env->svm_host_spec_ctrl;
    }
    /* #VMEXIT writes back the bus lock threshold count. */
    if (env->features[FEAT_SVM] & CPUID_SVM_BUS_LOCK_THRESHOLD) {
        svm_stw(env, env->vm_vmcb +
                     offsetof(struct vmcb, control.bus_lock_counter),
                     env->svm_bus_lock_counter);
    }

    svm_stq(env, env->vm_vmcb + offsetof(struct vmcb, save.rflags),
             cpu_compute_eflags(env));
    svm_stq(env, env->vm_vmcb + offsetof(struct vmcb, save.rip),
             env->eip);
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.rsp), env->regs[R_ESP]);
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.rax), env->regs[R_EAX]);
    if (x86_has_shstk(env)) {
        svm_save_cet(env, env->vm_vmcb);
    }
    if (env->svm_fred_virt) {
        svm_save_fred(env, env->vm_vmcb);
    }
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.dr7), env->dr[7]);
    svm_stq(env,
             env->vm_vmcb + offsetof(struct vmcb, save.dr6), env->dr[6]);
    svm_stb(env, env->vm_vmcb + offsetof(struct vmcb, save.cpl),
             env->hflags & HF_CPL_MASK);
    if (env->svm_lbr_virt) {
        svm_store_lbr(env, env->vm_vmcb);
    }
    if (env->svm_pmc_virt) {
        uint64_t guest[15];

        x86_pmu_amd_get(env, guest);
        svm_pmc_write(env, env->vm_vmcb, guest);
    }

    /* The guest state just stored is what the processor now caches. */
    if (env->svm_cache.valid) {
        SVMStateCache *c = &env->svm_cache;

        if (env->svm_lbr_virt) {
            svm_cache_lbr(env, c);
        }
        for (int i = 0; i < ARRAY_SIZE(svm_cached_segs); i++) {
            svm_cache_seg(env, &c->segs[i],
                          &env->segs[svm_cached_segs[i].reg]);
        }
        c->gdt.base = env->gdt.base;
        svm_canonicalization(env, &c->gdt.base);
        c->gdt.limit = env->gdt.limit;
        c->idt.base = env->idt.base;
        svm_canonicalization(env, &c->idt.base);
        c->idt.limit = env->idt.limit;
        c->efer = env->efer;
        c->cr0 = env->cr[0];
        c->cr2 = env->cr[2];
        c->cr3 = env->cr[3];
        c->cr4 = env->cr[4];
        c->int_ctl = env->int_ctl;
        c->dr7 = env->dr[7];
        c->dr6 = env->dr[6];
        if (npt) {
            c->g_pat = env->svm_gpat;
        }
    }

    /* The guest's last CR4 is what its translations were made under. */
    x86_guest_tlb_current(env)->cr4 = env->cr[4] & SVM_TLB_CR4_BITS;

load_host:
    /* Reload the host state from vm_hsave */
    env->hflags2 &= ~(HF2_HIF_MASK | HF2_VINTR_MASK);
    env->hflags &= ~(HF_GUEST_MASK | HF_TLB_SET_MASK | HF_PAUSE_COUNT_MASK);
    env->intercept = 0;
    env->intercept_vec5 = 0;
    env->intercept_exceptions = 0;

    /*
     * Clears the V_IRQ, V_NMI and V_INTR_MASKING bits inside the processor.
     */
    cpu_reset_interrupt(cs, CPU_INTERRUPT_VIRQ | CPU_INTERRUPT_VNMI);
    env->int_ctl = 0;

    /* Clears the TSC_OFFSET inside the processor. */
    env->tsc_offset = 0;

    /*
     * GAAT paging is only available in guest mode (AMD64 Architecture
     * Programmer's Manual Volume 2, 24593 rev. 3.46, 15.40.1): the host's
     * addresses translate from its CR3 again.
     */
    env->svm_gaat = false;

    if (env->svm_lbr_virt) {
        svm_load_lbr(env, env->vm_hsave);
        env->svm_lbr_virt = false;
    }
    if (env->svm_pmc_virt) {
        uint64_t host[15];

        svm_pmc_read(env, env->vm_hsave, host);
        env->svm_pmc_virt = false;
        env->svm_pmc_filter = false;
        x86_pmu_amd_set(env, host);
    }
    env->svm_avic = false;
    env->svm_x2avic = false;

    env->gdt.base  = svm_ldq(env, env->vm_hsave + offsetof(struct vmcb,
                                                       save.gdtr.base));
    env->gdt.limit = svm_ldl(env, env->vm_hsave + offsetof(struct vmcb,
                                                       save.gdtr.limit));

    env->idt.base  = svm_ldq(env, env->vm_hsave + offsetof(struct vmcb,
                                                       save.idtr.base));
    env->idt.limit = svm_ldl(env, env->vm_hsave + offsetof(struct vmcb,
                                                       save.idtr.limit));

    /*
     * #VMEXIT reloads the host's state, whatever the guest's (AMD64
     * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.6): the
     * guest's EFER.LME must not have the host's CR0 taken for MOV to CR0
     * enabling long mode, which, with the guest's CR4.PAE clear, would leave
     * the guest's CR0 in place. The host's EFER, loaded after, sets LMA.
     */
    env->efer &= ~(MSR_EFER_LME | MSR_EFER_LMA);
    env->svm_loading_crs = true;
    cpu_x86_update_cr0(env, svm_ldq(env,
                                     env->vm_hsave + offsetof(struct vmcb,
                                                              save.cr0)) |
                       CR0_PE_MASK);
    cpu_x86_update_cr4(env, svm_ldq(env,
                                     env->vm_hsave + offsetof(struct vmcb,
                                                              save.cr4)));

    /*
     * Resets the current ASID register to zero, the host's, whose
     * translations the guest's never displaced.
     */
    cpu_x86_update_cr3(env, svm_ldq(env,
                                     env->vm_hsave + offsetof(struct vmcb,
                                                              save.cr3)));
    env->svm_loading_crs = false;
    /* we need to set the efer after the crs so the hidden flags get
       set properly */
    cpu_load_efer(env, svm_ldq(env, env->vm_hsave + offsetof(struct vmcb,
                                                         save.efer)));
    /*
     * A host with PAE paging gets the PDPTE registers from the PDPEs at its
     * CR3, where illegal state shuts the processor down (AMD64 Architecture
     * Programmer's Manual Volume 2, 24593 rev. 3.45, 15.6).
     */
    if (x86_pae_paging(env->cr[0], env->cr[4], env->efer) &&
        !x86_load_pdptes(env)) {
        qemu_log_mask(LOG_GUEST_ERROR, "#VMEXIT: illegal host PDPEs\n");
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }

    /* Completion of the VMRUN instruction clears the host EFLAGS.RF bit.  */
    env->eflags = 0;
    cpu_load_eflags(env, svm_ldq(env,
                                  env->vm_hsave + offsetof(struct vmcb,
                                                           save.rflags)),
                    ~(CC_O | CC_S | CC_Z | CC_A | CC_P | CC_C | DF_MASK |
                      RF_MASK | VM_MASK));

    svm_load_seg_cache(env, MMU_PHYS_IDX,
                       env->vm_hsave + offsetof(struct vmcb, save.es), R_ES);
    svm_load_seg_cache(env, MMU_PHYS_IDX,
                       env->vm_hsave + offsetof(struct vmcb, save.cs), R_CS);
    svm_load_seg_cache(env, MMU_PHYS_IDX,
                       env->vm_hsave + offsetof(struct vmcb, save.ss), R_SS);
    svm_load_seg_cache(env, MMU_PHYS_IDX,
                       env->vm_hsave + offsetof(struct vmcb, save.ds), R_DS);

    env->eip = svm_ldq(env,
                        env->vm_hsave + offsetof(struct vmcb, save.rip));
    env->regs[R_ESP] = svm_ldq(env, env->vm_hsave +
                                offsetof(struct vmcb, save.rsp));
    env->regs[R_EAX] = svm_ldq(env, env->vm_hsave +
                                offsetof(struct vmcb, save.rax));
    if (x86_has_shstk(env)) {
        svm_load_cet(env, env->vm_hsave);
    }
    /* Invalid host FRED MSRs shut the processor down (69191 rev. 1.10). */
    if (env->svm_fred_virt) {
        env->svm_fred_virt = false;
        if (!svm_load_fred(env, env->vm_hsave)) {
            qemu_log_mask(LOG_GUEST_ERROR, "#VMEXIT: illegal host FRED MSRs\n");
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        }
    }

    env->dr[6] = svm_ldq(env,
                          env->vm_hsave + offsetof(struct vmcb, save.dr6));

    /* Disables all breakpoints in the host DR7 register. */
    cpu_x86_update_dr7(env,
             svm_ldq(env,
                          env->vm_hsave + offsetof(struct vmcb, save.dr7)) & ~0xff);

    /* other setups */
    svm_stl(env,
             env->vm_vmcb + offsetof(struct vmcb, control.exit_int_info),
             svm_ldl(env, env->vm_vmcb + offsetof(struct vmcb,
                                              control.event_inj)));
    svm_stl(env,
             env->vm_vmcb + offsetof(struct vmcb, control.exit_int_info_err),
             svm_ldl(env, env->vm_vmcb + offsetof(struct vmcb,
                                              control.event_inj_err)));
    /* EXITINTDATA: the FRED event data of the event EXITINTINFO reports. */
    if (env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_FRED) {
        bool valid = svm_ldl(env, env->vm_vmcb +
                                  offsetof(struct vmcb, control.event_inj)) &
                     SVM_EVTINJ_VALID;

        svm_stq(env, env->vm_vmcb +
                     offsetof(struct vmcb, control.exit_int_data),
                     valid ? env->svm_event_data : 0);
    }
    svm_stl(env,
             env->vm_vmcb + offsetof(struct vmcb, control.event_inj), 0);

    env->hflags2 &= ~HF2_GIF_MASK;
    env->hflags2 &= ~HF2_VGIF_MASK;


    /* FIXME: Checks the reloaded host state for consistency. */

    /*
     * EFLAGS.TF causes a #DB trap after the VMRUN completes on the host
     * side (i.e., after the #VMEXIT from the guest). Since we're running
     * in the main loop, call do_interrupt_all directly.
     */
    if ((env->eflags & TF_MASK) != 0) {
        env->dr[6] |= DR6_BS;
        env->db_event = DR6_BS;
        do_interrupt_all(X86_CPU(cs), EXCP01_DB, 0, 0, env->eip, 0);
    }
}

/*
 * An SMI in SVM guest mode that the guest does not intercept: the
 * state-save area takes the guest's VMCB, virtual interrupt state, and
 * G_PAT, and the host's EFER and control registers, and the SMM handler
 * runs outside the guest's controls (AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.46, 15.22.3 and Table 10-1), which RSM restores.
 */
void x86_svm_smm_enter(CPUX86State *env, hwaddr sm_state)
{
    CPUState *cs = env_cpu(env);
    bool guest = (env->hflags & HF_GUEST_MASK) && !env->vmx.nonroot;

    x86_stq_phys(cs, sm_state + 0x7ed8, guest);
    if (!guest) {
        return;
    }
    x86_stq_phys(cs, sm_state + 0x7ee0, env->vm_vmcb);
    x86_stq_phys(cs, sm_state + 0x7ee8,
                 env->int_ctl | (uint64_t)env->svm_int_vector << 32);
    x86_stq_phys(cs, sm_state + 0x7f20,
                 env->hflags2 & HF2_NPT_MASK ? env->svm_gpat : 0);
    x86_stq_phys(cs, sm_state + 0x7f28,
                 x86_ldq_phys(cs, env->vm_hsave +
                              offsetof(struct vmcb, save.efer)));
    x86_stq_phys(cs, sm_state + 0x7f30,
                 x86_ldq_phys(cs, env->vm_hsave +
                              offsetof(struct vmcb, save.cr4)));
    x86_stq_phys(cs, sm_state + 0x7f38,
                 x86_ldq_phys(cs, env->vm_hsave +
                              offsetof(struct vmcb, save.cr3)));
    x86_stq_phys(cs, sm_state + 0x7f40,
                 x86_ldq_phys(cs, env->vm_hsave +
                              offsetof(struct vmcb, save.cr0)));

    env->svm_smm = (SVMSmmGuest) {
        .active = true,
        .hflags = env->hflags & HF_PAUSE_COUNT_MASK,
        .hflags2 = env->hflags2 & (HF2_NPT_MASK | HF2_HIF_MASK),
        .intercept = env->intercept,
        .intercept_vec5 = env->intercept_vec5,
        .intercept_cr_read = env->intercept_cr_read,
        .intercept_cr_write = env->intercept_cr_write,
        .intercept_dr_read = env->intercept_dr_read,
        .intercept_dr_write = env->intercept_dr_write,
        .intercept_exceptions = env->intercept_exceptions,
        .tsc_offset = env->tsc_offset,
        .nested_cr3 = env->nested_cr3,
        .nested_pg_mode = env->nested_pg_mode,
        .iopm_base = env->svm_iopm_base,
        .msrpm_base = env->svm_msrpm_base,
        .asid = x86_guest_tlb_current(env)->id,
        .bus_lock_counter = env->svm_bus_lock_counter,
        .pause_filter_count = env->svm_pause_filter_count,
        .pause_filter_thresh = env->svm_pause_filter_thresh,
        .pause_count = env->svm_pause_count,
        .last_pause = env->svm_last_pause,
        .tlbi_enabled = env->svm_tlbi_enabled,
        .lbr_virt = env->svm_lbr_virt,
        .fred_virt = env->svm_fred_virt,
        .avic = env->svm_avic,
        .x2avic = env->svm_x2avic,
        .avic_bar = env->svm_avic_bar,
        .avic_backing = env->svm_avic_backing,
        .avic_logical = env->svm_avic_logical,
        .avic_physical = env->svm_avic_physical,
        .avic_max_index = env->svm_avic_max_index,
    };

    env->hflags &= ~(HF_GUEST_MASK | HF_TLB_SET_MASK | HF_PAUSE_COUNT_MASK);
    env->hflags2 &= ~(HF2_NPT_MASK | HF2_VINTR_MASK | HF2_HIF_MASK |
                      HF2_VGIF_MASK);
    env->intercept = 0;
    env->intercept_vec5 = 0;
    env->intercept_cr_read = 0;
    env->intercept_cr_write = 0;
    env->intercept_dr_read = 0;
    env->intercept_dr_write = 0;
    env->intercept_exceptions = 0;
    env->tsc_offset = 0;
    env->nested_pg_mode = 0;
    env->svm_gaat = false;
    env->int_ctl = 0;
    env->svm_int_vector = 0;
    env->svm_lbr_virt = false;
    env->svm_fred_virt = false;
    env->svm_avic = false;
    env->svm_x2avic = false;
    cpu_reset_interrupt(cs, CPU_INTERRUPT_VIRQ | CPU_INTERRUPT_VNMI);
}

/*
 * The state-save area's fields of SVM guest mode, which RSM reads while
 * the processor is still in SMM: outside it, the addresses of SMRAM may
 * show other memory.
 */
void x86_svm_smm_read(CPUX86State *env, hwaddr sm_state, SVMSmmSaved *saved)
{
    CPUState *cs = env_cpu(env);

    saved->guest = x86_ldq_phys(cs, sm_state + 0x7ed8);
    saved->vmcb = x86_ldq_phys(cs, sm_state + 0x7ee0);
    saved->vintr = x86_ldq_phys(cs, sm_state + 0x7ee8);
    saved->gpat = x86_ldq_phys(cs, sm_state + 0x7f20);
    saved->host_efer = x86_ldq_phys(cs, sm_state + 0x7f28);
    saved->host_cr4 = x86_ldq_phys(cs, sm_state + 0x7f30);
    saved->host_cr3 = x86_ldq_phys(cs, sm_state + 0x7f38);
    saved->host_cr0 = x86_ldq_phys(cs, sm_state + 0x7f40);
}

/*
 * RSM to SVM guest mode where the state-save area says so: the controls
 * that the SMI set aside, with the VMCB, virtual interrupt state, and G_PAT
 * that the state-save area holds, and its host EFER and control registers
 * back where #VMEXIT takes them from. False where no SMI set guest mode
 * aside or G_PAT is invalid.
 */
bool x86_svm_smm_leave(CPUX86State *env, const SVMSmmSaved *saved)
{
    CPUState *cs = env_cpu(env);
    SVMSmmGuest *g = &env->svm_smm;
    bool active = g->active;
    X86GuestTLBTag tag;

    g->active = false;
    if (!(saved->guest & 1)) {
        return true;
    }
    if (!active ||
        ((g->hflags2 & HF2_NPT_MASK) && !x86_pat_valid(saved->gpat))) {
        return false;
    }
    env->vm_vmcb = saved->vmcb;
    env->int_ctl = saved->vintr;
    env->svm_int_vector = saved->vintr >> 32;
    if (g->hflags2 & HF2_NPT_MASK) {
        env->svm_gpat = saved->gpat;
    }
    svm_stq(env, env->vm_hsave + offsetof(struct vmcb, save.efer),
                 saved->host_efer);
    svm_stq(env, env->vm_hsave + offsetof(struct vmcb, save.cr4),
                 saved->host_cr4);
    svm_stq(env, env->vm_hsave + offsetof(struct vmcb, save.cr3),
                 saved->host_cr3);
    svm_stq(env, env->vm_hsave + offsetof(struct vmcb, save.cr0),
                 saved->host_cr0);

    env->intercept = g->intercept;
    env->intercept_vec5 = g->intercept_vec5;
    env->intercept_cr_read = g->intercept_cr_read;
    env->intercept_cr_write = g->intercept_cr_write;
    env->intercept_dr_read = g->intercept_dr_read;
    env->intercept_dr_write = g->intercept_dr_write;
    env->intercept_exceptions = g->intercept_exceptions;
    env->tsc_offset = g->tsc_offset;
    env->nested_cr3 = g->nested_cr3;
    env->nested_pg_mode = g->nested_pg_mode;
    env->svm_iopm_base = g->iopm_base;
    env->svm_msrpm_base = g->msrpm_base;
    env->svm_bus_lock_counter = g->bus_lock_counter;
    env->svm_pause_filter_count = g->pause_filter_count;
    env->svm_pause_filter_thresh = g->pause_filter_thresh;
    env->svm_pause_count = g->pause_count;
    env->svm_last_pause = g->last_pause;
    env->svm_tlbi_enabled = g->tlbi_enabled;
    env->svm_lbr_virt = g->lbr_virt;
    env->svm_fred_virt = g->fred_virt;
    env->svm_avic = g->avic;
    env->svm_x2avic = g->x2avic;
    env->svm_avic_bar = g->avic_bar;
    env->svm_avic_backing = g->avic_backing;
    env->svm_avic_logical = g->avic_logical;
    env->svm_avic_physical = g->avic_physical;
    env->svm_avic_max_index = g->avic_max_index;

    env->hflags |= HF_GUEST_MASK | g->hflags;
    env->hflags2 |= g->hflags2 & HF2_NPT_MASK;
    if (env->int_ctl & V_INTR_MASKING_MASK) {
        env->hflags2 |= HF2_VINTR_MASK | (g->hflags2 & HF2_HIF_MASK);
    }
    if (virtual_gif_set(env)) {
        env->hflags2 |= HF2_VGIF_MASK;
    }
    tag = svm_tlb_tag(env, g->asid);
    x86_guest_tlb_enter(env, &tag, false);
    if (env->svm_avic) {
        svm_avic_request(env);
    } else if (ctl_has_irq(env)) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VIRQ);
    }
    if (svm_vnmi_enabled(env) && (env->int_ctl & V_NMI_PENDING_MASK)) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VNMI);
    }
    if (env->intercept_vec5 & (1 << (SVM_EXIT_BUSLOCK - SVM_EXIT_INVLPGB))) {
        x86_bus_lock_watch(env);
    }
    return true;
}
