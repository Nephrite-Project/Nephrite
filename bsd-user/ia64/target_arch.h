/*
 * IA-64 specific prototypes for bsd-user
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_H
#define TARGET_ARCH_H

#include "qemu.h"

struct target_pt_regs;

void target_cpu_set_tls(CPUIA64State *env, target_ulong newtls);
void ia64_bsd_cpu_init(CPUIA64State *env, struct target_pt_regs *regs);
void ia64_bsd_thread_upcall(CPUIA64State *env, abi_ulong entry,
                            abi_ulong arg, abi_ulong stack_base,
                            abi_ulong stack_size);
G_NORETURN void ia64_bsd_cpu_loop(CPUIA64State *env);

#endif /* TARGET_ARCH_H */
