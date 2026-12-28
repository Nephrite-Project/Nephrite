/*
 *  i386 helpers (without register variable usage)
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
#include "qapi/error.h"
#include "qapi/qapi-events-run-state.h"
#include "cpu.h"
#include "exec/cputlb.h"
#include "exec/translation-block.h"
#include "exec/target_page.h"
#include "system/runstate.h"
#ifndef CONFIG_USER_ONLY
#include "system/hw_accel.h"
#include "system/memory.h"
#include "system/tcg.h"
#include "kvm/kvm_i386.h"
#endif
#include "qemu/log.h"
#ifdef CONFIG_TCG
#include "accel/tcg/cpu-loop.h"
#include "tcg/insn-start-words.h"
#endif

void cpu_sync_apx_hflag(CPUX86State *env)
{
    if ((env->cr[4] & CR4_OSXSAVE_MASK)
        && (env->xcr0 & XSTATE_APX_MASK) == XSTATE_APX_MASK) {
        env->hflags |= HF_APX_EN_MASK;
    } else{
        env->hflags &= ~HF_APX_EN_MASK;
    }
}

void cpu_sync_avx_hflag(CPUX86State *env)
{
    if ((env->cr[4] & CR4_OSXSAVE_MASK)
        && (env->xcr0 & (XSTATE_SSE_MASK | XSTATE_YMM_MASK))
            == (XSTATE_SSE_MASK | XSTATE_YMM_MASK)) {
        env->hflags |= HF_AVX_EN_MASK;
    } else{
        env->hflags &= ~HF_AVX_EN_MASK;
    }
}

void cpu_sync_bndcs_hflags(CPUX86State *env)
{
    uint32_t hflags = env->hflags;
    uint32_t hflags2 = env->hflags2;
    uint32_t bndcsr;

    if ((hflags & HF_CPL_MASK) == 3) {
        bndcsr = env->bndcs_regs.cfgu;
    } else {
        bndcsr = env->msr_bndcfgs;
    }

    if ((env->cr[4] & CR4_OSXSAVE_MASK)
        && (env->xcr0 & XSTATE_BNDCSR_MASK)
        && (bndcsr & BNDCFG_ENABLE)) {
        hflags |= HF_MPX_EN_MASK;
    } else {
        hflags &= ~HF_MPX_EN_MASK;
    }

    if (bndcsr & BNDCFG_BNDPRESERVE) {
        hflags2 |= HF2_MPX_PR_MASK;
    } else {
        hflags2 &= ~HF2_MPX_PR_MASK;
    }

    env->hflags = hflags;
    env->hflags2 = hflags2;
}

static void cpu_x86_version(CPUX86State *env, int *family, int *model)
{
    int cpuver = env->cpuid_version;

    if (family == NULL || model == NULL) {
        return;
    }

    *family = (cpuver >> 8) & 0x0f;
    *model = ((cpuver >> 12) & 0xf0) + ((cpuver >> 4) & 0x0f);
}

/* Broadcast MCA signal for processor version 06H_EH and above */
int cpu_x86_support_mca_broadcast(CPUX86State *env)
{
    int family = 0;
    int model = 0;

    if (IS_AMD_CPU(env)) {
        return 0;
    }

    cpu_x86_version(env, &family, &model);
    if ((family == 6 && model >= 14) || family > 6) {
        return 1;
    }

    return 0;
}

/***********************************************************/
/* x86 mmu */
/* XXX: add PGE support */

#ifndef CONFIG_USER_ONLY
void x86_cpu_set_a20(X86CPU *cpu, int a20_state)
{
    CPUX86State *env = &cpu->env;

    a20_state = (a20_state != 0);
    if (a20_state != ((env->a20_mask >> 20) & 1)) {
        CPUState *cs = CPU(cpu);

        qemu_log_mask(CPU_LOG_MMU, "A20 update: a20=%d\n", a20_state);
        /* if the cpu is currently executing code, we must unlink it and
           all the potentially executing TB */
        cpu_interrupt(cs, CPU_INTERRUPT_EXITTB);

        /* when a20 is changed, all the MMU mappings are invalid, so
           we must flush everything */
        tlb_flush(cs);
        env->a20_mask = ~(1 << 20) | (a20_state << 20);
    }
}
#endif

/*
 * A paging change drops the translations of the current ASID only, those
 * of SVM guest mode or the host's (AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.45, 15.16.1), and none while VMRUN or #VMEXIT
 * loads the control registers, which flushes nothing.
 */
static void x86_flush_paging(CPUX86State *env)
{
    if (!env->svm_loading_crs) {
        tlb_flush_by_mmuidx(env_cpu(env), x86_mmu_context_map(env));
    }
}

void cpu_x86_update_cr0(CPUX86State *env, uint32_t new_cr0)
{
    int pe_state;

    qemu_log_mask(CPU_LOG_MMU, "CR0 update: CR0=0x%08x\n", new_cr0);
    /*
     * PAE paging reloads the PDPTE registers where CR0.PG, CD, or NW change,
     * or CR4.PAE, PGE, PSE, or SMEP, and at every CR3 load (Intel SDM
     * 325462-093 Vol. 3A, 5.4.1): what loads them sets them again after the
     * update, else walks read the PDPTEs.
     */
    if ((new_cr0 ^ env->cr[0]) & (CR0_PG_MASK | CR0_CD_MASK | CR0_NW_MASK)) {
        env->pdptrs_valid = false;
    }
    if ((new_cr0 & (CR0_PG_MASK | CR0_WP_MASK | CR0_PE_MASK)) !=
        (env->cr[0] & (CR0_PG_MASK | CR0_WP_MASK | CR0_PE_MASK))) {
        x86_flush_paging(env);
    }

#ifdef TARGET_X86_64
    if (!(env->cr[0] & CR0_PG_MASK) && (new_cr0 & CR0_PG_MASK) &&
        (env->efer & MSR_EFER_LME)) {
        /* enter in long mode */
        /* XXX: generate an exception */
        if (!(env->cr[4] & CR4_PAE_MASK))
            return;
        env->efer |= MSR_EFER_LMA;
        env->hflags |= HF_LMA_MASK;
    } else if ((env->cr[0] & CR0_PG_MASK) && !(new_cr0 & CR0_PG_MASK) &&
               (env->efer & MSR_EFER_LMA)) {
        /* exit long mode */
        env->efer &= ~MSR_EFER_LMA;
        env->hflags &= ~(HF_LMA_MASK | HF_CS64_MASK);
        env->eip &= 0xffffffff;
    }
#endif
    env->cr[0] = new_cr0 | CR0_ET_MASK;

    /* update PE flag in hidden flags */
    pe_state = (env->cr[0] & CR0_PE_MASK);
    env->hflags = (env->hflags & ~HF_PE_MASK) | (pe_state << HF_PE_SHIFT);
    /* ensure that ADDSEG is always set in real mode */
    env->hflags |= ((pe_state ^ 1) << HF_ADDSEG_SHIFT);
    /* update FPU flags */
    env->hflags = (env->hflags & ~(HF_MP_MASK | HF_EM_MASK | HF_TS_MASK)) |
        ((new_cr0 << (HF_MP_SHIFT - 1)) & (HF_MP_MASK | HF_EM_MASK | HF_TS_MASK));
}

/*
 * LAM48 replaces bits 62:48 of a data address with bit 47, LAM57 bits
 * 62:57 with bit 56: CR3.LAM_U57, else CR3.LAM_U48, picks one for user
 * addresses, which clear bit 63, and CR4.LAM_SUP the one of the paging mode
 * for supervisor addresses (Intel SDM 325462-093 Vol. 3A, 4.4).
 */
void x86_update_lam(CPUX86State *env)
{
    env->lam_shift_user = 0;
    env->lam_shift_sup = 0;
    if (env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_LAM) {
        if (env->cr[3] & CR3_LAM_U57_MASK) {
            env->lam_shift_user = 64 - 57;
        } else if (env->cr[3] & CR3_LAM_U48_MASK) {
            env->lam_shift_user = 64 - 48;
        }
        if (env->cr[4] & CR4_LAM_SUP_MASK) {
            env->lam_shift_sup = env->cr[4] & CR4_LA57_MASK ? 64 - 57
                                                             : 64 - 48;
        }
    }
    if (env->lam_shift_user || env->lam_shift_sup) {
        env->hflags |= HF_LAM_MASK;
    } else {
        env->hflags &= ~HF_LAM_MASK;
    }
}

void cpu_x86_update_cr3(CPUX86State *env, target_ulong new_cr3)
{
    env->pdptrs_valid = false;
    env->cr[3] = new_cr3;
    x86_update_lam(env);
    if (env->cr[0] & CR0_PG_MASK) {
        qemu_log_mask(CPU_LOG_MMU,
                        "CR3 update: CR3=" TARGET_FMT_lx "\n", new_cr3);
        x86_flush_paging(env);
    }
}

void cpu_x86_update_cr4(CPUX86State *env, uint64_t new_cr4)
{
    uint32_t hflags;

#if defined(DEBUG_MMU)
    printf("CR4 update: %" PRIx64 " -> %" PRIx64 "\n", (uint64_t)env->cr[4],
           new_cr4);
#endif
    if ((new_cr4 ^ env->cr[4]) &
        (CR4_PAE_MASK | CR4_PGE_MASK | CR4_PSE_MASK | CR4_SMEP_MASK)) {
        env->pdptrs_valid = false;
    }
    /*
     * TLB entries hold the protection key rights of their fill, which
     * CR4.PKE and CR4.PKS decide, and exist only for accesses that LASS
     * allowed, so changing any of those bits drops them too.
     */
    if ((new_cr4 ^ env->cr[4]) &
        (CR4_PGE_MASK | CR4_PAE_MASK | CR4_PSE_MASK |
         CR4_SMEP_MASK | CR4_SMAP_MASK | CR4_LA57_MASK |
         CR4_PKE_MASK | CR4_PKS_MASK | CR4_PCIDE_MASK | CR4_LASS_MASK)) {
        x86_flush_paging(env);
    }

    /* Clear bits we're going to recompute.  */
    hflags = env->hflags & ~(HF_OSFXSR_MASK | HF_SMAP_MASK | HF_UMIP_MASK);

    /* SSE handling */
    if (!(env->features[FEAT_1_EDX] & CPUID_SSE)) {
        new_cr4 &= ~(uint64_t)CR4_OSFXSR_MASK;
    }
    if (new_cr4 & CR4_OSFXSR_MASK) {
        hflags |= HF_OSFXSR_MASK;
    }

    if (!(env->features[FEAT_7_0_EBX] & CPUID_7_0_EBX_SMAP)) {
        new_cr4 &= ~(uint64_t)CR4_SMAP_MASK;
    }
    if (new_cr4 & CR4_SMAP_MASK) {
        hflags |= HF_SMAP_MASK;
    }
    if (!(env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_UMIP)) {
        new_cr4 &= ~(uint64_t)CR4_UMIP_MASK;
    }
    if (new_cr4 & CR4_UMIP_MASK) {
        hflags |= HF_UMIP_MASK;
    }

    if (!(env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_PKU)) {
        new_cr4 &= ~(uint64_t)CR4_PKE_MASK;
    }
    if (!(env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_PKS)) {
        new_cr4 &= ~(uint64_t)CR4_PKS_MASK;
    }

    if (!(env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_LAM)) {
        new_cr4 &= ~(uint64_t)CR4_LAM_SUP_MASK;
    }

    /*
     * In fact, "CR4.CET can be set only if CR0.WP is set, and it must be
     * clear before CR0.WP can be cleared". However, here we only check
     * CR4.CET based on the supported CPUID CET bit, without checking the
     * dependency on CR4.WP - the latter need to be determined by the
     * underlying accelerators.
     */
    if (!(env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_CET_SHSTK) &&
        !(env->features[FEAT_7_0_EDX] & CPUID_7_0_EDX_CET_IBT)) {
        new_cr4 &= ~(uint64_t)CR4_CET_MASK;
    }

    env->cr[4] = new_cr4;
    env->hflags = hflags;

    x86_update_lam(env);
    cpu_sync_bndcs_hflags(env);
    cpu_sync_avx_hflag(env);
    cpu_sync_apx_hflag(env);
}

#if !defined(CONFIG_USER_ONLY)
static bool x86_debug_nested(CPUX86State *env, uint64_t gpa, uint64_t *hpa);

/*
 * How a debugger reaches *PA as the guest does: a confidential guest's C-bit
 * or S-bit, which goes, picks a view of the page, as does PRIV, for what is
 * private whatever the bit says.
 */
static MemTxAttrs x86_debug_attrs(CPUX86State *env, uint64_t *pa, bool priv)
{
    MemTxAttrs attrs = cpu_get_mem_attrs(env);

    if (tcg_enabled() && env->coco.type != X86_COCO_NONE) {
        bool bit = env->coco.c_bit ? *pa & env->coco.c_bit
                                   : !(*pa & env->coco.s_bit);

        *pa &= ~(env->coco.c_bit | env->coco.s_bit);
        if (env->coco.vtom_on) {
            bit = *pa < env->coco.vtom;
            *pa = bit ? *pa : x86_coco_vtom_gpa(*pa);
        }
        priv = priv || bit;
        attrs = x86_coco_debug_attrs(*pa, priv);
    }
    if (tcg_enabled()) {
        *pa &= ~x86_paravisor.shared;
    }
    attrs.debug = 1;
    return attrs;
}

/*
 * A debugger's read of the SIZE-byte paging-structure entry at PA, a
 * guest-physical address where NESTED.
 */
static bool x86_debug_entry(CPUX86State *env, uint64_t pa, bool nested,
                            int size, uint64_t *entry)
{
    CPUState *cs = env_cpu(env);
    MemTxAttrs attrs;
    AddressSpace *as;

    if (nested && !x86_debug_nested(env, pa, &pa)) {
        return false;
    }
    attrs = x86_debug_attrs(env, &pa, true);
    as = cpu_addressspace(cs, attrs);
    *entry = size == 8 ? address_space_ldq_le(as, pa, attrs, NULL)
                       : address_space_ldl_le(as, pa, attrs, NULL);
    return true;
}

/*
 * A debugger's walk for ADDR of the paging structures at CR3, in the paging
 * mode that MODE's PG_MODE_PAE, PG_MODE_LMA, PG_MODE_LA57, and PG_MODE_PSE
 * give: the page's address and size, with the structures' addresses
 * guest-physical where NESTED.
 */
static bool x86_debug_walk(CPUX86State *env, uint64_t cr3, int mode,
                           int32_t a20_mask, uint64_t addr, bool nested,
                           uint64_t *page, int *page_size)
{
    uint64_t pte;

    if (mode & PG_MODE_PAE) {
        uint64_t pde, pdpe;

#ifdef TARGET_X86_64
        if (mode & PG_MODE_LMA) {
            bool la57 = mode & PG_MODE_LA57;
            uint64_t pml5e, pml4e;
            int32_t sext;

            /* test virtual address sign extension */
            sext = la57 ? (int64_t)addr >> 56 : (int64_t)addr >> 47;
            if (sext != 0 && sext != -1) {
                return false;
            }

            if (la57) {
                if (!x86_debug_entry(env, ((cr3 & PG_ADDRESS_MASK) +
                                           (((addr >> 48) & 0x1ff) << 3)) &
                                          a20_mask, nested, 8, &pml5e) ||
                    !(pml5e & PG_PRESENT_MASK)) {
                    return false;
                }
            } else {
                pml5e = cr3;
            }

            if (!x86_debug_entry(env, ((pml5e & PG_ADDRESS_MASK) +
                                       (((addr >> 39) & 0x1ff) << 3)) &
                                      a20_mask, nested, 8, &pml4e) ||
                !(pml4e & PG_PRESENT_MASK)) {
                return false;
            }
            if (!x86_debug_entry(env, ((pml4e & PG_ADDRESS_MASK) +
                                       (((addr >> 30) & 0x1ff) << 3)) &
                                      a20_mask, nested, 8, &pdpe) ||
                !(pdpe & PG_PRESENT_MASK)) {
                return false;
            }
            if (pdpe & PG_PSE_MASK) {
                *page_size = 1024 * 1024 * 1024;
                pte = pdpe;
                goto out;
            }

        } else
#endif
        {
            if (!x86_debug_entry(env, ((cr3 & ~0x1f) + ((addr >> 27) & 0x18)) &
                                      a20_mask, nested, 8, &pdpe) ||
                !(pdpe & PG_PRESENT_MASK)) {
                return false;
            }
        }

        if (!x86_debug_entry(env, ((pdpe & PG_ADDRESS_MASK) +
                                   (((addr >> 21) & 0x1ff) << 3)) & a20_mask,
                             nested, 8, &pde) ||
            !(pde & PG_PRESENT_MASK)) {
            return false;
        }
        if (pde & PG_PSE_MASK) {
            /* 2 MB page */
            *page_size = 2048 * 1024;
            pte = pde;
        } else {
            /* 4 KB page */
            *page_size = 4096;
            if (!x86_debug_entry(env, ((pde & PG_ADDRESS_MASK) +
                                       (((addr >> 12) & 0x1ff) << 3)) &
                                      a20_mask, nested, 8, &pte)) {
                return false;
            }
        }
        if (!(pte & PG_PRESENT_MASK)) {
            return false;
        }
    } else {
        uint64_t pde;

        /* page directory entry */
        if (!x86_debug_entry(env, ((cr3 & ~0xfff) + ((addr >> 20) & 0xffc)) &
                                  a20_mask, nested, 4, &pde) ||
            !(pde & PG_PRESENT_MASK)) {
            return false;
        }
        if ((pde & PG_PSE_MASK) && (mode & PG_MODE_PSE)) {
            pte = pde | ((pde & 0x1fe000LL) << (32 - 13));
            *page_size = 4096 * 1024;
        } else {
            /* page directory entry */
            if (!x86_debug_entry(env, ((pde & ~0xfff) +
                                       ((addr >> 10) & 0xffc)) & a20_mask,
                                 nested, 4, &pte) ||
                !(pte & PG_PRESENT_MASK)) {
                return false;
            }
            *page_size = 4096;
        }
        pte = pte & a20_mask;
    }

#ifdef TARGET_X86_64
out:
#endif
    *page = pte & PG_ADDRESS_MASK & ~(uint64_t)(*page_size - 1);
    return true;
}

/*
 * A debugger's translation of guest-physical GPA, which sets no flag and
 * exits for nothing, by TCG's SVM nested paging or VMX EPT in guest mode,
 * where the processor's page tables, guest-physical, are the guest's; GPA
 * itself otherwise.
 */
static bool x86_debug_nested(CPUX86State *env, uint64_t gpa, uint64_t *hpa)
{
#ifdef CONFIG_TCG
    if (tcg_enabled() && env->vmx.nonroot) {
        return x86_vmx_ept_debug(env, gpa, hpa);
    }
    if (tcg_enabled() && (env->hflags & HF_GUEST_MASK) &&
        (env->hflags2 & HF2_NPT_MASK)) {
        uint64_t page;
        int page_size;

        if (!x86_debug_walk(env, env->nested_cr3, env->nested_pg_mode, -1,
                            gpa, false, &page, &page_size)) {
            return false;
        }
        *hpa = page | (gpa & (page_size - 1));
        return true;
    }
#endif
    *hpa = gpa;
    return true;
}

bool x86_cpu_debug_gpa(CPUX86State *env, uint64_t gpa, uint64_t *hpa)
{
    return x86_debug_nested(env, gpa, hpa);
}

/* Whether the processor's physical addresses are a guest's, for TCG. */
static bool x86_debug_nested_active(CPUX86State *env)
{
    return tcg_enabled() &&
           (env->vmx.nonroot || ((env->hflags & HF_GUEST_MASK) &&
                                 (env->hflags2 & HF2_NPT_MASK)));
}

bool x86_cpu_translate_for_debug(CPUState *cs, vaddr addr,
                                 TranslateForDebugResult *result)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    int32_t a20_mask = x86_get_a20_mask(env);
    int mode = (env->cr[4] & CR4_PAE_MASK ? PG_MODE_PAE : 0) |
               (env->hflags & HF_LMA_MASK ? PG_MODE_LMA : 0) |
               (env->cr[4] & CR4_LA57_MASK ? PG_MODE_LA57 : 0) |
               (env->cr[4] & CR4_PSE_MASK ? PG_MODE_PSE : 0);
    bool nested = x86_debug_nested_active(env);
    uint64_t page, pa;
    int page_size;

    if (!(env->cr[0] & CR0_PG_MASK)) {
        page = addr & a20_mask & TARGET_PAGE_MASK;
        page_size = 4096;
    } else if (!x86_debug_walk(env, env->cr[3], mode, a20_mask, addr, nested,
                               &page, &page_size)) {
        return false;
    }
    pa = page | (addr & (page_size - 1));
    if (nested && !x86_debug_nested(env, pa, &pa)) {
        return false;
    }

    /* Without PAE paging, no address has the C-bit, and all is private. */
    result->attrs = x86_debug_attrs(env, &pa, !(env->cr[0] & CR0_PG_MASK) ||
                                              !(env->cr[4] & CR4_PAE_MASK));
    result->physaddr = pa;
    result->lg_page_size = nested ? TARGET_PAGE_BITS : ctz64(page_size);
    return true;
}

typedef struct MCEInjectionParams {
    Error **errp;
    int bank;
    uint64_t status;
    uint64_t mcg_status;
    uint64_t addr;
    uint64_t misc;
    int flags;
} MCEInjectionParams;

static void emit_guest_memory_failure(MemoryFailureAction action, bool ar,
                                      bool recursive)
{
    MemoryFailureFlags mff = {.action_required = ar, .recursive = recursive};

    qapi_event_send_memory_failure(MEMORY_FAILURE_RECIPIENT_GUEST, action,
                                   &mff);
}

/*
 * Under TCG, the #VMEXIT that SVM guest mode takes for the shutdown of a
 * machine check, RECURSIVE or with CR4.MCE clear, or 0: #VMEXIT(MC) for
 * the latter where HOST_MCE_OVERRIDE and the host's CR4.MCE are set, else
 * that of the shutdown intercept (AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.46, 15.12.18 and 15.14.3).  VMX non-root
 * operation shuts down as the processor does (Intel SDM 325462-093 Vol.
 * 3C, 29.9).
 */
static uint32_t mce_shutdown_exit(CPUX86State *env, bool recursive)
{
#ifdef CONFIG_TCG
    if (!tcg_enabled() || env->vmx.nonroot || !(env->hflags & HF_GUEST_MASK)) {
        return 0;
    }
    if (!recursive &&
        (env->features[FEAT_SVM] & CPUID_SVM_HOST_MCE_OVERRIDE) &&
        (x86_ldq_phys(env_cpu(env), env->vm_hsave +
                      offsetof(struct vmcb, save.cr4)) & CR4_MCE_MASK)) {
        return SVM_EXIT_EXCP_BASE + EXCP12_MCHK;
    }
    if (env->intercept & (1ULL << (SVM_EXIT_SHUTDOWN - SVM_EXIT_INTR))) {
        return SVM_EXIT_SHUTDOWN;
    }
#endif
    return 0;
}

static void do_inject_x86_mce(CPUState *cs, run_on_cpu_data data)
{
    MCEInjectionParams *params = data.host_ptr;
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *cenv = &cpu->env;
    uint64_t *banks = cenv->mce_banks + 4 * params->bank;
    g_autofree char *msg = NULL;
    bool need_reset = false;
    bool recursive;
    bool ar = !!(params->status & MCI_STATUS_AR);

    cpu_synchronize_state(cs);
    recursive = !!(cenv->mcg_status & MCG_STATUS_MCIP);

    /*
     * If there is an MCE exception being processed, ignore this SRAO MCE
     * unless unconditional injection was requested.
     */
    if (!(params->flags & MCE_INJECT_UNCOND_AO) && !ar && recursive) {
        emit_guest_memory_failure(MEMORY_FAILURE_ACTION_IGNORE, ar, recursive);
        return;
    }

    if (params->status & MCI_STATUS_UC) {
        /*
         * if MSR_MCG_CTL is not all 1s, the uncorrected error
         * reporting is disabled
         */
        if ((cenv->mcg_cap & MCG_CTL_P) && cenv->mcg_ctl != ~(uint64_t)0) {
            error_setg(params->errp,
                "CPU %d: Uncorrected error reporting disabled",
                cs->cpu_index);
            return;
        }

        /*
         * if MSR_MCi_CTL is not all 1s, the uncorrected error
         * reporting is disabled for the bank
         */
        if (banks[0] != ~(uint64_t)0) {
            error_setg(params->errp,
                "CPU %d: Uncorrected error reporting disabled for bank %d",
                cs->cpu_index, params->bank);
            return;
        }

        if (!(cenv->cr[4] & CR4_MCE_MASK)) {
            need_reset = true;
            msg = g_strdup_printf("CPU %d: MCE capability is not enabled, "
                                  "raising triple fault", cs->cpu_index);
        } else if (recursive) {
            need_reset = true;
            msg = g_strdup_printf("CPU %d: Previous MCE still in progress, "
                                  "raising triple fault", cs->cpu_index);
        }

        if (need_reset) {
            cenv->mce_svm_exit = mce_shutdown_exit(cenv, recursive);
            need_reset = !cenv->mce_svm_exit;
        }
        if (need_reset) {
            emit_guest_memory_failure(MEMORY_FAILURE_ACTION_RESET, ar,
                                      recursive);
            error_setg(params->errp, "%s", msg);
            qemu_log_mask(CPU_LOG_RESET, "%s\n", msg);
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            return;
        }

        if (banks[1] & MCI_STATUS_VAL) {
            params->status |= MCI_STATUS_OVER;
        }
        banks[2] = params->addr;
        banks[3] = params->misc;
        cenv->mcg_status = params->mcg_status;
        banks[1] = params->status;
        cpu_interrupt(cs, CPU_INTERRUPT_MCE);
    } else if (!(banks[1] & MCI_STATUS_VAL)
               || !(banks[1] & MCI_STATUS_UC)) {
        if (banks[1] & MCI_STATUS_VAL) {
            params->status |= MCI_STATUS_OVER;
        }
        banks[2] = params->addr;
        banks[3] = params->misc;
        banks[1] = params->status;
    } else {
        banks[1] |= MCI_STATUS_OVER;
    }

    emit_guest_memory_failure(MEMORY_FAILURE_ACTION_INJECT, ar, recursive);
}

bool cpu_x86_inject_mce(X86CPU *cpu, int bank,
                        uint64_t status, uint64_t mcg_status, uint64_t addr,
                        uint64_t misc, int flags, Error **errp)
{
    ERRP_GUARD();
    CPUState *cs = CPU(cpu);
    CPUX86State *cenv = &cpu->env;
    MCEInjectionParams params = {
        .errp = errp,
        .bank = bank,
        .status = status,
        .mcg_status = mcg_status,
        .addr = addr,
        .misc = misc,
        .flags = flags,
    };
    unsigned bank_num = cenv->mcg_cap & 0xff;

    if (!cenv->mcg_cap) {
        error_setg(errp, "MCE injection not supported");
        return false;
    }
    if (bank >= bank_num) {
        error_setg(errp, "Invalid MCE bank number");
        return false;
    }
    if (!(status & MCI_STATUS_VAL)) {
        error_setg(errp, "Invalid MCE status code");
        return false;
    }
    if ((flags & MCE_INJECT_BROADCAST)
        && !cpu_x86_support_mca_broadcast(cenv)) {
        error_setg(errp, "Guest CPU does not support MCA broadcast");
        return false;
    }

    run_on_cpu(cs, do_inject_x86_mce, RUN_ON_CPU_HOST_PTR(&params));
    if (*errp) {
        return false;
    }
    if (flags & MCE_INJECT_BROADCAST) {
        CPUState *other_cs;

        params.bank = 1;
        params.status = MCI_STATUS_VAL | MCI_STATUS_UC;
        params.mcg_status = MCG_STATUS_MCIP | MCG_STATUS_RIPV;
        params.addr = 0;
        params.misc = 0;
        CPU_FOREACH(other_cs) {
            if (other_cs == cs) {
                continue;
            }
            run_on_cpu(other_cs, do_inject_x86_mce, RUN_ON_CPU_HOST_PTR(&params));
            if (*errp) {
                return false;
            }
        }
    }
    return true;
}

static inline target_ulong get_memio_eip(CPUX86State *env)
{
#ifdef CONFIG_TCG
    uint64_t data[INSN_START_WORDS];
    CPUState *cs = env_cpu(env);

    if (!cpu_unwind_state_data(cs, cs->mem_io_pc, data)) {
        return env->eip;
    }

    /* Per x86_restore_state_to_opc. */
    if (tcg_cflags_has(cs, CF_PCREL)) {
        return (env->eip & TARGET_PAGE_MASK) | data[0];
    } else {
        return data[0] - env->segs[R_CS].base;
    }
#else
    qemu_build_not_reached();
#endif
}

void cpu_report_tpr_access(CPUX86State *env, TPRAccess access)
{
    X86CPU *cpu = env_archcpu(env);
    CPUState *cs = env_cpu(env);

    if (kvm_enabled() || whpx_enabled() || nvmm_enabled() || hvf_enabled()) {
        env->tpr_access_type = access;

        cpu_interrupt(cs, CPU_INTERRUPT_TPR);
    } else if (tcg_enabled()) {
        target_ulong eip = get_memio_eip(env);

        apic_handle_tpr_access_report(cpu->apic_state, eip, access);
    }
}
#endif /* !CONFIG_USER_ONLY */

int cpu_x86_get_descr_debug(CPUX86State *env, unsigned int selector,
                            target_ulong *base, unsigned int *limit,
                            unsigned int *flags)
{
    CPUState *cs = env_cpu(env);
    SegmentCache *dt;
    target_ulong ptr;
    uint32_t e1, e2;
    int index;

    if (selector & 0x4)
        dt = &env->ldt;
    else
        dt = &env->gdt;
    index = selector & ~7;
    ptr = dt->base + index;
    if ((index + 7) > dt->limit
        || cpu_memory_rw_debug(cs, ptr, (uint8_t *)&e1, sizeof(e1), 0) != 0
        || cpu_memory_rw_debug(cs, ptr+4, (uint8_t *)&e2, sizeof(e2), 0) != 0)
        return 0;

    *base = ((e1 >> 16) | ((e2 & 0xff) << 16) | (e2 & 0xff000000));
    *limit = (e1 & 0xffff) | (e2 & 0x000f0000);
    if (e2 & DESC_G_MASK)
        *limit = (*limit << 12) | 0xfff;
    *flags = e2;

    return 1;
}

/*
 * The bit of IA32_LBR_CTL that lets architectural LBRs record a branch
 * type, an X86_LBR_* (Intel SDM 325462-093 Vol. 4, Table 2-2).
 */
static const uint8_t arch_lbr_ctl_bit[] = {
    [X86_LBR_COND] = 16,
    [X86_LBR_NEAR_IND_JMP] = 18,
    [X86_LBR_NEAR_REL_JMP] = 17,
    [X86_LBR_NEAR_IND_CALL] = 20,
    [X86_LBR_NEAR_REL_CALL] = 19,
    [X86_LBR_NEAR_RET] = 21,
    [X86_LBR_OTHER] = 22,
};

/* Whether IA32_LBR_CTL lets architectural LBRs record at CPL. */
static bool arch_lbr_cpl(uint64_t ctl, int cpl)
{
    return ctl & (cpl ? ARCH_LBR_CTL_USR : ARCH_LBR_CTL_OS);
}

/*
 * Architectural LBRs' record of a control transfer of TYPE, an X86_LBR_*,
 * from FROM to TO that began at CPL START_CPL: IA32_LBR_CTL must enable the
 * type and the CPL it ends at, the current one, and FROM reads as all ones
 * where it does not enable the CPL it began at.  Older records shift
 * towards LBR_[DEPTH-1], but in call-stack mode a near RET pops LBR_0
 * instead.  The IPs are effective ones, canonical for the linear-address
 * width (Intel SDM 325462-093 Vol. 3B, 21.1.2.4, 21.1.2.5, and 21.1.3.1),
 * and MISPRED marks the near indirect jumps and calls, which TCG's PMU
 * counts as mispredicted.
 */
void x86_arch_lbr_record(CPUX86State *env, uint64_t from, uint64_t to,
                         int type, int start_cpl)
{
    uint64_t ctl = env->msr_lbr_ctl;
    unsigned depth = MIN(env->msr_lbr_depth, ARCH_LBR_NR_ENTRIES);
    int width = cpu_x86_virtual_addr_width(env);
    LBREntry *r = env->lbr_records;

    if (!(ctl & ARCH_LBR_CTL_LBREN) || type >= ARRAY_SIZE(arch_lbr_ctl_bit) ||
        !arch_lbr_ctl_bit[type] || !(ctl & (1ULL << arch_lbr_ctl_bit[type])) ||
        !arch_lbr_cpl(ctl, env->hflags & HF_CPL_MASK) || !depth) {
        return;
    }
    if ((ctl & ARCH_LBR_CTL_CALL_STACK) && type == X86_LBR_NEAR_RET) {
        memmove(r, r + 1, (depth - 1) * sizeof(*r));
        memset(r + depth - 1, 0, sizeof(*r));
        return;
    }
    memmove(r + 1, r, (depth - 1) * sizeof(*r));
    r->from = arch_lbr_cpl(ctl, start_cpl) ? sextract64(from, 0, width)
                                           : UINT64_MAX;
    r->to = sextract64(to, 0, width);
    r->info = (uint64_t)type << ARCH_LBR_INFO_BR_TYPE_SHIFT;
    if (type == X86_LBR_NEAR_IND_JMP || type == X86_LBR_NEAR_IND_CALL) {
        r->info |= ARCH_LBR_INFO_MISPRED;
    }
}

/*
 * An exception's or interrupt's record, from FROM to the current IP, with
 * the last event record taking the last branch, LBR_0, first (Intel SDM
 * 325462-093 Vol. 3B, 21.1 and Table 21-1).
 */
void x86_arch_lbr_event(CPUX86State *env, uint64_t from, int start_cpl)
{
    if (!(env->msr_lbr_ctl & ARCH_LBR_CTL_LBREN)) {
        return;
    }
    env->ler_from = env->lbr_records[0].from;
    env->ler_to = env->lbr_records[0].to;
    env->ler_info = env->lbr_records[0].info;
    x86_arch_lbr_record(env, from, env->eip, X86_LBR_OTHER, start_cpl);
}

void do_cpu_init(X86CPU *cpu)
{
#if !defined(CONFIG_USER_ONLY)
    CPUState *cs = CPU(cpu);
    CPUX86State *env = &cpu->env;
    CPUX86State *save = g_new(CPUX86State, 1);
    int sipi = cs->interrupt_request & CPU_INTERRUPT_SIPI;

    *save = *env;

    cpu_reset(cs);
    cs->interrupt_request = sipi;
    memcpy(&env->start_init_save, &save->start_init_save,
           offsetof(CPUX86State, end_init_save) -
           offsetof(CPUX86State, start_init_save));
    /*
     * INIT leaves the MTRRs as they are (Intel SDM 325462-093 Vol. 3A,
     * Table 12-1; AMD64 Architecture Programmer's Manual Volume 2, 24593
     * rev. 3.46, Table 14-1).
     */
    memcpy(env->mtrr_fixed, save->mtrr_fixed, sizeof(env->mtrr_fixed));
    env->mtrr_deftype = save->mtrr_deftype;
    memcpy(env->mtrr_var, save->mtrr_var, sizeof(env->mtrr_var));
    /*
     * INIT leaves the LBRs as they are, and architectural ones record it,
     * the BSP's as a branch to the reset vector and an AP's with the SIPI
     * that follows (Intel SDM 325462-093 Vol. 3A, Table 12-1; Vol. 3B,
     * Table 21-1).
     */
    if (tcg_enabled() && x86_has_arch_lbr(env)) {
        env->msr_lbr_ctl = save->msr_lbr_ctl;
        env->msr_lbr_depth = save->msr_lbr_depth;
        memcpy(env->lbr_records, save->lbr_records, sizeof(env->lbr_records));
        env->ler_from = save->ler_from;
        env->ler_to = save->ler_to;
        env->ler_info = save->ler_info;
        if (cpu_is_bsp(cpu)) {
            x86_arch_lbr_record(env, save->eip, env->eip, X86_LBR_OTHER,
                                save->hflags & HF_CPL_MASK);
        } else {
            env->lbr_init_pending = true;
            env->lbr_init_from = save->eip;
            env->lbr_init_cpl = save->hflags & HF_CPL_MASK;
        }
    }
    g_free(save);
    /*
     * INIT clears VM_CR.SVMDIS where LOCK does not hold it (AMD64
     * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.30.1).
     */
    if (!(env->vm_cr & MSR_VM_CR_LOCK)) {
        env->vm_cr &= ~MSR_VM_CR_SVMDIS;
    }

    if (kvm_enabled()) {
        kvm_arch_do_init_vcpu(cpu);
    }
    apic_init_reset(cpu->apic_state);
#endif /* CONFIG_USER_ONLY */
}

#ifndef CONFIG_USER_ONLY

void do_cpu_sipi(X86CPU *cpu)
{
    CPUX86State *env = &cpu->env;
    if (env->hflags & HF_SMM_MASK) {
        return;
    }
    apic_sipi(cpu->apic_state);
}

void cpu_load_efer(CPUX86State *env, uint64_t val)
{
    env->efer = val;
    env->hflags &= ~HF_LMA_MASK;
    if (env->efer & MSR_EFER_LMA) {
        env->hflags |= HF_LMA_MASK;
    }
}

uint8_t x86_ldub_phys(CPUState *cs, hwaddr addr)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    return address_space_ldub(as, addr, attrs, NULL);
}

uint32_t x86_lduw_phys(CPUState *cs, hwaddr addr)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    return address_space_lduw_le(as, addr, attrs, NULL);
}

uint32_t x86_ldl_phys(CPUState *cs, hwaddr addr)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    return address_space_ldl_le(as, addr, attrs, NULL);
}

uint64_t x86_ldq_phys(CPUState *cs, hwaddr addr)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    return address_space_ldq_le(as, addr, attrs, NULL);
}

void x86_stb_phys(CPUState *cs, hwaddr addr, uint8_t val)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    address_space_stb(as, addr, val, attrs, NULL);
}

void x86_stw_phys(CPUState *cs, hwaddr addr, uint32_t val)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    address_space_stw_le(as, addr, val, attrs, NULL);
}

void x86_stl_phys(CPUState *cs, hwaddr addr, uint32_t val)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    address_space_stl_le(as, addr, val, attrs, NULL);
}

void x86_stq_phys(CPUState *cs, hwaddr addr, uint64_t val)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    MemTxAttrs attrs = cpu_get_mem_attrs(env);
    AddressSpace *as = cpu_addressspace(cs, attrs);

    address_space_stq_le(as, addr, val, attrs, NULL);
}
#endif
