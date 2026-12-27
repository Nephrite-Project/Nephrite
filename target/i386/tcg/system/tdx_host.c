/*
 * The hypervisor's part in running TDs, for TCG
 *
 * What answers TDG.VP.VMCALL, by the Guest-Host Communication Interface 1.5,
 * 348552-007 (GHCI), the way that Linux 7.3's KVM with Nephrite does where it
 * leaves them a choice.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <linux/kvm.h>
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "accel/tcg/confidential.h"
#include "accel/tcg/cpu-loop.h"
#include "cpu.h"
#include "cpu-internal.h"
#include "exec/target_page.h"
#include "hw/i386/apic.h"
#include "hw/i386/apic_internal.h"
#include "kvm/tdx.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "tcg/helper-tcg.h"
#include "tdx_internal.h"

#define MSR_IA32_POWER_CTL      0x1fc

/* TDG.VP.VMCALL's sub-functions (GHCI, Table 2-3), and their status. */
#define VMCALL_MAP_GPA                  0x10001
#define VMCALL_REPORT_FATAL_ERROR       0x10003
#define VMCALL_SUBFUNC_UNSUPPORTED      0x8000000000000003ULL

/*
 * The MSRs that KVM reads and writes for the TD: tdx_has_emulated_msr() and
 * tdx_is_read_only_msr() in Linux 7.3's arch/x86/kvm/vmx/tdx.c. Of the local
 * APIC's, it does not reach those that the processor virtualises.
 */
static bool vmcall_msr(uint32_t msr, bool write)
{
    switch (msr) {
    case MSR_IA32_APICBASE:
    case MSR_EFER:
    case MSR_IA32_FEATURE_CONTROL:
        return !write;
    case MSR_IA32_UCODE_REV:
    case MSR_PLATFORM_INFO:
    case MSR_MTRRcap:
    case MSR_IA32_ARCH_CAPABILITIES:
    case MSR_MISC_FEATURES_ENABLES:
    case MSR_MCG_CAP:
    case MSR_MCG_STATUS:
    case MSR_MCG_CTL:
    case MSR_IA32_MISC_ENABLE:
    case MSR_IA32_POWER_CTL:
    case MSR_MTRRphysBase(0) ... MSR_MTRRfix4K_F8000:
    case MSR_PAT:
    case 0x280 ... 0x29f:       /* IA32_MCi_CTL2 */
    case MSR_MTRRdefType:
    case MSR_MC0_CTL ... MSR_MC0_CTL + 4 * 32 - 1:
    case MSR_MCG_EXT_CTL:
    case MSR_IA32_TSCDEADLINE:
    case MSR_APIC_START + 0x02:
    case MSR_APIC_START + 0x03:
    case MSR_APIC_START + 0x0d:
    case MSR_APIC_START + 0x0f:
    case MSR_APIC_START + 0x28:
    case MSR_APIC_START + 0x2f:
    case MSR_APIC_START + 0x30:
    case MSR_APIC_START + 0x32 ... MSR_APIC_START + 0x39:
    case MSR_APIC_START + 0x3e:
        return true;
    default:
        return false;
    }
}

/*
 * MapGPA (GHCI, 3.2), with the hypervisor's checks of KVM's tdx_map_gpa().
 * Pages that become private are pending until the TD accepts them. KVM goes by
 * 2 MiB at a time, and has the TD ask again for the rest, from R11 on, where
 * an interrupt waits in between.
 */
static uint64_t vmcall_map_gpa(CPUX86State *env, uint64_t gpa, uint64_t size)
{
    CPUState *cs = env_cpu(env);
    uint64_t s = env->coco.s_bit, end = gpa + size;
    bool private = !(gpa & s);

    if (end <= gpa || !tdx_gpa_valid(env, gpa & ~s) ||
        !tdx_gpa_valid(env, (end - 1) & ~s) || private != !((end - 1) & s)) {
        env->regs[R_R11] = gpa;
        return TDG_VP_VMCALL_INVALID_OPERAND;
    }
    if ((gpa | size) & ~TARGET_PAGE_MASK) {
        env->regs[R_R11] = gpa;
        return TDG_VP_VMCALL_ALIGN_ERROR;
    }
    for (;;) {
        uint64_t len = MIN(end - gpa, 2 * MiB);
        TCGExclusive x;

        WITH_RCU_READ_LOCK_GUARD() {
            if (private && !coco_page_flags(gpa, NULL, NULL)) {
                env->regs[R_R11] = gpa;
                return TDG_VP_VMCALL_INVALID_OPERAND;
            }
        }
        x = tcg_exclusive_begin(cs);
        coco_convert(gpa & ~s, len, private, tdcs.huge_pages);
        tcg_exclusive_end(cs, x);
        gpa += len;
        if (gpa >= end) {
            return TDG_VP_VMCALL_SUCCESS;
        }
        if (cpu_test_interrupt(cs, CPU_INTERRUPT_HARD | CPU_INTERRUPT_NMI)) {
            env->regs[R_R11] = gpa;
            return TDG_VP_VMCALL_RETRY;
        }
    }
}

/*
 * CPUID as KVM has it, whose user Nephrite plays: with KVM's identity but none
 * of its features, and the rates of the TSC and the APIC timer in kHz in leaf
 * 4000_0010h, from which OVMF learns the latter.
 */
static void vmcall_cpuid(CPUX86State *env, uint32_t leaf, uint32_t subleaf,
                         uint32_t c[4])
{
    switch (leaf) {
    case 0x40000000:
        c[0] = 0x40000010;
        memcpy(&c[1], "KVMKVMKVM\0\0\0", 12);
        break;
    case 0x40000001 ... 0x4000000f:
        memset(c, 0, 4 * sizeof(c[0]));
        break;
    case 0x40000010:
        memset(c, 0, 4 * sizeof(c[0]));
        c[0] = tdcs.tsc_khz;
        c[1] = NANOSECONDS_PER_SECOND / TDX_APIC_BUS_CYCLES_NS / 1000;
        break;
    default:
        cpu_x86_cpuid(env, leaf, subleaf, &c[0], &c[1], &c[2], &c[3]);
        break;
    }
}

/* What Nephrite answers KVM's exits with goes for TCG, too. */
static uint64_t vmcall_kvm_exit(CPUX86State *env, uint64_t leaf)
{
    X86CPU *cpu = env_archcpu(env);
    g_autofree struct kvm_run *run = g_new0(struct kvm_run, 1);
    uint64_t s = env->coco.s_bit, r12 = env->regs[R_R12], ret;

    bql_lock();
    switch (leaf) {
    case TDVMCALL_GET_TD_VM_CALL_INFO:
        ret = TDG_VP_VMCALL_SUCCESS;
        run->tdx.get_tdvmcall_info.leaf = r12;
        if (r12 == 1) {
            tdx_handle_get_tdvmcall_info(cpu, run);
        } else if (r12) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        env->regs[R_R11] = run->tdx.get_tdvmcall_info.r11;
        env->regs[R_R12] = run->tdx.get_tdvmcall_info.r12;
        env->regs[R_R13] = run->tdx.get_tdvmcall_info.r13;
        env->regs[R_R14] = run->tdx.get_tdvmcall_info.r14;
        break;
    case TDVMCALL_GET_QUOTE:
        if (!(r12 & s)) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        run->tdx.get_quote.gpa = r12 & ~s;
        run->tdx.get_quote.size = env->regs[R_R13];
        tdx_handle_get_quote(cpu, run);
        ret = run->tdx.get_quote.ret;
        break;
    default:
        run->tdx.setup_event_notify.vector = r12;
        tdx_handle_setup_event_notify_interrupt(cpu, run);
        ret = run->tdx.setup_event_notify.ret;
        break;
    }
    bql_unlock();
    return ret;
}

static G_NORETURN void vmcall_fatal(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    g_autofree struct kvm_run *run = g_new0(struct kvm_run, 1);

    for (int i = 0; i < 16; i++) {
        run->system_event.data[i] = env->regs[i];
    }
    bql_lock();
    if (tdx_handle_report_fatal_error(env_archcpu(env), run) < 0) {
        cpu_exit(cs);
    }
    bql_unlock();
    g_free(g_steal_pointer(&run));
    do_end_instruction(env);
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/*
 * A sub-function, with the registers that the hypervisor sees; whether the
 * vCPU halts.
 */
static bool vmcall(CPUX86State *env)
{
    uint64_t *r = env->regs, r12 = r[R_R12], r13 = r[R_R13];
    uint64_t r14 = r[R_R14], r15 = r[R_R15], leaf = r[R_R11];
    uint64_t ret = TDG_VP_VMCALL_SUCCESS, val;

    if (r[R_R10]) {
        /* A hypercall of KVM's own: TCG has none (KVM_ENOSYS). */
        r[R_R10] = -1000;
        return false;
    }
    switch (leaf) {
    case VMX_EXIT_CPUID: {
        uint32_t c[4];

        vmcall_cpuid(env, r12, r13, c);
        r[R_R12] = c[0];
        r[R_R13] = c[1];
        r[R_R14] = c[2];
        r[R_R15] = c[3];
        break;
    }
    case VMX_EXIT_HLT:
        r[R_R10] = ret;
        return true;
    case VMX_EXIT_IO: {
        uint8_t buf[8] = { 0 };

        if ((r12 != 1 && r12 != 2 && r12 != 4) || r13 > 1) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        stq_le_p(buf, r13 ? r15 : 0);
        address_space_rw(&address_space_io, (uint16_t)r14,
                         cpu_get_mem_attrs(env), buf, r12, r13);
        if (!r13) {
            r[R_R11] = ldq_le_p(buf);
        }
        break;
    }
    case VMX_EXIT_RDMSR:
        if (vmcall_msr(r12, false) && x86_cpu_rdmsr(env, r12, &val)) {
            r[R_R11] = val;
        } else {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
        }
        break;
    case VMX_EXIT_WRMSR:
        if (!vmcall_msr(r12, true) || !x86_cpu_wrmsr(env, r12, r13)) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
        }
        break;
    case VMX_EXIT_EPT_VIOLATION: {
        /* #VE.RequestMMIO */
        uint64_t s = env->coco.s_bit;
        uint8_t buf[8] = { 0 };

        if (!is_power_of_2(r12) || r12 > 8 || r13 > 1 || !(r14 & s) ||
            !((r14 + r12 - 1) & s)) {
            ret = TDG_VP_VMCALL_INVALID_OPERAND;
            break;
        }
        stq_le_p(buf, r13 ? r15 : 0);
        x86_coco_mmio(env, r14 & ~s, buf, r12, r13);
        if (!r13) {
            r[R_R11] = ldq_le_p(buf);
        }
        break;
    }
    case VMCALL_MAP_GPA:
        ret = vmcall_map_gpa(env, r12, r13);
        break;
    case VMCALL_REPORT_FATAL_ERROR:
        vmcall_fatal(env);
    case TDVMCALL_GET_TD_VM_CALL_INFO:
    case TDVMCALL_GET_QUOTE:
    case TDVMCALL_SETUP_EVENT_NOTIFY_INTERRUPT:
        ret = vmcall_kvm_exit(env, leaf);
        break;
    default:
        /*
         * Instruction.WBINVD among them, which GetTdVmCallInfo has a bit for:
         * KVM has neither (tdcall_to_vmx_exit_reason()).
         */
        ret = VMCALL_SUBFUNC_UNSUPPORTED;
        break;
    }
    r[R_R10] = ret;
    return false;
}

/* RAX, RCX, and RSP are never passed on, and RBP not with NO_RBP_MOD. */
uint64_t tdx_vmcall_check(CPUX86State *env)
{
    uint64_t reserved = 0xffffffff00000000ULL | 1 << R_EAX | 1 << R_ECX |
                        1 << R_ESP;

    if (tdcs.config_flags & CONFIG_FLAGS_NO_RBP_MOD) {
        reserved |= 1 << R_EBP;
    }
    return env->regs[R_ECX] & reserved ? TDX_OPERAND_INVALID | OPERAND_RCX
                                       : TDX_SUCCESS;
}

/*
 * TDG.VP.VMCALL (ABI, 5.6.26; GHCI, chapter 3). The TD's registers that RCX
 * names are the VMM's to read and to write; it sees 0 in the others, and
 * changes none of them.
 */
void tdx_vmcall(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    const uint32_t own = ~env->regs[R_ECX] & 0xffff & ~(1 << R_ECX);
    uint64_t saved[16], blocked;
    bool halt;

    env->regs[R_EAX] = TDX_SUCCESS;
    memcpy(saved, env->regs, sizeof(saved));
    for (int i = 0; i < 16; i++) {
        if (own >> i & 1) {
            env->regs[i] = 0;
        }
    }
    blocked = env->regs[R_R12];
    halt = vmcall(env);
    for (int i = 0; i < 16; i++) {
        if (own >> i & 1) {
            env->regs[i] = saved[i];
        }
    }
    if (halt) {
        /*
         * R12 says whether interrupts are blocked: where it is 0, they end
         * the wait even while RFLAGS.IF is clear.
         */
        env->mwait_halted = true;
        env->mwait_masked = !(blocked & 1);
        env->monitor_memory = false;
        do_end_instruction(env);
        cs->halted = 1;
        cs->exception_index = EXCP_HLT;
        cpu_loop_exit(cs);
    }
}
