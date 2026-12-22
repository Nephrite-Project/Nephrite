/*
 * What the confidential guests that TCG runs share, whatever their target
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "accel/tcg/confidential.h"
#include "exec/cputlb.h"
#include "hw/core/cpu.h"

TCGExclusive tcg_exclusive_begin(CPUState *cs)
{
    TCGExclusive x = {
        .nested = cpu_in_exclusive_context(cs),
        .bql = bql_locked(),
    };

    if (!x.nested) {
        if (x.bql) {
            bql_unlock();
        }
        g_assert(cs->running);
        cpu_exec_end(cs);
        start_exclusive();
    }
    return x;
}

void tcg_exclusive_end(CPUState *cs, TCGExclusive x)
{
    if (!x.nested) {
        end_exclusive();
        cpu_exec_start(cs);
        if (x.bql) {
            bql_lock();
        }
    }
}

void tcg_exclusive_flush_tlbs(void)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        tlb_flush(cs);
    }
}

static bool private_ram_sealed;

static void private_ram_read(RAMBlock *rb, ram_addr_t offset, void *buf,
                             size_t len)
{
    if (!private_ram_sealed) {
        memcpy(buf, rb->host + offset, len);
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "read of private memory of %s at "
                  RAM_ADDR_FMT " from outside the guest\n", rb->idstr, offset);
    memset(buf, 0, len);
}

static void private_ram_write(RAMBlock *rb, ram_addr_t offset,
                              const void *buf, size_t len)
{
    if (!private_ram_sealed) {
        memcpy(rb->host + offset, buf, len);
        ram_block_written(rb, offset, len);
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "write to private memory of %s at "
                  RAM_ADDR_FMT " from outside the guest\n", rb->idstr, offset);
}

static const RAMGuardOps private_ram_ops = {
    .read = private_ram_read,
    .write = private_ram_write,
};

void tcg_private_ram_init(RAMBlock *rb)
{
    ram_block_guard_init(rb, &private_ram_ops);
}

void tcg_private_ram_seal(bool sealed)
{
    private_ram_sealed = sealed;
}
