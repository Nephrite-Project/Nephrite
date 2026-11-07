/*
 * IA-64 CPU init and loop
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_CPU_H
#define TARGET_ARCH_CPU_H

#include "target_arch.h"
#include "signal-common.h"

#define TARGET_DEFAULT_CPU_MODEL "tukwila"

/*
 * The CPU folds every IA-64 region into a window of the guest address
 * space (target/ia64/user-vaddr.h); the windows fill all of it, so it
 * must be reserved for no host mapping to land there.
 */
#define TARGET_DEFAULT_RESERVED_VA 1

static inline void target_cpu_init(CPUIA64State *env,
        struct target_pt_regs *regs)
{
    ia64_bsd_cpu_init(env, regs);
}

static inline G_NORETURN void target_cpu_loop(CPUIA64State *env)
{
    ia64_bsd_cpu_loop(env);
}

/*
 * fork(): the child returns from the same system call as the parent, with
 * r8 = 0 and r9 = 1 (cpu_fork() in sys/ia64/ia64/vm_machdep.c); the
 * syscall return path and set_second_rval() set those.
 */
static inline void target_cpu_clone_regs(CPUIA64State *env, target_ulong newsp)
{
}

static inline void target_cpu_reset(CPUArchState *env)
{
}

#endif /* TARGET_ARCH_CPU_H */
