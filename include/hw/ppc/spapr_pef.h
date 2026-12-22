/*
 * The Protected Execution Facility under TCG: the Ultravisor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SPAPR_PEF_H
#define HW_SPAPR_PEF_H

#include "target/ppc/cpu.h"

/* The machine's guest may become a secure one from now on. */
void spapr_pef_init(void);
/* It is none, or no longer: its memory is cleared. */
void spapr_pef_reset(void);
/* Whether it is one now. */
bool spapr_pef_secure(void);
/*
 * ULTRACALL, "sc 2", from the guest: false where the machine has no
 * Ultravisor.
 */
bool spapr_pef_ultracall(PPCVirtualHypervisor *vhyp, PowerPCCPU *cpu);

#endif
