/*
 * Protected guests of pKVM under TCG
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARM_TCG_PKVM_H
#define TARGET_ARM_TCG_PKVM_H

#include "cpu.h"

#define TYPE_PKVM_GUEST "pkvm-guest"

/* The machine's guest is a protected one that TCG runs. */
extern bool arm_pkvm;

/* An HVC: false for what KVM's host answers, such as PSCI. */
bool arm_pkvm_hvc(ARMCPU *cpu);

#endif
