/*
 * SEV-ES and SEV-SNP guests under TCG, where Nephrite is built without SEV
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "coco.h"
#include "exec/helper-proto.h"

void x86_ghcb_reset(CPUX86State *env)
{
    g_assert_not_reached();
}

void x86_ghcb_restart(void)
{
}

void x86_ghcb_hold_sipi(CPUX86State *env)
{
    g_assert_not_reached();
}

void x86_snp_reset(CPUX86State *env)
{
    g_assert_not_reached();
}

void x86_snp_init_ipi(CPUX86State *env)
{
    g_assert_not_reached();
}

int x86_snp_event_vmpl(const CPUX86State *env)
{
    g_assert_not_reached();
}

void x86_snp_leave(CPUX86State *env, unsigned int vmpl, uint64_t exit_code)
{
    g_assert_not_reached();
}

void HELPER(vmgexit)(CPUX86State *env)
{
    g_assert_not_reached();
}

void HELPER(pvalidate)(CPUX86State *env)
{
    g_assert_not_reached();
}

void HELPER(rmpadjust)(CPUX86State *env)
{
    g_assert_not_reached();
}

void HELPER(rmpquery)(CPUX86State *env)
{
    g_assert_not_reached();
}
