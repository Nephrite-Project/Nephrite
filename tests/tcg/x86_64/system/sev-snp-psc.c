/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Page state changes of several pages (GHCB 56421 rev. 2.04, 4.1.6), by a
 * hypervisor that does them at once, or where PSC_DEBUG is 1, by one with
 * page-state-debug=on, which comes back before it is done and tells of pages
 * that are in the requested state already.
 */
#include "sev-lib.h"

#define PRIVATE             (1ULL << 52)
#define SHARED              (2ULL << 52)
#define HUGE                (1ULL << 56)
#define UNCHANGED           (3ULL << 32 | 1)
#define SIZE_MISMATCH       6

#define FIRST               0x200000
#define SECOND              0x400000

static uint64_t entries[2];
static uint16_t cur;

/* Asks once, and checks the answer, the entry that is next, and its page. */
static void ask(const char *what, unsigned int count, uint64_t result,
                unsigned int next, unsigned int entry, unsigned int page)
{
    sev_check(what, sev_page_state_entries(entries, count, &cur), result);
    sev_check("the entry it is at", cur, next);
    sev_check("the page it is at", entries[entry] & 0xfff, page);
}

int main(void)
{
    sev_init();

    entries[0] = FIRST | PRIVATE | HUGE;
    entries[1] = SEV_FREE | PRIVATE;
    if (PSC_DEBUG) {
        ask("the first half", 2, 0, 0, 0, 256);
        ask("the second half", 2, 0, 1, 0, 512);
    }
    ask("all of it", 2, 0, 2, 1, 1);
    sev_check("the first entry", entries[0] & 0xfff, 512);
    sev_check("PVALIDATE by 2 MiB", sev_pvalidate(FIRST, true, true),
              PSC_DEBUG ? SIZE_MISMATCH : 0);
    sev_check("PVALIDATE by 4 KiB", sev_pvalidate(SEV_FREE, false, true), 0);

    /* 2 MiB with a page that is private already */
    sev_check("a page", sev_page_state(SECOND + 0x5000, false, true), 0);
    cur = 0;
    entries[0] = SECOND | PRIVATE | HUGE;
    if (PSC_DEBUG) {
        ask("up to the page", 1, UNCHANGED, 0, 0, 5);
        ask("the page again", 1, UNCHANGED, 0, 0, 5);
        entries[0]++;
        ask("the rest of the half", 1, 0, 0, 0, 256);
    }
    ask("the rest", 1, 0, 1, 0, 512);
    for (uint64_t page = SECOND; page < SECOND + 0x200000; page += 0x1000) {
        sev_check("PVALIDATE", sev_pvalidate(page, false, true), 0);
    }

    /* Sharing what is shared, and what is no memory */
    cur = 0;
    entries[0] = (SEV_FREE + 0x1000) | SHARED;
    ask("a shared page", 1, PSC_DEBUG ? UNCHANGED : 0, !PSC_DEBUG, 0,
        !PSC_DEBUG);
    cur = 0;
    entries[0] = 0xfed00000 | SHARED;
    ask("a device", 1, 0, 1, 0, 1);
    return sev_errors != 0;
}
