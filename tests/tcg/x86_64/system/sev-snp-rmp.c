/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * PVALIDATE and RMPQUERY in a SEV-SNP guest (AMD64 Architecture Programmer's
 * Manual Volume 3, 24594 rev. 3.39).
 */
#include "sev-lib.h"

#define RMP_SUCCESS         0
#define RMP_FAIL_INPUT      1
#define RMP_FAIL_PERMISSION 2

/* A 2 MiB page that is nothing else's. */
#define HUGE_PAGE           0x400000

#define FLAG_CF             1
#define FLAG_ZF             (1 << 6)

/* The CPUID page (SEV-SNP ABI 56860 rev. 1.60, 7.1). */
static uint32_t cpuid_page_eax(uint32_t leaf)
{
    const uint32_t *page = (const uint32_t *)(uintptr_t)SEV_CPUID;

    for (uint32_t i = 0; i < page[0]; i++) {
        const uint32_t *entry = page + 4 + i * 12;

        if (entry[0] == leaf) {
            return entry[6];
        }
    }
    return 0;
}

static uint64_t pvalidate(uint64_t addr, bool huge, bool valid,
                          uint64_t *flags)
{
    uint64_t rax = addr;

    SEV_TRY("pvalidate\n\t"
            "pushfq\n\t"
            "popq %1",
            "+a"(rax), "=r"(*flags) : "c"(huge), "d"(valid) : "cc", "memory");
    return (uint32_t)rax;
}

static uint64_t rmpquery(uint64_t addr, uint64_t vmpl, uint64_t *rdx,
                         uint64_t *rcx)
{
    uint64_t rax = addr;

    *rdx = vmpl;
    *rcx = -1;
    SEV_TRY(".byte 0xf3, 0x0f, 0x01, 0xfd",
            "+a"(rax), "+d"(*rdx), "+c"(*rcx) : : "cc", "memory");
    return (uint32_t)rax;
}

int main(void)
{
    uint64_t flags, rdx, rcx;

    sev_init();

    sev_check("PVALIDATE of a page",
              pvalidate(SEV_FREE, false, true, &flags), RMP_SUCCESS);
    sev_check("its flags", flags & (FLAG_CF | FLAG_ZF), FLAG_ZF);
    pvalidate(SEV_FREE, false, true, &flags);
    sev_check("its flags the second time", flags & (FLAG_CF | FLAG_ZF),
              FLAG_CF | FLAG_ZF);
    sev_check("PVALIDATE of 2 MiB that are not aligned",
              pvalidate(HUGE_PAGE + 0x1000, true, true, &flags),
              RMP_FAIL_INPUT);

    /* Assigned as one page of 2 MiB, and validated as one. */
    sev_check("sharing 2 MiB", sev_page_state(HUGE_PAGE, true, false), 0);
    sev_check("taking them back", sev_page_state(HUGE_PAGE, true, true), 0);
    sev_check("PVALIDATE of 2 MiB",
              pvalidate(HUGE_PAGE, true, true, &flags), RMP_SUCCESS);

    rmpquery(HUGE_PAGE, 1, &rdx, &rcx);
    if (!(cpuid_page_eax(0x8000001f) & (1 << 6))) {
        sev_check("RMPQUERY without its CPUID bit", sev_exc.vector, EXC_UD);
        return sev_errors != 0;
    }
    sev_check("RMPQUERY's exception", sev_exc.vector, -1);
    sev_check("RMPQUERY of 2 MiB: the page's size", rcx, 1);
    rmpquery(HUGE_PAGE + 0x1000, 1, &rdx, &rcx);
    sev_check("RMPQUERY within 2 MiB: the page's size", rcx, 1);
    sev_check("RMPQUERY of the own VMPL", rmpquery(HUGE_PAGE, 0, &rdx, &rcx),
              RMP_FAIL_PERMISSION);
    return sev_errors != 0;
}
