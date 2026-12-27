/*
 * Shared by the parts of the TDX module's emulation
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_I386_TCG_TDX_INTERNAL_H
#define TARGET_I386_TCG_TDX_INTERNAL_H

#include "cpu.h"
#include "coco.h"
#include "crypto/hash.h"
#include "qemu/thread.h"

#define SHA384 48
#define TDX_TSC_UNIT_KHZ 25000

/* TDCALL's completion status; an operand's number goes into the lower half. */
#define TDX_SUCCESS                     0ULL
#define TDX_OPERAND_INVALID             0xc000010000000000ULL
#define TDX_NO_VALID_VE_INFO            0xc000070400000000ULL
#define TDX_PAGE_ALREADY_ACCEPTED       0x00000b0a00000000ULL
#define TDX_PAGE_SIZE_MISMATCH          0xc0000b0b00000000ULL
#define TDX_METADATA_FIELD_ID_INCORRECT 0xc0000c0000000000ULL
#define TDX_METADATA_FIELD_NOT_WRITABLE 0xc0000c0100000000ULL
#define TDX_METADATA_FIELD_NOT_READABLE 0xc0000c0200000000ULL
#define TDX_METADATA_FIELD_VALUE_NOT_VALID 0xc0000c0300000000ULL
#define TDX_METADATA_FIELD_CURRENTLY_NOT_WRITABLE 0xc0000c0900000000ULL
#define TDX_METADATA_FIRST_FIELD_ID_IN_CONTEXT 0x00000c0b00000000ULL
#define TDX_METADATA_FIELD_SKIP         0x00000c0c00000000ULL
#define TDX_INVALID_CPUSVN              0xc000100000000000ULL
#define TDX_INVALID_REPORTMACSTRUCT     0xc000100100000000ULL
#define OPERAND_RAX                     0
#define OPERAND_RCX                     1
#define OPERAND_RDX                     2
#define OPERAND_R8                      8

#define TDX_MODULE_MAJOR                1
#define TDX_MODULE_MINOR                5

/* Of a page's mapping, and of the attributes of a VM's (ABI, Table 3.39). */
#define PAGE_MAPPING_PENDING            (1ULL << 62)
#define GPA_ATTR_VALID                  (1ULL << 15)

#define VMX_EXIT_EPT_VIOLATION  48

/* The categories of #VE (Table 11.15). */
#define VE_ARCH                 0x00
#define VE_PENDING              0x01
#define VE_CONFIG_PARAVIRT      0x10
#define VE_NON_CONFIG_PARAVIRT  0x11
#define VE_UNSUPPORTED_FEATURE  0x80

/* TD ATTRIBUTES (ABI, Table 3.3). */
#define TD_ATTR_DEBUG           (1ULL << 0)
#define TD_ATTR_SEPT_VE_DISABLE (1ULL << 28)
#define TD_ATTR_PKS             (1ULL << 30)
#define TD_ATTR_PERFMON         (1ULL << 63)

/*
 * XFAM: x87, SSE, AVX, AVX-512, PKRU, CET, user interrupts, AMX, and APX
 * (Table 11.9).
 */
#define TD_XFAM_FIXED1          0x3ULL
#define TD_XFAM                 0xe5ae7ULL
#define TD_XFAM_PT              (1ULL << 8)
#define TD_XFAM_PKRU            (1ULL << 9)
#define TD_XFAM_CET             (3ULL << 11)
#define TD_XFAM_UINTR           (1ULL << 14)
#define TD_XFAM_LBR             (1ULL << 15)

#define CONFIG_FLAGS_GPAW               (1ULL << 0)
#define CONFIG_FLAGS_FLEXIBLE_PENDING_VE (1ULL << 1)
#define CONFIG_FLAGS_NO_RBP_MOD         (1ULL << 2)

#define TD_CTLS_PENDING_VE_DISABLE      (1ULL << 0)
#define TD_CTLS_ENUM_TOPOLOGY           (1ULL << 1)
#define TD_CTLS_VIRT_CPUID2             (1ULL << 2)
#define TD_CTLS_REDUCE_VE               (1ULL << 3)
#define TD_CTLS_ENABLE_HW_KEYS          (1ULL << 4)
#define TD_CTLS_LOCK                    (1ULL << 63)

/* The bits of FEATURE_PARAVIRT_CTRL (ABI, Table 4.6). */
enum {
    PARAVIRT_CORE_CAPABILITIES,
    PARAVIRT_DCA,
    PARAVIRT_EST,
    PARAVIRT_MCA,
    PARAVIRT_MTRR,
    PARAVIRT_PCONFIG,
    PARAVIRT_RDT_A,
    PARAVIRT_RDT_M,
    PARAVIRT_ACPI,
    PARAVIRT_TM2,
    PARAVIRT_TME,
    PARAVIRT_TSC_DEADLINE,
    PARAVIRT_NUM
};

/* The TD's control structure, TDCS. */
typedef struct TDCS {
    bool finalized;
    uint64_t attributes;
    uint64_t xfam;
    uint64_t config_flags;
    uint64_t td_ctls;
    uint64_t paravirt_ctls;
    uint64_t notify_enables;
    int gpaw;
    uint32_t tsc_khz;
    uint64_t tsc_start;
    /* The host maps private memory by pages of 2 MiB where it can. */
    bool huge_pages;
    uint8_t mrconfigid[SHA384];
    uint8_t mrowner[SHA384];
    uint8_t mrownerconfig[SHA384];
    QCryptoHash *mrtd_ctx;
    uint8_t mrtd[SHA384];
    uint8_t rtmr[4][SHA384];
    QemuMutex lock;
} TDCS;

extern TDCS tdcs;

/* tdx_virt.c: TDH.VP.INIT's part in what the module keeps of a vCPU. */
void tdx_virt_vcpu_init(CPUX86State *env);

/* tdx_module.c: whether GPA is one of the TD's private addresses. */
bool tdx_gpa_valid(CPUX86State *env, uint64_t gpa);

/*
 * tdx_meta.c: the metadata that TDG.SYS.RD, TDG.VM.RD, TDG.VP.RD, and their
 * like reach, with TDCALL's completion status. NEXT, where it is not NULL,
 * gets the identifier of the next field.
 */
typedef enum TDXScope {
    TDX_SCOPE_SYS,
    TDX_SCOPE_VM,
    TDX_SCOPE_VP,
} TDXScope;

uint64_t tdx_metadata_read(CPUX86State *env, TDXScope scope, uint64_t id,
                           uint64_t *val, uint64_t *next);
uint64_t tdx_metadata_write(CPUX86State *env, TDXScope scope, uint64_t id,
                            uint64_t val, uint64_t mask, uint64_t *old);
uint64_t tdx_metadata_list(CPUX86State *env, uint64_t id, uint64_t *list);

/*
 * tdx_host.c: TDG.VP.VMCALL, as KVM answers it, and what the module checks of
 * it before.
 */
uint64_t tdx_vmcall_check(CPUX86State *env);
void tdx_vmcall(CPUX86State *env);

#endif
