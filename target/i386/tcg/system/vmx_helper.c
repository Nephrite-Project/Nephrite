/*
 * x86 VMX helpers (system emulator)
 *
 * The VMX instructions, the VMCS, and the VMX capability MSRs, as Intel's
 * Software Developer's Manual 325462-093, Volume 3C, Chapters 25 to 33 and
 * Volume 3D, Appendices A and B, describe them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/cputlb.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/cpu-loop.h"
#include "system/runstate.h"
#include "system/memory.h"
#include "exec/page-protection.h"
#include "hw/i386/apic.h"
#include "tcg/helper-tcg.h"
#include "coco.h"

/* The VMCS revision identifier IA32_VMX_BASIC reports. */
#define VMX_VMCS_REVISION 0x51454d55

/*
 * TCG's layout of a VMCS region: the revision identifier and the VMX-abort
 * indicator where the SDM puts them, then the launch state and the fields,
 * 8 bytes each, in the order of vmcs_fields[].
 */
#define VMCS_LAUNCH_OFFSET 8
#define VMCS_FIELDS_OFFSET 16

/* VMCS field encodings (Intel SDM 325462-093 Vol. 3C, 27.11.2). */
#define VMCS_ENC_HIGH 1
#define VMCS_ENC_INDEX(e) (((e) >> 1) & 0x1ff)
#define VMCS_ENC_TYPE(e) (((e) >> 10) & 3)
#define VMCS_ENC_WIDTH(e) (((e) >> 13) & 3)
#define VMCS_TYPE_EXIT_INFO 1
#define VMCS_WIDTH_16 0
#define VMCS_WIDTH_64 1
#define VMCS_WIDTH_32 2

/* VM-instruction error numbers (Intel SDM 325462-093 Vol. 3C, 33.4). */
#define VMXERR_VMCALL_ROOT 1
#define VMXERR_VMCLEAR_ADDR 2
#define VMXERR_VMCLEAR_VMXON 3
#define VMXERR_VMLAUNCH_NONCLEAR 4
#define VMXERR_VMRESUME_NONLAUNCHED 5
#define VMXERR_ENTRY_CONTROLS 7
#define VMXERR_ENTRY_HOST_STATE 8
#define VMXERR_VMPTRLD_ADDR 9
#define VMXERR_VMPTRLD_VMXON 10
#define VMXERR_VMPTRLD_REVISION 11
#define VMXERR_FIELD 12
#define VMXERR_READ_ONLY 13
#define VMXERR_VMXON_ROOT 15
#define VMXERR_ENTRY_MOV_SS 26
#define VMXERR_INV_OPERAND 28

/*
 * The VMCS fields VM entries and exits use (Intel SDM 325462-093 Vol. 3D,
 * Appendix B).
 */
#define VMCS_VPID 0x0000
#define VMCS_PI_NOTIFICATION_VECTOR 0x0002
#define VMCS_EPTP_INDEX 0x0004
#define VMCS_HLAT_PREFIX_SIZE 0x0006
#define VMCS_VIRTUAL_TIMER_VECTOR 0x000a
#define VMCS_LAST_PID_INDEX 0x0008
#define VMCS_GUEST_SEL(seg) (0x0800 + 2 * (seg))
#define VMCS_GUEST_INTR_STATUS 0x0810
#define VMCS_PML_INDEX 0x0812
#define VMCS_GUEST_UINV 0x0814
#define VMCS_HOST_SEL(seg) (0x0c00 + 2 * (seg))
#define VMCS_HOST_TR_SEL 0x0c0c
#define VMCS_IO_BITMAP_A 0x2000
#define VMCS_IO_BITMAP_B 0x2002
#define VMCS_MSR_BITMAP 0x2004
#define VMCS_EXIT_MSR_STORE_ADDR 0x2006
#define VMCS_EXIT_MSR_LOAD_ADDR 0x2008
#define VMCS_ENTRY_MSR_LOAD_ADDR 0x200a
#define VMCS_PML_ADDR 0x200e
#define VMCS_TSC_OFFSET 0x2010
#define VMCS_VIRTUAL_APIC_ADDR 0x2012
#define VMCS_APIC_ACCESS_ADDR 0x2014
#define VMCS_PI_DESC_ADDR 0x2016
#define VMCS_VMFUNC_CONTROLS 0x2018
#define VMCS_EOI_EXIT_BITMAP(n) (0x201c + 2 * (n))
#define VMCS_EPTP_LIST_ADDR 0x2024
#define VMCS_VMREAD_BITMAP 0x2026
#define VMCS_VMWRITE_BITMAP 0x2028
#define VMCS_VE_INFO_ADDR 0x202a
#define VMCS_XSS_EXIT_BITMAP 0x202c
#define VMCS_TSC_MULTIPLIER 0x2032
#define VMCS_PROC3_CONTROLS 0x2034
#define VMCS_SPPTP 0x2030
#define VMCS_HLATP 0x2040
#define VMCS_PID_TABLE_ADDR 0x2042
#define VMCS_EXIT2_CONTROLS 0x2044
#define VMCS_SPEC_CTRL_MASK 0x204a
#define VMCS_SPEC_CTRL_SHADOW 0x204c
#define VMCS_GUEST_DEADLINE_SHADOW 0x204e
#define VMCS_INJECTED_EVENT_DATA 0x2052
#define VMCS_GUEST_PHYS_ADDR 0x2400
#define VMCS_MSR_DATA 0x2402
#define VMCS_ORIGINAL_EVENT_DATA 0x2404
#define VMCS_EXIT_EII 0x2406
#define VMCS_LINK_POINTER 0x2800
#define VMCS_GUEST_DEBUGCTL 0x2802
#define VMCS_GUEST_PAT 0x2804
#define VMCS_GUEST_EFER 0x2806
#define VMCS_GUEST_PERF_GLOBAL_CTRL 0x2808
#define VMCS_GUEST_PDPTE(n) (0x280a + 2 * (n))
#define VMCS_GUEST_BNDCFGS 0x2812
#define VMCS_GUEST_LBR_CTL 0x2816
#define VMCS_GUEST_PKRS 0x2818
#define VMCS_GUEST_SPEC_CTRL 0x282e
#define VMCS_GUEST_DEADLINE 0x2830
/*
 * IA32_FRED_CONFIG, IA32_FRED_RSP1 to 3, IA32_FRED_STKLVLS, and
 * IA32_FRED_SSP1 to 3, the guest's and the host's, 2 encodings apart.
 */
#define VMCS_GUEST_FRED 0x281a
#define VMCS_HOST_PAT 0x2c00
#define VMCS_HOST_EFER 0x2c02
#define VMCS_HOST_PERF_GLOBAL_CTRL 0x2c04
#define VMCS_HOST_PKRS 0x2c06
#define VMCS_HOST_FRED 0x2c08
#define VMCS_HOST_SPEC_CTRL 0x2c1a
#define VMCS_PIN_CONTROLS 0x4000
#define VMCS_PROC_CONTROLS 0x4002
#define VMCS_EXCEPTION_BITMAP 0x4004
#define VMCS_PF_ERROR_MASK 0x4006
#define VMCS_PF_ERROR_MATCH 0x4008
#define VMCS_CR3_TARGET_COUNT 0x400a
#define VMCS_EXIT_CONTROLS 0x400c
#define VMCS_EXIT_MSR_STORE_COUNT 0x400e
#define VMCS_EXIT_MSR_LOAD_COUNT 0x4010
#define VMCS_ENTRY_CONTROLS 0x4012
#define VMCS_ENTRY_MSR_LOAD_COUNT 0x4014
#define VMCS_ENTRY_INTR_INFO 0x4016
#define VMCS_ENTRY_EXCEPTION_ERROR 0x4018
#define VMCS_ENTRY_INSN_LEN 0x401a
#define VMCS_TPR_THRESHOLD 0x401c
#define VMCS_PLE_GAP 0x4020
#define VMCS_PLE_WINDOW 0x4022
#define VMCS_PROC2_CONTROLS 0x401e
#define VMCS_EXIT_REASON 0x4402
#define VMCS_EXIT_INTR_INFO 0x4404
#define VMCS_EXIT_INTR_ERROR 0x4406
#define VMCS_IDT_VECTORING_INFO 0x4408
#define VMCS_IDT_VECTORING_ERROR 0x440a
#define VMCS_EXIT_INSN_LEN 0x440c
#define VMCS_EXIT_INSN_INFO 0x440e
#define VMCS_GUEST_LIMIT(seg) (0x4800 + 2 * (seg))
#define VMCS_GUEST_GDTR_LIMIT 0x4810
#define VMCS_GUEST_IDTR_LIMIT 0x4812
#define VMCS_GUEST_AR(seg) (0x4814 + 2 * (seg))
#define VMCS_GUEST_INTERRUPTIBILITY 0x4824
#define VMCS_GUEST_ACTIVITY 0x4826
#define VMCS_GUEST_SYSENTER_CS 0x482a
#define VMCS_PREEMPTION_TIMER 0x482e
#define VMCS_HOST_SYSENTER_CS 0x4c00
#define VMCS_CR0_MASK 0x6000
#define VMCS_CR4_MASK 0x6002
#define VMCS_CR0_SHADOW 0x6004
#define VMCS_CR4_SHADOW 0x6006
#define VMCS_CR3_TARGET(n) (0x6008 + 2 * (n))
#define VMCS_EXIT_QUALIFICATION 0x6400
#define VMCS_GUEST_LINEAR_ADDR 0x640a
#define VMCS_GUEST_CR0 0x6800
#define VMCS_GUEST_CR3 0x6802
#define VMCS_GUEST_CR4 0x6804
#define VMCS_GUEST_BASE(seg) (0x6806 + 2 * (seg))
#define VMCS_GUEST_GDTR_BASE 0x6816
#define VMCS_GUEST_IDTR_BASE 0x6818
#define VMCS_GUEST_DR7 0x681a
#define VMCS_GUEST_RSP 0x681c
#define VMCS_GUEST_RIP 0x681e
#define VMCS_GUEST_RFLAGS 0x6820
#define VMCS_GUEST_PENDING_DBG 0x6822
#define VMCS_GUEST_SYSENTER_ESP 0x6824
#define VMCS_GUEST_SYSENTER_EIP 0x6826
#define VMCS_GUEST_S_CET 0x6828
#define VMCS_GUEST_SSP 0x682a
#define VMCS_GUEST_ISST 0x682c
#define VMCS_HOST_CR0 0x6c00
#define VMCS_HOST_CR3 0x6c02
#define VMCS_HOST_CR4 0x6c04
#define VMCS_HOST_FS_BASE 0x6c06
#define VMCS_HOST_GS_BASE 0x6c08
#define VMCS_HOST_TR_BASE 0x6c0a
#define VMCS_HOST_GDTR_BASE 0x6c0c
#define VMCS_HOST_IDTR_BASE 0x6c0e
#define VMCS_HOST_SYSENTER_ESP 0x6c10
#define VMCS_HOST_SYSENTER_EIP 0x6c12
#define VMCS_HOST_RSP 0x6c14
#define VMCS_HOST_RIP 0x6c16
#define VMCS_HOST_S_CET 0x6c18
#define VMCS_HOST_SSP 0x6c1a
#define VMCS_HOST_ISST 0x6c1c

/* VM-exit control 28, QEMU's VMX_VM_EXIT_SAVE_CET: "load CET state". */
#define VMX_VM_EXIT_LOAD_CET VMX_VM_EXIT_SAVE_CET

/* Interruption information (Intel SDM 325462-093 Vol. 3C, 27.8.3, 27.9). */
#define VMX_INTR_VECTOR_MASK 0xff
#define VMX_INTR_TYPE_SHIFT 8
#define VMX_INTR_TYPE_MASK (7 << VMX_INTR_TYPE_SHIFT)
#define VMX_INTR_TYPE_EXT_INTR 0
#define VMX_INTR_TYPE_NMI 2
#define VMX_INTR_TYPE_HW_EXCEPTION 3
#define VMX_INTR_TYPE_SW_INTR 4
#define VMX_INTR_TYPE_PRIV_SW_EXCEPTION 5
#define VMX_INTR_TYPE_SW_EXCEPTION 6
#define VMX_INTR_TYPE_OTHER 7
#define VMX_INTR_ERROR_VALID (1U << 11)
#define VMX_INTR_NMI_UNBLOCKED (1U << 12)
#define VMX_INTR_NESTED (1U << 13)
#define VMX_INTR_VALID (1U << 31)

/* Guest interruptibility state (Intel SDM 325462-093 Vol. 3C, Table 27-3). */
#define VMX_BLOCKING_STI 1
#define VMX_BLOCKING_MOV_SS 2
#define VMX_BLOCKING_SMI 4
#define VMX_BLOCKING_NMI 8

/*
 * The debug exception bits of DR6 that #DB exit qualifications and the
 * pending debug exceptions field share: B0-B3, BLD, BD, BS, and RTM, with
 * BLD and RTM set where DR6 has them clear; the field adds the
 * enabled-breakpoint bit (Intel SDM 325462-093 Vol. 3C, Tables 27-4 and
 * 30-1).
 */
#define VMX_DB_BITS 0x1680f
#define VMX_PENDING_DBG_ENABLED_BP (1 << 12)
#define VMX_PENDING_DBG_RTM (1 << 16)

/* Access-rights fields (Intel SDM 325462-093 Vol. 3C, Table 27-2). */
#define VMX_AR_TYPE(ar) ((ar) & 0xf)
#define VMX_AR_S (1 << 4)
#define VMX_AR_DPL(ar) (((ar) >> 5) & 3)
#define VMX_AR_P (1 << 7)
#define VMX_AR_L (1 << 13)
#define VMX_AR_DB (1 << 14)
#define VMX_AR_G (1 << 15)
#define VMX_AR_UNUSABLE (1 << 16)
#define VMX_AR_RESERVED 0xfffe0f00

/* Guest activity states (Intel SDM 325462-093 Vol. 3C, 27.4.2). */
#define VMX_ACTIVITY_ACTIVE 0
#define VMX_ACTIVITY_HLT 1
#define VMX_ACTIVITY_SHUTDOWN 2
#define VMX_ACTIVITY_WAIT_SIPI 3

#define VMCS_VM_INSTRUCTION_ERROR 0x4400

/*
 * The VMCS fields TCG has, sorted by encoding (Intel SDM 325462-093 Vol. 3D,
 * Appendix B); a field's place here is its slot in env->vmx.vmcs and in the
 * VMCS region.
 */
static const uint16_t vmcs_fields[] = {
    0x0000, /* virtual-processor identifier */
    0x0002, /* posted-interrupt notification vector */
    0x0004, /* EPTP index */
    0x0006, /* HLAT prefix size */
    0x0008, /* last PID-pointer index */
    0x000a, /* virtual timer vector */
    0x0800, /* guest ES selector */
    0x0802, /* guest CS selector */
    0x0804, /* guest SS selector */
    0x0806, /* guest DS selector */
    0x0808, /* guest FS selector */
    0x080a, /* guest GS selector */
    0x080c, /* guest LDTR selector */
    0x080e, /* guest TR selector */
    0x0810, /* guest interrupt status */
    0x0812, /* PML index */
    0x0814, /* guest UINV */
    0x0c00, /* host ES selector */
    0x0c02, /* host CS selector */
    0x0c04, /* host SS selector */
    0x0c06, /* host DS selector */
    0x0c08, /* host FS selector */
    0x0c0a, /* host GS selector */
    0x0c0c, /* host TR selector */
    0x2000, /* I/O bitmap A address */
    0x2002, /* I/O bitmap B address */
    0x2004, /* MSR bitmaps address */
    0x2006, /* VM-exit MSR-store address */
    0x2008, /* VM-exit MSR-load address */
    0x200a, /* VM-entry MSR-load address */
    0x200c, /* executive-VMCS pointer */
    0x200e, /* PML address */
    0x2010, /* TSC offset */
    0x2012, /* virtual-APIC address */
    0x2014, /* APIC-access address */
    0x2016, /* posted-interrupt descriptor address */
    0x2018, /* VM-function controls */
    0x201a, /* EPT pointer */
    0x201c, /* EOI-exit bitmap 0 */
    0x201e, /* EOI-exit bitmap 1 */
    0x2020, /* EOI-exit bitmap 2 */
    0x2022, /* EOI-exit bitmap 3 */
    0x2024, /* EPTP-list address */
    0x2026, /* VMREAD-bitmap address */
    0x2028, /* VMWRITE-bitmap address */
    0x202a, /* virtualization-exception information address */
    0x202c, /* XSS-exiting bitmap */
    0x2030, /* SPPTP */
    0x2032, /* TSC multiplier */
    0x2034, /* tertiary processor-based VM-execution controls */
    0x2040, /* HLAT pointer */
    0x2042, /* PID-pointer table address */
    0x2044, /* secondary VM-exit controls */
    0x204a, /* IA32_SPEC_CTRL mask */
    0x204c, /* IA32_SPEC_CTRL shadow */
    0x204e, /* guest deadline shadow */
    0x2052, /* injected-event data */
    0x2400, /* guest-physical address */
    0x2402, /* MSR data */
    0x2404, /* original-event data */
    0x2406, /* VM-exit extended instruction information */
    0x2800, /* VMCS link pointer */
    0x2802, /* guest IA32_DEBUGCTL */
    0x2804, /* guest IA32_PAT */
    0x2806, /* guest IA32_EFER */
    0x2808, /* guest IA32_PERF_GLOBAL_CTRL */
    0x280a, /* guest PDPTE0 */
    0x280c, /* guest PDPTE1 */
    0x280e, /* guest PDPTE2 */
    0x2810, /* guest PDPTE3 */
    0x2812, /* guest IA32_BNDCFGS */
    0x2816, /* guest IA32_LBR_CTL */
    0x2818, /* guest IA32_PKRS */
    0x281a, /* guest IA32_FRED_CONFIG */
    0x281c, /* guest IA32_FRED_RSP1 */
    0x281e, /* guest IA32_FRED_RSP2 */
    0x2820, /* guest IA32_FRED_RSP3 */
    0x2822, /* guest IA32_FRED_STKLVLS */
    0x2824, /* guest IA32_FRED_SSP1 */
    0x2826, /* guest IA32_FRED_SSP2 */
    0x2828, /* guest IA32_FRED_SSP3 */
    0x282e, /* guest IA32_SPEC_CTRL */
    0x2830, /* guest deadline */
    0x2c00, /* host IA32_PAT */
    0x2c02, /* host IA32_EFER */
    0x2c04, /* host IA32_PERF_GLOBAL_CTRL */
    0x2c06, /* host IA32_PKRS */
    0x2c08, /* host IA32_FRED_CONFIG */
    0x2c0a, /* host IA32_FRED_RSP1 */
    0x2c0c, /* host IA32_FRED_RSP2 */
    0x2c0e, /* host IA32_FRED_RSP3 */
    0x2c10, /* host IA32_FRED_STKLVLS */
    0x2c12, /* host IA32_FRED_SSP1 */
    0x2c14, /* host IA32_FRED_SSP2 */
    0x2c16, /* host IA32_FRED_SSP3 */
    0x2c1a, /* host IA32_SPEC_CTRL */
    0x4000, /* pin-based VM-execution controls */
    0x4002, /* primary processor-based VM-execution controls */
    0x4004, /* exception bitmap */
    0x4006, /* page-fault error-code mask */
    0x4008, /* page-fault error-code match */
    0x400a, /* CR3-target count */
    0x400c, /* primary VM-exit controls */
    0x400e, /* VM-exit MSR-store count */
    0x4010, /* VM-exit MSR-load count */
    0x4012, /* VM-entry controls */
    0x4014, /* VM-entry MSR-load count */
    0x4016, /* VM-entry interruption-information field */
    0x4018, /* VM-entry exception error code */
    0x401a, /* VM-entry instruction length */
    0x401c, /* TPR threshold */
    0x401e, /* secondary processor-based VM-execution controls */
    0x4020, /* PLE_Gap */
    0x4022, /* PLE_Window */
    0x4400, /* VM-instruction error */
    0x4402, /* exit reason */
    0x4404, /* VM-exit interruption information */
    0x4406, /* VM-exit interruption error code */
    0x4408, /* IDT-vectoring information field */
    0x440a, /* IDT-vectoring error code */
    0x440c, /* VM-exit instruction length */
    0x440e, /* VM-exit instruction information */
    0x4800, /* guest ES limit */
    0x4802, /* guest CS limit */
    0x4804, /* guest SS limit */
    0x4806, /* guest DS limit */
    0x4808, /* guest FS limit */
    0x480a, /* guest GS limit */
    0x480c, /* guest LDTR limit */
    0x480e, /* guest TR limit */
    0x4810, /* guest GDTR limit */
    0x4812, /* guest IDTR limit */
    0x4814, /* guest ES access rights */
    0x4816, /* guest CS access rights */
    0x4818, /* guest SS access rights */
    0x481a, /* guest DS access rights */
    0x481c, /* guest FS access rights */
    0x481e, /* guest GS access rights */
    0x4820, /* guest LDTR access rights */
    0x4822, /* guest TR access rights */
    0x4824, /* guest interruptibility state */
    0x4826, /* guest activity state */
    0x4828, /* guest SMBASE */
    0x482a, /* guest IA32_SYSENTER_CS */
    0x482e, /* VMX-preemption timer value */
    0x4c00, /* host IA32_SYSENTER_CS */
    0x6000, /* CR0 guest/host mask */
    0x6002, /* CR4 guest/host mask */
    0x6004, /* CR0 read shadow */
    0x6006, /* CR4 read shadow */
    0x6008, /* CR3-target value 0 */
    0x600a, /* CR3-target value 1 */
    0x600c, /* CR3-target value 2 */
    0x600e, /* CR3-target value 3 */
    0x6400, /* exit qualification */
    0x6402, /* I/O RCX */
    0x6404, /* I/O RSI */
    0x6406, /* I/O RDI */
    0x6408, /* I/O RIP */
    0x640a, /* guest-linear address */
    0x6800, /* guest CR0 */
    0x6802, /* guest CR3 */
    0x6804, /* guest CR4 */
    0x6806, /* guest ES base */
    0x6808, /* guest CS base */
    0x680a, /* guest SS base */
    0x680c, /* guest DS base */
    0x680e, /* guest FS base */
    0x6810, /* guest GS base */
    0x6812, /* guest LDTR base */
    0x6814, /* guest TR base */
    0x6816, /* guest GDTR base */
    0x6818, /* guest IDTR base */
    0x681a, /* guest DR7 */
    0x681c, /* guest RSP */
    0x681e, /* guest RIP */
    0x6820, /* guest RFLAGS */
    0x6822, /* guest pending debug exceptions */
    0x6824, /* guest IA32_SYSENTER_ESP */
    0x6826, /* guest IA32_SYSENTER_EIP */
    0x6828, /* guest IA32_S_CET */
    0x682a, /* guest SSP */
    0x682c, /* guest IA32_INTERRUPT_SSP_TABLE_ADDR */
    0x6c00, /* host CR0 */
    0x6c02, /* host CR3 */
    0x6c04, /* host CR4 */
    0x6c06, /* host FS base */
    0x6c08, /* host GS base */
    0x6c0a, /* host TR base */
    0x6c0c, /* host GDTR base */
    0x6c0e, /* host IDTR base */
    0x6c10, /* host IA32_SYSENTER_ESP */
    0x6c12, /* host IA32_SYSENTER_EIP */
    0x6c14, /* host RSP */
    0x6c16, /* host RIP */
    0x6c18, /* host IA32_S_CET */
    0x6c1a, /* host SSP */
    0x6c1c, /* host IA32_INTERRUPT_SSP_TABLE_ADDR */
};

QEMU_BUILD_BUG_ON(ARRAY_SIZE(vmcs_fields) > VMX_VMCS_SLOTS);
QEMU_BUILD_BUG_ON(VMCS_FIELDS_OFFSET + 8 * VMX_VMCS_SLOTS > 4096);

/*
 * One past the slot of each field by its width, type, and index, or 0, for
 * VMLAUNCH, VMRESUME, and VM exits, which each access a hundred or so.
 */
#define VMCS_KEY_INDEX_BITS 6
#define VMCS_KEY(e) \
    ((VMCS_ENC_WIDTH(e) << 2 | VMCS_ENC_TYPE(e)) << VMCS_KEY_INDEX_BITS | \
     VMCS_ENC_INDEX(e))

static uint8_t vmcs_slots[16 << VMCS_KEY_INDEX_BITS];

QEMU_BUILD_BUG_ON(ARRAY_SIZE(vmcs_fields) > UINT8_MAX);

static void __attribute__((constructor)) vmcs_slots_init(void)
{
    for (int i = 0; i < ARRAY_SIZE(vmcs_fields); i++) {
        assert(VMCS_ENC_INDEX(vmcs_fields[i]) < 1 << VMCS_KEY_INDEX_BITS);
        vmcs_slots[VMCS_KEY(vmcs_fields[i])] = i + 1;
    }
}

/* The slot of a field by its encoding, with bit 0 clear, or -1. */
static int vmcs_slot(uint32_t encoding)
{
    if (encoding & ~0x6ffeu ||
        VMCS_ENC_INDEX(encoding) >= 1 << VMCS_KEY_INDEX_BITS) {
        return -1;
    }
    return vmcs_slots[VMCS_KEY(encoding)] - 1;
}

/* The highest index of a field, which IA32_VMX_VMCS_ENUM reports. */
static uint32_t vmcs_max_index(void)
{
    uint32_t max = 0;

    for (int i = 0; i < ARRAY_SIZE(vmcs_fields); i++) {
        max = MAX(max, VMCS_ENC_INDEX(vmcs_fields[i]));
    }
    return max;
}

/* A field of the current VMCS by its encoding, which must exist. */
uint64_t x86_vmcs_read(CPUX86State *env, uint32_t encoding)
{
    int slot = vmcs_slot(encoding);

    assert(slot >= 0);
    return env->vmx.vmcs[slot];
}

void x86_vmcs_write(CPUX86State *env, uint32_t encoding, uint64_t val)
{
    int slot = vmcs_slot(encoding);

    assert(slot >= 0);
    env->vmx.vmcs[slot] = val;
}

/*
 * The slot of a field that VMREAD and VMWRITE take, or -1: the high access
 * type exists for 64-bit fields only.
 */
static int vmcs_field_slot(uint64_t encoding)
{
    if (encoding >> 15 ||
        ((encoding & VMCS_ENC_HIGH) &&
         VMCS_ENC_WIDTH(encoding) != VMCS_WIDTH_64)) {
        return -1;
    }
    return vmcs_slot(encoding & ~VMCS_ENC_HIGH);
}

/*
 * VMREAD's value of a field: the high access type of a 64-bit field reads
 * its bits 63:32; narrower fields read zero-extended.
 */
static uint64_t vmcs_value(uint64_t encoding, uint64_t field)
{
    unsigned width = VMCS_ENC_WIDTH(encoding);

    if (encoding & VMCS_ENC_HIGH) {
        return field >> 32;
    }
    if (width == VMCS_WIDTH_16) {
        return field & 0xffff;
    }
    if (width == VMCS_WIDTH_32) {
        return field & 0xffffffff;
    }
    return field;
}

/*
 * A field after VMWRITE: the high access type writes bits 63:32 only; a
 * field longer than the value gets its high bits cleared. Access rights
 * keep their defined bits, as Linux 7.3's KVM does with them.
 */
static uint64_t vmcs_merge(uint64_t encoding, uint64_t field, uint64_t val)
{
    unsigned width = VMCS_ENC_WIDTH(encoding);

    if (encoding & VMCS_ENC_HIGH) {
        return (uint32_t)field | (uint64_t)(uint32_t)val << 32;
    }
    if (width == VMCS_WIDTH_16) {
        val &= 0xffff;
    } else if (width == VMCS_WIDTH_32) {
        val &= 0xffffffff;
    }
    if (encoding >= 0x4814 && encoding <= 0x4822) {
        val &= 0x1f0ff;
    }
    return val;
}

/* The current VMCS's fields to and from its VMCS region. */
static void vmcs_flush(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint64_t base = env->vmx.vmcs_ptr;

    if (base == ~0ULL) {
        return;
    }
    x86_stl_phys(cs, base + VMCS_LAUNCH_OFFSET, env->vmx.vmcs_launched);
    for (int i = 0; i < ARRAY_SIZE(vmcs_fields); i++) {
        x86_stq_phys(cs, base + VMCS_FIELDS_OFFSET + 8 * i, env->vmx.vmcs[i]);
    }
}

static void vmcs_load(CPUX86State *env, uint64_t base)
{
    CPUState *cs = env_cpu(env);

    env->vmx.vmcs_ptr = base;
    env->vmx.vmcs_launched = x86_ldl_phys(cs, base + VMCS_LAUNCH_OFFSET);
    for (int i = 0; i < ARRAY_SIZE(vmcs_fields); i++) {
        env->vmx.vmcs[i] = x86_ldq_phys(cs, base + VMCS_FIELDS_OFFSET + 8 * i);
    }
}

/*
 * VMsucceed, VMfailInvalid, and VMfailValid (Intel SDM 325462-093 Vol. 3C,
 * 33.2): the arithmetic flags all clear but CF, or ZF and the error number.
 */
static void vmx_succeed(CPUX86State *env)
{
    env->cc_src = 0;
}

static void vmx_fail_invalid(CPUX86State *env)
{
    env->cc_src = CC_C;
}

static void vmx_fail(CPUX86State *env, uint32_t error)
{
    if (env->vmx.vmcs_ptr == ~0ULL) {
        vmx_fail_invalid(env);
        return;
    }
    x86_vmcs_write(env, VMCS_VM_INSTRUCTION_ERROR, error);
    env->cc_src = CC_Z;
}

/*
 * The checks of VMX instructions in VMX root operation before their
 * operands: #UD outside VMX operation (the translator refuses real mode,
 * virtual-8086 mode, and compatibility mode), then #GP(0) at CPL > 0.
 */
static void vmx_check_root(CPUX86State *env, uintptr_t ra)
{
    if (!env->vmx.on) {
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    }
    if (env->hflags & HF_CPL_MASK) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
}

/* A VMXON, VMCLEAR, or VMPTRLD operand: 4 KiB aligned, within MAXPHYADDR. */
static bool vmx_region_valid(CPUX86State *env, uint64_t addr)
{
    return !(addr & 0xfff) && !(addr >> env_archcpu(env)->phys_bits);
}

/*
 * The CR0 and CR4 that VMX operation allows (Intel SDM 325462-093 Vol. 3D,
 * A.7 and A.8).
 */
static uint64_t vmx_cr_fixed0(int cr)
{
    return cr == 0 ? CR0_PG_MASK | CR0_NE_MASK | CR0_PE_MASK : CR4_VMXE_MASK;
}

static uint64_t vmx_cr_fixed1(CPUX86State *env, int cr)
{
    return cr == 0 ? 0xffffffff : ~cr4_reserved_bits(env);
}

static uint32_t vmx_proc2(CPUX86State *env);

bool x86_vmx_cr_valid(CPUX86State *env, int cr, uint64_t val)
{
    uint64_t fixed0 = vmx_cr_fixed0(cr);

    /*
     * Unrestricted guests may leave paging and protected mode
     * (Intel SDM 325462-093 Vol. 3C, 26.8).
     */
    if (cr == 0 && env->vmx.nonroot &&
        (vmx_proc2(env) & VMX_SECONDARY_EXEC_UNRESTRICTED_GUEST)) {
        fixed0 &= ~(CR0_PE_MASK | CR0_PG_MASK);
    }

    return (val & fixed0) == fixed0 && !(val & ~vmx_cr_fixed1(env, cr));
}

/*
 * A VMX instruction's memory operand, once the instruction's other checks
 * pass: an address that is not canonical in 64-bit mode faults, with
 * #SS(0) through SS and #GP(0) through the other segments (Intel SDM
 * 325462-093 Vol. 3C, 33.3).
 */
static void vmx_check_operand(CPUX86State *env, target_ulong ptr, int size,
                              int seg, uintptr_t ra)
{
    if ((env->hflags & HF_CS64_MASK) &&
        (!x86_canonical(env, ptr, true) ||
         !x86_canonical(env, ptr + size - 1, true))) {
        raise_exception_err_ra(env, seg == R_SS ? EXCP0C_STACK : EXCP0D_GPF,
                               0, ra);
    }
}

void HELPER(vmxon)(CPUX86State *env, target_ulong ptr, int seg)
{
    uintptr_t ra = GETPC();
    uint64_t addr;
    uint32_t rev;

    if (!(env->cr[4] & CR4_VMXE_MASK)) {
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    }
    if (env->vmx.on) {
        if (env->hflags & HF_CPL_MASK) {
            raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
        }
        vmx_fail(env, VMXERR_VMXON_ROOT);
        return;
    }
    if ((env->hflags & HF_CPL_MASK) || x86_get_a20_mask(env) != -1 ||
        !x86_vmx_cr_valid(env, 0, env->cr[0]) ||
        !x86_vmx_cr_valid(env, 4, env->cr[4]) ||
        !(env->msr_ia32_feature_control & FEATURE_CONTROL_LOCKED) ||
        !(env->msr_ia32_feature_control &
          FEATURE_CONTROL_VMXON_ENABLED_OUTSIDE_SMX)) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
    vmx_check_operand(env, ptr, 8, seg, ra);
    addr = cpu_ldq_le_data_ra(env, ptr, ra);
    if (!vmx_region_valid(env, addr)) {
        vmx_fail_invalid(env);
        return;
    }
    rev = x86_ldl_phys(env_cpu(env), addr);
    if (rev != VMX_VMCS_REVISION) {
        vmx_fail_invalid(env);
        return;
    }
    env->vmx.on = true;
    env->vmx.vmxon_ptr = addr;
    env->vmx.vmcs_ptr = ~0ULL;
    vmx_succeed(env);
}

void HELPER(vmxoff)(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);

    vmx_check_root(env, GETPC());
    vmcs_flush(env);
    env->vmx.on = false;
    env->vmx.vmcs_ptr = ~0ULL;
    /* A20M applies again, to translations made without it too. */
    if (x86_get_a20_mask(env) != -1) {
        tlb_flush(cs);
    }
    if (env->vmx.init_pending) {
        env->vmx.init_pending = false;
        cpu_set_interrupt(cs, CPU_INTERRUPT_INIT);
    }
    vmx_succeed(env);
}

void HELPER(vmclear)(CPUX86State *env, target_ulong ptr, int seg)
{
    uintptr_t ra = GETPC();
    uint64_t addr;

    vmx_check_root(env, ra);
    vmx_check_operand(env, ptr, 8, seg, ra);
    addr = cpu_ldq_le_data_ra(env, ptr, ra);
    if (!vmx_region_valid(env, addr)) {
        vmx_fail(env, VMXERR_VMCLEAR_ADDR);
        return;
    }
    if (addr == env->vmx.vmxon_ptr) {
        vmx_fail(env, VMXERR_VMCLEAR_VMXON);
        return;
    }
    if (addr == env->vmx.vmcs_ptr) {
        env->vmx.vmcs_launched = 0;
        vmcs_flush(env);
        env->vmx.vmcs_ptr = ~0ULL;
    } else {
        x86_stl_phys(env_cpu(env), addr + VMCS_LAUNCH_OFFSET, 0);
    }
    vmx_succeed(env);
}

void HELPER(vmptrld)(CPUX86State *env, target_ulong ptr, int seg)
{
    uintptr_t ra = GETPC();
    uint64_t addr;
    uint32_t rev;

    vmx_check_root(env, ra);
    vmx_check_operand(env, ptr, 8, seg, ra);
    addr = cpu_ldq_le_data_ra(env, ptr, ra);
    if (!vmx_region_valid(env, addr)) {
        vmx_fail(env, VMXERR_VMPTRLD_ADDR);
        return;
    }
    if (addr == env->vmx.vmxon_ptr) {
        vmx_fail(env, VMXERR_VMPTRLD_VMXON);
        return;
    }
    rev = x86_ldl_phys(env_cpu(env), addr);
    if ((rev & 0x7fffffff) != VMX_VMCS_REVISION ||
        ((rev >> 31) && !(env->features[FEAT_VMX_SECONDARY_CTLS] &
                          VMX_SECONDARY_EXEC_SHADOW_VMCS))) {
        vmx_fail(env, VMXERR_VMPTRLD_REVISION);
        return;
    }
    if (addr != env->vmx.vmcs_ptr) {
        vmcs_flush(env);
        vmcs_load(env, addr);
    }
    vmx_succeed(env);
}

void HELPER(vmptrst)(CPUX86State *env, target_ulong ptr, int seg)
{
    uintptr_t ra = GETPC();

    vmx_check_root(env, ra);
    vmx_check_operand(env, ptr, 8, seg, ra);
    cpu_stq_le_data_ra(env, ptr, env->vmx.vmcs_ptr, ra);
    vmx_succeed(env);
}

/*
 * VMREAD and VMWRITE: the field encoding and the value or memory operand
 * are 64 bits in 64-bit mode and 32 bits outside IA-32e mode. A register
 * destination keeps its old value where VMREAD fails. In non-root
 * operation, where "VMCS shadowing" lets them through, they access the
 * shadow VMCS that the VMCS link pointer references, in its VMCS region
 * (Intel SDM 325462-093 Vol. 3C, 33.3).
 */
static bool vmx_check_vmcs(CPUX86State *env, uintptr_t ra)
{
    vmx_check_root(env, ra);
    if (env->vmx.nonroot ? x86_vmcs_read(env, VMCS_LINK_POINTER) == ~0ULL
                         : env->vmx.vmcs_ptr == ~0ULL) {
        vmx_fail_invalid(env);
        return false;
    }
    return true;
}

static hwaddr vmx_shadow_field(CPUX86State *env, int slot)
{
    return x86_vmcs_read(env, VMCS_LINK_POINTER) + VMCS_FIELDS_OFFSET +
           8 * slot;
}

static bool vmx_check_vmread(CPUX86State *env, target_ulong field,
                             uint64_t *val, uintptr_t ra)
{
    int slot;

    if (!vmx_check_vmcs(env, ra)) {
        return false;
    }
    slot = vmcs_field_slot(field);
    if (slot < 0) {
        vmx_fail(env, VMXERR_FIELD);
        return false;
    }
    *val = vmcs_value(field, env->vmx.nonroot ?
                      x86_ldq_phys(env_cpu(env), vmx_shadow_field(env, slot)) :
                      env->vmx.vmcs[slot]);
    return true;
}

target_ulong HELPER(vmread)(CPUX86State *env, target_ulong field,
                           target_ulong old)
{
    uint64_t val;

    if (!vmx_check_vmread(env, field, &val, GETPC())) {
        return old;
    }
    vmx_succeed(env);
    return val;
}

void HELPER(vmread_mem)(CPUX86State *env, target_ulong field,
                       target_ulong ptr, int seg)
{
    uintptr_t ra = GETPC();
    uint64_t val;

    if (!vmx_check_vmread(env, field, &val, ra)) {
        return;
    }
    vmx_check_operand(env, ptr, 8, seg, ra);
    if (env->hflags & HF_CS64_MASK) {
        cpu_stq_le_data_ra(env, ptr, val, ra);
    } else {
        cpu_stl_le_data_ra(env, ptr, val, ra);
    }
    vmx_succeed(env);
}

static void vmx_vmwrite(CPUX86State *env, target_ulong field, uint64_t val)
{
    CPUState *cs = env_cpu(env);
    int slot = vmcs_field_slot(field);

    if (slot < 0) {
        vmx_fail(env, VMXERR_FIELD);
        return;
    }
    if (VMCS_ENC_TYPE(field) == VMCS_TYPE_EXIT_INFO &&
        !(env->features[FEAT_VMX_MISC] & MSR_VMX_MISC_VMWRITE_VMEXIT)) {
        vmx_fail(env, VMXERR_READ_ONLY);
        return;
    }
    if (env->vmx.nonroot) {
        hwaddr addr = vmx_shadow_field(env, slot);

        x86_stq_phys(cs, addr, vmcs_merge(field, x86_ldq_phys(cs, addr), val));
    } else {
        env->vmx.vmcs[slot] = vmcs_merge(field, env->vmx.vmcs[slot], val);
    }
    vmx_succeed(env);
}

void HELPER(vmwrite)(CPUX86State *env, target_ulong field, target_ulong val)
{
    if (vmx_check_vmcs(env, GETPC())) {
        vmx_vmwrite(env, field, val);
    }
}

void HELPER(vmwrite_mem)(CPUX86State *env, target_ulong field,
                        target_ulong ptr, int seg)
{
    uintptr_t ra = GETPC();
    uint64_t val;

    if (!vmx_check_vmcs(env, ra)) {
        return;
    }
    vmx_check_operand(env, ptr, 8, seg, ra);
    if (env->hflags & HF_CS64_MASK) {
        val = cpu_ldq_le_data_ra(env, ptr, ra);
    } else {
        val = cpu_ldl_le_data_ra(env, ptr, ra);
    }
    vmx_vmwrite(env, field, val);
}

/*
 * The controls a VMX control MSR allows: bits 31:0 those that must be 1,
 * bits 63:32 those that may be; a control of the features word may be
 * either, others stay at their default (Intel SDM 325462-093 Vol. 3D,
 * A.2); the non-TRUE MSRs also keep the default1 controls at 1.
 */
static uint64_t vmx_ctl_msr(uint32_t features, uint32_t default1, bool true_msr)
{
    uint32_t must_be_one = default1 & ~features;

    if (!true_msr) {
        must_be_one |= default1;
    }
    return must_be_one | (uint64_t)(features | default1) << 32;
}

#define VMX_PINBASED_DEFAULT1 0x00000016
#define VMX_PROCBASED_DEFAULT1 0x0401e172
#define VMX_EXIT_DEFAULT1 0x00036dff
#define VMX_ENTRY_DEFAULT1 0x000011ff

/* IA32_VMX_MISC: VMX-preemption timer rate and CR3-target count. */
#define VMX_MISC_TIMER_RATE 5
#define VMX_MISC_CR3_TARGETS 4

/*
 * The "load CET state" controls, there with shadow stacks or indirect
 * branch tracking, as Linux 7.3's KVM offers them to its guests.
 */
static bool vmx_cet_offered(CPUX86State *env)
{
    return x86_has_shstk(env) || x86_has_ibt(env);
}

/*
 * IA32_VMX_EPT_VPID_CAP, supervisor shadow-stack control there with shadow
 * stacks, the accesses it is for (Intel SDM 325462-093 Vol. 3D, A.10).
 */
static uint64_t vmx_ept_caps(CPUX86State *env)
{
    uint64_t caps = env->features[FEAT_VMX_EPT_VPID_CAPS];

    if (!x86_has_shstk(env)) {
        caps &= ~MSR_VMX_EPT_SUPERVISOR_SHADOW_STACK;
    }
    /*
     * Bits 53:48, the largest HLAT prefix size: 1, which makes bit 63 of
     * a linear address choose HLAT paging (Intel SDM 325462-093 Vol. 3D,
     * A.10; Vol. 3A, 5.5.1).
     */
    if (env->features[FEAT_VMX_TERTIARY_CTLS] & VMX_TERTIARY_EXEC_HLAT) {
        caps |= 1ULL << 48;
    }
    return caps;
}

static uint32_t vmx_exit_features(CPUX86State *env)
{
    uint32_t features = env->features[FEAT_VMX_EXIT_CTLS];

    if (env->features[FEAT_8000_0001_EDX] & CPUID_EXT2_LM) {
        features |= VMX_VM_EXIT_HOST_ADDR_SPACE_SIZE;
    }
    if (!vmx_cet_offered(env)) {
        features &= ~VMX_VM_EXIT_LOAD_CET;
    }
    return features;
}

static uint32_t vmx_entry_features(CPUX86State *env)
{
    uint32_t features = env->features[FEAT_VMX_ENTRY_CTLS];

    if (!vmx_cet_offered(env)) {
        features &= ~VMX_VM_ENTRY_LOAD_CET;
    }
    return features;
}

/*
 * The secondary VM-exit controls, with their primary control: FRED's,
 * "load IA32_SPEC_CTRL" with IA32_SPEC_CTRL, and "prematurely busy shadow
 * stack" with shadow stacks.
 */
static uint64_t vmx_exit2_features(CPUX86State *env)
{
    uint64_t features = VMX_VM_EXIT2_SAVE_FRED | VMX_VM_EXIT2_LOAD_FRED;

    if (!(vmx_exit_features(env) & VMX_VM_EXIT_ACTIVATE_SECONDARY_CONTROLS)) {
        return 0;
    }
    if (env->features[FEAT_7_0_EDX] & CPUID_7_0_EDX_SPEC_CTRL) {
        features |= VMX_VM_EXIT2_LOAD_IA32_SPEC_CTRL;
    }
    if (x86_has_shstk(env)) {
        features |= VMX_VM_EXIT2_PREMATURELY_BUSY_SS;
    }
    return features;
}

/*
 * The VMX capability MSRs, from the CPU model's VMX features (Intel SDM
 * 325462-093 Vol. 3D, Appendix A); false where the MSR does not exist.
 */
bool x86_vmx_read_msr(CPUX86State *env, uint32_t index, uint64_t *val)
{
    uint64_t basic = env->features[FEAT_VMX_BASIC];
    uint64_t procbased = vmx_ctl_msr(env->features[FEAT_VMX_PROCBASED_CTLS],
                                     VMX_PROCBASED_DEFAULT1, false);
    uint32_t secondary = env->features[FEAT_VMX_SECONDARY_CTLS];
    bool has_secondary = procbased >> 32 &
                         VMX_CPU_BASED_ACTIVATE_SECONDARY_CONTROLS;
    bool true_ctls = basic & MSR_VMX_BASIC_TRUE_CTLS;

    if (!(env->features[FEAT_1_ECX] & CPUID_EXT_VMX)) {
        return false;
    }
    switch (index) {
    case MSR_IA32_VMX_BASIC:
        *val = VMX_VMCS_REVISION | 4096ULL << 32 | 6ULL << 50 |
               (basic & (MSR_VMX_BASIC_INS_OUTS | MSR_VMX_BASIC_TRUE_CTLS |
                         MSR_VMX_BASIC_ANY_ERRCODE |
                         MSR_VMX_BASIC_NESTED_EXCEPTION));
        return true;
    case MSR_IA32_VMX_PINBASED_CTLS:
    case MSR_IA32_VMX_TRUE_PINBASED_CTLS:
        if (index == MSR_IA32_VMX_TRUE_PINBASED_CTLS && !true_ctls) {
            return false;
        }
        *val = vmx_ctl_msr(env->features[FEAT_VMX_PINBASED_CTLS],
                           VMX_PINBASED_DEFAULT1,
                           index == MSR_IA32_VMX_TRUE_PINBASED_CTLS);
        return true;
    case MSR_IA32_VMX_PROCBASED_CTLS:
    case MSR_IA32_VMX_TRUE_PROCBASED_CTLS:
        if (index == MSR_IA32_VMX_TRUE_PROCBASED_CTLS && !true_ctls) {
            return false;
        }
        *val = vmx_ctl_msr(env->features[FEAT_VMX_PROCBASED_CTLS],
                           VMX_PROCBASED_DEFAULT1,
                           index == MSR_IA32_VMX_TRUE_PROCBASED_CTLS);
        return true;
    case MSR_IA32_VMX_EXIT_CTLS:
    case MSR_IA32_VMX_TRUE_EXIT_CTLS:
        if (index == MSR_IA32_VMX_TRUE_EXIT_CTLS && !true_ctls) {
            return false;
        }
        *val = vmx_ctl_msr(vmx_exit_features(env), VMX_EXIT_DEFAULT1,
                           index == MSR_IA32_VMX_TRUE_EXIT_CTLS);
        return true;
    case MSR_IA32_VMX_ENTRY_CTLS:
    case MSR_IA32_VMX_TRUE_ENTRY_CTLS:
        if (index == MSR_IA32_VMX_TRUE_ENTRY_CTLS && !true_ctls) {
            return false;
        }
        *val = vmx_ctl_msr(vmx_entry_features(env), VMX_ENTRY_DEFAULT1,
                           index == MSR_IA32_VMX_TRUE_ENTRY_CTLS);
        return true;
    case MSR_IA32_VMX_MISC:
        *val = VMX_MISC_TIMER_RATE | VMX_MISC_CR3_TARGETS << 16 |
               (env->features[FEAT_VMX_MISC] &
                (MSR_VMX_MISC_STORE_LMA | MSR_VMX_MISC_ACTIVITY_HLT |
                 MSR_VMX_MISC_ACTIVITY_SHUTDOWN |
                 MSR_VMX_MISC_ACTIVITY_WAIT_SIPI |
                 MSR_VMX_MISC_VMWRITE_VMEXIT | MSR_VMX_MISC_ZERO_LEN_INJECT));
        return true;
    case MSR_IA32_VMX_CR0_FIXED0:
    case MSR_IA32_VMX_CR4_FIXED0:
        *val = vmx_cr_fixed0(index == MSR_IA32_VMX_CR0_FIXED0 ? 0 : 4);
        return true;
    case MSR_IA32_VMX_CR0_FIXED1:
    case MSR_IA32_VMX_CR4_FIXED1:
        *val = vmx_cr_fixed1(env, index == MSR_IA32_VMX_CR0_FIXED1 ? 0 : 4);
        return true;
    case MSR_IA32_VMX_VMCS_ENUM:
        *val = vmcs_max_index() << 1;
        return true;
    case MSR_IA32_VMX_PROCBASED_CTLS2:
        if (!has_secondary) {
            return false;
        }
        *val = vmx_ctl_msr(secondary, 0, false);
        return true;
    case MSR_IA32_VMX_EPT_VPID_CAP:
        if (!has_secondary || !(secondary & (VMX_SECONDARY_EXEC_ENABLE_EPT |
                                             VMX_SECONDARY_EXEC_ENABLE_VPID))) {
            return false;
        }
        *val = vmx_ept_caps(env);
        if (secondary & VMX_SECONDARY_EXEC_ENABLE_EPT) {
            *val |= MSR_VMX_EPT_UC | MSR_VMX_EPT_WB;
        }
        return true;
    case MSR_IA32_VMX_VMFUNC:
        if (!has_secondary || !(secondary & VMX_SECONDARY_EXEC_ENABLE_VMFUNC)) {
            return false;
        }
        *val = env->features[FEAT_VMX_VMFUNC];
        return true;
    case MSR_IA32_VMX_PROCBASED_CTLS3:
        /*
         * All 64 bits are allowed 1-settings (Intel SDM 325462-093 Vol. 3D,
         * A.3.4).
         */
        if (!(procbased >> 32 & VMX_CPU_BASED_ACTIVATE_TERTIARY_CONTROLS)) {
            return false;
        }
        *val = env->features[FEAT_VMX_TERTIARY_CTLS];
        return true;
    case MSR_IA32_VMX_EXIT_CTLS2:
        /* All 64 bits too (Intel SDM 325462-093 Vol. 3D, A.4.2). */
        if (!(vmx_exit_features(env) &
              VMX_VM_EXIT_ACTIVATE_SECONDARY_CONTROLS)) {
            return false;
        }
        *val = vmx_exit2_features(env);
        return true;
    default:
        return false;
    }
}

/*
 * IA32_FEATURE_CONTROL, which firmware locks: the lock, VMX outside SMX,
 * and LMCE where the processor has them (Intel SDM 325462-093 Vol. 4,
 * Table 2-2).
 */
bool x86_feature_control_exists(CPUX86State *env)
{
    return IS_INTEL_CPU(env) ||
           (env->features[FEAT_1_ECX] & CPUID_EXT_VMX);
}

bool x86_feature_control_write(CPUX86State *env, uint64_t val)
{
    uint64_t valid = FEATURE_CONTROL_LOCKED;

    if (env->features[FEAT_1_ECX] & CPUID_EXT_VMX) {
        valid |= FEATURE_CONTROL_VMXON_ENABLED_OUTSIDE_SMX;
    }
    if (env->mcg_cap & MCG_LMCE_P) {
        valid |= FEATURE_CONTROL_LMCE;
    }
    if ((env->msr_ia32_feature_control & FEATURE_CONTROL_LOCKED) ||
        (val & ~valid)) {
        return false;
    }
    env->msr_ia32_feature_control = val;
    return true;
}

/*
 * INIT is blocked in VMX root operation (Intel SDM 325462-093 Vol. 3C,
 * 26.8): it waits for VMXOFF, or a VM entry, after which it exits.
 */
bool x86_vmx_holds_init(CPUX86State *env)
{
    if (!env->vmx.on || env->vmx.nonroot) {
        return false;
    }
    env->vmx.init_pending = true;
    return true;
}

/*
 * SMM is outside VMX operation, with CR4.VMXE put aside and clear before
 * the state-save area takes CR4. RSM returns to VMX operation and restores
 * CR4.VMXE, sets the CR0 and CR4 bits that VMX operation fixes, and gives
 * CS and SS the RPL of SS's DPL where VMX operation needs them equal (Intel
 * SDM 325462-093 Vol. 3C, 34.14.1 and 34.14.2).
 */
void x86_vmx_smm_enter(CPUX86State *env)
{
    env->vmx.smm_on = env->vmx.on;
    env->vmx.smm_nonroot = env->vmx.nonroot;
    env->vmx.smm_vmxe = env->cr[4] & CR4_VMXE_MASK;
    env->vmx.on = false;
    env->vmx.nonroot = false;
    cpu_x86_update_cr4(env, env->cr[4] & ~(uint64_t)CR4_VMXE_MASK);
}

void x86_vmx_smm_leave(CPUX86State *env)
{
    uint64_t fixed0 = vmx_cr_fixed0(0);
    bool unrestricted;
    int dpl;

    env->vmx.on = env->vmx.smm_on;
    env->vmx.nonroot = env->vmx.smm_nonroot;
    env->vmx.smm_on = false;
    env->vmx.smm_nonroot = false;
    if (env->vmx.smm_vmxe) {
        cpu_x86_update_cr4(env, env->cr[4] | CR4_VMXE_MASK);
        env->vmx.smm_vmxe = false;
    }
    if (!env->vmx.on) {
        return;
    }
    unrestricted = env->vmx.nonroot &&
                   (vmx_proc2(env) & VMX_SECONDARY_EXEC_UNRESTRICTED_GUEST);
    if (unrestricted) {
        fixed0 &= ~(CR0_PE_MASK | CR0_PG_MASK);
    }
    cpu_x86_update_cr0(env, (env->cr[0] | fixed0) & vmx_cr_fixed1(env, 0));
    cpu_x86_update_cr4(env, (env->cr[4] | vmx_cr_fixed0(4)) &
                            vmx_cr_fixed1(env, 4));
    if (!(env->eflags & VM_MASK) && !unrestricted) {
        dpl = (env->segs[R_SS].flags & DESC_DPL_MASK) >> DESC_DPL_SHIFT;
        env->segs[R_CS].selector = (env->segs[R_CS].selector & ~3) | dpl;
        env->segs[R_SS].selector = (env->segs[R_SS].selector & ~3) | dpl;
    }
}

/*
 * VMX non-root operation: VM entries, VM exits, and what causes the exits
 * (Intel SDM 325462-093 Vol. 3C, Chapters 26 to 30).
 */

#define VMCS(f) x86_vmcs_read(env, VMCS_##f)
#define VMCS_SET(f, v) x86_vmcs_write(env, VMCS_##f, v)

/*
 * The instruction information of an exit, with the extended instruction
 * information that has APX's 5-bit register numbers (Intel APX
 * 355828-009, 3.1.4.4.1).
 */
static void vmx_set_insn_info(CPUX86State *env, uint32_t info, uint64_t eii)
{
    VMCS_SET(EXIT_INSN_INFO, info);
    VMCS_SET(EXIT_EII, eii);
}

static uint32_t vmx_proc2(CPUX86State *env)
{
    return VMCS(PROC_CONTROLS) & VMX_CPU_BASED_ACTIVATE_SECONDARY_CONTROLS ?
           VMCS(PROC2_CONTROLS) : 0;
}

static uint64_t vmx_proc3(CPUX86State *env)
{
    return VMCS(PROC_CONTROLS) & VMX_CPU_BASED_ACTIVATE_TERTIARY_CONTROLS ?
           VMCS(PROC3_CONTROLS) : 0;
}

static uint64_t vmx_exit2(CPUX86State *env)
{
    return VMCS(EXIT_CONTROLS) & VMX_VM_EXIT_ACTIVATE_SECONDARY_CONTROLS ?
           VMCS(EXIT2_CONTROLS) : 0;
}

/*
 * RDMSR and WRMSR of IA32_SPEC_CTRL under "virtualize IA32_SPEC_CTRL"
 * (Intel SDM 325462-093 Vol. 3C, 28.3): RDMSR reads the shadow, and WRMSR
 * writes the MSR's bits that the mask leaves clear from its source, which
 * the shadow then takes whole. False where the control does not apply.
 */
bool x86_vmx_spec_ctrl_rdmsr(CPUX86State *env, uint32_t msr, uint64_t *val)
{
    if (msr != MSR_IA32_SPEC_CTRL ||
        !(vmx_proc3(env) & VMX_TERTIARY_EXEC_VIRT_SPEC_CTRL)) {
        return false;
    }
    *val = VMCS(SPEC_CTRL_SHADOW);
    return true;
}

bool x86_vmx_spec_ctrl_wrmsr(CPUX86State *env, uint32_t msr, uint64_t val,
                             uintptr_t ra)
{
    uint64_t mask = VMCS(SPEC_CTRL_MASK);

    if (msr != MSR_IA32_SPEC_CTRL ||
        !(vmx_proc3(env) & VMX_TERTIARY_EXEC_VIRT_SPEC_CTRL)) {
        return false;
    }
    if (!x86_cpu_wrmsr(env, msr, (env->spec_ctrl & mask) | (val & ~mask))) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
    VMCS_SET(SPEC_CTRL_SHADOW, val);
    return true;
}

#ifdef TARGET_X86_64
/* The FRED MSRs in the order of their VMCS fields. */
static uint64_t *vmx_fred_msr(CPUX86State *env, int i)
{
    uint64_t *msrs[] = {
        &env->fred_config, &env->fred_rsp1, &env->fred_rsp2, &env->fred_rsp3,
        &env->fred_stklvls, &env->fred_ssp1, &env->fred_ssp2, &env->fred_ssp3,
    };

    return msrs[i];
}

/* The FRED MSRs from the guest's or the host's fields at BASE. */
static void vmx_fred_load(CPUX86State *env, uint32_t base)
{
    for (int i = 0; i < 8; i++) {
        *vmx_fred_msr(env, i) = x86_vmcs_read(env, base + 2 * i);
    }
}
#endif

/* VMX access rights from and to QEMU's descriptor flags. */
static uint32_t vmx_ar(const SegmentCache *sc)
{
    if (!(sc->flags & DESC_P_MASK)) {
        return VMX_AR_UNUSABLE | ((sc->flags >> DESC_DPL_SHIFT) & 3) << 5;
    }
    return ((sc->flags >> DESC_TYPE_SHIFT) & 0xff) |
           ((sc->flags >> 20) & 0xf) << 12;
}

static uint32_t vmx_flags(uint32_t ar)
{
    if (ar & VMX_AR_UNUSABLE) {
        return VMX_AR_DPL(ar) << DESC_DPL_SHIFT;
    }
    return (ar & 0xff) << DESC_TYPE_SHIFT | ((ar >> 12) & 0xf) << 20;
}

/*
 * A VM exit: the exit information goes to the current VMCS, then the
 * main loop saves the guest's state and loads the host's (do_vmexit).
 */
G_NORETURN void x86_vmx_exit_full(CPUX86State *env, uint32_t reason,
                                  uint64_t qual, uint32_t intr_info,
                                  uint32_t intr_error, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);

    if (ra) {
        cpu_restore_state(cs, ra);
    }
    qemu_log_mask(CPU_LOG_INT, "VMX exit %u qual 0x%" PRIx64 " rip "
                  TARGET_FMT_lx "\n", reason, qual, env->eip);
    /*
     * An exit during an instruction that asserted a bus lock under "VMM
     * bus-lock detection" says so (Intel SDM 325462-093 Vol. 3C, 27.9.1).
     */
    if (env->vmx.bus_lock_pending) {
        reason |= VMX_EXIT_AFTER_BUS_LOCK;
        env->vmx.bus_lock_pending = false;
    }
    /*
     * So does one in the pushes after a shadow-stack switch marked the new
     * stack's token busy, under "prematurely busy shadow stack" (Intel SDM
     * 325462-093 Vol. 3C, 28.4.3 and 30.2.1).
     */
    if (env->vmx.shstk_pushes &&
        (vmx_exit2(env) & VMX_VM_EXIT2_PREMATURELY_BUSY_SS)) {
        reason |= VMX_EXIT_PREMATURELY_BUSY_SS;
    }
    env->vmx.shstk_pushes = false;
    VMCS_SET(EXIT_REASON, reason);
    VMCS_SET(EXIT_QUALIFICATION, qual);
    VMCS_SET(EXIT_INTR_INFO, intr_info);
    VMCS_SET(EXIT_INTR_ERROR, intr_error);
    VMCS_SET(EXIT_INSN_LEN, env->svm_insn_len);
    env->iret_nmi_unblocked = false;
    env->vmx.exit_nmi = reason == VMX_EXIT_EXCEPTION_NMI &&
                        (intr_info & VMX_INTR_TYPE_MASK) ==
                        VMX_INTR_TYPE_NMI << VMX_INTR_TYPE_SHIFT;
    cs->exception_index = EXCP_VMEXIT;
    env->old_exception = -1;
    env->fred_nested = false;
    cpu_loop_exit(cs);
}

G_NORETURN void x86_vmx_exit(CPUX86State *env, uint32_t reason,
                             uint64_t qual, uintptr_t ra)
{
    x86_vmx_exit_full(env, reason, qual, 0, 0, ra);
}

/* The MSR bitmaps (Intel SDM 325462-093 Vol. 3C, 27.6.9). */
static bool vmx_msr_exits(CPUX86State *env, uint32_t msr, bool write)
{
    uint64_t base = VMCS(MSR_BITMAP);
    uint32_t offset = write ? 2048 : 0;

    if (!(VMCS(PROC_CONTROLS) & VMX_CPU_BASED_USE_MSR_BITMAPS)) {
        return true;
    }
    if (msr >= 0xc0000000 && msr <= 0xc0001fff) {
        offset += 1024;
        msr -= 0xc0000000;
    } else if (msr > 0x1fff) {
        return true;
    }
    return x86_ldub_phys(env_cpu(env), base + offset + msr / 8) &
           (1 << (msr & 7));
}

/*
 * The I/O bitmaps, or unconditional I/O exiting (Intel SDM 325462-093 Vol. 3C,
 * 27.6.4).
 */
static bool vmx_io_exits(CPUX86State *env, uint32_t port, int size)
{
    uint32_t proc = VMCS(PROC_CONTROLS);

    if (!(proc & VMX_CPU_BASED_USE_IO_BITMAPS)) {
        return proc & VMX_CPU_BASED_UNCOND_IO_EXITING;
    }
    for (int i = 0; i < size; i++) {
        uint32_t p = port + i;
        uint64_t base;

        if (p > 0xffff) {
            return true;
        }
        base = p < 0x8000 ? VMCS(IO_BITMAP_A) : VMCS(IO_BITMAP_B);
        if (x86_ldub_phys(env_cpu(env), base + (p & 0x7fff) / 8) &
            (1 << (p & 7))) {
            return true;
        }
    }
    return false;
}

/*
 * An I/O instruction's exit: the qualification gives its size,
 * direction, string and REP forms, and port; a string form also the
 * linear address of its memory operand and the address size and segment
 * in the instruction information (Intel SDM 325462-093 Vol. 3C, Table
 * 30-5 and 30.2.5).
 */
void x86_vmx_check_io(CPUX86State *env, uint32_t port, uint32_t svm_flags,
                      uintptr_t ra)
{
    int size = (svm_flags & SVM_IOIO_SIZE_MASK) >> SVM_IOIO_SIZE_SHIFT;
    uint64_t qual;
    int asize = 0;

    size = size == 4 ? 4 : size == 2 ? 2 : 1;
    if (!vmx_io_exits(env, port, size)) {
        return;
    }
    qual = (size - 1) | (uint64_t)port << 16;
    if (svm_flags & SVM_IOIO_TYPE_MASK) {
        qual |= 1 << 3;
    }
    if (svm_flags & SVM_IOIO_STR_MASK) {
        bool in = svm_flags & SVM_IOIO_TYPE_MASK;
        int seg = in ? R_ES : (svm_flags >> SVM_IOIO_SEG_SHIFT) & 7;
        target_ulong offset = env->regs[in ? R_EDI : R_ESI];

        asize = (svm_flags >> SVM_IOIO_ASIZE_SHIFT) & 7;
        asize = asize == 4 ? 2 : asize == 2 ? 1 : 0;
        if (asize == 0) {
            offset &= 0xffff;
        } else if (asize == 1) {
            offset &= 0xffffffff;
        }
        qual |= 1 << 4;
        VMCS_SET(GUEST_LINEAR_ADDR, env->segs[seg].base + offset);
        vmx_set_insn_info(env, asize << 7 | seg << 15, asize << 2 | seg << 7);
    }
    if (svm_flags & SVM_IOIO_REP_MASK) {
        qual |= 1 << 5;
    }
    if (svm_flags & SVM_IOIO_IMM_MASK) {
        qual |= 1 << 6;
    }
    x86_vmx_exit(env, VMX_EXIT_IO, qual, ra);
}

/*
 * Whether an exception exits, by the exception bitmap and, for #PF, the
 * page-fault error-code mask and match (Intel SDM 325462-093 Vol. 3C, 27.6.3).
 */
bool x86_vmx_exception_exits(CPUX86State *env, int vector,
                             uint32_t error_code)
{
    uint32_t bitmap = VMCS(EXCEPTION_BITMAP);

    if (vector == EXCP0E_PAGE) {
        bool match = (error_code & VMCS(PF_ERROR_MASK)) ==
                     VMCS(PF_ERROR_MATCH);

        return ((bitmap >> EXCP0E_PAGE) & 1) == match;
    }
    return vector < 32 && (bitmap >> vector) & 1;
}

/*
 * "NMI unblocking due to IRET", bit 12 of the exit's interruption
 * information or qualification, where an IRET that unblocked NMIs (or
 * virtual NMIs) exits for VECTOR, or -1 for no exception, and where the bit
 * is defined: NMI exiting off or virtual NMIs on, no event in delivery, and
 * no #DF (Intel SDM 325462-093 Vol. 3C, 30.2.3).
 */
static uint32_t vmx_iret_unblocking(CPUX86State *env, int vector)
{
    uint32_t pin = VMCS(PIN_CONTROLS);

    if (!env->iret_nmi_unblocked || vector == EXCP08_DBLE ||
        ((pin & VMX_PIN_BASED_NMI_EXITING) &&
         !(pin & VMX_PIN_BASED_VIRTUAL_NMIS)) ||
        (env->vmx.idt_vectoring_info & VMX_INTR_VALID)) {
        return 0;
    }
    return 1 << 12;
}

static void vmx_exception_exit(CPUX86State *env, int vector,
                               uint32_t error_code, uintptr_t ra)
{
    uint32_t type = env->vmx.soft_exception ? env->vmx.soft_exception
                                            : VMX_INTR_TYPE_HW_EXCEPTION;
    uint32_t info = vector | type << VMX_INTR_TYPE_SHIFT | VMX_INTR_VALID;
    uint64_t qual = 0;

    /* What does not exit keeps its type for the IDT-vectoring information. */
    if (!x86_vmx_exception_exits(env, vector, error_code)) {
        return;
    }
    /*
     * One in FRED event delivery is nested on it, but #DF (Intel SDM
     * 325462-093 Vol. 3C, 30.2.2).
     */
    if (env->fred_nested && type == VMX_INTR_TYPE_HW_EXCEPTION &&
        vector != EXCP08_DBLE) {
        info |= VMX_INTR_NESTED;
    }
    env->vmx.soft_exception = 0;
    info |= vmx_iret_unblocking(env, vector);
    if (type == VMX_INTR_TYPE_HW_EXCEPTION &&
        exception_has_error_code(vector) && (env->cr[0] & CR0_PE_MASK)) {
        info |= VMX_INTR_ERROR_VALID;
    } else {
        error_code = 0;
    }
    if (vector == EXCP0E_PAGE) {
        qual = env->vmx.exception_qual;
    } else if (vector == EXCP01_DB && type == VMX_INTR_TYPE_HW_EXCEPTION) {
        /* DR6 keeps its value (Intel SDM 325462-093 Vol. 3C, 30.1). */
        qual = env->db_payload & VMX_DB_BITS;
        env->db_payload = 0;
    }
    x86_vmx_exit_full(env, VMX_EXIT_EXCEPTION_NMI, qual, info, error_code,
                      ra);
}

/*
 * CR3 loads that match a CR3-target value do not exit (Intel SDM 325462-093
 * Vol. 3C, 28.1.3).
 */
static bool vmx_cr3_target(CPUX86State *env, uint64_t cr3)
{
    uint32_t count = MIN(VMCS(CR3_TARGET_COUNT), VMX_MISC_CR3_TARGETS);

    for (uint32_t i = 0; i < count; i++) {
        if (x86_vmcs_read(env, VMCS_CR3_TARGET(i)) == cr3) {
            return true;
        }
    }
    return false;
}

/*
 * MOV to CR0, CR3, CR4, or CR8 in non-root operation: the exit, or the
 * value the processor writes, keeping the bits the guest/host masks own
 * (Intel SDM 325462-093 Vol. 3C, 28.1.3 and 28.3). gpr is the source
 * register's number.
 */
uint64_t x86_vmx_cr_write(CPUX86State *env, int cr, uint64_t val, int gpr,
                          uintptr_t ra)
{
    uint64_t qual = cr | (uint64_t)gpr << 8;
    uint64_t mask, shadow;

    switch (cr) {
    case 0:
    case 4:
        mask = cr ? VMCS(CR4_MASK) : VMCS(CR0_MASK);
        shadow = cr ? VMCS(CR4_SHADOW) : VMCS(CR0_SHADOW);
        if ((val ^ shadow) & mask) {
            x86_vmx_exit(env, VMX_EXIT_CR_ACCESS, qual, ra);
        }
        return (val & ~mask) | (env->cr[cr] & mask);
    case 3:
        if ((VMCS(PROC_CONTROLS) & VMX_CPU_BASED_CR3_LOAD_EXITING) &&
            !vmx_cr3_target(env, val)) {
            x86_vmx_exit(env, VMX_EXIT_CR_ACCESS, qual, ra);
        }
        return val;
    case 8:
        if (VMCS(PROC_CONTROLS) & VMX_CPU_BASED_CR8_LOAD_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_CR_ACCESS, qual, ra);
        }
        return val;
    default:
        return val;
    }
}

/* MOV from CR0 or CR4 reads the read shadow's bits where masks own them. */
target_ulong x86_vmx_cr_read(CPUX86State *env, int cr)
{
    uint64_t mask = cr ? VMCS(CR4_MASK) : VMCS(CR0_MASK);
    uint64_t shadow = cr ? VMCS(CR4_SHADOW) : VMCS(CR0_SHADOW);

    return (env->cr[cr] & ~mask) | (shadow & mask);
}

/*
 * MOV from and to CR8 under "use TPR shadow" access VTPR, at offset 80H
 * of the virtual-APIC page, rather than the TPR (Intel SDM 325462-093
 * Vol. 3C, 32.1.1 and 32.3).
 */
bool x86_vmx_tpr_shadow(CPUX86State *env)
{
    return env->vmx.nonroot &&
           (VMCS(PROC_CONTROLS) & VMX_CPU_BASED_TPR_SHADOW);
}

target_ulong x86_vmx_read_cr8(CPUX86State *env)
{
    return x86_ldub_phys(env_cpu(env), VMCS(VIRTUAL_APIC_ADDR) + 0x80) >> 4;
}

/*
 * Without virtual-interrupt delivery, TPR virtualization calls for a
 * TPR-below-threshold VM exit where VTPR[7:4] is below the TPR threshold
 * (Intel SDM 325462-093 Vol. 3C, 32.1.2).
 */
static bool vmx_tpr_below_threshold(CPUX86State *env)
{
    uint8_t vtpr = x86_ldub_phys(env_cpu(env), VMCS(VIRTUAL_APIC_ADDR) + 0x80);

    return !(vmx_proc2(env) & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) &&
           vtpr >> 4 < (VMCS(TPR_THRESHOLD) & 0xf);
}

/*
 * A trap-like VM exit after the instruction at RA, whose single-step trap
 * stays pending (Intel SDM 325462-093 Vol. 3C, 30.3.4).
 */
static G_NORETURN void vmx_trap_exit(CPUX86State *env, uint32_t reason,
                                     uint64_t qual, uintptr_t ra)
{
    cpu_restore_state(env_cpu(env), ra);
    x86_pmu_restored_retired(env);
    env->eip += env->svm_insn_len;
    do_end_instruction(env);
    env->vmx.exit_pending_dbg = x86_step_trap(env, false);
    x86_vmx_exit(env, reason, qual, 0);
}

/*
 * Virtual-interrupt delivery's state (Intel SDM 325462-093 Vol. 3C, 32.1.1
 * and 27.4.2): VPPR, VISR, and VIRR on the virtual-APIC page, the bit of
 * vector x of the latter two at bit x & 1FH of the 32 bits at their base
 * plus (x & E0H) >> 1, and RVI and SVI, the low and high bytes of the guest
 * interrupt status, which stays in the VMCS.
 */
#define VMX_VAPIC_VPPR 0xa0
#define VMX_VAPIC_VEOI 0xb0
#define VMX_VAPIC_VISR 0x100
#define VMX_VAPIC_VIRR 0x200
#define VMX_VAPIC_VICR_LO 0x300

static void vmx_vapic_set_bit(CPUX86State *env, hwaddr base, int vector,
                              bool set)
{
    CPUState *cs = env_cpu(env);
    hwaddr addr = VMCS(VIRTUAL_APIC_ADDR) + base + ((vector & 0xe0) >> 1);
    uint32_t bit = 1U << (vector & 0x1f);
    uint32_t val = x86_ldl_phys(cs, addr);

    x86_stl_phys(cs, addr, set ? val | bit : val & ~bit);
}

/* The highest vector set in VISR or VIRR, else 0. */
static int vmx_vapic_highest(CPUX86State *env, hwaddr base)
{
    CPUState *cs = env_cpu(env);
    hwaddr vapic = VMCS(VIRTUAL_APIC_ADDR);

    for (int i = 7; i >= 0; i--) {
        uint32_t val = x86_ldl_phys(cs, vapic + base + i * 0x10);

        if (val) {
            return i * 32 + 31 - clz32(val);
        }
    }
    return 0;
}

static void vmx_set_rvi(CPUX86State *env, int rvi)
{
    VMCS_SET(GUEST_INTR_STATUS, (VMCS(GUEST_INTR_STATUS) & 0xff00) | rvi);
}

static void vmx_set_svi(CPUX86State *env, int svi)
{
    VMCS_SET(GUEST_INTR_STATUS, (VMCS(GUEST_INTR_STATUS) & 0xff) | svi << 8);
}

/* PPR virtualization (Intel SDM 325462-093 Vol. 3C, 32.1.3). */
static void vmx_ppr_virtualize(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    hwaddr vapic = VMCS(VIRTUAL_APIC_ADDR);
    uint8_t vtpr = x86_ldub_phys(cs, vapic + 0x80);
    uint8_t svi = VMCS(GUEST_INTR_STATUS) >> 8;

    x86_stl_phys(cs, vapic + VMX_VAPIC_VPPR,
                 vtpr >> 4 >= svi >> 4 ? vtpr : svi & 0xf0);
}

/*
 * The evaluation of pending virtual interrupts (Intel SDM 325462-093 Vol.
 * 3C, 32.2.1), which recognizes one, without "interrupt-window exiting",
 * where RVI[7:4] is above VPPR[7:4].
 */
static void vmx_vintr_evaluate(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint8_t rvi = VMCS(GUEST_INTR_STATUS);
    uint8_t vppr = x86_ldub_phys(cs, VMCS(VIRTUAL_APIC_ADDR) + VMX_VAPIC_VPPR);

    env->vmx.vintr_pending =
        !(VMCS(PROC_CONTROLS) & VMX_CPU_BASED_VIRTUAL_INTR_PENDING) &&
        rvi >> 4 > vppr >> 4;
    if (env->vmx.vintr_pending) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VMX);
        qatomic_set(&cs->neg.icount_decr.u16.high, -1);
    }
}

/*
 * Virtual-interrupt delivery (Intel SDM 325462-093 Vol. 3C, 32.2.2): the
 * vector of RVI goes in service and to the guest through its IDT, as an
 * external interrupt would.
 */
static void vmx_vintr_deliver(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    int vector = VMCS(GUEST_INTR_STATUS) & 0xff;

    vmx_vapic_set_bit(env, VMX_VAPIC_VISR, vector, true);
    vmx_set_svi(env, vector);
    x86_stl_phys(cs, VMCS(VIRTUAL_APIC_ADDR) + VMX_VAPIC_VPPR, vector & 0xf0);
    vmx_vapic_set_bit(env, VMX_VAPIC_VIRR, vector, false);
    vmx_set_rvi(env, vmx_vapic_highest(env, VMX_VAPIC_VIRR));
    env->vmx.vintr_pending = false;
    /*
     * The vector UINV, with CR4.UINTR and IA32_EFER.LMA set, is a user-
     * interrupt notification: the first steps of EOI virtualization take
     * it out of service, without the EOI-exit bitmap, then processing
     * follows, and the HLT state, where it came in it, holds (Intel SDM
     * 325462-093 Vol. 3C, 32.2.3).
     */
    if ((env->cr[4] & CR4_UINTR_MASK) && (env->hflags & HF_LMA_MASK) &&
        vector == x86_uintr_uinv(env)) {
        vmx_vapic_set_bit(env, VMX_VAPIC_VISR, vector, false);
        vmx_set_svi(env, vmx_vapic_highest(env, VMX_VAPIC_VISR));
        vmx_ppr_virtualize(env);
        x86_uintr_process(env);
        if (env->vmx.exit_hlt) {
            cs->halted = 1;
            cs->exception_index = EXCP_HLT;
            cpu_loop_exit(cs);
        }
        return;
    }
    do_interrupt_x86_hardirq(env, vector, 1);
    cs->exception_index = -1;
}

/*
 * TPR virtualization after the instruction at RA wrote VTPR (Intel SDM
 * 325462-093 Vol. 3C, 32.1.2).
 */
static void vmx_tpr_virtualize(CPUX86State *env, uintptr_t ra)
{
    if (vmx_proc2(env) & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) {
        vmx_ppr_virtualize(env);
        vmx_vintr_evaluate(env);
    } else if (vmx_tpr_below_threshold(env)) {
        vmx_trap_exit(env, VMX_EXIT_TPR_BELOW_THRESHOLD, 0, ra);
    }
}

/*
 * EOI virtualization (Intel SDM 325462-093 Vol. 3C, 32.1.4), whose EOI-
 * induced VM exits, for vectors the EOI-exit bitmap names, are trap-like.
 */
static void vmx_eoi_virtualize(CPUX86State *env, uintptr_t ra)
{
    int vector = VMCS(GUEST_INTR_STATUS) >> 8;
    uint64_t bitmap = x86_vmcs_read(env, VMCS_EOI_EXIT_BITMAP(vector >> 6));

    vmx_vapic_set_bit(env, VMX_VAPIC_VISR, vector, false);
    vmx_set_svi(env, vmx_vapic_highest(env, VMX_VAPIC_VISR));
    vmx_ppr_virtualize(env);
    if (bitmap & 1ULL << (vector & 63)) {
        vmx_trap_exit(env, VMX_EXIT_EOI_INDUCED, vector, ra);
    }
    vmx_vintr_evaluate(env);
}

/* Self-IPI virtualization (Intel SDM 325462-093 Vol. 3C, 32.1.5). */
static void vmx_self_ipi_virtualize(CPUX86State *env, int vector)
{
    vmx_vapic_set_bit(env, VMX_VAPIC_VIRR, vector, true);
    vmx_set_rvi(env, MAX(VMCS(GUEST_INTR_STATUS) & 0xff, vector));
    vmx_vintr_evaluate(env);
}

/*
 * Virtual-interrupt posting (Intel SDM 325462-093 Vol. 3C, 32.1.6.1): the
 * request bit of VECTOR, then the outstanding-notification bit where it and
 * suppress-notify are clear, each set atomically in the 64-byte PID, which
 * other processors write too. True where the notification is due, NV and
 * NDST its vector and destination.
 */
static bool vmx_pid_post(CPUX86State *env, hwaddr pid, int vector,
                         uint8_t *nv, uint32_t *ndst)
{
    CPUState *cs = env_cpu(env);
    hwaddr len = 64;
    uint32_t *desc = address_space_map(cs->as, pid, &len, true,
                                       MEMTXATTRS_UNSPECIFIED);
    uint32_t old;
    bool notify;

    if (!desc || len < 64) {
        if (desc) {
            address_space_unmap(cs->as, desc, len, false, 0);
        }
        x86_stl_phys(cs, pid + vector / 32 * 4,
                     x86_ldl_phys(cs, pid + vector / 32 * 4) |
                     1u << (vector % 32));
        old = x86_ldl_phys(cs, pid + 32);
        notify = !(old & 3);
        if (notify) {
            x86_stl_phys(cs, pid + 32, old | 1);
        }
        *nv = old >> 16;
        *ndst = x86_ldl_phys(cs, pid + 36);
        return notify;
    }
    qatomic_or(&desc[vector / 32], cpu_to_le32(1u << (vector % 32)));
    do {
        old = qatomic_read(&desc[8]);
        notify = !(le32_to_cpu(old) & 3);
    } while (notify &&
             qatomic_cmpxchg(&desc[8], old, old | cpu_to_le32(1)) != old);
    *nv = le32_to_cpu(old) >> 16;
    *ndst = le32_to_cpu(qatomic_read(&desc[9]));
    address_space_unmap(cs->as, desc, len, true, 64);
    return notify;
}

/*
 * IPI virtualization (Intel SDM 325462-093 Vol. 3C, 32.1.6.2): the virtual
 * IPI of VECTOR to virtual APIC ID ID posts VECTOR in the PID the ID-th
 * entry of the PID-pointer table names, and the notification it may call
 * for is an IPI of NV to NDST, NDST[15:8] where the local APIC is in xAPIC
 * mode. A vector below 10H, an ID past the last PID-pointer index, and an
 * entry not valid or with bits beyond the address width make an APIC-write
 * VM exit for 300H instead.
 */
static void vmx_ipi_virtualize(CPUX86State *env, int vector, uint32_t id,
                               uintptr_t ra)
{
    APICCommonState *apic = env_archcpu(env)->apic_state;
    uint64_t entry;
    uint32_t ndst;
    uint8_t nv;

    if (vector < 16 || id > VMCS(LAST_PID_INDEX)) {
        vmx_trap_exit(env, VMX_EXIT_APIC_WRITE, VMX_VAPIC_VICR_LO, ra);
    }
    entry = x86_ldq_phys(env_cpu(env), VMCS(PID_TABLE_ADDR) + 8ULL * id);
    if ((entry & 0x3f) != 1 || entry >> env_archcpu(env)->phys_bits) {
        vmx_trap_exit(env, VMX_EXIT_APIC_WRITE, VMX_VAPIC_VICR_LO, ra);
    }
    if (vmx_pid_post(env, entry & ~0x3fULL, vector, &nv, &ndst)) {
        BQL_LOCK_GUARD();
        apic_send_fixed_ipi(is_x2apic_mode(apic) ? ndst : ndst >> 8 & 0xff,
                            nv);
    }
}

/*
 * The notification IPI of SENDUIPI in non-root operation (Intel SDM
 * 325462-093 Vol. 3C, 32.7): without "use TPR shadow", sent as outside it;
 * otherwise written to VICR, the xAPIC way with "virtualize APIC accesses"
 * and the x2APIC way without, then virtualized by IPI virtualization, or
 * an APIC-write VM exit for 300H without that. False where it is sent.
 */
bool x86_vmx_senduipi(CPUX86State *env, uint32_t ndst, uint8_t nv,
                      uintptr_t ra)
{
    CPUState *cs = env_cpu(env);
    hwaddr vapic = VMCS(VIRTUAL_APIC_ADDR);
    uint32_t id = ndst;

    if (!(VMCS(PROC_CONTROLS) & VMX_CPU_BASED_TPR_SHADOW)) {
        return false;
    }
    if (env->vmx.apic_access != ~0ULL) {
        id = ndst >> 8 & 0xff;
        x86_stl_phys(cs, vapic + VMX_VAPIC_VICR_LO + 0x10, id << 24);
        x86_stl_phys(cs, vapic + VMX_VAPIC_VICR_LO, nv);
    } else {
        x86_stq_phys(cs, vapic + VMX_VAPIC_VICR_LO, (uint64_t)ndst << 32 | nv);
    }
    if (!(vmx_proc3(env) & VMX_TERTIARY_EXEC_IPI_VIRT)) {
        vmx_trap_exit(env, VMX_EXIT_APIC_WRITE, VMX_VAPIC_VICR_LO, ra);
    }
    vmx_ipi_virtualize(env, nv, id, ra);
    return true;
}

/*
 * Posted-interrupt processing, for an external interrupt of the
 * notification vector (Intel SDM 325462-093 Vol. 3C, 32.6): the
 * outstanding-notification bit of the descriptor, which other processors
 * write too, clears atomically, the local APIC takes an EOI, the requests
 * of the descriptor move atomically to VIRR and RVI, and pending virtual
 * interrupts are evaluated.
 */
static void vmx_posted_interrupts(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    hwaddr vapic = VMCS(VIRTUAL_APIC_ADDR);
    hwaddr len = 64;
    uint32_t *desc = address_space_map(cs->as, VMCS(PI_DESC_ADDR), &len,
                                       true, MEMTXATTRS_UNSPECIFIED);
    int rvi = VMCS(GUEST_INTR_STATUS) & 0xff;

    if (desc && len == 64) {
        qatomic_and(&desc[8], cpu_to_le32(~1U));
    }
    apic_write_eoi(env_archcpu(env)->apic_state);
    for (int i = 0; desc && len == 64 && i < 8; i++) {
        uint32_t pir = le32_to_cpu(qatomic_xchg(&desc[i], 0));
        hwaddr virr = vapic + VMX_VAPIC_VIRR + i * 0x10;

        if (pir) {
            x86_stl_phys(cs, virr, x86_ldl_phys(cs, virr) | pir);
            rvi = MAX(rvi, i * 32 + 31 - clz32(pir));
        }
    }
    if (desc) {
        address_space_unmap(cs->as, desc, len, true, len);
    }
    vmx_set_rvi(env, rvi);
    vmx_vintr_evaluate(env);
}

/*
 * MOV to CR8 leaves VTPR its source's bits 3:0 in bits 7:4 (Intel SDM
 * 325462-093 Vol. 3C, 32.3).
 */
void x86_vmx_write_cr8(CPUX86State *env, target_ulong val, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);

    x86_stl_phys(cs, VMCS(VIRTUAL_APIC_ADDR) + 0x80, (val & 0xf) << 4);
    vmx_tpr_virtualize(env, ra);
}

/*
 * The access types of APIC-access VM exits (Intel SDM 325462-093 Vol. 3C,
 * Table 30-6).
 */
#define VMX_APIC_ACCESS_READ 0
#define VMX_APIC_ACCESS_WRITE 1
#define VMX_APIC_ACCESS_FETCH 2
#define VMX_APIC_ACCESS_DELIVERY 3

/*
 * The 16-byte lines of the APIC-access page whose accesses "APIC-register
 * virtualization" virtualizes, as bits by offset over 16: for writes, ID,
 * TPR, EOI, LDR, DFR, SVR, ESR, ICR, the LVT, the timer's initial count, and
 * its divide configuration; for reads, also version, ISR, TMR, and IRR
 * (Intel SDM 325462-093 Vol. 3C, 32.4.2 and 32.4.3.1).
 */
#define VMX_APIC_LINE(offset) (1ULL << ((offset) >> 4))
#define VMX_APIC_LINES(first, last) \
    ((VMX_APIC_LINE(last) << 1) - VMX_APIC_LINE(first))
#define VMX_APIC_REG_VIRT_WRITES \
    (VMX_APIC_LINE(0x20) | VMX_APIC_LINE(0x80) | VMX_APIC_LINE(0xb0) | \
     VMX_APIC_LINES(0xd0, 0xf0) | VMX_APIC_LINE(0x280) | \
     VMX_APIC_LINES(0x300, 0x380) | VMX_APIC_LINE(0x3e0))
#define VMX_APIC_REG_VIRT_READS \
    (VMX_APIC_REG_VIRT_WRITES | VMX_APIC_LINE(0x30) | \
     VMX_APIC_LINES(0x100, 0x270))

/*
 * The APIC-access page (Intel SDM 325462-093 Vol. 3C, 32.4), whose data
 * accesses TLB entries send to the AVIC address space's page. With "use
 * TPR shadow", accesses of 32 bits or fewer within the low 4 bytes of a
 * 16-byte line are virtualized, made to the virtual-APIC page, at offset
 * 080H, with "virtual-interrupt delivery" at 0B0H and 300H, with "IPI
 * virtualization" writes at 300H, and with "APIC-register virtualization"
 * in the lines it lists; others exit, before they are made, as do all of
 * event delivery's, though the processor virtualizes some of those.
 */
static bool vmx_apic_virtualized(CPUX86State *env, hwaddr offset,
                                 unsigned size, bool write)
{
    uint32_t proc2 = vmx_proc2(env);
    uint64_t lines = write ? VMX_APIC_REG_VIRT_WRITES : VMX_APIC_REG_VIRT_READS;

    if (!(VMCS(PROC_CONTROLS) & VMX_CPU_BASED_TPR_SHADOW) || size > 4 ||
        ((offset | (offset + size - 1)) & 0xc) ||
        (env->vmx.idt_vectoring_info & VMX_INTR_VALID)) {
        return false;
    }
    return offset == 0x80 ||
           ((proc2 & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) &&
            (offset == VMX_VAPIC_VEOI || offset == VMX_VAPIC_VICR_LO)) ||
           (write && (vmx_proc3(env) & VMX_TERTIARY_EXEC_IPI_VIRT) &&
            offset == VMX_VAPIC_VICR_LO) ||
           ((proc2 & VMX_SECONDARY_EXEC_APIC_REGISTER_VIRT) &&
            offset < 0x400 && (lines & VMX_APIC_LINE(offset)));
}

static G_NORETURN void vmx_apic_access_exit(CPUX86State *env, hwaddr offset,
                                            uint32_t type, uintptr_t ra)
{
    if (env->vmx.idt_vectoring_info & VMX_INTR_VALID) {
        type = VMX_APIC_ACCESS_DELIVERY;
    }
    x86_vmx_exit(env, VMX_EXIT_APIC_ACCESS, (offset & 0xfff) | type << 12, ra);
}

G_NORETURN void x86_vmx_apic_fetch_exit(CPUX86State *env, vaddr addr,
                                        uintptr_t ra)
{
    vmx_apic_access_exit(env, addr, VMX_APIC_ACCESS_FETCH, ra);
}

uint64_t x86_vmx_apic_read(CPUX86State *env, hwaddr offset, unsigned size,
                           uintptr_t ra)
{
    uint8_t buf[8];

    if (!vmx_apic_virtualized(env, offset, size, false)) {
        vmx_apic_access_exit(env, offset, VMX_APIC_ACCESS_READ, ra);
    }
    address_space_read(env_cpu(env)->as, VMCS(VIRTUAL_APIC_ADDR) + offset,
                       MEMTXATTRS_UNSPECIFIED, buf, size);
    return ldn_le_p(buf, size);
}

/*
 * A virtualized write and its APIC-write emulation (Intel SDM 325462-093
 * Vol. 3C, 32.4.3.2): at offset 080H, bytes 3:1 of VTPR clear, then TPR
 * virtualization; with virtual-interrupt delivery, at 0B0H, VEOI clears,
 * then EOI virtualization, and at 300H, a fixed edge-triggered self-IPI of
 * vector 10H or above in VICR_LO, its reserved bits and delivery status
 * clear, is virtualized; otherwise there, with IPI virtualization, a fixed
 * edge-triggered IPI to a physical destination, no shorthand, reserved
 * bits and delivery status clear, to the APIC ID in VICR_HI[31:24]; at
 * 310H to 313H, bytes 2:0 of VICR_HI clear; at others, an APIC-write VM
 * exit, trap-like. It comes at once, not after the operation, so a
 * trap-like exit leaves out what the instruction does past its store.
 */
void x86_vmx_apic_write(CPUX86State *env, hwaddr offset, uint64_t val,
                        unsigned size, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);
    hwaddr vapic = VMCS(VIRTUAL_APIC_ADDR);
    bool vid = vmx_proc2(env) & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY;
    bool ipiv = vmx_proc3(env) & VMX_TERTIARY_EXEC_IPI_VIRT;
    uint32_t icr;
    uint8_t buf[8];

    if (!vmx_apic_virtualized(env, offset, size, true)) {
        vmx_apic_access_exit(env, offset, VMX_APIC_ACCESS_WRITE, ra);
    }
    stn_le_p(buf, size, val);
    address_space_write(cs->as, vapic + offset, MEMTXATTRS_UNSPECIFIED, buf,
                        size);
    icr = x86_ldl_phys(cs, vapic + VMX_VAPIC_VICR_LO);
    if (offset == 0x80) {
        x86_stl_phys(cs, vapic + 0x80, x86_ldub_phys(cs, vapic + 0x80));
        vmx_tpr_virtualize(env, ra);
    } else if (vid && offset == VMX_VAPIC_VEOI) {
        x86_stl_phys(cs, vapic + VMX_VAPIC_VEOI, 0);
        vmx_eoi_virtualize(env, ra);
    } else if (vid && offset == VMX_VAPIC_VICR_LO &&
               (icr & 0xffffb700) == 1 << 18 && (icr & 0xf0)) {
        vmx_self_ipi_virtualize(env, icr & 0xff);
    } else if (ipiv && offset == VMX_VAPIC_VICR_LO &&
               !(icr & 0xffffbf00)) {
        vmx_ipi_virtualize(env, icr & 0xff,
                           x86_ldl_phys(cs, vapic + 0x310) >> 24, ra);
    } else if (offset >= 0x310 && offset <= 0x313) {
        x86_stl_phys(cs, vapic + 0x310,
                     x86_ldl_phys(cs, vapic + 0x310) & 0xff000000);
    } else {
        vmx_trap_exit(env, VMX_EXIT_APIC_WRITE, offset, ra);
    }
}

/*
 * RDMSR and WRMSR of 800H to 8FFH under "virtualize x2APIC mode", whatever
 * the local APIC's mode (Intel SDM 325462-093 Vol. 3C, 32.5): reads of
 * 808H, and with "APIC-register virtualization" of all of them, give the
 * 8 bytes at (ECX & FFH) << 4 on the virtual-APIC page; writes of 808H,
 * with virtual-interrupt delivery of 80BH and 83FH, and with IPI
 * virtualization of 830H, store EDX:EAX there after the usual checks of
 * reserved bits, then virtualize the TPR, an EOI, a self-IPI of vector 10H
 * or above, else exit as an APIC write of 3F0H would, or a fixed
 * edge-triggered IPI to the physical destination EDX, no shorthand, else
 * exit as an APIC write of 300H would. Both are false where the access
 * goes on as usual.
 */
static bool vmx_x2apic_virtualized(CPUX86State *env, uint32_t msr)
{
    return env->vmx.nonroot && msr >= MSR_APIC_START && msr <= MSR_APIC_END &&
           (vmx_proc2(env) & VMX_SECONDARY_EXEC_VIRTUALIZE_X2APIC_MODE);
}

bool x86_vmx_x2apic_rdmsr(CPUX86State *env, uint32_t msr, uint64_t *val)
{
    if (!vmx_x2apic_virtualized(env, msr) ||
        (msr != 0x808 &&
         !(vmx_proc2(env) & VMX_SECONDARY_EXEC_APIC_REGISTER_VIRT))) {
        return false;
    }
    *val = x86_ldq_phys(env_cpu(env),
                        VMCS(VIRTUAL_APIC_ADDR) + ((msr & 0xff) << 4));
    return true;
}

bool x86_vmx_x2apic_wrmsr(CPUX86State *env, uint32_t msr, uint64_t val,
                          uintptr_t ra)
{
    bool vid = vmx_proc2(env) & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY;
    bool ipiv = vmx_proc3(env) & VMX_TERTIARY_EXEC_IPI_VIRT;

    if (!vmx_x2apic_virtualized(env, msr) ||
        !(msr == 0x808 || (vid && (msr == 0x80b || msr == 0x83f)) ||
          (ipiv && msr == 0x830))) {
        return false;
    }
    if (msr == 0x830 ? (val & 0xfff32000) :
        msr == 0x80b ? val != 0 : val >> 8 != 0) {
        raise_exception_err_ra(env, EXCP0D_GPF, 0, ra);
    }
    x86_stq_phys(env_cpu(env), VMCS(VIRTUAL_APIC_ADDR) + ((msr & 0xff) << 4),
                 val);
    if (msr == 0x808) {
        vmx_tpr_virtualize(env, ra);
    } else if (msr == 0x80b) {
        vmx_eoi_virtualize(env, ra);
    } else if (msr == 0x830) {
        if (val & 0xc9f00) {
            vmx_trap_exit(env, VMX_EXIT_APIC_WRITE, VMX_VAPIC_VICR_LO, ra);
        }
        vmx_ipi_virtualize(env, val & 0xff, val >> 32, ra);
    } else if (val & 0xf0) {
        vmx_self_ipi_virtualize(env, val);
    } else {
        vmx_trap_exit(env, VMX_EXIT_APIC_WRITE, 0x3f0, ra);
    }
    return true;
}

/* CLTS exits where the masks own CR0.TS and the shadow has it set. */
bool x86_vmx_clts(CPUX86State *env, uintptr_t ra)
{
    uint64_t mask = VMCS(CR0_MASK);

    if (!(mask & CR0_TS_MASK)) {
        return true;
    }
    if (VMCS(CR0_SHADOW) & CR0_TS_MASK) {
        x86_vmx_exit(env, VMX_EXIT_CR_ACCESS, 2 << 4, ra);
    }
    return false;
}

/*
 * LMSW exits where an owned bit of MP, EM, and TS would change from its
 * shadow, or PE be set over a shadow PE of 0; otherwise it writes the bits
 * the masks leave the guest.
 */
uint32_t x86_vmx_lmsw(CPUX86State *env, uint32_t src, bool mem,
                      uintptr_t ra)
{
    uint64_t mask = VMCS(CR0_MASK) & 0xf;
    uint64_t shadow = VMCS(CR0_SHADOW);
    uint32_t cr0 = (env->cr[0] & ~0xe) | (src & 0xf);

    if (((src ^ shadow) & mask & 0xe) ||
        ((mask & CR0_PE_MASK) && !(shadow & CR0_PE_MASK) &&
         (src & CR0_PE_MASK))) {
        x86_vmx_exit(env, VMX_EXIT_CR_ACCESS,
                     3 << 4 | (mem ? 1 << 6 : 0) | (uint64_t)src << 16, ra);
    }
    return (cr0 & ~mask) | (env->cr[0] & mask);
}

/*
 * PAUSE-loop exiting at CPL 0 (Intel SDM 325462-093 Vol. 3C, 28.1.3): a
 * PAUSE more than PLE_Gap TSC ticks after the last one starts a loop, as
 * the first after the VM entry does, and one more than PLE_Window ticks
 * into a loop exits.
 */
static bool vmx_pause_loop(CPUX86State *env)
{
    uint64_t now = cpu_get_tsc(env);

    if (!env->vmx.ple_loop || now - env->vmx.ple_last > VMCS(PLE_GAP)) {
        env->vmx.ple_loop = true;
        env->vmx.ple_first = now;
    }
    env->vmx.ple_last = now;
    return now - env->vmx.ple_first > VMCS(PLE_WINDOW);
}

/*
 * What QEMU's SVM intercept checks ask for, in VMX terms (Intel SDM
 * 325462-093 Vol. 3C, 28.1 and 28.2): param is the MSR access's direction,
 * INVLPG's address, a CR or DR access's GPR, or an exception's error code.
 */
void x86_vmx_check_intercept(CPUX86State *env, uint32_t type,
                             uint64_t param, uintptr_t ra)
{
    uint32_t proc = VMCS(PROC_CONTROLS);
    uint32_t proc2 = vmx_proc2(env);
    uint64_t gpr = param & 0x1f;

    switch (type) {
    case SVM_EXIT_CPUID:
        x86_vmx_exit(env, VMX_EXIT_CPUID, 0, ra);
    case SVM_EXIT_INVD:
        x86_vmx_exit(env, VMX_EXIT_INVD, 0, ra);
    case SVM_EXIT_XSETBV:
        x86_vmx_exit(env, VMX_EXIT_XSETBV, 0, ra);
    case SVM_EXIT_HLT:
        if (proc & VMX_CPU_BASED_HLT_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_HLT, 0, ra);
        }
        break;
    case SVM_EXIT_INVLPG:
        if (proc & VMX_CPU_BASED_INVLPG_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_INVLPG, param, ra);
        }
        break;
    case SVM_EXIT_RDPMC:
        if (proc & VMX_CPU_BASED_RDPMC_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_RDPMC, 0, ra);
        }
        break;
    case SVM_EXIT_RDTSC:
        if (proc & VMX_CPU_BASED_RDTSC_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_RDTSC, 0, ra);
        }
        break;
    case SVM_EXIT_RDTSCP:
        if (proc & VMX_CPU_BASED_RDTSC_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_RDTSCP, 0, ra);
        }
        break;
    case SVM_EXIT_MONITOR:
        if (proc & VMX_CPU_BASED_MONITOR_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_MONITOR, 0, ra);
        }
        break;
    case SVM_EXIT_MWAIT:
        /*
         * The qualification tells whether address-range monitoring was
         * armed (Intel SDM 325462-093 Vol. 3C, 30.2.1).
         */
        if (proc & VMX_CPU_BASED_MWAIT_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_MWAIT, env->monitor_armed, ra);
        }
        break;
    case SVM_EXIT_PAUSE:
        if ((proc & VMX_CPU_BASED_PAUSE_EXITING) ||
            ((proc2 & VMX_SECONDARY_EXEC_PAUSE_LOOP_EXITING) &&
             !(env->hflags & HF_CPL_MASK) && vmx_pause_loop(env))) {
            x86_vmx_exit(env, VMX_EXIT_PAUSE, 0, ra);
        }
        break;
    case SVM_EXIT_WBINVD:
        if (proc2 & VMX_SECONDARY_EXEC_WBINVD_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_WBINVD, 0, ra);
        }
        break;
    case SVM_EXIT_READ_CR0 + 3:
        if (proc & VMX_CPU_BASED_CR3_STORE_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_CR_ACCESS, 3 | 1 << 4 | gpr << 8, ra);
        }
        break;
    case SVM_EXIT_READ_CR0 + 8:
        if (proc & VMX_CPU_BASED_CR8_STORE_EXITING) {
            x86_vmx_exit(env, VMX_EXIT_CR_ACCESS, 8 | 1 << 4 | gpr << 8, ra);
        }
        break;
    case SVM_EXIT_READ_DR0 ... SVM_EXIT_READ_DR0 + 7:
    case SVM_EXIT_WRITE_DR0 ... SVM_EXIT_WRITE_DR0 + 7:
        if (proc & VMX_CPU_BASED_MOV_DR_EXITING) {
            bool read = type < SVM_EXIT_WRITE_DR0;
            int dr = type - (read ? SVM_EXIT_READ_DR0 : SVM_EXIT_WRITE_DR0);

            x86_vmx_exit(env, VMX_EXIT_DR_ACCESS,
                         dr | (read ? 1 << 4 : 0) | gpr << 8, ra);
        }
        break;
    case SVM_EXIT_MSR:
        if (vmx_msr_exits(env, env->regs[R_ECX], param)) {
            x86_vmx_exit(env, param ? VMX_EXIT_WRMSR : VMX_EXIT_RDMSR, 0, ra);
        }
        break;
    case SVM_EXIT_EXCP_BASE ... SVM_EXIT_EXCP_BASE + 31:
        vmx_exception_exit(env, type - SVM_EXIT_EXCP_BASE, param, ra);
        break;
    case SVM_EXIT_INIT:
        cpu_reset_interrupt(env_cpu(env), CPU_INTERRUPT_INIT);
        env->vmx.exit_hlt = env->vmx.hlt_wake;
        env->vmx.hlt_wake = false;
        x86_vmx_exit(env, VMX_EXIT_INIT, 0, ra);
    case SVM_EXIT_SHUTDOWN:
        x86_vmx_exit(env, VMX_EXIT_TRIPLE_FAULT, 0, ra);
    default:
        break;
    }
}

/*
 * The VMX instructions exit unconditionally in non-root operation, but
 * VMREAD and VMWRITE where "VMCS shadowing" lets them access the shadow
 * VMCS: for a field encoding, in the register that bits 31:28 of the
 * instruction information name, with bits 63:15 clear and its bit in the
 * VMREAD or VMWRITE bitmap clear (Intel SDM 325462-093 Vol. 3C, 28.1.3).
 * The instruction information and displacement come from the translator.
 */
static bool vmx_shadowed(CPUX86State *env, uint32_t reason, uint64_t eii)
{
    uint64_t field = env->regs[(eii >> 40) & 0x1f];
    uint64_t bitmap;

    if (!(env->hflags & HF_CS64_MASK)) {
        field = (uint32_t)field;
    }
    if ((reason != VMX_EXIT_VMREAD && reason != VMX_EXIT_VMWRITE) ||
        !(vmx_proc2(env) & VMX_SECONDARY_EXEC_SHADOW_VMCS) || field >> 15) {
        return false;
    }
    bitmap = reason == VMX_EXIT_VMREAD ? VMCS(VMREAD_BITMAP) :
                                         VMCS(VMWRITE_BITMAP);
    return !(x86_ldub_phys(env_cpu(env), bitmap + (field >> 3)) &
             1 << (field & 7));
}

void HELPER(vmx_insn_exit)(CPUX86State *env, uint32_t reason,
                           uint32_t insn_info, uint64_t eii,
                           target_ulong disp)
{
    if (env->vmx.nonroot && !vmx_shadowed(env, reason, eii)) {
        vmx_set_insn_info(env, insn_info, eii);
        x86_vmx_exit(env, reason, disp, GETPC());
    }
}

/*
 * A task switch exits before it changes anything: the qualification has
 * the new TSS's selector and the source, 0 CALL, 1 IRET, 2 JMP, or 3 a
 * task gate in the IDT (Intel SDM 325462-093 Vol. 3C, Table 30-2).
 */
void x86_vmx_task_switch(CPUX86State *env, int selector, int source,
                         uintptr_t ra)
{
    x86_vmx_exit(env, VMX_EXIT_TASK_SWITCH,
                 (selector & 0xffff) | (uint64_t)source << 30, ra);
}

/*
 * Event delivery in non-root operation: what IDT-vectoring information an
 * exit during it reports (Intel SDM 325462-093 Vol. 3C, 30.2.4).
 */
void x86_vmx_event_start(CPUX86State *env, int intno, int is_int,
                         int error_code, int is_hw, bool has_error_code)
{
    uint32_t type;

    if (is_hw) {
        type = intno == EXCP02_NMI ? VMX_INTR_TYPE_NMI
                                   : VMX_INTR_TYPE_EXT_INTR;
    } else if (env->vmx.soft_exception) {
        type = env->vmx.soft_exception;
    } else if (is_int) {
        type = VMX_INTR_TYPE_SW_INTR;
    } else {
        type = VMX_INTR_TYPE_HW_EXCEPTION;
    }
    env->vmx.soft_exception = 0;
    env->vmx.int1_delivery = type == VMX_INTR_TYPE_PRIV_SW_EXCEPTION &&
                             !is_int;
    env->vmx.idt_vectoring_info = intno | type << VMX_INTR_TYPE_SHIFT |
                                  VMX_INTR_VALID;
    env->vmx.idt_vectoring_error = 0;
    env->vmx.fred_event_data = 0;
    /* An exception nested on FRED event delivery, but #DF (30.2.4). */
    if (env->fred_nested && type == VMX_INTR_TYPE_HW_EXCEPTION &&
        intno != EXCP08_DBLE) {
        env->vmx.idt_vectoring_info |= VMX_INTR_NESTED;
    }
    if (type == VMX_INTR_TYPE_HW_EXCEPTION && has_error_code) {
        env->vmx.idt_vectoring_info |= VMX_INTR_ERROR_VALID;
        env->vmx.idt_vectoring_error = error_code;
    }
}

/*
 * Under the monitor trap flag, an MTF VM exit comes once an event is
 * delivered, before its handler's first instruction (Intel SDM 325462-093
 * Vol. 3C, 28.5.2).
 */
void x86_vmx_event_end(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);

    env->vmx.idt_vectoring_info = 0;
    env->vmx.int1_delivery = false;
    if (env->vmx.mtf) {
        env->vmx.mtf_pending = true;
        cpu_set_interrupt(cs, CPU_INTERRUPT_VMX);
        qatomic_set(&cs->neg.icount_decr.u16.high, -1);
    }
}

/*
 * The MTF VM exit after an instruction, ahead of the debug traps it
 * raised, which stay pending: those of single-stepping, I/O breakpoints,
 * and bus locks, in traps, and of data breakpoints, with the enabled-
 * breakpoint bit where DR7 enables one of them or for a bus lock (Intel
 * SDM 325462-093 Vol. 3C, 28.5.2, 30.3.4, and Table 27-4).
 */
G_NORETURN void x86_vmx_mtf_step(CPUX86State *env, uint32_t traps)
{
    bool enabled;
    uint32_t pending = traps | hw_data_breakpoint_hits(env, &enabled);

    if (enabled || (traps & (0xf | DR6_BLD))) {
        pending |= VMX_PENDING_DBG_ENABLED_BP;
    }
    env->vmx.mtf_pending = false;
    env->vmx.exit_pending_dbg = pending;
    x86_vmx_exit(env, VMX_EXIT_MONITOR_TRAP_FLAG, 0, 0);
}

/*
 * The trap-like VM exit of a bus lock under "VMM bus-lock detection",
 * after the instruction, ahead of SMIs, INITs, and the debug traps it
 * raised, which stay pending as for MTF VM exits (Intel SDM 325462-093
 * Vol. 3C, 28.2 and 30.3.4).
 */
G_NORETURN void x86_vmx_bus_lock_exit(CPUX86State *env, uint32_t traps)
{
    bool enabled;
    uint32_t pending = traps | hw_data_breakpoint_hits(env, &enabled);

    if (enabled || (traps & (0xf | DR6_BLD))) {
        pending |= VMX_PENDING_DBG_ENABLED_BP;
    }
    env->vmx.bus_lock_pending = false;
    env->vmx.exit_pending_dbg = pending;
    x86_vmx_exit(env, VMX_EXIT_BUS_LOCK | VMX_EXIT_AFTER_BUS_LOCK, 0, 0);
}

/*
 * The PDPTEs of a guest with PAE paging under EPT, which an exit saves
 * (Intel SDM 325462-093 Vol. 3C, 30.3.4): the PDPTE registers, else the
 * guest's own, at CR3 through EPT.
 */
static void vmx_save_pdptes(CPUX86State *env)
{
    for (int i = 0; i < 4; i++) {
        uint64_t pdpte = 0;
        hwaddr hpa;
        int prot, size;

        if (env->pdptrs_valid) {
            pdpte = env->pdptrs[i];
        } else if (x86_vmx_ept_translate(env, (env->cr[3] & ~0x1fULL) + 8 * i,
                                         MMU_DATA_LOAD, false, false, &hpa,
                                         &prot, &size, NULL)) {
            pdpte = x86_ldq_phys(env_cpu(env), hpa);
        }
        x86_vmcs_write(env, VMCS_GUEST_PDPTE(i), pdpte);
    }
}

/*
 * The VMX-preemption timer counts down by one each time bit
 * VMX_MISC_TIMER_RATE of the TSC changes, from the value VM entry loaded
 * (Intel SDM 325462-093 Vol. 3C, 28.5.1 and 29.7.4).
 */
static uint64_t vmx_timer_tsc(CPUX86State *env)
{
    return (cpu_get_tsc(env) + env->tsc_written_delta) >> VMX_MISC_TIMER_RATE;
}

static uint32_t vmx_timer_left(CPUX86State *env)
{
    uint64_t gone = vmx_timer_tsc(env) - env->vmx.timer_start;

    return gone >= env->vmx.timer_value ? 0 : env->vmx.timer_value - gone;
}

static bool vmx_timer_expired(const CPUX86State *env)
{
    return env->vmx.timer_on && !vmx_timer_left((CPUX86State *)env);
}

/*
 * The guest timer of APIC-timer virtualization (Intel SDM 325462-093 Vol.
 * 3C, 28.5.10): a guest-timer event is pending while the guest deadline is
 * not 0 and the TSC has reached it.
 */
static uint64_t vmx_host_tsc(CPUX86State *env)
{
    return cpu_get_tsc(env) + env->tsc_written_delta;
}

static bool vmx_guest_timer_due(CPUX86State *env)
{
    return env->vmx.guest_deadline &&
           vmx_host_tsc(env) >= env->vmx.guest_deadline;
}

static void vmx_guest_timer_arm(CPUX86State *env)
{
    timer_mod(env_archcpu(env)->vmx_guest_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              cpu_tsc_ticks_ns(env, env->vmx.guest_deadline -
                                    vmx_host_tsc(env)));
}

/* An expiry has the processor look at it; early calls arm again. */
static void vmx_guest_timer_cb(void *opaque)
{
    X86CPU *cpu = opaque;
    CPUX86State *env = &cpu->env;

    if (!env->vmx.guest_deadline) {
        return;
    }
    if (!vmx_guest_timer_due(env)) {
        vmx_guest_timer_arm(env);
        return;
    }
    cpu_interrupt(CPU(cpu), CPU_INTERRUPT_VMX);
}

/*
 * An update of the guest deadline (Intel SDM 325462-093 Vol. 3C,
 * 28.5.10.1): 0 disarms the timer, one the TSC has reached has an event
 * pending at the next instruction boundary, a later one arms the timer.
 */
static void vmx_guest_deadline_set(CPUX86State *env, uint64_t deadline)
{
    CPUState *cs = env_cpu(env);

    env->vmx.guest_deadline = deadline;
    if (!deadline) {
        timer_del(env_archcpu(env)->vmx_guest_timer);
    } else if (vmx_guest_timer_due(env)) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VMX);
        qatomic_set(&cs->neg.icount_decr.u16.high, -1);
    } else {
        vmx_guest_timer_arm(env);
    }
}

/*
 * A guest-timer event, and a virtualized write of IA32_TSC_DEADLINE whose
 * deadline has passed (Intel SDM 325462-093 Vol. 3C, 28.5.10.2): the
 * virtual timer vector's bit set in VIRR and RVI raised to it, pending
 * virtual interrupts evaluated, and the guest deadline and its shadow
 * cleared.
 */
static void vmx_guest_timer_event(CPUX86State *env)
{
    int vector = VMCS(VIRTUAL_TIMER_VECTOR) & 0xff;

    vmx_vapic_set_bit(env, VMX_VAPIC_VIRR, vector, true);
    vmx_set_rvi(env, MAX(VMCS(GUEST_INTR_STATUS) & 0xff, vector));
    vmx_vintr_evaluate(env);
    vmx_guest_deadline_set(env, 0);
    VMCS_SET(GUEST_DEADLINE_SHADOW, 0);
}

/*
 * Software read the TSC: past the VMX-preemption timer's deadline, the
 * timer's VM exit comes before the next instruction (Intel SDM 325462-093
 * Vol. 3C, 28.5.1 and 28.2), not when its QEMU timer gets to run. The
 * instructions that read the TSC end their TB in guest mode.
 */
void x86_vmx_tsc_seen(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);

    if (env->vmx.nonroot &&
        (vmx_timer_expired(env) || vmx_guest_timer_due(env))) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VMX);
        qatomic_set(&cs->neg.icount_decr.u16.high, -1);
    }
}

static void vmx_timer_arm(CPUX86State *env)
{
    uint64_t ticks = (uint64_t)vmx_timer_left(env) << VMX_MISC_TIMER_RATE;

    timer_mod(env_archcpu(env)->vmx_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              cpu_tsc_ticks_ns(env, ticks));
}

/* An expiry has the processor look at it; early calls arm again. */
static void vmx_timer_cb(void *opaque)
{
    X86CPU *cpu = opaque;
    CPUX86State *env = &cpu->env;

    if (!env->vmx.timer_on) {
        return;
    }
    if (vmx_timer_left(env)) {
        vmx_timer_arm(env);
        return;
    }
    cpu_interrupt(CPU(cpu), CPU_INTERRUPT_VMX);
}

void x86_vmx_init(X86CPU *cpu)
{
    cpu->vmx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vmx_timer_cb, cpu);
    cpu->vmx_guest_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                        vmx_guest_timer_cb, cpu);
}

/*
 * The VMX-preemption timer and the guest timer run on QEMU timers, which a
 * migration does not carry: they start again from the state it loaded.
 */
void x86_vmx_post_load(X86CPU *cpu)
{
    CPUX86State *env = &cpu->env;

    if (env->vmx.timer_on) {
        if (vmx_timer_left(env)) {
            vmx_timer_arm(env);
        } else {
            cpu_set_interrupt(CPU(cpu), CPU_INTERRUPT_VMX);
        }
    }
    if (env->vmx.guest_deadline) {
        vmx_guest_deadline_set(env, env->vmx.guest_deadline);
    }
}

static void vmx_timer_start(CPUX86State *env)
{
    env->vmx.timer_on = true;
    env->vmx.timer_value = VMCS(PREEMPTION_TIMER);
    env->vmx.timer_start = vmx_timer_tsc(env);
    /* One that expires during VM entry exits before any instruction. */
    if (env->vmx.timer_value) {
        vmx_timer_arm(env);
    } else {
        cpu_set_interrupt(env_cpu(env), CPU_INTERRUPT_VMX);
    }
}

/* The guest state a VM exit saves (Intel SDM 325462-093 Vol. 3C, 30.3). */
static void vmx_save_guest(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t exit_ctl = VMCS(EXIT_CONTROLS);
    uint32_t intr = 0;
    X86GuestTLBTag *tlb;

    VMCS_SET(GUEST_CR0, env->cr[0]);
    VMCS_SET(GUEST_CR3, env->cr[3]);
    VMCS_SET(GUEST_CR4, env->cr[4]);
    if ((vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_EPT) &&
        (env->cr[0] & CR0_PG_MASK) && (env->cr[4] & CR4_PAE_MASK) &&
        !(env->efer & MSR_EFER_LMA)) {
        vmx_save_pdptes(env);
    }
    if (exit_ctl & VMX_VM_EXIT_SAVE_DEBUG_CONTROLS) {
        VMCS_SET(GUEST_DR7, env->dr[7]);
        VMCS_SET(GUEST_DEBUGCTL, env->debugctl);
    }
    VMCS_SET(GUEST_SYSENTER_CS, env->sysenter_cs);
    VMCS_SET(GUEST_SYSENTER_ESP, env->sysenter_esp);
    VMCS_SET(GUEST_SYSENTER_EIP, env->sysenter_eip);
    /*
     * The guest deadline, which the exit then clears (Intel SDM 325462-093
     * Vol. 3C, 30.3.2 and 30.3.4).
     */
    if (env->features[FEAT_VMX_TERTIARY_CTLS] &
        VMX_TERTIARY_EXEC_APIC_TIMER_VIRT) {
        VMCS_SET(GUEST_DEADLINE, env->vmx.guest_deadline);
    }
    if (exit_ctl & VMX_VM_EXIT_SAVE_IA32_PAT) {
        VMCS_SET(GUEST_PAT, env->pat);
    }
    if (exit_ctl & VMX_VM_EXIT_SAVE_IA32_EFER) {
        VMCS_SET(GUEST_EFER, env->efer);
    }
    if (exit_ctl & VMX_VM_EXIT_SAVE_IA32_PERF_GLOBAL_CTRL) {
        VMCS_SET(GUEST_PERF_GLOBAL_CTRL, env->msr_global_ctrl);
    }
    /*
     * Where the "load CET state" VM-entry control exists, every VM exit
     * saves IA32_S_CET, IA32_INTERRUPT_SSP_TABLE_ADDR, and SSP (Intel SDM
     * 325462-093 Vol. 3C, 30.3.1 and 30.3.3).
     */
    if (vmx_entry_features(env) & VMX_VM_ENTRY_LOAD_CET) {
        VMCS_SET(GUEST_S_CET, env->s_cet);
#ifdef TARGET_X86_64
        VMCS_SET(GUEST_ISST, env->int_ssp_table);
#endif
        VMCS_SET(GUEST_SSP, env->guest_ssp);
    }
    /*
     * Where their controls exist, every VM exit saves IA32_BNDCFGS and
     * IA32_PKRS (Intel SDM 325462-093 Vol. 3C, 30.3.3).
     */
    if ((vmx_entry_features(env) & VMX_VM_ENTRY_LOAD_BNDCFGS) ||
        (vmx_exit_features(env) & VMX_VM_EXIT_CLEAR_BNDCFGS)) {
        VMCS_SET(GUEST_BNDCFGS, env->msr_bndcfgs);
    }
    if (vmx_entry_features(env) & VMX_VM_ENTRY_LOAD_IA32_PKRS) {
        VMCS_SET(GUEST_PKRS, env->pkrs);
    }
    /*
     * And IA32_LBR_CTL where "load guest IA32_LBR_CTL" or "clear
     * IA32_LBR_CTL" exists (Intel SDM 325462-093 Vol. 3C, 30.3.1).
     */
    if ((vmx_entry_features(env) & VMX_VM_ENTRY_LOAD_IA32_LBR_CTL) ||
        (vmx_exit_features(env) & VMX_VM_EXIT_CLEAR_IA32_LBR_CTL)) {
        VMCS_SET(GUEST_LBR_CTL, env->msr_lbr_ctl);
    }
    /*
     * And IA32_SPEC_CTRL where "load IA32_SPEC_CTRL" exists (Intel SDM
     * 325462-093 Vol. 3C, 30.3.3).
     */
    if (vmx_entry_features(env) & VMX_VM_ENTRY_LOAD_IA32_SPEC_CTRL) {
        VMCS_SET(GUEST_SPEC_CTRL, env->spec_ctrl);
    }
    /*
     * With user interrupts, every VM exit saves UINV (Intel SDM 325462-093
     * Vol. 3C, 30.3.1).
     */
    if (env->features[FEAT_7_0_EDX] & CPUID_7_0_EDX_UINTR) {
        VMCS_SET(GUEST_UINV, x86_uintr_uinv(env));
    }
#ifdef TARGET_X86_64
    /* "Save FRED" (Intel SDM 325462-093 Vol. 3C, 30.3.3). */
    if (vmx_exit2(env) & VMX_VM_EXIT2_SAVE_FRED) {
        for (int i = 0; i < 8; i++) {
            x86_vmcs_write(env, VMCS_GUEST_FRED + 2 * i,
                           *vmx_fred_msr(env, i));
        }
    }
#endif
    for (int i = 0; i < 8; i++) {
        const SegmentCache *sc = i == R_LDTR ? &env->ldt :
                                 i == R_TR ? &env->tr : &env->segs[i];

        x86_vmcs_write(env, VMCS_GUEST_SEL(i), sc->selector);
        x86_vmcs_write(env, VMCS_GUEST_BASE(i), sc->base);
        x86_vmcs_write(env, VMCS_GUEST_LIMIT(i), sc->limit);
        x86_vmcs_write(env, VMCS_GUEST_AR(i), vmx_ar(sc));
    }
    VMCS_SET(GUEST_GDTR_BASE, env->gdt.base);
    VMCS_SET(GUEST_GDTR_LIMIT, env->gdt.limit);
    VMCS_SET(GUEST_IDTR_BASE, env->idt.base);
    VMCS_SET(GUEST_IDTR_LIMIT, env->idt.limit);
    VMCS_SET(GUEST_RIP, env->eip);
    VMCS_SET(GUEST_RSP, env->regs[R_ESP]);
    VMCS_SET(GUEST_RFLAGS, cpu_compute_eflags(env));
    if (env->hflags & HF_INHIBIT_IRQ_MASK) {
        intr |= env->shadow_movss ? VMX_BLOCKING_MOV_SS : VMX_BLOCKING_STI;
    }
    if (VMCS(PIN_CONTROLS) & VMX_PIN_BASED_VIRTUAL_NMIS ?
        env->vmx.vnmi_blocked : env->hflags2 & HF2_NMI_MASK) {
        intr |= VMX_BLOCKING_NMI;
    }
    VMCS_SET(GUEST_INTERRUPTIBILITY, intr);
    if (env->vmx.inactive) {
        VMCS_SET(GUEST_ACTIVITY, env->vmx.inactive);
    } else {
        VMCS_SET(GUEST_ACTIVITY, cs->halted || env->vmx.exit_hlt ?
                                 VMX_ACTIVITY_HLT : VMX_ACTIVITY_ACTIVE);
    }
    env->vmx.exit_hlt = false;
    if (env->vmx.timer_on &&
        (exit_ctl & VMX_VM_EXIT_SAVE_VMX_PREEMPTION_TIMER)) {
        VMCS_SET(PREEMPTION_TIMER, vmx_timer_left(env));
    }
    VMCS_SET(GUEST_PENDING_DBG, env->vmx.exit_pending_dbg);
    env->vmx.exit_pending_dbg = 0;
    env->vmx.db_held = 0;
    tlb = x86_guest_tlb_current(env);
    tlb->cr0 = env->cr[0];
    tlb->cr3 = env->cr[3];
    tlb->cr4 = env->cr[4];
    tlb->efer = env->efer;
    /* IA32_VMX_MISC bit 5: exits store EFER.LMA as "IA-32e mode guest". */
    VMCS_SET(ENTRY_CONTROLS, (VMCS(ENTRY_CONTROLS) & ~VMX_VM_ENTRY_IA32E_MODE) |
                             (env->efer & MSR_EFER_LMA ?
                              VMX_VM_ENTRY_IA32E_MODE : 0));
}

/*
 * A VMX abort: the indicator in the VMCS region, then shutdown
 * (Intel SDM 325462-093 Vol. 3C, 30.7).
 */
static G_NORETURN void vmx_abort(CPUX86State *env, uint32_t indicator)
{
    CPUState *cs = env_cpu(env);

    x86_stl_phys(cs, env->vmx.vmcs_ptr + 4, indicator);
    qemu_log_mask(LOG_GUEST_ERROR, "VMX abort %u\n", indicator);
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    /* Else the main loop delivers the VM exit, still pending, again. */
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/*
 * The MSR areas of VM entries and exits (Intel SDM 325462-093 Vol. 3C,
 * 27.7.2, 27.8.2, 29.4, 30.4, 30.6): 16-byte entries of an MSR index,
 * reserved bits, and the value. Loading stops at the first entry the
 * processor refuses, whose number from 1 is returned, 0 for none.
 */
static uint32_t vmx_msr_area_load(CPUX86State *env, uint64_t addr,
                                  uint32_t count)
{
    CPUState *cs = env_cpu(env);

    for (uint32_t i = 0; i < count; i++) {
        uint32_t msr = x86_ldl_phys(cs, addr + 16 * i);
        uint32_t reserved = x86_ldl_phys(cs, addr + 16 * i + 4);
        uint64_t val = x86_ldq_phys(cs, addr + 16 * i + 8);

        if (reserved || msr == MSR_FSBASE || msr == MSR_GSBASE ||
            msr == MSR_IA32_UCODE_REV || (msr >> 8) == 8 ||
            !x86_cpu_wrmsr(env, msr, val)) {
            return i + 1;
        }
    }
    return 0;
}

static bool vmx_msr_area_store(CPUX86State *env, uint64_t addr,
                               uint32_t count)
{
    CPUState *cs = env_cpu(env);

    for (uint32_t i = 0; i < count; i++) {
        uint32_t msr = x86_ldl_phys(cs, addr + 16 * i);
        uint64_t val;

        /*
         * IA32_SMBASE reads only in SMM, where no exit ends
         * (Intel SDM 325462-093 Vol. 3C, 30.4).
         */
        if (x86_ldl_phys(cs, addr + 16 * i + 4) || (msr >> 8) == 8 ||
            msr == MSR_IA32_SMBASE) {
            return false;
        }
        /* The TSC offset applies to the guest's reads, not the store. */
        if (msr == MSR_IA32_TSC) {
            val = cpu_get_tsc(env) + env->tsc_written_delta;
        } else if (!x86_cpu_rdmsr(env, msr, &val)) {
            return false;
        }
        x86_stq_phys(cs, addr + 16 * i + 8, val);
    }
    return true;
}

/*
 * The host state a VM exit loads (Intel SDM 325462-093 Vol. 3C, 30.5),
 * also after a VM-entry failure.
 */
static void vmx_load_host(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t exit_ctl = VMCS(EXIT_CONTROLS);
    bool host64 = exit_ctl & VMX_VM_EXIT_HOST_ADDR_SPACE_SIZE;
    const uint64_t cr0_kept = CR0_ET_MASK | CR0_CD_MASK | CR0_NW_MASK |
                              ~0xffffffffULL | 0x1ff80000 | 0x20000 | 0xffc0;
    uint64_t cr0 = (VMCS(HOST_CR0) & ~cr0_kept) | (env->cr[0] & cr0_kept);
    uint64_t cr4 = VMCS(HOST_CR4) | vmx_cr_fixed0(4);
    uint64_t efer;

    /* MOV SS's held #DB stays with the side the switch leaves. */
    env->db_movss = 0;
    uint32_t data = DESC_P_MASK | DESC_S_MASK | DESC_W_MASK | DESC_A_MASK |
                    DESC_B_MASK | DESC_G_MASK;

    cr0 |= vmx_cr_fixed0(0);
    if (host64) {
        cr4 |= CR4_PAE_MASK;
    } else {
        cr4 &= ~(CR4_PCIDE_MASK | CR4_FRED_MASK);
    }
    if (exit_ctl & VMX_VM_EXIT_LOAD_IA32_EFER) {
        efer = VMCS(HOST_EFER);
    } else {
        efer = env->efer & ~(MSR_EFER_LMA | MSR_EFER_LME);
        if (host64) {
            efer |= MSR_EFER_LMA | MSR_EFER_LME;
        }
    }

    env->hflags &= ~(HF_GUEST_MASK | HF_TLB_SET_MASK | HF_INHIBIT_IRQ_MASK);
    env->vmx.nonroot = false;
    env->vmx.mtf = false;
    env->vmx.mtf_pending = false;
    env->vmx.bus_lock = false;
    env->vmx.apic_access = ~0ULL;
    env->vmx.tpr_exit_pending = false;
    env->vmx.vintr_pending = false;
    env->vmx.inactive = 0;
    env->vmx.timer_on = false;
    timer_del(env_archcpu(env)->vmx_timer);
    vmx_guest_deadline_set(env, 0);
    env->monitor_armed = false;
    env->umonitor_armed = false;
    cpu_reset_interrupt(cs, CPU_INTERRUPT_VMX);
    cs->halted = 0;

    env->svm_loading_crs = true;
    cpu_x86_update_cr0(env, cr0);
    cpu_x86_update_cr4(env, cr4);
    cpu_x86_update_cr3(env, VMCS(HOST_CR3));
    env->svm_loading_crs = false;
    cpu_load_efer(env, efer);
    /*
     * A host with PAE paging gets the PDPTE registers from the PDPTEs at its
     * CR3, which reserved bits make a VMX abort (Intel SDM 325462-093 Vol. 3C,
     * 30.5.4).
     */
    if (x86_pae_paging(cr0, cr4, efer) && !x86_load_pdptes(env)) {
        vmx_abort(env, 2);
    }
    /*
     * A data breakpoint's #DB still to come is the guest's, which the exit
     * saved or dropped; its watchpoint goes with the guest's DR7.
     */
    if (cs->watchpoint_hit && (cs->watchpoint_hit->flags & BP_CPU)) {
        cs->watchpoint_hit = NULL;
        cpu_reset_interrupt(cs, CPU_INTERRUPT_DEBUG);
    }
    cpu_x86_update_dr7(env, 0x400);
    env->debugctl = 0;
    env->sysenter_cs = (uint32_t)VMCS(HOST_SYSENTER_CS);
    env->sysenter_esp = VMCS(HOST_SYSENTER_ESP);
    env->sysenter_eip = VMCS(HOST_SYSENTER_EIP);
    if (exit_ctl & VMX_VM_EXIT_LOAD_IA32_PAT) {
        env->pat = VMCS(HOST_PAT);
    }
    if (exit_ctl & VMX_VM_EXIT_LOAD_IA32_PERF_GLOBAL_CTRL) {
        x86_pmu_set_global_ctrl(env, VMCS(HOST_PERF_GLOBAL_CTRL));
    }
    if (exit_ctl & VMX_VM_EXIT_LOAD_CET) {
        env->s_cet = VMCS(HOST_S_CET);
#ifdef TARGET_X86_64
        env->int_ssp_table = VMCS(HOST_ISST);
#endif
        env->guest_ssp = VMCS(HOST_SSP);
    }
    /*
     * "Clear IA32_BNDCFGS" and "load PKRS" (Intel SDM 325462-093 Vol. 3C,
     * 30.5.1).
     */
    if (exit_ctl & VMX_VM_EXIT_CLEAR_BNDCFGS) {
        env->msr_bndcfgs = 0;
        cpu_sync_bndcs_hflags(env);
    }
    if (exit_ctl & VMX_VM_EXIT_LOAD_IA32_PKRS) {
        env->pkrs = (uint32_t)VMCS(HOST_PKRS);
    }
    /*
     * "Clear IA32_LBR_CTL", after the save (Intel SDM 325462-093 Vol. 3B,
     * Table 21-4; Vol. 3C, 27.7.1).
     */
    if (exit_ctl & VMX_VM_EXIT_CLEAR_IA32_LBR_CTL) {
        env->msr_lbr_ctl = 0;
    }
    /* "Clear UINV" (Intel SDM 325462-093 Vol. 3C, 30.5.1). */
    if (exit_ctl & VMX_VM_EXIT_CLEAR_UINV) {
        x86_uintr_set_uinv(env, 0);
    }
#ifdef TARGET_X86_64
    /* "Load FRED" (Intel SDM 325462-093 Vol. 3C, 30.5.1). */
    if (vmx_exit2(env) & VMX_VM_EXIT2_LOAD_FRED) {
        vmx_fred_load(env, VMCS_HOST_FRED);
    }
#endif
    /* "Load IA32_SPEC_CTRL" (Intel SDM 325462-093 Vol. 3C, 30.5.1). */
    if (vmx_exit2(env) & VMX_VM_EXIT2_LOAD_IA32_SPEC_CTRL) {
        env->spec_ctrl = VMCS(HOST_SPEC_CTRL);
    }

    cpu_x86_load_seg_cache(env, R_CS, VMCS(HOST_SEL(R_CS)), 0, 0xffffffff,
                           DESC_P_MASK | DESC_S_MASK | DESC_CS_MASK |
                           DESC_R_MASK | DESC_A_MASK | DESC_G_MASK |
                           (host64 ? DESC_L_MASK : DESC_B_MASK));
    for (int i = R_ES; i <= R_GS; i++) {
        uint32_t sel = x86_vmcs_read(env, VMCS_HOST_SEL(i));
        target_ulong base = 0;

        if (i == R_CS) {
            continue;
        }
        if (i == R_FS) {
            base = VMCS(HOST_FS_BASE);
        } else if (i == R_GS) {
            base = VMCS(HOST_GS_BASE);
        }
        cpu_x86_load_seg_cache(env, i, sel, base, sel ? 0xffffffff : 0,
                               sel || i == R_SS ? data : 0);
    }
    cpu_x86_load_seg_cache(env, R_TR, VMCS(HOST_TR_SEL), VMCS(HOST_TR_BASE),
                           0x67, DESC_P_MASK | 11 << DESC_TYPE_SHIFT);
    cpu_x86_load_seg_cache(env, R_LDTR, 0, 0, 0, 0);
    env->gdt.base = VMCS(HOST_GDTR_BASE);
    env->gdt.limit = 0xffff;
    env->idt.base = VMCS(HOST_IDTR_BASE);
    env->idt.limit = 0xffff;

    env->eip = VMCS(HOST_RIP);
    env->regs[R_ESP] = VMCS(HOST_RSP);
    env->eflags = 0;
    cpu_load_eflags(env, 2, ~(CC_O | CC_S | CC_Z | CC_A | CC_P | CC_C |
                              DF_MASK));
    env->cc_op = CC_OP_EFLAGS;
    if (env->vmx.exit_nmi) {
        env->hflags2 |= HF2_NMI_MASK;
        env->vmx.exit_nmi = false;
    }
    env->hflags2 &= ~HF2_NPT_MASK;
    /*
     * Without VPIDs, exits drop the translations of VPID 0
     * (Intel SDM 325462-093 Vol. 3C, 30.5.5).
     */
    if (!(vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_VPID)) {
        tlb_flush(cs);
    }
}

/* The rest of a VM exit, from the main loop. */
void x86_vmx_do_vmexit(CPUX86State *env)
{
    /*
     * An exit in the delivery of the guest's INT1 saves RIP at the
     * instruction (Intel SDM 325462-093 Vol. 3C, 30.3.3), as one in the
     * delivery of INT n does.
     */
    if (env->vmx.int1_delivery &&
        (env->vmx.idt_vectoring_info & VMX_INTR_VALID)) {
        env->eip -= env->svm_insn_len;
    }
    env->vmx.int1_delivery = false;
    VMCS_SET(IDT_VECTORING_INFO, env->vmx.idt_vectoring_info);
    VMCS_SET(IDT_VECTORING_ERROR, env->vmx.idt_vectoring_error);
    VMCS_SET(ORIGINAL_EVENT_DATA, env->vmx.fred_event_data);
    env->vmx.idt_vectoring_info = 0;
    VMCS_SET(ENTRY_INTR_INFO, VMCS(ENTRY_INTR_INFO) & ~VMX_INTR_VALID);
    vmx_save_guest(env);
    if (!vmx_msr_area_store(env, VMCS(EXIT_MSR_STORE_ADDR),
                            VMCS(EXIT_MSR_STORE_COUNT))) {
        vmx_abort(env, 1);
    }
    vmx_load_host(env);
    if (vmx_msr_area_load(env, VMCS(EXIT_MSR_LOAD_ADDR),
                          VMCS(EXIT_MSR_LOAD_COUNT))) {
        vmx_abort(env, 4);
    }
}

static bool vmx_eptp_valid(CPUX86State *env, uint64_t eptp);

/* The VMX control MSRs' settings a VM entry checks the controls against. */
static bool vmx_ctl_valid(CPUX86State *env, uint32_t index,
                          uint32_t true_index, uint32_t val)
{
    uint64_t msr;

    if (!(env->features[FEAT_VMX_BASIC] & MSR_VMX_BASIC_TRUE_CTLS) ||
        !true_index) {
        true_index = index;
    }
    if (!x86_vmx_read_msr(env, true_index, &msr)) {
        return !val;
    }
    return (val & (uint32_t)msr) == (uint32_t)msr && !(val & ~(msr >> 32));
}

static bool vmx_addr_valid(CPUX86State *env, uint64_t addr, uint64_t align)
{
    return !(addr & (align - 1)) && !(addr >> env_archcpu(env)->phys_bits);
}

/*
 * An MSR area, which with a nonzero count must be aligned and have its
 * first and last bytes within the address width (Intel SDM 325462-093 Vol.
 * 3C, 29.2.1.2 and 29.2.1.3). Past 512 times bits 27:25 of IA32_VMX_MISC
 * plus 1 entries the SDM leaves the outcome undefined (Intel SDM
 * 325462-093 Vol. 3D, A.6); the check refuses them, as Linux 7.3's KVM
 * does (nested_vmx_check_msr_switch()).
 */
static bool vmx_msr_area_valid(CPUX86State *env, uint64_t addr,
                               uint32_t count)
{
    uint32_t max = 512 * (((env->features[FEAT_VMX_MISC] &
                            MSR_VMX_MISC_MAX_MSR_LIST_SIZE_MASK) >> 25) + 1);

    return !count || (count <= max && vmx_addr_valid(env, addr, 16) &&
                      vmx_addr_valid(env, addr + 16ULL * count - 1, 1));
}

/*
 * The injected event's checks (Intel SDM 325462-093 Vol. 3C, 29.2.1.3):
 * a defined type, an NMI with vector 2, an exception with a vector below
 * 32, other events only as pending MTF VM exits, of vector 0, an error
 * code where the event has one, and an instruction length for software
 * events.
 */
static bool vmx_injection_valid(CPUX86State *env)
{
    uint32_t info = VMCS(ENTRY_INTR_INFO);
    uint32_t vector = info & VMX_INTR_VECTOR_MASK;
    uint32_t type = (info & VMX_INTR_TYPE_MASK) >> VMX_INTR_TYPE_SHIFT;
    bool real = (vmx_proc2(env) & VMX_SECONDARY_EXEC_UNRESTRICTED_GUEST) &&
                !(VMCS(GUEST_CR0) & CR0_PE_MASK);
    bool error = info & VMX_INTR_ERROR_VALID;
    uint32_t len = VMCS(ENTRY_INSN_LEN);

    bool fred_call = type == VMX_INTR_TYPE_OTHER && vector &&
                     (VMCS(GUEST_CR4) & CR4_FRED_MASK);

    if (!(info & VMX_INTR_VALID)) {
        return true;
    }
    /*
     * Type 7 is a pending MTF VM exit of vector 0, or for a guest with
     * FRED transitions SYSCALL or SYSENTER of vector 1 or 2; the nested-
     * exception bit marks hardware exceptions only, with IA32_VMX_BASIC[58].
     */
    if (type == 1 || (info & 0x7fffd000) ||
        (type == VMX_INTR_TYPE_NMI && vector != EXCP02_NMI) ||
        (type == VMX_INTR_TYPE_HW_EXCEPTION && vector > 31) ||
        (type == VMX_INTR_TYPE_OTHER && !fred_call &&
         (vector || !(env->features[FEAT_VMX_PROCBASED_CTLS] &
                      VMX_CPU_BASED_MONITOR_TRAP_FLAG))) ||
        (fred_call && vector > 2) ||
        ((info & VMX_INTR_NESTED) &&
         (type != VMX_INTR_TYPE_HW_EXCEPTION ||
          !(env->features[FEAT_VMX_BASIC] &
            MSR_VMX_BASIC_NESTED_EXCEPTION)))) {
        return false;
    }
    if (error && (real || type != VMX_INTR_TYPE_HW_EXCEPTION)) {
        return false;
    }
    /*
     * Without IA32_VMX_BASIC[56], exactly #DF, #TS, #NP, #SS, #GP, #PF, and
     * #AC come with error codes: not #CP, nor AMD's #VC and #SX, whose
     * vectors Intel reserves (Intel SDM 325462-093 Vol. 3C, 29.2.1.3).
     */
    if (!(env->features[FEAT_VMX_BASIC] & MSR_VMX_BASIC_ANY_ERRCODE) &&
        error != (!real && type == VMX_INTR_TYPE_HW_EXCEPTION &&
                  vector != EXCP15_CP && vector != EXCP1D_VC &&
                  vector != EXCP1E_SX &&
                  exception_has_error_code(vector))) {
        return false;
    }
    if (error && (VMCS(ENTRY_EXCEPTION_ERROR) >> 16)) {
        return false;
    }
    if ((type == VMX_INTR_TYPE_SW_INTR ||
         type == VMX_INTR_TYPE_PRIV_SW_EXCEPTION ||
         type == VMX_INTR_TYPE_SW_EXCEPTION || fred_call) &&
        (len > 15 || (!len && !(env->features[FEAT_VMX_MISC] &
                                MSR_VMX_MISC_ZERO_LEN_INJECT)))) {
        return false;
    }
    return true;
}

/*
 * The VM-execution, VM-exit, and VM-entry controls (Intel SDM 325462-093
 * Vol. 3C, 29.2.1).
 */
static bool vmx_controls_valid(CPUX86State *env)
{
    uint32_t pin = VMCS(PIN_CONTROLS);
    uint32_t proc = VMCS(PROC_CONTROLS);
    uint32_t proc2 = vmx_proc2(env);
    uint64_t proc3 = vmx_proc3(env);
    uint32_t exit_ctl = VMCS(EXIT_CONTROLS);
    uint32_t entry_ctl = VMCS(ENTRY_CONTROLS);

    if (proc3 & ~env->features[FEAT_VMX_TERTIARY_CTLS]) {
        return false;
    }
    if (!vmx_ctl_valid(env, MSR_IA32_VMX_PINBASED_CTLS,
                       MSR_IA32_VMX_TRUE_PINBASED_CTLS, pin) ||
        !vmx_ctl_valid(env, MSR_IA32_VMX_PROCBASED_CTLS,
                       MSR_IA32_VMX_TRUE_PROCBASED_CTLS, proc) ||
        !vmx_ctl_valid(env, MSR_IA32_VMX_PROCBASED_CTLS2, 0, proc2) ||
        !vmx_ctl_valid(env, MSR_IA32_VMX_EXIT_CTLS,
                       MSR_IA32_VMX_TRUE_EXIT_CTLS, exit_ctl) ||
        !vmx_ctl_valid(env, MSR_IA32_VMX_ENTRY_CTLS,
                       MSR_IA32_VMX_TRUE_ENTRY_CTLS, entry_ctl)) {
        return false;
    }
    if (vmx_exit2(env) & ~vmx_exit2_features(env)) {
        return false;
    }
    if (VMCS(CR3_TARGET_COUNT) > VMX_MISC_CR3_TARGETS) {
        return false;
    }
    if ((proc & VMX_CPU_BASED_USE_IO_BITMAPS) &&
        (!vmx_addr_valid(env, VMCS(IO_BITMAP_A), 4096) ||
         !vmx_addr_valid(env, VMCS(IO_BITMAP_B), 4096))) {
        return false;
    }
    if ((proc & VMX_CPU_BASED_USE_MSR_BITMAPS) &&
        !vmx_addr_valid(env, VMCS(MSR_BITMAP), 4096)) {
        return false;
    }
    if (proc & VMX_CPU_BASED_TPR_SHADOW) {
        uint64_t vapic = VMCS(VIRTUAL_APIC_ADDR);
        uint64_t threshold = VMCS(TPR_THRESHOLD);

        if (!vmx_addr_valid(env, vapic, 4096)) {
            return false;
        }
        if (!(proc2 & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) &&
            ((threshold & ~0xfULL) ||
             (!(proc2 & VMX_SECONDARY_EXEC_VIRTUALIZE_APIC_ACCESSES) &&
              threshold > x86_ldub_phys(env_cpu(env), vapic + 0x80) >> 4))) {
            return false;
        }
    } else if ((proc2 & (VMX_SECONDARY_EXEC_VIRTUALIZE_X2APIC_MODE |
                         VMX_SECONDARY_EXEC_APIC_REGISTER_VIRT |
                         VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY)) ||
               (proc3 & VMX_TERTIARY_EXEC_IPI_VIRT)) {
        return false;
    }
    /*
     * APIC-timer virtualization needs virtual-interrupt delivery, no
     * "RDTSC exiting", and a virtual timer vector below 256 (Intel SDM
     * 325462-093 Vol. 3C, 29.2.1.1).
     */
    if ((proc3 & VMX_TERTIARY_EXEC_APIC_TIMER_VIRT) &&
        (!(proc2 & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) ||
         (VMCS(PROC_CONTROLS) & VMX_CPU_BASED_RDTSC_EXITING) ||
         (VMCS(VIRTUAL_TIMER_VECTOR) & 0xff00))) {
        return false;
    }
    /*
     * HLATP's bits 2:0 and 11:5 are reserved, and its address within the
     * physical-address width (Intel SDM 325462-093 Vol. 3C, 29.2.1.1).
     */
    if ((proc3 & VMX_TERTIARY_EXEC_HLAT) &&
        ((VMCS(HLATP) & 0xfe7) || !vmx_addr_valid(env, VMCS(HLATP), 1))) {
        return false;
    }
    if ((proc3 & VMX_TERTIARY_EXEC_IPI_VIRT) &&
        (!vmx_addr_valid(env, VMCS(PID_TABLE_ADDR), 8) ||
         !vmx_addr_valid(env, VMCS(PID_TABLE_ADDR) +
                              8 * VMCS(LAST_PID_INDEX), 8))) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_VIRTUALIZE_APIC_ACCESSES) &&
        !vmx_addr_valid(env, VMCS(APIC_ACCESS_ADDR), 4096)) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_VIRTUALIZE_X2APIC_MODE) &&
        (proc2 & VMX_SECONDARY_EXEC_VIRTUALIZE_APIC_ACCESSES)) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_SHADOW_VMCS) &&
        (!vmx_addr_valid(env, VMCS(VMREAD_BITMAP), 4096) ||
         !vmx_addr_valid(env, VMCS(VMWRITE_BITMAP), 4096))) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_TSC_SCALING) && !VMCS(TSC_MULTIPLIER)) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_ENABLE_PML) &&
        (!(proc2 & VMX_SECONDARY_EXEC_ENABLE_EPT) ||
         !vmx_addr_valid(env, VMCS(PML_ADDR), 4096))) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_ENABLE_VMFUNC) &&
        (VMCS(VMFUNC_CONTROLS) & ~env->features[FEAT_VMX_VMFUNC])) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_ENABLE_VMFUNC) &&
        (VMCS(VMFUNC_CONTROLS) & MSR_VMX_VMFUNC_EPT_SWITCHING) &&
        (!(proc2 & VMX_SECONDARY_EXEC_ENABLE_EPT) ||
         !vmx_addr_valid(env, VMCS(EPTP_LIST_ADDR), 4096))) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_EPT_VIOLATION_VE) &&
        !vmx_addr_valid(env, VMCS(VE_INFO_ADDR), 4096)) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) &&
        !(pin & VMX_PIN_BASED_EXT_INTR_MASK)) {
        return false;
    }
    if ((pin & VMX_PIN_BASED_POSTED_INTR) &&
        (!(proc2 & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) ||
         !(exit_ctl & VMX_VM_EXIT_ACK_INTR_ON_EXIT) ||
         (VMCS(PI_NOTIFICATION_VECTOR) & 0xff00) ||
         !vmx_addr_valid(env, VMCS(PI_DESC_ADDR), 64))) {
        return false;
    }
    if (!(pin & VMX_PIN_BASED_NMI_EXITING) &&
        (pin & VMX_PIN_BASED_VIRTUAL_NMIS)) {
        return false;
    }
    if (!(pin & VMX_PIN_BASED_VIRTUAL_NMIS) &&
        (proc & VMX_CPU_BASED_VIRTUAL_NMI_PENDING)) {
        return false;
    }
    if ((exit_ctl & VMX_VM_EXIT_SAVE_VMX_PREEMPTION_TIMER) &&
        !(pin & VMX_PIN_BASED_VMX_PREEMPTION_TIMER)) {
        return false;
    }
    if (!vmx_msr_area_valid(env, VMCS(EXIT_MSR_STORE_ADDR),
                            VMCS(EXIT_MSR_STORE_COUNT)) ||
        !vmx_msr_area_valid(env, VMCS(EXIT_MSR_LOAD_ADDR),
                            VMCS(EXIT_MSR_LOAD_COUNT)) ||
        !vmx_msr_area_valid(env, VMCS(ENTRY_MSR_LOAD_ADDR),
                            VMCS(ENTRY_MSR_LOAD_COUNT))) {
        return false;
    }
    if ((entry_ctl & (VMX_VM_ENTRY_SMM | VMX_VM_ENTRY_DEACT_DUAL_MONITOR))) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_ENABLE_EPT) &&
        !vmx_eptp_valid(env, x86_vmcs_read(env, 0x201a))) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_ENABLE_SPP) &&
        !vmx_addr_valid(env, VMCS(SPPTP), 4096)) {
        return false;
    }
    if (((proc2 & (VMX_SECONDARY_EXEC_UNRESTRICTED_GUEST |
                   VMX_SECONDARY_EXEC_MODE_BASED_EPT_EXEC |
                   VMX_SECONDARY_EXEC_ENABLE_SPP)) ||
         (proc3 & (VMX_TERTIARY_EXEC_EPT_PAGING_WRITE |
                   VMX_TERTIARY_EXEC_GUEST_PAGING_VERIFY |
                   VMX_TERTIARY_EXEC_HLAT))) &&
        !(proc2 & VMX_SECONDARY_EXEC_ENABLE_EPT)) {
        return false;
    }
    if ((proc2 & VMX_SECONDARY_EXEC_ENABLE_VPID) && !VMCS(VPID)) {
        return false;
    }
    return vmx_injection_valid(env);
}

static bool vmx_canonical(CPUX86State *env, uint64_t addr)
{
    int bits = env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_LA57 ? 57 : 48;

    return ((int64_t)addr << (64 - bits) >> (64 - bits)) == addr;
}

/*
 * Whether bits 63:N of an address are all alike, N the linear-address
 * width, as RIP and SSP fields need (Intel SDM 325462-093 Vol. 3C,
 * 29.3.1.4).
 */
static bool vmx_upper_identical(CPUX86State *env, uint64_t addr)
{
    int64_t high = (int64_t)addr >>
                   (env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_LA57 ? 57 : 48);

    return high == 0 || high == -1;
}

/* CR3's reserved bits: those past MAXPHYADDR, but for LAM's 62:61. */
static uint64_t vmx_cr3_reserved(CPUX86State *env)
{
    uint64_t mask = ~0ULL << env_archcpu(env)->phys_bits;

    if (env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_LAM) {
        mask &= ~(3ULL << 61);
    }
    return mask;
}

/*
 * The host-state area (Intel SDM 325462-093 Vol. 3C, 29.2.2 to 29.2.4),
 * on a processor with Intel 64 architecture.
 */
/*
 * The FRED MSR fields the "load FRED" controls take, the guest's or the
 * host's at BASE (Intel SDM 325462-093 Vol. 3C, 29.2.2 and 29.3.1.1):
 * IA32_FRED_CONFIG with its reserved bits clear, the RSP fields 64-byte
 * aligned and the SSP fields 8-byte, all CPU canonical.
 */
static bool vmx_fred_fields_valid(CPUX86State *env, uint32_t base)
{
    uint64_t config = x86_vmcs_read(env, base);

    if ((config & 0x834) || !vmx_canonical(env, config)) {
        return false;
    }
    for (int i = 1; i <= 3; i++) {
        uint64_t rsp = x86_vmcs_read(env, base + 2 * i);
        uint64_t ssp = x86_vmcs_read(env, base + 2 * (i + 4));

        if ((rsp & 0x3f) || (ssp & 7) || !vmx_canonical(env, rsp) ||
            !vmx_canonical(env, ssp)) {
            return false;
        }
    }
    return true;
}

static bool vmx_host_state_valid(CPUX86State *env)
{
    uint32_t exit_ctl = VMCS(EXIT_CONTROLS);
    bool host64 = exit_ctl & VMX_VM_EXIT_HOST_ADDR_SPACE_SIZE;
    uint64_t cr0 = VMCS(HOST_CR0), cr4 = VMCS(HOST_CR4);
    uint64_t efer = VMCS(HOST_EFER);

    if (!x86_vmx_cr_valid(env, 0, cr0) || !x86_vmx_cr_valid(env, 4, cr4) ||
        ((cr4 & CR4_CET_MASK) && !(cr0 & CR0_WP_MASK)) ||
        (VMCS(HOST_CR3) & vmx_cr3_reserved(env)) ||
        !vmx_canonical(env, VMCS(HOST_SYSENTER_ESP)) ||
        !vmx_canonical(env, VMCS(HOST_SYSENTER_EIP))) {
        return false;
    }
    if ((exit_ctl & VMX_VM_EXIT_LOAD_IA32_PAT) &&
        !x86_pat_valid(VMCS(HOST_PAT))) {
        return false;
    }
    if ((exit_ctl & VMX_VM_EXIT_LOAD_IA32_PERF_GLOBAL_CTRL) &&
        !x86_pmu_global_ctrl_valid(VMCS(HOST_PERF_GLOBAL_CTRL))) {
        return false;
    }
    if ((exit_ctl & VMX_VM_EXIT_LOAD_IA32_PKRS) && VMCS(HOST_PKRS) >> 32) {
        return false;
    }
    if (exit_ctl & VMX_VM_EXIT_LOAD_CET) {
        uint64_t s_cet = VMCS(HOST_S_CET), ssp = VMCS(HOST_SSP);

        if (!x86_cet_msr_valid(env, MSR_IA32_S_CET, s_cet) || (ssp & 3) ||
            !vmx_canonical(env, VMCS(HOST_ISST)) ||
            (host64 ? !vmx_canonical(env, ssp) : (s_cet | ssp) >> 32)) {
            return false;
        }
    }
    if ((exit_ctl & VMX_VM_EXIT_LOAD_IA32_EFER) &&
        ((efer & ~(x86_efer_writable(env) | MSR_EFER_LMA)) ||
         !!(efer & MSR_EFER_LMA) != host64 ||
         !!(efer & MSR_EFER_LME) != host64)) {
        return false;
    }
    if ((vmx_exit2(env) & VMX_VM_EXIT2_LOAD_FRED) &&
        !vmx_fred_fields_valid(env, VMCS_HOST_FRED)) {
        return false;
    }
    if ((vmx_exit2(env) & VMX_VM_EXIT2_LOAD_IA32_SPEC_CTRL) &&
        !x86_spec_ctrl_valid(env, VMCS(HOST_SPEC_CTRL))) {
        return false;
    }
    for (int i = R_ES; i <= R_GS; i++) {
        if (x86_vmcs_read(env, VMCS_HOST_SEL(i)) & 7) {
            return false;
        }
    }
    if ((VMCS(HOST_TR_SEL) & 7) || !VMCS(HOST_TR_SEL) ||
        !VMCS(HOST_SEL(R_CS)) || (!host64 && !VMCS(HOST_SEL(R_SS)))) {
        return false;
    }
    if (!vmx_canonical(env, VMCS(HOST_FS_BASE)) ||
        !vmx_canonical(env, VMCS(HOST_GS_BASE)) ||
        !vmx_canonical(env, VMCS(HOST_TR_BASE)) ||
        !vmx_canonical(env, VMCS(HOST_GDTR_BASE)) ||
        !vmx_canonical(env, VMCS(HOST_IDTR_BASE))) {
        return false;
    }
    /*
     * The address-space size, from EFER.LMA at the VM entry
     * (Intel SDM 325462-093 Vol. 3C, 29.2.4).
     */
    if (env->efer & MSR_EFER_LMA ? !host64
                                 : host64 || (VMCS(ENTRY_CONTROLS) &
                                              VMX_VM_ENTRY_IA32E_MODE)) {
        return false;
    }
    if (host64) {
        return (cr4 & CR4_PAE_MASK) && vmx_canonical(env, VMCS(HOST_RIP));
    }
    return !(cr4 & (CR4_PCIDE_MASK | CR4_FRED_MASK)) &&
           !(VMCS(HOST_RIP) >> 32);
}

/*
 * The events a VM entry may inject into an activity state (Intel SDM 325462-093
 * Vol. 3C, 29.3.1.5).
 */
static bool vmx_injection_allowed(uint32_t activity, uint32_t info)
{
    uint32_t type = (info & VMX_INTR_TYPE_MASK) >> VMX_INTR_TYPE_SHIFT;
    int vector = info & VMX_INTR_VECTOR_MASK;

    switch (activity) {
    case VMX_ACTIVITY_ACTIVE:
        return true;
    case VMX_ACTIVITY_HLT:
        return type == VMX_INTR_TYPE_EXT_INTR || type == VMX_INTR_TYPE_NMI ||
               (type == VMX_INTR_TYPE_HW_EXCEPTION &&
                (vector == EXCP01_DB || vector == EXCP12_MCHK)) ||
               (type == VMX_INTR_TYPE_OTHER && vector == 0);
    case VMX_ACTIVITY_SHUTDOWN:
        return type == VMX_INTR_TYPE_NMI ||
               (type == VMX_INTR_TYPE_HW_EXCEPTION && vector == EXCP12_MCHK);
    default:
        return false;
    }
}

/* The G bit agrees with the limit (Intel SDM 325462-093 Vol. 3C, 29.3.1.2). */
static bool vmx_granular(uint32_t ar, uint32_t limit)
{
    return ((limit & 0xfff) == 0xfff || !(ar & VMX_AR_G)) &&
           (!(limit >> 20) || (ar & VMX_AR_G));
}

/*
 * The checks of a usable data segment or of CS that all share (Intel SDM
 * 325462-093 Vol. 3C, 29.3.1.2): S, P, the reserved bits, and G.
 */
static bool vmx_segment_common(uint32_t ar, uint32_t limit)
{
    return (ar & VMX_AR_S) && (ar & VMX_AR_P) && !(ar & VMX_AR_RESERVED) &&
           vmx_granular(ar, limit);
}

/*
 * The guest's segment registers (Intel SDM 325462-093 Vol. 3C, 29.3.1.2),
 * on a processor with Intel 64 architecture.
 */
static bool vmx_guest_segments_valid(CPUX86State *env, bool ia32e, bool ug,
                                     uint64_t cr0, uint64_t rflags)
{
    uint32_t cs_ar = VMCS(GUEST_AR(R_CS)), ss_ar = VMCS(GUEST_AR(R_SS));
    uint32_t tr_ar = VMCS(GUEST_AR(R_TR));
    uint32_t ldtr_ar = VMCS(GUEST_AR(R_LDTR));
    uint32_t cs_type = VMX_AR_TYPE(cs_ar), tr_type = VMX_AR_TYPE(tr_ar);
    uint32_t ss_rpl = VMCS(GUEST_SEL(R_SS)) & 3;

    if (rflags & VM_MASK) {
        for (int i = R_ES; i <= R_GS; i++) {
            if (VMCS(GUEST_BASE(i)) != VMCS(GUEST_SEL(i)) << 4 ||
                VMCS(GUEST_LIMIT(i)) != 0xffff || VMCS(GUEST_AR(i)) != 0xf3) {
                return false;
            }
        }
    } else {
        if (!(cs_type == 9 || cs_type == 11 || cs_type == 13 ||
              cs_type == 15 || (ug && cs_type == 3)) ||
            !vmx_segment_common(cs_ar, VMCS(GUEST_LIMIT(R_CS))) ||
            (cs_type == 3 && VMX_AR_DPL(cs_ar)) ||
            ((cs_type == 9 || cs_type == 11) &&
             VMX_AR_DPL(cs_ar) != VMX_AR_DPL(ss_ar)) ||
            ((cs_type == 13 || cs_type == 15) &&
             VMX_AR_DPL(cs_ar) > VMX_AR_DPL(ss_ar)) ||
            (ia32e && (cs_ar & VMX_AR_L) && (cs_ar & VMX_AR_DB))) {
            return false;
        }
        if ((!ug && (ss_rpl != (VMCS(GUEST_SEL(R_CS)) & 3) ||
                     VMX_AR_DPL(ss_ar) != ss_rpl)) ||
            ((cs_type == 3 || !(cr0 & CR0_PE_MASK)) && VMX_AR_DPL(ss_ar))) {
            return false;
        }
        /*
         * With FRED transitions, CS is of DPL 0 in 64-bit mode or of DPL 3
         * with IOPL 0 and no blocking by STI (29.3.1.2).
         */
        if ((VMCS(GUEST_CR4) & CR4_FRED_MASK) &&
            (VMX_AR_DPL(cs_ar) == 0 ? !(cs_ar & VMX_AR_L)
             : VMX_AR_DPL(cs_ar) != 3 || (rflags & IOPL_MASK) ||
               (VMCS(GUEST_INTERRUPTIBILITY) & VMX_BLOCKING_STI))) {
            return false;
        }
        if (!(ss_ar & VMX_AR_UNUSABLE) &&
            ((VMX_AR_TYPE(ss_ar) != 3 && VMX_AR_TYPE(ss_ar) != 7) ||
             !vmx_segment_common(ss_ar, VMCS(GUEST_LIMIT(R_SS))))) {
            return false;
        }
        for (int i = R_ES; i <= R_GS; i++) {
            uint32_t ar = x86_vmcs_read(env, VMCS_GUEST_AR(i));
            uint32_t type = VMX_AR_TYPE(ar);

            if (i == R_CS || i == R_SS || (ar & VMX_AR_UNUSABLE)) {
                continue;
            }
            if (!(type & 1) || ((type & 8) && !(type & 2)) ||
                !vmx_segment_common(ar, x86_vmcs_read(env,
                                                      VMCS_GUEST_LIMIT(i))) ||
                (!ug && type <= 11 && VMX_AR_DPL(ar) <
                 (x86_vmcs_read(env, VMCS_GUEST_SEL(i)) & 3))) {
                return false;
            }
        }
    }
    if ((VMCS(GUEST_SEL(R_TR)) & 4) ||
        (ia32e ? tr_type != 11 : tr_type != 3 && tr_type != 11) ||
        (tr_ar & (VMX_AR_S | VMX_AR_UNUSABLE | VMX_AR_RESERVED)) ||
        !(tr_ar & VMX_AR_P) ||
        !vmx_granular(tr_ar, VMCS(GUEST_LIMIT(R_TR)))) {
        return false;
    }
    if (!(ldtr_ar & VMX_AR_UNUSABLE) &&
        ((VMCS(GUEST_SEL(R_LDTR)) & 4) || VMX_AR_TYPE(ldtr_ar) != 2 ||
         (ldtr_ar & (VMX_AR_S | VMX_AR_RESERVED)) || !(ldtr_ar & VMX_AR_P) ||
         !vmx_granular(ldtr_ar, VMCS(GUEST_LIMIT(R_LDTR))) ||
         !vmx_canonical(env, VMCS(GUEST_BASE(R_LDTR))))) {
        return false;
    }
    if (!vmx_canonical(env, VMCS(GUEST_BASE(R_TR))) ||
        !vmx_canonical(env, VMCS(GUEST_BASE(R_FS))) ||
        !vmx_canonical(env, VMCS(GUEST_BASE(R_GS))) ||
        (VMCS(GUEST_BASE(R_CS)) >> 32)) {
        return false;
    }
    for (int i = R_ES; i <= R_DS; i++) {
        if (i != R_CS &&
            !(x86_vmcs_read(env, VMCS_GUEST_AR(i)) & VMX_AR_UNUSABLE) &&
            (x86_vmcs_read(env, VMCS_GUEST_BASE(i)) >> 32)) {
            return false;
        }
    }
    return true;
}

/*
 * The PDPTEs of a guest with PAE paging, from the VMCS with EPT, else from
 * CR3 (Intel SDM 325462-093 Vol. 3C, 29.3.1.6): a present one must leave
 * its reserved bits clear.
 */
static bool vmx_guest_pdptes_valid(CPUX86State *env)
{
    uint64_t reserved = (~0ULL << env_archcpu(env)->phys_bits) | 0x1e6;
    bool ept = vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_EPT;
    hwaddr pdpt = VMCS(GUEST_CR3) & ~0x1fULL;

    for (int i = 0; i < 4; i++) {
        uint64_t pdpte = ept ? x86_vmcs_read(env, VMCS_GUEST_PDPTE(i))
                             : x86_ldq_phys(env_cpu(env), pdpt + 8 * i);

        if ((pdpte & PG_PRESENT_MASK) && (pdpte & reserved)) {
            return false;
        }
    }
    return true;
}

/*
 * The guest-state area (Intel SDM 325462-093 Vol. 3C, 29.3.1), on a processor
 * with Intel 64 architecture, also refusing what TCG lacks (SMM entry, SGX,
 * RTM). Returns the exit qualification plus 1 (Intel SDM 325462-093 Vol. 3C,
 * 29.8), or 0 where the state is good.
 */
static int vmx_guest_state_check(CPUX86State *env)
{
    uint32_t entry_ctl = VMCS(ENTRY_CONTROLS);
    bool ia32e = entry_ctl & VMX_VM_ENTRY_IA32E_MODE;
    bool ug = vmx_proc2(env) & VMX_SECONDARY_EXEC_UNRESTRICTED_GUEST;
    uint64_t cr0 = VMCS(GUEST_CR0), cr4 = VMCS(GUEST_CR4);
    uint64_t rflags = VMCS(GUEST_RFLAGS);
    uint32_t intr = VMCS(GUEST_INTERRUPTIBILITY);
    uint32_t activity = VMCS(GUEST_ACTIVITY);
    uint32_t info = VMCS(ENTRY_INTR_INFO);
    uint32_t type = (info & VMX_INTR_TYPE_MASK) >> VMX_INTR_TYPE_SHIFT;
    uint64_t pending = VMCS(GUEST_PENDING_DBG);
    uint64_t fixed0 = vmx_cr_fixed0(0);
    uint64_t link = VMCS(LINK_POINTER);
    uint64_t debugctl = VMCS(GUEST_DEBUGCTL);
    bool injecting = info & VMX_INTR_VALID;

    /*
     * Control registers, debug registers, and MSRs (Intel SDM 325462-093
     * Vol. 3C, 29.3.1.1).
     */
    if (ug) {
        fixed0 &= ~(CR0_PE_MASK | CR0_PG_MASK);
    }
    if ((cr0 & fixed0) != fixed0 || (cr0 >> 32) ||
        ((cr0 & CR0_PG_MASK) && !(cr0 & CR0_PE_MASK)) ||
        !x86_vmx_cr_valid(env, 4, cr4) ||
        ((cr4 & CR4_CET_MASK) && !(cr0 & CR0_WP_MASK)) ||
        (VMCS(GUEST_CR3) & vmx_cr3_reserved(env))) {
        return 1;
    }
    if (ia32e ? !(cr0 & CR0_PG_MASK) || !(cr4 & CR4_PAE_MASK)
              : !!(cr4 & (CR4_PCIDE_MASK | CR4_FRED_MASK))) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_DEBUG_CONTROLS) &&
        ((VMCS(GUEST_DR7) >> 32) ||
         (debugctl & ~x86_debugctl_bits(env)))) {
        return 1;
    }
    if (!vmx_canonical(env, VMCS(GUEST_SYSENTER_ESP)) ||
        !vmx_canonical(env, VMCS(GUEST_SYSENTER_EIP))) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_IA32_PAT) &&
        !x86_pat_valid(VMCS(GUEST_PAT))) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_IA32_PERF_GLOBAL_CTRL) &&
        !x86_pmu_global_ctrl_valid(VMCS(GUEST_PERF_GLOBAL_CTRL))) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_CET) &&
        (!x86_cet_msr_valid(env, MSR_IA32_S_CET, VMCS(GUEST_S_CET)) ||
         !vmx_canonical(env, VMCS(GUEST_ISST)))) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_UINV) && (VMCS(GUEST_UINV) & 0xff00)) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_BNDCFGS) &&
        ((VMCS(GUEST_BNDCFGS) & 0xffc) ||
         !vmx_canonical(env, VMCS(GUEST_BNDCFGS) & ~0xfffULL))) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_IA32_PKRS) && VMCS(GUEST_PKRS) >> 32) {
        return 1;
    }
    /*
     * IA32_LBR_CTL's reserved bits (Intel SDM 325462-093 Vol. 3C,
     * 29.3.1.1).
     */
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_IA32_LBR_CTL) &&
        (VMCS(GUEST_LBR_CTL) & ~ARCH_LBR_CTL_BITS)) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_IA32_SPEC_CTRL) &&
        !x86_spec_ctrl_valid(env, VMCS(GUEST_SPEC_CTRL))) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_IA32_FRED) &&
        !vmx_fred_fields_valid(env, VMCS_GUEST_FRED)) {
        return 1;
    }
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_EFER) {
        uint64_t efer = VMCS(GUEST_EFER);

        if ((efer & ~(x86_efer_writable(env) | MSR_EFER_LMA)) ||
            !!(efer & MSR_EFER_LMA) != ia32e ||
            ((cr0 & CR0_PG_MASK) && !!(efer & MSR_EFER_LME) != ia32e)) {
            return 1;
        }
    }

    /*
     * Segment and descriptor-table registers (Intel SDM 325462-093 Vol. 3C,
     * 29.3.1.2 and 29.3.1.3).
     */
    if (!vmx_guest_segments_valid(env, ia32e, ug, cr0, rflags) ||
        !vmx_canonical(env, VMCS(GUEST_GDTR_BASE)) ||
        !vmx_canonical(env, VMCS(GUEST_IDTR_BASE)) ||
        (VMCS(GUEST_GDTR_LIMIT) >> 16) || (VMCS(GUEST_IDTR_LIMIT) >> 16)) {
        return 1;
    }

    /*
     * RIP, RFLAGS, and SSP (Intel SDM 325462-093 Vol. 3C, 29.3.1.4). Those
     * checks leave SSP's bits 63:32 alone outside 64-bit mode, which a note
     * in Intel SDM 325462-093 Vol. 3C, 29.3.2.3, says must be 0; Linux 7.3's
     * KVM does not check them either.
     */
    if (ia32e && (VMCS(GUEST_AR(R_CS)) & VMX_AR_L) ?
        !vmx_upper_identical(env, VMCS(GUEST_RIP)) : VMCS(GUEST_RIP) >> 32) {
        return 1;
    }
    if ((entry_ctl & VMX_VM_ENTRY_LOAD_CET) &&
        ((VMCS(GUEST_SSP) & 3) ||
         !vmx_upper_identical(env, VMCS(GUEST_SSP)))) {
        return 1;
    }
    if ((rflags >> 22) || (rflags & 0x8028) || !(rflags & 2) ||
        ((rflags & VM_MASK) && (ia32e || !(cr0 & CR0_PE_MASK))) ||
        (injecting && type == VMX_INTR_TYPE_EXT_INTR &&
         !(rflags & IF_MASK))) {
        return 1;
    }

    /* Non-register state (Intel SDM 325462-093 Vol. 3C, 29.3.1.5). */
    if (activity > VMX_ACTIVITY_WAIT_SIPI ||
        (activity == VMX_ACTIVITY_HLT &&
         !(env->features[FEAT_VMX_MISC] & MSR_VMX_MISC_ACTIVITY_HLT)) ||
        (activity == VMX_ACTIVITY_SHUTDOWN &&
         !(env->features[FEAT_VMX_MISC] & MSR_VMX_MISC_ACTIVITY_SHUTDOWN)) ||
        (activity == VMX_ACTIVITY_WAIT_SIPI &&
         !(env->features[FEAT_VMX_MISC] & MSR_VMX_MISC_ACTIVITY_WAIT_SIPI)) ||
        (activity == VMX_ACTIVITY_HLT &&
         VMX_AR_DPL(VMCS(GUEST_AR(R_SS)))) ||
        (activity != VMX_ACTIVITY_ACTIVE &&
         (intr & (VMX_BLOCKING_STI | VMX_BLOCKING_MOV_SS))) ||
        (injecting && !vmx_injection_allowed(activity, info))) {
        return 1;
    }
    if ((intr >> 4) || (intr & 3) == 3 ||
        ((intr & VMX_BLOCKING_STI) && !(rflags & IF_MASK)) ||
        ((intr & VMX_BLOCKING_SMI) && !(env->hflags & HF_SMM_MASK))) {
        return 1;
    }
    if (injecting && (type == VMX_INTR_TYPE_EXT_INTR ||
                      type == VMX_INTR_TYPE_NMI) && (intr & 3)) {
        return type == VMX_INTR_TYPE_NMI && (intr & VMX_BLOCKING_STI) ? 4 : 1;
    }
    if (injecting && type == VMX_INTR_TYPE_NMI &&
        (VMCS(PIN_CONTROLS) & VMX_PIN_BASED_VIRTUAL_NMIS) &&
        (intr & VMX_BLOCKING_NMI)) {
        return 1;
    }
    /*
     * Of bits 11:4, Table 27-4 of the Intel SDM 325462-093 Vol. 3C
     * reserves 10:4 since BLD took bit 11, which 29.3.1.5 still lists.
     */
    if ((pending & ~(uint64_t)(VMX_DB_BITS | VMX_PENDING_DBG_ENABLED_BP)) ||
        (pending & (DR6_BD | VMX_PENDING_DBG_RTM)) ||
        ((pending & DR6_BLD) &&
         !(env->features[FEAT_7_0_ECX] & CPUID_7_0_ECX_BUS_LOCK_DETECT))) {
        return 1;
    }
    if (((intr & 3) || activity == VMX_ACTIVITY_HLT) &&
        !!(pending & DR6_BS) !=
        ((rflags & TF_MASK) && !(debugctl & DEBUGCTL_BTF))) {
        return 1;
    }
    if (link != ~0ULL &&
        (!vmx_addr_valid(env, link, 4096) || link == env->vmx.vmcs_ptr ||
         x86_ldl_phys(env_cpu(env), link) !=
         (VMX_VMCS_REVISION |
          (vmx_proc2(env) & VMX_SECONDARY_EXEC_SHADOW_VMCS ? 1u << 31 : 0)))) {
        return 5;
    }

    /* PDPTEs (Intel SDM 325462-093 Vol. 3C, 29.3.1.6). */
    if ((cr0 & CR0_PG_MASK) && (cr4 & CR4_PAE_MASK) && !ia32e &&
        !vmx_guest_pdptes_valid(env)) {
        return 3;
    }
    return 0;
}

/*
 * The entry injects an event, the pending MTF VM exits of type other
 * event and vector 0 aside (Intel SDM 325462-093 Vol. 3C, 29.7).
 */
static bool vmx_injecting(CPUX86State *env)
{
    uint32_t info = VMCS(ENTRY_INTR_INFO);

    return (info & VMX_INTR_VALID) &&
           (info & (VMX_INTR_TYPE_MASK | VMX_INTR_VECTOR_MASK)) !=
           VMX_INTR_TYPE_OTHER << VMX_INTR_TYPE_SHIFT;
}

/* The guest state a VM entry loads (Intel SDM 325462-093 Vol. 3C, 29.3.2). */
static void vmx_load_guest(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t entry_ctl = VMCS(ENTRY_CONTROLS);
    uint32_t intr = VMCS(GUEST_INTERRUPTIBILITY);
    uint64_t efer;

    env->db_movss = 0;
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_EFER) {
        efer = VMCS(GUEST_EFER);
    } else {
        efer = env->efer & ~(MSR_EFER_LMA | MSR_EFER_LME);
        if (entry_ctl & VMX_VM_ENTRY_IA32E_MODE) {
            efer |= MSR_EFER_LMA | MSR_EFER_LME;
        }
    }
    env->svm_loading_crs = true;
    cpu_x86_update_cr0(env, VMCS(GUEST_CR0));
    cpu_x86_update_cr4(env, VMCS(GUEST_CR4));
    cpu_x86_update_cr3(env, VMCS(GUEST_CR3));
    env->svm_loading_crs = false;
    cpu_load_efer(env, efer);
    if (entry_ctl & VMX_VM_ENTRY_LOAD_DEBUG_CONTROLS) {
        cpu_x86_update_dr7(env, VMCS(GUEST_DR7));
        env->debugctl = VMCS(GUEST_DEBUGCTL);
        if (env->debugctl & DEBUGCTL_BLD) {
            x86_bus_lock_watch(env);
        }
    }
    env->sysenter_cs = (uint32_t)VMCS(GUEST_SYSENTER_CS);
    env->sysenter_esp = VMCS(GUEST_SYSENTER_ESP);
    env->sysenter_eip = VMCS(GUEST_SYSENTER_EIP);
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_PAT) {
        env->pat = VMCS(GUEST_PAT);
    }
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_PERF_GLOBAL_CTRL) {
        x86_pmu_set_global_ctrl(env, VMCS(GUEST_PERF_GLOBAL_CTRL));
    }
    if (entry_ctl & VMX_VM_ENTRY_LOAD_CET) {
        env->s_cet = VMCS(GUEST_S_CET);
#ifdef TARGET_X86_64
        env->int_ssp_table = VMCS(GUEST_ISST);
#endif
        env->guest_ssp = VMCS(GUEST_SSP);
    }
    if (entry_ctl & VMX_VM_ENTRY_LOAD_BNDCFGS) {
        env->msr_bndcfgs = VMCS(GUEST_BNDCFGS);
        cpu_sync_bndcs_hflags(env);
    }
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_PKRS) {
        env->pkrs = VMCS(GUEST_PKRS);
    }
    /*
     * "Load guest IA32_LBR_CTL" (Intel SDM 325462-093 Vol. 3C,
     * 29.3.2.1).
     */
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_LBR_CTL) {
        env->msr_lbr_ctl = VMCS(GUEST_LBR_CTL);
    }
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_SPEC_CTRL) {
        env->spec_ctrl = VMCS(GUEST_SPEC_CTRL);
    }
    /* "Load UINV" (Intel SDM 325462-093 Vol. 3C, 29.3.2.1). */
    if (entry_ctl & VMX_VM_ENTRY_LOAD_UINV) {
        x86_uintr_set_uinv(env, VMCS(GUEST_UINV));
    }
#ifdef TARGET_X86_64
    if (entry_ctl & VMX_VM_ENTRY_LOAD_IA32_FRED) {
        vmx_fred_load(env, VMCS_GUEST_FRED);
    }
#endif

    env->eflags = 0;
    cpu_load_eflags(env, VMCS(GUEST_RFLAGS),
                    ~(CC_O | CC_S | CC_Z | CC_A | CC_P | CC_C | DF_MASK));
    env->cc_op = CC_OP_EFLAGS;
    for (int i = 0; i < 8; i++) {
        cpu_x86_load_seg_cache(env, i,
                               x86_vmcs_read(env, VMCS_GUEST_SEL(i)),
                               x86_vmcs_read(env, VMCS_GUEST_BASE(i)),
                               x86_vmcs_read(env, VMCS_GUEST_LIMIT(i)),
                               vmx_flags(x86_vmcs_read(env,
                                                       VMCS_GUEST_AR(i))));
    }
    env->gdt.base = VMCS(GUEST_GDTR_BASE);
    env->gdt.limit = VMCS(GUEST_GDTR_LIMIT);
    env->idt.base = VMCS(GUEST_IDTR_BASE);
    env->idt.limit = VMCS(GUEST_IDTR_LIMIT);
    env->eip = VMCS(GUEST_RIP);
    env->regs[R_ESP] = VMCS(GUEST_RSP);

    env->hflags &= ~HF_INHIBIT_IRQ_MASK;
    if (intr & (VMX_BLOCKING_STI | VMX_BLOCKING_MOV_SS)) {
        env->hflags |= HF_INHIBIT_IRQ_MASK;
    }
    env->shadow_movss = intr & VMX_BLOCKING_MOV_SS;
    if (VMCS(PIN_CONTROLS) & VMX_PIN_BASED_VIRTUAL_NMIS) {
        env->vmx.vnmi_blocked = intr & VMX_BLOCKING_NMI;
    } else if (intr & VMX_BLOCKING_NMI) {
        env->hflags2 |= HF2_NMI_MASK;
    } else {
        env->hflags2 &= ~HF2_NMI_MASK;
    }
    /*
     * PAE paging takes its PDPTE registers from the VMCS under EPT, else from
     * the PDPTEs at CR3, which the entry checked (Intel SDM 325462-093 Vol.
     * 3C, 29.3.2.4).
     */
    if (x86_pae_paging(env->cr[0], env->cr[4], env->efer)) {
        if (vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_EPT) {
            for (int i = 0; i < 4; i++) {
                env->pdptrs[i] = x86_vmcs_read(env, VMCS_GUEST_PDPTE(i));
            }
            env->pdptrs_valid = true;
        } else {
            x86_load_pdptes(env);
        }
    }
    /*
     * An entry that injects ends active (Intel SDM 325462-093 Vol. 3C,
     * 29.7.2); one making an MTF VM exit pending does not inject (Intel SDM
     * 325462-093 Vol. 3C, 29.7). The HLT, shutdown, and wait-for-SIPI states
     * halt the processor, the last two noted for the events they block.
     */
    cs->halted = VMCS(GUEST_ACTIVITY) != VMX_ACTIVITY_ACTIVE &&
                 !vmx_injecting(env);
    env->vmx.inactive = cs->halted &&
                        VMCS(GUEST_ACTIVITY) != VMX_ACTIVITY_HLT ?
                        VMCS(GUEST_ACTIVITY) : 0;
    env->vmx.hlt_wake = false;
    env->vmx.exit_hlt = false;
}

/*
 * The event a VM entry injects (Intel SDM 325462-093 Vol. 3C, 29.6.1),
 * delivered through the guest's IDT as the processor delivers events:
 * software interrupts and exceptions return past an instruction of the
 * VM-entry instruction length.
 */
static void vmx_inject(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t info = VMCS(ENTRY_INTR_INFO);
    int vector = info & VMX_INTR_VECTOR_MASK;
    uint32_t type = (info & VMX_INTR_TYPE_MASK) >> VMX_INTR_TYPE_SHIFT;

    if (!(info & VMX_INTR_VALID)) {
        return;
    }
    /*
     * FRED event delivery of it saves the injected-event data, the guest's
     * blocking by STI, which ends, and the nested-exception bit (Intel SDM
     * 325462-093 Vol. 3C, 29.6.1.1).
     */
    if ((env->cr[4] & CR4_FRED_MASK) &&
        (type != VMX_INTR_TYPE_OTHER || vector)) {
        env->vmx.fred_inject = true;
        env->vmx.fred_inject_data = VMCS(INJECTED_EVENT_DATA);
        env->vmx.fred_inject_sti = VMCS(GUEST_INTERRUPTIBILITY) &
                                   VMX_BLOCKING_STI;
        env->fred_nested = info & VMX_INTR_NESTED;
    }
    switch (type) {
    case VMX_INTR_TYPE_EXT_INTR:
        /*
         * The vector UINV, for a guest in IA-32e mode with CR4.UINTR set,
         * makes user-interrupt notification processing instead, after
         * which the HLT state holds (Intel SDM 325462-093 Vol. 3C, 29.6.1).
         */
        if ((env->cr[4] & CR4_UINTR_MASK) && (env->hflags & HF_LMA_MASK) &&
            vector == x86_uintr_uinv(env)) {
            env->vmx.fred_inject = false;
            x86_uintr_process(env);
            cs->halted = VMCS(GUEST_ACTIVITY) == VMX_ACTIVITY_HLT;
            return;
        }
        do_interrupt_x86_hardirq(env, vector, 1);
        cs->exception_index = -1;
        return;
    case VMX_INTR_TYPE_NMI:
        if (VMCS(PIN_CONTROLS) & VMX_PIN_BASED_VIRTUAL_NMIS) {
            env->vmx.vnmi_blocked = true;
        } else {
            env->hflags2 |= HF2_NMI_MASK;
        }
        do_interrupt_x86_hardirq(env, EXCP02_NMI, 1);
        cs->exception_index = -1;
        return;
    case VMX_INTR_TYPE_HW_EXCEPTION:
        cs->exception_index = vector;
        env->error_code = VMCS(ENTRY_EXCEPTION_ERROR);
        env->vmx.inject_exception = true;
        env->vmx.inject_error = info & VMX_INTR_ERROR_VALID;
        env->exception_is_int = 0;
        env->exception_next_eip = -1;
        x86_exception_in_delivery(env, vector);
        break;
    case VMX_INTR_TYPE_OTHER:
        /* A pending MTF VM exit (Intel SDM 325462-093 Vol. 3C, 29.6.2). */
        if (!vector) {
            env->vmx.mtf_pending = true;
            cpu_set_interrupt(cs, CPU_INTERRUPT_VMX);
            return;
        }
        /* Else SYSCALL or SYSENTER, as INT n with their type. */
        /* fall through */
    default:
        env->vmx.soft_exception = type == VMX_INTR_TYPE_SW_INTR ? 0 : type;
        cs->exception_index = vector;
        env->error_code = 0;
        env->exception_is_int = 1;
        env->exception_next_eip = env->eip + VMCS(ENTRY_INSN_LEN);
        break;
    }
    cpu_loop_exit(cs);
}

/*
 * The pending debug exceptions of a VM entry that injects nothing, into an
 * activity state that takes them (Intel SDM 325462-093 Vol. 3C, 29.7.3):
 * valid with BS or the enabled-breakpoint bit, they raise a #DB at once
 * or, under a MOV SS shadow, at its end.
 */
static void vmx_entry_debug(CPUX86State *env)
{
    uint64_t pending = VMCS(GUEST_PENDING_DBG);
    uint32_t activity = VMCS(GUEST_ACTIVITY);

    if (vmx_injecting(env) || activity == VMX_ACTIVITY_SHUTDOWN ||
        activity == VMX_ACTIVITY_WAIT_SIPI ||
        !(pending & (DR6_BS | VMX_PENDING_DBG_ENABLED_BP))) {
        return;
    }
    env->vmx.db_held = pending & VMX_DB_BITS;
    cpu_set_interrupt(env_cpu(env), CPU_INTERRUPT_VMX);
}

/* A VM-entry failure loads the host state with the exit reason only. */
static void vmx_entry_failure(CPUX86State *env, uint32_t reason,
                              uint64_t qual)
{
    VMCS_SET(EXIT_REASON, reason | VMX_EXIT_ENTRY_FAILURE);
    VMCS_SET(EXIT_QUALIFICATION, qual);
    VMCS_SET(EXIT_INTR_INFO, 0);
    vmx_load_host(env);
    if (vmx_msr_area_load(env, VMCS(EXIT_MSR_LOAD_ADDR),
                          VMCS(EXIT_MSR_LOAD_COUNT))) {
        vmx_abort(env, 4);
    }
}

/*
 * The guest's translations at a VM entry: without VPIDs, none survive, nor the
 * host's (Intel SDM 325462-093 Vol. 3C, 29.3.2.5); with them, those TCG keeps
 * of a guest of the same VPID, EPTP, APIC-access address, and paging state
 * stay, in a set of guest mode's MMU indexes. A VPID of ~0, which none has,
 * stands for none.
 */
static void vmx_entry_tlb(CPUX86State *env)
{
    bool vpid = vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_VPID;
    X86GuestTLBTag tag = {
        .id = vpid ? VMCS(VPID) : ~0ULL,
        .pointer = vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_EPT ?
                   x86_vmcs_read(env, 0x201a) : 0,
        .apic = env->vmx.apic_access,
        .cr0 = env->cr[0],
        .cr3 = env->cr[3],
        .cr4 = env->cr[4],
        .efer = env->efer,
    };

    if (!vpid) {
        tlb_flush(env_cpu(env));
        x86_guest_tlb_forget(env);
    }
    x86_guest_tlb_enter(env, &tag, false);
}

/*
 * INVEPT and INVVPID (Intel SDM 325462-093 Vol. 3C, Chapter 33): TCG keeps
 * the translations of two guest contexts, which INVEPT drops with the
 * rest, and INVVPID from both sets of guest mode's MMU indexes.
 */
static bool vmx_inv_check(CPUX86State *env, uintptr_t ra)
{
    if ((env->hflags & HF_LMA_MASK) && !(env->hflags & HF_CS64_MASK)) {
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    }
    vmx_check_root(env, ra);
    return true;
}

void HELPER(invept)(CPUX86State *env, target_ulong ptr, target_ulong type,
                    int seg)
{
    uintptr_t ra = GETPC();
    uint64_t caps = env->features[FEAT_VMX_EPT_VPID_CAPS];
    uint64_t eptp;

    if (!(caps & MSR_VMX_EPT_INVEPT)) {
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    }
    vmx_inv_check(env, ra);
    if (!((type == 1 && (caps & MSR_VMX_EPT_INVEPT_SINGLE_CONTEXT)) ||
          (type == 2 && (caps & MSR_VMX_EPT_INVEPT_ALL_CONTEXT)))) {
        vmx_fail(env, VMXERR_INV_OPERAND);
        return;
    }
    vmx_check_operand(env, ptr, 16, seg, ra);
    eptp = cpu_ldq_le_data_ra(env, ptr, ra);
    if (type == 1 && !vmx_eptp_valid(env, eptp)) {
        vmx_fail(env, VMXERR_INV_OPERAND);
        return;
    }
    tlb_flush(env_cpu(env));
    x86_guest_tlb_forget(env);
    vmx_succeed(env);
}

void HELPER(invvpid)(CPUX86State *env, target_ulong ptr, target_ulong type,
                     int seg)
{
    uintptr_t ra = GETPC();
    uint64_t caps = env->features[FEAT_VMX_EPT_VPID_CAPS];
    uint64_t desc, addr;

    if (!(caps & MSR_VMX_EPT_INVVPID)) {
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    }
    vmx_inv_check(env, ra);
    if (type > 3 || !(caps & (MSR_VMX_EPT_INVVPID_SINGLE_ADDR << type))) {
        vmx_fail(env, VMXERR_INV_OPERAND);
        return;
    }
    vmx_check_operand(env, ptr, 16, seg, ra);
    desc = cpu_ldq_le_data_ra(env, ptr, ra);
    addr = cpu_ldq_le_data_ra(env, ptr + 8, ra);
    if ((desc >> 16) || (type != 2 && !(desc & 0xffff)) ||
        (type == 0 && !vmx_canonical(env, addr))) {
        vmx_fail(env, VMXERR_INV_OPERAND);
        return;
    }
    if (type == 0) {
        tlb_flush_page_by_mmuidx(env_cpu(env), addr, MMU_GUEST_IDX_MAP);
    } else {
        tlb_flush_by_mmuidx(env_cpu(env), MMU_GUEST_IDX_MAP);
    }
    vmx_succeed(env);
}

/*
 * VMLAUNCH and VMRESUME (Intel SDM 325462-093 Vol. 3C, Chapter 29): VMfail
 * for the checks of the controls and the host state, else the VM entry,
 * which may fail on the guest state or the MSRs it loads.
 */
void HELPER(vmlaunch)(CPUX86State *env, int resume, int next_eip_addend)
{
    CPUState *cs = env_cpu(env);
    uint32_t failed;
    int bad;

    vmx_check_root(env, GETPC());
    /* A shadow VMCS cannot be entered (Intel SDM 325462-093 Vol. 3C, 29.1). */
    if (env->vmx.vmcs_ptr == ~0ULL ||
        x86_ldl_phys(cs, env->vmx.vmcs_ptr) >> 31) {
        vmx_fail_invalid(env);
        goto vmfail;
    }
    if ((env->hflags & HF_INHIBIT_IRQ_MASK) && env->shadow_movss) {
        vmx_fail(env, VMXERR_ENTRY_MOV_SS);
        goto vmfail;
    }
    if (!resume && env->vmx.vmcs_launched) {
        vmx_fail(env, VMXERR_VMLAUNCH_NONCLEAR);
        goto vmfail;
    }
    if (resume && !env->vmx.vmcs_launched) {
        vmx_fail(env, VMXERR_VMRESUME_NONLAUNCHED);
        goto vmfail;
    }
    if (!vmx_controls_valid(env)) {
        vmx_fail(env, VMXERR_ENTRY_CONTROLS);
        goto vmfail;
    }
    if (!vmx_host_state_valid(env)) {
        vmx_fail(env, VMXERR_ENTRY_HOST_STATE);
        goto vmfail;
    }

    bad = vmx_guest_state_check(env);
    if (bad) {
        vmx_entry_failure(env, VMX_EXIT_INVALID_GUEST_STATE, bad - 1);
        return;
    }
    vmx_load_guest(env);
    env->vmx.nonroot = true;
    env->vmx.bus_lock = vmx_proc2(env) & VMX_SECONDARY_EXEC_BUS_LOCK_DETECTION;
    env->vmx.bus_lock_pending = false;
    if (env->vmx.bus_lock) {
        x86_bus_lock_watch(env);
    }
    env->monitor_armed = false;
    env->umonitor_armed = false;
    env->hflags |= HF_GUEST_MASK;
    if (vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_EPT) {
        env->hflags2 |= HF2_NPT_MASK;
    }
    env->vmx.apic_access =
        vmx_proc2(env) & VMX_SECONDARY_EXEC_VIRTUALIZE_APIC_ACCESSES ?
        VMCS(APIC_ACCESS_ADDR) : ~0ULL;
    vmx_entry_tlb(env);
    failed = vmx_msr_area_load(env, VMCS(ENTRY_MSR_LOAD_ADDR),
                               VMCS(ENTRY_MSR_LOAD_COUNT));
    if (failed) {
        env->vmx.nonroot = false;
        env->hflags &= ~(HF_GUEST_MASK | HF_TLB_SET_MASK);
        vmx_entry_failure(env, VMX_EXIT_MSR_LOADING, failed);
        return;
    }
    env->vmx.vmcs_launched = 1;
    env->vmx.mtf = VMCS(PROC_CONTROLS) & VMX_CPU_BASED_MONITOR_TRAP_FLAG;
    env->vmx.ple_loop = false;
    if (VMCS(PIN_CONTROLS) & VMX_PIN_BASED_VMX_PREEMPTION_TIMER) {
        vmx_timer_start(env);
    }
    if (VMCS(PROC_CONTROLS) & (VMX_CPU_BASED_VIRTUAL_INTR_PENDING |
                               VMX_CPU_BASED_VIRTUAL_NMI_PENDING)) {
        cpu_set_interrupt(cs, CPU_INTERRUPT_VMX);
    }
    if (env->vmx.init_pending) {
        env->vmx.init_pending = false;
        cpu_set_interrupt(cs, CPU_INTERRUPT_INIT);
    }
    vmx_entry_debug(env);
    /*
     * With "use TPR shadow" and "virtualize APIC accesses", a TPR
     * threshold above VTPR[7:4] exits once the entry and its injection are
     * done (Intel SDM 325462-093 Vol. 3C, 29.7.7).
     */
    if ((VMCS(PROC_CONTROLS) & VMX_CPU_BASED_TPR_SHADOW) &&
        env->vmx.apic_access != ~0ULL && vmx_tpr_below_threshold(env)) {
        env->vmx.tpr_exit_pending = true;
        cpu_set_interrupt(cs, CPU_INTERRUPT_VMX);
    }
    /*
     * With virtual-interrupt delivery, PPR virtualization and an
     * evaluation of pending virtual interrupts, whose delivery may follow
     * the entry and its injection at once (Intel SDM 325462-093 Vol. 3C,
     * 29.3.2.5 and 29.7.5).
     */
    if (vmx_proc2(env) & VMX_SECONDARY_EXEC_VIRTUAL_INTR_DELIVERY) {
        vmx_ppr_virtualize(env);
        vmx_vintr_evaluate(env);
    }
    /*
     * APIC-timer virtualization loads the guest deadline (Intel SDM
     * 325462-093 Vol. 3C, 29.3.2.5).
     */
    if (vmx_proc3(env) & VMX_TERTIARY_EXEC_APIC_TIMER_VIRT) {
        vmx_guest_deadline_set(env, VMCS(GUEST_DEADLINE));
    }
    vmx_inject(env);
    if (cs->halted) {
        cs->exception_index = EXCP_HLT;
        cpu_loop_exit(cs);
    }
    return;

vmfail:
    env->eip += next_eip_addend;
    env->cc_op = CC_OP_EFLAGS;
}

/*
 * The events of VMX non-root operation (Intel SDM 325462-093 Vol. 3C,
 * 27.6.1 and 27.6.2): external interrupts and NMIs exit regardless of
 * RFLAGS.IF and of NMI blocking where their exiting controls are set, as
 * Linux 7.3's KVM has it, but wait out STI and MOV SS shadows, which the
 * SDM leaves to the implementation (Intel SDM 325462-093 Vol. 3C, 28.4.1);
 * the interrupt and NMI windows exit once the guest could take one.
 */
int x86_vmx_pending_interrupt(const CPUX86State *env, int request)
{
    uint32_t pin = x86_vmcs_read((CPUX86State *)env, VMCS_PIN_CONTROLS);
    uint32_t proc = x86_vmcs_read((CPUX86State *)env, VMCS_PROC_CONTROLS);
    bool shadow = env->hflags & HF_INHIBIT_IRQ_MASK;

    if (request & CPU_INTERRUPT_POLL) {
        return CPU_INTERRUPT_POLL;
    }
    /*
     * The wait-for-SIPI state blocks all but SIPIs, which exit, and the
     * other states discard SIPIs; INIT signals exit from those, waking the
     * processor (Intel SDM 325462-093 Vol. 3C, 28.2 and 29.7.2).
     */
    if (env->vmx.inactive == VMX_ACTIVITY_WAIT_SIPI) {
        return request & CPU_INTERRUPT_SIPI;
    }
    /* Bus locks' VM exits come before INITs and SMIs. */
    if ((request & CPU_INTERRUPT_VMX) && env->vmx.bus_lock_pending) {
        return CPU_INTERRUPT_VMX;
    }
    if (request & CPU_INTERRUPT_INIT) {
        return CPU_INTERRUPT_INIT;
    }
    /*
     * The TPR-below-threshold VM exit after a VM entry comes before SMIs
     * (Intel SDM 325462-093 Vol. 3C, 29.7.7).
     */
    if ((request & CPU_INTERRUPT_VMX) && env->vmx.tpr_exit_pending) {
        return CPU_INTERRUPT_VMX;
    }
    if ((request & CPU_INTERRUPT_SMI) && !(env->hflags & HF_SMM_MASK)) {
        return CPU_INTERRUPT_SMI;
    }
    /*
     * The shutdown state blocks external and virtual interrupts, the
     * windows, and MTF VM exits, not NMIs, machine checks, or the
     * VMX-preemption timer (Intel SDM 325462-093 Vol. 3C, 28.5.1, 29.7.2,
     * 30.1, and 32.2.2).
     */
    if (env->vmx.inactive == VMX_ACTIVITY_SHUTDOWN) {
        if ((request & CPU_INTERRUPT_VMX) && vmx_timer_expired(env)) {
            return CPU_INTERRUPT_VMX;
        }
        if ((request & CPU_INTERRUPT_NMI) &&
            ((pin & VMX_PIN_BASED_NMI_EXITING) ||
             !(env->hflags2 & HF2_NMI_MASK))) {
            return CPU_INTERRUPT_NMI;
        }
        return request & CPU_INTERRUPT_MCE;
    }
    /*
     * MTF VM exits come after SMIs and INITs, before debug traps (Intel
     * SDM 325462-093 Vol. 3C, 28.5.2).
     */
    if ((request & CPU_INTERRUPT_VMX) && env->vmx.mtf_pending) {
        return CPU_INTERRUPT_VMX;
    }
    /* A held #DB has the priority of traps on the previous instruction. */
    if ((request & CPU_INTERRUPT_VMX) && env->vmx.db_held &&
        !(shadow && env->shadow_movss)) {
        return CPU_INTERRUPT_VMX;
    }
    /*
     * The VMX-preemption timer's exits come after debug traps, before the
     * NMI window and NMIs (Intel SDM 325462-093 Vol. 3C, 28.2).
     */
    if ((request & CPU_INTERRUPT_VMX) && vmx_timer_expired(env)) {
        return CPU_INTERRUPT_VMX;
    }
    /*
     * The NMI window goes before NMIs, the interrupt window before
     * external interrupts (Intel SDM 325462-093 Vol. 3C, 28.2).
     */
    if ((request & CPU_INTERRUPT_VMX) &&
        (proc & VMX_CPU_BASED_VIRTUAL_NMI_PENDING) &&
        !env->vmx.vnmi_blocked && !shadow) {
        return CPU_INTERRUPT_VMX;
    }
    if ((request & CPU_INTERRUPT_NMI) && !shadow &&
        ((pin & VMX_PIN_BASED_NMI_EXITING) ||
         !(env->hflags2 & HF2_NMI_MASK))) {
        return CPU_INTERRUPT_NMI;
    }
    if (request & CPU_INTERRUPT_MCE) {
        return CPU_INTERRUPT_MCE;
    }
    /*
     * Guest-timer events come before virtual interrupts and the interrupt
     * window (Intel SDM 325462-093 Vol. 3C, 28.5.10.2), which itself comes
     * before external interrupts (28.2), though 28.5.10.2 puts guest-timer
     * events below these.
     */
    if ((request & CPU_INTERRUPT_VMX) &&
        vmx_guest_timer_due((CPUX86State *)env)) {
        return CPU_INTERRUPT_VMX;
    }
    if ((request & CPU_INTERRUPT_VMX) &&
        (proc & VMX_CPU_BASED_VIRTUAL_INTR_PENDING) &&
        (env->eflags & IF_MASK) && !shadow) {
        return CPU_INTERRUPT_VMX;
    }
    /*
     * Virtual-interrupt delivery has the interrupt window's priority
     * (Intel SDM 325462-093 Vol. 3C, 32.2.2).
     */
    if ((request & CPU_INTERRUPT_VMX) && env->vmx.vintr_pending &&
        (env->eflags & IF_MASK) && !shadow) {
        return CPU_INTERRUPT_VMX;
    }
    if ((request & CPU_INTERRUPT_HARD) && !shadow &&
        ((pin & VMX_PIN_BASED_EXT_INTR_MASK) ||
         (env->eflags & IF_MASK))) {
        return CPU_INTERRUPT_HARD;
    }
    /*
     * User interrupts come just below external interrupts (Intel SDM
     * 325462-093 Vol. 3A, 9.4.2).
     */
    if ((request & CPU_INTERRUPT_UINTR) && x86_uintr_deliverable(env)) {
        return CPU_INTERRUPT_UINTR;
    }
    return 0;
}

/*
 * Takes the event x86_vmx_pending_interrupt() chose, where it exits;
 * false where the guest's IDT delivers it as usual.
 */
static bool vmx_take_interrupt(CPUX86State *env, int request)
{
    CPUState *cs = env_cpu(env);
    uint32_t pin = VMCS(PIN_CONTROLS);
    uint32_t proc = VMCS(PROC_CONTROLS);

    switch (request) {
    case CPU_INTERRUPT_SIPI:
        cpu_reset_interrupt(cs, CPU_INTERRUPT_SIPI);
        x86_vmx_exit(env, VMX_EXIT_SIPI,
                     apic_get_sipi_vector(env_archcpu(env)->apic_state), 0);
    case CPU_INTERRUPT_NMI: {
        uint32_t source;

        if (!(pin & VMX_PIN_BASED_NMI_EXITING)) {
            return false;
        }
        /* A second NMI stays pending behind this one. */
        if (env->nmi_second) {
            env->nmi_second = false;
        } else {
            cpu_reset_interrupt(cs, CPU_INTERRUPT_NMI);
        }
        /*
         * The exit takes the NMI, whose NMI-source bitmap it reports in the
         * exit qualification (Intel SDM 325462-093 Vol. 3C, 30.2.1).
         */
        source = qatomic_xchg(&env->nmi_source, 0);
        x86_vmx_exit_full(env, VMX_EXIT_EXCEPTION_NMI,
                          env->features[FEAT_7_1_EAX] & CPUID_7_1_EAX_NMI_SRC ?
                          source : 0,
                          EXCP02_NMI | VMX_INTR_VALID |
                          VMX_INTR_TYPE_NMI << VMX_INTR_TYPE_SHIFT, 0, 0);
    }
    case CPU_INTERRUPT_HARD:
        if (!(pin & VMX_PIN_BASED_EXT_INTR_MASK)) {
            return false;
        }
        if (VMCS(EXIT_CONTROLS) & VMX_VM_EXIT_ACK_INTR_ON_EXIT) {
            int intno;

            cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
            intno = cpu_get_pic_interrupt(env);
            if ((pin & VMX_PIN_BASED_POSTED_INTR) &&
                intno == (int)VMCS(PI_NOTIFICATION_VECTOR)) {
                vmx_posted_interrupts(env);
                /*
                 * Out of the HLT state, the processor goes back to it but
                 * for a virtual interrupt it can deliver (Intel SDM
                 * 325462-093 Vol. 3C, 32.6).
                 */
                if (env->vmx.exit_hlt && !(env->vmx.vintr_pending &&
                                           (env->eflags & IF_MASK))) {
                    env->vmx.exit_hlt = false;
                    cs->halted = 1;
                    cs->exception_index = EXCP_HLT;
                    cpu_loop_exit(cs);
                }
                env->vmx.exit_hlt = false;
                return true;
            }
            x86_vmx_exit_full(env, VMX_EXIT_EXTERNAL_INTERRUPT, 0,
                              intno | VMX_INTR_VALID, 0, 0);
        }
        x86_vmx_exit(env, VMX_EXIT_EXTERNAL_INTERRUPT, 0, 0);
    case CPU_INTERRUPT_VMX:
        if (env->vmx.bus_lock_pending) {
            x86_vmx_bus_lock_exit(env, 0);
        }
        /*
         * Right after the entry, the debug exceptions it left pending stay
         * so through the exits ahead of them (Intel SDM 325462-093 Vol. 3C,
         * 30.3.4).
         */
        if (env->vmx.db_held &&
            (env->vmx.tpr_exit_pending || env->vmx.mtf_pending)) {
            env->vmx.exit_pending_dbg = VMCS(GUEST_PENDING_DBG) &
                                        (VMX_DB_BITS |
                                         VMX_PENDING_DBG_ENABLED_BP);
        }
        if (env->vmx.tpr_exit_pending) {
            env->vmx.tpr_exit_pending = false;
            x86_vmx_exit(env, VMX_EXIT_TPR_BELOW_THRESHOLD, 0, 0);
        }
        if (env->vmx.mtf_pending) {
            env->vmx.mtf_pending = false;
            x86_vmx_exit(env, VMX_EXIT_MONITOR_TRAP_FLAG, 0, 0);
        }
        if (env->vmx.db_held && !((env->hflags & HF_INHIBIT_IRQ_MASK) &&
                                  env->shadow_movss)) {
            env->vmx.exit_hlt = false;
            raise_debug_exception(env, 0, 0);
        }
        if (vmx_timer_expired(env)) {
            x86_vmx_exit(env, VMX_EXIT_PREEMPTION_TIMER, 0, 0);
        }
        if ((proc & VMX_CPU_BASED_VIRTUAL_NMI_PENDING) &&
            !env->vmx.vnmi_blocked && !(env->hflags & HF_INHIBIT_IRQ_MASK)) {
            x86_vmx_exit(env, VMX_EXIT_NMI_WINDOW, 0, 0);
        }
        /*
         * A guest-timer event leaves the HLT state as it was but for a
         * virtual interrupt it can deliver; it wakes the processor from
         * MWAIT, TPAUSE, and UMWAIT (Intel SDM 325462-093 Vol. 3C,
         * 28.5.10.2).
         */
        if (vmx_guest_timer_due(env)) {
            vmx_guest_timer_event(env);
            if (env->vmx.exit_hlt && !(env->vmx.vintr_pending &&
                                       (env->eflags & IF_MASK))) {
                env->vmx.exit_hlt = false;
                cs->halted = 1;
                cs->exception_index = EXCP_HLT;
                cpu_loop_exit(cs);
            }
            env->vmx.exit_hlt = false;
            return true;
        }
        if (env->vmx.vintr_pending) {
            env->vmx.exit_hlt = false;
            vmx_vintr_deliver(env);
            return true;
        }
        x86_vmx_exit(env, VMX_EXIT_INTERRUPT_WINDOW, 0, 0);
    default:
        return false;
    }
}

/*
 * An event that exits directly out of an inactive state, which it woke the
 * processor from, leaves that state only once the exit completes, so the
 * exit saves it; one delivered as usual makes the processor active (Intel
 * SDM 325462-093 Vol. 3C, 30.1).
 */
bool x86_vmx_take_interrupt(CPUX86State *env, int request, bool woke)
{
    env->vmx.exit_hlt = woke;
    if (vmx_take_interrupt(env, request)) {
        return true;
    }
    env->vmx.exit_hlt = false;
    env->vmx.inactive = 0;
    return false;
}

bool x86_vmx_virtual_nmis(CPUX86State *env)
{
    return VMCS(PIN_CONTROLS) & VMX_PIN_BASED_VIRTUAL_NMIS;
}

/*
 * RDTSCP and RDPID need "enable RDTSCP" in non-root operation
 * (Intel SDM 325462-093 Vol. 3C, 28.3).
 */
bool x86_vmx_rdtscp_allowed(CPUX86State *env)
{
    return vmx_proc2(env) & VMX_SECONDARY_EXEC_RDTSCP;
}

/*
 * The TSC non-root operation reads, with "use TSC offsetting": scaled
 * first, with "use TSC scaling", by the TSC multiplier, a 16.48 fixed
 * point number (Intel SDM 325462-093 Vol. 3C, 27.6.5 and 28.3).
 */
uint64_t x86_vmx_tsc(CPUX86State *env, uint64_t tsc)
{
    uint64_t low, high;

    if (!(VMCS(PROC_CONTROLS) & VMX_CPU_BASED_USE_TSC_OFFSETING)) {
        return tsc;
    }
    if (vmx_proc2(env) & VMX_SECONDARY_EXEC_TSC_SCALING) {
        mulu64(&low, &high, tsc, VMCS(TSC_MULTIPLIER));
        tsc = high << 16 | low >> 48;
    }
    return tsc + VMCS(TSC_OFFSET);
}

/*
 * How long a wait of DELAY ticks of the TSC that non-root operation reads
 * lasts on the processor's TSC: with "use TSC offsetting" and "use TSC
 * scaling", DELAY shifted left by 48 and divided by the TSC multiplier
 * (Intel SDM 325462-093 Vol. 3C, 28.3).
 */
uint64_t x86_vmx_tsc_delay(CPUX86State *env, uint64_t delay)
{
    uint64_t low = delay << 48, high = delay >> 16;

    if (!(VMCS(PROC_CONTROLS) & VMX_CPU_BASED_USE_TSC_OFFSETING) ||
        !(vmx_proc2(env) & VMX_SECONDARY_EXEC_TSC_SCALING)) {
        return delay;
    }
    divu128(&low, &high, VMCS(TSC_MULTIPLIER));
    return high ? UINT64_MAX : low;
}

/*
 * With APIC-timer virtualization, RDMSR of IA32_TSC_DEADLINE reads the
 * guest-deadline shadow (Intel SDM 325462-093 Vol. 3C, 28.3).
 */
bool x86_vmx_tsc_deadline_rdmsr(CPUX86State *env, uint32_t msr,
                                uint64_t *val)
{
    if (msr != MSR_IA32_TSCDEADLINE ||
        !(vmx_proc3(env) & VMX_TERTIARY_EXEC_APIC_TIMER_VIRT)) {
        return false;
    }
    *val = VMCS(GUEST_DEADLINE_SHADOW);
    return true;
}

/*
 * With APIC-timer virtualization, WRMSR of IA32_TSC_DEADLINE writes the
 * guest-deadline shadow, leaving the APIC timer alone: 0 clears the guest
 * deadline; a deadline past the TSC that non-root operation reads arms it,
 * converted back through TSC offsetting and scaling, rounded up so that
 * the event comes no earlier; another has the guest-timer event's effect
 * at once (Intel SDM 325462-093 Vol. 3C, 28.3).
 */
bool x86_vmx_tsc_deadline_wrmsr(CPUX86State *env, uint32_t msr,
                                uint64_t val)
{
    uint64_t low, high, rem;

    if (msr != MSR_IA32_TSCDEADLINE ||
        !(vmx_proc3(env) & VMX_TERTIARY_EXEC_APIC_TIMER_VIRT)) {
        return false;
    }
    VMCS_SET(GUEST_DEADLINE_SHADOW, val);
    if (!val) {
        vmx_guest_deadline_set(env, 0);
    } else if (val > x86_vmx_tsc(env, vmx_host_tsc(env))) {
        if (VMCS(PROC_CONTROLS) & VMX_CPU_BASED_USE_TSC_OFFSETING) {
            val -= VMCS(TSC_OFFSET);
            if (vmx_proc2(env) & VMX_SECONDARY_EXEC_TSC_SCALING) {
                low = val << 48;
                high = val >> 16;
                rem = divu128(&low, &high, VMCS(TSC_MULTIPLIER));
                val = high ? UINT64_MAX : low + (rem != 0);
            }
        }
        vmx_guest_deadline_set(env, val ? val : 1);
    } else {
        vmx_guest_timer_event(env);
    }
    return true;
}

/*
 * UMONITOR, UMWAIT, and TPAUSE run in non-root operation with "enable user
 * wait and pause" (Intel SDM 325462-093 Vol. 3C, 28.3).
 */
bool x86_vmx_user_wait_enabled(CPUX86State *env)
{
    return vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_USER_WAIT_PAUSE;
}

/*
 * Whether "enable HLAT" has 4-level and 5-level paging translate ADDR with
 * HLAT paging, from HLATP: every address with an HLAT prefix size of 0,
 * else those with bit 63 set (Intel SDM 325462-093 Vol. 3A, 5.5.1 and
 * 5.5.3), where the largest prefix size, 1, is the only one defined.
 */
bool x86_vmx_hlat(CPUX86State *env, target_ulong addr, uint64_t *hlatp)
{
    if (!(vmx_proc3(env) & VMX_TERTIARY_EXEC_HLAT) ||
        (VMCS(HLAT_PREFIX_SIZE) && !((uint64_t)addr >> 63))) {
        return false;
    }
    *hlatp = VMCS(HLATP);
    return true;
}

/*
 * RDMSRLIST and WRMSRLIST run in non-root operation with "enable MSR-list
 * instructions" (Intel SDM 325462-093 Vol. 3C, 28.3).
 */
bool x86_vmx_msrlist_enabled(CPUX86State *env)
{
    return vmx_proc3(env) & VMX_TERTIARY_EXEC_MSR_LIST;
}

/*
 * Without "use MSR bitmaps", RDMSRLIST and WRMSRLIST exit before they use
 * their operands, with an exit qualification of 0 (Intel SDM 325462-093
 * Vol. 3C, 28.1.3 and 30.2.1).
 */
void x86_vmx_msrlist_exit(CPUX86State *env, bool write, uintptr_t ra)
{
    if (!(VMCS(PROC_CONTROLS) & VMX_CPU_BASED_USE_MSR_BITMAPS)) {
        x86_vmx_exit(env, write ? VMX_EXIT_WRMSRLIST : VMX_EXIT_RDMSRLIST, 0,
                     ra);
    }
}

/*
 * RDMSRLIST and WRMSRLIST exit at an MSR whose access the MSR bitmaps make
 * exit, with the MSR's address as the exit qualification, RCX's bit for it
 * left set, and, for WRMSRLIST, VAL, which it read, in the MSR-data field
 * (Intel SDM 325462-093 Vol. 3C, 28.1.3, 30.2.1, and 30.2.5).
 */
void x86_vmx_msrlist_msr_exit(CPUX86State *env, uint32_t msr, uint64_t val,
                              bool write, uintptr_t ra)
{
    if (vmx_msr_exits(env, msr, write)) {
        if (write) {
            VMCS_SET(MSR_DATA, val);
        }
        x86_vmx_exit(env, write ? VMX_EXIT_WRMSRLIST : VMX_EXIT_RDMSRLIST,
                     msr, ra);
    }
}

/*
 * The immediate forms of RDMSR and WRMSRNS exit where RDMSR and WRMSR do,
 * with their own exit reasons, the MSR's address as the exit
 * qualification, and their register in the instruction information and
 * the extended instruction information (Intel APX 355828-009, 6.49.2.1).
 */
void x86_vmx_msr_imm_exit(CPUX86State *env, uint32_t msr, int reg,
                          bool write, uintptr_t ra)
{
    if (vmx_msr_exits(env, msr, write)) {
        vmx_set_insn_info(env, (reg & 0xf) << 3, (uint64_t)reg << 16);
        x86_vmx_exit(env, write ? VMX_EXIT_WRMSRNS_IMM : VMX_EXIT_RDMSR_IMM,
                     msr, ra);
    }
}

/*
 * URDMSR and UWRMSR exit without "use MSR bitmaps", for addresses from
 * 2000H, and where the bitmap for low MSRs has the MSR's bit set, with the
 * MSR's address as the exit qualification and their data register in the
 * instruction information and the extended instruction information (Intel
 * SDM 325462-093 Vol. 3C, 28.1.3; Intel APX 355828-009, 6.68.2.1).
 */
void x86_vmx_user_msr_exit(CPUX86State *env, uint32_t msr, int reg,
                           bool write, uintptr_t ra)
{
    if (vmx_msr_exits(env, msr, write)) {
        vmx_set_insn_info(env, (reg & 0xf) << 3, (uint64_t)reg << 16);
        x86_vmx_exit(env, write ? VMX_EXIT_UWRMSR : VMX_EXIT_URDMSR, msr, ra);
    }
}

/*
 * With "RDTSC exiting" too, UMWAIT and TPAUSE exit, with their source
 * register in the instruction information (Intel SDM 325462-093 Vol. 3C,
 * 28.1.3 and Table 30-13).
 */
void x86_vmx_user_wait_exit(CPUX86State *env, uint32_t reason, int reg,
                            uintptr_t ra)
{
    if (VMCS(PROC_CONTROLS) & VMX_CPU_BASED_RDTSC_EXITING) {
        vmx_set_insn_info(env, (reg & 0xf) << 3, (uint64_t)reg << 16);
        x86_vmx_exit(env, reason, 0, ra);
    }
}

/*
 * RDRAND and RDSEED exit with "RDRAND exiting" and "RDSEED exiting", their
 * register and operand size in the instruction information (Intel SDM
 * 325462-093 Vol. 3C, 28.1.3 and Table 30-12); bit 31 of INFO tells RDSEED.
 */
void x86_vmx_rdrand(CPUX86State *env, uint32_t info, uintptr_t ra)
{
    bool seed = info >> 31;
    int reg = info & 0x1f, osize = (info >> 5) & 3;

    if (vmx_proc2(env) & (seed ? VMX_SECONDARY_EXEC_RDSEED_EXITING :
                                 VMX_SECONDARY_EXEC_RDRAND_EXITING)) {
        vmx_set_insn_info(env, (reg & 0xf) << 3 | osize << 11,
                          (uint64_t)reg << 16 | osize << 5);
        x86_vmx_exit(env, seed ? VMX_EXIT_RDSEED : VMX_EXIT_RDRAND, 0, ra);
    }
}

/*
 * XSAVES and XRSTORS need "enable XSAVES/XRSTORS" in non-root operation,
 * and exit where EDX:EAX, IA32_XSS, and the XSS-exiting bitmap share a
 * bit (Intel SDM 325462-093 Vol. 3C, 28.1.3 and 28.3), with the memory
 * operand in the instruction information (Intel SDM 325462-093 Vol. 3C,
 * Table 30-14). #UD, #NM, and the #GP of CPL > 0 come before the exit
 * and the operand's faults after it: Intel SDM 325462-093 Vol. 3C, 28.1.1
 * has #UD go first but does not name #NM, which Intel SDM 325462-093 Vol.
 * 3A, Table 7-2 counts with #UD as a fault of decoding, and which an Intel
 * processor raised first. The XSAVES and XRSTORS helpers raise the faults
 * this one leaves.
 */
void HELPER(vmx_xsaves)(CPUX86State *env, uint32_t reason, uint32_t info,
                        uint64_t eii, target_ulong disp, uint64_t rfbm)
{
    if (!env->vmx.nonroot || !(env->cr[4] & CR4_OSXSAVE_MASK)) {
        return;
    }
    if (!(vmx_proc2(env) & VMX_SECONDARY_EXEC_XSAVES)) {
        raise_exception_ra(env, EXCP06_ILLOP, GETPC());
    }
    if (env->cr[0] & CR0_TS_MASK) {
        raise_exception_ra(env, EXCP07_PREX, GETPC());
    }
    if (!(env->hflags & HF_CPL_MASK) &&
        (rfbm & env->xss & VMCS(XSS_EXIT_BITMAP))) {
        vmx_set_insn_info(env, info, eii);
        x86_vmx_exit(env, reason, disp, GETPC());
    }
}

/*
 * Descriptor-table exiting: LGDT, LIDT, SGDT, SIDT, LLDT, LTR, SLDT, and STR
 * exit with their instruction information and, for a memory operand, its
 * displacement as the exit qualification (Intel SDM 325462-093 Vol. 3C,
 * 28.1.3 and 30.2.1).
 */
void x86_vmx_desc_exit(CPUX86State *env, uint32_t type, uint32_t info,
                       uint64_t eii, target_ulong disp, uintptr_t ra)
{
    bool table = type == SVM_EXIT_IDTR_READ || type == SVM_EXIT_GDTR_READ ||
                 type == SVM_EXIT_IDTR_WRITE || type == SVM_EXIT_GDTR_WRITE;

    if (vmx_proc2(env) & VMX_SECONDARY_EXEC_DESC) {
        vmx_set_insn_info(env, info, eii);
        x86_vmx_exit(env, table ? VMX_EXIT_GDTR_IDTR : VMX_EXIT_LDTR_TR, disp,
                     ra);
    }
}

/*
 * INVPCID needs "enable INVPCID" in non-root operation, and exits with
 * "INVLPG exiting" (Intel SDM 325462-093 Vol. 3C, 28.1.3 and 28.3), with
 * INFO, its instruction information, and DISP, its displacement, as the
 * exit qualification (Intel SDM 325462-093 Vol. 3C, 30.2.1).
 */
void x86_vmx_invpcid(CPUX86State *env, uint32_t info, uint64_t eii,
                     target_ulong disp, uintptr_t ra)
{
    if (!(vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_INVPCID)) {
        raise_exception_ra(env, EXCP06_ILLOP, ra);
    }
    if (VMCS(PROC_CONTROLS) & VMX_CPU_BASED_INVLPG_EXITING) {
        vmx_set_insn_info(env, info, eii);
        x86_vmx_exit(env, VMX_EXIT_INVPCID, disp, ra);
    }
}

/*
 * VMCALL: exits in non-root operation, fails in VMX root operation
 * without the dual-monitor treatment (Intel SDM 325462-093 Vol. 3C,
 * Chapter 33, VMCALL).
 */
void HELPER(vmcall)(CPUX86State *env)
{
    if (env->coco.type == X86_COCO_TDX) {
        x86_tdx_vmcall(env, GETPC());
    }
    if (env->vmx.nonroot) {
        x86_vmx_exit(env, VMX_EXIT_VMCALL, 0, GETPC());
    }
    if (env->vmx.on && ((env->eflags & VM_MASK) ||
                        ((env->hflags & HF_LMA_MASK) &&
                         !(env->hflags & HF_CS64_MASK)))) {
        raise_exception_ra(env, EXCP06_ILLOP, GETPC());
    }
    vmx_check_root(env, GETPC());
    vmx_fail(env, VMXERR_VMCALL_ROOT);
}

/*
 * EPT (Intel SDM 325462-093 Vol. 3C, 31.3): guest-physical addresses
 * through the EPT paging structures EPTP names, 4 or 5 levels, with
 * 1 GiB and 2 MiB pages, execute-only translations, and accessed and
 * dirty flags where EPTP bit 6 enables them.
 */
#define VMCS_EPT_POINTER 0x201a
#define EPT_READ 1
#define EPT_WRITE 2
#define EPT_EXEC 4
#define EPT_LARGE (1ULL << 7)
#define EPT_EXEC_USER (1ULL << 10)
#define EPT_ACCESSED (1ULL << 8)
#define EPT_DIRTY (1ULL << 9)
#define EPT_SUPERVISOR_SHADOW_STACK (1ULL << 60)
#define EPT_SPP (1ULL << 61)
/* Verify guest paging and paging-write access (31.3.3.2). */
#define EPT_VERIFY_GUEST_PAGING (1ULL << 57)
#define EPT_PAGING_WRITE (1ULL << 58)
#define EPTP_AD (1ULL << 6)
#define EPTP_SUPERVISOR_SHADOW_STACK (1ULL << 7)
#define EPT_QUAL_SHADOW_STACK (1 << 13)
#define EPT_QUAL_SUPERVISOR_SHADOW_STACK (1 << 14)
#define VMX_EXIT_EPT_VIOLATION 48
#define VMX_EXIT_EPT_MISCONFIG 49
#define VMX_EXIT_PML_FULL 62
#define VMX_EXIT_SPP 66
/* SPP-related events (Intel SDM 325462-093 Vol. 3C, 31.3.4.2). */
#define VMX_SPP_MISCONFIG 1
#define VMX_SPP_MISS 2

/*
 * Whether guest paging-structure accesses need EPT walks of their own:
 * under "EPT paging-write control", whose paging writes the EPT TLB does not
 * tell apart, and for guest-paging verification, which needs their leaves'
 * paging-write bits (Intel SDM 325462-093 Vol. 3C, 31.3.3.2).
 */
bool x86_vmx_ept_gpt_direct(CPUX86State *env)
{
    return vmx_proc3(env) & (VMX_TERTIARY_EXEC_EPT_PAGING_WRITE |
                             VMX_TERTIARY_EXEC_GUEST_PAGING_VERIFY);
}

/* Guest-paging verification, which needs both controls (31.3.3.2). */
bool x86_vmx_guest_paging_verify(CPUX86State *env)
{
    uint64_t both = VMX_TERTIARY_EXEC_EPT_PAGING_WRITE |
                    VMX_TERTIARY_EXEC_GUEST_PAGING_VERIFY;

    return (vmx_proc3(env) & both) == both;
}

bool x86_vmx_ept_active(CPUX86State *env)
{
    return env->vmx.nonroot &&
           (vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_EPT);
}

/*
 * Under the mode-based execute control, EPT allows fetches from user-mode and
 * from supervisor-mode linear addresses apart (Intel SDM 325462-093 Vol. 3C,
 * 31.3.3.2): the translations of supervisor-mode ones go through the
 * supervisor nested index of the guest set (mmu_index_nested()).
 */
bool x86_vmx_ept_mbec(CPUX86State *env)
{
    return x86_vmx_ept_active(env) &&
           (vmx_proc2(env) & VMX_SECONDARY_EXEC_MODE_BASED_EPT_EXEC);
}

/*
 * Supervisor shadow-stack control: EPTP bit 7 has EPT allow supervisor
 * shadow-stack accesses apart from others (Intel SDM 325462-093 Vol. 3C,
 * 31.3.3.2), x86_vmx_ept_translate() walking for them with SHADOW_STACK.
 */
bool x86_vmx_ept_sss(CPUX86State *env)
{
    return x86_vmx_ept_active(env) &&
           (VMCS(EPT_POINTER) & EPTP_SUPERVISOR_SHADOW_STACK);
}

/*
 * What an EPT violation in the translation of a linear address tells of
 * it: whether it was a shadow-stack access, SHADOW_STACK, and as advanced
 * VM-exit information whether paging makes its page user-mode, read/write,
 * and execute-disable, from FLAGS, the paging-structure entries' U/S, R/W,
 * and XD combined (Intel SDM 325462-093 Vol. 3C, Table 30-7).
 */
void x86_vmx_ept_guest_page(CPUX86State *env, uint64_t flags,
                            bool shadow_stack)
{
    uint64_t caps = env->features[FEAT_VMX_EPT_VPID_CAPS];

    if (!x86_vmx_ept_active(env)) {
        return;
    }
    if (shadow_stack) {
        env->vmx.ept_qual |= EPT_QUAL_SHADOW_STACK;
    }
    if (caps & MSR_VMX_EPT_ADVANCED_VMEXIT_INFO) {
        env->vmx.ept_qual |= (flags & PG_USER_MASK ? 1 << 9 : 0) |
                             (flags & PG_RW_MASK ? 1 << 10 : 0) |
                             (flags & PG_NX_MASK ? 1 << 11 : 0);
    }
}

/* Guest paging-structure accesses are writes where EPT has A/D flags. */
bool x86_vmx_ept_ad(CPUX86State *env)
{
    return VMCS(EPT_POINTER) & EPTP_AD;
}

/*
 * An SMI records in the state-save area whether VMX non-root operation had
 * "enable EPT" set, with EPTP where it had (Intel SDM 325462-093 Vol. 3C,
 * 34.14.1): at FF04h and FF08h of the 64-bit area, which keeps AMD's
 * layout, where the places of Intel's, 7EE0H and 7ED8H, hold SVM's fields.
 */
void x86_vmx_smm_save_ept(CPUX86State *env, hwaddr sm_state)
{
    CPUState *cs = env_cpu(env);
    bool ept = x86_vmx_ept_active(env);

    if (!(env->features[FEAT_VMX_SECONDARY_CTLS] &
          VMX_SECONDARY_EXEC_ENABLE_EPT)) {
        return;
    }
    x86_stl_phys(cs, sm_state + 0x7f04, ept);
    if (ept) {
        x86_stq_phys(cs, sm_state + 0x7f08, VMCS(EPT_POINTER));
    }
}

/*
 * A debugger's translation of guest-physical GPA through EPT, which sets no
 * flag and exits for nothing: false where EPT does not map it; GPA itself
 * without EPT.
 */
bool x86_vmx_ept_debug(CPUX86State *env, uint64_t gpa, uint64_t *hpa)
{
    uint64_t eptp = VMCS(EPT_POINTER), table = eptp & PG_ADDRESS_MASK;
    uint64_t present = EPT_READ | EPT_WRITE | EPT_EXEC |
                       (x86_vmx_ept_mbec(env) ? EPT_EXEC_USER : 0);
    int level = ((eptp >> 3) & 7) + 1;

    if (!x86_vmx_ept_active(env)) {
        *hpa = gpa;
        return true;
    }
    for (;;) {
        int shift = 12 + 9 * (level - 1);
        uint64_t entry = x86_ldq_phys(env_cpu(env), table +
                                      ((gpa >> shift) & 0x1ff) * 8);

        if (!(entry & present)) {
            return false;
        }
        if (level == 1 || (level <= 3 && (entry & EPT_LARGE))) {
            uint64_t offset = MAKE_64BIT_MASK(0, shift);

            *hpa = (entry & PG_ADDRESS_MASK & ~offset) | (gpa & offset);
            return true;
        }
        table = entry & PG_ADDRESS_MASK;
        level--;
    }
}

/*
 * An EPTP a VM entry accepts (Intel SDM 325462-093 Vol. 3C, 29.2.1.1), with
 * bit 7, supervisor shadow-stack control, where IA32_VMX_EPT_VPID_CAP
 * reports it (Table 27-9).
 */
static bool vmx_eptp_valid(CPUX86State *env, uint64_t eptp)
{
    uint64_t caps = vmx_ept_caps(env);
    int type = eptp & 7, walk = ((eptp >> 3) & 7) + 1;

    /*
     * UC and WB, which IA32_VMX_EPT_VPID_CAP reports with EPT (Intel SDM
     * 325462-093 Vol. 3D, A.10).
     */
    if (type != 0 && type != 6) {
        return false;
    }
    if (!((walk == 4 && (caps & MSR_VMX_EPT_PAGE_WALK_LENGTH_4)) ||
          (walk == 5 && (caps & MSR_VMX_EPT_PAGE_WALK_LENGTH_5)))) {
        return false;
    }
    if (((eptp & EPTP_AD) && !(caps & MSR_VMX_EPT_AD_BITS)) ||
        ((eptp & EPTP_SUPERVISOR_SHADOW_STACK) &&
         !(caps & MSR_VMX_EPT_SUPERVISOR_SHADOW_STACK)) ||
        (eptp & 0xf00) || (eptp >> env_archcpu(env)->phys_bits)) {
        return false;
    }
    return true;
}

/*
 * VMFUNC: #UD outside non-root operation, without "enable VM functions",
 * or for a function past 63, and an exit for a function the VM-function
 * controls leave off. EPTP switching, function 0 and the only one TCG has,
 * loads the EPTP-list entry ECX selects, exiting for an index past the
 * list, an EPTP a VM entry would refuse, or one of another page-walk
 * length; the PDPTEs stay as they are (Intel SDM 325462-093 Vol. 3C,
 * 28.5.7). The set of guest mode's MMU indexes the guest uses is emptied.
 */
void HELPER(vmfunc)(CPUX86State *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t function = env->regs[R_EAX];
    uint32_t index = env->regs[R_ECX];
    uint64_t eptp;

    if (!env->vmx.nonroot ||
        !(vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_VMFUNC) ||
        function > 63) {
        raise_exception_ra(env, EXCP06_ILLOP, GETPC());
    }
    if (!(VMCS(VMFUNC_CONTROLS) >> function & 1) || index >= 512) {
        x86_vmx_exit(env, VMX_EXIT_VMFUNC, 0, GETPC());
    }
    eptp = x86_ldq_phys(cs, VMCS(EPTP_LIST_ADDR) + 8 * index);
    if (((eptp ^ VMCS(EPT_POINTER)) & (7 << 3)) ||
        !vmx_eptp_valid(env, eptp)) {
        x86_vmx_exit(env, VMX_EXIT_VMFUNC, 0, GETPC());
    }
    VMCS_SET(EPT_POINTER, eptp);
    /*
     * Where "EPT-violation #VE" exists, the EPTP index follows (Intel SDM
     * 325462-093 Vol. 3C, 28.5.7.3).
     */
    if (env->features[FEAT_VMX_SECONDARY_CTLS] &
        VMX_SECONDARY_EXEC_EPT_VIOLATION_VE) {
        VMCS_SET(EPTP_INDEX, index);
    }
    x86_guest_tlb_current(env)->pointer = eptp;
    tlb_flush_by_mmuidx(cs, x86_mmu_context_map(env) |
                            MMU_NESTED_SET_MAP(x86_guest_set(env)));
}

static bool ept_set_flags(CPUX86State *env, hwaddr addr, uint64_t old,
                          uint64_t new)
{
    CPUState *cs = env_cpu(env);
    hwaddr len = 8;
    uint64_t *p = address_space_map(cs->as, addr, &len, true,
                                    MEMTXATTRS_UNSPECIFIED);
    bool done;

    if (!p || len < 8) {
        if (p) {
            address_space_unmap(cs->as, p, len, false, 0);
        }
        x86_stq_phys(cs, addr, new);
        return true;
    }
    done = qatomic_cmpxchg__nocheck(p, cpu_to_le64(old), cpu_to_le64(new)) ==
           cpu_to_le64(old);
    address_space_unmap(cs->as, p, len, true, 8);
    return done;
}

/*
 * Page-modification logging: a dirty flag an EPT walk sets logs the 4-KByte
 * page of the guest-physical address at the PML index, which then counts down
 * (Intel SDM 325462-093 Vol. 3C, 31.3.6).
 */
static void ept_pml_log(CPUX86State *env, hwaddr gpa)
{
    uint64_t index = VMCS(PML_INDEX);

    x86_stq_phys(env_cpu(env), VMCS(PML_ADDR) + 8 * index, gpa & ~0xfffULL);
    VMCS_SET(PML_INDEX, (index - 1) & 0xffff);
}

/*
 * One translation: the host-physical address, protections, and page size, or
 * false with the EPT violation's qualification, or a misconfiguration, kept for
 * the exit (Intel SDM 325462-093 Vol. 3C, 31.3.3). Stores include, with A/D
 * flags, the guest's paging-structure accesses. Under page-modification
 * logging, a flag to set with the PML index past 511 makes a log-full event
 * instead, setting nothing (Intel SDM 325462-093 Vol. 3C, 31.3.6). Under the
 * mode-based execute control, bit 10 makes an entry present too, and allows
 * the fetches bit 2 then leaves to supervisor-mode linear addresses, those
 * from user-mode ones, a fetch being SUPERVISOR's or not (Intel SDM
 * 325462-093 Vol. 3C, 31.3.2 and 31.3.3.2). A supervisor shadow-stack
 * access under supervisor shadow-stack control, SHADOW_STACK, needs read
 * access in every entry, write access in those that reference tables, and
 * bit 60 in the one that maps the page, whose own write access it does not
 * need; the qualification of any violation under that control has the
 * latter's bit 60 (Intel SDM 325462-093 Vol. 3C, 31.3.3.2 and Table 30-7).
 */
/*
 * Whether the SPP vector of GPA's page allows a write to each 128-byte
 * sub-page that the access being translated writes there: bit 2S for
 * sub-page S (Intel SDM 325462-093 Vol. 3C, 31.3.4.2). The vector is found
 * from SPPTP through SPPL4, SPPL3, and SPPL2 entries, by GPA's bits 47:39,
 * 38:30, and 29:21, then bits 20:12; an entry without its valid bit is an
 * SPP miss, one with a reserved bit or a vector with an odd bit set an SPP
 * misconfiguration, which env->vmx.spp_event then holds.
 */
static bool vmx_spp_allows(CPUX86State *env, hwaddr gpa)
{
    CPUState *cs = env_cpu(env);
    uint64_t addr_mask = PG_ADDRESS_MASK &
                         MAKE_64BIT_MASK(0, env_archcpu(env)->phys_bits);
    hwaddr table = VMCS(SPPTP) & addr_mask;
    int offset = gpa & 0xfff, size = MAX(env->vmx.spp_size, 1);
    int last = (MIN(offset + size, 4096) - 1) >> 7;
    uint64_t entry;

    for (int shift = 39; shift >= 21; shift -= 9) {
        entry = x86_ldq_phys(cs, table + ((gpa >> shift) & 0x1ff) * 8);
        if (!(entry & 1)) {
            env->vmx.spp_event = VMX_SPP_MISS;
            return false;
        }
        if (entry & ~(addr_mask | 1)) {
            env->vmx.spp_event = VMX_SPP_MISCONFIG;
            return false;
        }
        table = entry & addr_mask;
    }
    entry = x86_ldq_phys(cs, table + ((gpa >> 12) & 0x1ff) * 8);
    if (entry & 0xaaaaaaaaaaaaaaaaULL) {
        env->vmx.spp_event = VMX_SPP_MISCONFIG;
        return false;
    }
    for (int sub = offset >> 7; sub <= last; sub++) {
        if (!(entry & (1ULL << (2 * sub)))) {
            return false;
        }
    }
    return true;
}

bool x86_vmx_ept_translate(CPUX86State *env, hwaddr gpa,
                           MMUAccessType access, bool supervisor,
                           bool shadow_stack, hwaddr *hpa, int *prot,
                           int *page_size, int *memtype)
{
    CPUState *cs = env_cpu(env);
    uint64_t eptp = VMCS(EPT_POINTER);
    uint64_t caps = env->features[FEAT_VMX_EPT_VPID_CAPS];
    uint64_t addr_mask = PG_ADDRESS_MASK &
                         MAKE_64BIT_MASK(0, env_archcpu(env)->phys_bits);
    bool ad = eptp & EPTP_AD;
    bool pml = ad && (vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_PML);
    bool mbec = vmx_proc2(env) & VMX_SECONDARY_EXEC_MODE_BASED_EPT_EXEC;
    int levels = ((eptp >> 3) & 7) + 1;
    hwaddr table = eptp & addr_mask;
    uint64_t present = mbec ? 7 | EPT_EXEC_USER : 7;
    uint64_t exec = mbec && !supervisor ? EPT_EXEC_USER : EPT_EXEC;
    uint64_t perms = present, tables = EPT_WRITE;
    uint64_t need, entry = 0;
    hwaddr entry_addr = 0;
    bool leaf = false, spp = false;
    int level, shift = 12;

    env->vmx.ept_misconfig = false;
    env->vmx.pml_full = false;
    env->vmx.spp_event = 0;
    need = access == MMU_DATA_STORE ? EPT_WRITE :
           access == MMU_INST_FETCH ? exec : EPT_READ;
    for (level = levels; level >= 1; level--) {
        bool large;

        shift = 12 + 9 * (level - 1);
        entry_addr = table + ((gpa >> shift) & 0x1ff) * 8;
    again:
        entry = x86_ldq_phys(cs, entry_addr);
        if (!(entry & present)) {
            goto violation;
        }
        large = (entry & EPT_LARGE) && level <= 3 && level >= 2;
        if ((entry & 3) == EPT_WRITE ||
            (!(entry & 3) && !(caps & MSR_VMX_EPT_EXECONLY)) ||
            (entry & ~addr_mask & MAKE_64BIT_MASK(12, 40)) ||
            (level >= 4 && (entry & 0xf8)) ||
            (level == 3 && large && !(caps & MSR_VMX_EPT_1GB)) ||
            (level == 2 && large && !(caps & MSR_VMX_EPT_2MB)) ||
            (!large && level > 1 && (entry & 0x78))) {
            goto misconfig;
        }
        if (large || level == 1) {
            int type = (entry >> 3) & 7;

            if (type == 2 || type == 3 || type == 7 ||
                (large && (entry & MAKE_64BIT_MASK(12, shift - 12)))) {
                goto misconfig;
            }
        }
        perms &= entry & present;
        if (ad && !(entry & EPT_ACCESSED)) {
            if (pml && VMCS(PML_INDEX) > 511) {
                goto pml_full;
            }
            if (!ept_set_flags(env, entry_addr, entry, entry | EPT_ACCESSED)) {
                goto again;
            }
            entry |= EPT_ACCESSED;
        }
        if (large || level == 1) {
            leaf = true;
            break;
        }
        tables &= entry;
        table = entry & addr_mask;
    }
    /*
     * Under "EPT paging-write control", a paging write needs bit 58 of the
     * leaf where it lacks write access, which the entries above it still
     * need (Intel SDM 325462-093 Vol. 3C, 31.3.3.2).
     */
    if (env->vmx.ept_paging_write && need == EPT_WRITE &&
        (vmx_proc3(env) & VMX_TERTIARY_EXEC_EPT_PAGING_WRITE) &&
        (perms & EPT_READ) && (tables & EPT_WRITE) &&
        (entry & EPT_PAGING_WRITE)) {
        perms |= EPT_WRITE;
    }
    /*
     * Sub-page write permissions: a data write that only EPT write access
     * keeps from a 4-KByte page whose EPT PTE has bit 61 set goes ahead
     * where the page's SPP vector allows each 128-byte sub-page it writes;
     * paging writes and guest paging-structure accesses under EPT A/D are
     * not eligible (Intel SDM 325462-093 Vol. 3C, 31.3.4.1). Such a page
     * is translated a sub-page at a time.
     */
    if (need == EPT_WRITE && !(perms & EPT_WRITE) && !shadow_stack &&
        !env->vmx.ept_paging_write && level == 1 && (entry & EPT_SPP) &&
        (vmx_proc2(env) & VMX_SECONDARY_EXEC_ENABLE_SPP)) {
        if (!vmx_spp_allows(env, gpa)) {
            if (env->vmx.spp_event) {
                return false;
            }
            goto violation;
        }
        perms |= EPT_WRITE;
        spp = true;
    }
    if (shadow_stack ? !(perms & EPT_READ) || !(tables & EPT_WRITE) ||
                       !(entry & EPT_SUPERVISOR_SHADOW_STACK)
                     : !(perms & need)) {
        goto violation;
    }
    if (ad && need == EPT_WRITE && !(entry & EPT_DIRTY)) {
        if (pml && VMCS(PML_INDEX) > 511) {
            goto pml_full;
        }
        if (!ept_set_flags(env, entry_addr, entry, entry | EPT_DIRTY)) {
            return x86_vmx_ept_translate(env, gpa, access, supervisor,
                                         shadow_stack, hpa, prot, page_size,
                                         memtype);
        }
        entry |= EPT_DIRTY;
        if (pml) {
            ept_pml_log(env, gpa);
        }
    }
    *page_size = 1 << shift;
    *hpa = (entry & addr_mask & ~(uint64_t)(*page_size - 1)) |
           (gpa & (*page_size - 1));
    if (spp) {
        *page_size = 128;
    }
    *prot = (perms & EPT_READ ? PAGE_READ : 0) |
            ((perms & exec) && !shadow_stack ? PAGE_EXEC : 0);
    /* Writes wait for the dirty flag where EPT keeps one. */
    if (((perms & EPT_WRITE) || shadow_stack) &&
        (!ad || (entry & EPT_DIRTY))) {
        *prot |= PAGE_WRITE;
    }
    /* The memory type in bits 5:3 and IPAT, bit 6, of the last entry. */
    if (memtype) {
        *memtype = (entry >> 3) & 0xf;
    }
    env->vmx.ept_leaf = entry;
    return true;

violation:
    /*
     * The entry not present, or the leaf, decides whether the violation is
     * convertible (Intel SDM 325462-093 Vol. 3C, 28.5.8.1).
     */
    env->vmx.ept_suppress_ve = entry >> 63;
    env->vmx.ept_qual = access == MMU_DATA_STORE ? 2 :
                        access == MMU_INST_FETCH ? 4 : 1;
    if (level < 1 || (entry & present)) {
        env->vmx.ept_qual |= (perms & entry & 7) << 3 |
                             (perms & entry & EPT_EXEC_USER ? 1 << 6 : 0);
    }
    if (leaf && (eptp & EPTP_SUPERVISOR_SHADOW_STACK) &&
        (entry & EPT_SUPERVISOR_SHADOW_STACK)) {
        env->vmx.ept_qual |= EPT_QUAL_SUPERVISOR_SHADOW_STACK;
    }
    return false;
misconfig:
    env->vmx.ept_misconfig = true;
    return false;
pml_full:
    env->vmx.pml_full = true;
    return false;
}

/*
 * A convertible EPT violation under "EPT-violation #VE" is a virtualization
 * exception instead, in protected mode, outside event delivery, where it
 * leaves no shadow stack prematurely busy and the information area's dword
 * at offset 4 is 0: the area takes what the VM exit would have saved, and
 * that dword becomes FFFFFFFFH (Intel SDM 325462-093 Vol. 3C, 28.5.8). TCG
 * has no Intel PT or PEBS, whose accesses would not convert.
 */
static void vmx_ept_ve(CPUX86State *env, hwaddr gpa, target_ulong linear,
                       uint64_t qual, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);
    hwaddr info = VMCS(VE_INFO_ADDR);

    if (!(vmx_proc2(env) & VMX_SECONDARY_EXEC_EPT_VIOLATION_VE) ||
        env->vmx.ept_suppress_ve || !(env->cr[0] & CR0_PE_MASK) ||
        (env->vmx.idt_vectoring_info & VMX_INTR_VALID) ||
        env->vmx.shstk_pushes || x86_ldl_phys(cs, info + 4)) {
        return;
    }
    x86_stl_phys(cs, info, VMX_EXIT_EPT_VIOLATION);
    x86_stl_phys(cs, info + 4, 0xffffffff);
    x86_stq_phys(cs, info + 8, qual);
    x86_stq_phys(cs, info + 16, linear);
    x86_stq_phys(cs, info + 24, gpa);
    x86_stw_phys(cs, info + 32, VMCS(EPTP_INDEX));
    raise_exception_ra(env, EXCP14_VE, ra);
}

/*
 * The exit of an EPT violation or misconfiguration, or of a page-modification
 * log-full event: the guest-physical address, and for a violation the linear
 * address, which final is whether the access was to (rather than for
 * translating) (Intel SDM 325462-093 Vol. 3C, Table 30-7).
 * A write to a guest paging structure, which all accesses to them are with EPT
 * A/D (Intel SDM 325462-093 Vol. 3C, Table 30-7, note 1) and flag updates are
 * without, also reads.
 */
G_NORETURN void x86_vmx_ept_exit(CPUX86State *env, hwaddr gpa,
                                 target_ulong linear, bool final,
                                 uintptr_t ra)
{
    uint64_t qual = env->vmx.ept_qual | 1 << 7 | (final ? 1 << 8 : 0) |
                    vmx_iret_unblocking(env, -1);

    VMCS_SET(GUEST_PHYS_ADDR, gpa);
    /*
     * Those that make a shadow stack prematurely busy, under "prematurely
     * busy shadow stack", give the linear address too (Intel SDM 325462-093
     * Vol. 3C, 30.2.1).
     */
    if (env->vmx.shstk_pushes &&
        (vmx_exit2(env) & VMX_VM_EXIT2_PREMATURELY_BUSY_SS)) {
        VMCS_SET(GUEST_LINEAR_ADDR, linear);
    }
    if (env->vmx.ept_misconfig) {
        x86_vmx_exit(env, VMX_EXIT_EPT_MISCONFIG, 0, ra);
    }
    if (env->vmx.pml_full) {
        x86_vmx_exit(env, VMX_EXIT_PML_FULL, vmx_iret_unblocking(env, -1),
                     ra);
    }
    /*
     * An SPP-related event, bit 11 of whose exit qualification tells a
     * miss from a misconfiguration (Intel SDM 325462-093 Vol. 3C, 30.2.1).
     */
    if (env->vmx.spp_event) {
        VMCS_SET(GUEST_LINEAR_ADDR, linear);
        x86_vmx_exit(env, VMX_EXIT_SPP,
                     (env->vmx.spp_event == VMX_SPP_MISS ? 1 << 11 : 0) |
                     vmx_iret_unblocking(env, -1), ra);
    }
    if (!final && (qual & 2)) {
        qual |= 1;
    }
    vmx_ept_ve(env, gpa, linear, qual, ra);
    VMCS_SET(GUEST_LINEAR_ADDR, linear);
    x86_vmx_exit(env, VMX_EXIT_EPT_VIOLATION, qual, ra);
}

/*
 * The exit of an EPT violation or misconfiguration, or of a page-modification
 * log-full event, as a MOV to CR loads the PDPTE registers, which has no
 * linear address (Intel SDM 325462-093 Vol. 3C, Table 30-7).
 */
G_NORETURN void x86_vmx_pdpte_exit(CPUX86State *env, hwaddr gpa,
                                   uintptr_t ra)
{
    VMCS_SET(GUEST_PHYS_ADDR, gpa);
    if (env->vmx.ept_misconfig) {
        x86_vmx_exit(env, VMX_EXIT_EPT_MISCONFIG, 0, ra);
    }
    if (env->vmx.pml_full) {
        x86_vmx_exit(env, VMX_EXIT_PML_FULL, 0, ra);
    }
    x86_vmx_exit(env, VMX_EXIT_EPT_VIOLATION, env->vmx.ept_qual, ra);
}
