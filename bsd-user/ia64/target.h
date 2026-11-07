/*
 * IA-64 general target stuff
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_H
#define TARGET_H

/*
 * The IA-64 ABI passes 64-bit arguments in single registers, so register
 * pairs are never aligned.
 */
static inline bool regpairs_aligned(void *cpu_env)
{
    return false;
}

#endif /* TARGET_H */
