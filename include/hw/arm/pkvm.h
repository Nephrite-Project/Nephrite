/*
 * Protected guests of pKVM under TCG: the machine's part
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_PKVM_H
#define HW_ARM_PKVM_H

#include "hw/core/boards.h"
#include "target/arm/cpu-qom.h"

/* The bits of a physical address that a protected guest has at most. */
#define ARM_PKVM_PA_BITS 40

/* Whether the machine's confidential guest is a protected one of pKVM. */
bool arm_machine_is_pkvm(MachineState *ms);

/* Takes from CPU, before it is realized, what protected guests do not get. */
void arm_pkvm_restrict_cpu(ARMCPU *cpu);

/* Makes the machine, whose RAM is at BASE, one that such a guest runs on. */
void arm_pkvm_init(MachineState *ms, hwaddr base);

#endif
