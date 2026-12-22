/*
 * What CPUID gives a TD, by "TDX Module ABI Definitions" of November 2026,
 * cpuid_virtualization.csv, before and after the TD has the module reduce its
 * #VEs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "tdx.h"

#define ANY 0xffffffff

/* What a leaf has in fixed bits. */
static const struct {
    uint32_t leaf, subleaf;
    uint32_t mask[4], val[4];
} fixed[] = {
    { 0, 0, { ANY, ANY, ANY, ANY },
      { 0x29, 0x756e6547, 0x6c65746e, 0x49656e69 } },
    /* No VMX and SMX, but x2APIC and a hypervisor. */
    { 1, 0, { 0xf000c000, 0x0000ffff, 0xc6fba277, 0x47bbaf7f },
      { 0, 0x0800, 0xc6faa217, 0x07a9ab7f } },
    { 3, 7, { ANY, ANY, ANY, ANY } },
    { 4, 0, { 0x3c00, 0xfff, 0, 0xfffffff8 }, { 0, 0x3f } },
    { 4, 4, { ANY, ANY, ANY, ANY } },
    { 7, 0, { ANY, 0x21d464c7, 0x7d3e8000, 0xbc22bec3 },
      { 2, 0x219424c1, 0x19000000, 0xbc000400 } },
    { 7, 1, { 0x7b51e200, 0x2fffffff, ANY, 0xffd432c1 } },
    { 7, 2, { ANY, ANY, ANY, 0xffffffd7 }, { 0, 0, 0, 0x17 } },
    { 8, 0, { ANY, ANY, ANY, ANY } },
    { 0xa, 0, { ANY, ANY, ANY, ANY } },
    { 0xd, 0, { 0xfff1fd1b, 0, 0, ANY }, { 3 } },
    { 0xd, 1, { 0xffffffef, 0, 0xffff26ff, ANY }, { 0xf } },
    { 0x12, 0, { ANY, ANY, ANY, ANY } },
    { 0x15, 0, { ANY, 0, ANY, ANY }, { 1, 0, 25000000 } },
    { 0x19, 0, { ANY, ANY, ANY, ANY } },
    { 0x21, 0, { ANY, ANY, ANY, ANY },
      { 0, 0x65746e49, 0x20202020, 0x5844546c } },
    { 0x21, 1, { ANY, ANY, ANY, ANY } },
    { 0x29, 0, { ANY, ANY, ANY, ANY } },
    { 0x80000000, 0, { ANY, ANY, ANY, ANY }, { 0x80000008 } },
    { 0x80000001, 0, { ANY, ANY, ANY, ANY }, { 0, 0, 0x121, 0x2c100800 } },
    { 0x80000002, 0, { ANY, ANY, ANY, ANY },
      { 0x65746e49, 0x4454206c, 0x20202058 } },
    { 0x80000003, 0, { ANY, ANY, ANY, ANY } },
    { 0x80000004, 0, { ANY, ANY, ANY, ANY } },
    { 0x80000005, 0, { ANY, ANY, ANY, ANY } },
    { 0x80000007, 0, { ANY, ANY, ANY, ANY }, { 0, 0, 0, 0x100 } },
    /* Not the width of guest-physical addresses, which KVM leaves out. */
    { 0x80000008, 0, { 0xffff0000, 0xfffffdff, ANY, ANY } },
};

/* Leaves that are #VE(CONFIG_PARAVIRT) until the TD asks for their values. */
static const struct {
    uint32_t leaf;
    uint32_t mask[4], val[4];
} reduced[] = {
    { 2, { ANY, ANY, ANY, ANY }, { 0xfeff01 } },
    { 5 },
    { 6, { ANY, ANY, ANY, ANY }, { 4 } },
    { 9, { ANY, ANY, ANY, ANY } },
    { 0xb, { 0xffffffe0, 0xffff0000, 0xffff0000, ANY } },
    { 0xf, { ANY, ANY, ANY, ANY } },
    { 0x10, { ANY, ANY, ANY, ANY } },
    { 0x16, { ANY, ANY, ANY, ANY } },
    { 0x17, { ANY, ANY, ANY, ANY } },
    { 0x18 },
    { 0x1a, { ANY, ANY, ANY, ANY } },
    { 0x1b, { ANY, ANY, ANY, ANY } },
    { 0x1f, { 0xffffffe0, 0xffff0000, 0xffff0000, ANY } },
    { 0x20, { ANY, ANY, ANY, ANY } },
};

/* What the module does not know, whatever the TD asks it for. */
static const uint32_t unknown[][2] = {
    { 4, 5 }, { 7, 3 }, { 0xd, 0x14 }, { 0x2a, 0 }, { 0x40000000, 0 },
    { 0x4fffffff, 0 }, { 0x80000009, 0 }, { ANY, 0 },
    /* The topology's, once the TD has it. */
    { 0xb, 3 }, { 0x1f, 6 },
};

static void compare(uint32_t leaf, uint32_t subleaf, const uint32_t mask[4],
                    const uint32_t val[4])
{
    uint32_t r[4];

    if (!check("CPUID", cpuid(leaf, subleaf, r), -1)) {
        ml_printf("  of leaf %x, sub-leaf %x\n", leaf, subleaf);
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (!check("fixed bits", r[i] & mask[i], val[i])) {
            ml_printf("  of leaf %x, sub-leaf %x, register %d\n", leaf,
                      subleaf, i);
        }
    }
}

static void check_unknown(size_t n)
{
    uint32_t r[4];

    for (size_t i = 0; i < n; i++) {
        cpuid(unknown[i][0], unknown[i][1], r);
        if (!check_ve("an unknown leaf", EXIT_CPUID, VE_NON_CONFIG_PARAVIRT)) {
            ml_printf("  %x, sub-leaf %x\n", unknown[i][0], unknown[i][1]);
        }
    }
}

int main(void)
{
    struct tdcall_regs set = { .rax = TDG_VP_CPUIDVE_SET, .rcx = 1 };
    uint32_t r[4];

    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
        compare(fixed[i].leaf, fixed[i].subleaf, fixed[i].mask, fixed[i].val);
    }
    for (size_t i = 0; i < sizeof(reduced) / sizeof(reduced[0]); i++) {
        cpuid(reduced[i].leaf, 0, r);
        if (!check_ve("CPUID", EXIT_CPUID, VE_CONFIG_PARAVIRT)) {
            ml_printf("  of leaf %x\n", reduced[i].leaf);
        }
    }
    check_unknown(8);

    /* Features that a #VE handler has to provide are there at first. */
    cpuid(1, 0, r);
    check("MCE, MTRR, and MCA", r[3] & 0x5080, 0x5080);
    cpuid(7, 0, r);
    check("IA32_CORE_CAPABILITIES", r[3] >> 30 & 1, 1);

    /* Each of the older controls has its leaves. */
    check("CPUID leaf 2", vm_wr(MD_TD_CTLS, TD_CTLS_VIRT_CPUID2,
                                TD_CTLS_VIRT_CPUID2), 0);
    check("CPUID leaf 2", cpuid(2, 0, r), -1);
    check("CPUID leaf 6", cpuid(6, 0, r), VEC_VE);
    check("the topology", vm_wr(MD_TD_CTLS, TD_CTLS_ENUM_TOPOLOGY,
                                TD_CTLS_ENUM_TOPOLOGY), 0);
    check("CPUID leaf B", cpuid(0xb, 0, r), -1);
    check("CPUID leaf 1F", cpuid(0x1f, 0, r), -1);

    check("less #VE", vm_wr(MD_TD_CTLS, TD_CTLS_REDUCE_VE, TD_CTLS_REDUCE_VE),
          0);
    for (size_t i = 0; i < sizeof(reduced) / sizeof(reduced[0]); i++) {
        compare(reduced[i].leaf, 0, reduced[i].mask, reduced[i].val);
    }
    check_unknown(sizeof(unknown) / sizeof(unknown[0]));
    cpuid(1, 0, r);
    check("features left out", r[3] & 0x405080, 0);
    check("features left out", r[2] & 0x1040180, 0);
    cpuid(7, 0, r);
    check("features left out", r[3] & 0x40040000, 0);
    check("the MCA back", vm_wr(MD_FEATURE_PARAVIRT, 1 << 3, 1 << 3), 0);
    cpuid(1, 0, r);
    check("MCE and MCA", r[3] & 0x5080, 0x4080);

    /* Every CPUID at CPL 0 is #VE. */
    tdcall(&set);
    check("TDG.VP.CPUIDVE.SET", set.rax, 0);
    cpuid(0, 0, r);
    check_ve("CPUID", EXIT_CPUID, VE_CONFIG_PARAVIRT);
    return 0;
}
