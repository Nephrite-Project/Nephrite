/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A SEV-SNP guest whose first vCPU is launched from a VMSA in its memory, as
 * an IGVM file can have it (SEV Secure Nested Paging Firmware ABI, 56860 rev.
 * 1.60, 8.18.2.2): once another VMPL runs, the registers are there. It does so
 * again after a reset, which a byte in the CMOS RAM remembers.
 */
#include "sev-lib.h"

#define EXIT_IOIO           0x7b
#define IOIO_IN             (1 << 0)
#define IOIO_SIZE_8         (1 << 4)
#define EXIT_RUN_VMPL       0x80000018
#define GHCB_MSR_RUN_VMPL   0x016

#define PORT_CMOS_INDEX     0x70
#define PORT_CMOS_DATA      0x71
#define PORT_RESET          0xcf9
/* A byte that nothing uses, and what it is set to. */
#define CMOS_RESET          0x2a
#define CMOS_WAS_RESET      0xa5

/* Where igvm-guest.py puts it, and the features that it has there. */
#define LAUNCH_VMSA         ((const uint64_t *)0x10000)
#define LAUNCH_FEATURES     (1 | 1 << 5)

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint8_t stack[4096] __attribute__((aligned(16)));
/* volatile, as VMPL1 writes it */
static volatile uint32_t ran;

static void out(uint16_t port, uint8_t val)
{
    sev_event(EXIT_IOIO, (uint64_t)port << 16 | IOIO_SIZE_8, 0, val);
}

static uint8_t in(uint16_t port)
{
    uint64_t regs[4] = { 0 };

    sev_event_regs(EXIT_IOIO, (uint64_t)port << 16 | IOIO_SIZE_8 | IOIO_IN, 0,
                   regs);
    return regs[0];
}

static void __attribute__((noreturn)) vmpl1_main(void)
{
    ran = 1;
    sev_wrmsr(MSR_SEV_GHCB, GHCB_MSR_RUN_VMPL);
    asm volatile("rep; vmmcall" : : : "memory");
    for (;;) {
        asm volatile("hlt");
    }
}

int main(void)
{
    uint64_t cr3;

    sev_init();
    sev_vmsa_init(vmsa, vmpl1_main, stack + sizeof(stack));
    vmsa[VMSA_VMPL] |= 1 << 16;
    for (uint64_t page = 0x20000; page < 0x60000; page += 0x1000) {
        if (page != (uintptr_t)vmsa) {
            sev_rmpadjust(page, 1, RMP_RWX);
        }
    }
    sev_check("RMPADJUST", sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);
    sev_check("RIP in the launch's VMSA", LAUNCH_VMSA[VMSA_RIP], 0xfff0);
    sev_check("a VMSA for VMPL1", sev_ap_create(vmsa, 0, 1), 0);
    sev_check("running it", sev_event(EXIT_RUN_VMPL, 1, 0, 0), 0);
    sev_check("it ran", ran, 1);

    asm volatile("movq %%cr3, %0" : "=r"(cr3));
    sev_check("the exit code in the launch's VMSA", LAUNCH_VMSA[VMSA_EXITCODE],
              0x403);
    sev_check("its CR3", LAUNCH_VMSA[VMSA_CR3], cr3);
    sev_check("RIP after a VMGEXIT",
              *(uint32_t *)(LAUNCH_VMSA[VMSA_RIP] - 4), 0xd9010ff3);
    sev_check("the features", sev_rdmsr(MSR_SEV_STATUS) >> 2, LAUNCH_FEATURES);

    out(PORT_CMOS_INDEX, CMOS_RESET);
    if (!sev_errors && in(PORT_CMOS_DATA) != CMOS_WAS_RESET) {
        out(PORT_CMOS_DATA, CMOS_WAS_RESET);
        out(PORT_RESET, 2);
        out(PORT_RESET, 6);
        for (;;) {
            asm volatile("hlt");
        }
    }
    return sev_errors != 0;
}
