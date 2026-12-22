/*
 * Realms of Arm's Confidential Compute Architecture under TCG: the machine's
 * part
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_REALM_H
#define HW_ARM_REALM_H

#include "hw/core/boards.h"

/* Whether the machine's confidential guest is a Realm. */
bool arm_machine_is_realm(MachineState *ms);

/*
 * arm_realm_init: makes the machine one that a Realm runs on
 *
 * @ms: the machine
 * @base: where its RAM is
 * @highest: the highest address that it has anything at
 * @pa_bits: the physical addresses' bits that the vCPUs have
 */
void arm_realm_init(MachineState *ms, hwaddr base, hwaddr highest,
                    int pa_bits);

#endif
