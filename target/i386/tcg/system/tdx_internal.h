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

#define VMX_EXIT_EPT_VIOLATION  48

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
#define TD_XFAM_PKRU            (1ULL << 9)
#define TD_XFAM_CET             (3ULL << 11)
#define TD_XFAM_UINTR           (1ULL << 14)

#define CONFIG_FLAGS_GPAW               (1ULL << 0)
#define CONFIG_FLAGS_FLEXIBLE_PENDING_VE (1ULL << 1)

#define TD_CTLS_PENDING_VE_DISABLE      (1ULL << 0)
#define TD_CTLS_ENUM_TOPOLOGY           (1ULL << 1)
#define TD_CTLS_VIRT_CPUID2             (1ULL << 2)
#define TD_CTLS_REDUCE_VE               (1ULL << 3)

/* The TD's control structure, TDCS. */
typedef struct TDCS {
    bool finalized;
    uint64_t attributes;
    uint64_t xfam;
    uint64_t config_flags;
    uint64_t td_ctls;
    int gpaw;
    uint32_t tsc_khz;
    uint8_t mrconfigid[SHA384];
    uint8_t mrowner[SHA384];
    uint8_t mrownerconfig[SHA384];
    QCryptoHash *mrtd_ctx;
    uint8_t mrtd[SHA384];
    uint8_t rtmr[4][SHA384];
    QemuMutex lock;
} TDCS;

extern TDCS tdcs;

/* tdx_host.c: TDG.VP.VMCALL, as KVM answers it. */
void tdx_vmcall(CPUX86State *env);

#endif
