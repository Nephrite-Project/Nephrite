/*
 * IA-64 FreeBSD signal frames
 *
 * The layouts are FreeBSD's (sys/ia64/include/{_regset,ucontext,
 * sigframe}.h of stable/10); delivery and return follow sendsig(),
 * sys_sigreturn(), get_mcontext() and set_mcontext() in
 * sys/ia64/ia64/machdep.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#include "qemu.h"
#include "signal-common.h"

#define IA64_GW_RETURN          (TARGET_IA64_GATEWAY_PAGE + 0x010)
#define IA64_GW_RET             (TARGET_IA64_GATEWAY_PAGE + 0x020)
#define IA64_GW_SIGTRAMP        (TARGET_IA64_GATEWAY_PAGE + 0x100)

/* The PSR bits a context may change: the user mask but PSR.up, and ri. */
#define IA64_MC_PSR_MASK (IA64_PSR_BE | IA64_PSR_UP | IA64_PSR_AC | \
                          IA64_PSR_MFL | IA64_PSR_MFH | IA64_PSR_RI_MASK)

/* CR.IFS.v, which the kernel keeps in tf_special.cfm. */
#define IA64_MC_CFM_VALID (1ULL << 63)

QEMU_BUILD_BUG_ON(offsetof(target_mcontext_t, mc_special) != 16);
QEMU_BUILD_BUG_ON(offsetof(target_mcontext_t, mc_preserved) != 160);
QEMU_BUILD_BUG_ON(offsetof(target_mcontext_t, mc_scratch) != 576);
QEMU_BUILD_BUG_ON(offsetof(target_mcontext_t, mc_high_fp) != 976);
QEMU_BUILD_BUG_ON(offsetof(target_ucontext_t, uc_mcontext) != 16);
QEMU_BUILD_BUG_ON(offsetof(struct target_sigframe, sf_si) != 2592);

/*
 * The spilled general registers keep their NaT bits in a unat word, at the
 * bit st8.spill would use: bits 8:3 of the spill address.
 */
static inline uint32_t ia64_unat_bit(abi_ulong addr)
{
    return (addr >> 3) & 63;
}

static void put_gr(CPUIA64State *env, uint32_t reg, uint64_t *slot,
                   abi_ulong slot_addr, uint64_t *unat)
{
    __put_user(env->gr[reg], slot);
    if (ia64_user_gr_nat(env, reg)) {
        *unat |= 1ULL << ia64_unat_bit(slot_addr);
    }
}

static void get_gr(CPUIA64State *env, uint32_t reg, uint64_t *slot,
                   abi_ulong slot_addr, uint64_t unat)
{
    uint64_t value;

    __get_user(value, slot);
    ia64_user_set_gr(env, reg, value);
    ia64_user_set_gr_nat(env, reg, (unat >> ia64_unat_bit(slot_addr)) & 1);
}

static void put_fr(CPUIA64State *env, uint32_t reg, target_ia64_fpreg_t *fr)
{
    uint64_t spill[2];

    ia64_user_get_fr(env, reg, spill);
    __put_user(spill[0], &fr->bits[0]);
    __put_user(spill[1], &fr->bits[1]);
}

static void get_fr(CPUIA64State *env, uint32_t reg, target_ia64_fpreg_t *fr)
{
    uint64_t spill[2];

    __get_user(spill[0], &fr->bits[0]);
    __get_user(spill[1], &fr->bits[1]);
    ia64_user_set_fr(env, reg, spill);
}

#define MC_ADDR(mc_addr, field) \
    ((mc_addr) + offsetof(target_mcontext_t, field))

/*
 * get_mcontext() of an interrupted (asynchronous) context: the kernel's
 * trapframe plus the preserved registers and f32-f127.  mc_addr is the
 * guest address of mcp, for the NaT bits.  The register stack is flushed
 * by break_sigtramp, which stores bspstore, rnat and ndirty itself.
 */
static void ia64_get_mcontext(CPUIA64State *env, target_mcontext_t *mcp,
                              abi_ulong mc_addr, int flags)
{
    struct target_ia64_special *s = &mcp->mc_special;
    struct target_ia64_callee_saved *p = &mcp->mc_preserved;
    struct target_ia64_caller_saved *c = &mcp->mc_scratch;
    uint64_t unat;
    int i;

    __put_user(TARGET_MC_FLAGS_ASYNC_CONTEXT | TARGET_MC_FLAGS_HIGHFP_VALID,
               &mcp->mc_flags);
    __put_user(0, &mcp->_reserved_);

    __put_user(env->gr[IA64_GR_STACK_POINTER], &s->sp);
    __put_user(ia64_user_read_ar(env, IA64_AR_UNAT), &s->unat);
    __put_user(env->br[0], &s->rp);
    __put_user(ia64_user_read_pr(env), &s->pr);
    __put_user(env->ar_pfs, &s->pfs);
    __put_user(env->ar_bsp, &s->bspstore);
    __put_user(ia64_user_read_ar(env, IA64_AR_RNAT), &s->rnat);
    __put_user(0, &s->__spare);
    __put_user(env->gr[IA64_GR_THREAD_POINTER], &s->tp);
    __put_user(env->ar_rsc, &s->rsc);
    __put_user(env->ar_fpsr, &s->fpsr);
    __put_user(env->psr, &s->psr);
    __put_user(env->gr[IA64_GR_GLOBAL_POINTER], &s->gp);
    __put_user(0, &s->ndirty);
    __put_user(ia64_user_get_cfm(env) | IA64_MC_CFM_VALID, &s->cfm);
    __put_user(ia64_ip_bundle_addr(env->ip), &s->iip);
    __put_user(env->cr_ifa, &s->ifa);
    __put_user(env->cr_isr, &s->isr);

    unat = 0;
    put_gr(env, 4, &p->gr4, MC_ADDR(mc_addr, mc_preserved.gr4), &unat);
    put_gr(env, 5, &p->gr5, MC_ADDR(mc_addr, mc_preserved.gr5), &unat);
    put_gr(env, 6, &p->gr6, MC_ADDR(mc_addr, mc_preserved.gr6), &unat);
    put_gr(env, 7, &p->gr7, MC_ADDR(mc_addr, mc_preserved.gr7), &unat);
    __put_user(unat, &p->unat);
    __put_user(env->br[1], &p->br1);
    __put_user(env->br[2], &p->br2);
    __put_user(env->br[3], &p->br3);
    __put_user(env->br[4], &p->br4);
    __put_user(env->br[5], &p->br5);
    __put_user(env->ar_lc, &p->lc);
    __put_user(0, &p->__spare);

    for (i = 0; i < 4; i++) {
        put_fr(env, 2 + i, &mcp->mc_preserved_fp.fr2_5[i]);
    }
    for (i = 0; i < 16; i++) {
        put_fr(env, 16 + i, &mcp->mc_preserved_fp.fr16_31[i]);
    }

    unat = 0;
    put_gr(env, 2, &c->gr2, MC_ADDR(mc_addr, mc_scratch.gr2), &unat);
    put_gr(env, 3, &c->gr3, MC_ADDR(mc_addr, mc_scratch.gr3), &unat);
    put_gr(env, 8, &c->gr8, MC_ADDR(mc_addr, mc_scratch.gr8), &unat);
    put_gr(env, 9, &c->gr9, MC_ADDR(mc_addr, mc_scratch.gr9), &unat);
    put_gr(env, 10, &c->gr10, MC_ADDR(mc_addr, mc_scratch.gr10), &unat);
    put_gr(env, 11, &c->gr11, MC_ADDR(mc_addr, mc_scratch.gr11), &unat);
    for (i = 0; i < 18; i++) {
        put_gr(env, 14 + i, &c->gr14_31[i],
               MC_ADDR(mc_addr, mc_scratch.gr14_31) + i * 8, &unat);
    }
    if (flags & TARGET_MC_GET_CLEAR_RET) {
        __put_user(0, &c->gr8);
        __put_user(0, &c->gr9);
        __put_user(0, &c->gr10);
        __put_user(0, &c->gr11);
    }
    __put_user(unat, &c->unat);
    __put_user(env->br[6], &c->br6);
    __put_user(env->br[7], &c->br7);
    __put_user(env->ar_ccv, &c->ccv);
    __put_user(env->ar_csd, &c->csd);
    __put_user(env->ar_ssd, &c->ssd);

    for (i = 0; i < 10; i++) {
        put_fr(env, 6 + i, &mcp->mc_scratch_fp.fr6_15[i]);
    }
    for (i = 0; i < 96; i++) {
        put_fr(env, 32 + i, &mcp->mc_high_fp.fr[i]);
    }
}

abi_long get_mcontext(CPUIA64State *env, target_mcontext_t *mcp, int flags)
{
    ia64_get_mcontext(env, mcp, h2g(mcp), flags);
    return 0;
}

/*
 * set_mcontext(): mc_addr is the guest address of mcp, for the NaT bits.
 * Like the kernel, return with the context's register frame current: an
 * asynchronous context returns through rfi with CR.IFS = cfm, which loads
 * the covered frame back from below bspstore; a system call context
 * returns as epc_syscall_return does, through gw_ret in the gateway page.
 */
static abi_long ia64_set_mcontext(CPUIA64State *env, target_mcontext_t *mcp,
                                  abi_ulong mc_addr)
{
    struct target_ia64_special *s = &mcp->mc_special;
    struct target_ia64_callee_saved *p = &mcp->mc_preserved;
    struct target_ia64_caller_saved *c = &mcp->mc_scratch;
    uint64_t flags, unat, value, bspstore, ndirty, rnat, cfm, iip, psr;
    int i;

    __get_user(flags, &mcp->mc_flags);
    __get_user(bspstore, &s->bspstore);
    __get_user(ndirty, &s->ndirty);
    __get_user(rnat, &s->rnat);
    __get_user(cfm, &s->cfm);
    __get_user(iip, &s->iip);
    __get_user(psr, &s->psr);
    bspstore += ndirty;
    if (bspstore & 7) {
        return -TARGET_EINVAL;
    }

    if (flags & TARGET_MC_FLAGS_ASYNC_CONTEXT) {
        __get_user(unat, &c->unat);
        get_gr(env, 2, &c->gr2, MC_ADDR(mc_addr, mc_scratch.gr2), unat);
        get_gr(env, 3, &c->gr3, MC_ADDR(mc_addr, mc_scratch.gr3), unat);
        for (i = 0; i < 18; i++) {
            get_gr(env, 14 + i, &c->gr14_31[i],
                   MC_ADDR(mc_addr, mc_scratch.gr14_31) + i * 8, unat);
        }
        __get_user(env->br[6], &c->br6);
        __get_user(env->br[7], &c->br7);
        __get_user(value, &c->ccv);
        ia64_user_write_ar(env, IA64_AR_CCV, value);
        __get_user(value, &c->csd);
        ia64_user_write_ar(env, IA64_AR_CSD, value);
        __get_user(value, &c->ssd);
        ia64_user_write_ar(env, IA64_AR_SSD, value);
        for (i = 0; i < 10; i++) {
            get_fr(env, 6 + i, &mcp->mc_scratch_fp.fr6_15[i]);
        }
        if (flags & TARGET_MC_FLAGS_HIGHFP_VALID) {
            for (i = 0; i < 96; i++) {
                get_fr(env, 32 + i, &mcp->mc_high_fp.fr[i]);
            }
        }
    } else {
        __get_user(unat, &c->unat);
    }
    if (flags & (TARGET_MC_FLAGS_ASYNC_CONTEXT |
                 TARGET_MC_FLAGS_SYSCALL_CONTEXT)) {
        get_gr(env, 8, &c->gr8, MC_ADDR(mc_addr, mc_scratch.gr8), unat);
        get_gr(env, 9, &c->gr9, MC_ADDR(mc_addr, mc_scratch.gr9), unat);
        get_gr(env, 10, &c->gr10, MC_ADDR(mc_addr, mc_scratch.gr10), unat);
        get_gr(env, 11, &c->gr11, MC_ADDR(mc_addr, mc_scratch.gr11), unat);
    }

    /* restore_callee_saved(), restore_callee_saved_fp() */
    __get_user(unat, &p->unat);
    get_gr(env, 4, &p->gr4, MC_ADDR(mc_addr, mc_preserved.gr4), unat);
    get_gr(env, 5, &p->gr5, MC_ADDR(mc_addr, mc_preserved.gr5), unat);
    get_gr(env, 6, &p->gr6, MC_ADDR(mc_addr, mc_preserved.gr6), unat);
    get_gr(env, 7, &p->gr7, MC_ADDR(mc_addr, mc_preserved.gr7), unat);
    __get_user(env->br[1], &p->br1);
    __get_user(env->br[2], &p->br2);
    __get_user(env->br[3], &p->br3);
    __get_user(env->br[4], &p->br4);
    __get_user(env->br[5], &p->br5);
    __get_user(value, &p->lc);
    ia64_user_write_ar(env, IA64_AR_LC, value);
    for (i = 0; i < 4; i++) {
        get_fr(env, 2 + i, &mcp->mc_preserved_fp.fr2_5[i]);
    }
    for (i = 0; i < 16; i++) {
        get_fr(env, 16 + i, &mcp->mc_preserved_fp.fr16_31[i]);
    }

    /* The special registers of the trapframe. */
    __get_user(value, &s->sp);
    ia64_user_set_gr(env, IA64_GR_STACK_POINTER, value);
    __get_user(value, &s->gp);
    ia64_user_set_gr(env, IA64_GR_GLOBAL_POINTER, value);
    __get_user(value, &s->tp);
    ia64_user_set_gr(env, IA64_GR_THREAD_POINTER, value);
    __get_user(value, &s->pr);
    ia64_user_write_pr(env, value);
    __get_user(value, &s->unat);
    ia64_user_write_ar(env, IA64_AR_UNAT, value);
    __get_user(value, &s->fpsr);
    ia64_user_write_ar(env, IA64_AR_FPSR, value);
    __get_user(value, &s->rsc);
    /* The RSE runs at privilege level 3. */
    ia64_user_write_ar(env, IA64_AR_RSC, value | IA64_RSC_PL);
    env->psr = (env->psr & ~IA64_MC_PSR_MASK) | (psr & IA64_MC_PSR_MASK);

    /*
     * The register stack: nothing dirty, the backing store in memory up to
     * bspstore, and RNAT holding the NaT bits of its partial group.
     */
    ia64_user_restart_backing_store(env, bspstore);
    ia64_user_write_ar(env, IA64_AR_RNAT, rnat);

    if (flags & TARGET_MC_FLAGS_ASYNC_CONTEXT) {
        __get_user(env->br[0], &s->rp);
        __get_user(value, &s->pfs);
        ia64_user_write_ar(env, IA64_AR_PFS, value);
        ia64_user_uncover(env, cfm & IA64_IFS_IFM_MASK);
        ia64_user_set_ip(env, ia64_ip_bundle_addr(iip) |
                              ((psr & IA64_PSR_RI_MASK) >> IA64_PSR_RI_SHIFT));
    } else {
        /*
         * A system call context holds the stub's ar.pfs and return address
         * in its cfm and iip slots, and the stub caller's in pfs and rp.
         */
        __get_user(value, &s->rp);
        ia64_user_set_gr(env, 18, value);
        __get_user(value, &s->pfs);
        ia64_user_set_gr(env, 20, value);
        ia64_user_write_ar(env, IA64_AR_PFS, cfm);
        env->br[6] = iip;
        env->br[7] = IA64_GW_RET;
        ia64_user_set_ip(env, IA64_GW_RETURN);
    }
    return 0;
}

abi_long set_mcontext(CPUIA64State *env, target_mcontext_t *mcp, int srflag)
{
    return ia64_set_mcontext(env, mcp, h2g(mcp));
}

/* sendsig(): the frame lives at frame_addr, the stack pointer below it. */
abi_long setup_sigframe_arch(CPUIA64State *env, abi_ulong frame_addr,
                             struct target_sigframe *frame, int flags)
{
    ia64_get_mcontext(env, &frame->sf_uc.uc_mcontext,
                      frame_addr + offsetof(struct target_sigframe, sf_uc) +
                      offsetof(target_ucontext_t, uc_mcontext), flags);
    return 0;
}

static bool ia64_on_altstack(TaskState *ts, abi_ulong addr)
{
    return addr - ts->sigaltstack_used.ss_sp < ts->sigaltstack_used.ss_size;
}

/*
 * sendsig(): enter break_sigtramp with
 *      gp (r1) the new backing store on the signal stack, or 0
 *      r8      the signal number
 *      r9      the siginfo pointer (SA_SIGINFO) or the signal code
 *      r10     the handler's function descriptor
 *      sp      16 bytes below the frame
 * and the interrupted register frame still current: the trampoline covers
 * and flushes it, and stores where it ended into the context.
 */
abi_long set_sigtramp_args(CPUIA64State *env, int sig,
                           struct target_sigframe *frame,
                           abi_ulong frame_addr,
                           struct target_sigaction *ka)
{
    TaskState *ts = get_task_state(thread_cpu);
    abi_ulong sbs = 0;
    abi_ulong code;
    int32_t si_code;

    if (ia64_on_altstack(ts, frame_addr) &&
        !ia64_on_altstack(ts, get_sp_from_cpustate(env))) {
        sbs = (ts->sigaltstack_used.ss_sp + 15) & ~15ULL;
    }
    if (ka->sa_flags & TARGET_SA_SIGINFO) {
        code = frame_addr + offsetof(struct target_sigframe, sf_si);
    } else {
        __get_user(si_code, &frame->sf_si.si_code);
        code = si_code;
    }

    ia64_user_set_gr(env, IA64_GR_STACK_POINTER, frame_addr - 16);
    ia64_user_set_gr(env, IA64_GR_GLOBAL_POINTER, sbs);
    ia64_user_set_gr(env, IA64_GR_RETURN0, sig);
    ia64_user_set_gr(env, IA64_GR_RETURN1, code);
    ia64_user_set_gr(env, IA64_GR_RETURN2, ka->_sa_handler);
    ia64_user_set_ip(env, IA64_GW_SIGTRAMP);
    return 0;
}

/* sys_sigreturn(): the argument is the ucontext_t, at the frame's start. */
abi_long get_ucontext_sigreturn(CPUIA64State *env, abi_ulong target_sf,
                                abi_ulong *target_uc)
{
    *target_uc = target_sf;
    return 0;
}
