/*
 * IA-64 signal trampoline
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_SIGTRAMP_H
#define TARGET_ARCH_SIGTRAMP_H

/*
 * Nothing goes on the stack: sendsig() returns to break_sigtramp in the
 * syscall gateway page, which ia64_bsd_cpu_init() maps.
 */
static inline abi_long setup_sigtramp(abi_ulong offset, unsigned sigf_uc,
        unsigned sys_sigreturn)
{
    return 0;
}

#endif /* TARGET_ARCH_SIGTRAMP_H */
