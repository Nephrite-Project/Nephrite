/*
 * With implicit-conversion=off, the VM stops where a TD reaches a private
 * page by its shared address, or a shared one by its private address, and not
 * where the TD had the host convert the page
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

#define PAGE    0x2000000ULL

int main(void)
{
    struct tdcall_regs accept = { .rax = TDG_MEM_PAGE_ACCEPT, .rcx = PAGE };
    /* volatile, as the accesses are the test */
    volatile uint8_t *private = (uint8_t *)PAGE;
    /* volatile, as above */
    volatile uint8_t *shared = (uint8_t *)(SHARED_BASE + PAGE);

    check("MapGPA", vmcall(VMCALL_MAP_GPA, PAGE | shared_bit, 4096, 0, 0,
                           NULL), 0);
    *shared = 1;
    check("MapGPA back", vmcall(VMCALL_MAP_GPA, PAGE, 4096, 0, 0, NULL), 0);
    tdcall(&accept);
    check("ACCEPT", accept.rax, 0);
    check("the page", *private, 0);
    ml_printf("Now a write to it as shared memory\n");
    *shared = 1;
    check("the VM's stop", 0, 1);
    return 0;
}
