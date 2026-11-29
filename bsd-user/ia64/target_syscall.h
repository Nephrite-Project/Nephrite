/*
 * IA-64 FreeBSD system call definitions
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef BSD_USER_IA64_TARGET_SYSCALL_H
#define BSD_USER_IA64_TARGET_SYSCALL_H

/*
 * What exec_setregs() in sys/ia64/ia64/machdep.c gives a new process:
 * the entry point, the memory stack, and the three input registers of
 * the initial register frame (in0 = &argc, in1 = ps_strings, in2 = 0).
 */
struct target_pt_regs {
    abi_ulong ip;
    abi_ulong sp;
    abi_ulong in[3];
};

#define UNAME_MACHINE           "ia64"
#define TARGET_HW_MACHINE       "ia64"
#define TARGET_HW_MACHINE_ARCH  "ia64"

/* sys/ia64/ia64/trap.c: break immediates the kernel handles itself. */
#define TARGET_IA64_BREAK_SYSCALL       0x100000
#define TARGET_IA64_BREAK_SETCONTEXT    0x180000

#endif /* BSD_USER_IA64_TARGET_SYSCALL_H */
