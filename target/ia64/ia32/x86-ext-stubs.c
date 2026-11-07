/*
 * Nephrite's x86 extensions as seen from the IA-32 execution engine.
 *
 * Nephrite's x86 TCG code, which the IA-32 engine imports, adds VMX, SVM
 * decode assists, CET, user interrupts, a PMU, architectural LBRs, bus-lock
 * detection, PAE PDPTE registers and segment limit checks.
 * None of them exists in Itanium's IA-32 system environment: its CPUID
 * offers none of the instructions, its TBs never carry the segment, shadow
 * stack or pending-#DB bits (the TB's cs_base is the 32-bit CS base), and
 * its x86 view is never in VMX non-root or SVM guest mode.  The imported
 * code still names these entry points, so they are defined here: the
 * instructions take an Instruction Intercept, as other IA-32 instructions
 * that IA-64 does not implement do, and the queries report the features
 * absent.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "helper-compat.h"
#include "accel/tcg/cpu-loop.h"
#include "target/i386/tcg/helper-tcg.h"
#include "arch/arch.h"
#include "ia32/ia32.h"

/* A macro, so that GETPC() is the helper's own return into translated code. */
#define ia32_unimplemented(xenv)                                      \
    ia64_ia32_raise_intercept((xenv), IA64_IA32_INTERCEPT_INSTRUCTION, \
                              0, GETPC())

/* XSAVE is not in the IA-32 engine's CPUID; nothing reads the layout. */
ExtSaveArea x86_ext_save_areas[XSAVE_STATE_AREA_COUNT];

G_NORETURN void raise_debug_exception(CPUX86State *xenv, uint32_t payload,
                                      uintptr_t retaddr)
{
    raise_exception_ra(xenv, EXCP01_DB, retaddr);
}

G_NORETURN void raise_trap_instruction(CPUX86State *xenv, int intno,
                                       int next_eip_addend)
{
    raise_interrupt(xenv, intno, next_eip_addend);
}

/* CPUID */
void x86_amd_cpuid_hide(CPUX86State *xenv, uint32_t leaf, uint32_t subleaf,
                        uint32_t *eax, uint32_t *ebx, uint32_t *ecx,
                        uint32_t *edx)
{
}

/* PMU */
bool x86_pmu_enabled(CPUX86State *xenv)
{
    return false;
}

unsigned x86_pmu_bucket(uint32_t hflags)
{
    return 0;
}

bool x86_pmu_rdpmc(CPUX86State *xenv)
{
    return false;
}

void x86_pmu_event_start(CPUX86State *xenv, int is_int)
{
}

void x86_pmu_event_end(CPUX86State *xenv)
{
}

void HELPER(pmu_check)(CPUX86State *xenv)
{
}

/* LA57 is not in the IA-32 engine's CPUID. */
uint32_t cpu_x86_virtual_addr_width(CPUX86State *xenv)
{
    return 48;
}

/* Architectural LBRs are not in the IA-32 engine's CPUID. */
void x86_arch_lbr_event(CPUX86State *xenv, uint64_t from, int start_cpl)
{
}

void HELPER(arch_lbr)(CPUX86State *xenv, target_ulong from, target_ulong to,
                      uint32_t type_cpl)
{
}

/* Bus-lock detection: the x86 view never asks for it. */
bool x86_bus_lock_checks;

void x86_bus_lock_desc(CPUX86State *xenv, target_ulong addr, uint32_t high,
                       uintptr_t ra)
{
}

void HELPER(bus_lock)(CPUX86State *xenv, target_ulong addr, uint32_t size,
                      uint32_t mmu_idx)
{
}

void HELPER(bus_lock_done)(CPUX86State *xenv)
{
}

/*
 * IA-64's own TLB translates IA-32 accesses, so the x86 view never has
 * PAE's PDPTE registers.
 */
bool x86_pdpte_registers(CPUX86State *xenv, uint64_t cr0, uint64_t cr4)
{
    return false;
}

bool x86_read_pdptes(CPUX86State *xenv, uint64_t cr3, uint64_t *pdpte,
                     uintptr_t ra)
{
    return true;
}

void x86_set_pdptes(CPUX86State *xenv, const uint64_t *pdpte)
{
}

/* VMX: the x86 view is never in VMX non-root operation. */
bool x86_vmx_clts(CPUX86State *xenv, uintptr_t ra)
{
    return true;
}

void x86_vmx_task_switch(CPUX86State *xenv, int selector, int source,
                         uintptr_t ra)
{
}

void x86_vmx_event_start(CPUX86State *xenv, int intno, int is_int,
                         int error_code, int is_hw, bool has_error_code)
{
}

void x86_vmx_event_end(CPUX86State *xenv)
{
}

bool x86_vmx_virtual_nmis(CPUX86State *xenv)
{
    return false;
}

bool x86_vmx_rdtscp_allowed(CPUX86State *xenv)
{
    return true;
}

uint64_t x86_vmx_tsc(CPUX86State *xenv, uint64_t tsc)
{
    return tsc;
}

void x86_vmx_tsc_seen(CPUX86State *xenv)
{
}

void x86_vmx_rdrand(CPUX86State *xenv, uint32_t info, uintptr_t ra)
{
}

/* CET: CR4.CET is never set, so neither shadow stacks nor IBT are on. */
void x86_shstk_save_user(CPUX86State *xenv)
{
}

bool x86_shstk_acquire(CPUX86State *xenv, uint64_t addr, uintptr_t ra)
{
    return true;
}

void x86_shstk_release(CPUX86State *xenv, uint64_t addr, uintptr_t ra)
{
}

void x86_shstk_far_call(CPUX86State *xenv, bool to64, uint32_t cs,
                        uint64_t lip, uintptr_t ra)
{
}

void x86_shstk_enter(CPUX86State *xenv, int cpl, int dpl, int ist, bool to64,
                     uint32_t cs, uint64_t lip, uintptr_t ra)
{
}

void x86_shstk_return(CPUX86State *xenv, X86ShstkReturn *r, bool iret,
                      int cpl, int rpl, uint32_t cs, uint64_t lip, bool to64,
                      uintptr_t ra)
{
    memset(r, 0, sizeof(*r));
}

void x86_shstk_return_commit(CPUX86State *xenv, const X86ShstkReturn *r,
                             uintptr_t ra)
{
}

void x86_shstk_task_pop(CPUX86State *xenv, X86ShstkTask *t, uintptr_t ra)
{
    memset(t, 0, sizeof(*t));
}

void x86_shstk_task_push(CPUX86State *xenv, const X86ShstkTask *t,
                         uintptr_t ra)
{
}

void x86_ibt_far(CPUX86State *xenv, int cpl)
{
}

/* User interrupts */
uint8_t x86_uintr_uinv(CPUX86State *xenv)
{
    return 0;
}

void x86_uintr_set_uinv(CPUX86State *xenv, uint8_t uinv)
{
}

void x86_uintr_recognize(CPUX86State *xenv)
{
}

bool x86_uintr_msr_valid(CPUX86State *xenv, uint32_t msr, uint64_t val)
{
    return false;
}

/*
 * Debug, segment-limit and intercept helpers that translated code calls
 * only under TB bits or guest modes the IA-32 engine never has.
 */
void HELPER(movss_step)(CPUX86State *xenv)
{
}

void HELPER(seg_check)(CPUX86State *xenv, uint32_t seg_acc, target_ulong ofs)
{
}

G_NORETURN void HELPER(seg_fault)(CPUX86State *xenv, uint32_t seg_acc)
{
    ia32_unimplemented(xenv);
}

G_NORETURN void HELPER(db_pending)(CPUX86State *xenv)
{
    ia32_unimplemented(xenv);
}

G_NORETURN void HELPER(branch_step)(CPUX86State *xenv)
{
    ia32_unimplemented(xenv);
}

G_NORETURN void HELPER(ibt_missing)(CPUX86State *xenv)
{
    ia32_unimplemented(xenv);
}

G_NORETURN void HELPER(int3)(CPUX86State *xenv, int insn_len)
{
    ia32_unimplemented(xenv);
}

void HELPER(mov_crdr_intercept)(CPUX86State *xenv, uint32_t type,
                                uint64_t info)
{
}

void HELPER(desc_intercept)(CPUX86State *xenv, uint32_t type, uint32_t info,
                            uint64_t eii, target_ulong disp)
{
}

target_ulong HELPER(read_crN)(CPUX86State *xenv, int reg)
{
    ia32_unimplemented(xenv);
}

void HELPER(lmsw)(CPUX86State *xenv, target_ulong t0, int mem)
{
    ia32_unimplemented(xenv);
}

/* Instructions of features the IA-32 engine's CPUID does not offer. */
#define UNIMPLEMENTED(name, ...)                                    \
    void HELPER(name)(CPUX86State *xenv, ##__VA_ARGS__)             \
    {                                                               \
        ia32_unimplemented(xenv);                                   \
    }

#define UNIMPLEMENTED_TL(name, ...)                                 \
    target_ulong HELPER(name)(CPUX86State *xenv, ##__VA_ARGS__)     \
    {                                                               \
        ia32_unimplemented(xenv);                                   \
    }

/* VMX */
UNIMPLEMENTED(vmxon, target_ulong addr, int aflag)
UNIMPLEMENTED(vmxoff)
UNIMPLEMENTED(vmclear, target_ulong addr, int aflag)
UNIMPLEMENTED(vmptrld, target_ulong addr, int aflag)
UNIMPLEMENTED(vmptrst, target_ulong addr, int aflag)
UNIMPLEMENTED_TL(vmread, target_ulong field, target_ulong info)
UNIMPLEMENTED(vmread_mem, target_ulong field, target_ulong addr, int aflag)
UNIMPLEMENTED(vmwrite, target_ulong field, target_ulong val)
UNIMPLEMENTED(vmwrite_mem, target_ulong field, target_ulong addr, int aflag)
UNIMPLEMENTED(vmlaunch, int resume, int aflag)
UNIMPLEMENTED(vmcall)
UNIMPLEMENTED(vmfunc)
UNIMPLEMENTED(invept, target_ulong type, target_ulong addr, int aflag)
UNIMPLEMENTED(invvpid, target_ulong type, target_ulong addr, int aflag)
UNIMPLEMENTED(vmx_insn_exit, uint32_t reason, uint32_t info, uint64_t eii,
              target_ulong qual)
UNIMPLEMENTED(vmx_xsaves, uint32_t reason, uint32_t info, uint64_t eii,
              target_ulong qual, uint64_t mask)

/* SVM and TLB management */
UNIMPLEMENTED(invlpga, target_ulong addr, uint32_t asid)
UNIMPLEMENTED(invlpgb, target_ulong rax)
UNIMPLEMENTED(tlbsync)
UNIMPLEMENTED(invpcid, target_ulong type, target_ulong addr, uint32_t info,
              uint64_t eii, target_ulong disp)

/* CET */
UNIMPLEMENTED(incssp, target_ulong n, uint32_t size)
UNIMPLEMENTED_TL(rdssp, target_ulong ssp, uint32_t size)
UNIMPLEMENTED_TL(rstorssp, target_ulong addr)
UNIMPLEMENTED_TL(clrssbsy, target_ulong addr)
UNIMPLEMENTED(saveprevssp)
UNIMPLEMENTED(setssbsy)
UNIMPLEMENTED(shstk_call, target_ulong ret, uint32_t size)
UNIMPLEMENTED(shstk_ret, target_ulong ret, uint32_t size)
UNIMPLEMENTED(wrss, target_ulong addr, target_ulong val, uint32_t size)
UNIMPLEMENTED(wruss, target_ulong addr, target_ulong val, uint32_t size)

/* User interrupts and WAITPKG */
UNIMPLEMENTED(clui)
UNIMPLEMENTED(stui)
UNIMPLEMENTED_TL(testui)
UNIMPLEMENTED(uiret)
UNIMPLEMENTED(senduipi, target_ulong index)
UNIMPLEMENTED(umonitor, target_ulong addr)

/* SVM, RDPRU and MONITORX/MWAITX */
UNIMPLEMENTED(svm_allowed, uint32_t flags)
UNIMPLEMENTED(rdpru)
UNIMPLEMENTED(monitorx, target_ulong addr)

G_NORETURN void HELPER(mwaitx)(CPUX86State *xenv, int next_eip_addend)
{
    ia32_unimplemented(xenv);
}

G_NORETURN void HELPER(user_wait)(CPUX86State *xenv, target_ulong deadline,
                                  uint32_t ctrl, int reg)
{
    ia32_unimplemented(xenv);
}
