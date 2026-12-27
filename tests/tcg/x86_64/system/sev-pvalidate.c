/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * PVALIDATE does nothing in a SEV or SEV-ES guest on a processor that has
 * SEV-SNP, and says so in CF (AMD64 Architecture Programmer's Manual Volume 3,
 * 24594 rev. 3.39, PVALIDATE); RMPADJUST is #UD there. In a SEV-SNP guest, CF
 * is clear where the page's state changed.
 */
#include "sev-lib.h"

#define FLAG_CF     1

int main(void)
{
    uint64_t rax = SEV_FREE, flags = 0;
    bool snp;

    sev_init();
    snp = sev_rdmsr(MSR_SEV_STATUS) & SEV_STATUS_SNP;

    SEV_TRY("pvalidate\n\t"
            "pushfq\n\t"
            "popq %1",
            "+a"(rax), "=r"(flags) : "c"(0), "d"(1) : "cc", "memory");
    sev_check("PVALIDATE's exception", sev_exc.vector, -1);
    sev_check("its result", (uint32_t)rax, 0);
    sev_check("its CF", flags & FLAG_CF, snp ? 0 : FLAG_CF);

    rax = SEV_FREE;
    SEV_TRY(".byte 0xf3, 0x0f, 0x01, 0xfe",
            "+a"(rax) : "c"(0), "d"(1) : "cc", "memory");
    sev_check("RMPADJUST's exception", sev_exc.vector, snp ? -1 : EXC_UD);
    return sev_errors != 0;
}
