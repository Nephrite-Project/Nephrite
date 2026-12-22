/*
 * TDs under TCG, where Nephrite is built without TDX
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "coco.h"
#include "tcg/helper-tcg.h"
#include "exec/helper-proto.h"

void x86_tdx_check_intercept(CPUX86State *env, uint32_t type, uint64_t param,
                             uintptr_t ra)
{
    g_assert_not_reached();
}

void x86_tdx_check_cr(CPUX86State *env, int reg, uint64_t val, uintptr_t ra)
{
    g_assert_not_reached();
}

bool x86_tdx_rdmsr(CPUX86State *env, uint32_t msr, uint64_t *val,
                   uintptr_t ra)
{
    g_assert_not_reached();
}

bool x86_tdx_wrmsr(CPUX86State *env, uint32_t msr, uint64_t *val,
                   uintptr_t ra)
{
    g_assert_not_reached();
}

void x86_tdx_cpuid(CPUX86State *env)
{
    g_assert_not_reached();
}

G_NORETURN void x86_tdx_task_switch(CPUX86State *env, uintptr_t ra)
{
    g_assert_not_reached();
}

G_NORETURN void x86_tdx_vmcall(CPUX86State *env, uintptr_t ra)
{
    g_assert_not_reached();
}

G_NORETURN void x86_tdx_mmio(CPUX86State *env, X86CocoAccess *a, vaddr linear,
                             uintptr_t ra)
{
    g_assert_not_reached();
}

G_NORETURN void x86_tdx_pending(CPUX86State *env, X86CocoAccess *a,
                                vaddr linear, uintptr_t ra)
{
    g_assert_not_reached();
}

void HELPER(tdcall)(CPUX86State *env, uint32_t insn_len)
{
    g_assert_not_reached();
}
