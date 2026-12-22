/*
 * The instructions and control registers that a TD cannot use, or that are
 * #VE to it (Intel TDX Module Base Architecture Specification 348549-009,
 * 11.7, 11.9, and 11.27)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

#define CR0_NE          (1ULL << 5)
#define CR0_NW          (1ULL << 29)
#define CR0_CD          (1ULL << 30)
#define CR0_PG          (1ULL << 31)
#define CR4_MCE         (1ULL << 6)
#define CR4_VMXE        (1ULL << 13)
#define CR4_SMXE        (1ULL << 14)

#define CHECK_VE(insn, reason, len, ...)                                    \
    do {                                                                    \
        TRY(insn, __VA_ARGS__);                                             \
        check_ve(insn, reason, VE_NON_CONFIG_PARAVIRT);                     \
        check(insn ", length", (uint32_t)trap.ve.r10, len);                 \
    } while (0)

#define CHECK_FAULT(insn, vec, ...)                                         \
    do {                                                                    \
        TRY(insn, __VA_ARGS__);                                             \
        check(insn, trap.vector, vec);                                      \
    } while (0)

static uint64_t cr0(void)
{
    uint64_t val;

    asm volatile("mov %%cr0, %0" : "=r"(val));
    return val;
}

static uint64_t cr4(void)
{
    uint64_t val;

    asm volatile("mov %%cr4, %0" : "=r"(val));
    return val;
}

static int set_cr0(uint64_t val)
{
    TRY("mov %0, %%cr0", : : "b"(val) : "memory");
    return trap.vector;
}

static int set_cr4(uint64_t val)
{
    TRY("mov %0, %%cr4", : : "S"(val) : "memory");
    return trap.vector;
}

static void check_cr_ve(const char *what, uint32_t category, unsigned int cr,
                        unsigned int gpr)
{
    if (check_ve(what, EXIT_CR, category)) {
        /* Intel SDM 325462-093 Vol. 3C, Table 30-3. */
        check(what, trap.ve.rdx, cr | gpr << 8);
    }
}

static void instructions(void)
{
    uint8_t buf[4] = { 0 };

    CHECK_VE("hlt", EXIT_HLT, 1);
    CHECK_VE("wbinvd", EXIT_WBINVD, 2);
    CHECK_VE("wbnoinvd", EXIT_WBINVD, 3);
    CHECK_VE("invd", EXIT_INVD, 2);
    CHECK_VE("vmcall", EXIT_VMCALL, 3);

    /* Intel SDM 325462-093 Vol. 3C, Table 30-5. */
    CHECK_VE("outw %%ax, %%dx", EXIT_IO, 2, : : "d"(0x1234), "a"(0));
    check("OUT's qualification", trap.ve.rdx, 0x12340001);
    CHECK_VE("inb $0x61, %%al", EXIT_IO, 2, : : : "rax");
    check("IN's qualification", trap.ve.rdx, 0x610048);
    CHECK_VE("rep insb", EXIT_IO, 2, : : "d"(0x80), "D"(buf), "c"(1));
    check("INS's qualification", trap.ve.rdx, 0x800038);
    check("INS's linear address", trap.ve.r8, (uintptr_t)buf);
    check("INS's information", trap.ve.r10 >> 32, 2 << 7);
    CHECK_VE("outsl", EXIT_IO, 1, : : "d"(0x80), "S"(buf));
    check("OUTS's qualification", trap.ve.rdx, 0x800013);
    check("OUTS's linear address", trap.ve.r8, (uintptr_t)buf);
    check("OUTS's information", trap.ve.r10 >> 32, 3 << 15 | 2 << 7);

    CHECK_FAULT("vmxoff", VEC_UD);
    CHECK_FAULT("vmlaunch", VEC_UD);
    CHECK_FAULT("rsm", VEC_UD);
    CHECK_FAULT("getsec", VEC_UD, : : "a"(0));
    CHECK_FAULT("encls", VEC_UD, : : "a"(0));
    CHECK_FAULT("pconfig", VEC_UD, : : "a"(0));
    CHECK_FAULT(".byte 0x66, 0x0f, 0x01, 0xcf # seamcall", VEC_UD);
    CHECK_FAULT(".byte 0x66, 0x0f, 0x01, 0xcd # seamret", VEC_UD);
    CHECK_FAULT(".byte 0x66, 0x0f, 0x01, 0xce # seamops", VEC_UD);
    CHECK_FAULT("monitor", VEC_UD, : : "a"(buf), "c"(0), "d"(0));
    CHECK_FAULT("mwait", VEC_UD, : : "a"(0), "c"(0));
    CHECK_FAULT("rdpmc", VEC_GP, : : "c"(0) : "rax", "rdx");
    CHECK_FAULT(".byte 0xf0, 0x66, 0x0f, 0x01, 0xcc # lock tdcall", VEC_UD,
                : : "a"(TDG_VP_INFO));
}

static void control_registers(void)
{
    uint64_t old = cr0();

    /* What the architecture refuses is #GP(0), before what TDX does. */
    check("CR0, PE cleared alone", set_cr0(old & ~1ULL), VEC_GP);
    check("CR0, NW without CD", set_cr0(old | CR0_NW), VEC_GP);
    check("CR0, bit 32", set_cr0(old | 1ULL << 32), VEC_GP);
    set_cr0(old | CR0_CD);
    check_cr_ve("CR0.CD", VE_UNSUPPORTED_FEATURE, 0, 3);
    set_cr0(old & ~CR0_NE);
    check_cr_ve("CR0.NE", VE_UNSUPPORTED_FEATURE, 0, 3);
    check("CR0", cr0(), old);

    old = cr4();
    set_cr4(old | CR4_VMXE);
    check_cr_ve("CR4.VMXE", VE_UNSUPPORTED_FEATURE, 4, 6);
    set_cr4(old | CR4_SMXE);
    check_cr_ve("CR4.SMXE", VE_UNSUPPORTED_FEATURE, 4, 6);
    check("CR4, reserved", set_cr4(old | CR4_VMXE | 1 << 15), VEC_GP);
    set_cr4(old & ~CR4_MCE);
    check_cr_ve("CR4.MCE", VE_CONFIG_PARAVIRT, 4, 6);
    check("less #VE", vm_wr(MD_TD_CTLS, TD_CTLS_REDUCE_VE, TD_CTLS_REDUCE_VE),
          0);
    check("CR4.MCE cleared", set_cr4(old & ~CR4_MCE), -1);
    check("CR4.MCE set", set_cr4(old), VEC_GP);
    check("the MCA back", vm_wr(MD_FEATURE_PARAVIRT, 1 << 3, 1 << 3), 0);
    check("CR4.MCE set with the MCA", set_cr4(old), -1);
    check("CR4", cr4(), old);
}

int main(void)
{
    instructions();
    control_registers();
    return 0;
}
