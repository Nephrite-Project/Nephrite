/*
 * What tells software that it runs in a Realm
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <minilib.h>
#include <stdbool.h>
#include <stdint.h>

#define GRANULE 4096

#define RSI_VERSION       0xc4000190
#define RSI_REALM_CONFIG  0xc4000196
#define RSI_IPA_STATE_GET 0xc4000198
#define RSI_VERSION_1_0   (1 << 16)

#define PSCI_AFFINITY_INFO      0xc4000004
#define PSCI_INVALID_PARAMETERS (-2)

#define RIPAS_EMPTY 0
#define RIPAS_RAM   1

#define UART 0x09000000UL

/* RsiRealmConfig, whose first field is the IPA width. */
static volatile uint64_t config[GRANULE / 8] __attribute__((aligned(GRANULE)));

static int failures;

static void check(const char *what, bool ok)
{
    ml_printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

static long rsi(uint64_t function, uint64_t a, uint64_t b, uint64_t *more)
{
    register uint64_t x0 asm("x0") = function;
    register uint64_t x1 asm("x1") = a;
    register uint64_t x2 asm("x2") = b;
    register uint64_t x3 asm("x3") = 0;

    asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
                 "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                 "x13", "x14", "x15", "x16", "x17", "memory");
    if (more) {
        more[0] = x1;
        more[1] = x2;
    }
    return x0;
}

/* The state of a granule, or -1. */
static long state(uint64_t ipa)
{
    uint64_t more[2];

    return rsi(RSI_IPA_STATE_GET, ipa, ipa + GRANULE, more) ? -1 : more[1];
}

int main(void)
{
    uint64_t more[2], reg;

    /* edk2 looks here before it asks the RSI (DEN0137 2.0-rel0, R_JGHYJ). */
    asm volatile("mrs %0, id_aa64pfr0_el1" : "=r"(reg));
    check("ID_AA64PFR0_EL1.RME", (reg >> 52 & 0xf) != 0);
    check("no EL3", (reg >> 12 & 0xf) == 0);

    check("RSI 1.0", rsi(RSI_VERSION, RSI_VERSION_1_0, 0, more) == 0 &&
          more[0] == RSI_VERSION_1_0);
    check("configuration",
          rsi(RSI_REALM_CONFIG, (uint64_t)config, 0, 0) == 0 &&
          config[0] > 32 && config[0] <= 52);
    check("RAM", state((uint64_t)config) == RIPAS_RAM);
    check("no RAM at a device", state(UART) == RIPAS_EMPTY);

    /* 0 says that the REC with this MPIDR is on. */
    check("PSCI_AFFINITY_INFO of this REC",
          rsi(PSCI_AFFINITY_INFO, 0, 0, 0) == 0);
    check("PSCI_AFFINITY_INFO of a REC that does not exist",
          rsi(PSCI_AFFINITY_INFO, 1, 0, 0) == PSCI_INVALID_PARAMETERS);
    check("PSCI_AFFINITY_INFO of a cluster",
          rsi(PSCI_AFFINITY_INFO, 0, 1, 0) == PSCI_INVALID_PARAMETERS);

    ml_printf("%d failures\n", failures);
    return failures;
}
