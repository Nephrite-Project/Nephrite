/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Which MSRs a SEV-ES or SEV-SNP guest reaches itself, and which are #VC, as
 * Linux 7.3's KVM has it.
 */
#include "sev-lib.h"

#define VC_MSR              0x7c
#define TSC_AUX_VIRT        (1 << 9)

static uint64_t read_vector(uint32_t msr)
{
    uint32_t lo, hi;

    SEV_TRY("rdmsr", "=a"(lo), "=d"(hi) : "c"(msr));
    return sev_exc.vector;
}

int main(void)
{
    sev_init();

    sev_check("SEV_STATUS", read_vector(MSR_SEV_STATUS), -1);
    sev_check("EFER", read_vector(0xc0000080), -1);
    sev_check("PAT", read_vector(0x277), -1);
    sev_check("APIC_BASE", read_vector(0x1b), EXC_VC);
    sev_check("its error code", sev_exc.error, VC_MSR);

    /* Swapped by the processor only with TscAuxVirtualization. */
    if (sev_cpuid(0x8000001f, 0) & TSC_AUX_VIRT) {
        sev_check("TSC_AUX", read_vector(0xc0000103), -1);
    } else {
        sev_check("TSC_AUX without its bit", read_vector(0xc0000103), EXC_VC);
        sev_check("its error code", sev_exc.error, VC_MSR);
    }
    return sev_errors != 0;
}
