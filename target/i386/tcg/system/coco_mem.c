/*
 * The memory of confidential guests under TCG
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/guest-random.h"
#include "qemu/lockable.h"
#include "qemu/rcu.h"
#include "qemu/units.h"
#include "cpu.h"
#include "coco.h"
#include "accel/tcg/confidential.h"
#include "crypto/aes.h"
#include "crypto/aes-round.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"
#include "exec/tlb-common.h"
#include "hw/core/cpu.h"
#include "sev.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/ramlist.h"

/*
 * SEV and SEV-ES encrypt memory with a key of the guest's own, in 16-byte
 * blocks tweaked by their system physical address (AMD64 Architecture
 * Programmer's Manual Volume 2, 24593 rev. 3.46, 15.34; the RAM's offset
 * stands for that address here). AMD does not publish the tweak: nothing can
 * depend on more than that equal plaintext at two addresses differs there.
 */
#define SEV_BLOCK 16

typedef struct CocoBlock {
    /* SEV: how often a page was read by its other view. */
    uint8_t *crossed;
    /* SEV: whether a TLB may map a page as it is kept. */
    unsigned long *direct;
    /* SEV-SNP and TDX: COCO_PAGE_*. */
    uint32_t *pages;
} CocoBlock;

/* AES-128's round keys, as the host's AES instructions take them. */
typedef struct SevKey {
    AESState rk[11];
} SevKey;

static struct {
    SevKey data;
    SevKey data_inv;
    SevKey tweak;
    /*
     * Orders what reaches a page by its other view, and by devices, with one
     * another and with the page's change from one view to the other.
     */
    QemuMutex lock;
    MemoryRegion cross;
    /*
     * The pages that last changed their view: where they end, by ram_addr,
     * how many they were, and which view it was.
     */
    ram_addr_t run_end;
    unsigned int run;
    bool run_guarded;
} sev_mem;

/* As many pages change their view at once. */
#define SEV_RUN_MAX 64

static void sev_set_key(SevKey *key, const uint8_t k[16], bool encrypt)
{
    AES_KEY aes;

    if (encrypt) {
        AES_set_encrypt_key(k, 128, &aes);
    } else {
        AES_set_decrypt_key(k, 128, &aes);
    }
    for (int i = 0; i < ARRAY_SIZE(key->rk); i++) {
        for (int j = 0; j < 4; j++) {
            key->rk[i].w[j] = cpu_to_be32(aes.rd_key[i * 4 + j]);
        }
    }
}

static inline QEMU_ALWAYS_INLINE void
sev_aes(AESState *st, const SevKey *key, bool encrypt)
{
    st->v ^= key->rk[0].v;
    for (int i = 1; i < 10; i++) {
        if (encrypt) {
            aesenc_SB_SR_MC_AK(st, st, &key->rk[i], HOST_BIG_ENDIAN);
        } else {
            aesdec_ISB_ISR_IMC_AK(st, st, &key->rk[i], HOST_BIG_ENDIAN);
        }
    }
    if (encrypt) {
        aesenc_SB_SR_AK(st, st, &key->rk[10], HOST_BIG_ENDIAN);
    } else {
        aesdec_ISB_ISR_AK(st, st, &key->rk[10], HOST_BIG_ENDIAN);
    }
}

static inline QEMU_ALWAYS_INLINE void
sev_crypt_blocks(ram_addr_t addr, uint8_t *buf, size_t len, bool encrypt)
{
    for (; len; addr += SEV_BLOCK, buf += SEV_BLOCK, len -= SEV_BLOCK) {
        AESState t = { .d = { cpu_to_le64(addr) } }, st;

        sev_aes(&t, &sev_mem.tweak, true);
        memcpy(&st, buf, SEV_BLOCK);
        st.v ^= t.v;
        sev_aes(&st, encrypt ? &sev_mem.data : &sev_mem.data_inv, encrypt);
        st.v ^= t.v;
        memcpy(buf, &st, SEV_BLOCK);
    }
}

static void ATTR_AES_ACCEL sev_crypt_accel(ram_addr_t addr, uint8_t *buf,
                                           size_t len, bool encrypt)
{
    sev_crypt_blocks(addr, buf, len, encrypt);
}

/*
 * Whole 16-byte blocks from ADDR on, an address in the RAM's, on their way to
 * or from DRAM.
 */
static void sev_crypt(ram_addr_t addr, uint8_t *buf, size_t len, bool encrypt)
{
    if (HAVE_AES_ACCEL) {
        sev_crypt_accel(addr, buf, len, encrypt);
    } else {
        sev_crypt_blocks(addr, buf, len, encrypt);
    }
}

/*
 * Reads and writes memory in the representation it is not kept in: where
 * ENCRYPTED, as the ciphertext of what it holds, else as the plaintext.
 */
static void sev_read_other(RAMBlock *rb, ram_addr_t offset, void *buf,
                           size_t len, bool encrypted)
{
    uint8_t *out = buf;

    while (len) {
        ram_addr_t base = QEMU_ALIGN_DOWN(offset, SEV_BLOCK);
        size_t skip = offset - base;
        size_t n = MIN(len, SEV_BLOCK - skip);
        uint8_t block[SEV_BLOCK];

        memcpy(block, rb->host + base, SEV_BLOCK);
        sev_crypt(rb->offset + base, block, SEV_BLOCK, encrypted);
        memcpy(out, block + skip, n);
        out += n;
        offset += n;
        len -= n;
    }
}

static void sev_write_other(RAMBlock *rb, ram_addr_t offset, const void *buf,
                            size_t len, bool encrypted)
{
    const uint8_t *in = buf;
    ram_addr_t first = QEMU_ALIGN_DOWN(offset, SEV_BLOCK);
    ram_addr_t end = QEMU_ALIGN_UP(offset + len, SEV_BLOCK);

    while (len) {
        ram_addr_t base = QEMU_ALIGN_DOWN(offset, SEV_BLOCK);
        size_t skip = offset - base;
        size_t n = MIN(len, SEV_BLOCK - skip);
        uint8_t block[SEV_BLOCK];

        if (n != SEV_BLOCK) {
            memcpy(block, rb->host + base, SEV_BLOCK);
            sev_crypt(rb->offset + base, block, SEV_BLOCK, encrypted);
        }
        memcpy(block + skip, in, n);
        sev_crypt(rb->offset + base, block, SEV_BLOCK, !encrypted);
        memcpy(rb->host + base, block, SEV_BLOCK);
        in += n;
        offset += n;
        len -= n;
    }
    ram_block_written(rb, first, end - first);
}

/* Devices reach what the DRAM holds: the ciphertext of guarded pages. */
static void sev_guard_read(RAMBlock *rb, ram_addr_t offset, void *buf,
                           size_t len)
{
    QEMU_LOCK_GUARD(&sev_mem.lock);
    if (ram_block_guard_get(rb, offset)) {
        sev_read_other(rb, offset, buf, len, true);
    } else {
        memcpy(buf, rb->host + offset, len);
    }
}

static void sev_guard_write(RAMBlock *rb, ram_addr_t offset, const void *buf,
                            size_t len)
{
    QEMU_LOCK_GUARD(&sev_mem.lock);
    if (ram_block_guard_get(rb, offset)) {
        sev_write_other(rb, offset, buf, len, true);
    } else {
        memcpy(rb->host + offset, buf, len);
        ram_block_written(rb, offset, len);
    }
}

static const RAMGuardOps sev_guard_ops = {
    .read = sev_guard_read,
    .write = sev_guard_write,
};

void coco_sev_new_key(void)
{
    uint8_t key[2][16];

    qemu_guest_getrandom_nofail(key, sizeof(key));
    sev_set_key(&sev_mem.data, key[0], true);
    sev_set_key(&sev_mem.data_inv, key[0], false);
    sev_set_key(&sev_mem.tweak, key[1], true);
}

void coco_sev_ram_add(RAMBlock *rb)
{
    if (!rb->guard_opaque) {
        CocoBlock *b = g_new0(CocoBlock, 1);

        b->crossed = g_malloc0(DIV_ROUND_UP(rb->max_length, TARGET_PAGE_SIZE));
        b->direct = bitmap_new(DIV_ROUND_UP(rb->max_length, TARGET_PAGE_SIZE));
        rb->guard_opaque = b;
    }
    ram_block_guard_init(rb, &sev_guard_ops);
}

/*
 * LAUNCH_UPDATE_DATA: the plaintext that the memory holds becomes what the
 * guest sees with the C-bit, whole pages at once by their guard bit, else
 * its ciphertext in memory that holds what DRAM would.
 */
void coco_sev_encrypt(RAMBlock *rb, ram_addr_t offset, size_t len)
{
    QEMU_LOCK_GUARD(&sev_mem.lock);
    while (len) {
        size_t n = MIN(len, TARGET_PAGE_SIZE - (offset & ~TARGET_PAGE_MASK));

        if (n == TARGET_PAGE_SIZE) {
            ram_block_guard_set(rb, offset, n, true);
        } else if (!ram_block_guard_get(rb, offset)) {
            g_autofree uint8_t *plain = g_memdup2(rb->host + offset, n);

            sev_write_other(rb, offset, plain, n, false);
        }
        offset += n;
        len -= n;
    }
}

/*
 * A page changes to the representation of the view that mostly reaches it,
 * which no access can tell, with every vCPU out of guest code. Memory that is
 * filled in order takes ever more of the pages that follow along, but none
 * that the view it has is in use of.
 */
static void sev_change_view(RAMBlock *rb, ram_addr_t offset, bool guarded)
{
    CocoBlock *b = rb->guard_opaque;
    ram_addr_t end = rb->used_length;
    unsigned long page;
    bool flush = false;
    unsigned int n;

    offset &= TARGET_PAGE_MASK;
    QEMU_LOCK_GUARD(&sev_mem.lock);
    if (ram_block_guard_get(rb, offset) == guarded) {
        return;
    }
    if (sev_mem.run_end == rb->offset + offset &&
        sev_mem.run_guarded == guarded) {
        sev_mem.run = MIN(sev_mem.run * 2, SEV_RUN_MAX);
    } else {
        sev_mem.run = 1;
    }
    for (n = 0; n < sev_mem.run && offset < end; n++) {
        page = offset >> TARGET_PAGE_BITS;
        if (ram_block_guard_get(rb, offset) == guarded ||
            (n && test_bit(page, b->direct))) {
            break;
        }
        flush |= test_and_clear_bit(page, b->direct);
        b->crossed[page] = 0;
        sev_crypt(rb->offset + offset, rb->host + offset, TARGET_PAGE_SIZE,
                  !guarded);
        ram_block_guard_set(rb, offset, TARGET_PAGE_SIZE, guarded);
        offset += TARGET_PAGE_SIZE;
    }
    sev_mem.run_end = rb->offset + offset;
    sev_mem.run_guarded = guarded;
    ram_block_written(rb, offset - n * TARGET_PAGE_SIZE, n * TARGET_PAGE_SIZE);
    if (flush) {
        tcg_exclusive_flush_tlbs();
    }
}

/* The address of the page has the view that it is to be kept in in bit 0. */
static void sev_change_view_work(CPUState *cs, run_on_cpu_data data)
{
    ram_addr_t offset;
    RAMBlock *rb;

    RCU_READ_LOCK_GUARD();
    rb = coco_ram_block(data.target_ptr & TARGET_PAGE_MASK, &offset, NULL);
    if (rb && rb->guard_opaque) {
        sev_change_view(rb, offset, data.target_ptr & 1);
        tlb_flush(cs);
    }
}

static void sev_flush_work(CPUState *cs, run_on_cpu_data data)
{
    tlb_flush(cs);
}

/* The display shows video memory as DRAM has it, which it stays. */
static bool sev_view_fixed(RAMBlock *rb)
{
    return !rb->guard_opaque ||
           memory_region_is_logging(rb->mr, DIRTY_MEMORY_VGA);
}

/*
 * Counts the accesses that the TLB has go by the view PRIV of a page that it
 * is not kept in: in the end, the page changes to it, or where it already
 * did, the TLB forgets.
 */
#define SEV_CROSS_LIMIT 64

static void sev_crossed(RAMBlock *rb, ram_addr_t offset, hwaddr gpa, bool priv)
{
    CocoBlock *b = rb->guard_opaque;
    uint8_t *crossed;

    if (sev_view_fixed(rb)) {
        return;
    }
    crossed = &b->crossed[offset >> TARGET_PAGE_BITS];
    if (++*crossed < SEV_CROSS_LIMIT) {
        return;
    }
    *crossed = 0;
    if (ram_block_guard_get(rb, offset) == priv) {
        async_run_on_cpu(current_cpu, sev_flush_work, RUN_ON_CPU_NULL);
    } else {
        async_safe_run_on_cpu(current_cpu, sev_change_view_work,
                              RUN_ON_CPU_TARGET_PTR((gpa & TARGET_PAGE_MASK) |
                                                    priv));
    }
}

/*
 * Accesses by the view of a page that it is not kept in, by guest-physical
 * address, or that it was not kept in when the TLB took it.
 */
static MemTxResult sev_cross_read(void *opaque, hwaddr gpa, uint64_t *data,
                                  unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8] = { 0 };
    ram_addr_t offset;
    RAMBlock *rb;

    if (x86_coco.type > X86_COCO_SEV_ES) {
        /* What a page walk that cannot go on finds (x86_cpu_tlb_fill()). */
        *data = 0;
        return MEMTX_OK;
    }
    RCU_READ_LOCK_GUARD();
    rb = coco_ram_block(gpa, &offset, NULL);
    if (!rb) {
        return MEMTX_DECODE_ERROR;
    }
    WITH_QEMU_LOCK_GUARD(&sev_mem.lock) {
        bool guarded = ram_block_guard_get(rb, offset);

        if (guarded == attrs.confidential) {
            memcpy(buf, rb->host + offset, size);
        } else {
            sev_read_other(rb, offset, buf, size, guarded);
        }
        if (!attrs.debug) {
            sev_crossed(rb, offset, gpa, attrs.confidential);
        }
    }
    *data = ldn_le_p(buf, size);
    return MEMTX_OK;
}

static MemTxResult sev_cross_write(void *opaque, hwaddr gpa, uint64_t data,
                                   unsigned size, MemTxAttrs attrs)
{
    uint8_t buf[8];
    ram_addr_t offset;
    bool writable;
    RAMBlock *rb;

    if (x86_coco.type > X86_COCO_SEV_ES) {
        return MEMTX_OK;
    }
    RCU_READ_LOCK_GUARD();
    rb = coco_ram_block(gpa, &offset, &writable);
    if (!rb) {
        return MEMTX_DECODE_ERROR;
    }
    if (!writable) {
        return MEMTX_OK;
    }
    stn_le_p(buf, size, data);
    WITH_QEMU_LOCK_GUARD(&sev_mem.lock) {
        bool guarded = ram_block_guard_get(rb, offset);

        if (guarded == attrs.confidential) {
            memcpy(rb->host + offset, buf, size);
            ram_block_written(rb, offset, size);
        } else {
            sev_write_other(rb, offset, buf, size, guarded);
        }
        if (!attrs.debug) {
            sev_crossed(rb, offset, gpa, attrs.confidential);
        }
    }
    return MEMTX_OK;
}

static const MemoryRegionOps sev_cross_ops = {
    .read_with_attrs = sev_cross_read,
    .write_with_attrs = sev_cross_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 8, .unaligned = true },
};

/* All of it is the guest's from the start, but none is validated. */
void coco_private_ram_add(RAMBlock *rb)
{
    size_t pages = DIV_ROUND_UP(rb->max_length, TARGET_PAGE_SIZE);
    CocoBlock *b = rb->guard_opaque;

    if (!b) {
        b = g_new0(CocoBlock, 1);
        b->pages = g_new(uint32_t, pages);
        rb->guard_opaque = b;
    }
    for (size_t i = 0; i < pages; i++) {
        b->pages[i] = COCO_PAGE_FRESH;
    }
    tcg_private_ram_init(rb);
    ram_block_guard_set(rb, 0, rb->max_length, true);
}

void coco_private_withdraw(void)
{
    RAMBlock *rb;

    RCU_READ_LOCK_GUARD();
    RAMBLOCK_FOREACH(rb) {
        CocoBlock *b = rb->guard_opaque;

        for (ram_addr_t o = 0; b && b->pages && o < rb->used_length;
             o += TARGET_PAGE_SIZE) {
            if (!(b->pages[o >> TARGET_PAGE_BITS] & COCO_PAGE_VALIDATED)) {
                ram_block_guard_set(rb, o, TARGET_PAGE_SIZE, false);
            }
        }
    }
}

uint32_t *coco_page_flags(hwaddr gpa, RAMBlock **prb, ram_addr_t *poffset)
{
    ram_addr_t offset;
    RAMBlock *rb = coco_ram_block(gpa, &offset, NULL);
    CocoBlock *b = rb ? rb->guard_opaque : NULL;

    if (!b || !b->pages) {
        return NULL;
    }
    if (prb) {
        *prb = rb;
    }
    if (poffset) {
        *poffset = offset;
    }
    return &b->pages[offset >> TARGET_PAGE_BITS];
}

bool coco_page_private(hwaddr gpa)
{
    ram_addr_t offset;
    RAMBlock *rb;

    RCU_READ_LOCK_GUARD();
    rb = coco_ram_block(gpa, &offset, NULL);
    return rb && ram_block_guard_get(rb, offset);
}

/*
 * The flags of the 512 pages from GPA on, a multiple of 2 MiB, where they lie
 * in one RAM block as a 2 MiB page of the host's could, else NULL.
 */
static uint32_t *region_flags(hwaddr gpa)
{
    ram_addr_t offset, last;
    RAMBlock *rb, *last_rb;
    uint32_t *flags = coco_page_flags(gpa, &rb, &offset);

    if (!flags || (offset & (2 * MiB - 1)) ||
        !coco_page_flags(gpa + 2 * MiB - TARGET_PAGE_SIZE, &last_rb, &last) ||
        last_rb != rb || last - offset != 2 * MiB - TARGET_PAGE_SIZE) {
        return NULL;
    }
    return flags;
}

/* PSMASH: the 2 MiB page around GPA becomes 4 KiB pages, as valid as it was. */
void coco_smash(hwaddr gpa)
{
    uint32_t *flags = region_flags(QEMU_ALIGN_DOWN(gpa, 2 * MiB));

    if (flags && (flags[0] & COCO_PAGE_2M)) {
        for (int i = 0; i < 512; i++) {
            qatomic_and(&flags[i], ~COCO_PAGE_2M);
        }
    }
}

/* Has the 512 pages from GPA on make a 2 MiB page, where they can. */
static void region_join(hwaddr gpa)
{
    uint32_t *flags = region_flags(gpa);

    /* The first 2 MiB have the holes of the PC's address space. */
    if (!flags || gpa < 2 * MiB) {
        return;
    }
    for (int i = 0; i < 512; i++) {
        if (flags[i] & (COCO_PAGE_VALIDATED | COCO_PAGE_VMSA)) {
            return;
        }
    }
    for (int i = 0; i < 512; i++) {
        flags[i] |= COCO_PAGE_2M;
    }
}

void coco_convert(hwaddr gpa, uint64_t len, bool to_private, bool as_2m)
{
    const hwaddr start = gpa, end = gpa + len;
    bool flush = false;

    RCU_READ_LOCK_GUARD();
    if (x86_coco.type <= X86_COCO_SEV_ES) {
        ram_addr_t offset;
        RAMBlock *rb = coco_ram_block(gpa, &offset, NULL);

        if (rb && rb->guard_opaque) {
            sev_change_view(rb, offset, to_private);
        }
        return;
    }
    for (hwaddr r = QEMU_ALIGN_DOWN(gpa, 2 * MiB); r < end; r += 2 * MiB) {
        coco_smash(r);
    }
    for (; gpa < end; gpa += TARGET_PAGE_SIZE) {
        RAMBlock *rb;
        ram_addr_t offset;
        uint32_t *flags = coco_page_flags(gpa, &rb, &offset);

        if (!flags) {
            continue;
        }
        offset &= TARGET_PAGE_MASK;
        if (ram_block_guard_get(rb, offset) == to_private) {
            continue;
        }
        /*
         * Other memory takes the page's place: empty where it is shared;
         * where it is private, with contents that the guest's key makes of
         * whatever is there.
         */
        if (!to_private) {
            memset(rb->host + offset, 0, TARGET_PAGE_SIZE);
            ram_block_written(rb, offset, TARGET_PAGE_SIZE);
        }
        *flags = COCO_PAGE_FRESH;
        ram_block_guard_set(rb, offset, TARGET_PAGE_SIZE, to_private);
        flush = true;
    }
    if (to_private && as_2m && len == 2 * MiB && !(start & (2 * MiB - 1))) {
        region_join(start);
    }
    if (flush) {
        tcg_exclusive_flush_tlbs();
    }
}

/* What a page holds before anything wrote it with the guest's key. */
static void private_fresh(RAMBlock *rb, ram_addr_t offset)
{
    uint64_t *p = (uint64_t *)(rb->host + (offset & TARGET_PAGE_MASK));
    uint64_t x = (rb->offset + offset) | 1;

    for (size_t i = 0; i < TARGET_PAGE_SIZE / sizeof(*p); i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        p[i] = x * 0x2545f4914f6cdd1dULL;
    }
    ram_block_written(rb, offset & TARGET_PAGE_MASK, TARGET_PAGE_SIZE);
}

static bool private_rw(hwaddr gpa, void *buf, size_t len, bool write)
{
    uint8_t *p = buf;

    RCU_READ_LOCK_GUARD();
    while (len) {
        size_t n = MIN(len, TARGET_PAGE_SIZE - (gpa & ~TARGET_PAGE_MASK));
        RAMBlock *rb;
        ram_addr_t offset;
        uint32_t *flags = coco_page_flags(gpa, &rb, &offset);

        if (!flags || !ram_block_guard_get(rb, offset)) {
            return false;
        }
        if (*flags & COCO_PAGE_FRESH) {
            private_fresh(rb, offset);
            *flags &= ~COCO_PAGE_FRESH;
        }
        if (write) {
            memcpy(rb->host + offset, p, n);
            ram_block_written(rb, offset, n);
        } else {
            memcpy(p, rb->host + offset, n);
        }
        gpa += n;
        p += n;
        len -= n;
    }
    return true;
}

bool coco_private_read(hwaddr gpa, void *buf, size_t len)
{
    return private_rw(gpa, buf, len, false);
}

bool coco_private_write(hwaddr gpa, const void *buf, size_t len)
{
    return private_rw(gpa, (void *)buf, len, true);
}

RAMBlock *coco_ram_block(hwaddr gpa, ram_addr_t *offset, bool *writable)
{
    MemoryRegion *mr;
    hwaddr xlat, l = 1;

    mr = address_space_translate(&address_space_memory, gpa, &xlat, &l, false,
                                 MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr) && !memory_region_is_romd(mr)) {
        return NULL;
    }
    *offset = xlat;
    if (writable) {
        *writable = memory_region_is_ram(mr) && !mr->readonly;
    }
    return mr->ram_block;
}

/*
 * What a vCPU's access that its page tables allow finds: which view of the
 * page it takes, or why it does not go on.
 */
X86CocoResult coco_mem_access(CPUX86State *env, X86CocoAccess *a)
{
    CocoBlock *b;
    RAMBlock *rb;
    ram_addr_t offset;
    bool guarded, writable;
    uint32_t *flags;

    RCU_READ_LOCK_GUARD();
    rb = coco_ram_block(a->gpa, &offset, &writable);
    if (!rb) {
        return COCO_ACCESS_MMIO;
    }
    if (a->type == MMU_DATA_STORE && !writable) {
        return COCO_ACCESS_ROM;
    }
    if (!writable) {
        a->prot &= ~PAGE_WRITE;
    }
    guarded = ram_block_guard_get(rb, offset);

    if (x86_coco.type <= X86_COCO_SEV_ES) {
        a->attrs.confidential = a->priv;
        if (guarded == a->priv) {
            if (rb->guard_opaque) {
                b = rb->guard_opaque;
                set_bit_atomic(offset >> TARGET_PAGE_BITS, b->direct);
            }
            return COCO_ACCESS_OK;
        }
        /* The view that writes a page goes on to use it. */
        if (a->type == MMU_DATA_STORE && !a->probe && !sev_view_fixed(rb)) {
            return COCO_ACCESS_CONVERT;
        }
        a->attrs.cc_cross = 1;
        return COCO_ACCESS_OK;
    }

    b = rb->guard_opaque;
    if (!b || !b->pages) {
        /* Memory that is no guest_memfd's is there for shared accesses. */
        return a->priv ? COCO_ACCESS_MMIO : COCO_ACCESS_OK;
    }
    if (guarded != a->priv) {
        return COCO_ACCESS_CONVERT;
    }
    if (!guarded) {
        return COCO_ACCESS_OK;
    }
    flags = &b->pages[offset >> TARGET_PAGE_BITS];
    if (!(*flags & COCO_PAGE_VALIDATED)) {
        return COCO_ACCESS_UNACCEPTED;
    }
    if (*flags & COCO_PAGE_FRESH) {
        QEMU_LOCK_GUARD(&sev_mem.lock);
        if (*flags & COCO_PAGE_FRESH) {
            private_fresh(rb, offset);
            qatomic_and(flags, ~COCO_PAGE_FRESH);
        }
    }
    if (env->coco.vmpl) {
        uint32_t perm = *flags >> COCO_PAGE_PERM_SHIFT(env->coco.vmpl);
        int prot = (perm & COCO_PERM_READ ? PAGE_READ : 0) |
                   (perm & COCO_PERM_WRITE ? PAGE_WRITE : 0) |
                   (perm & (a->user ? COCO_PERM_EXEC_USER
                                    : COCO_PERM_EXEC_SUPER) ? PAGE_EXEC : 0);

        /* 24593 rev. 3.46, 15.36.7: VmplSSS adds a permission of its own. */
        if (a->sss && (env->coco.features & SVM_SEV_FEAT_VMPL_SSS) &&
            !(perm & COCO_PERM_SSS)) {
            return COCO_ACCESS_DENIED;
        }
        a->prot &= prot;
        if (!(prot & (1 << a->type))) {
            return COCO_ACCESS_DENIED;
        }
    }
    a->attrs.confidential = 1;
    return COCO_ACCESS_OK;
}

MemTxAttrs x86_coco_debug_attrs(hwaddr gpa, bool priv)
{
    MemTxAttrs attrs = { .debug = 1, .confidential = priv };
    ram_addr_t offset;
    RAMBlock *rb;

    if (x86_coco.type <= X86_COCO_SEV_ES) {
        RCU_READ_LOCK_GUARD();
        rb = coco_ram_block(gpa, &offset, NULL);
        attrs.cc_cross = rb && ram_block_guard_get(rb, offset) != priv;
    }
    return attrs;
}

void coco_mem_cpu_init(CPUState *cs)
{
    cpu_address_space_init(cs, X86ASIdx_COCO, "cpu-coco", &sev_mem.cross);
}

void coco_mem_restart(void)
{
    RAMBlock *rb;

    tcg_private_ram_seal(false);
    RCU_READ_LOCK_GUARD();
    RAMBLOCK_FOREACH(rb) {
        CocoBlock *b = rb->guard_opaque;

        if (!b) {
            continue;
        }
        if (b->pages) {
            coco_private_ram_add(rb);
        } else {
            ram_block_guard_set(rb, 0, rb->max_length, false);
            memset(b->crossed, 0,
                   DIV_ROUND_UP(rb->max_length, TARGET_PAGE_SIZE));
            bitmap_zero(b->direct,
                        DIV_ROUND_UP(rb->max_length, TARGET_PAGE_SIZE));
        }
    }
    tcg_exclusive_flush_tlbs();
}

void coco_mem_init(void)
{
    qemu_mutex_init(&sev_mem.lock);
    memory_region_init_io(&sev_mem.cross, NULL, &sev_cross_ops, NULL,
                          "coco-other-view", UINT64_MAX);
    memory_region_enable_lockless_io(&sev_mem.cross);
}
