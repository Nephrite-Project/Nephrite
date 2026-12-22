/*
 * What the confidential guests that TCG runs share, whatever their target
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_CONFIDENTIAL_H
#define ACCEL_TCG_CONFIDENTIAL_H

#include "system/ramblock.h"

/*
 * Between these, from a helper or a TLB fill, every other vCPU is out of
 * guest code. One that comes with the BQL, as while it delivers an interrupt,
 * lets go of it meanwhile: other vCPUs may wait for it in guest code.
 */
typedef struct TCGExclusive {
    bool nested;
    bool bql;
} TCGExclusive;

TCGExclusive tcg_exclusive_begin(CPUState *cs);
void tcg_exclusive_end(CPUState *cs, TCGExclusive x);
/* Every vCPU's, in between. */
void tcg_exclusive_flush_tlbs(void);

/*
 * Memory that a guest keeps to itself. The pages that ram_block_guard_set()
 * guards are its own: what is outside of the guest reads zeroes there, and
 * its writes go nowhere, as with other memory in the place of the guest's
 * (KVM's guest_memfd). None is guarded at first.
 */
void tcg_private_ram_init(RAMBlock *rb);
/*
 * Until it is sealed, the memory of a guest that is being launched takes
 * what is written from outside, all the same.
 */
void tcg_private_ram_seal(bool sealed);

#endif
