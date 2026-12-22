/*
 * Realms of Arm's Confidential Compute Architecture under TCG
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARM_TCG_REALM_H
#define TARGET_ARM_TCG_REALM_H

#include "cpu.h"
#include "internals.h"

#define TYPE_RME_GUEST "rme-guest"

/* The machine's guest is a Realm that TCG runs. */
extern bool arm_realm;

/*
 * What a Realm's stage 1 translation, or its walk, reaches: an intermediate
 * physical address in *RESULT, which has the Realm's protection attribute in
 * its most significant bit, becomes a physical one. False with the fault that
 * the Realm takes in *FI.
 */
bool arm_realm_translate(CPUARMState *env, GetPhysAddrResult *result,
                         MMUAccessType access_type, bool debug,
                         ARMMMUFaultInfo *fi);

/*
 * An SMC: false for the PSCI functions that the Realm Management Monitor has
 * the host carry out.
 */
bool arm_realm_smc(ARMCPU *cpu);

#endif
