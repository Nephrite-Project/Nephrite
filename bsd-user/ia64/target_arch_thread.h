/*
 * IA-64 thread support
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_THREAD_H
#define TARGET_ARCH_THREAD_H

#include "target_arch.h"

/* Compare to cpu_set_upcall_kse() in sys/ia64/ia64/vm_machdep.c */
static inline void target_thread_set_upcall(CPUIA64State *regs,
    abi_ulong entry, abi_ulong arg, abi_ulong stack_base,
    abi_ulong stack_size)
{
    ia64_bsd_thread_upcall(regs, entry, arg, stack_base, stack_size);
}

/* Compare to exec_setregs() in sys/ia64/ia64/machdep.c */
static inline void target_thread_init(struct target_pt_regs *regs,
    struct image_info *infop)
{
    regs->ip = infop->entry;
    regs->sp = infop->start_stack & ~15UL;
    regs->in[0] = infop->start_stack;
    regs->in[1] = TARGET_PS_STRINGS;
    regs->in[2] = 0;
}

#endif /* TARGET_ARCH_THREAD_H */
