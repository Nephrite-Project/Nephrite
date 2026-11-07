/*
 * IA-64 FreeBSD VM parameters definitions
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_VMPARAM_H
#define TARGET_ARCH_VMPARAM_H

#include "cpu.h"

/* compare to sys/ia64/include/vmparam.h (stable/10) */
#define TARGET_MAXTSIZ      (1 * GiB)           /* max text size */
#define TARGET_DFLDSIZ      (128 * MiB)         /* initial data size limit */
#define TARGET_MAXDSIZ      (1 * GiB)           /* max data size */
/*
 * FreeBSD starts with 2MB and grows the stack on demand up to MAXSSIZ;
 * bsd-user maps the stack once, so map a generous one.
 */
#define TARGET_DFLSSIZ      (64 * MiB)          /* initial stack size limit */
#define TARGET_MAXSSIZ      (256 * MiB)         /* max stack size */
#define TARGET_SGROWSIZ     (128 * KiB)         /* amount to grow stack */

/*
 * FreeBSD/ia64 gives user mode regions 0-3 (VM_MAXUSER_ADDRESS is the base
 * of region 4) and maps the syscall gateway page right there, readable and
 * executable by user mode; ar.k5 holds its address.
 */
#define TARGET_VM_MINUSER_ADDRESS   (0x0000000000000000UL)
#define TARGET_VM_MAXUSER_ADDRESS   (0x8000000000000000UL)
#define TARGET_IA64_GATEWAY_PAGE    TARGET_VM_MAXUSER_ADDRESS

/*
 * The real kernel puts USRSTACK at VM_MAXUSER_ADDRESS, i.e. at the very
 * top of region 3.  qemu-ia64 folds each region into a 1TB window of the
 * guest address space (target/ia64/user-vaddr.h), and the top of region 3
 * is outside its window.  Programs learn the stack location only from the
 * kernel (the initial registers and the kern.usrstack sysctl, which
 * bsd-user answers with TARGET_USRSTACK), so keep the stack, its register
 * backing store and every mapping in region 0, where guest and IA-64
 * addresses are the same.
 */
#define TARGET_USRSTACK     (0x000000ff00000000UL)

/*
 * IA64_BACKINGSTORE: the main thread's register stack grows up from
 * below the memory stack's maximum extent.
 */
#define TARGET_IA64_BACKINGSTORE \
    (TARGET_USRSTACK - 2 * TARGET_MAXSSIZ - 2 * TARGET_PAGE_SIZE)

static inline abi_ulong get_sp_from_cpustate(CPUIA64State *state)
{
    return state->gr[IA64_GR_STACK_POINTER];
}

/* cpu_set_syscall_retval(): td_retval[1] goes to r9 (ret1). */
static inline void set_second_rval(CPUIA64State *state, abi_ulong retval2)
{
    ia64_user_set_gr(state, IA64_GR_RETURN1, retval2);
}

static inline abi_ulong get_second_rval(CPUIA64State *state)
{
    return state->gr[IA64_GR_RETURN1];
}

#endif /* TARGET_ARCH_VMPARAM_H */
