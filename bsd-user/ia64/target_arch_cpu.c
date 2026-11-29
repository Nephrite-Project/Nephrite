/*
 * IA-64 FreeBSD CPU initialisation, system calls and the CPU loop
 *
 * The kernel behaviour follows sys/ia64 of FreeBSD stable/10, the last
 * branch with IA-64: syscall.S (the gateway page and epc_syscall),
 * trap.c (trap(), break_syscall(), cpu_fetch_syscall_args()),
 * machdep.c (exec_setregs()) and vm_machdep.c (cpu_set_syscall_retval(),
 * cpu_set_upcall_kse()).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu.h"
#include "target_arch.h"
#include "signal-common.h"
#include "user/page-protection.h"

/*
 * The syscall gateway page.  FreeBSD maps the kernel's ia64_gateway_page
 * at VM_MAXUSER_ADDRESS and tells user mode where with ar.k5.  libc's
 * CALLSYS_NOERROR() (sys/ia64/include/asm.h) enters it as
 *
 *      alloc   r9 = ar.pfs, 0, 0, 8, 0     // arguments in out0-out7
 *      mov     r31 = ar.k5
 *      mov     r10 = b0
 *      mov     r8 = SYS_xxx
 *      mov     b7 = r31
 *      br.call.sptk b0 = b7
 *
 * so the gateway runs in a new frame whose r32-r39 are the arguments, with
 * the stub's caller's ar.pfs in r9 and return link in r10.  The real page
 * does epc and continues in the kernel's epc_syscall; here the system call
 * is a break at the start of the page that the CPU loop recognises by its
 * address.  The kernel returns through a br.ret to gw_ret (which pops the
 * gateway frame) and gw_ret then restores b0 and ar.pfs and branches to
 * the stub; the code below does the same.  break_sigtramp is the
 * kernel's, copied from syscall.S.
 *
 * Source (assembled with GNU as for ia64):
 *
 * 0x000 gateway:  { .mii  break.m 0x100000 ; nop.i 0 ; nop.i 0 ;; }
 * 0x010:          { .mib  nop.m 0 ; nop.i 0 ; br.ret.sptk.few b7 ;; }
 * 0x020 gw_ret:   { .mii  nop.m 0 ; mov.i ar.pfs = r20 ; mov b0 = r18 ;; }
 * 0x030:          { .mib  nop.m 0 ; nop.i 0 ; br.sptk.few b6 ;; }
 * 0x100 break_sigtramp:
 *      { .mib  mov ar.rsc = 0 ; cmp.ne p15, p0 = 0, gp ; cover ;; }
 *      { .mmi  flushrs ; (p15) invala ; add r16 = 16+UC_MCONTEXT+MC_SPECIAL, sp ;; }
 *      { .mmi  mov r17 = ar.bsp ; mov r18 = ar.rnat ; add r14 = 40, r16 ;; }
 *      { .mmi  st8 [r14] = r17, 64 ; (p15) mov ar.bspstore = gp ; add r15 = 48, r16 ;; }
 *      { .mmi  st8 [r15] = r18 ; st8 [r14] = r0 ; nop 0 ;; }
 *      { .mmi  alloc r14 = ar.pfs, 0, 0, 3, 0 ; mov ar.rsc = 15 ; mov out0 = r8 ;; }
 *      { .mmi  ld8 r16 = [r10], 8 ;; ld8 gp = [r10] ; mov b7 = r16 ;; }
 *      { .mib  mov out1 = r9 ; add out2 = 16, sp ; br.call.sptk rp = b7 ;; }
 *      { .mmi  mov r15 = SYS_sigreturn ; add out0 = 16, sp ; break 0x100000 ;; }
 *      { .mmi  mov r15 = SYS_exit ; mov out0 = ret0 ; break 0x100000 ;; }
 */
#define IA64_GW_SYSCALL         (TARGET_IA64_GATEWAY_PAGE + 0x000)
#define IA64_GW_RETURN          (TARGET_IA64_GATEWAY_PAGE + 0x010)
#define IA64_GW_RET             (TARGET_IA64_GATEWAY_PAGE + 0x020)
#define IA64_GW_SIGTRAMP        (TARGET_IA64_GATEWAY_PAGE + 0x100)

static const uint64_t ia64_gateway_code[] = {
    0x0000020000000001ULL, 0x0004000000000200ULL,  /* 0x000 */
    0x0000000100000011ULL, 0x0084007080000200ULL,  /* 0x010 */
    0xa000000100000001ULL, 0x0700092000005500ULL,  /* 0x020 */
    0x0000000100000011ULL, 0x0080006000000200ULL,  /* 0x030 */
};

static const uint64_t ia64_sigtramp_code[] = {
    0x0000002820000011ULL, 0x0008000000721e04ULL,  /* 0x100 */
    0x0003c00c00000009ULL, 0x8400630200002000ULL,  /* 0x110 */
    0x0120042222008809ULL, 0x84008281c008444cULL,  /* 0x120 */
    0x0803d5981c460009ULL, 0x84008301e0085448ULL,  /* 0x130 */
    0x000011981e480009ULL, 0x0004000000233038ULL,  /* 0x140 */
    0x78000580000c7009ULL, 0x8400400400005040ULL,  /* 0x150 */
    0x001014181420800bULL, 0x07000900e0203028ULL,  /* 0x160 */
    0x8220210012010811ULL, 0x1080007000420030ULL,  /* 0x170 */
    0x8200240300847809ULL, 0x0800000000420030ULL,  /* 0x180 */
    0x0200240000047809ULL, 0x0800000000420020ULL,  /* 0x190 */
};

/* An MMI bundle of three nops, to fill the rest of the page. */
#define IA64_NOP_BUNDLE_LO  0x0000000100000008ULL
#define IA64_NOP_BUNDLE_HI  0x0004000000000200ULL

static void ia64_bsd_map_gateway(void)
{
    abi_ulong page = ia64_user_fold(TARGET_IA64_GATEWAY_PAGE);
    abi_long ret;
    uint64_t *p;
    int i;

    ret = target_mmap(page, TARGET_PAGE_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (ret == -1) {
        error_report("qemu-ia64: mapping the syscall gateway page failed: %s",
                     strerror(errno));
        exit(EXIT_FAILURE);
    }
    p = lock_user(VERIFY_WRITE, page, TARGET_PAGE_SIZE, 0);
    assert(p != NULL);
    for (i = 0; i < TARGET_PAGE_SIZE / 8; i += 2) {
        __put_user(IA64_NOP_BUNDLE_LO, &p[i]);
        __put_user(IA64_NOP_BUNDLE_HI, &p[i + 1]);
    }
    for (i = 0; i < ARRAY_SIZE(ia64_gateway_code); i++) {
        __put_user(ia64_gateway_code[i], &p[i]);
    }
    for (i = 0; i < ARRAY_SIZE(ia64_sigtramp_code); i++) {
        __put_user(ia64_sigtramp_code[i], &p[0x100 / 8 + i]);
    }
    unlock_user(p, page, TARGET_PAGE_SIZE);
    target_mprotect(page, TARGET_PAGE_SIZE, PROT_READ | PROT_EXEC);
}

/*
 * Start the CPU at entry with memory stack sp and a register backing store
 * at rbs that holds the initial frame: nin input registers, loaded from
 * the backing store as the kernel's rfi with CR.IFS = (nin, nin) does.
 */
static void ia64_bsd_start(CPUIA64State *env, uint64_t entry, uint64_t sp,
                           uint64_t rbs, const uint64_t *in, int nin)
{
    int i;

    for (i = 0; i < nin; i++) {
        if (put_user_u64(in[i], rbs + i * 8)) {
            error_report("qemu-ia64: the register backing store at 0x%"
                         PRIx64 " is not writable", rbs);
            exit(EXIT_FAILURE);
        }
    }
    /* ia64_user_start() leaves the 16-byte scratch area below sp. */
    ia64_user_start(env, entry, sp + 16, rbs + nin * 8);
    ia64_user_write_ar(env, IA64_AR_RNAT, 0);
    ia64_user_uncover(env, nin | (nin << IA64_CFM_SOL_SHIFT));
    /* ar.k5: where the gateway page is. */
    env->ar[5] = TARGET_IA64_GATEWAY_PAGE;
    ia64_user_set_gr(env, IA64_GR_RETURN0, 0);
}

/* exec_setregs() in sys/ia64/ia64/machdep.c */
void ia64_bsd_cpu_init(CPUIA64State *env, struct target_pt_regs *regs)
{
    abi_long rbs;

    ia64_bsd_map_gateway();

    rbs = target_mmap(TARGET_IA64_BACKINGSTORE, TARGET_MAXSSIZ,
                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rbs == -1) {
        error_report("qemu-ia64: mapping the register backing store "
                     "failed: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }
    /*
     * The kernel's sp is (stack & ~15) - 16; the frame is in0 = &argc,
     * in1 = ps_strings, in2 = 0 (crt1.S takes in2 as the cleanup function).
     */
    ia64_bsd_start(env, regs->ip, regs->sp - 16, rbs, regs->in, 3);
}

/* cpu_set_upcall_kse() in sys/ia64/ia64/vm_machdep.c */
void ia64_bsd_thread_upcall(CPUIA64State *env, abi_ulong entry,
                            abi_ulong arg, abi_ulong stack_base,
                            abi_ulong stack_size)
{
    uint64_t func = 0, gp = 0, in = arg;
    uint64_t tp = env->gr[IA64_GR_THREAD_POINTER];

    /* entry is a function descriptor. */
    get_user_u64(func, entry);
    get_user_u64(gp, entry + 8);
    /* The register stack grows up from the base, the memory stack down. */
    ia64_bsd_start(env, func, (stack_base + stack_size - 16) & ~15ULL,
                   stack_base, &in, 1);
    ia64_user_set_gr(env, IA64_GR_GLOBAL_POINTER, gp);
    ia64_user_set_gr(env, IA64_GR_THREAD_POINTER, tp);
}

/* cpu_set_user_tls() in sys/ia64/ia64/vm_machdep.c: tp is r13. */
void target_cpu_set_tls(CPUIA64State *env, target_ulong newtls)
{
    ia64_user_set_gr(env, IA64_GR_THREAD_POINTER, newtls);
}

/* Resume at the faulting instruction, as the kernel's rfi would. */
static void ia64_resume_at_fault(CPUIA64State *env)
{
    ia64_user_set_ip(env, env->exception_state.fault_ip |
                          env->exception_state.fault_slot);
}

/* Argument n of a system call: the current frame from r32 up. */
static uint64_t ia64_bsd_syscall_arg(CPUIA64State *env, int n)
{
    if (n >= env->cfm_sof) {
        return 0;
    }
    return env->gr[IA64_STACKED_GR_BASE + n];
}

/*
 * A system call, made either through the gateway page (epc) or with
 * break 0x100000 (break_syscall()).  On entry IP is the break instruction.
 *
 * cpu_fetch_syscall_args(): the number is r8 for an epc call (r15 in the
 * trapframe) and r15 for a break call; the arguments are the current
 * register frame from r32 up; syscall() and __syscall() take the number
 * as their first argument.  cpu_set_syscall_retval(): r8 = td_retval[0],
 * r9 = td_retval[1] and r10 = 0, or r8 = r10 = errno.
 */
static void ia64_bsd_syscall(CPUIA64State *env, bool epc)
{
    uint64_t arg[8];
    uint64_t code, break_ip, saved_r9, caller_rp;
    abi_long ret;
    int i;

    code = env->gr[epc ? IA64_GR_RETURN0 : IA64_GR_SYSCALL_NUMBER];
    for (i = 0; i < 8; i++) {
        arg[i] = ia64_bsd_syscall_arg(env, i);
    }
    saved_r9 = env->gr[IA64_GR_RETURN1];
    caller_rp = env->gr[IA64_GR_RETURN2];

    break_ip = ia64_user_get_ip(env);
    ia64_user_next_insn(env);

    /* td_retval[1] starts out 0; set_second_rval() changes it. */
    ia64_user_set_gr(env, IA64_GR_RETURN1, 0);
    if (code == TARGET_FREEBSD_NR_syscall ||
        code == TARGET_FREEBSD_NR___syscall) {
        ret = do_freebsd_syscall(env, arg[0], arg[1], arg[2], arg[3],
                                 arg[4], arg[5], arg[6], arg[7], 0);
    } else {
        ret = do_freebsd_syscall(env, code, arg[0], arg[1], arg[2], arg[3],
                                 arg[4], arg[5], arg[6], arg[7]);
    }

    if (ret == -TARGET_ERESTART) {
        /* Run the call again, with the registers it was made with. */
        ia64_user_set_gr(env, IA64_GR_RETURN1, saved_r9);
        ia64_user_set_ip(env, break_ip);
        return;
    }
    if (ret == -TARGET_EJUSTRETURN) {
        /* sigreturn() and the like have set the whole context. */
        return;
    }
    if (is_error(ret)) {
        ia64_user_set_gr(env, IA64_GR_RETURN0, -ret);
        ia64_user_set_gr(env, IA64_GR_RETURN2, -ret);
    } else {
        ia64_user_set_gr(env, IA64_GR_RETURN0, ret);
        ia64_user_set_gr(env, IA64_GR_RETURN2, 0);
    }

    if (epc) {
        /*
         * epc_syscall_return: b6 = the stub's return address, r18/r20 =
         * its caller's return link and ar.pfs for gw_ret, and a br.ret
         * through b7 pops the gateway frame with the ar.pfs that the
         * stub's br.call left.
         */
        env->br[6] = env->br[IA64_BR_RETURN_LINK];
        env->br[7] = IA64_GW_RET;
        ia64_user_set_gr(env, 18, caller_rp);
        ia64_user_set_gr(env, 20, saved_r9);
        ia64_user_set_ip(env, IA64_GW_RETURN);
    }
}

/* The software interrupts of trap() for break immediates below 0x80000. */
static void ia64_break_signal(CPUIA64State *env, uint64_t imm)
{
    int sig, code;

    switch (imm) {
    case 1:     /* Integer divide by zero. */
        sig = TARGET_SIGFPE;
        code = TARGET_FPE_INTDIV;
        break;
    case 2:     /* Integer overflow. */
        sig = TARGET_SIGFPE;
        code = TARGET_FPE_INTOVF;
        break;
    case 3:     /* Range check/bounds check. */
        sig = TARGET_SIGFPE;
        code = TARGET_FPE_FLTSUB;
        break;
    case 6:     /* Decimal overflow. */
    case 7:     /* Decimal divide by zero. */
    case 8:     /* Packed decimal error. */
    case 9:     /* Invalid ASCII digit. */
    case 10:    /* Invalid decimal digit. */
        sig = TARGET_SIGFPE;
        code = TARGET_FPE_FLTINV;
        break;
    case 4:     /* Null pointer dereference. */
    case 5:     /* Misaligned data. */
    case 11:    /* Paragraph stack overflow. */
        sig = TARGET_SIGSEGV;
        code = TARGET_SEGV_MAPERR;
        break;
    default:
        sig = TARGET_SIGILL;
        code = TARGET_ILL_ILLOPC;
        break;
    }
    force_sig_fault(sig, code, ia64_user_get_ip(env));
}

/* break 0x180000: set_mcontext() from the mcontext_t at r8. */
static void ia64_break_setcontext(CPUIA64State *env)
{
    abi_ulong addr = env->gr[IA64_GR_RETURN0];
    target_mcontext_t *mc;

    if (lock_user_struct(VERIFY_READ, mc, addr, 1)) {
        set_mcontext(env, mc, 0);
        unlock_user_struct(mc, addr, 0);
        return;
    }
    force_sig_fault(TARGET_SIGSEGV, TARGET_SEGV_MAPERR, addr);
}

static void ia64_break(CPUIA64State *env)
{
    uint64_t imm = env->exception_state.fault_imm;

    ia64_resume_at_fault(env);
    if (imm == TARGET_IA64_BREAK_SYSCALL) {
        ia64_bsd_syscall(env, env->ip == IA64_GW_SYSCALL);
    } else if (imm == TARGET_IA64_BREAK_SETCONTEXT) {
        ia64_break_setcontext(env);
    } else if (imm < 0x80000) {
        ia64_break_signal(env, imm);
    } else if (imm < 0x100000) {
        /* Debugger breakpoint. */
        force_sig_fault(TARGET_SIGTRAP, TARGET_TRAP_BRKPT,
                        ia64_user_get_ip(env));
    } else {
        force_sig_fault(TARGET_SIGILL, TARGET_ILL_ILLOPC,
                        ia64_user_get_ip(env));
    }
}

/* The FP software assist (FPSWA) of trap(), then SIGFPE. */
static void ia64_fp_exception(CPUIA64State *env, bool fault)
{
    uint64_t isr = env->cr_isr;
    int code = TARGET_FPE_FLTINV;

    if (fault) {
        switch (ia64_user_fp_assist(env, &isr)) {
        case IA64_USER_FP_COMPLETED:
            ia64_user_next_insn(env);
            return;
        case IA64_USER_FP_TRAP:
            ia64_user_next_insn(env);
            break;
        default:
            break;
        }
        if (isr & 0x11) {
            code = TARGET_FPE_FLTINV;
        } else if (isr & 0x22) {
            code = TARGET_FPE_FLTUND;
        } else if (isr & 0x44) {
            code = TARGET_FPE_FLTDIV;
        }
    } else {
        if (isr & 0x880) {
            code = TARGET_FPE_FLTOVF;
        } else if (isr & 0x1100) {
            code = TARGET_FPE_FLTUND;
        } else if (isr & 0x2200) {
            code = TARGET_FPE_FLTRES;
        }
    }
    force_sig_fault(TARGET_SIGFPE, code, ia64_user_get_ip(env));
}

/* A translation or access fault that a helper raised for an operand. */
static void ia64_data_fault(CPUIA64State *env, bool maperr)
{
    if ((env->cr_isr & IA64_ISR_NA) && (env->cr_isr & 0xf) == 4) {
        /* An lfetch.fault is cancelled with PSR.ed. */
        env->psr |= IA64_PSR_ED;
        return;
    }
    force_sig_fault(TARGET_SIGSEGV,
                    maperr ? TARGET_SEGV_MAPERR : TARGET_SEGV_ACCERR,
                    env->cr_ifa);
}

void ia64_bsd_cpu_loop(CPUIA64State *env)
{
    CPUState *cs = env_cpu(env);
    int trapnr;

    for (;;) {
        cpu_exec_start(cs);
        trapnr = cpu_exec(cs);
        cpu_exec_end(cs);
        qemu_process_cpu_events(cs);

        switch (trapnr) {
        case IA64_EXCP_BREAK:
            ia64_break(env);
            break;
        case IA64_EXCP_FP_FAULT:
            ia64_resume_at_fault(env);
            ia64_fp_exception(env, true);
            break;
        case IA64_EXCP_FP_TRAP:
            /* A completion trap: IP already names the next instruction. */
            ia64_fp_exception(env, false);
            break;
        case IA64_EXCP_UNALIGNED:
            /* unaligned_fixup() emulates the access by default. */
            ia64_resume_at_fault(env);
            if (!ia64_user_unaligned_assist(env)) {
                force_sig_fault(TARGET_SIGBUS, TARGET_BUS_ADRALN,
                                env->exception_state.fault_addr);
            }
            break;
        case IA64_EXCP_DISABLED_FP:
            /* ia64_highfp_enable(): the thread owns f32-f127 from now. */
            ia64_resume_at_fault(env);
            env->psr &= ~(IA64_PSR_DFH | IA64_PSR_DFL);
            break;
        case IA64_EXCP_LOWER_PRIVILEGE:
            env->psr &= ~IA64_PSR_LP;
            break;
        case IA64_EXCP_NAT_CONSUMPTION:
            ia64_resume_at_fault(env);
            if ((env->cr_isr & 0xf0) == IA64_ISR_CODE_NAT_PAGE) {
                force_sig_fault(TARGET_SIGSEGV, TARGET_SEGV_ACCERR,
                                env->cr_ifa);
            } else {
                force_sig_fault(TARGET_SIGILL, TARGET_ILL_ILLOPN,
                                ia64_user_get_ip(env));
            }
            break;
        case IA64_EXCP_UNSUPPORTED_DATA_REFERENCE:
            ia64_resume_at_fault(env);
            force_sig_fault(TARGET_SIGILL, TARGET_ILL_ILLOPN,
                            ia64_user_get_ip(env));
            break;
        case IA64_EXCP_PRIVILEGED_OP:
        case IA64_EXCP_PRIVILEGED_REG:
            ia64_resume_at_fault(env);
            force_sig_fault(TARGET_SIGILL, TARGET_ILL_PRVOPC,
                            ia64_user_get_ip(env));
            break;
        case IA64_EXCP_ILLEGAL:
        case IA64_EXCP_RESERVED_TEMPLATE:
        case IA64_EXCP_RESERVED_REG_FIELD:
        case IA64_EXCP_DISABLED_ISA_TRANSITION:
        case IA64_EXCP_UNIMPL_DATA_ADDR:
        case IA64_EXCP_GENERAL:
        case IA64_EXCP_VIRTUALIZATION:
            ia64_resume_at_fault(env);
            force_sig_fault(TARGET_SIGILL, TARGET_ILL_ILLOPC,
                            ia64_user_get_ip(env));
            break;
        case IA64_EXCP_UNIMPL_INST_ADDR:
            if (!env->exception_state.native_completion_trap) {
                ia64_resume_at_fault(env);
            }
            force_sig_fault(TARGET_SIGILL, TARGET_ILL_ILLADR,
                            ia64_user_get_ip(env));
            break;
        case IA64_EXCP_VHPT_FAULT:
        case IA64_EXCP_ITLB_FAULT:
        case IA64_EXCP_DTLB_FAULT:
        case IA64_EXCP_ALT_ITLB:
        case IA64_EXCP_ALT_DTLB:
        case IA64_EXCP_DATA_NESTED_TLB:
        case IA64_EXCP_PAGE_NOT_PRESENT:
            ia64_resume_at_fault(env);
            ia64_data_fault(env, true);
            break;
        case IA64_EXCP_DATA_ACCESS:
        case IA64_EXCP_INST_ACCESS:
        case IA64_EXCP_DATA_DIRTY:
        case IA64_EXCP_INST_ACCESS_BIT:
        case IA64_EXCP_DATA_ACCESS_BIT:
        case IA64_EXCP_INST_KEY_MISS:
        case IA64_EXCP_DATA_KEY_MISS:
        case IA64_EXCP_KEY_PERMISSION:
            ia64_resume_at_fault(env);
            ia64_data_fault(env, false);
            break;
        case IA64_EXCP_TAKEN_BRANCH:
        case IA64_EXCP_SINGLE_STEP:
            force_sig_fault(TARGET_SIGTRAP, TARGET_TRAP_TRACE,
                            ia64_user_get_ip(env));
            break;
        case IA64_EXCP_DEBUG:
            ia64_resume_at_fault(env);
            force_sig_fault(TARGET_SIGTRAP, TARGET_TRAP_BRKPT, env->cr_ifa);
            break;
        case EXCP_DEBUG:
            force_sig_fault(TARGET_SIGTRAP, TARGET_TRAP_BRKPT,
                            ia64_user_get_ip(env));
            break;
        case EXCP_INTERRUPT:
            /* Signals are delivered below. */
            break;
        case EXCP_ATOMIC:
            cpu_exec_step_atomic(cs);
            break;
        default:
            fprintf(stderr, "qemu: unhandled IA-64 exception %d, aborting\n",
                    trapnr);
            cpu_dump_state(cs, stderr, 0);
            abort();
        }
        process_pending_signals(env);
    }
}
