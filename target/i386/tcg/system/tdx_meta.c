/*
 * The TDX module's metadata, for TCG: TDG.SYS.RD and so on
 *
 * Section and table numbers are of the Intel TDX Module Application Binary
 * Interface Reference Specification 348551-009. The fields are those of
 * Intel's "TDX Module ABI Definitions" of November 2026 (global_metadata.csv,
 * td_scope_metadata.csv, and vcpu_scope_metadata.csv) that go with the
 * features that this module enumerates.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/lockable.h"
#include "cpu.h"
#include "exec/target_page.h"
#include "hw/core/boards.h"
#include "tdx_internal.h"

/*
 * MD_FIELD_ID (Table 3.62): the field code in bits 23:0 and the class in bits
 * 61:56 name an element; the bits of MD_ID_ZERO have to be 0, and the others
 * are ignored.
 */
#define MD_ID_CODE(id)          ((uint32_t)(id) & 0xffffff)
#define MD_ID_CLASS(id)         ((id) >> 56 & 0x3f)
#define MD_ID_SIZE_CODE(id)     ((id) >> 32 & 3)
#define MD_ID_ZERO              0x4083fffcff000000ULL
#define MD_ID_LAST_ELEMENT(n)   ((uint64_t)((n) - 1) << 34)
#define MD_ID_LAST_FIELD(n)     ((uint64_t)((n) - 1) << 38)

typedef enum MDAccess {
    MD_HOST,            /* the VMM's alone */
    MD_RO,
    MD_RW,
    MD_L2,              /* of an L2 VM, which this TD does not have */
} MDAccess;

typedef struct MDField {
    uint64_t id;
    uint16_t fields;    /* in an array */
    uint8_t elements;   /* of each field */
    uint8_t access;     /* MDAccess */
    uint64_t mask;      /* what the TD can write */
} MDField;

/* TDX_FEATURES0 (Table 3.8). */
#define FEATURE_ENHANCED_METADATA       (1ULL << 3)
#define FEATURE_TD_PARTITIONING         (1ULL << 7)
#define FEATURE_LOCAL_ATTESTATION       (1ULL << 8)
#define FEATURE_PENDING_EPT_VIOLATION   (1ULL << 16)
#define FEATURE_NO_RBP_MOD              (1ULL << 18)
#define FEATURE_TOPOLOGY_ENUM           (1ULL << 20)
#define FEATURE_CPUID2_VIRT             (1ULL << 29)
#define FEATURE_VE_REDUCTION            (1ULL << 30)

#define MD_VENDOR_ID            0x0800000200000000ULL
#define MD_MINOR_VERSION        0x0800000100000003ULL
#define MD_MAJOR_VERSION        0x0800000100000004ULL
#define MD_SYS_ATTRIBUTES       0x0a00000200000000ULL
#define MD_NUM_TDX_FEATURES     0x0a00000000000001ULL
#define MD_TDX_FEATURES0        0x0a00000300000008ULL
#define MD_TDX_FEATURES1        0x0a00000300000009ULL
#define MD_L2_GPA_ATTR_MASK     0xa200000100000000ULL

/* Each table is in the order of the classes and field codes (3.10.4). */
static const MDField sys_fields[] = {
    { 0x0000000200000000, 1, 1, MD_HOST },      /* NUM_PKGS */
    { 0x0000000200000001, 8, 1, MD_HOST },      /* PKG_FMS */
    { MD_VENDOR_ID, 1, 1, MD_RO },
    { 0x8800000200000001, 1, 1, MD_HOST },      /* BUILD_DATE */
    { 0x8800000100000002, 1, 1, MD_HOST },      /* BUILD_NUM */
    { MD_MINOR_VERSION, 1, 1, MD_RO },
    { MD_MAJOR_VERSION, 1, 1, MD_RO },
    { 0x0800000100000005, 1, 1, MD_HOST },      /* UPDATE_VERSION */
    { 0x0800000100000006, 1, 1, MD_HOST },      /* INTERNAL_VERSION */
    { MD_SYS_ATTRIBUTES, 1, 1, MD_RO },
    { MD_NUM_TDX_FEATURES, 1, 1, MD_RO },
    { MD_TDX_FEATURES0, 1, 1, MD_RO },
    { MD_TDX_FEATURES1, 1, 1, MD_RO },
    { 0x9000000100000000, 1, 1, MD_HOST },      /* NUM_CMRS */
    { 0x9000000300000080, 32, 1, MD_HOST },     /* CMR_BASE */
    { 0x9000000300000100, 32, 1, MD_HOST },     /* CMR_SIZE */
    { 0x9100000100000008, 2, 1, MD_HOST },      /* MAX_TDMRS and so on */
    { 0x9100000100000010, 3, 1, MD_HOST },      /* PAMT_*_ENTRY_SIZE */
    { 0x9800000100000000, 1, 1, MD_HOST },      /* TDR_BASE_SIZE */
    { 0x9800000100000100, 2, 1, MD_HOST },      /* TDCS_BASE_SIZE */
    { 0x9800000100000200, 2, 1, MD_HOST },      /* TDVPS_BASE_SIZE */
    { 0x1900000300000000, 4, 1, MD_HOST },      /* ATTRIBUTES_FIXED0, ... */
    { 0x9900000100000004, 1, 1, MD_HOST },      /* NUM_CPUID_CONFIG */
    { 0x9900000300000006, 2, 1, MD_HOST },      /* CONFIG_FLAGS_FIXED0/1 */
    { 0x9900000100000008, 1, 1, MD_HOST },      /* MAX_VCPUS_PER_TD */
    { 0x9900000300000400, 128, 1, MD_HOST },    /* CPUID_CONFIG_LEAVES */
    { 0x9900000300000500, 128, 2, MD_HOST },    /* CPUID_CONFIG_VALUES */
    /* What is configurable of IA32_ARCH_CAPABILITIES. */
    { 0x9900000300000600, 1, 1, MD_HOST },
    { MD_L2_GPA_ATTR_MASK, 1, 1, MD_RO },
    { 0xa200000300000001, 6, 1, MD_HOST },      /* VM_CTLS_FIXED0, ... */
};

#define MD_NUM_VCPUS            0x9010000200000001ULL
#define MD_NUM_L2_VMS           0x9010000100000005ULL
#define MD_ATTRIBUTES           0x1110000300000000ULL
#define MD_XFAM                 0x1110000300000001ULL
#define MD_MAX_VCPUS            0x1110000200000002ULL
#define MD_GPAW                 0x1110000000000003ULL
#define MD_TSC_FREQUENCY        0x111000010000000cULL
#define MD_NOTIFY_ENABLES       0x9110000300000010ULL
#define MD_CONFIG_FLAGS         0x9110000300000016ULL
#define MD_TD_CTLS              0x9110000300000017ULL
#define MD_TOPOLOGY_ENUM_CONFIGURED 0x9110000000000019ULL
#define MD_VE_REDUCTION_VALID   0x911000000000001aULL
#define MD_FEATURE_PARAVIRT_CTRL 0x9110000300000022ULL
#define MD_MRTD                 0x1310000300000000ULL
#define MD_MRCONFIGID           0x1310000300000010ULL
#define MD_MROWNER              0x1310000300000018ULL
#define MD_MROWNERCONFIG        0x1310000300000020ULL
#define MD_RTMR                 0x1310000300000040ULL

static const MDField vm_fields[] = {
    { 0x8010000000000001, 1, 1, MD_HOST },      /* FATAL */
    { 0x8010000200000002, 1, 1, MD_HOST },      /* NUM_TDCX */
    { 0x8010000300000004, 2, 1, MD_HOST },      /* CHLDCNT, ... */
    { 0x8010000300000010, 16, 1, MD_HOST },     /* TDCX_PA */
    { 0x8110000100000001, 2, 1, MD_HOST },      /* HKID, ... */
    { MD_NUM_VCPUS, 1, 1, MD_RO },
    { 0x9010000200000002, 1, 1, MD_HOST },      /* NUM_ASSOC_VCPUS */
    { 0x9010000200000004, 1, 1, MD_HOST },      /* OP_STATE */
    { MD_NUM_L2_VMS, 1, 1, MD_RO },
    { MD_ATTRIBUTES, 1, 1, MD_RO },
    { MD_XFAM, 1, 1, MD_RO },
    { MD_MAX_VCPUS, 1, 1, MD_RO },
    { MD_GPAW, 1, 1, MD_RO },
    { 0x1110000300000004, 1, 1, MD_HOST },      /* EPTP */
    { 0x111000030000000a, 2, 1, MD_HOST },      /* TSC_OFFSET, ... */
    { MD_TSC_FREQUENCY, 1, 1, MD_RO },
    { 0x911000010000000e, 2, 1, MD_HOST },      /* NUM_CPUID_VALUES, ... */
    { MD_NOTIFY_ENABLES, 1, 1, MD_RW, 1 },
    { 0x9110000300000011, 1, 1, MD_HOST },      /* HP_LOCK_TIMEOUT */
    { 0x9110000300000012, 4, 1, MD_HOST },      /* VM_CTLS */
    { MD_CONFIG_FLAGS, 1, 1, MD_RO },
    { MD_TD_CTLS, 1, 1, MD_RW, 0x800000000000001f },
    { MD_TOPOLOGY_ENUM_CONFIGURED, 1, 1, MD_RO },
    { MD_VE_REDUCTION_VALID, 1, 1, MD_RO },
    { 0x9110000300000021, 1, 1, MD_HOST },      /* CPUID_FIXED0_BITMAP */
    { MD_FEATURE_PARAVIRT_CTRL, 1, 1, MD_RW, 0xfff },
    { 0x9110000200000800, 32, 1, MD_HOST },     /* XBUFF_OFFSETS */
    { 0x9210000300000000, 3, 1, MD_HOST },      /* TD_EPOCH, REFCOUNT */
    { MD_MRTD, 1, 6, MD_RO },
    { MD_MRCONFIGID, 1, 6, MD_RO },
    { MD_MROWNER, 1, 6, MD_RO },
    { MD_MROWNERCONFIG, 1, 6, MD_RO },
    { MD_RTMR, 4, 6, MD_RO },
};

#define MD_VCPU_STATE_DETAILS   0x9120000300000100ULL
#define MD_VCPU_INDEX           0xa020000200000002ULL
#define MD_CPUID_SUPERVISOR_VE  0xa020000000000007ULL
#define MD_CPUID_USER_VE        0xa020000000000008ULL

static const MDField vp_fields[] = {
    { 0x0020000000000000, UINT16_MAX, 1, MD_HOST },     /* the TD's VMCS */
    { 0x0120000300000000, 128, 1, MD_HOST },    /* the virtual-APIC page */
    { 0x0220000000000000, 64, 1, MD_HOST },     /* VE_INFO */
    { 0x1020000300000000, 16, 1, MD_HOST },     /* the TD's registers */
    { 0x1120000300000000, 128, 1, MD_HOST },
    { MD_VCPU_STATE_DETAILS, 1, 1, MD_RO },
    { 0x1320000300000000, 0x4000, 1, MD_HOST }, /* its MSRs */
    { MD_VCPU_INDEX, 1, 1, MD_RO },
    { MD_CPUID_SUPERVISOR_VE, 1, 1, MD_RW, 1 },
    { MD_CPUID_USER_VE, 1, 1, MD_RW, 1 },
    { 0xa020000300000050, 4, 1, MD_L2 },        /* L2_CTLS */
    { 0xa020000300000058, 4, 1, MD_L2 },        /* TSC_DEADLINE */
};

/* The virtual topology is KVM's to configure, and Nephrite always has it. */
static uint64_t tdx_features0(void)
{
    return FEATURE_ENHANCED_METADATA | FEATURE_TD_PARTITIONING |
           FEATURE_LOCAL_ATTESTATION | FEATURE_PENDING_EPT_VIOLATION |
           FEATURE_NO_RBP_MOD | FEATURE_TOPOLOGY_ENUM | FEATURE_CPUID2_VIRT |
           FEATURE_VE_REDUCTION;
}

static uint64_t digest_read(const uint8_t *digest, unsigned int i)
{
    return ldq_le_p(digest + i * 8);
}

static uint64_t field_read(CPUX86State *env, const MDField *f, unsigned int i)
{
    CPUState *cs = env_cpu(env);

    switch (f->id) {
    case MD_VENDOR_ID:
        return 0x8086;
    case MD_MINOR_VERSION:
        return TDX_MODULE_MINOR;
    case MD_MAJOR_VERSION:
        return TDX_MODULE_MAJOR;
    case MD_NUM_TDX_FEATURES:
        return 1;
    case MD_TDX_FEATURES0:
        return tdx_features0();
    case MD_L2_GPA_ATTR_MASK:
        return 0x807f;          /* Table 3.39 */
    case MD_NUM_VCPUS:
        return current_machine->smp.cpus;
    case MD_ATTRIBUTES:
        return tdcs.attributes;
    case MD_XFAM:
        return tdcs.xfam;
    case MD_MAX_VCPUS:
        return current_machine->smp.max_cpus;
    case MD_GPAW:
        return tdcs.gpaw == 52;
    case MD_TSC_FREQUENCY:
        return tdcs.tsc_khz / TDX_TSC_UNIT_KHZ;
    case MD_NOTIFY_ENABLES:
        return tdcs.notify_enables;
    case MD_CONFIG_FLAGS:
        return tdcs.config_flags;
    case MD_TD_CTLS:
        return tdcs.td_ctls;
    case MD_TOPOLOGY_ENUM_CONFIGURED:
    case MD_VE_REDUCTION_VALID:
        return 1;
    case MD_FEATURE_PARAVIRT_CTRL:
        return tdcs.paravirt_ctls;
    case MD_MRTD:
        return digest_read(tdcs.mrtd, i);
    case MD_MRCONFIGID:
        return digest_read(tdcs.mrconfigid, i);
    case MD_MROWNER:
        return digest_read(tdcs.mrowner, i);
    case MD_MROWNERCONFIG:
        return digest_read(tdcs.mrownerconfig, i);
    case MD_RTMR:
        return digest_read(tdcs.rtmr[i / 6], i % 6);
    case MD_VCPU_STATE_DETAILS:
        return cpu_test_interrupt(cs, CPU_INTERRUPT_HARD);
    case MD_VCPU_INDEX:
        return cs->cpu_index;
    case MD_CPUID_SUPERVISOR_VE:
        return env->coco.cpuid_ve[0];
    case MD_CPUID_USER_VE:
        return env->coco.cpuid_ve[1];
    default:
        /* SYS_ATTRIBUTES, TDX_FEATURES1, and NUM_L2_VMS. */
        return 0;
    }
}

/*
 * What TDCS.TD_CTLS and FEATURE_PARAVIRT_CTRL become (Table 4.9), and with
 * TD_CTLS.LOCK, nothing.
 */
static uint64_t td_ctls_write(uint64_t *val)
{
    if ((*val & TD_CTLS_ENABLE_HW_KEYS) ||
        (((*val ^ tdcs.td_ctls) & TD_CTLS_PENDING_VE_DISABLE) &&
         !(tdcs.config_flags & CONFIG_FLAGS_FLEXIBLE_PENDING_VE))) {
        return TDX_METADATA_FIELD_VALUE_NOT_VALID;
    }
    if (*val & TD_CTLS_REDUCE_VE) {
        *val |= TD_CTLS_ENUM_TOPOLOGY | TD_CTLS_VIRT_CPUID2;
    }
    return TDX_SUCCESS;
}

static uint64_t field_write(CPUX86State *env, const MDField *f, uint64_t val,
                            uint64_t mask, uint64_t *old)
{
    uint64_t status = TDX_SUCCESS;

    *old = field_read(env, f, 0);
    if ((tdcs.td_ctls & TD_CTLS_LOCK) && f->id != MD_NOTIFY_ENABLES) {
        return TDX_METADATA_FIELD_CURRENTLY_NOT_WRITABLE;
    }
    /* Tables 5.325 and 5.365. */
    if ((val ^ *old) & mask & ~f->mask) {
        return TDX_METADATA_FIELD_VALUE_NOT_VALID;
    }
    val = (*old & ~mask) | (val & mask);
    switch (f->id) {
    case MD_NOTIFY_ENABLES:
        /* Of suspected zero-step attacks, which nothing here looks like. */
        tdcs.notify_enables = val;
        break;
    case MD_TD_CTLS:
        status = td_ctls_write(&val);
        if (!status) {
            qatomic_set(&tdcs.td_ctls, val);
        }
        break;
    case MD_FEATURE_PARAVIRT_CTRL:
        qatomic_set(&tdcs.paravirt_ctls, val);
        break;
    case MD_CPUID_SUPERVISOR_VE:
        env->coco.cpuid_ve[0] = val;
        break;
    case MD_CPUID_USER_VE:
        env->coco.cpuid_ve[1] = val;
        break;
    default:
        g_assert_not_reached();
    }
    return status;
}

static const MDField *scope_fields(TDXScope scope, size_t *n)
{
    switch (scope) {
    case TDX_SCOPE_SYS:
        *n = ARRAY_SIZE(sys_fields);
        return sys_fields;
    case TDX_SCOPE_VM:
        *n = ARRAY_SIZE(vm_fields);
        return vm_fields;
    default:
        *n = ARRAY_SIZE(vp_fields);
        return vp_fields;
    }
}

/* The field that ID names an element of, and which one. */
static const MDField *field_find(TDXScope scope, uint64_t id,
                                 unsigned int *element)
{
    size_t n;
    const MDField *f = scope_fields(scope, &n);

    if (id & MD_ID_ZERO) {
        return NULL;
    }
    for (; n; f++, n--) {
        uint32_t i = MD_ID_CODE(id) - MD_ID_CODE(f->id);

        if (MD_ID_CLASS(f->id) == MD_ID_CLASS(id) &&
            MD_ID_CODE(id) >= MD_ID_CODE(f->id) &&
            i < f->fields * f->elements) {
            *element = i;
            return f;
        }
    }
    return NULL;
}

/* The first field from F on that the TD can read, or -1. */
static uint64_t field_id_from(TDXScope scope, const MDField *f)
{
    size_t n;
    const MDField *first = scope_fields(scope, &n);

    for (f = f ?: first; f < first + n; f++) {
        if (f->access != MD_HOST) {
            return f->id;
        }
    }
    return -1;
}

uint64_t tdx_metadata_read(CPUX86State *env, TDXScope scope, uint64_t id,
                           uint64_t *val, uint64_t *next)
{
    unsigned int i;
    const MDField *f;

    *val = 0;
    if (id == -1 && next) {
        *next = field_id_from(scope, NULL);
        return TDX_METADATA_FIRST_FIELD_ID_IN_CONTEXT;
    }
    f = field_find(scope, id, &i);
    if (next) {
        *next = -1;
    }
    if (!f) {
        return TDX_METADATA_FIELD_ID_INCORRECT;
    }
    if (f->access == MD_HOST) {
        return TDX_METADATA_FIELD_NOT_READABLE;
    }
    if (next) {
        *next = i + 1 < f->fields * f->elements ? f->id + i + 1
                                                : field_id_from(scope, f + 1);
    }
    if (f->access == MD_L2) {
        return TDX_METADATA_FIELD_SKIP;
    }
    QEMU_LOCK_GUARD(&tdcs.lock);
    *val = field_read(env, f, i);
    return TDX_SUCCESS;
}

uint64_t tdx_metadata_write(CPUX86State *env, TDXScope scope, uint64_t id,
                            uint64_t val, uint64_t mask, uint64_t *old)
{
    unsigned int i;
    const MDField *f = field_find(scope, id, &i);
    uint64_t status;

    *old = 0;
    if (!f) {
        return TDX_METADATA_FIELD_ID_INCORRECT;
    }
    if (f->access != MD_RW) {
        return TDX_METADATA_FIELD_NOT_WRITABLE;
    }
    WITH_QEMU_LOCK_GUARD(&tdcs.lock) {
        status = field_write(env, f, val, mask, old);
    }
    if (status) {
        *old = 0;
    }
    return status;
}

/*
 * TDG.SYS.RDALL: the fields from ID on as a metadata list (3.10.5), of which
 * each field, or array of fields, is a sequence. All of them fit in a page.
 */
uint64_t tdx_metadata_list(CPUX86State *env, uint64_t id, uint64_t *list)
{
    const MDField *f = sys_fields;
    unsigned int n = 1, sequences = 0, i;

    if (id != -1) {
        /* A sequence header's parts are fine here (Table 5.315). */
        f = field_find(TDX_SCOPE_SYS, id & ~MD_ID_LAST_ELEMENT(16) &
                       ~MD_ID_LAST_FIELD(512), &i);
        if (!f || i) {
            return TDX_OPERAND_INVALID | OPERAND_R8;
        }
    }
    memset(list, 0, TARGET_PAGE_SIZE);
    for (; f < sys_fields + ARRAY_SIZE(sys_fields); f++) {
        if (f->access == MD_HOST) {
            continue;
        }
        list[n++] = cpu_to_le64(f->id | MD_ID_LAST_ELEMENT(f->elements) |
                                MD_ID_LAST_FIELD(f->fields));
        for (i = 0; i < f->fields * f->elements; i++) {
            list[n++] = cpu_to_le64(field_read(env, f, i));
        }
        sequences++;
    }
    list[0] = cpu_to_le64(TARGET_PAGE_SIZE | sequences << 16);
    return TDX_SUCCESS;
}
