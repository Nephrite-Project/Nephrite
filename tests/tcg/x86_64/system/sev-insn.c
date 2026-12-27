/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Which instructions are #VC in SEV-ES and SEV-SNP guests, with which exit
 * code as the error code (AMD64 Architecture Programmer's Manual Volume 2,
 * 24593 rev. 3.46, 15.35.5 and Appendix C), by what Linux 7.3's KVM intercepts.
 * MONITOR, MWAIT, and RDPRU are among them although CPUID does not have them.
 */
#include "sev-lib.h"

#define NONE                (-1ULL)

static uint8_t line[64] __attribute__((aligned(64)));

#define CHECK(what, code, insn, ...)                                    \
    do {                                                                \
        SEV_TRY(insn, __VA_ARGS__);                                     \
        sev_check(what, sev_exc.vector, (code) == NONE ? NONE : EXC_VC); \
        if ((code) != NONE) {                                           \
            sev_check("its error code", sev_exc.error, code);           \
        }                                                               \
    } while (0)

int main(void)
{
    uint64_t rax = (uintptr_t)line, rcx = 0, rdx = 0;

    sev_init();
    sev_check("CPUID's MONITOR", sev_cpuid(1, 2) & 1 << 3, 0);

    CHECK("RDPMC", 0x6f, "rdpmc", "=a"(rax), "=d"(rdx) : "c"(0));
    CHECK("CPUID", 0x72, "cpuid", "=a"(rax), "=c"(rcx), "=d"(rdx) : "0"(0)
          : "rbx");
    CHECK("INVD", 0x76, "invd", : : "memory");
    CHECK("PAUSE", NONE, "pause", : : "memory");
    CHECK("RDTSC", NONE, "rdtsc", "=a"(rax), "=d"(rdx));
    CHECK("INVLPGA", 0x7a, "invlpga %%rax, %%ecx", : "a"(line), "c"(0));
    CHECK("IN", 0x7b, "inb $0x80, %%al", "=a"(rax));
    CHECK("VMMCALL", 0x81, "vmmcall", "=a"(rax));
    CHECK("VMRUN", 0x80, "vmrun %%rax", : "a"(0));
    CHECK("VMLOAD", 0x82, "vmload %%rax", : "a"(0));
    CHECK("VMSAVE", 0x83, "vmsave %%rax", : "a"(0));
    CHECK("STGI", 0x84, "stgi", : : "memory");
    CHECK("CLGI", 0x85, "clgi", : : "memory");
    CHECK("SKINIT", 0x86, "skinit %%eax", : "a"(0));
    CHECK("WBINVD", 0x89, "wbinvd", : : "memory");
    CHECK("MONITOR", 0x8a, "monitor %%rax, %%ecx, %%edx",
          : "a"(line), "c"(0), "d"(0));
    CHECK("MWAIT", 0x8b, "mwait %%eax, %%ecx", : "a"(0), "c"(0));
    CHECK("MONITORX", 0x8a, "monitorx %%rax, %%ecx, %%edx",
          : "a"(line), "c"(0), "d"(0));
    CHECK("MWAITX", 0x8b, "mwaitx %%eax, %%ecx, %%ebx",
          : "a"(0), "b"(0), "c"(0));
    CHECK("RDPRU", 0x8e, "rdpru", "=a"(rax), "=d"(rdx) : "c"(0));
    CHECK("MOV from DR7", 0x27, "movq %%dr7, %0", "=r"(rax));
    CHECK("MOV to DR7", 0x37, "movq %0, %%dr7", : "r"(0x400ULL));
    CHECK("MOV to DR0", NONE, "movq %0, %%dr0", : "r"(0ULL));
    CHECK("MOV to CR3", NONE, "movq %%cr3, %0; movq %0, %%cr3", "=r"(rax));

    /*
     * INVLPGB and TLBSYNC are the guest's whatever CPUID says (Table B-1), up
     * to the 8 pages that the processor takes (PPR 55898 rev. 0.50). With F2
     * and F3, their opcodes are those of SEV-SNP's instructions (24594 rev.
     * 3.39), of which RMPUPDATE and PSMASH are the hypervisor's.
     */
    sev_check("CPUID's INVLPGB", sev_cpuid(0x80000008, 1) & 1 << 3, 0);
    CHECK("INVLPGB", NONE, "invlpgb", : "a"(0), "c"(7), "d"(0));
    CHECK("TLBSYNC", NONE, "tlbsync", : : "memory");
    SEV_TRY("invlpgb", : "a"(0), "c"(8), "d"(0));
    sev_check("INVLPGB of 9 pages", sev_exc.vector, EXC_GP);
    SEV_TRY(".byte 0xf2, 0x0f, 0x01, 0xfe", : "a"(0), "c"(0), "d"(0));
    sev_check("RMPUPDATE", sev_exc.vector, EXC_UD);
    SEV_TRY(".byte 0xf3, 0x0f, 0x01, 0xff", : "a"(0) : "memory");
    sev_check("PSMASH", sev_exc.vector, EXC_UD);
    return sev_errors != 0;
}
