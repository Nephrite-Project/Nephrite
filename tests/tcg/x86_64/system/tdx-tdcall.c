/*
 * TDCALL's leaves that ask the TDX module itself (Intel TDX Module
 * Application Binary Interface Reference Specification 348551-009, 5.6), with
 * the status codes of Intel's "TDX Module ABI Definitions" of November 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

#define INVALID_CPUSVN          0xc000100000000000ULL
#define INVALID_REPORTMACSTRUCT 0xc000100100000000ULL

static uint8_t page[4096] __attribute__((aligned(4096)));
static uint8_t report[1024] __attribute__((aligned(1024)));

/* The leaf with RCX, RDX, R8, and R9: RAX. */
static struct tdcall_regs regs;

static uint64_t call(uint64_t leaf, uint64_t rcx, uint64_t rdx, uint64_t r8,
                     uint64_t r9)
{
    regs = (struct tdcall_regs) {
        .rax = leaf, .rcx = rcx, .rdx = rdx, .r8 = r8, .r9 = r9,
    };
    tdcall(&regs);
    return regs.rax;
}

static void info(void)
{
    check("VP.INFO, version 1", call(TDG_VP_INFO | 1 << 16, 0, 0, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RAX);
    check("VP.INFO, reserved bits", call(TDG_VP_INFO | 1 << 24, 0, 0, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RAX);
    check("VP.INFO", call(TDG_VP_INFO, 0, 0, 0, 0), 0);
    check("the GPA width", 1ULL << (regs.rcx - 1), shared_bit);
    check("VP.INFO's R10", regs.r10, 1);
}

static void leaves(void)
{
    static const uint8_t absent[] = {
        13, 18, 20, 21, 28, 29, 30, 31, 32, 33, 64, 74, 255,
    };

    for (size_t i = 0; i < sizeof(absent); i++) {
        if (!check("an absent leaf", call(absent[i], 0, 0, 0, 0),
                   TDX_OPERAND_INVALID | OPERAND_RAX)) {
            ml_printf("  %d\n", absent[i]);
        }
    }
    check("CPUIDVE.SET, reserved bits", call(TDG_VP_CPUIDVE_SET, 4, 0, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);

    /* The module knows of L2 VMs, but this TD has none. */
    check("VP.ENTER", call(TDG_VP_ENTER, 1ULL << 52, (uintptr_t)page, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
    check("VP.INVEPT of an L2 VM", call(TDG_VP_INVEPT, 2, 0, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
    check("VP.INVEPT", call(TDG_VP_INVEPT, 0, 0, 0, 0), 0);
    check("VP.INVGLA", call(TDG_VP_INVGLA, 1ULL << 52, 0, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
}

static void attestation(void)
{
    check("RTMR.EXTEND, shared", call(TDG_MR_RTMR_EXTEND, (uintptr_t)page |
                                      shared_bit, 2, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
    check("RTMR.EXTEND, index", call(TDG_MR_RTMR_EXTEND, (uintptr_t)page, 4,
                                     0, 0),
          TDX_OPERAND_INVALID | OPERAND_RDX);
    check("RTMR.EXTEND", call(TDG_MR_RTMR_EXTEND, (uintptr_t)page, 2, 0, 0),
          0);
    check("TDG.MR.REPORT, version 1",
          call(TDG_MR_REPORT | 1 << 16, (uintptr_t)report, (uintptr_t)page, 0,
               1280), TDX_OPERAND_INVALID | OPERAND_RAX);
    check("TDG.MR.REPORT", call(TDG_MR_REPORT, (uintptr_t)report,
                                (uintptr_t)page, 0, 0), 0);
    check("VERIFYREPORT", call(TDG_MR_VERIFYREPORT, (uintptr_t)report, 0, 0,
                               0), 0);
    check("VERIFYREPORT, shared", call(TDG_MR_VERIFYREPORT,
                                       (uintptr_t)report | shared_bit, 0, 0,
                                       0), TDX_OPERAND_INVALID | OPERAND_RCX);
    report[0x80] ^= 1;
    check("VERIFYREPORT, changed", call(TDG_MR_VERIFYREPORT,
                                        (uintptr_t)report, 0, 0, 0),
          INVALID_REPORTMACSTRUCT);
    report[0x10] ^= 1;
    check("VERIFYREPORT, CPUSVN", call(TDG_MR_VERIFYREPORT, (uintptr_t)report,
                                       0, 0, 0), INVALID_CPUSVN);
}

int main(void)
{
    info();
    leaves();
    attestation();
    return 0;
}
