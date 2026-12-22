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

/*
 * The one RAM block, at BASE in the address space, of a guest whose firmware
 * encrypts a page that the hypervisor reads, as the Ultravisors of s390x and
 * POWER do. A guarded page that is written from outside is not the guest's
 * page any more: the firmware does not take it back.
 */
void tcg_exported_ram_init(RAMBlock *rb, hwaddr base);
/* The next guest's pages have another key, and none was written yet. */
void tcg_exported_ram_reset(void);
/*
 * The guest is about to use the page at ADDR: stops the VM, and does not
 * return, where that was written from outside.
 */
void tcg_exported_ram_access(CPUState *cs, hwaddr addr, uintptr_t ra);

/* Clears the pages of MR, RAM, whose bit in PAGES is SET, or all of them. */
void tcg_clear_ram(MemoryRegion *mr, const unsigned long *pages, bool set);

#endif
