/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A SEV-SNP guest that uses a page in a state that it never asked for, which
 * a host with implicit-conversion=off does not make up for: STRICT_CASE says
 * how.
 */
#include "sev-lib.h"

#define GHCB_MSR_REG_GPA    0x012
#define GHCB_MSR_HV_FT      0x080
#define GHCB_EXIT_JUMP_TABLE 0x80000005

/* The last page of the image, which ends at 4 GiB. */
#define IMAGE               0xfffff000

/* A page that the guest is launched with, so that it is private. */
static uint8_t own[4096] __attribute__((aligned(4096)));

/* volatile, for the access to be made */
static inline volatile uint32_t *at(uint64_t addr)
{
    /* volatile, as above */
    return (volatile uint32_t *)(uintptr_t)addr;
}

int main(void)
{
    uint64_t rax = SEV_FREE;

    (void)rax;
    sev_init();
    ml_printf("private page at %lx\n", (uint64_t)(uintptr_t)own);
#if STRICT_CASE == 0
    /* As it should be: the page state change comes first. */
    sev_check("taking a page", sev_page_state(SEV_FREE, false, true), 0);
    SEV_TRY("pvalidate", "+a"(rax) : "c"(0), "d"(1) : "cc", "memory");
    sev_check("validating it", (uint32_t)rax, 0);
    *at(SEV_FREE) = 1;
    sev_check("using it", *at(SEV_FREE), 1);
    return sev_errors != 0;
#elif STRICT_CASE == 6
    /* Page state changes that Table 9 of 56421 does not define. */
    sev_check("operation 5", sev_page_state_entry(SEV_FREE | 5ULL << 52),
              1ULL << 32 | 2);
    sev_check("operation 0", sev_page_state_entry(SEV_FREE), 1ULL << 32 | 2);
    sev_check("a reserved bit", sev_page_state_entry(SEV_FREE | 2ULL << 52 |
                                                     1ULL << 63),
              1ULL << 32 | 2);
    sev_check("PSMASH", sev_page_state_entry(0x200000 | 3ULL << 52 |
                                             1ULL << 56), 0);
    return sev_errors != 0;
#elif STRICT_CASE == 7
    sev_msr_protocol(1ULL << 12 | GHCB_MSR_HV_FT);
#elif STRICT_CASE == 8
    /* What Table 7 of 56421 does not have for SEV-SNP guests. */
    sev_check("setting an AP jump table",
              sev_event_bare(GHCB_EXIT_JUMP_TABLE, 0, SEV_FREE), 2);
    sev_check("why not", sev_event_info2(), 6);
    sev_check("asking for one",
              sev_event_bare(GHCB_EXIT_JUMP_TABLE, 1, 0), 2);
    return sev_errors != 0;
#elif STRICT_CASE == 1
    asm volatile("pvalidate" : "+a"(rax) : "c"(0), "d"(1) : "cc", "memory");
#elif STRICT_CASE == 2
    sev_map((uintptr_t)own, false);
    *at((uintptr_t)own) = 1;
#elif STRICT_CASE == 9
    /* The image that the guest is launched with is no exception. */
    sev_pt[SEV_FREE >> 12] = IMAGE | 3;
    asm volatile("invlpg (%0)" : : "r"((uint64_t)SEV_FREE) : "memory");
    (void)*at(SEV_FREE);
#elif STRICT_CASE == 3
    (void)*at(SEV_GHCB + 0x1000);
#elif STRICT_CASE == 4
    sev_msr_protocol((uintptr_t)own | GHCB_MSR_REG_GPA);
#elif STRICT_CASE == 5
    /* A GHCB that is shared, but was never registered. */
    sev_page_state(SEV_FREE, false, false);
    sev_wrmsr(MSR_SEV_GHCB, SEV_FREE);
    asm volatile("rep; vmmcall" : "+a"(rax) : : "memory");
#endif
    ml_printf("the host let it pass\n");
    return 1;
}
