/*
 *  x86 exception helpers - system code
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
#include "cpu.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/probe.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"
#include "exec/tlb-flags.h"
#include "tcg/helper-tcg.h"
#include "tcg/insn-start-words.h"
#include "coco.h"
#include "sev.h"

typedef struct TranslateParams {
    target_ulong addr;
    target_ulong cr3;
    int pg_mode;
    int mmu_idx;
    int ptw_idx;
    MMUAccessType access_type;
    /* The PDPTE registers PAE paging takes instead of memory, or NULL. */
    const uint64_t *pdptes;
    /* The PAT whose entries the leaf's PAT, PCD, and PWT bits select. */
    uint64_t pat;
    /* CR3 holds a PCID, not the top table's PCD and PWT. */
    bool pcide;
    /* The walk's flag updates are locked accesses that bus locks matter to. */
    bool implicit_locks;
    /*
     * A nested walk for a guest supervisor shadow-stack access under
     * SSSCheck, which reaches only supervisor shadow-stack pages.
     */
    bool sss;
    /*
     * A nested walk for a guest page-table access of Paging-Write's
     * paging-write type, which the leaf's PW bit allows.
     */
    bool paging_write;
    /*
     * 4-level or 5-level paging starts as VMX's HLAT paging or SVM's GAAT
     * paging, alike, from HLATP or GAATP.
     */
    bool hlat;
    uint64_t hlatp;
} TranslateParams;

typedef struct TranslateResult {
    hwaddr paddr;
    int prot;
    int page_size;
    /* paddr is an offset in the AVIC address space's vAPIC page. */
    bool avic;
    /* As CPUTLBEntryFull's extra.x86. */
    bool wb;
    bool mtrr;
    bool ipat;
    /* The entry that maps the page. */
    uint64_t leaf;
    /* A confidential guest's private access. */
    bool priv;
} TranslateResult;

typedef enum TranslateFaultStage2 {
    S2_NONE,
    S2_GPA,
    S2_GPT,
} TranslateFaultStage2;

typedef struct TranslateFault {
    int exception_index;
    int error_code;
    target_ulong cr2;
    TranslateFaultStage2 stage2;
    /* A nested page fault's EXITINFO1 bits beyond its error code. */
    uint64_t npf_bits;
} TranslateFault;

typedef struct PTETranslate {
    CPUX86State *env;
    TranslateFault *err;
    int ptw_idx;
    void *haddr;
    hwaddr gaddr;
    /* The TLB entry of the table, and the entry that refers to it. */
    CPUTLBEntryFull *full;
    uint64_t ref;
    uint64_t pat;
    bool implicit_locks;
    bool fetch;
    uintptr_t ra;
    /* The entry was probed for loads, so flag updates probe for a store. */
    bool load_only;
    /*
     * The nested index the walk began with, which a direct nested walk
     * leaves for the physical one; the TLB entry such a walk fills; and
     * whether the nested leaves of every guest table so far had PW set.
     */
    int walk_idx;
    hwaddr table_gpa;
    CPUTLBEntryFull direct_full;
    bool tables_pw;
    /* A flag update met an EPT violation, which ends the walk. */
    bool fault;
} PTETranslate;

static bool npt_translate(CPUX86State *env, TranslateParams *in,
                          TranslateResult *out, TranslateFault *err,
                          uint64_t ra);

/*
 * A guest paging-structure access under Paging-Write or Verify Paging-Write,
 * which the nested TLB cannot answer: a nested walk of the paging-write type
 * where Paging-Write applies, which ROGPT keeps for flag updates (AMD64
 * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.25.6.2),
 * that notes the leaf's PW bit for Verify Paging-Write, after which the walk
 * goes on at the system-physical address.
 */
static bool ptw_direct(PTETranslate *inout, bool store)
{
    CPUX86State *env = inout->env;
    bool rogpt = env->nested_pg_mode & PG_MODE_ROGPT;
    bool pw = (env->nested_pg_mode & PG_MODE_PW) && (store || !rogpt);
    TranslateParams in = {
        .addr = inout->gaddr,
        .access_type = store || !rogpt ? MMU_DATA_STORE : MMU_DATA_LOAD,
        .paging_write = pw,
    };
    TranslateResult out;
    TranslateFault err;
    CPUTLBEntryFull *full;

    if (env->vmx.nonroot) {
        /*
         * With EPT A/D, every guest paging-structure access is a paging
         * write; without, only the flag updates are (Intel SDM 325462-093
         * Vol. 3C, 31.3.3.2).
         */
        int memtype;
        bool ok;

        in.access_type = store || x86_vmx_ept_ad(env) ? MMU_DATA_STORE
                                                       : MMU_DATA_LOAD;
        env->vmx.ept_paging_write = true;
        ok = x86_vmx_ept_translate(env, in.addr, in.access_type, false,
                                   false, &out.paddr, &out.prot,
                                   &out.page_size, &memtype);
        env->vmx.ept_paging_write = false;
        if (!ok) {
            *inout->err = (TranslateFault){
                .cr2 = inout->gaddr,
                .stage2 = S2_GPT,
            };
            inout->fault = true;
            return false;
        }
        out.leaf = env->vmx.ept_leaf;
        out.wb = (memtype & 7) == 6;
        out.mtrr = false;
        out.ipat = memtype & 8;
    } else if (!npt_translate(env, &in, &out, &err, inout->ra)) {
        *inout->err = (TranslateFault){
            .error_code = err.error_code,
            .cr2 = inout->gaddr,
            .stage2 = S2_GPT,
            .npf_bits = err.npf_bits,
        };
        inout->fault = true;
        return false;
    }
    /* Bit 58 is nested paging's PW and EPT's paging-write access alike. */
    if (!(out.leaf & PG_NPT_PW_MASK)) {
        inout->tables_pw = false;
    }
    inout->gaddr = out.paddr;
    inout->ptw_idx = MMU_PHYS_IDX;
    probe_access_full_mmu(env, out.paddr, 0, MMU_DATA_LOAD, MMU_PHYS_IDX,
                          &inout->haddr, &full);
    inout->direct_full = *full;
    inout->direct_full.extra.x86.wb = out.wb;
    inout->direct_full.extra.x86.mtrr = out.mtrr;
    inout->direct_full.extra.x86.ipat = out.ipat;
    inout->full = &inout->direct_full;
    inout->load_only = in.access_type == MMU_DATA_LOAD;
    return true;
}

/* Whether guest paging-structure accesses take nested walks of their own. */
static bool ptw_direct_needed(CPUX86State *env)
{
    if (env->vmx.nonroot) {
        return x86_vmx_ept_active(env) && x86_vmx_ept_gpt_direct(env);
    }
    return env->nested_pg_mode & (PG_MODE_PW | PG_MODE_VPW);
}

static bool ptw_translate(PTETranslate *inout, hwaddr addr, uint64_t ref)
{
    int flags;

    inout->ptw_idx = inout->walk_idx;
    if (inout->ptw_idx != MMU_PHYS_IDX && ptw_direct_needed(inout->env)) {
        inout->gaddr = addr;
        inout->table_gpa = addr;
        inout->ref = ref;
        inout->fault = false;
        return ptw_direct(inout, false);
    }

    /*
     * Walks may set accessed and dirty flags: stores, but for EPT without
     * A/D flags, which takes paging-structure accesses as reads (Intel SDM
     * 325462-093 Vol. 3C, 31.3.5), and for nested paging with ROGPT, which
     * takes them as writes only to update a flag (AMD64 Architecture
     * Programmer's Manual Volume 2, 24593 rev. 3.45, 15.25.5).
     */
    inout->gaddr = addr;
    inout->ref = ref;
    inout->load_only = x86_vmx_ept_active(inout->env) ?
                       !x86_vmx_ept_ad(inout->env) :
                       inout->ptw_idx != MMU_PHYS_IDX &&
                       (inout->env->nested_pg_mode & PG_MODE_ROGPT);
    flags = probe_access_full_mmu(inout->env, addr, 0,
                                  inout->load_only ? MMU_DATA_LOAD
                                                   : MMU_DATA_STORE,
                                  inout->ptw_idx, &inout->haddr,
                                  &inout->full);

    if (unlikely(flags & TLB_INVALID_MASK)) {
        TranslateFault *err = inout->err;

        assert(is_mmu_index_nested(inout->ptw_idx));
        *err = (TranslateFault){
            .error_code = inout->env->error_code,
            .cr2 = addr,
            .stage2 = S2_GPT,
            .npf_bits = inout->env->svm_npf_bits,
        };
        return false;
    }
    return true;
}

static inline uint32_t ptw_ldl(const PTETranslate *in, uint64_t ra)
{
    if (likely(in->haddr)) {
        return ldl_p(in->haddr);
    }
    return cpu_ldl_le_mmuidx_ra(in->env, in->gaddr, in->ptw_idx, ra);
}

static inline uint64_t ptw_ldq(const PTETranslate *in, uint64_t ra)
{
    if (likely(in->haddr)) {
        return ldq_p(in->haddr);
    }
    return cpu_ldq_le_mmuidx_ra(in->env, in->gaddr, in->ptw_idx, ra);
}

/*
 * Note that we can use a 32-bit cmpxchg for all page table entries,
 * even 64-bit ones, because PG_PRESENT_MASK, PG_ACCESSED_MASK and
 * PG_DIRTY_MASK are all in the low 32 bits.
 */
static bool ptw_setl_slow(PTETranslate *in, uint32_t old, uint32_t new)
{
    uint32_t cmp;

    CPUState *cpu = env_cpu(in->env);
    /* We are in cpu_exec, and start_exclusive can't be called directly.*/
    g_assert(cpu->running);
    cpu_exec_end(cpu);
    /* Does x86 really perform a rmw cycle on mmio for ptw? */
    start_exclusive();
    cmp = cpu_ldl_le_mmuidx_ra(in->env, in->gaddr, in->ptw_idx, 0);
    if (cmp == old) {
        cpu_stl_le_mmuidx_ra(in->env, in->gaddr, new, in->ptw_idx, 0);
    }
    end_exclusive();
    cpu_exec_start(cpu);
    return cmp == old;
}

/*
 * The flag update of an entry probed for loads needs EPT write permission
 * first; a violation ends the walk.
 */
static bool ptw_store(PTETranslate *in)
{
    int flags;

    /* A flag update of a table read under ROGPT is paging-write's. */
    if (in->ptw_idx == MMU_PHYS_IDX && in->walk_idx != MMU_PHYS_IDX &&
        ptw_direct_needed(in->env)) {
        in->gaddr = in->table_gpa;
        return ptw_direct(in, true);
    }
    flags = probe_access_full_mmu(in->env, in->gaddr, 0, MMU_DATA_STORE,
                                  in->ptw_idx, &in->haddr, &in->full);

    if (unlikely(flags & TLB_INVALID_MASK)) {
        *in->err = (TranslateFault){
            .error_code = in->env->error_code,
            .cr2 = in->gaddr,
            .stage2 = S2_GPT,
            .npf_bits = in->env->svm_npf_bits,
        };
        in->fault = true;
        return false;
    }
    in->load_only = false;
    return true;
}

static bool pat_wb(CPUX86State *env, uint64_t pat, uint64_t pte,
                   int page_size);

/*
 * Whether the table of the entry a walk updates is WB: by the PAT entry
 * 2*PCD+PWT of the entry or CR3 that refers to it (Intel SDM 325462-093
 * Vol. 3A, 5.9.2), joined with EPT's or nested paging's type of the table
 * and the MTRRs as for a page.
 */
static bool ptw_wb(const PTETranslate *in)
{
    const CPUTLBEntryFull *full = in->full;
    bool wb = pat_wb(in->env, in->pat,
                     in->ref & (PG_PCD_MASK | PG_PWT_MASK), TARGET_PAGE_SIZE);
    bool mtrr = true;

    if (full->extra.x86.mtrr) {
        wb &= full->extra.x86.wb;
    } else {
        wb = full->extra.x86.wb && (full->extra.x86.ipat || wb);
        mtrr = false;
    }
    return x86_bus_lock_wb(in->env, wb, mtrr, full->phys_addr);
}

static inline bool ptw_setl(PTETranslate *in, uint32_t old, uint32_t set)
{
    if (set & ~old) {
        uint32_t new = old | set;
        bool locked = false, done;

        if (unlikely(in->load_only) && !ptw_store(in)) {
            return false;
        }
        /*
         * The processor sets accessed and dirty flags with locked accesses
         * (Intel SDM 325462-093 Vol. 3A, 11.1.2.1).
         */
        if (unlikely(x86_bus_lock_implicit_watched(in->env)) &&
            in->implicit_locks) {
            locked = !ptw_wb(in);
            x86_bus_lock_implicit(in->env, !locked, in->fetch, in->ra);
        }
        if (likely(in->haddr)) {
            old = cpu_to_le32(old);
            new = cpu_to_le32(new);
            done = qatomic_cmpxchg((uint32_t *)in->haddr, old, new) == old;
        } else {
            done = ptw_setl_slow(in, old, new);
        }
        if (unlikely(locked) && done) {
            x86_bus_lock_implicit_done(in->env);
        }
        return done;
    }
    return true;
}

/*
 * Page-modification logging: a nested walk that sets a dirty flag logs the
 * 4-KByte page of the guest-physical address at the PML index, which then
 * counts down, and with the index past 1FFh sets nothing and exits instead
 * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.45,
 * 15.25.15). The index lives in the VMCB, where #VMEXIT would store it.
 */
static bool svm_pml_room(CPUX86State *env)
{
    return x86_lduw_phys(env_cpu(env), env->vm_vmcb +
                         offsetof(struct vmcb, control.pml_index)) <= 0x1ff;
}

static void svm_pml_log(CPUX86State *env, hwaddr gpa)
{
    CPUState *cs = env_cpu(env);
    hwaddr index_addr = env->vm_vmcb + offsetof(struct vmcb, control.pml_index);
    uint16_t index = x86_lduw_phys(cs, index_addr);
    uint64_t base = x86_ldq_phys(cs, env->vm_vmcb +
                                 offsetof(struct vmcb, control.pml_base));

    x86_stq_phys(cs, base + 8 * index, gpa & ~0xfffULL);
    x86_stw_phys(cs, index_addr, index - 1);
}

/*
 * Whether the PAT entry that an entry mapping a page of PAGE_SIZE selects
 * with its PAT, PCD, and PWT bits holds WB (Intel SDM 325462-093 Vol. 3A,
 * 14.12.3; AMD64 Architecture Programmer's Manual Volume 2, 24593 rev.
 * 3.46, 7.8.2). Without the PAT, PCD and PWT pick from its power-up
 * entries, as the Pentium Pro's effective memory types have it (Intel SDM
 * 325462-093 Vol. 3A, Table 14-6).
 */
static bool pat_wb(CPUX86State *env, uint64_t pat, uint64_t pte,
                   int page_size)
{
    int index = (pte & PG_PWT_MASK ? 1 : 0) | (pte & PG_PCD_MASK ? 2 : 0);

    if (!(env->features[FEAT_1_EDX] & CPUID_PAT)) {
        pat = 0x0007040600070406ULL;
    } else if (pte & (page_size == TARGET_PAGE_SIZE ? PG_PSE_MASK
                                                     : PG_PSE_PAT_MASK)) {
        index |= 4;
    }
    return ((pat >> (index * 8)) & 0xff) == 6;
}

/*
 * Whether the MTRRs make the physical address PA's memory type WB (Intel
 * SDM 325462-093 Vol. 3A, 14.11.4.1; AMD64 Architecture Programmer's
 * Manual Volume 2, 24593 rev. 3.46, 7.7.4): with the MTRRs disabled it is
 * UC; in the first megabyte, with the fixed-range MTRRs enabled, theirs;
 * else that of the variable ranges that match, all WB for WB (UC wins, WT
 * wins over WB, and other mixtures are undefined), and the default type
 * where none does. Without MTRRs, the page-level controls alone decide.
 */
bool x86_mtrr_wb(CPUX86State *env, hwaddr pa)
{
    uint64_t addr_mask = MAKE_64BIT_MASK(12, env_archcpu(env)->phys_bits - 12);
    bool matched = false;
    int type;

    if (!(env->features[FEAT_1_EDX] & CPUID_MTRR) || x86_paravisor.shared) {
        return true;
    }
    if (!(env->mtrr_deftype & (1 << 11))) {
        return false;
    }
    if (pa < 0x100000 && (env->mtrr_deftype & (1 << 10))) {
        int byte;
        uint64_t fixed;

        if (pa < 0x80000) {
            fixed = env->mtrr_fixed[0];
            byte = pa >> 16;
        } else if (pa < 0xc0000) {
            fixed = env->mtrr_fixed[1 + ((pa - 0x80000) >> 17)];
            byte = ((pa - 0x80000) >> 14) & 7;
        } else {
            fixed = env->mtrr_fixed[3 + ((pa - 0xc0000) >> 15)];
            byte = ((pa - 0xc0000) >> 12) & 7;
        }
        return ((fixed >> (byte * 8)) & 0xff) == 6;
    }
    for (int i = 0; i < MSR_MTRRcap_VCNT; i++) {
        const MTRRVar *var = &env->mtrr_var[i];
        uint64_t mask = var->mask & addr_mask;

        if ((var->mask & (1 << 11)) &&
            (pa & mask) == (var->base & mask)) {
            if ((var->base & 0xff) != 6) {
                return false;
            }
            matched = true;
        }
    }
    type = env->mtrr_deftype & 0xff;
    return matched || type == 6;
}

/*
 * A nested page table walk, for a guest supervisor access where SUP is set:
 * nested accesses are user ones, but with GMET the U/S bit only keeps code
 * of guest CPL 0 to 2 from executing (AMD64 Architecture Programmer's Manual
 * Volume 2, 24593 rev. 3.45, 15.25.13): they are supervisor ones, read-only
 * pages kept from writes, with SMEP for those of guest supervisor accesses.
 */
static void npt_params(CPUX86State *env, bool sup, TranslateParams *in)
{
    bool lma = env->nested_pg_mode & PG_MODE_LMA;

    env->svm_pml_full = false;
    in->cr3 = env->nested_cr3;
    in->pdptes = NULL;
    in->pat = env->pat;
    in->pcide = false;
    in->implicit_locks = false;
    in->pg_mode = env->nested_pg_mode;
    in->mmu_idx = lma ? MMU_USER64_IDX : MMU_USER32_IDX;
    if (env->nested_pg_mode & PG_MODE_GMET) {
        in->mmu_idx = lma ? MMU_KNOSMAP64_IDX : MMU_KNOSMAP32_IDX;
        in->pg_mode |= PG_MODE_WP;
        if (sup) {
            in->pg_mode |= PG_MODE_SMEP;
        }
    }
    in->ptw_idx = MMU_PHYS_IDX;
}

static bool mmu_translate(CPUX86State *env, const TranslateParams *in,
                          TranslateResult *out, TranslateFault *err,
                          uint64_t ra)
{
    const target_ulong addr = in->addr;
    const int pg_mode = in->pg_mode;
    const bool is_user = is_mmu_index_user(in->mmu_idx);
    const bool ss = is_mmu_index_ss(in->mmu_idx) || in->sss;
    const MMUAccessType access_type = in->access_type;
    uint64_t ptep, pte = 0, rsvd_mask;
    /* A nested page fault's EXITINFO1 bits beyond its error code. */
    uint64_t npf_bits = 0;
    /* The access rights of the entries above the one that maps the page. */
    uint64_t ptep_upper = -1;
    PTETranslate pte_trans = {
        .env = env,
        .err = err,
        .ptw_idx = in->ptw_idx,
        .walk_idx = in->ptw_idx,
        .tables_pw = true,
        .pat = in->pat,
        .implicit_locks = in->implicit_locks,
        .fetch = in->access_type == MMU_INST_FETCH,
        .ra = ra,
    };
    hwaddr pte_addr, paddr;
    /*
     * SEV: instruction fetches are private whatever the C-bit, and so is
     * every access in the paging modes that have none (AMD64 Architecture
     * Programmer's Manual Volume 2, 24593 rev. 3.46, 15.34.5).
     */
    bool priv;
    uint32_t pkr;
    int page_size;
    int error_code;
    int prot;
    /* The page's memory type is WB before the MTRRs; without paging, it is. */
    bool wb = true, mtrr = true;
    /*
     * SEV's C-bit is no part of the address in an entry or CR3 (AMD64
     * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.34.3).
     */
    const uint64_t addr_mask = PG_ADDRESS_MASK & ~env->coco.c_bit;
    /*
     * TDX: the page that an entry maps can be at a shared address, but not a
     * table that it references, nor is code fetched from one (Intel Trust
     * Domain CPU Architectural Extensions 343754-003, 3.2).
     */
    const uint64_t s_bit = env->coco.s_bit;
    /* The PCD and PWT bits for the top table, from CR3 without PCIDs. */
    const uint64_t cr3_ref = in->pcide ? 0 : in->cr3;
    /*
     * HLAT paging, until an entry with bit 11 set restarts the walk as
     * ordinary paging from CR3, whose translation is then cached as pages
     * no larger than that entry's region (Intel SDM 325462-093 Vol. 3A,
     * 5.5.4 and 5.5.5); HLATP has its PWT and PCD bits whatever CR4.PCIDE.
     */
    bool hlat = in->hlat;
    int hlat_max = 0;
#ifdef TARGET_X86_64
    uint64_t top, top_ref;
    /*
     * PML5Es and PML4Es have no PS bit; AMD reserves their bit 8 too
     * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.45,
     * Figures 5-19 and 5-20).
     */
    const uint64_t top_rsvd = PG_PSE_MASK |
        (IS_AMD_CPU(env) ? PG_GLOBAL_MASK : 0);
#endif

 restart_all:
    ptep_upper = -1;
    rsvd_mask = ~MAKE_64BIT_MASK(0, env_archcpu(env)->phys_bits);
    rsvd_mask &= addr_mask & ~s_bit;
    if (s_bit) {
        /* The shared bit is the last one of a TD's guest-physical address. */
        rsvd_mask |= addr_mask & -(s_bit << 1);
    }
    if (env->coco.vtom_on) {
        /* 24593 rev. 3.46, 15.36.8: then, no entry can have the C-bit. */
        rsvd_mask |= env->coco.c_bit;
    }
    if (!(pg_mode & PG_MODE_NXE)) {
        rsvd_mask |= PG_NX_MASK;
    }

    if (pg_mode & PG_MODE_PAE) {
#ifdef TARGET_X86_64
        if (pg_mode & PG_MODE_LMA) {
            top = hlat ? in->hlatp : in->cr3;
            top_ref = hlat ? in->hlatp : cr3_ref;
            if (pg_mode & PG_MODE_LA57) {
                /*
                 * Page table level 5
                 */
                pte_addr = (top & addr_mask) +
                           (((addr >> 48) & 0x1ff) << 3);
                if (!ptw_translate(&pte_trans, pte_addr, top_ref)) {
                    return false;
                }
            restart_5:
                pte = ptw_ldq(&pte_trans, ra);
                if (!(pte & PG_PRESENT_MASK)) {
                    goto do_fault;
                }
                if (pte & (rsvd_mask | top_rsvd | s_bit)) {
                    goto do_fault_rsvd;
                }
                if (!ptw_setl(&pte_trans, pte, PG_ACCESSED_MASK)) {
                    if (pte_trans.fault) {
                        return false;
                    }
                    goto restart_5;
                }
                if (hlat && (pte & PG_HLAT_RESTART_MASK)) {
                    /* 256 TB, larger than any page. */
                    hlat_max = 1024 * 1024 * 1024;
                    goto hlat_restart;
                }
                ptep = pte ^ PG_NX_MASK;
            } else {
                pte = top;
                ptep = PG_NX_MASK | PG_USER_MASK | PG_RW_MASK;
            }

            /*
             * Page table level 4
             */
            pte_addr = (pte & addr_mask) + (((addr >> 39) & 0x1ff) << 3);
            if (!ptw_translate(&pte_trans, pte_addr,
                               pg_mode & PG_MODE_LA57 ? pte : top_ref)) {
                return false;
            }
        restart_4:
            pte = ptw_ldq(&pte_trans, ra);
            if (!(pte & PG_PRESENT_MASK)) {
                goto do_fault;
            }
            if (pte & (rsvd_mask | top_rsvd | s_bit)) {
                goto do_fault_rsvd;
            }
            if (!ptw_setl(&pte_trans, pte, PG_ACCESSED_MASK)) {
                if (pte_trans.fault) {
                    return false;
                }
                goto restart_4;
            }
            if (hlat && (pte & PG_HLAT_RESTART_MASK)) {
                /* 512 GB, larger than any page. */
                hlat_max = 1024 * 1024 * 1024;
                goto hlat_restart;
            }
            ptep &= pte ^ PG_NX_MASK;

            /*
             * Page table level 3
             */
            pte_addr = (pte & addr_mask) + (((addr >> 30) & 0x1ff) << 3);
            if (!ptw_translate(&pte_trans, pte_addr, pte)) {
                return false;
            }
        restart_3_lma:
            pte = ptw_ldq(&pte_trans, ra);
            if (!(pte & PG_PRESENT_MASK)) {
                goto do_fault;
            }
            if ((pte & rsvd_mask) || (!(pte & PG_PSE_MASK) && (pte & s_bit))) {
                goto do_fault_rsvd;
            }
            if (hlat && (pte & PG_HLAT_RESTART_MASK) && (pte & PG_PSE_MASK) &&
                (pte & (1024 * 1024 * 1024 - 1) & PG_ADDRESS_MASK &
                 ~PG_PSE_PAT_MASK)) {
                /* No translation, nor restart, past a reserved bit. */
                goto do_fault_rsvd;
            }
            if (!ptw_setl(&pte_trans, pte, PG_ACCESSED_MASK)) {
                if (pte_trans.fault) {
                    return false;
                }
                goto restart_3_lma;
            }
            if (hlat && (pte & PG_HLAT_RESTART_MASK)) {
                hlat_max = 1024 * 1024 * 1024;
                goto hlat_restart;
            }
            ptep_upper = ptep;
            ptep &= pte ^ PG_NX_MASK;
            if (pte & PG_PSE_MASK) {
                /* 1 GB page */
                page_size = 1024 * 1024 * 1024;
                goto do_check_protect;
            }
        } else
#endif
        {
            /*
             * Page table level 3
             */
            rsvd_mask |= PG_HI_USER_MASK;
            if (in->pdptes) {
                pte = in->pdptes[(addr >> 30) & 3];
            } else {
                pte_addr = (in->cr3 & 0xffffffe0ULL) + ((addr >> 27) & 0x18);
                if (!ptw_translate(&pte_trans, pte_addr, cr3_ref)) {
                    return false;
                }
                pte = ptw_ldq(&pte_trans, ra);
            }
            if (!(pte & PG_PRESENT_MASK)) {
                goto do_fault;
            }
            if (pte & (rsvd_mask | PG_NX_MASK)) {
                goto do_fault_rsvd;
            }
            /* PAE paging's PDPTEs have no accessed flag: bit 5 is reserved. */
            ptep = PG_NX_MASK | PG_USER_MASK | PG_RW_MASK;
        }

        /*
         * Page table level 2
         */
        pte_addr = (pte & addr_mask) + (((addr >> 21) & 0x1ff) << 3);
        if (!ptw_translate(&pte_trans, pte_addr, pte)) {
            return false;
        }
    restart_2_pae:
        pte = ptw_ldq(&pte_trans, ra);
        if (!(pte & PG_PRESENT_MASK)) {
            goto do_fault;
        }
        if ((pte & rsvd_mask) || (!(pte & PG_PSE_MASK) && (pte & s_bit))) {
            goto do_fault_rsvd;
        }
        if (hlat && (pte & PG_HLAT_RESTART_MASK)) {
            if ((pte & PG_PSE_MASK) &&
                (pte & (2048 * 1024 - 1) & PG_ADDRESS_MASK &
                 ~PG_PSE_PAT_MASK)) {
                goto do_fault_rsvd;
            }
            if (!ptw_setl(&pte_trans, pte, PG_ACCESSED_MASK)) {
                if (pte_trans.fault) {
                    return false;
                }
                goto restart_2_pae;
            }
            hlat_max = 2048 * 1024;
            goto hlat_restart;
        }
        ptep_upper = ptep;
        if (pte & PG_PSE_MASK) {
            /* 2 MB page */
            page_size = 2048 * 1024;
            ptep &= pte ^ PG_NX_MASK;
            goto do_check_protect;
        }
        if (!ptw_setl(&pte_trans, pte, PG_ACCESSED_MASK)) {
            if (pte_trans.fault) {
                return false;
            }
            goto restart_2_pae;
        }
        ptep &= pte ^ PG_NX_MASK;

        /*
         * Page table level 1
         */
        pte_addr = (pte & addr_mask) + (((addr >> 12) & 0x1ff) << 3);
        if (!ptw_translate(&pte_trans, pte_addr, pte)) {
            return false;
        }
    restart_1_pae:
        pte = ptw_ldq(&pte_trans, ra);
        if (!(pte & PG_PRESENT_MASK)) {
            goto do_fault;
        }
        if (pte & rsvd_mask) {
            goto do_fault_rsvd;
        }
        if (hlat && (pte & PG_HLAT_RESTART_MASK)) {
            if (!ptw_setl(&pte_trans, pte, PG_ACCESSED_MASK)) {
                if (pte_trans.fault) {
                    return false;
                }
                goto restart_1_pae;
            }
            hlat_max = 4096;
            goto hlat_restart;
        }
        /* combine pde and pte nx, user and rw protections */
        ptep_upper = ptep;
        ptep &= pte ^ PG_NX_MASK;
        page_size = 4096;
    } else if (pg_mode & PG_MODE_PG) {
        /*
         * Page table level 2
         */
        pte_addr = (in->cr3 & 0xfffff000ULL) + ((addr >> 20) & 0xffc);
        if (!ptw_translate(&pte_trans, pte_addr, cr3_ref)) {
            return false;
        }
    restart_2_nopae:
        pte = ptw_ldl(&pte_trans, ra);
        if (!(pte & PG_PRESENT_MASK)) {
            goto do_fault;
        }
        ptep = pte | PG_NX_MASK;

        /* if PSE bit is set, then we use a 4MB page */
        if ((pte & PG_PSE_MASK) && (pg_mode & PG_MODE_PSE)) {
            page_size = 4096 * 1024;
            /*
             * Bits 20-13 provide bits 39-32 of the address, bit 21 is reserved.
             * Leave bits 20-13 in place for setting accessed/dirty bits below.
             */
            pte = (uint32_t)pte | ((pte & 0x1fe000LL) << (32 - 13));
            rsvd_mask = 0x200000;
            goto do_check_protect_pse36;
        }
        if (!ptw_setl(&pte_trans, pte, PG_ACCESSED_MASK)) {
            if (pte_trans.fault) {
                return false;
            }
            goto restart_2_nopae;
        }

        /*
         * Page table level 1
         */
        pte_addr = (pte & ~0xfffu) + ((addr >> 10) & 0xffc);
        if (!ptw_translate(&pte_trans, pte_addr, pte)) {
            return false;
        }
        pte = ptw_ldl(&pte_trans, ra);
        if (!(pte & PG_PRESENT_MASK)) {
            goto do_fault;
        }
        /* combine pde and pte user and rw protections */
        ptep_upper = ptep;
        ptep &= pte | PG_NX_MASK;
        page_size = 4096;
        rsvd_mask = 0;
    } else {
        /*
         * No paging (real mode), let's tentatively resolve the address as 1:1
         * here, but conditionally still perform an NPT walk on it later.
         */
        page_size = 0x40000000;
        paddr = in->addr;
        prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        /* Without paging, a user-mode, read/write, executable page. */
        ptep = PG_USER_MASK | PG_RW_MASK;
        priv = true;
        goto stage2;
    }

do_check_protect:
    rsvd_mask |= (page_size - 1) & PG_ADDRESS_MASK & ~PG_PSE_PAT_MASK;
do_check_protect_pse36:
    if (pte & rsvd_mask) {
        goto do_fault_rsvd;
    }
    ptep ^= PG_NX_MASK;

    prot = 0;
    if (in->sss) {
        /*
         * Under SSSCheck, a nested page is a supervisor shadow-stack page
         * where its leaf entry has NX set and U/S clear and every other
         * entry R/W set; guest supervisor shadow-stack accesses reach only
         * such pages, and write them whatever the leaf's R/W (AMD64
         * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46,
         * 15.25.15).
         */
        if (!(pte & PG_NX_MASK) || (pte & PG_USER_MASK) ||
            !(ptep_upper & PG_RW_MASK)) {
            goto do_fault_protect;
        }
        prot = PAGE_READ | PAGE_WRITE;
        goto do_check_pk;
    }

    /* can the page can be put in the TLB?  prot will tell us */
    if (is_user && !(ptep & PG_USER_MASK)) {
        goto do_fault_protect;
    }

    if (in->paging_write) {
        /*
         * Paging-Write's access type needs R/W in the entries above the
         * leaf and PW in the leaf (AMD64 Architecture Programmer's Manual
         * Volume 2, 24593 rev. 3.46, 15.25.6.2).
         */
        if (!(ptep_upper & PG_RW_MASK) || !(pte & PG_NPT_PW_MASK)) {
            goto do_fault_protect;
        }
        prot = PAGE_READ | PAGE_WRITE;
    } else if (ss) {
        /*
         * Shadow-stack accesses reach only shadow-stack pages of their own
         * mode: read-only and dirty in the entry that maps the page,
         * writable in every other one (Intel SDM 325462-093 Vol. 3A, 5.6.1).
         */
        if ((pte & (PG_RW_MASK | PG_DIRTY_MASK)) != PG_DIRTY_MASK ||
            !(ptep_upper & PG_RW_MASK) ||
            (!is_user && (ptep & PG_USER_MASK))) {
            goto do_fault_protect;
        }
        prot = PAGE_READ | PAGE_WRITE;
    } else if (!is_mmu_index_smap(in->mmu_idx) || !(ptep & PG_USER_MASK)) {
        prot |= PAGE_READ;
        if ((ptep & PG_RW_MASK) || !(is_user || (pg_mode & PG_MODE_WP))) {
            prot |= PAGE_WRITE;
        }
    }
    if (!ss && !(ptep & PG_NX_MASK) &&
        (is_user ||
         !((pg_mode & PG_MODE_SMEP) && (ptep & PG_USER_MASK)))) {
        prot |= PAGE_EXEC;
    }

do_check_pk:
    if (ptep & PG_USER_MASK) {
        pkr = pg_mode & PG_MODE_PKE ? env->pkru : 0;
    } else {
        pkr = pg_mode & PG_MODE_PKS ? env->pkrs : 0;
    }
    if (pkr) {
        uint32_t pk = (pte & PG_PKRU_MASK) >> PG_PKRU_BIT;
        uint32_t pkr_ad = (pkr >> pk * 2) & 1;
        uint32_t pkr_wd = (pkr >> pk * 2) & 2;
        uint32_t pkr_prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;

        if (pkr_ad) {
            pkr_prot &= ~(PAGE_READ | PAGE_WRITE);
        } else if (pkr_wd && (is_user || (pg_mode & PG_MODE_WP))) {
            pkr_prot &= ~PAGE_WRITE;
        }
        if ((pkr_prot & (1 << access_type)) == 0) {
            goto do_fault_pk_protect;
        }
        prot &= pkr_prot;
    }

    if (pte & s_bit) {
        prot &= ~PAGE_EXEC;
    }

    if ((prot & (1 << access_type)) == 0) {
        goto do_fault_protect;
    }

    /* yes, it can! */
    {
        uint32_t set = PG_ACCESSED_MASK;
        bool pml;

        if (access_type == MMU_DATA_STORE) {
            set |= PG_DIRTY_MASK;
        } else if (!(pte & PG_DIRTY_MASK)) {
            /*
             * Only set write access if already dirty...
             * otherwise wait for dirty access.
             */
            prot &= ~PAGE_WRITE;
        }
        pml = (pg_mode & PG_MODE_PML) && (set & ~pte & PG_DIRTY_MASK);
        if (pml && !svm_pml_room(env)) {
            env->svm_pml_full = true;
            *err = (TranslateFault){ .stage2 = S2_GPA, .cr2 = addr };
            return false;
        }
        if (!ptw_setl(&pte_trans, pte, set)) {
            if (pte_trans.fault) {
                return false;
            }
            /*
             * We can arrive here from any of 3 levels and 2 formats.
             * The only safe thing is to restart the entire lookup.
             */
            goto restart_all;
        }
        if (pml) {
            svm_pml_log(env, addr);
        }
    }

    /* merge offset within page */
    paddr = (pte & addr_mask & ~(page_size - 1)) | (addr & (page_size - 1));
    priv = (pte & env->coco.c_bit) || !(pg_mode & PG_MODE_PAE) ||
           access_type == MMU_INST_FETCH;
    wb = pat_wb(env, in->pat, pte, page_size);
    if (hlat_max && page_size > hlat_max) {
        page_size = hlat_max;
    }
 stage2:

    /*
     * Note that NPT is walked (for both paging structures and final guest
     * addresses) using the address with the A20 bit set.
     */
    if (in->ptw_idx != MMU_PHYS_IDX) {
        CPUTLBEntryFull *full, sss_full;
        int flags, nested_page_size;
        int idx = in->ptw_idx;
        bool translated;

        /*
         * A linear address is user-mode where every paging-structure entry
         * has U/S set, or without paging (Intel SDM 325462-093 Vol. 3C,
         * 31.3.3.2).
         */
        if (x86_vmx_ept_mbec(env) && !(ptep & PG_USER_MASK)) {
            idx = mmu_index_nested(mmu_index_set(idx), true);
        }
        if (unlikely(ss && !is_user && x86_vmx_ept_sss(env))) {
            /*
             * Under supervisor shadow-stack control, EPT allows supervisor
             * shadow-stack accesses apart (Intel SDM 325462-093 Vol. 3C,
             * 31.3.3.2): EPT is walked for them, the shadow-stack index's
             * TLB keeping the outcome where the nested ones keep others'.
             */
            hwaddr hpa;
            int nested_prot, memtype;

            full = &sss_full;
            translated = x86_vmx_ept_translate(env, paddr, access_type, true,
                                               true, &hpa, &nested_prot,
                                               &nested_page_size, &memtype);
            full->prot = nested_prot;
            full->phys_addr = hpa & ~(hwaddr)(nested_page_size - 1);
            full->lg_page_size = ctz32(nested_page_size);
            full->extra.x86.wb = (memtype & 7) == 6;
            full->extra.x86.mtrr = false;
            full->extra.x86.ipat = memtype & 8;
        } else if (unlikely(ss && !is_user && !env->vmx.nonroot &&
                            (env->nested_pg_mode & PG_MODE_SSS))) {
            /*
             * So does SSSCheck with guest supervisor shadow-stack accesses,
             * which take supervisor shadow-stack pages that the nested TLB,
             * filled by other accesses, would not hold.
             */
            TranslateParams sss_in = {
                .addr = paddr,
                .access_type = access_type,
                .sss = true,
            };
            TranslateResult sss_out;
            TranslateFault sss_err;

            npt_params(env, true, &sss_in);
            full = &sss_full;
            translated = mmu_translate(env, &sss_in, &sss_out, &sss_err, ra);
            if (translated) {
                full->prot = sss_out.prot;
                full->phys_addr = sss_out.paddr &
                                  ~(hwaddr)(sss_out.page_size - 1);
                full->lg_page_size = ctz32(sss_out.page_size);
                full->extra.x86.wb = sss_out.wb;
                full->extra.x86.mtrr = sss_out.mtrr;
                full->extra.x86.ipat = sss_out.ipat;
            } else {
                env->error_code = sss_err.error_code;
                env->svm_npf_bits = sss_err.npf_bits;
            }
        } else {
            flags = probe_access_full_mmu(env, paddr, 0, access_type,
                                          idx, &pte_trans.haddr, &full);
            translated = !(flags & TLB_INVALID_MASK);
        }
        if (unlikely(!translated)) {
            x86_vmx_ept_guest_page(env, ptep, ss);
            /*
             * A nested page fault that a shadow-stack access causes sets
             * EXITINFO1's SS bit (AMD64 Architecture Programmer's Manual
             * Volume 2, 24593 rev. 3.46, 15.25.7).
             */
            *err = (TranslateFault){
                .error_code = env->error_code |
                              (ss && !env->vmx.nonroot ? PG_ERROR_SS_MASK : 0),
                .cr2 = paddr,
                .stage2 = S2_GPA,
                .npf_bits = env->svm_npf_bits,
            };
            return false;
        }
        /*
         * Guest-paging verification: a page whose EPT leaf has bit 57 set
         * is reached only through guest paging structures whose EPT leaves
         * have bit 58 set, else an EPT violation with bit 15 of its
         * qualification (Intel SDM 325462-093 Vol. 3C, 31.3.3.2 and
         * 31.3.3.3).
         */
        if (unlikely(env->vmx.nonroot && !pte_trans.tables_pw &&
                     x86_vmx_guest_paging_verify(env))) {
            hwaddr gpv_hpa;
            int gpv_prot, gpv_size, gpv_memtype;

            if (x86_vmx_ept_translate(env, paddr, access_type, !is_user, ss,
                                      &gpv_hpa, &gpv_prot, &gpv_size,
                                      &gpv_memtype) &&
                (env->vmx.ept_leaf & PG_NPT_VPW_MASK)) {
                env->vmx.ept_qual =
                    (access_type == MMU_DATA_STORE ? 2 :
                     access_type == MMU_INST_FETCH ? 4 : 1) |
                    (gpv_prot & PAGE_READ ? 1 << 3 : 0) |
                    (gpv_prot & PAGE_WRITE ? 1 << 4 : 0) |
                    (gpv_prot & PAGE_EXEC ? 1 << 5 : 0) | 1 << 15;
                *err = (TranslateFault){
                    .cr2 = paddr,
                    .stage2 = S2_GPA,
                };
                return false;
            }
        }
        /*
         * Under Verify Paging-Write, a page whose nested leaf has VPW set
         * is reached only through guest tables whose nested leaves have PW
         * set (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev.
         * 3.46, 15.25.6.3).
         */
        if (unlikely(!env->vmx.nonroot && !pte_trans.tables_pw &&
                     (env->nested_pg_mode & PG_MODE_VPW))) {
            TranslateParams vpw_in = {
                .addr = paddr,
                .access_type = access_type,
            };
            TranslateResult vpw_out;
            TranslateFault vpw_err;

            if (npt_translate(env, &vpw_in, &vpw_out, &vpw_err, ra) &&
                (vpw_out.leaf & PG_NPT_VPW_MASK)) {
                *err = (TranslateFault){
                    .error_code = PG_ERROR_P_MASK | PG_ERROR_U_MASK |
                                  (access_type == MMU_DATA_STORE ?
                                   PG_ERROR_W_MASK : 0) |
                                  (access_type == MMU_INST_FETCH ?
                                   PG_ERROR_I_D_MASK : 0),
                    .cr2 = paddr,
                    .stage2 = S2_GPA,
                    .npf_bits = SVM_NPTEXIT_VPW,
                };
                return false;
            }
        }

        /* Merge stage1 & stage2 protection bits. */
        prot &= full->prot;

        /*
         * Under EPT, the page's memory type is EPT's, combined with the PAT
         * type unless the EPT entry ignores the PAT, and the MTRRs do not
         * apply (Intel SDM 325462-093 Vol. 3C, 31.3.7.2); under nested
         * paging, the guest's and the host's PAT types combine, and the
         * MTRRs apply to the system physical address (AMD64 Architecture
         * Programmer's Manual Volume 2, 24593 rev. 3.46, 15.25.9). Either
         * way, the page is WB only where every part is.
         */
        if (full->extra.x86.mtrr) {
            wb &= full->extra.x86.wb;
        } else {
            wb = full->extra.x86.wb && (full->extra.x86.ipat || wb);
            mtrr = false;
        }

        /* Re-verify resulting protection. */
        if ((prot & (1 << access_type)) == 0) {
            goto do_fault_protect;
        }

        /*
         * xAVIC sends the guest's data accesses to its vAPIC page, which
         * the nested page table must map, to the backing page instead
         * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev.
         * 3.45, 15.29.3): to the AVIC address space's page.
         */
        if (unlikely(env->svm_avic) && !env->svm_x2avic &&
            access_type != MMU_INST_FETCH &&
            (paddr & TARGET_PAGE_MASK) == env->svm_avic_bar) {
            out->paddr = paddr & ~TARGET_PAGE_MASK;
            out->prot = prot & ~PAGE_EXEC;
            out->page_size = TARGET_PAGE_SIZE;
            out->avic = true;
            out->wb = wb && (!mtrr || x86_mtrr_wb(env, full->phys_addr));
            out->mtrr = false;
            out->ipat = false;
            return true;
        }

        /* Merge stage1 & stage2 addresses to final physical address. */
        nested_page_size = 1 << full->lg_page_size;
        paddr = (full->phys_addr & ~(nested_page_size - 1))
              | (paddr & (nested_page_size - 1));

        /*
         * Use the larger of stage1 & stage2 page sizes, so that
         * invalidation works; but a stage2 entry smaller than a page,
         * for sub-page write permissions, is checked at every access,
         * and so is the whole translation.
         */
        if (nested_page_size > page_size ||
            nested_page_size < TARGET_PAGE_SIZE) {
            page_size = nested_page_size;
        }
    }

    out->paddr = paddr & x86_get_a20_mask(env);
    out->prot = prot;
    out->page_size = page_size;
    out->leaf = pte;
    out->wb = wb;
    out->mtrr = mtrr;
    out->ipat = false;
    out->priv = priv;
    return true;

 hlat_restart:
    /*
     * The restarted walk's guest paging structures alone matter to
     * guest-paging verification (Intel SDM 325462-093 Vol. 3C, 31.3.3.2).
     */
    hlat = false;
    pte_trans.tables_pw = true;
    goto restart_all;

 do_fault_rsvd:
    /* Only present entries can have reserved bits set. */
    error_code = PG_ERROR_RSVD_MASK | PG_ERROR_P_MASK;
    /*
     * Bit 7 says that HLAT paging had no translation (Intel SDM
     * 325462-093 Vol. 3A, 5.7).
     */
    if (hlat) {
        error_code |= PG_ERROR_HLAT_MASK;
    }
    goto do_fault_cont;
 do_fault_protect:
    error_code = PG_ERROR_P_MASK;
    /*
     * Under SSSCheck, a nested page fault on a supervisor shadow-stack page
     * says so in bit 37 of EXITINFO1 (AMD64 Architecture Programmer's
     * Manual Volume 2, 24593 rev. 3.46, 15.25.6).
     */
    if ((pg_mode & PG_MODE_SSS) && (pte & PG_NX_MASK) &&
        !(pte & PG_USER_MASK) && (ptep_upper & PG_RW_MASK)) {
        npf_bits = SVM_NPTEXIT_SSS;
    }
    goto do_fault_cont;
 do_fault_pk_protect:
    assert(access_type != MMU_INST_FETCH);
    error_code = PG_ERROR_PK_MASK | PG_ERROR_P_MASK;
    goto do_fault_cont;
 do_fault:
    error_code = hlat ? PG_ERROR_HLAT_MASK : 0;
 do_fault_cont:
    if (is_user) {
        error_code |= PG_ERROR_U_MASK;
    }
    if (ss) {
        error_code |= PG_ERROR_SS_MASK;
    }
    switch (access_type) {
    case MMU_DATA_LOAD:
        break;
    case MMU_DATA_STORE:
        error_code |= PG_ERROR_W_MASK;
        break;
    case MMU_INST_FETCH:
        if (pg_mode & (PG_MODE_NXE | PG_MODE_SMEP | PG_MODE_NESTED_SMEP)) {
            error_code |= PG_ERROR_I_D_MASK;
        }
        break;
    }
    *err = (TranslateFault){
        .exception_index = EXCP0E_PAGE,
        .error_code = error_code,
        .cr2 = addr,
        .npf_bits = npf_bits,
    };
    return false;
}

/* A nested walk of its own, outside the nested TLB, at IN's address. */
static bool npt_translate(CPUX86State *env, TranslateParams *in,
                          TranslateResult *out, TranslateFault *err,
                          uint64_t ra)
{
    npt_params(env, false, in);
    return mmu_translate(env, in, out, err, ra);
}

static G_NORETURN void raise_stage2(CPUX86State *env, TranslateFault *err,
                                    vaddr linear, uintptr_t retaddr)
{
    uint64_t exit_info_1 = err->error_code;

    if (env->vmx.nonroot) {
        x86_vmx_ept_exit(env, err->cr2, linear, err->stage2 == S2_GPA,
                         retaddr);
    }
    if (env->svm_pml_full) {
        cpu_vmexit(env, SVM_EXIT_PML_FULL, 0, retaddr);
    }

    exit_info_1 |= err->npf_bits;
    switch (err->stage2) {
    case S2_GPT:
        exit_info_1 |= SVM_NPTEXIT_GPT;
        break;
    case S2_GPA:
        exit_info_1 |= SVM_NPTEXIT_GPA;
        break;
    default:
        g_assert_not_reached();
    }

    x86_stq_phys(env_cpu(env),
                 env->vm_vmcb + offsetof(struct vmcb, control.exit_info_2),
                 err->cr2);
    cpu_vmexit(env, SVM_EXIT_NPF, exit_info_1, retaddr);
}

/*
 * Linear-address-space separation, in IA-32e mode with CR4.LASS (Intel SDM
 * 325462-093 Vol. 3A, 4.3.2): user accesses fault in the upper half, which
 * bit 63 picks, supervisor fetches in the lower half, and supervisor data
 * accesses there where SMAP applies to them, as it does to supervisor
 * shadow-stack accesses; addresses of 32 bits are in the lower half. The
 * fault is #GP(0), also for stack accesses, where it should be #SS(0).
 */
static bool lass_violation(CPUX86State *env, vaddr addr,
                           MMUAccessType access_type, int mmu_idx)
{
    bool upper = addr >> 63;

    if (is_mmu_index_user(mmu_idx)) {
        return upper;
    }
    if (upper) {
        return false;
    }
    if (access_type == MMU_INST_FETCH) {
        return true;
    }
    return is_mmu_index_ss(mmu_idx) ? !!(env->cr[4] & CR4_SMAP_MASK)
                                    : is_mmu_index_smap(mmu_idx);
}

static bool get_physical_address(CPUX86State *env, vaddr addr,
                                 MMUAccessType access_type, int mmu_idx,
                                 TranslateResult *out, TranslateFault *err,
                                 bool implicit_locks, uint64_t ra)
{
    TranslateParams in = {};
    bool use_stage2 = env->hflags2 & HF2_NPT_MASK;

    out->avic = false;
    in.addr = addr;
    in.access_type = access_type;

    switch (is_mmu_index_nested(mmu_idx) ? MMU_NESTED_IDX : mmu_idx) {
    case MMU_PHYS_IDX:
        break;

    case MMU_NESTED_IDX:
        if (x86_vmx_ept_active(env)) {
            hwaddr hpa;
            int memtype;

            if (!x86_vmx_ept_translate(env, addr, access_type,
                                       is_mmu_index_nested_sup(mmu_idx), false,
                                       &hpa, &out->prot, &out->page_size,
                                       &memtype)) {
                *err = (TranslateFault){ .stage2 = S2_GPA, .cr2 = addr };
                return false;
            }
            out->paddr = hpa;
            out->wb = (memtype & 7) == 6;
            out->mtrr = false;
            out->ipat = memtype & 8;
            return true;
        }
        if (likely(use_stage2)) {
            npt_params(env, is_mmu_index_nested_sup(mmu_idx), &in);
            if (!mmu_translate(env, &in, out, err, ra)) {
                err->stage2 = S2_GPA;
                return false;
            }
            return true;
        }
        break;

    default:
        /* Shadow-stack addresses are 32-bit ones outside IA-32e mode. */
        if (is_mmu_index_ss(mmu_idx) ? !(env->hflags & HF_LMA_MASK)
                                     : is_mmu_index_32(mmu_idx)) {
            addr = (uint32_t)addr;
        }

        if (likely(env->cr[0] & CR0_PG_MASK || use_stage2)) {
            in.cr3 = env->cr[3];
            in.pdptes = env->pdptrs_valid ? env->pdptrs : NULL;
            /* Under nested paging, the guest's PAT is G_PAT. */
            in.pat = use_stage2 && !env->vmx.nonroot ? env->svm_gpat
                                                     : env->pat;
            in.pcide = (env->hflags & HF_LMA_MASK) &&
                       (env->cr[4] & CR4_PCIDE_MASK);
            in.implicit_locks = implicit_locks;
            in.mmu_idx = mmu_idx;
            in.ptw_idx = MMU_PHYS_IDX;
            if (use_stage2) {
                in.ptw_idx = mmu_index_nested(mmu_index_set(mmu_idx),
                                              (env->nested_pg_mode &
                                               PG_MODE_GMET) &&
                                              !is_mmu_index_user(mmu_idx));
            }
            in.pg_mode = get_pg_mode(env);

            if (in.pg_mode & PG_MODE_LMA) {
                /* test virtual address sign extension */
                int shift = in.pg_mode & PG_MODE_LA57 ? 56 : 47;
                int64_t sext = (int64_t)addr >> shift;
                if (sext != 0 && sext != -1) {
                    *err = (TranslateFault){
                        .exception_index = EXCP0D_GPF,
                        /* non-canonical #GP doesn't change CR2 */
                        .cr2 = env->cr[2],
                    };
                    return false;
                }
                if ((env->cr[4] & CR4_LASS_MASK) &&
                    lass_violation(env, addr, access_type, mmu_idx)) {
                    *err = (TranslateFault){
                        .exception_index = EXCP0D_GPF,
                        .cr2 = env->cr[2],
                    };
                    return false;
                }
                if (env->vmx.nonroot) {
                    in.hlat = x86_vmx_hlat(env, addr, &in.hlatp);
                } else if (env->svm_gaat &&
                           (!env->svm_gaat_prefix || addr >> 63)) {
                    /*
                     * GAAT paging, from GAATP, for every address with a
                     * prefix width of 0, else those with bit 63 set
                     * (AMD64 Architecture Programmer's Manual Volume 2,
                     * 24593 rev. 3.46, 15.40.1).
                     */
                    in.hlat = true;
                    in.hlatp = env->svm_gaatp;
                }
            }
            return mmu_translate(env, &in, out, err, ra);
        }
        break;
    }

    /* No translation needed: a confidential guest's walks are private too. */
    out->priv = true;
    out->paddr = addr & x86_get_a20_mask(env);
    out->prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
    out->page_size = TARGET_PAGE_SIZE;
    out->wb = true;
    out->mtrr = true;
    out->ipat = false;
    return true;
}

/*
 * Decode assists: up to 15 bytes at the guest's CS:RIP for a nested or
 * intercepted page fault of a data access, fewer where fetching them faults,
 * none for a fetch's (AMD64 Architecture Programmer's Manual Volume 2, 24593
 * rev. 3.45, 15.8.4).
 */
static void svm_fetch_insn_bytes(CPUX86State *env, MMUAccessType access_type,
                                 uintptr_t retaddr)
{
    CPUState *cs = env_cpu(env);
    target_ulong page = -1;
    hwaddr frame = 0;
    int mmu_idx;
    int n;

    if (!(env->features[FEAT_SVM] & CPUID_SVM_DECODEASSIST)) {
        return;
    }
    env->svm_insn_fetched = 0;
    env->svm_insn_bytes_valid = true;
    if (access_type == MMU_INST_FETCH) {
        return;
    }

    cpu_restore_state(cs, retaddr);
    mmu_idx = cpu_mmu_index(cs, true);
    for (n = 0; n < sizeof(env->svm_insn_bytes); n++) {
        target_ulong eip = env->eip + n;
        target_ulong addr;

        if (env->hflags & HF_CS64_MASK) {
            addr = env->segs[R_CS].base + eip;
        } else {
            /* 32 bits wide in a 16-bit code segment too: svm_next_rip(). */
            eip = (uint32_t)eip;
            if (eip > env->segs[R_CS].limit) {
                break;
            }
            addr = (uint32_t)(env->segs[R_CS].base + eip);
        }
        if ((addr & TARGET_PAGE_MASK) != page) {
            TranslateResult out;
            TranslateFault err;

            if (!get_physical_address(env, addr, MMU_INST_FETCH, mmu_idx,
                                      &out, &err, false, 0)) {
                break;
            }
            page = addr & TARGET_PAGE_MASK;
            frame = out.paddr & TARGET_PAGE_MASK;
        }
        env->svm_insn_bytes[n] = x86_ldub_phys(cs, frame |
                                               (addr & ~TARGET_PAGE_MASK));
    }
    env->svm_insn_fetched = n;
}

/*
 * A guest context entered keeps the set of MMU indexes that holds its
 * translations, emptied where FLUSH asks for it or what they were made
 * under changed, else takes the set least recently entered, emptied: a
 * processor keeps the translations of several ASIDs or VPIDs (AMD64
 * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.16; Intel
 * SDM 325462-093 Vol. 3C, 31.1).
 */
void x86_guest_tlb_enter(CPUX86State *env, const X86GuestTLBTag *tag,
                         bool flush)
{
    int set = -1;

    for (int i = 0; i < MMU_GUEST_SETS; i++) {
        if (env->guest_tlb_valid[i] && env->guest_tlb[i].id == tag->id) {
            set = i;
        }
    }
    if (set < 0) {
        set = 0;
        for (int i = 1; i < MMU_GUEST_SETS; i++) {
            if (env->guest_tlb_used[i] < env->guest_tlb_used[set]) {
                set = i;
            }
        }
        flush = true;
    } else if (memcmp(&env->guest_tlb[set], tag, sizeof(*tag))) {
        flush = true;
    }
    if (flush) {
        tlb_flush_by_mmuidx(env_cpu(env), MMU_GUEST_SET_MAP(set) |
                                          MMU_NESTED_SET_MAP(set));
    }
    env->guest_tlb[set] = *tag;
    env->guest_tlb_valid[set] = true;
    env->guest_tlb_used[set] = ++env->guest_tlb_clock;
    env->hflags = (env->hflags & ~HF_TLB_SET_MASK) |
                  (set ? HF_TLB_SET_MASK : 0);
}

X86GuestTLBTag *x86_guest_tlb_current(CPUX86State *env)
{
    return &env->guest_tlb[x86_guest_set(env)];
}

void x86_guest_tlb_forget(CPUX86State *env)
{
    memset(env->guest_tlb_valid, 0, sizeof(env->guest_tlb_valid));
}

/*
 * A confidential guest's access that its page tables allow, before the TLB
 * takes the translation: false where it goes no further, for a probe.
 */
static bool coco_tlb_fill(CPUX86State *env, TranslateResult *out,
                          MemTxAttrs *attrs, vaddr addr,
                          MMUAccessType access_type, int mmu_idx, bool probe,
                          bool translate, uintptr_t retaddr)
{
    X86CocoAccess a = {
        .gpa = out->paddr & ~env->coco.s_bit,
        .type = access_type,
        .priv = env->coco.s_bit ? !(out->paddr & env->coco.s_bit) : out->priv,
        .user = is_mmu_index_user(mmu_idx),
        .sss = is_mmu_index_ss(mmu_idx) && !is_mmu_index_user(mmu_idx),
        .secure = attrs->secure,
        .probe = probe,
        .prot = out->prot,
    };
    X86CocoResult r;

    if (env->coco.vtom_on && access_type != MMU_INST_FETCH &&
        mmu_idx != MMU_PHYS_IDX) {
        /* The page's address tells rather than the C-bit (15.36.8). */
        a.priv = a.gpa < env->coco.vtom;
        a.gpa = a.priv ? a.gpa : x86_coco_vtom_gpa(a.gpa);
    }
    if (unlikely(translate)) {
        env->coco.translated_gpa = a.gpa;
        env->coco.translated_priv = a.priv;
        return false;
    }
    if ((env->coco.features & SVM_SEV_FEAT_VMPL_SSS) && !a.priv &&
        is_mmu_index_ss(mmu_idx)) {
        /* VmplSSS wants shadow stacks in private memory (15.36.7). */
        if (probe) {
            return false;
        }
        env->cr[2] = addr;
        raise_exception_err_ra(env, EXCP0E_PAGE,
                               PG_ERROR_P_MASK | PG_ERROR_RSVD_MASK |
                               PG_ERROR_SS_MASK |
                               (access_type == MMU_DATA_STORE ?
                                PG_ERROR_W_MASK : 0) |
                               (a.user ? PG_ERROR_U_MASK : 0), retaddr);
    }
    r = coco_mem_access(env, &a);
    if (r == COCO_ACCESS_CONVERT && !probe) {
        const char *how = mmu_idx == MMU_PHYS_IDX ? "a page table walk" :
                          access_type == MMU_INST_FETCH ? "a fetch" :
                          access_type == MMU_DATA_STORE ? "a write" : "a read";

        /*
         * The hypervisor hands the page over for the access, as the memory
         * fault that KVM gives to its user has Nephrite do; and SEV's page,
         * which has both views, changes to the access's.
         */
        x86_coco_implicit_convert(env, a.gpa, a.priv, how, retaddr);
        r = coco_mem_access(env, &a);
    }

    attrs->confidential = a.attrs.confidential;
    attrs->cc_cross = a.attrs.cc_cross;
    out->paddr = a.gpa;
    out->prot = a.prot;
    if (r == COCO_ACCESS_OK) {
        return true;
    }
    if ((r == COCO_ACCESS_MMIO || r == COCO_ACCESS_ROM) &&
        env->coco.type == X86_COCO_SEV) {
        if (!probe && mmu_idx != MMU_PHYS_IDX &&
            access_type != MMU_INST_FETCH) {
            x86_sev_emulate_access(env, addr, access_type == MMU_DATA_STORE,
                                   retaddr);
            /* The next access is another one to emulate. */
            out->page_size = 1;
        }
        return true;
    }
    if (mmu_idx == MMU_PHYS_IDX) {
        /*
         * A walk's access to a paging structure: it finds nothing there, and
         * the walk's own access faults once the walk has ended.
         */
        if (!env->coco.walk_fault) {
            env->coco.walk_fault = true;
            env->coco.walk_result = r;
            env->coco.walk_gpa = a.gpa;
            env->coco.walk_priv = a.priv;
        }
        attrs->cc_cross = true;
        return true;
    }
    if (probe) {
        return false;
    }
    x86_coco_access_fault(env, &a, r, addr, retaddr);
}

bool x86_cpu_tlb_fill(CPUState *cs, vaddr addr, int size,
                      MMUAccessType access_type, int mmu_idx,
                      bool probe, uintptr_t retaddr)
{
    CPUX86State *env = cpu_env(cs);
    TranslateResult out;
    TranslateFault err;
    bool ok, translate = false;

    /*
     * x86_coco_translate() asks this fill alone, which a fault can end
     * without a return to it; the walk's own fills are not the ones it asks.
     */
    if (unlikely(env->coco.translate) && mmu_idx != MMU_PHYS_IDX) {
        env->coco.translate = false;
        translate = true;
    }

    /*
     * The size of a guest access, which sub-page write permissions check
     * a sub-page at a time; its stage-2 probes leave it.
     */
    if (!is_mmu_index_nested(mmu_idx)) {
        env->vmx.spp_size = size;
    }
    ok = get_physical_address(env, addr, access_type, mmu_idx, &out, &err,
                              !probe, retaddr);
    if (!is_mmu_index_nested(mmu_idx)) {
        env->vmx.spp_size = 0;
    }
    if (unlikely(env->coco.walk_fault) && mmu_idx != MMU_PHYS_IDX) {
        X86CocoAccess a = {
            .gpa = env->coco.walk_gpa,
            .type = MMU_DATA_LOAD,
            .priv = env->coco.walk_priv,
        };

        env->coco.walk_fault = false;
        tlb_flush_by_mmuidx(cs, 1 << MMU_PHYS_IDX);
        if (probe) {
            return false;
        }
        x86_coco_access_fault(env, &a, env->coco.walk_result, addr, retaddr);
    }
    if (ok) {
        MemTxAttrs attrs = cpu_get_mem_attrs(env);
        hwaddr pa = out.paddr;
        CPUTLBEntryFull full;

        /*
         * Linear accesses to VMX's APIC-access page (Intel SDM 325462-093
         * Vol. 3C, 32.4): fetches exit, data accesses go to the AVIC
         * address space's page, where VMX virtualizes them or exits.
         */
        if (unlikely(env->vmx.nonroot) &&
            ((1 << mmu_idx) & MMU_GUEST_IDX_MAP) &&
            (out.paddr & TARGET_PAGE_MASK) == env->vmx.apic_access) {
            if (access_type == MMU_INST_FETCH) {
                if (probe) {
                    return false;
                }
                x86_vmx_apic_fetch_exit(env, addr, retaddr);
            }
            out.paddr &= ~TARGET_PAGE_MASK;
            out.prot &= ~PAGE_EXEC;
            out.page_size = TARGET_PAGE_SIZE;
            out.avic = true;
        }
        /*
         * Where software moved the local APIC's registers (Intel SDM
         * 325462-093 Vol. 3A, 13.4.5), this CPU's data accesses to their
         * page go to its own pages' copy of them.
         */
        if (unlikely(env->apic_moved) && !out.avic &&
            access_type != MMU_INST_FETCH &&
            ((1 << mmu_idx) & (MMU_HOST_IDX_MAP | MMU_GUEST_IDX_MAP)) &&
            (out.paddr & TARGET_PAGE_MASK) == env->apic_moved_base) {
            out.paddr = X86_OWN_APIC | (out.paddr & ~TARGET_PAGE_MASK);
            out.prot &= ~PAGE_EXEC;
            out.page_size = TARGET_PAGE_SIZE;
            out.avic = true;
        }
        /* Its accesses to their default base no longer reach them. */
        if (unlikely(env->apic_moved) && !out.avic &&
            access_type != MMU_INST_FETCH &&
            ((1 << mmu_idx) & (MMU_HOST_IDX_MAP | MMU_GUEST_IDX_MAP)) &&
            (out.paddr & TARGET_PAGE_MASK) == APIC_DEFAULT_ADDRESS) {
            out.paddr = X86_OWN_APIC_HOLE | (out.paddr & ~TARGET_PAGE_MASK);
            out.prot &= ~PAGE_EXEC;
            out.page_size = TARGET_PAGE_SIZE;
            out.avic = true;
        }
        attrs.avic = out.avic;
        if (unlikely(env->coco.type) && !out.avic &&
            !coco_tlb_fill(env, &out, &attrs, addr, access_type, mmu_idx,
                           probe, translate, retaddr)) {
            return false;
        }
        if (unlikely(x86_paravisor.shared) && !out.avic) {
            out.paddr = x86_paravisor_gpa(env, out.paddr, probe, retaddr);
        }
        /* Redirected pages keep the memory type of the address they had. */
        if (out.avic && out.mtrr) {
            out.wb = out.wb && x86_mtrr_wb(env, pa);
            out.mtrr = false;
        }
        /*
         * Even if 4MB pages, we map only one 4KB page in the cache to
         * avoid filling it too fast.
         */
        assert(out.prot & (1 << access_type));
        assert(is_power_of_2(out.page_size));
        full = (CPUTLBEntryFull){
            .phys_addr = out.paddr & TARGET_PAGE_MASK,
            .attrs = attrs,
            .prot = out.prot,
            .lg_page_size = ctz64(out.page_size),
            .extra.x86 = {
                .wb = out.wb,
                .mtrr = out.mtrr,
                .ipat = out.ipat,
            },
        };
        tlb_set_page_full(cs, mmu_idx, addr & TARGET_PAGE_MASK, &full);
        return true;
    }

    if (probe) {
        /* This will be used if recursing for stage2 translation. */
        env->error_code = err.error_code;
        env->svm_npf_bits = err.npf_bits;
        return false;
    }

    if (err.stage2 != S2_NONE) {
        if (!env->vmx.nonroot) {
            svm_fetch_insn_bytes(env, access_type, retaddr);
        }
        raise_stage2(env, &err, addr, retaddr);
    }

    /*
     * Where an instruction's data accesses all go through SS, a
     * non-canonical address or a LASS violation raises #SS(0) (Intel SDM
     * 325462-093 Vol. 3A, 4.3.2 and 7.15, Event 12), but not for the
     * shadow stack.
     */
    if (err.exception_index == EXCP0D_GPF && access_type != MMU_INST_FETCH &&
        !is_mmu_index_ss(mmu_idx) && retaddr) {
        uint64_t data[INSN_START_WORDS];

        if (cpu_unwind_state_data(cs, retaddr, data) &&
            (data[2] & X86_INSN_STACK)) {
            err.exception_index = EXCP0C_STACK;
        }
    }

    if (env->intercept_exceptions & (1 << err.exception_index)) {
        /* cr2 is not modified in case of exceptions */
        x86_stq_phys(cs, env->vm_vmcb +
                     offsetof(struct vmcb, control.exit_info_2),
                     err.cr2);
        if (err.exception_index == EXCP0E_PAGE) {
            svm_fetch_insn_bytes(env, access_type, retaddr);
        }
    } else if (env->vmx.nonroot &&
               x86_vmx_exception_exits(env, err.exception_index,
                                       err.error_code)) {
        /* An exiting #PF gives its address in the exit qualification. */
        env->vmx.exception_qual = err.cr2;
    } else {
        env->cr[2] = err.cr2;
    }
    raise_exception_err_ra(env, err.exception_index, err.error_code, retaddr);
}

G_NORETURN void x86_cpu_do_unaligned_access(CPUState *cs, vaddr vaddr,
                                            MMUAccessType access_type,
                                            int mmu_idx, uintptr_t retaddr)
{
    X86CPU *cpu = X86_CPU(cs);
    handle_unaligned_access(&cpu->env, vaddr, access_type, retaddr);
}
