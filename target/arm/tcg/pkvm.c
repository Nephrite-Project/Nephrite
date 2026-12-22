/*
 * Protected guests of pKVM under TCG
 *
 * What a guest meets that Linux's KVM for Arm runs in protected mode: the
 * hypercalls by which it shares memory with the host, as Linux 7.3 documents
 * them (Documentation/virt/kvm/arm/hypercalls.rst and pkvm.rst), and the
 * part of the processor that its hypervisor lets it have.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qom/object_interfaces.h"
#include "cpu.h"
#include "cpregs.h"
#include "cpu-features.h"
#include "internals.h"
#include "pkvm.h"
#include "accel/tcg/confidential.h"
#include "hw/arm/pkvm.h"
#include "hw/core/resettable.h"
#include "system/confidential-guest-support.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/reset.h"
#include "system/tcg.h"
#include "target/arm/kvm-consts.h"

/* The unit that memory is shared in: the page size of KVM's host. */
#define GRANULE_SIZE 4096

/* SMC Calling Convention, DEN0028 1.6. */
#define SMCCC_VERSION               0x80000000
#define SMCCC_VERSION_1_1           0x10001
#define SMCCC_SUCCESS               0
#define SMCCC_INVALID_PARAMETER     (-3)

#define KVM_HYP_UID                 0x8600ff01
#define KVM_HYP_FEATURES            0x86000000
#define KVM_HYP_MEMINFO             0xc6000002
#define KVM_HYP_MEM_SHARE           0xc6000003
#define KVM_HYP_MEM_UNSHARE         0xc6000004

struct PkvmGuest {
    ConfidentialGuestSupport parent_obj;

    ResettableState reset_state;
};

OBJECT_DECLARE_SIMPLE_TYPE(PkvmGuest, PKVM_GUEST)

bool arm_pkvm;

static struct {
    MemoryRegion *mr;
    RAMBlock *ram;
    hwaddr base;
    uint64_t size;
} pkvm;

/*
 * The processor
 */

/* The most that a field of an ID register says. */
typedef struct FieldLimit {
    uint8_t reg;
    uint8_t shift;
    uint8_t max;
} FieldLimit;

#define LIMIT(REG, FIELD, MAX) \
    { REG ## _EL1_IDX, R_ ## REG ## _ ## FIELD ## _SHIFT, MAX }

/* The fields that say 0xf where there is nothing, and what they are at most. */
static const FieldLimit signed_limits[] = {
    LIMIT(ID_AA64PFR0, FP, 1),
    LIMIT(ID_AA64PFR0, ADVSIMD, 1),
    LIMIT(ID_AA64MMFR0, TGRAN4, 0),
    LIMIT(ID_AA64MMFR0, TGRAN64, 0),
};

/* The others that there can be anything in. */
static const FieldLimit limits[] = {
    /* There is no AArch32. */
    LIMIT(ID_AA64PFR0, EL0, 1),
    LIMIT(ID_AA64PFR0, EL1, 1),
    LIMIT(ID_AA64PFR0, GIC, 1),
    LIMIT(ID_AA64PFR0, RAS, 1),
    LIMIT(ID_AA64PFR0, SVE, 1),
    LIMIT(ID_AA64PFR0, DIT, 1),
    LIMIT(ID_AA64PFR0, CSV2, 1),
    LIMIT(ID_AA64PFR0, CSV3, 1),
    LIMIT(ID_AA64PFR1, BT, 1),
    LIMIT(ID_AA64PFR1, SSBS, 2),
    LIMIT(ID_AA64MMFR0, PARANGE, 2),
    LIMIT(ID_AA64MMFR0, ASIDBITS, 2),
    LIMIT(ID_AA64MMFR0, BIGEND, 1),
    LIMIT(ID_AA64MMFR0, SNSMEM, 1),
    LIMIT(ID_AA64MMFR0, BIGENDEL0, 1),
    LIMIT(ID_AA64MMFR0, TGRAN16, 1),
    LIMIT(ID_AA64MMFR0, EXS, 1),
    LIMIT(ID_AA64MMFR1, HAFDBS, 2),
    LIMIT(ID_AA64MMFR1, VMIDBITS, 2),
    LIMIT(ID_AA64MMFR1, HPDS, 2),
    LIMIT(ID_AA64MMFR1, PAN, 3),
    LIMIT(ID_AA64MMFR1, SPECSEI, 1),
    LIMIT(ID_AA64MMFR1, ETS, 1),
    LIMIT(ID_AA64MMFR1, CMOW, 1),
    LIMIT(ID_AA64MMFR2, CNP, 1),
    LIMIT(ID_AA64MMFR2, UAO, 1),
    LIMIT(ID_AA64MMFR2, IESB, 1),
    LIMIT(ID_AA64MMFR2, AT, 1),
    LIMIT(ID_AA64MMFR2, IDS, 1),
    LIMIT(ID_AA64MMFR2, TTL, 1),
    LIMIT(ID_AA64MMFR2, BBM, 2),
    LIMIT(ID_AA64MMFR2, E0PD, 1),
    LIMIT(ID_AA64ISAR1, DPB, 2),
    LIMIT(ID_AA64ISAR1, APA, 1),
    LIMIT(ID_AA64ISAR1, API, 1),
    LIMIT(ID_AA64ISAR1, JSCVT, 1),
    LIMIT(ID_AA64ISAR1, FCMA, 1),
    LIMIT(ID_AA64ISAR1, LRCPC, 3),
    LIMIT(ID_AA64ISAR1, GPA, 1),
    LIMIT(ID_AA64ISAR1, GPI, 1),
    LIMIT(ID_AA64ISAR1, FRINTTS, 1),
    LIMIT(ID_AA64ISAR1, SB, 1),
    LIMIT(ID_AA64ISAR1, SPECRES, 2),
    LIMIT(ID_AA64ISAR1, BF16, 2),
    LIMIT(ID_AA64ISAR1, DGH, 1),
    LIMIT(ID_AA64ISAR1, I8MM, 1),
    LIMIT(ID_AA64ISAR2, GPA3, 1),
    LIMIT(ID_AA64ISAR2, APA3, 1),
    LIMIT(ID_AA64ISAR2, ATS1A, 1),
};

/* ID registers, by op0 to op2, which are in one block of the encodings. */
static bool is_feature_reg(int op0, int op1, int crn, int crm, int op2)
{
    return op0 == 3 && op1 == 0 && crn == 0 && crm > 0;
}

void arm_pkvm_restrict_cpu(ARMCPU *cpu)
{
#define DEF(NAME, OP0, OP1, CRN, CRM, OP2) \
    [NAME ## _IDX] = is_feature_reg(OP0, OP1, CRN, CRM, OP2),
#define DEF_MUX(...)
    const bool feature[NUM_ID_IDX] = {
#include "target/arm/cpu-sysregs.h.inc"
    };
#undef DEF
#undef DEF_MUX
    uint64_t *regs = cpu->isar.idregs;
    uint64_t old[NUM_ID_IDX];

    if (!arm_feature(&cpu->env, ARM_FEATURE_AARCH64)) {
        error_report("A protected guest needs a 64-bit CPU");
        exit(1);
    }
    if (object_property_find(OBJECT(cpu), "pmu")) {
        object_property_set_bool(OBJECT(cpu), "pmu", false, &error_abort);
    }

    memcpy(old, regs, sizeof(old));
    for (int i = 0; i < NUM_ID_IDX; i++) {
        if (feature[i] && i != ID_AA64ISAR0_EL1_IDX) {
            regs[i] = 0;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(limits); i++) {
        const FieldLimit *l = &limits[i];

        regs[l->reg] |= MIN(extract64(old[l->reg], l->shift, 4),
                            (uint64_t)l->max) << l->shift;
    }
    for (int i = 0; i < ARRAY_SIZE(signed_limits); i++) {
        const FieldLimit *l = &signed_limits[i];
        uint64_t value = extract64(old[l->reg], l->shift, 4);

        regs[l->reg] |= (value == 0xf ? value : MIN(value, l->max))
                        << l->shift;
    }
    /* What these fields say where there is nothing. */
    FIELD_DP64_IDREG(&cpu->isar, ID_AA64PFR1, MTE_FRAC, 0xf);
    FIELD_DP64_IDREG(&cpu->isar, ID_AA64MMFR4, E2H0, 0xf);
    FIELD_DP64_IDREG(&cpu->isar, ID_AA64DFR0, DOUBLELOCK, 0xf);
    FIELD_DP64_IDREG(&cpu->isar, ID_AA64DFR0, MTPMU, 0xf);
}

/* The debug registers read as zero, and writes to them do nothing. */
static void restrict_debug(ARMCPU *cpu)
{
    static const uint32_t regs[] = {
        ENCODE_AA64_CP_REG(2, 0, 0, 0, 4),      /* DBGBVR0_EL1 */
        ENCODE_AA64_CP_REG(2, 0, 0, 0, 5),      /* DBGBCR0_EL1 */
        ENCODE_AA64_CP_REG(2, 0, 0, 0, 6),      /* DBGWVR0_EL1 */
        ENCODE_AA64_CP_REG(2, 0, 0, 0, 7),      /* DBGWCR0_EL1 */
        ENCODE_AA64_CP_REG(2, 0, 0, 2, 2),      /* MDSCR_EL1 */
        ENCODE_AA64_CP_REG(2, 0, 1, 0, 4),      /* OSLAR_EL1 */
        ENCODE_AA64_CP_REG(2, 0, 1, 1, 4),      /* OSLSR_EL1 */
        ENCODE_AA64_CP_REG(2, 0, 1, 3, 4),      /* OSDLR_EL1 */
    };

    for (int i = 0; i < ARRAY_SIZE(regs); i++) {
        /* The CPU's own copy, which it has made for itself. */
        ARMCPRegInfo *ri = (ARMCPRegInfo *)get_arm_cp_reginfo(cpu->cp_regs,
                                                              regs[i]);

        if (ri) {
            ri->type = ARM_CP_CONST | ARM_CP_NO_RAW;
            ri->access = PL1_RW;
            ri->accessfn = NULL;
            ri->resetvalue = 0;
            ri->resetfn = NULL;
            ri->fieldoffset = 0;
        }
    }
}

/*
 * Memory
 */

static int64_t pkvm_mem_share(const uint64_t *x, bool share)
{
    uint64_t ipa = x[1];
    ram_addr_t offset = ipa - pkvm.base;

    if (x[2] || x[3] || !QEMU_IS_ALIGNED(ipa, GRANULE_SIZE)) {
        return SMCCC_INVALID_PARAMETER;
    }
    if (ipa < pkvm.base || offset >= pkvm.size) {
        qemu_log_mask(LOG_GUEST_ERROR, "pKVM: the guest shares 0x%" PRIx64
                      ", which is not RAM\n", ipa);
        return SMCCC_INVALID_PARAMETER;
    }
    /* A page that is in this state already cannot get into it. */
    if (ram_block_guard_get(pkvm.ram, offset) != share) {
        return SMCCC_INVALID_PARAMETER;
    }
    /* What the page holds stays there, either way. */
    ram_block_guard_set(pkvm.ram, offset, GRANULE_SIZE, !share);
    return SMCCC_SUCCESS;
}

bool arm_pkvm_hvc(ARMCPU *cpu)
{
    uint64_t *x = cpu->env.xregs;
    uint64_t ret[4] = { 0 };

    switch ((uint32_t)x[0]) {
    case SMCCC_VERSION:
        x[0] = SMCCC_VERSION_1_1;
        return true;
    case QEMU_PSCI_1_0_FN_PSCI_FEATURES:
        if ((uint32_t)x[1] != SMCCC_VERSION) {
            return false;
        }
        x[0] = QEMU_PSCI_RET_SUCCESS;
        return true;
    case KVM_HYP_UID:
        /* 28b46fb6-2ec5-11e9-a9ca-4b564d003a74 */
        ret[0] = 0xb66fb428;
        ret[1] = 0xe911c52e;
        ret[2] = 0x564bcaa9;
        ret[3] = 0x743a004d;
        break;
    case KVM_HYP_FEATURES:
        /* A bit for each function: itself, and the three below. */
        ret[0] = 1 << 0 | 1 << 2 | 1 << 3 | 1 << 4;
        break;
    case KVM_HYP_MEMINFO:
        ret[0] = x[1] || x[2] || x[3] ? SMCCC_INVALID_PARAMETER
                                      : GRANULE_SIZE;
        break;
    case KVM_HYP_MEM_SHARE:
        ret[0] = pkvm_mem_share(x, true);
        break;
    case KVM_HYP_MEM_UNSHARE:
        ret[0] = pkvm_mem_share(x, false);
        break;
    default:
        return false;
    }
    memcpy(x, ret, sizeof(ret));
    return true;
}

/*
 * The guest
 */

/* Before the reset loads the image again: nothing of the last guest stays. */
static void pkvm_guest_reset_enter(Object *obj, ResetType type)
{
    if (!pkvm.ram) {
        return;
    }
    tcg_private_ram_seal(false);
    ram_block_guard_set(pkvm.ram, 0, pkvm.size, false);
    tcg_clear_ram(pkvm.mr, NULL, true);
}

/*
 * The hypervisor takes a page from the host when the guest first touches it.
 * All of them are taken here from the start, with what the reset loaded.
 */
static void pkvm_guest_reset_exit(Object *obj, ResetType type)
{
    if (!pkvm.ram) {
        return;
    }
    ram_block_guard_set(pkvm.ram, 0, pkvm.size, true);
    tcg_exclusive_flush_tlbs();
    tcg_private_ram_seal(true);
}

bool arm_machine_is_pkvm(MachineState *ms)
{
    return ms->cgs && object_dynamic_cast(OBJECT(ms->cgs), TYPE_PKVM_GUEST);
}

void arm_pkvm_init(MachineState *ms, hwaddr base)
{
    CPUState *cs;

    if (!memory_region_is_ram(ms->ram) || !ms->ram->ram_block) {
        error_report("A protected guest's RAM has to come from one memory "
                     "backend");
        exit(1);
    }
    if (ms->maxram_size > ms->ram_size) {
        error_report("A protected guest's memory cannot be hotplugged");
        exit(1);
    }
    pkvm.mr = ms->ram;
    pkvm.ram = ms->ram->ram_block;
    pkvm.base = base;
    pkvm.size = ms->ram_size;
    tcg_private_ram_init(pkvm.ram);
    CPU_FOREACH(cs) {
        restrict_debug(ARM_CPU(cs));
    }
    arm_pkvm = true;
    qemu_register_resettable(OBJECT(ms->cgs));
}

static int pkvm_guest_tcg_init(ConfidentialGuestSupport *cgs, Error **errp)
{
    /* The machine goes on with it: arm_pkvm_init(). */
    cgs->ready = true;
    return 0;
}

static int pkvm_guest_kvm_init(ConfidentialGuestSupport *cgs, Error **errp)
{
    error_setg(errp, "pkvm-guest needs TCG");
    return -1;
}

static ResettableState *pkvm_guest_reset_state(Object *obj)
{
    return &PKVM_GUEST(obj)->reset_state;
}

OBJECT_DEFINE_SIMPLE_TYPE_WITH_INTERFACES(PkvmGuest, pkvm_guest, PKVM_GUEST,
                                          CONFIDENTIAL_GUEST_SUPPORT,
                                          { TYPE_USER_CREATABLE },
                                          { TYPE_RESETTABLE_INTERFACE }, { })

static void pkvm_guest_class_init(ObjectClass *oc, const void *data)
{
    ConfidentialGuestSupportClass *klass = CONFIDENTIAL_GUEST_SUPPORT_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    klass->kvm_init = pkvm_guest_kvm_init;
    klass->tcg_init = pkvm_guest_tcg_init;
    rc->phases.enter = pkvm_guest_reset_enter;
    /* What the other resets load is all there by then. */
    rc->phases.exit = pkvm_guest_reset_exit;
    rc->get_state = pkvm_guest_reset_state;
}

static void pkvm_guest_init(Object *obj)
{
}

static void pkvm_guest_finalize(Object *obj)
{
}
