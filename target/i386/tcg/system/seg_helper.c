/*
 *  x86 segmentation related helpers: (system-only code)
 *  TSS, interrupts, system calls, jumps and call/task gates, descriptors
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/cpu-loop.h"
#include "tcg/helper-tcg.h"
#include "coco.h"
#include "../seg_helper.h"

void HELPER(syscall)(CPUX86State *env, int next_eip_addend)
{
    int selector;

#ifdef TARGET_X86_64
    /*
     * FRED transitions make SYSCALL an event of type 7 and vector 1, with
     * no use of IA32_EFER.SCE (Intel SDM 325462-093 Vol. 2B, SYSCALL),
     * whose VM exits in delivery take its length.
     */
    if (env->cr[4] & CR4_FRED_MASK) {
        env->svm_insn_len = next_eip_addend;
        env->vmx.soft_exception = X86_EVENT_OTHER;
        do_interrupt_all(env_archcpu(env), 1, 1, 0,
                         env->eip + next_eip_addend, 0);
        return;
    }
#endif
    if (!(env->efer & MSR_EFER_SCE)) {
        raise_exception_err_ra(env, EXCP06_ILLOP, 0, GETPC());
    }
    /*
     * PL3_SSP keeps the SSP of the CPL left, which CPL 0 does not take
     * (Intel SDM 325462-093 Vol. 2B, SYSCALL).
     */
    if (x86_shstk_enabled(env, env->hflags & HF_CPL_MASK)) {
        x86_shstk_save_user(env);
    }
    selector = (env->star >> 32) & 0xffff;
#ifdef TARGET_X86_64
    if (env->hflags & HF_LMA_MASK) {
        int code64;

        env->regs[R_ECX] = env->eip + next_eip_addend;
        env->regs[11] = cpu_compute_eflags(env) & ~RF_MASK;

        code64 = env->hflags & HF_CS64_MASK;

        env->eflags &= ~(env->fmask | RF_MASK);
        cpu_load_eflags(env, env->eflags, 0);
        cpu_x86_load_seg_cache(env, R_CS, selector & 0xfffc,
                           0, 0xffffffff,
                               DESC_G_MASK | DESC_P_MASK |
                               DESC_S_MASK |
                               DESC_CS_MASK | DESC_R_MASK | DESC_A_MASK |
                               DESC_L_MASK);
        cpu_x86_load_seg_cache(env, R_SS, (selector + 8) & 0xfffc,
                               0, 0xffffffff,
                               DESC_G_MASK | DESC_B_MASK | DESC_P_MASK |
                               DESC_S_MASK |
                               DESC_W_MASK | DESC_A_MASK);
        if (code64) {
            env->eip = env->lstar;
        } else {
            env->eip = env->cstar;
        }
    } else
#endif
    {
        env->regs[R_ECX] = (uint32_t)(env->eip + next_eip_addend);

        env->eflags &= ~(IF_MASK | RF_MASK | VM_MASK);
        cpu_x86_load_seg_cache(env, R_CS, selector & 0xfffc,
                           0, 0xffffffff,
                               DESC_G_MASK | DESC_B_MASK | DESC_P_MASK |
                               DESC_S_MASK |
                               DESC_CS_MASK | DESC_R_MASK | DESC_A_MASK);
        cpu_x86_load_seg_cache(env, R_SS, (selector + 8) & 0xfffc,
                               0, 0xffffffff,
                               DESC_G_MASK | DESC_B_MASK | DESC_P_MASK |
                               DESC_S_MASK |
                               DESC_W_MASK | DESC_A_MASK);
        env->eip = (uint32_t)env->star;
    }
    if (x86_shstk_enabled(env, 0)) {
        env->guest_ssp = 0;
    }
    x86_ibt_far(env, 0);
}

/*
 * What #VMEXIT reports in EXITINTINFO if it comes during the delivery of the
 * event that begins: an NMI or an external interrupt, with no error code,
 * apart from exceptions, among which those of INT3 and INTO (AMD64
 * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.7.2 and
 * Table 15-1), or an event VMRUN injected, as EVENTINJ gave it. An exception
 * that the delivery of another raises replaces it. For a FRED guest, INT1 and
 * SYSCALL have types of their own, the exceptions nested on FRED event
 * delivery but #DF are marked, and EXITINTDATA gets the event data (AMD64
 * FRED Virtualization 69191 rev. 1.10).
 */
void handle_even_inj(CPUX86State *env, int intno, int is_int,
                     int error_code, int is_hw, int rm)
{
    static const uint32_t svm_types[] = {
        [X86_EVENT_EXT_INTR] = SVM_EVTINJ_TYPE_INTR,
        [X86_EVENT_NMI] = SVM_EVTINJ_TYPE_NMI,
        [X86_EVENT_HW_EXCEPTION] = SVM_EVTINJ_TYPE_EXEPT,
        [X86_EVENT_SW_INTR] = SVM_EVTINJ_TYPE_SOFT,
        [X86_EVENT_PRIV_SW_EXCEPTION] = SVM_EVTINJ_TYPE_INT1,
        [X86_EVENT_SW_EXCEPTION] = SVM_EVTINJ_TYPE_EXEPT,
        [X86_EVENT_OTHER] = SVM_EVTINJ_TYPE_SYSCALL,
    };
    CPUState *cs = env_cpu(env);
    int type = x86_event_type(env, intno, is_int, is_hw);
    bool fred = env->cr[4] & CR4_FRED_MASK;
    uint32_t event_inj;

    if (env->svm_event_injected) {
        env->svm_event_injected = false;
        return;
    }
    event_inj = intno | svm_types[type] | SVM_EVTINJ_VALID;
    if (type == X86_EVENT_HW_EXCEPTION && !rm &&
        exception_has_error_code(intno)) {
        event_inj |= SVM_EVTINJ_VALID_ERR;
        x86_stl_phys(cs, env->vm_vmcb + offsetof(struct vmcb,
                                                 control.event_inj_err),
                     error_code);
    }
    if (fred && env->fred_nested && type == X86_EVENT_HW_EXCEPTION &&
        intno != EXCP08_DBLE) {
        event_inj |= SVM_EVTINJ_NESTED;
    }
    env->svm_event_data = fred ? x86_fred_event_data(env, type, intno) : 0;
    x86_stl_phys(cs, env->vm_vmcb + offsetof(struct vmcb, control.event_inj),
                 event_inj);
}

void x86_cpu_do_interrupt(CPUState *cs)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;

    if (cs->exception_index == EXCP_VMEXIT) {
        assert(env->old_exception == -1);
        if (env->vmx.nonroot) {
            x86_vmx_do_vmexit(env);
        } else {
            do_vmexit(env);
        }
    } else {
        do_interrupt_all(cpu, cs->exception_index,
                         env->exception_is_int,
                         env->error_code,
                         env->exception_next_eip, 0);
        /* successfully delivered */
        env->old_exception = -1;
    }
}

/*
 * A machine check, whose bank registers are written: the #VMEXIT that its
 * shutdown takes in SVM guest mode, else #MC, which SVM's exception
 * intercepts and VMX's exception bitmap take (AMD64 Architecture
 * Programmer's Manual Volume 2, 24593 rev. 3.46, 15.12.18; Intel SDM
 * 325462-093 Vol. 3C, 29.9).
 */
static void x86_machine_check(CPUX86State *env)
{
    uint32_t exit = env->mce_svm_exit;

    if (exit) {
        env->mce_svm_exit = 0;
        cpu_vmexit(env, exit, 0, 0);
    }
    cpu_svm_check_intercept_param(env, SVM_EXIT_EXCP_BASE + EXCP12_MCHK, 0, 0);
    do_interrupt_x86_hardirq(env, EXCP12_MCHK, 0);
}

void x86_cpu_poll_during_halt(CPUState *cpu)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = &x86_cpu->env;

    if (cpu_test_interrupt(cpu, CPU_INTERRUPT_POLL)) {
        bql_lock();
        apic_poll_irq(x86_cpu->apic_state);
        cpu_reset_interrupt(cpu, CPU_INTERRUPT_POLL);
        if (x86_coco.multi_vmpl) {
            x86_snp_poll(env);
        }
        bql_unlock();
    }
    /*
     * Under AVIC, only an interrupt the backing page can deliver ends HLT;
     * a doorbell setting an IRR bit after the look requests another.
     */
    if (env->svm_avic && cpu_test_interrupt(cpu, CPU_INTERRUPT_VIRQ)) {
        cpu_reset_interrupt(cpu, CPU_INTERRUPT_VIRQ);
        smp_mb();
        if (svm_avic_has_interrupt(env)) {
            cpu_set_interrupt(cpu, CPU_INTERRUPT_VIRQ);
        }
    }
}

void x86_cpu_leaving_halt(CPUState *cpu)
{
    X86CPU *x86_cpu = X86_CPU(cpu);
    CPUX86State *env = cpu_env(cpu);

    x86_eff_freq_halt(env, false);
    if (env->user_wait) {
        x86_user_wait_end(env);
    } else {
        env->vmx.hlt_wake = env->vmx.nonroot && !env->mwait_halted;
        env->hlt_woke = !env->mwait_halted;
    }
    if (env->mwait_halted) {
        timer_del(x86_cpu->wait_timer);
    }
    env->mwait_halted = false;
    env->mwait_masked = false;
    env->mwait_deadline = 0;
    /* Complete HLT, UMWAIT, or TPAUSE instruction.  */
    if (env->eflags & TF_MASK) {
        env->dr[6] |= DR6_BS;
        env->db_event = DR6_BS;
        /*
         * do_interrupt_all() is the normal TCG exception-delivery path
         * and runs in the same vCPU thread context, so #DB delivery does
         * not require BQL protection here.
         */
        do_interrupt_all(x86_cpu, EXCP01_DB, 0, 0, env->eip, 0);
    }
}

bool x86_need_replay_interrupt(int interrupt_request)
{
    /*
     * CPU_INTERRUPT_POLL is a virtual event which gets converted into a
     * "real" interrupt event later. It does not need to be recorded for
     * replay purposes.
     */
    return !(interrupt_request & CPU_INTERRUPT_POLL);
}

bool x86_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    bool woke = env->vmx.hlt_wake;
    bool hlt_woke = env->hlt_woke;
    int request = interrupt_request;
    int intno;

    env->vmx.hlt_wake = false;
    env->hlt_woke = false;
    interrupt_request = x86_cpu_pending_interrupt(cs, interrupt_request);
    if (!interrupt_request) {
        return false;
    }
    if (env->vmx.nonroot &&
        x86_vmx_take_interrupt(env, interrupt_request, woke)) {
        return true;
    }

    /* An AP reset hold that something else than a SIPI ends. */
    if (interrupt_request & ~(CPU_INTERRUPT_SIPI | CPU_INTERRUPT_POLL)) {
        env->coco.hold = X86_COCO_HOLD_NONE;
    }

    /* Don't process multiple interrupt requests in a single call.
     * This is required to make icount-driven execution deterministic.
     */
    switch (interrupt_request) {
    case CPU_INTERRUPT_POLL:
        cpu_reset_interrupt(cs, CPU_INTERRUPT_POLL);
        apic_poll_irq(cpu->apic_state);
        if (x86_coco.multi_vmpl) {
            x86_snp_poll(env);
        }
        break;
    case CPU_INTERRUPT_SIPI:
        cpu_reset_interrupt(cs, CPU_INTERRUPT_SIPI);
        if (env->coco.type >= X86_COCO_SEV_ES) {
            x86_coco_sipi(cpu);
        } else {
            do_cpu_sipi(cpu);
        }
        break;
    case CPU_INTERRUPT_SMI:
        cpu_svm_check_smi_intercept(env);
        cpu_reset_interrupt(cs, CPU_INTERRUPT_SMI);
        do_smm_enter(cpu, hlt_woke);
        break;
    case CPU_INTERRUPT_NMI:
        if (env->coco.savic && !x86_savic_take_nmi(env)) {
            cpu_reset_interrupt(cs, CPU_INTERRUPT_NMI);
            return false;
        }
        cpu_svm_check_intercept_param(env, SVM_EXIT_NMI, 0, 0);
        /* A second NMI stays pending, blocked until IRET. */
        if (env->nmi_second) {
            env->nmi_second = false;
        } else {
            cpu_reset_interrupt(cs, CPU_INTERRUPT_NMI);
        }
        env->hflags2 |= HF2_NMI_MASK;
        /* Taken, the NMI-source bitmap is recorded and cleared (7.7.3). */
        env->nmi_source_taken = qatomic_xchg(&env->nmi_source, 0);
        do_interrupt_x86_hardirq(env, EXCP02_NMI, 1);
        break;
    case CPU_INTERRUPT_VNMI:
        /*
         * Not intercepted, a virtual NMI is no longer pending but blocked
         * before the IDT is read (AMD64 Architecture Programmer's Manual
         * Volume 2, 24593 rev. 3.45, 15.21.10).
         */
        cpu_reset_interrupt(cs, CPU_INTERRUPT_VNMI);
        env->int_ctl = (env->int_ctl & ~V_NMI_PENDING_MASK) |
                       V_NMI_BLOCKING_MASK;
        do_interrupt_x86_hardirq(env, EXCP02_NMI, 1);
        break;
    case CPU_INTERRUPT_MCE:
        cpu_reset_interrupt(cs, CPU_INTERRUPT_MCE);
        x86_machine_check(env);
        break;
    case CPU_INTERRUPT_HARD:
        if (env->coco.doorbell.gpa) {
            return x86_doorbell_ring(env);
        }
        if (env->coco.savic) {
            cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
            x86_savic_enter(env);
            return false;
        }
        cpu_svm_check_intercept_param(env, SVM_EXIT_INTR, 0, 0);
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD |
                                (env->svm_avic ? 0 : CPU_INTERRUPT_VIRQ));
        intno = cpu_get_pic_interrupt(env);
        qemu_log_mask(CPU_LOG_INT,
                      "Servicing hardware INT=0x%02x\n", intno);
        if (x86_uintr_notification(env, intno)) {
            /*
             * A notification that came in the HLT state leaves the
             * processor in it (Intel SDM 325462-093 Vol. 3A, 9.5.2).
             */
            if (hlt_woke) {
                cs->halted = 1;
                cs->exception_index = EXCP_HLT;
                cpu_loop_exit(cs);
            }
            break;
        }
        do_interrupt_x86_hardirq(env, intno, 1);
        break;
    case CPU_INTERRUPT_UINTR:
        x86_uintr_deliver(env);
        break;
    case CPU_INTERRUPT_VIRQ:
        if (env->coco.alternate) {
            return x86_alternate_event(env, request);
        }
        /*
         * Under AVIC, the request is to look at the backing page, which
         * doorbells make; V_IRQ and the VINTR intercept no longer apply
         * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev.
         * 3.45, 15.29.8.3). A doorbell may also find a vCPU running
         * without AVIC, or none.
         */
        if (env->svm_avic) {
            cpu_reset_interrupt(cs, CPU_INTERRUPT_VIRQ);
            smp_mb();
            intno = svm_avic_take_interrupt(env);
            if (intno < 0) {
                return false;
            }
            qemu_log_mask(CPU_LOG_INT, "Servicing AVIC INT=0x%02x\n", intno);
            do_interrupt_x86_hardirq(env, intno, 1);
            break;
        }
        if (!(env->hflags & HF_GUEST_MASK) || !ctl_has_irq(env)) {
            cpu_reset_interrupt(cs, CPU_INTERRUPT_VIRQ);
            return false;
        }
        cpu_svm_check_intercept_param(env, SVM_EXIT_VINTR, 0, 0);
        intno = env->svm_int_vector & 0xff;
        qemu_log_mask(CPU_LOG_INT,
                      "Servicing virtual hardware INT=0x%02x\n", intno);
        /*
         * V_IRQ clears once the VINTR intercept is checked and before the
         * IDT is read, so a #VMEXIT in the delivery finds it clear (AMD64
         * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46,
         * 15.21.4).
         */
        cpu_reset_interrupt(cs, CPU_INTERRUPT_VIRQ);
        env->int_ctl &= ~V_IRQ_MASK;
        do_interrupt_x86_hardirq(env, intno, 1);
        break;
    }

    /* Ensure that no TB jump will be modified as the program flow was changed.  */
    return true;
}

/* check if Port I/O is allowed in TSS */
void HELPER(check_io)(CPUX86State *env, uint32_t addr, uint32_t size)
{
    uintptr_t retaddr = GETPC();
    uint32_t io_offset, val, mask;

    /* TSS must be a valid 32 bit one, available or busy */
    if (!(env->tr.flags & DESC_P_MASK) ||
        ((env->tr.flags >> DESC_TYPE_SHIFT) & 0xd) != 9 ||
        env->tr.limit < 103) {
        goto fail;
    }
    io_offset = cpu_lduw_kernel_ra(env, env->tr.base + 0x66, retaddr);
    io_offset += (addr >> 3);
    /* Note: the check needs two bytes */
    if ((io_offset + 1) > env->tr.limit) {
        goto fail;
    }
    val = cpu_lduw_kernel_ra(env, env->tr.base + io_offset, retaddr);
    val >>= (addr & 7);
    mask = (1 << size) - 1;
    /* all bits must be zero to allow the I/O */
    if ((val & mask) != 0) {
    fail:
        raise_exception_err_ra(env, EXCP0D_GPF, 0, retaddr);
    }
}

/*
 * A data access that segment SEG, in INFO's bits 3:0, may not allow: of the
 * kind in bits 5:4 and the size above them, at offset OFS (Intel SDM
 * 325462-093 Vol. 3A, 6.3 and 6.4).
 */
void HELPER(seg_check)(CPUX86State *env, uint32_t info, target_ulong ofs)
{
    int seg = info & 0xf;

    if (!x86_seg_access_ok(env, seg, ofs, info >> 6, (info >> 4) & 3)) {
        raise_exception_err_ra(env, seg == R_SS ? EXCP0C_STACK : EXCP0D_GPF,
                               0, GETPC());
    }
}

/*
 * An access past the limit of SEG, or a fetch or branch past CS's: #SS(0)
 * for SS, else #GP(0).
 */
void HELPER(seg_fault)(CPUX86State *env, uint32_t seg)
{
    raise_exception_err_ra(env, seg == R_SS ? EXCP0C_STACK : EXCP0D_GPF, 0,
                           GETPC());
}
