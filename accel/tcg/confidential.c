/*
 * What the confidential guests that TCG runs share, whatever their target
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "accel/tcg/confidential.h"
#include "accel/tcg/cpu-loop.h"
#include "crypto/aes-xts.h"
#include "exec/cputlb.h"
#include "exec/target_page.h"
#include "hw/core/cpu.h"
#include "system/address-spaces.h"
#include "system/cpus.h"
#include "system/memory.h"
#include "system/runstate.h"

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

#define EXPORT_PAGE 4096

static struct {
    RAMBlock *rb;
    hwaddr base;
    AES_KEY key;
    AES_KEY tweak_key;
    /* The target pages that were written from outside. */
    unsigned long *spoiled;
} exported;

static void exported_ram_read(RAMBlock *rb, ram_addr_t offset, void *buf,
                              size_t len)
{
    qemu_log_mask(LOG_GUEST_ERROR, "read of the guest's own page of %s at "
                  RAM_ADDR_FMT " from outside\n", rb->idstr, offset);
    while (len) {
        ram_addr_t page = QEMU_ALIGN_DOWN(offset, EXPORT_PAGE);
        size_t n = MIN(len, page + EXPORT_PAGE - offset);
        uint8_t data[EXPORT_PAGE], number[AES_BLOCK_SIZE] = { 0 };

        stq_be_p(number + 8, page);
        memcpy(data, rb->host + page, sizeof(data));
        aes_xts(&exported.key, &exported.tweak_key, number, data, sizeof(data),
                true);
        memcpy(buf, data + (offset - page), n);
        buf += n;
        offset += n;
        len -= n;
    }
}

static void exported_ram_flush(CPUState *cs, run_on_cpu_data data)
{
    tlb_flush(cs);
}

static void exported_ram_write(RAMBlock *rb, ram_addr_t offset,
                               const void *buf, size_t len)
{
    CPUState *cs;

    qemu_log_mask(LOG_GUEST_ERROR, "write to the guest's own page of %s at "
                  RAM_ADDR_FMT " from outside\n", rb->idstr, offset);
    for (ram_addr_t page = offset >> TARGET_PAGE_BITS;
         page <= (offset + len - 1) >> TARGET_PAGE_BITS; page++) {
        set_bit_atomic(page, exported.spoiled);
    }
    /* The guest's next access finds it. */
    CPU_FOREACH(cs) {
        async_run_on_cpu(cs, exported_ram_flush, RUN_ON_CPU_NULL);
    }
}

static const RAMGuardOps exported_ram_ops = {
    .read = exported_ram_read,
    .write = exported_ram_write,
};

void tcg_exported_ram_init(RAMBlock *rb, hwaddr base)
{
    g_assert(!exported.rb);
    exported.rb = rb;
    exported.base = base;
    exported.spoiled = bitmap_new(rb->max_length >> TARGET_PAGE_BITS);
    ram_block_guard_init(rb, &exported_ram_ops);
}

void tcg_exported_ram_reset(void)
{
    uint8_t key[64];

    qemu_guest_getrandom_nofail(key, sizeof(key));
    AES_set_encrypt_key(key, 256, &exported.key);
    AES_set_encrypt_key(key + 32, 256, &exported.tweak_key);
    bitmap_zero(exported.spoiled, exported.rb->max_length >> TARGET_PAGE_BITS);
}

void tcg_exported_ram_access(CPUState *cs, hwaddr addr, uintptr_t ra)
{
    ram_addr_t offset = addr - exported.base;
    bool locked = bql_locked();

    if (addr < exported.base || offset >= exported.rb->max_length ||
        likely(!test_bit(offset >> TARGET_PAGE_BITS, exported.spoiled))) {
        return;
    }
    error_report("The guest accessed its own page at 0x%" HWADDR_PRIx ", "
                 "which was written from outside: its firmware does not take "
                 "it back", addr & TARGET_PAGE_MASK);
    if (!locked) {
        bql_lock();
    }
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_INTERNAL_ERROR);
    cpu_stop_current();
    if (!locked) {
        bql_unlock();
    }
    cpu_loop_exit_restore(cs, ra);
}

void tcg_clear_ram(MemoryRegion *mr, const unsigned long *pages, bool set)
{
    const MemTxAttrs attrs = { .confidential = 1 };
    const uint8_t *ram = memory_region_get_ram_ptr(mr);
    const uint64_t step = 1 * MiB, size = memory_region_size(mr);

    for (uint64_t at = 0; at < size; at += step) {
        uint64_t len = MIN(step, size - at);

        /* Reading what nothing ever wrote takes no memory; writing would. */
        if (buffer_is_zero(ram + at, len)) {
            continue;
        }
        for (uint64_t page = at; page < at + len; page += TARGET_PAGE_SIZE) {
            if (!pages || test_bit(page >> TARGET_PAGE_BITS, pages) == set) {
                address_space_set(&address_space_memory, mr->addr + page, 0,
                                  TARGET_PAGE_SIZE, attrs);
            }
        }
    }
}
