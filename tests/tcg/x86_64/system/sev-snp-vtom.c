/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Virtual TOM: an address rather than the C-bit makes data private (AMD64
 * Architecture Programmer's Manual Volume 2, 24593 rev. 3.46, 15.36.8). The
 * guest starts with it at 4 GiB, below some of its memory, or above all of it,
 * where the hypervisor has the same memory again, as shared.
 */
#include "sev-lib.h"

#define CPUID_VTOM_MSR      (1 << 18)

#define GIB4                (4ULL << 30)
#define MIB2                (2ULL << 20)
#define PF_RSVD             (1 << 3)
#define HPET                0xfed00000

static uint64_t vmsa[512] __attribute__((aligned(4096)));
static uint8_t ap_stack[4096] __attribute__((aligned(16)));
/* volatile, as the AP sets it */
static volatile uint32_t ap_ran;
static uint64_t ap_vtom;

static uint64_t read_vtom(void)
{
    uint32_t lo, hi;

    SEV_TRY("rdmsr", "=a"(lo), "=d"(hi) : "c"(MSR_SEV_VTOM));
    return sev_exc.vector == -1 ? (uint64_t)hi << 32 | lo : 0;
}

static void write_vtom(uint64_t val)
{
    SEV_TRY("wrmsr", : "c"(MSR_SEV_VTOM), "a"((uint32_t)val),
            "d"((uint32_t)(val >> 32)) : "memory");
}

static uint32_t read_at(uint64_t addr)
{
    uint32_t val = 0;

    SEV_TRY("movl (%1), %0", "=r"(val) : "r"(addr));
    return val;
}

static void write_at(uint64_t addr, uint32_t val)
{
    SEV_TRY("movl %1, (%0)", : "r"(addr), "r"(val) : "memory");
}

static void ap_main(void)
{
    ap_vtom = read_vtom();
    ap_ran = 1;
    for (;;) {
        asm volatile("hlt");
    }
}

/* The page has one content, whichever address it is shared and used by. */
static int two_views(uint64_t vtom)
{
    sev_check("asking for a page", sev_page_state(SEV_FREE, false, true), 0);
    sev_check("validating it", sev_pvalidate(SEV_FREE, false, true), 0);
    write_at(SEV_FREE, 0x1234);
    sev_check("using it", read_at(SEV_FREE), 0x1234);
    sev_check("invalidating it", sev_pvalidate(SEV_FREE, false, false), 0);
    sev_check("sharing it", sev_page_state(SEV_FREE, false, false), 0);
    sev_map(SEV_FREE, false);
    sev_check("its entry", sev_pt[SEV_FREE >> 12] & vtom, vtom);
    write_at(SEV_FREE, 0x5678);
    sev_check("writing it as shared", sev_exc.vector, -1);
    sev_check("reading it as shared", read_at(SEV_FREE), 0x5678);

    /* The hypervisor's mapping stays, wherever the guest has virtual TOM. */
    write_vtom(vtom / 2);
    sev_check("moving virtual TOM down", read_vtom(), vtom / 2);
    sev_check("reading it above that", read_at(SEV_FREE), 0x5678);
    write_vtom(vtom);

    sev_check("taking it back", sev_page_state(SEV_FREE, false, true), 0);
    sev_map(SEV_FREE, true);
    read_at(SEV_FREE);
    sev_check("reading it as private", sev_exc.vector, EXC_VC);
    sev_check("its error code", sev_exc.error, VC_NOT_VALIDATED);
    sev_check("validating it", sev_pvalidate(SEV_FREE, false, true), 0);
    write_at(SEV_FREE, 0x9abc);
    sev_check("using it again", read_at(SEV_FREE), 0x9abc);

    /*
     * The hypervisor takes the shared address of what the guest tells it of:
     * the GHCB, which everything printed goes through, its shared buffer, a
     * page to change, and a device.
     */
    sev_mark_ghcb(vtom);
    sev_check("the GHCB's shared address", sev_rdmsr(MSR_SEV_GHCB),
              sev_ghcb | vtom);
    sev_check("invalidating the page", sev_pvalidate(SEV_FREE, false, false), 0);
    sev_check("sharing it by that address",
              sev_page_state(SEV_FREE | vtom, false, false), 0);
    sev_map(SEV_FREE, false);
    write_at(SEV_FREE, 0xdef0);
    sev_check("using it as shared", read_at(SEV_FREE), 0xdef0);
    sev_check("a device's shared address", sev_mmio_read(HPET | vtom, 4),
              sev_mmio_read(HPET, 4));
    return sev_errors != 0;
}

int main(void)
{
    uint64_t status = sev_rdmsr(MSR_SEV_STATUS);
    bool has_msr;

    if (!(status & SEV_STATUS_VTOM)) {
        /* Not active: the MSR is not the guest's. */
        sev_init();
        read_vtom();
        sev_check("the MSR without virtual TOM", sev_exc.vector, EXC_VC);
        return sev_errors != 0;
    }
    /* Everything printed proves that shared memory is from there on. */
    sev_init();
    if (sev_cpuid(0x8000001f, 0) & CPUID_VTOM_MSR && read_vtom() > GIB4) {
        return two_views(read_vtom());
    }
    sev_pdpt[4] = GIB4 | 0x83;
    has_msr = sev_cpuid(0x8000001f, 0) & CPUID_VTOM_MSR;

    /* The C-bit is reserved now, for whatever address. */
    sev_pt[SEV_FREE >> 12] |= SEV_C_BIT;
    asm volatile("invlpg (%0)" : : "r"(SEV_FREE) : "memory");
    read_at(SEV_FREE);
    sev_check("the C-bit in a page table", sev_exc.vector, EXC_PF);
    sev_check("its error code", sev_exc.error, PF_RSVD | 1);
    sev_pt[SEV_FREE >> 12] &= ~SEV_C_BIT;
    asm volatile("invlpg (%0)" : : "r"(SEV_FREE) : "memory");

    /* Below it, a page is private, and so has to be validated. */
    read_at(SEV_FREE);
    sev_check("a page below", sev_exc.vector, EXC_VC);
    sev_check("its error code", sev_exc.error, VC_NOT_VALIDATED);
    sev_check("validating it", sev_pvalidate(SEV_FREE, false, true), 0);
    write_at(SEV_FREE, 0x1234);
    sev_check("using it", read_at(SEV_FREE), 0x1234);
    /* PVALIDATE needs a private page, which there is none of above. */
    sev_check("PVALIDATE above", sev_pvalidate(GIB4 + 0x1000, false, true),
              UINT32_MAX);
    sev_check("its exception", sev_exc.vector, EXC_PF);

    if (!has_msr) {
        read_vtom();
        sev_check("the MSR without its CPUID bit", sev_exc.vector, EXC_GP);
    } else {
        sev_check("the MSR", read_vtom(), GIB4);
        sev_check("sharing a page", sev_page_state(GIB4, false, false), 0);
        write_at(GIB4, 0x5678);
        sev_check("writing it", sev_exc.vector, -1);
        write_vtom(1ULL << 63 | 1ULL << 52 | GIB4 | MIB2 | 0x1fffff);
        sev_check("reserved bits are ignored", sev_exc.vector, -1);
        sev_check("and read as zero", read_vtom(), GIB4 | MIB2);
        /* That page is below it now. */
        sev_check("taking it back", sev_page_state(GIB4, false, true), 0);
        read_at(GIB4);
        sev_check("reading it as private", sev_exc.vector, EXC_VC);
        sev_check("validating it", sev_pvalidate(GIB4, false, true), 0);
    }

    /* Each VMSA has its own. */
    sev_vmsa_init(vmsa, ap_main, ap_stack + sizeof(ap_stack));
    vmsa[0x3c8 / 8] = 2 * GIB4 | 0xfffff | 1ULL << 63;
    sev_check("RMPADJUST", sev_rmpadjust((uintptr_t)vmsa, 1, RMP_VMSA), 0);
    sev_check("creating an AP", sev_ap_create(vmsa, 1, 0), 0);
    sev_check("the AP", sev_wait(&ap_ran, 1), true);
    sev_check("its virtual TOM", ap_vtom, has_msr ? 2 * GIB4 : 0);
    return sev_errors != 0;
}
