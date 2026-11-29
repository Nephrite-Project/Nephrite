/*
 * IA-64 sysarch() system call emulation
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_SYSARCH_H
#define TARGET_ARCH_SYSARCH_H

#include "target_syscall.h"
#include "target_arch.h"

/*
 * sysarch() in sys/ia64/ia64/sys_machdep.c knows no operations: the thread
 * pointer is r13, which user mode sets itself.
 */
static inline abi_long do_freebsd_arch_sysarch(CPUIA64State *env, int op,
        abi_ulong parms)
{
    return -TARGET_EINVAL;
}

static inline void do_freebsd_arch_print_sysarch(
        const struct syscallname *name, abi_long arg1, abi_long arg2,
        abi_long arg3, abi_long arg4, abi_long arg5, abi_long arg6)
{
    gemu_log("UNKNOWN OP: %d, " TARGET_ABI_FMT_lx ")", (int)arg1, arg2);
}

#endif /* TARGET_ARCH_SYSARCH_H */
