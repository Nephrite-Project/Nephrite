/*
 * TDCALL's leaves that ask the TDX module itself (Intel TDX Module
 * Application Binary Interface Reference Specification 348551-009, 5.6), with
 * the status codes of Intel's "TDX Module ABI Definitions" of November 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

#define FIELD_ID_INCORRECT      0xc0000c0000000000ULL
#define FIELD_NOT_WRITABLE      0xc0000c0100000000ULL
#define FIELD_NOT_READABLE      0xc0000c0200000000ULL
#define FIELD_VALUE_NOT_VALID   0xc0000c0300000000ULL
#define FIELD_LOCKED            0xc0000c0900000000ULL
#define FIRST_FIELD_ID          0x00000c0b00000000ULL
#define FIELD_SKIP              0x00000c0c00000000ULL
#define INVALID_CPUSVN          0xc000100000000000ULL
#define INVALID_REPORTMACSTRUCT 0xc000100100000000ULL

#define MD_NUM_PKGS             0x0000000200000000ULL
#define MD_TDX_FEATURES0        0x0a00000300000008ULL
#define MD_NUM_L2_VMS           0x9010000100000005ULL
#define MD_ATTRIBUTES           0x1110000300000000ULL
#define MD_NOTIFY_ENABLES       0x9110000300000010ULL
#define MD_RTMR                 0x1310000300000040ULL
#define MD_VCPU_INDEX           0xa020000200000002ULL
#define MD_CPUID_USER_VE        0xa020000000000008ULL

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

/* What a #VE handler asks for (348549-009, 11.14). */
static void veinfo(void)
{
    struct tdcall_regs r = { .rax = TDG_VP_VEINFO_GET };

    /* No information is there. */
    tdcall(&r);
    check("VEINFO.GET without a #VE", r.rax, 0xc000070400000000);
    check("its RCX", r.rcx, 0);

    TRY("hlt");
    check_ve("HLT", EXIT_HLT, VE_NON_CONFIG_PARAVIRT);

    /* A second #VE before the first one's information is read is #DF. */
    trap_keep_ve = true;
    TRY("hlt");
    check("the first #VE", trap.vector, VEC_VE);
    TRY("hlt");
    check("the second #VE", trap.vector, VEC_DF);
    trap_keep_ve = false;
    r = (struct tdcall_regs) { .rax = TDG_VP_VEINFO_GET };
    tdcall(&r);
    check("VEINFO.GET", r.rax, 0);
    /* Version 0 has no category. */
    check("VEINFO.GET's RCX", r.rcx, EXIT_HLT);
    r = (struct tdcall_regs) { .rax = TDG_VP_VEINFO_GET | 3 << 16 };
    tdcall(&r);
    check("VEINFO.GET, version 3", r.rax, TDX_OPERAND_INVALID | OPERAND_RAX);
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

/* All fields of a scope, by the identifier of the next one. */
static unsigned int walk(uint64_t leaf)
{
    uint64_t id = -1, last = 0;
    unsigned int n = 0;

    check("the first field", call(leaf, 0, id, 0, 0), FIRST_FIELD_ID);
    for (id = regs.rdx; id != -1 && n < 1000; id = regs.rdx, n++) {
        uint64_t order = id & 0x3f00000000ffffff;

        if (n && order <= last) {
            check("the order of the fields", order, last + 1);
            break;
        }
        last = order;
        call(leaf, 0, id, 0, 0);
        if (regs.rax != FIELD_SKIP) {
            check("a field", regs.rax, 0);
        }
    }
    return n;
}

static void metadata(void)
{
    uint64_t val, rtmr[6];
    uint64_t *list = (uint64_t *)page;

    check("SYS.RD", call(TDG_SYS_RD, 0, MD_TDX_FEATURES0, 0, 0), 0);
    /* Enhanced metadata, #VE reduction, topology, but no migration. */
    check("TDX_FEATURES0", regs.r8 & 0x601500c7, 0x60150080);
    check("SYS.RD of the host's", call(TDG_SYS_RD, 0, MD_NUM_PKGS, 0, 0),
          FIELD_NOT_READABLE);
    check("its RDX", regs.rdx, -1);
    check("its R8", regs.r8, 0);
    check("SYS.RD of no field", call(TDG_SYS_RD, 0, 0x7000000000, 0, 0),
          FIELD_ID_INCORRECT);
    walk(TDG_SYS_RD);
    walk(TDG_VM_RD | 1 << 16);
    walk(TDG_VP_RD);

    check("VM.RD, RCX", call(TDG_VM_RD, 1, MD_ATTRIBUTES, 0, 0),
          TDX_OPERAND_INVALID | OPERAND_RCX);
    check("VM.RD, version 2", call(TDG_VM_RD | 2 << 16, 0, MD_ATTRIBUTES, 0,
                                   0), TDX_OPERAND_INVALID | OPERAND_RAX);
    call(TDG_VM_RD, 0, MD_ATTRIBUTES, 0, 0);
    check("version 0 leaves RDX", regs.rdx, MD_ATTRIBUTES);
    /* The size, the context, and bit 63 of an identifier are ignored. */
    check("VM.RD", vm_rd(MD_NUM_L2_VMS ^ 1ULL << 63 ^ 1ULL << 32, &val), 0);
    check("the number of L2 VMs", val, 0);
    check("VM.RD, a sequence", vm_rd(MD_ATTRIBUTES | 1ULL << 34, &val),
          FIELD_ID_INCORRECT);
    /* KVM's TDs have no RBP in TDG.VP.VMCALL, and #VE as SEPT_VE_DISABLE. */
    check("CONFIG_FLAGS", vm_rd(MD_CONFIG_FLAGS, &val), 0);
    check("CONFIG_FLAGS", val, 4 | shared_bit >> 51);

    check("VM.WR of ATTRIBUTES", vm_wr(MD_ATTRIBUTES, 0, -1),
          FIELD_NOT_WRITABLE);
    check("VM.WR, a reserved bit", vm_wr(MD_TD_CTLS, 1 << 5, 1 << 5),
          FIELD_VALUE_NOT_VALID);
    vm_rd(MD_TD_CTLS, &val);
    check("PENDING_VE_DISABLE", val, 1);
    check("without FLEXIBLE_PENDING_VE", vm_wr(MD_TD_CTLS, 0, 1),
          FIELD_VALUE_NOT_VALID);
    check("without sealing", vm_wr(MD_TD_CTLS, 1 << 4, 1 << 4),
          FIELD_VALUE_NOT_VALID);
    check("NOTIFY_ENABLES", vm_wr(MD_NOTIFY_ENABLES, 1, 1), 0);
    vm_rd(MD_NOTIFY_ENABLES, &val);
    check("NOTIFY_ENABLES", val, 1);
    check("less #VE", vm_wr(MD_TD_CTLS, TD_CTLS_REDUCE_VE, TD_CTLS_REDUCE_VE),
          0);
    vm_rd(MD_TD_CTLS, &val);
    check("what REDUCE_VE implies", val, 0xf);

    check("VP.RD", call(TDG_VP_RD, 0, MD_VCPU_INDEX, 0, 0), 0);
    check("the vCPU's index", regs.r8, 0);
    check("VP.WR", call(TDG_VP_WR, 0, MD_CPUID_USER_VE, 1, -1), 0);
    call(TDG_VP_RD, 0, MD_CPUID_USER_VE, 0, 0);
    check("CPUID_USER_VE", regs.r8, 1);

    /* A list: its header, and the sequences' headers and values. */
    check("SYS.RDALL, shared", call(TDG_SYS_RDALL, 0, (uintptr_t)page |
                                    shared_bit, -1, 0),
          TDX_OPERAND_INVALID | OPERAND_RDX);
    check("SYS.RDALL, alignment", call(TDG_SYS_RDALL, 0, (uintptr_t)page + 8,
                                       -1, 0),
          TDX_OPERAND_INVALID | OPERAND_RDX);
    check("SYS.RDALL", call(TDG_SYS_RDALL, 0, (uintptr_t)page, -1, 0), 0);
    check("the next field", regs.r8, -1);
    check("the list's size", list[0] & 0xffff, 4096);
    val = 0;
    for (unsigned int i = 1, n = list[0] >> 16 & 0xffff; n; n--) {
        if ((list[i] & 0x3f00000000ffffff) ==
            (MD_TDX_FEATURES0 & 0x3f00000000ffffff)) {
            val = list[i + 1];
        }
        i += 1 + ((list[i] >> 34 & 15) + 1) * ((list[i] >> 38 & 511) + 1);
    }
    call(TDG_SYS_RD, 0, MD_TDX_FEATURES0, 0, 0);
    check("TDX_FEATURES0 in the list", val, regs.r8);

    /* The RTMRs are there, too, as the last report has them. */
    for (int i = 0; i < 6; i++) {
        vm_rd(MD_RTMR + 12 + i, &rtmr[i]);
        check("RTMR2", rtmr[i], ((uint64_t *)(report + 512 + 208 + 96))[i]);
    }

    check("LOCK", vm_wr(MD_TD_CTLS, 1ULL << 63, 1ULL << 63), 0);
    check("TD_CTLS, locked", vm_wr(MD_TD_CTLS, 0, TD_CTLS_REDUCE_VE),
          FIELD_LOCKED);
    check("FEATURE_PARAVIRT_CTRL, locked", vm_wr(MD_FEATURE_PARAVIRT, 1, 1),
          FIELD_LOCKED);
}

int main(void)
{
    info();
    leaves();
    veinfo();
    attestation();
    metadata();
    return 0;
}
