/*
 * Confidential guests under TCG: what the processor does for them
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "cpu.h"
#include "coco.h"
#include "accel/tcg/confidential.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "exec/cputlb.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "confidential-guest.h"
#include "cpu-internal.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/i386/apic.h"
#include "hw/i386/apic_internal.h"
#include "kvm/tdx.h"
#include "sev.h"
#include "svm.h"
#include "exec/icount.h"
#include "system/cpus.h"
#include "system/memory.h"
#include "system/runstate.h"
#include "tcg/helper-tcg.h"
#include "tcg/insn-start-words.h"

X86CocoState x86_coco;

void x86_coco_init(X86CocoType type, uint64_t c_bit, uint64_t s_bit)
{
    static bool done;

    x86_coco = (X86CocoState) {
        .type = type,
        .c_bit = c_bit,
        .s_bit = s_bit,
    };
    if (!done) {
        coco_mem_init();
        done = true;
    } else {
        coco_mem_restart();
        x86_ghcb_restart();
    }
}

void x86_coco_cpu_realize(X86CPU *cpu)
{
    CPUX86State *env = &cpu->env;

    if (x86_coco.type == X86_COCO_NONE) {
        return;
    }
    env->coco.type = x86_coco.type;
    env->coco.c_bit = x86_coco.c_bit;
    env->coco.s_bit = x86_coco.s_bit;
    coco_mem_cpu_init(CPU(cpu));
}

/*
 * No hypervisor can run nested guests of a confidential guest, whose control
 * structures it cannot read. KVM offers no guest MONITOR, MWAIT, and RDPRU,
 * which are #VC to a SEV-ES guest, nor their extensions.
 */
uint64_t x86_coco_supported_features(FeatureWord w, uint64_t features)
{
    FeatureWordInfo *wi = &feature_word_info[w];

    if (x86_coco.type == X86_COCO_NONE || wi->type != CPUID_FEATURE_WORD) {
        return features;
    }
    switch (w) {
    case FEAT_1_ECX:
        features &= ~(uint64_t)CPUID_EXT_VMX;
        if (x86_coco.type >= X86_COCO_SEV_ES) {
            features &= ~(uint64_t)CPUID_EXT_MONITOR;
        }
        break;
    case FEAT_8000_0001_ECX:
        features &= ~(uint64_t)(CPUID_EXT3_SVM | CPUID_EXT3_SKINIT);
        if (x86_coco.type >= X86_COCO_SEV_ES) {
            features &= ~(uint64_t)CPUID_EXT3_MWAITX;
        }
        break;
    case FEAT_8000_0008_EBX:
        if (x86_coco.type >= X86_COCO_SEV_ES) {
            features &= ~(uint64_t)CPUID_8000_0008_EBX_RDPRU;
        }
        break;
    case FEAT_SVM:
        return 0;
    default:
        break;
    }
    return x86_confidential_guest_adjust_cpuid_features(
        X86_CONFIDENTIAL_GUEST(current_machine->cgs), wi->cpuid.eax,
        wi->cpuid.ecx, wi->cpuid.reg, features);
}

/* The machine's reset, after the vCPU's registers have been. */
void x86_coco_cpu_reset(X86CPU *cpu)
{
    CPUX86State *env = &cpu->env;

    if (x86_coco.type < X86_COCO_SEV_ES) {
        return;
    }
    env->coco.features = x86_coco.features;
    env->coco.wait_sipi = !cpu_is_bsp(cpu);
    env->coco.started = cpu_is_bsp(cpu);
    env->coco.hold = X86_COCO_HOLD_NONE;
    env->coco.sipi_early = false;
    env->coco.ghcb_registered = -1;
    env->coco.offline = false;
    env->coco.leaving = false;
    env->coco.alternate = false;
    env->coco.vmpl = 0;
    env->coco.slot = 0;
    env->coco.vtom_on = x86_coco.features & SVM_SEV_FEAT_VTOM;
    env->coco.vtom = x86_coco.vtom;
    env->coco.savic_registered = 0;
    env->coco.doorbell = (X86CocoDoorbell) { 0 };
    if (x86_coco.type == X86_COCO_SEV_SNP) {
        x86_savic_load(env, 0);
    }
    env->coco.tsc_scale = 0;
    env->coco.tsc_offset = 0;
    if (x86_coco.type != X86_COCO_TDX) {
        if (x86_coco.tsc_khz) {
            env->coco.tsc_scale = x86_coco_tsc_scale(x86_coco.tsc_khz);
        }
        sev_es_set_reset_vector(CPU(cpu));
        x86_ghcb_reset(env);
        if (x86_coco.type == X86_COCO_SEV_SNP) {
            x86_snp_reset(env);
        }
        return;
    }
#ifdef CONFIG_TDX
    /* The first one has the TD created, as the first vCPU of KVM's does. */
    tdx_pre_create_vcpu(CPU(cpu), &error_fatal);
#endif
}

/*
 * A TD's is in x2APIC mode for good, its timer's clock at 25 MHz. Secure AVIC
 * has the x2APIC's interface only (15.36.21.1), and so do the events of the
 * GHCB that Restricted Injection has in place of an APIC (56421 rev. 2.04,
 * 4.1.11 and 5.2).
 */
void x86_coco_cpu_after_reset(X86CPU *cpu)
{
    for (int i = 1; i < APIC_VMPL_NB; i++) {
        APICCommonState *s = cpu->env.coco.vmpls[i].apic;

        if (s) {
            apic_designate_bsp(s, cpu_is_bsp(cpu));
            device_cold_reset(DEVICE(s));
        }
    }
    if (x86_coco.multi_vmpl) {
        /* CPUID is as this one has it, not as that of the last VMPL. */
        apic_select(cpu->apic_state);
    }
    if ((x86_coco.features & (SVM_SEV_FEAT_SECURE_AVIC |
                              SVM_SEV_FEAT_RESTRICTED_INJ)) &&
        cpu->apic_state) {
        cpu_set_apic_base(cpu->apic_state,
                          APIC_DEFAULT_ADDRESS | MSR_IA32_APICBASE_ENABLE |
                          MSR_IA32_APICBASE_EXTD |
                          (cpu_is_bsp(cpu) ? MSR_IA32_APICBASE_BSP : 0));
    }
#ifdef CONFIG_TDX
    if (x86_coco.type == X86_COCO_TDX && cpu->apic_state) {
        cpu_set_apic_base(cpu->apic_state,
                          APIC_DEFAULT_ADDRESS | MSR_IA32_APICBASE_ENABLE |
                          MSR_IA32_APICBASE_EXTD |
                          (cpu_is_bsp(cpu) ? MSR_IA32_APICBASE_BSP : 0));
        cpu->apic_state->cycle_ns = TDX_APIC_BUS_CYCLES_NS;
    }
#endif
}

bool x86_coco_apic_realize(X86CPU *cpu, Error **errp)
{
    X86CocoVMPL *vmpls = cpu->env.coco.vmpls;

    vmpls[0].apic = cpu->apic_state;
    if (!x86_coco.multi_vmpl) {
        return true;
    }
    for (int i = 1; i < APIC_VMPL_NB; i++) {
        g_autofree char *name = g_strdup_printf("lapic-vmpl%d", i);
        APICCommonState *s = APIC_COMMON(
            object_new_with_class(object_get_class(OBJECT(cpu->apic_state))));

        object_property_add_child(OBJECT(cpu), name, OBJECT(s));
        object_unref(OBJECT(s));
        s->cpu = cpu;
        s->vmpl = i;
        qdev_prop_set_uint32(DEVICE(s), "id", cpu->apic_id);
        vmpls[i].apic = s;
        if (!qdev_realize(DEVICE(s), NULL, errp)) {
            return false;
        }
    }
    return true;
}

void x86_coco_apic_unrealize(X86CPU *cpu)
{
    X86CocoVMPL *vmpls = cpu->env.coco.vmpls;

    if (vmpls[0].apic) {
        cpu->apic_state = vmpls[0].apic;
    }
    for (int i = 1; i < APIC_VMPL_NB; i++) {
        if (vmpls[i].apic) {
            object_unparent(OBJECT(vmpls[i].apic));
            vmpls[i].apic = NULL;
        }
    }
}

/*
 * MSR C001_0131h, SEV_STATUS (AMD64 Architecture Programmer's Manual Volume
 * 2, 24593 rev. 3.46, Table 15-32): SEV, SEV-ES, and SEV_FEATURES's bits from
 * bit 2 on.
 */
uint64_t x86_coco_sev_status(CPUX86State *env)
{
    return 1 | (env->coco.type >= X86_COCO_SEV_ES ? 2 : 0) |
           env->coco.features << 2;
}

bool x86_coco_vtom_msr(CPUX86State *env)
{
    return env->coco.vtom_on && (env->features[FEAT_8000_001F_EAX] &
                                 CPUID_8000_001F_EAX_VTOM_MSR);
}

/*
 * As Hyper-V does, which launches guests with virtual TOM: where it is one bit
 * of an address, above all of the guest's memory, that bit marks the shared
 * view of what is at the address without it. Else each page has one address.
 * The hypervisor's mapping stays where the launch has it, whatever the guest
 * makes of its own virtual TOM.
 */
hwaddr x86_coco_vtom_gpa(hwaddr gpa)
{
    uint64_t vtom = x86_coco.vtom;

    return is_power_of_2(vtom) && vtom >= x86_coco.ram_top ? gpa & ~vtom : gpa;
}

/*
 * The rate of TCG's TSC, which is the host's: measured once, against the
 * clock that the guest's other timers run by.
 */
uint32_t x86_coco_tsc_khz(void)
{
    static uint32_t khz;

    if (!khz) {
        if (icount_enabled()) {
            khz = NANOSECONDS_PER_SECOND / 1000;
        } else {
            int64_t t0 = get_clock(), t1;
            int64_t c0 = cpu_get_host_ticks(), c1;

            g_usleep(20000);
            t1 = get_clock();
            c1 = cpu_get_host_ticks();
            khz = muldiv64(c1 - c0, 1000000, t1 - t0);
        }
    }
    return khz;
}

uint64_t x86_coco_tsc_scale(uint32_t khz)
{
    return ((uint64_t)khz << 32) / x86_coco_tsc_khz();
}

uint32_t x86_coco_tsc_freq(uint32_t *factor)
{
    uint32_t khz = x86_coco.tsc_khz ?: x86_coco_tsc_khz();
    uint32_t mhz = DIV_ROUND_UP(khz, 1000);

    if (factor) {
        *factor = (mhz * 1000ULL - khz) * 100 / mhz;
    }
    return mhz;
}

/*
 * What the VMSA holds of the MSRs, and those that the processor lets no
 * hypervisor intercept or that Linux 7.3's KVM does not (sev_es_recalc_msr_
 * intercepts() and svm_recalc_msr_intercepts()).
 */
bool x86_coco_msr_direct(CPUX86State *env, uint32_t msr, bool write)
{
    switch (msr) {
    case MSR_AMD64_SEV_ES_GHCB:
    case MSR_AMD64_SEV:
    case MSR_EFER:
    case MSR_PAT:
    case MSR_STAR:
    case MSR_LSTAR:
    case MSR_CSTAR:
    case MSR_FMASK:
    case MSR_FSBASE:
    case MSR_GSBASE:
    case MSR_KERNELGSBASE:
    case MSR_IA32_SYSENTER_CS:
    case MSR_IA32_SYSENTER_ESP:
    case MSR_IA32_SYSENTER_EIP:
    case MSR_IA32_SPEC_CTRL:
    case MSR_IA32_DEBUGCTL:
    case MSR_LASTBRANCH_FROM_IP:
    case MSR_LASTBRANCH_TO_IP:
    case MSR_LASTINT_FROM_IP:
    case MSR_LASTINT_TO_IP:
        return true;
    case MSR_TSC_AUX:
        /* The processor swaps it with TscAuxVirtualization alone. */
        return (env->features[FEAT_8000_001F_EAX] &
                CPUID_8000_001F_EAX_TSC_AUX_VIRT) &&
               ((env->features[FEAT_8000_0001_EDX] & CPUID_EXT2_RDTSCP) ||
                (env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_RDPID));
    case MSR_IA32_PRED_CMD:
    case MSR_IA32_FLUSH_CMD:
        return write;
    case MSR_IA32_XSS:
        return env->features[FEAT_XSAVE] & CPUID_XSAVE_XSAVES;
    case MSR_IA32_U_CET:
    case MSR_IA32_S_CET:
    case MSR_IA32_PL0_SSP:
    case MSR_IA32_PL1_SSP:
    case MSR_IA32_PL2_SSP:
    case MSR_IA32_PL3_SSP:
        return env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_CET_SHSTK;
    case MSR_AMD64_GUEST_TSC_FREQ:
        return !write && (env->coco.features & SVM_SEV_FEAT_SECURE_TSC);
    case MSR_AMD64_VIRTUAL_TOM:
        return env->coco.vtom_on;
    case MSR_AMD64_SECURE_AVIC_CTL:
        return true;
    default:
        return false;
    }
}

/*
 * What Linux 7.3's KVM intercepts of a SEV-ES guest and the processor turns
 * into #VC with the exit code as its error code, all but the automatic exits
 * (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.35.4
 * and 15.35.5). The guest notices nothing of those.
 */
static bool sev_es_nae(CPUX86State *env, uint32_t type, uint64_t param)
{
    switch (type) {
    case SVM_EXIT_MSR:
        /* Secure AVIC looks at those of the x2APIC itself, once enabled. */
        if (env->coco.savic && (uint32_t)env->regs[R_ECX] >= MSR_APIC_START &&
            (uint32_t)env->regs[R_ECX] <= MSR_APIC_END) {
            return false;
        }
        return !x86_coco_msr_direct(env, env->regs[R_ECX], param);
    case SVM_EXIT_READ_DR7:
    case SVM_EXIT_WRITE_DR7:
    case SVM_EXIT_EXCP_BASE + EXCP01_DB:
        return !(env->coco.features & SVM_SEV_FEAT_DEBUG_SWAP);
    case SVM_EXIT_EXCP_BASE + EXCP11_ALGN:
    case SVM_EXIT_RDPMC:
    case SVM_EXIT_CPUID:
    case SVM_EXIT_RSM:
    case SVM_EXIT_INVD:
    case SVM_EXIT_INVLPGA:
    case SVM_EXIT_IOIO:
    case SVM_EXIT_TASK_SWITCH:
    case SVM_EXIT_VMRUN:
    case SVM_EXIT_VMMCALL:
    case SVM_EXIT_VMLOAD:
    case SVM_EXIT_VMSAVE:
    case SVM_EXIT_STGI:
    case SVM_EXIT_CLGI:
    case SVM_EXIT_SKINIT:
    case SVM_EXIT_ICEBP:
    case SVM_EXIT_WBINVD:
    case SVM_EXIT_MONITOR:
    case SVM_EXIT_MWAIT:
    case SVM_EXIT_RDPRU:
        return true;
    default:
        return false;
    }
}

void x86_coco_check_intercept(CPUX86State *env, uint32_t type,
                              uint64_t param, uintptr_t ra)
{
    if (env->coco.type == X86_COCO_TDX) {
        x86_tdx_check_intercept(env, type, param, ra);
        return;
    }
    if (sev_es_nae(env, type, param)) {
        raise_exception_err_ra(env, EXCP1D_VC, type, ra);
    }
}

static void G_GNUC_PRINTF(2, 0) coco_vstop(CPUState *cs, const char *fmt,
                                           va_list ap)
{
    bool locked = bql_locked();

    error_vreport(fmt, ap);
    if (!locked) {
        bql_lock();
    }
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_INTERNAL_ERROR);
    if (current_cpu) {
        cpu_stop_current();
    }
    if (!locked) {
        bql_unlock();
    }
}

void x86_coco_stop(CPUState *cs, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    coco_vstop(cs, fmt, ap);
    va_end(ap);
}

G_NORETURN void x86_coco_fatal(CPUX86State *env, uintptr_t ra,
                               const char *fmt, ...)
{
    CPUState *cs = env_cpu(env);
    va_list ap;

    va_start(ap, fmt);
    coco_vstop(cs, fmt, ap);
    va_end(ap);
    cpu_loop_exit_restore(cs, ra);
}

/*
 * The firmware's image is private by the host's choice, and edk2 looks for
 * flash there with shared accesses: no guest can know better.
 */
static bool coco_firmware_page(hwaddr gpa)
{
    ram_addr_t offset;
    RAMBlock *rb;

    RCU_READ_LOCK_GUARD();
    rb = coco_ram_block(gpa, &offset, NULL);
    return rb && !strcmp(rb->idstr, "pc.bios");
}

/* A strict host stops the guest, saying which instruction did what. */
static G_NORETURN void coco_refuse_convert(CPUX86State *env, hwaddr gpa,
                                           bool to_private, const char *how,
                                           uintptr_t ra)
{
    CPUState *cs = env_cpu(env);
    g_autoptr(GString) insn = g_string_new(NULL);
    uint8_t byte;
    vaddr pc;

    cpu_restore_state(cs, ra);
    pc = env->segs[R_CS].base + env->eip;
    for (int i = 0; i < 15 &&
         !cpu_memory_rw_debug(cs, pc + i, &byte, 1, false); i++) {
        g_string_append_printf(insn, " %02x", byte);
    }
    x86_coco_fatal(env, 0, "implicit-conversion=off: %s as %s memory at 0x%"
                   HWADDR_PRIx ", which is %s, by CPU %d's instruction at "
                   "%04x:%016" PRIx64 ":%s", how,
                   to_private ? "private" : "shared", gpa,
                   to_private ? "shared" : "private", cs->cpu_index,
                   env->segs[R_CS].selector, (uint64_t)env->eip, insn->str);
}

void x86_coco_implicit_convert(CPUX86State *env, hwaddr gpa, bool to_private,
                               const char *how, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);
    TCGExclusive x;

    /* SEV's and SEV-ES's pages only change the view that they are kept in. */
    if (x86_coco.strict && x86_coco.type >= X86_COCO_SEV_SNP) {
        if (to_private || !coco_firmware_page(gpa)) {
            coco_refuse_convert(env, gpa, to_private, how, ra);
        }
        qemu_log_mask(LOG_GUEST_ERROR, "coco: %s as shared memory of the "
                      "firmware's image at 0x%" HWADDR_PRIx "\n", how, gpa);
    }
    x = tcg_exclusive_begin(cs);
    gpa &= TARGET_PAGE_MASK;
    qemu_log_mask(CPU_LOG_MMU, "coco: 0x%" HWADDR_PRIx " becomes %s by an "
                  "access\n", gpa, to_private ? "private" : "shared");
    coco_convert(gpa, TARGET_PAGE_SIZE, to_private, false);
    tcg_exclusive_end(cs, x);
}

hwaddr x86_coco_translate(CPUX86State *env, vaddr linear, bool *priv,
                          uintptr_t ra)
{
    CPUState *cs = env_cpu(env);

    env->coco.translate = true;
    env->coco.translated_gpa = -1;
    x86_cpu_tlb_fill(cs, linear, 1, MMU_DATA_LOAD, cpu_mmu_index(cs, false),
                     false, ra);
    *priv = env->coco.translated_priv;
    return env->coco.translated_gpa;
}

/* The access never ends: KVM goes back to the guest for it to try again. */
static G_NORETURN void coco_retry(CPUX86State *env, hwaddr gpa,
                                  const char *what, uintptr_t ra)
{
    if (env->coco.retried != gpa) {
        env->coco.retried = gpa;
        qemu_log_mask(LOG_GUEST_ERROR, "coco: %s at 0x%" HWADDR_PRIx
                      " never ends\n", what, gpa);
    }
    cpu_loop_exit_restore(env_cpu(env), ra);
}

G_NORETURN void x86_coco_access_fault(CPUX86State *env, X86CocoAccess *a,
                                      X86CocoResult result, vaddr linear,
                                      uintptr_t ra)
{
    switch (result) {
    case COCO_ACCESS_ROM:
        /* KVM has no register to emulate the write with. */
        coco_retry(env, a->gpa, "a write to read-only memory", ra);
    case COCO_ACCESS_DENIED:
        /* So it is with a fault that the RMP's permissions bring. */
        coco_retry(env, a->gpa, "an access that the VMPL's permissions do not "
                   "allow", ra);
    case COCO_ACCESS_UNACCEPTED:
        if (env->coco.type == X86_COCO_TDX) {
            x86_tdx_pending(env, a, linear, ra);
        }
        /* 15.36.10: PAGE_NOT_VALIDATED, with the address in CR2. */
        env->cr[2] = linear;
        raise_exception_err_ra(env, EXCP1D_VC, SVM_VMEXIT_NOT_VALIDATED, ra);
    default:
        break;
    }
    if (a->priv && env->coco.type >= X86_COCO_SEV_SNP) {
        x86_coco_fatal(env, ra, "private access to 0x%" HWADDR_PRIx
                       ", which is no memory", a->gpa);
    }
    if (env->coco.type == X86_COCO_TDX) {
        x86_tdx_mmio(env, a, linear, ra);
    }
    /*
     * No memory is there: a nested page fault with a reserved bit set, as
     * the hypervisor makes them for devices (24593 rev. 3.46, 15.35.4).
     */
    raise_exception_err_ra(env, EXCP1D_VC, SVM_EXIT_NPF, ra);
}

/* Whether KVM would have to walk the page tables to emulate INSN. */
static bool sev_insn_needs_walk(const uint8_t *insn, int len, bool code64)
{
    bool rep = false;

    for (int i = 0; i < len; i++) {
        switch (insn[i]) {
        case 0x26: case 0x2e: case 0x36: case 0x3e: case 0x64: case 0x65:
        case 0x66: case 0x67: case 0xf0:
            break;
        case 0xf2: case 0xf3:
            rep = true;
            break;
        case 0x40 ... 0x4f:
            if (!code64) {
                return false;
            }
            break;
        case 0xa4 ... 0xa7:
            /* MOVS and CMPS have two operands in memory. */
            return true;
        case 0xaa ... 0xaf:
            return rep;
        default:
            return false;
        }
    }
    return false;
}

/*
 * A SEV guest's data access to a device, which KVM emulates by the bytes of
 * the instruction that the processor gives it, but without the guest's page
 * tables and memory, which it reads as ciphertext. It gets by with the address
 * of the nested page fault, but not for repeated string instructions and those
 * with a second operand in memory: its walk ends in a page fault that it gives
 * to the guest (emulator_can_use_gpa() in Linux 7.3's KVM).
 */
void x86_sev_emulate_access(CPUX86State *env, vaddr linear, bool write,
                            uintptr_t ra)
{
    CPUState *cs = env_cpu(env);
    uint64_t data[INSN_START_WORDS];
    uint8_t insn[15];
    int len = sizeof(insn);
    vaddr pc = env->eip;

    if (ra && cpu_unwind_state_data(cs, ra, data)) {
        pc = tcg_cflags_has(cs, CF_PCREL)
             ? (pc & TARGET_PAGE_MASK) | data[0]
             : data[0] - env->segs[R_CS].base;
    }
    pc += env->segs[R_CS].base;
    if (cpu_memory_rw_debug(cs, pc, insn, len, false)) {
        /* The next page is not there. */
        len = -(pc | TARGET_PAGE_MASK);
        if (len > sizeof(insn) ||
            cpu_memory_rw_debug(cs, pc, insn, len, false)) {
            return;
        }
    }
    if (sev_insn_needs_walk(insn, len, env->hflags & HF_CS64_MASK)) {
        qemu_log_mask(LOG_GUEST_ERROR, "SEV: the hypervisor cannot emulate a "
                      "string instruction's access to the device at linear "
                      "address 0x%" VADDR_PRIx "\n", linear);
        env->cr[2] = linear;
        raise_exception_err_ra(env, EXCP0E_PAGE,
                               (write ? PG_ERROR_W_MASK : 0) |
                               ((env->hflags & HF_CPL_MASK) == 3 ?
                                PG_ERROR_U_MASK : 0), ra);
    }
}

/* Where the guest moved its local APIC, the vCPU's own is at that address. */
void x86_coco_mmio(CPUX86State *env, hwaddr gpa, void *buf, unsigned int len,
                   bool write)
{
    CPUState *cs = env_cpu(env);
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;

    gpa = x86_coco_vtom_gpa(gpa);
    if (env->apic_moved) {
        if ((gpa & TARGET_PAGE_MASK) == env->apic_moved_base) {
            attrs = (MemTxAttrs) { .avic = 1 };
            gpa = X86_OWN_APIC | (gpa & ~TARGET_PAGE_MASK);
        } else if ((gpa & TARGET_PAGE_MASK) == APIC_DEFAULT_ADDRESS) {
            attrs = (MemTxAttrs) { .avic = 1 };
            gpa = X86_OWN_APIC_HOLE | (gpa & ~TARGET_PAGE_MASK);
        }
    }
    address_space_rw(cpu_addressspace(cs, attrs), gpa, attrs, buf, len, write);
}

/*
 * The vCPU stops, and its local APIC is reset, but the hypervisor cannot
 * reset the registers in its VMSA (SEV-ES Guest-Hypervisor Communication
 * Block Standardization, 56421 rev. 2.04, 4.3.1). The BSP goes on.
 */
void x86_coco_init_ipi(X86CPU *cpu)
{
    CPUState *cs = CPU(cpu);
    CPUX86State *env = &cpu->env;

    cpu_reset_interrupt(cs, CPU_INTERRUPT_INIT);
    if (env->coco.type == X86_COCO_TDX) {
        /*
         * KVM blocks it for TDs (vt_apic_init_signal_blocked()), whose vCPUs
         * all start at the reset vector.
         */
        qemu_log_mask(LOG_GUEST_ERROR, "TDX: an INIT, which no TD gets\n");
        return;
    }
    if (env->coco.features & SVM_SEV_FEAT_RESTRICTED_INJ) {
        /* The guest has to use SNP AP Creation (56421 rev. 2.04, 4.3.1). */
        qemu_log_mask(LOG_GUEST_ERROR, "SEV-SNP: INIT for CPU %d, which has "
                      "Restricted Injection, does nothing\n", cs->cpu_index);
        return;
    }
    if (env->coco.offline && !env->coco.vmpls[env->coco.slot].init_vmsa) {
        return;
    }
    apic_init_reset(cpu->apic_state);
    x86_snp_init_ipi(env);
    if (!cpu_is_bsp(cpu)) {
        env->coco.wait_sipi = true;
        env->coco.sipi_early = false;
        cs->halted = 1;
    }
}

void x86_coco_sipi(X86CPU *cpu)
{
    CPUState *cs = CPU(cpu);
    CPUX86State *env = &cpu->env;

    if (!env->coco.wait_sipi ||
        (env->coco.features & SVM_SEV_FEAT_RESTRICTED_INJ)) {
        return;
    }
    env->coco.wait_sipi = false;
    cs->halted = 0;
    if (!env->coco.started) {
        env->coco.started = true;
    } else if (env->coco.hold == X86_COCO_HOLD_NONE) {
        /*
         * An AP that says it is done just before it asks for a reset hold,
         * as edk2's do, can be started again in between. KVM loses the SIPI
         * then, but the vCPUs here are more likely to be that much apart.
         */
        qemu_log_mask(LOG_GUEST_ERROR, "coco: a SIPI for CPU %d comes before "
                      "its AP reset hold, where KVM would lose it\n",
                      cs->cpu_index);
        env->coco.sipi_early = true;
    } else {
        x86_ghcb_hold_sipi(env);
    }
}
