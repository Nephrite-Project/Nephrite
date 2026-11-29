/*
 * IA-64 FreeBSD signal definitions
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_SIGNAL_H
#define TARGET_ARCH_SIGNAL_H

#include "cpu.h"
#include "target_arch_reg.h"

/*
 * FreeBSD/ia64 copies no signal trampoline to the stack (sv_szsigcode is
 * NULL): the trampoline lives in the syscall gateway page.
 */
#define TARGET_SZSIGCODE    0

/* compare to sys/ia64/include/_limits.h */
#define TARGET_MINSIGSTKSZ  (3072 * 4)              /* min sig stack size */
#define TARGET_SIGSTKSZ     (TARGET_MINSIGSTKSZ + 32768) /* recommended size */

/* compare to sys/ia64/include/ucontext.h */
typedef struct target_mcontext {
    uint64_t mc_flags;
#define TARGET_MC_FLAGS_ASYNC_CONTEXT       0x0001
#define TARGET_MC_FLAGS_HIGHFP_VALID        0x0002
#define TARGET_MC_FLAGS_SYSCALL_CONTEXT     0x0008
    uint64_t _reserved_;
    struct target_ia64_special mc_special;
    struct target_ia64_callee_saved mc_preserved;
    struct target_ia64_callee_saved_fp mc_preserved_fp;
    struct target_ia64_caller_saved mc_scratch;
    struct target_ia64_caller_saved_fp mc_scratch_fp;
    struct target_ia64_high_fp mc_high_fp;
} target_mcontext_t;

#define TARGET_MCONTEXT_SIZE 2512
#define TARGET_UCONTEXT_SIZE 2592

#include "target_os_ucontext.h"

/* compare to sys/ia64/include/sigframe.h */
struct target_sigframe {
    target_ucontext_t   sf_uc; /* = *sf_uncontext */
    target_siginfo_t    sf_si; /* = *sf_siginfo (SA_SIGINFO case)*/
};

#define TARGET_SIGSTACK_ALIGN 16

#endif /* TARGET_ARCH_SIGNAL_H */
