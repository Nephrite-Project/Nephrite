/*
 * TDCALL's leaves that ask the TDX module itself (Intel TDX Module
 * Application Binary Interface Reference Specification 348551-009, 5.6), with
 * the status codes of Intel's "TDX Module ABI Definitions" of November 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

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

static void attestation(void)
{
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
}

int main(void)
{
    info();
    attestation();
    return 0;
}
