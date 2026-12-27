/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the hypervisor cannot emulate for a SEV guest, whose instructions,
 * page tables, and memory it cannot read: INS and OUTS, which end in #UD, and
 * string instructions with a device, which end in #PF, as with Linux 7.3's KVM
 * (svm_check_emulate_instruction() and emulator_can_use_gpa()).
 */
#include "sev-lib.h"

#define PORT                0x80
#define APIC_LDR            0xfee000d0ULL

int main(void)
{
    static uint32_t buf[4];
    uint64_t rdi, rsi, rcx;
    uint32_t val;

    sev_init();
    SEV_TRY("outb %%al, %1", : "a"(0), "Nd"((uint16_t)PORT));
    sev_check("OUT", sev_exc.vector, -1);
    rsi = (uintptr_t)buf;
    SEV_TRY("outsb", "+S"(rsi) : "d"(PORT) : "memory");
    sev_check("OUTS", sev_exc.vector, EXC_UD);
    rdi = (uintptr_t)buf;
    rcx = 4;
    SEV_TRY("rep insb", "+D"(rdi), "+c"(rcx) : "d"(PORT) : "memory");
    sev_check("REP INS", sev_exc.vector, EXC_UD);

    SEV_TRY("movl %1, %0", "=m"(*(uint32_t *)APIC_LDR) : "r"(1U << 24));
    sev_check("MOV to a device", sev_exc.vector, -1);
    SEV_TRY("movl %1, %0", "=r"(val) : "m"(*(uint32_t *)APIC_LDR));
    sev_check("MOV from a device", sev_exc.vector, -1);
    sev_check("its value", val, 1U << 24);
    rdi = APIC_LDR;
    SEV_TRY("stosl", "+D"(rdi) : "a"(2U << 24) : "memory");
    sev_check("STOS", sev_exc.vector, -1);
    rdi = APIC_LDR;
    rcx = 1;
    SEV_TRY("rep stosl", "+D"(rdi), "+c"(rcx) : "a"(4U << 24) : "memory");
    sev_check("REP STOS to a device", sev_exc.vector, EXC_PF);
    sev_check("its error code", sev_exc.error, 2);
    sev_check("its address", sev_exc.cr2, APIC_LDR);
    rsi = APIC_LDR;
    rdi = (uintptr_t)buf;
    SEV_TRY("movsl", "+S"(rsi), "+D"(rdi) : : "memory");
    sev_check("MOVS from a device", sev_exc.vector, EXC_PF);
    SEV_TRY("movl %1, %0", "=r"(val) : "m"(*(uint32_t *)APIC_LDR));
    sev_check("what STOS wrote", val, 2U << 24);

    /* Memory is not the hypervisor's to emulate. */
    rdi = (uintptr_t)buf;
    rcx = 4;
    SEV_TRY("rep stosl", "+D"(rdi), "+c"(rcx) : "a"(5) : "memory");
    sev_check("REP STOS to memory", sev_exc.vector, -1);
    sev_check("what it wrote", buf[3], 5);
    return sev_errors != 0;
}
