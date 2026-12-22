/*
 * A protected guest of pKVM shares memory with a device
 *
 * The device is fw_cfg, by its DMA interface.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <minilib.h>
#include <stdbool.h>
#include <stdint.h>

#define PAGE 4096

#define KVM_FEATURES    0x86000000
#define KVM_MEMINFO     0xc6000002
#define KVM_MEM_SHARE   0xc6000003
#define KVM_MEM_UNSHARE 0xc6000004
#define KVM_UID         0x8600ff01
#define INVALID         (-3L)

#define FW_CFG_DMA      0x09020010UL
#define FW_CFG_READ     2
#define FW_CFG_SELECT   8

struct dma {
    uint32_t control;
    uint32_t length;
    uint64_t address;
};

/* The device writes to both of these. */
static union {
    volatile struct dma dma;
    uint8_t page[PAGE];
} command __attribute__((aligned(PAGE)));

static volatile uint8_t buffer[PAGE] __attribute__((aligned(PAGE)));

static int failures;

static void check(const char *what, bool ok)
{
    ml_printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

static long hvc(uint64_t function, uint64_t a, uint64_t b, uint64_t *more)
{
    register uint64_t x0 asm("x0") = function;
    register uint64_t x1 asm("x1") = a;
    register uint64_t x2 asm("x2") = b;
    register uint64_t x3 asm("x3") = 0;

    asm volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
                 "memory");
    if (more) {
        more[0] = x1;
        more[1] = x2;
        more[2] = x3;
    }
    return x0;
}

/* The signature that fw_cfg has goes to the buffer. */
static uint32_t dma(void)
{
    uint32_t control = __builtin_bswap32(FW_CFG_SELECT | FW_CFG_READ);

    command.dma.control = control;
    command.dma.length = __builtin_bswap32(4);
    command.dma.address = __builtin_bswap64((uint64_t)buffer);
    asm volatile("dsb sy");
    *(volatile uint64_t *)FW_CFG_DMA =
        __builtin_bswap64((uint64_t)&command.dma);
    asm volatile("dsb sy");
    return command.dma.control;
}

static void fill(uint8_t value)
{
    for (int i = 0; i < 8; i++) {
        buffer[i] = value;
    }
}

static bool holds(const char *text, uint8_t after)
{
    for (int i = 0; i < 4; i++) {
        if (buffer[i] != (text ? (uint8_t)text[i] : after)) {
            return false;
        }
    }
    return buffer[4] == after;
}

int main(void)
{
    uint64_t more[3], reg;
    uint64_t *table;

    /* The devices, which boot.S does not map: one block of 1 GiB. */
    asm volatile("mrs %0, ttbr0_el1" : "=r"(table));
    table[0] = 3UL << 53 | 0x401 | 1 << 2;
    asm volatile("dsb sy\n\ttlbi vmalle1\n\tdsb sy\n\tisb");

    check("UID", hvc(KVM_UID, 0, 0, more) == 0xb66fb428 &&
          more[0] == 0xe911c52e && more[1] == 0x564bcaa9 &&
          more[2] == 0x743a004d);
    check("features", hvc(KVM_FEATURES, 0, 0, more) == 0x1d && !more[0]);
    check("granule", hvc(KVM_MEMINFO, 0, 0, 0) == PAGE);
    check("granule, with an argument", hvc(KVM_MEMINFO, 1, 0, 0) == INVALID);

    fill(0x55);
    check("private command", dma() != 0 && holds(0, 0x55));
    check("share", hvc(KVM_MEM_SHARE, (uint64_t)&command, 0, 0) == 0);
    check("share again",
          hvc(KVM_MEM_SHARE, (uint64_t)&command, 0, 0) == INVALID);
    check("private buffer", dma() == 0 && holds(0, 0x55));
    check("share the buffer",
          hvc(KVM_MEM_SHARE, (uint64_t)buffer, 0, 0) == 0);
    check("contents stay", holds(0, 0x55));
    check("shared buffer", dma() == 0 && holds("QEMU", 0x55));
    check("unshare", hvc(KVM_MEM_UNSHARE, (uint64_t)buffer, 0, 0) == 0);
    check("contents stay", holds("QEMU", 0x55));
    fill(0xaa);
    check("private buffer", dma() == 0 && holds(0, 0xaa));
    check("unshare again",
          hvc(KVM_MEM_UNSHARE, (uint64_t)buffer, 0, 0) == INVALID);

    check("within a page",
          hvc(KVM_MEM_SHARE, (uint64_t)buffer + 8, 0, 0) == INVALID);
    check("reserved argument",
          hvc(KVM_MEM_SHARE, (uint64_t)buffer, 1, 0) == INVALID);
    check("no RAM", hvc(KVM_MEM_SHARE, 0x09000000, 0, 0) == INVALID);

    asm volatile("mrs %0, id_aa64pfr0_el1" : "=r"(reg));
    check("no AArch32", (reg & 0xff) == 0x11);
    asm volatile("mrs %0, id_aa64dfr0_el1" : "=r"(reg));
    check("neither PMU nor debugging", reg == (0xfUL << 36 | 0xfUL << 48));
    asm volatile("msr mdscr_el1, %1\n\tisb\n\tmrs %0, mdscr_el1"
                 : "=r"(reg) : "r"(1UL << 15));
    check("MDSCR_EL1 is zero", reg == 0);

    ml_printf("%d failures\n", failures);
    return failures;
}
