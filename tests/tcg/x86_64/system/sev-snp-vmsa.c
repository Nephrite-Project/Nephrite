/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A SEV-SNP guest that starts an AP from a VMSA of its own (SEV-ES
 * Guest-Hypervisor Communication Block Standardization, 56421 rev. 2.04,
 * 4.1.9). VMSA_BREAK, where it is defined, spoils the VMSA in a way that VMRUN
 * refuses (AMD64 Architecture Programmer's Manual Volume 2, 24593 rev. 3.46,
 * 15.5.1).
 */
#include "sev-lib.h"

#define EXIT_AP_CREATION    0x80000013
#define AP_CREATE           1

#define EFER_LME            (1 << 8)
#define EFER_LMA            (1 << 10)
#define EFER_SVME           (1 << 12)

/* The VMSA's fields, by quadword (Table B-4). */
#define VMSA_ES             (0x000 / 8)
#define VMSA_CS             (0x010 / 8)
#define VMSA_SS             (0x020 / 8)
#define VMSA_DS             (0x030 / 8)
#define VMSA_TR             (0x090 / 8)
#define VMSA_U_CET          (0x0c0 / 8)
#define VMSA_EFER           (0x0d0 / 8)
#define VMSA_CR4            (0x148 / 8)
#define VMSA_CR3            (0x150 / 8)
#define VMSA_CR0            (0x158 / 8)
#define VMSA_DR7            (0x160 / 8)
#define VMSA_DR6            (0x168 / 8)
#define VMSA_RFLAGS         (0x170 / 8)
#define VMSA_RIP            (0x178 / 8)
#define VMSA_RSP            (0x1d8 / 8)
#define VMSA_G_PAT          (0x268 / 8)
#define VMSA_FEATURES       (0x3b0 / 8)
#define VMSA_XCR0           (0x3e8 / 8)
#define VMSA_MXCSR          (0x408 / 8)

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint8_t ap_stack[4096] __attribute__((aligned(16)));
/* volatile, as the AP sets it */
static volatile uint32_t ap_ran;

static void ap_main(void)
{
    ap_ran = 1;
    for (;;) {
        asm volatile("hlt");
    }
}

static void segment(int field, uint16_t selector, uint16_t attrib)
{
    vmsa[field] = selector | (uint64_t)attrib << 16 | 0xffffffffULL << 32;
}

static uint64_t cr(int which)
{
    uint64_t val;

    if (which == 0) {
        asm volatile("movq %%cr0, %0" : "=r"(val));
    } else if (which == 3) {
        asm volatile("movq %%cr3, %0" : "=r"(val));
    } else {
        asm volatile("movq %%cr4, %0" : "=r"(val));
    }
    return val;
}

int main(void)
{
    uint64_t rax = (uintptr_t)vmsa;

    sev_init();
    segment(VMSA_ES, 16, 0xc93);
    segment(VMSA_CS, 24, 0xa9b);
    segment(VMSA_SS, 16, 0xc93);
    segment(VMSA_DS, 16, 0xc93);
    segment(VMSA_TR, 0, 0x8b);
    vmsa[VMSA_EFER] = EFER_SVME | EFER_LMA | EFER_LME;
    vmsa[VMSA_CR0] = cr(0);
    vmsa[VMSA_CR3] = cr(3);
    vmsa[VMSA_CR4] = cr(4);
    vmsa[VMSA_DR6] = 0xffff0ff0;
    vmsa[VMSA_DR7] = 0x400;
    vmsa[VMSA_RFLAGS] = 2;
    vmsa[VMSA_RIP] = (uintptr_t)ap_main;
    vmsa[VMSA_RSP] = (uintptr_t)ap_stack + sizeof(ap_stack) - 8;
    vmsa[VMSA_G_PAT] = 0x0007040600070406;
    vmsa[VMSA_FEATURES] = 1;
    vmsa[VMSA_XCR0] = 1;
    /* The tag word is the upper half's lower word, the control word next. */
    vmsa[VMSA_MXCSR] = 0x1f80 | 0xffffULL << 32;
    vmsa[VMSA_MXCSR + 1] = 0x37f;
#ifdef VMSA_BREAK
    VMSA_BREAK;
#endif

    /* RMPADJUST makes the page a VMSA, for VMPL1 without permissions. */
    SEV_TRY(".byte 0xf3, 0x0f, 0x01, 0xfe",
            "+a"(rax) : "c"(0), "d"(1 | 1 << 16) : "cc", "memory");
    sev_check("RMPADJUST", (uint32_t)rax, 0);
    sev_check("creating the AP",
              (uint32_t)sev_event(EXIT_AP_CREATION, 1ULL << 32 | AP_CREATE,
                                  (uintptr_t)vmsa, 1), 0);
    for (uint64_t i = 0; i < 2000000000 && !ap_ran; i++) {
        asm volatile("pause");
    }
    sev_check("the AP", ap_ran, 1);
    return sev_errors != 0;
}
