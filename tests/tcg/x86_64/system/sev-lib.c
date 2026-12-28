/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the tests that run as bare SEV, SEV-ES, and SEV-SNP guests share: a
 * SEV-ES guest's output goes through its GHCB (SEV-ES Guest-Hypervisor
 * Communication Block Standardization, 56421 rev. 2.04).
 */
#include "sev-lib.h"

#define PORT_DEBUGCON       0xe9
#define PORT_EXIT           0xf4

#define GHCB_MSR_CPUID      0x004
#define GHCB_MSR_REG_GPA    0x012
#define GHCB_MSR_PSC        0x014
#define PSC_SHARED          (2ULL << 52)

#define EXIT_IOIO           0x7b
#define IOIO_SIZE_8         (1 << 4)

#define GHCB_RAX            (0x1f8 / 8)
#define GHCB_RCX            (0x308 / 8)
#define GHCB_RDX            (0x310 / 8)
#define GHCB_RBX            (0x318 / 8)
#define GHCB_EXITCODE       (0x390 / 8)
#define GHCB_EXITINFO1      (0x398 / 8)
#define GHCB_EXITINFO2      (0x3a0 / 8)
#define GHCB_SCRATCH        (0x3a8 / 8)
#define GHCB_BITMAP         (0x3f0 / 8)
#define GHCB_BUFFER         0x800
#define EXIT_MSR            0x7c
#define EXIT_MMIO_READ      0x80000001
#define EXIT_MMIO_WRITE     0x80000002
#define EXIT_PSC            0x80000010
#define EXIT_AP_CREATION    0x80000013
#define AP_CREATE           1
#define AP_DESTROY          2

int sev_errors;
uint64_t sev_ghcb = SEV_GHCB;
/* What the hypervisor is told its address with. */
static uint64_t ghcb_mark;
static uint64_t status;
/* Of the last event but for those that print. */
static uint64_t last_info2;

/* volatile, as the hypervisor writes it */
static volatile uint64_t *ghcb(void)
{
    /* volatile, for the same reason */
    return (volatile uint64_t *)(uintptr_t)sev_ghcb;
}

static void ghcb_put(int field, uint64_t val)
{
    ghcb()[field] = val;
    ghcb()[GHCB_BITMAP + field / 64] |= 1ULL << (field % 64);
}

static void vmgexit(void)
{
    asm volatile("rep; vmmcall" : : : "memory");
}

uint64_t sev_msr_protocol(uint64_t request)
{
    uint64_t old = sev_rdmsr(MSR_SEV_GHCB), answer;

    sev_wrmsr(MSR_SEV_GHCB, request);
    vmgexit();
    answer = sev_rdmsr(MSR_SEV_GHCB);
    sev_wrmsr(MSR_SEV_GHCB, old);
    return answer;
}

static void ghcb_begin(uint64_t code, uint64_t info1, uint64_t info2)
{
    ghcb()[GHCB_BITMAP] = 0;
    ghcb()[GHCB_BITMAP + 1] = 0;
    ghcb_put(GHCB_EXITCODE, code);
    ghcb_put(GHCB_EXITINFO1, info1);
    ghcb_put(GHCB_EXITINFO2, info2);
}

static uint64_t event(uint64_t code, uint64_t info1, uint64_t info2,
                      uint64_t rax)
{
    ghcb_begin(code, info1, info2);
    ghcb_put(GHCB_RAX, rax);
    vmgexit();
    return ghcb()[GHCB_EXITINFO1];
}

uint64_t sev_event(uint64_t code, uint64_t info1, uint64_t info2,
                   uint64_t rax)
{
    uint64_t result = event(code, info1, info2, rax);

    last_info2 = ghcb()[GHCB_EXITINFO2];
    return result;
}

uint64_t sev_event_bare(uint64_t code, uint64_t info1, uint64_t info2)
{
    ghcb_begin(code, info1, info2);
    vmgexit();
    last_info2 = ghcb()[GHCB_EXITINFO2];
    return ghcb()[GHCB_EXITINFO1];
}

uint64_t sev_event_regs(uint64_t code, uint64_t info1, uint64_t info2,
                        uint64_t regs[4])
{
    static const int fields[] = { GHCB_RAX, GHCB_RBX, GHCB_RCX, GHCB_RDX };

    ghcb_begin(code, info1, info2);
    for (int i = 0; i < 4; i++) {
        ghcb_put(fields[i], regs[i]);
    }
    vmgexit();
    for (int i = 0; i < 4; i++) {
        regs[i] = ghcb()[fields[i]];
    }
    last_info2 = ghcb()[GHCB_EXITINFO2];
    return ghcb()[GHCB_EXITINFO1];
}

uint64_t sev_event_info2(void)
{
    return last_info2;
}

uint64_t sev_mmio_read(uint64_t gpa, int len)
{
    ghcb_begin(EXIT_MMIO_READ, gpa, len);
    ghcb_put(GHCB_SCRATCH, (sev_ghcb | ghcb_mark) + GHCB_BUFFER);
    ghcb()[GHCB_BUFFER / 8] = 0;
    vmgexit();
    return ghcb()[GHCB_BUFFER / 8];
}

void sev_mmio_write(uint64_t gpa, int len, uint64_t val)
{
    ghcb_begin(EXIT_MMIO_WRITE, gpa, len);
    ghcb_put(GHCB_SCRATCH, (sev_ghcb | ghcb_mark) + GHCB_BUFFER);
    ghcb()[GHCB_BUFFER / 8] = val;
    vmgexit();
}

void sev_msr_event(uint32_t msr, uint64_t val)
{
    ghcb_begin(EXIT_MSR, 1, 0);
    ghcb_put(GHCB_RAX, (uint32_t)val);
    ghcb_put(GHCB_RCX, msr);
    ghcb_put(GHCB_RDX, val >> 32);
    vmgexit();
}

uint64_t sev_page_state_entries(uint64_t *entries, unsigned int count,
                                uint16_t *cur)
{
    ghcb_begin(EXIT_PSC, 0, 0);
    ghcb_put(GHCB_SCRATCH, (sev_ghcb | ghcb_mark) + GHCB_BUFFER);
    /* The first and last entry, and the entries (4.1.6). */
    ghcb()[GHCB_BUFFER / 8] = *cur | (uint64_t)(count - 1) << 16;
    for (unsigned int i = 0; i < count; i++) {
        ghcb()[GHCB_BUFFER / 8 + 1 + i] = entries[i];
    }
    vmgexit();
    *cur = ghcb()[GHCB_BUFFER / 8];
    for (unsigned int i = 0; i < count; i++) {
        entries[i] = ghcb()[GHCB_BUFFER / 8 + 1 + i];
    }
    return ghcb()[GHCB_EXITINFO2];
}

uint64_t sev_page_state_entry(uint64_t entry)
{
    uint16_t cur = 0;

    return sev_page_state_entries(&entry, 1, &cur);
}

uint64_t sev_page_state(uint64_t gpa, bool huge, bool private)
{
    return sev_page_state_entry(gpa | (private ? 1ULL : 2ULL) << 52 |
                                (uint64_t)huge << 56);
}

uint32_t sev_cpuid(uint32_t leaf, int reg)
{
    /* SEV-SNP Firmware ABI, 56860 rev. 1.60, Tables 20 and 78. */
    const uint32_t *page = (const uint32_t *)(uintptr_t)SEV_CPUID;

    if (!(status & SEV_STATUS_SNP)) {
        return sev_msr_protocol((uint64_t)leaf << 32 | (uint64_t)reg << 30 |
                                GHCB_MSR_CPUID) >> 32;
    }
    for (uint32_t i = 0; i < page[0]; i++) {
        const uint32_t *entry = page + 4 + i * 12;

        if (entry[0] == leaf) {
            return entry[6 + reg];
        }
    }
    return 0;
}

/* Virtual TOM, where it is the bit of shared addresses. */
static uint64_t vtom_bit;

void sev_map(uint64_t addr, bool private)
{
    uint64_t mark = private ? SEV_C_BIT : 0;

    if (status & SEV_STATUS_VTOM) {
        mark = private ? 0 : vtom_bit;
    }
    sev_pt[addr >> 12] = (addr & ~0xfffULL) | mark | 3;
    asm volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

static void out(uint16_t port, uint8_t val)
{
    if (status & SEV_STATUS_ES) {
        event(EXIT_IOIO, (uint64_t)port << 16 | IOIO_SIZE_8, 0, val);
    } else {
        asm volatile("outb %0, %1" : : "a"(val), "Nd"(port));
    }
}

void __sys_outc(char c)
{
    out(PORT_DEBUGCON, c);
}

void sev_init(void)
{
    status = sev_rdmsr(MSR_SEV_STATUS);
    if (!(status & SEV_STATUS_ES)) {
        return;
    }
    if (status & SEV_STATUS_VTOM && sev_cpuid(0x8000001f, 0) & 1 << 18) {
        /* Above all of the memory, it marks the shared view of a page. */
        vtom_bit = sev_rdmsr(MSR_SEV_VTOM);
        vtom_bit = vtom_bit > SEV_GHCB_VTOM ? vtom_bit : 0;
    }
    if (status & SEV_STATUS_VTOM && !vtom_bit) {
        sev_ghcb = SEV_GHCB_VTOM;
        sev_pdpt[SEV_GHCB_VTOM >> 30] = SEV_GHCB_VTOM | 0x83;
    } else {
        sev_map(sev_ghcb, false);
    }
    if (status & SEV_STATUS_SNP) {
        /* The page has been private, but never validated. */
        sev_msr_protocol(sev_ghcb | PSC_SHARED | GHCB_MSR_PSC);
        sev_msr_protocol(sev_ghcb | GHCB_MSR_REG_GPA);
    }
    for (int i = 0; i < 512; i++) {
        ghcb()[i] = 0;
    }
    /* The protocol's version 2, in the upper word, and usage 0. */
    ghcb()[511] = 2ULL << 16;
    sev_wrmsr(MSR_SEV_GHCB, sev_ghcb);
}

void sev_mark_ghcb(uint64_t bit)
{
    ghcb_mark = bit;
    sev_msr_protocol(sev_ghcb | bit | GHCB_MSR_REG_GPA);
    sev_wrmsr(MSR_SEV_GHCB, sev_ghcb | bit);
}

void sev_exit(int val)
{
    if (!val) {
        ml_printf("PASS\n");
    }
    out(PORT_EXIT, val);
    for (;;) {
        asm volatile("hlt");
    }
}

void sev_unexpected(void)
{
    ml_printf("exception %lx, error %lx, cr2 %lx, rip %lx\n", sev_exc.vector,
              sev_exc.error, sev_exc.cr2, sev_exc.rip);
    sev_exit(1);
}

void sev_check(const char *what, uint64_t got, uint64_t want)
{
    if (got != want) {
        ml_printf("FAIL %s: %lx, expected %lx\n", what, got, want);
        sev_errors++;
    } else {
        ml_printf("ok %s\n", what);
    }
}

void sev_vmsa_segment(uint64_t *vmsa, int field, uint16_t selector,
                      uint16_t attrib)
{
    vmsa[field] = selector | (uint64_t)attrib << 16 | 0xffffffffULL << 32;
}

void sev_vmsa_init(uint64_t *vmsa, void (*entry)(void), void *stack_top)
{
    struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } table;

    for (int i = 0; i < 512; i++) {
        vmsa[i] = 0;
    }
    sev_vmsa_segment(vmsa, VMSA_ES, 16, 0xc93);
    sev_vmsa_segment(vmsa, VMSA_CS, 24, 0xa9b);
    sev_vmsa_segment(vmsa, VMSA_SS, 16, 0xc93);
    sev_vmsa_segment(vmsa, VMSA_DS, 16, 0xc93);
    sev_vmsa_segment(vmsa, VMSA_TR, 0, 0x8b);
    /* The GDT and the IDT: the limit is the upper half, then the base. */
    asm volatile("sgdt %0" : "=m"(table));
    vmsa[0x060 / 8] = (uint64_t)table.limit << 32;
    vmsa[0x068 / 8] = table.base;
    asm volatile("sidt %0" : "=m"(table));
    vmsa[0x080 / 8] = (uint64_t)table.limit << 32;
    vmsa[0x088 / 8] = table.base;
    vmsa[VMSA_EFER] = EFER_SVME | EFER_LMA | EFER_LME;
    asm volatile("movq %%cr0, %0" : "=r"(vmsa[VMSA_CR0]));
    asm volatile("movq %%cr3, %0" : "=r"(vmsa[VMSA_CR3]));
    asm volatile("movq %%cr4, %0" : "=r"(vmsa[VMSA_CR4]));
    vmsa[VMSA_DR6] = 0xffff0ff0;
    vmsa[VMSA_DR7] = 0x400;
    vmsa[VMSA_RFLAGS] = 2;
    vmsa[VMSA_RIP] = (uintptr_t)entry;
    vmsa[VMSA_RSP] = (uintptr_t)stack_top - 8;
    vmsa[VMSA_G_PAT] = 0x0007040600070406;
    vmsa[VMSA_FEATURES] = sev_rdmsr(MSR_SEV_STATUS) >> 2;
    vmsa[VMSA_XCR0] = 1;
    /* The tag word is the upper half's lower word, the control word next. */
    vmsa[VMSA_MXCSR] = 0x1f80 | 0xffffULL << 32;
    vmsa[VMSA_MXCSR + 1] = 0x37f;
}

uint32_t sev_rmpadjust(uint64_t addr, unsigned int vmpl, uint32_t perm)
{
    uint64_t rax = addr;

    SEV_TRY(".byte 0xf3, 0x0f, 0x01, 0xfe",
            "+a"(rax) : "c"(0), "d"(vmpl | (uint64_t)(perm & 0xff) << 8 |
                                    (perm & RMP_VMSA)) : "cc", "memory");
    return sev_exc.vector == -1 ? rax : -1;
}

uint32_t sev_pvalidate(uint64_t addr, bool huge, bool validate)
{
    uint64_t rax = addr;

    SEV_TRY("pvalidate", "+a"(rax) : "c"(huge), "d"(validate)
            : "cc", "memory");
    return sev_exc.vector == -1 ? rax : -1;
}

uint32_t sev_ap_create(uint64_t *vmsa, uint32_t apic_id, unsigned int vmpl)
{
    return sev_event(EXIT_AP_CREATION,
                     (uint64_t)apic_id << 32 | vmpl << 16 | AP_CREATE,
                     (uintptr_t)vmsa, vmsa[VMSA_FEATURES]);
}

uint32_t sev_ap_destroy(uint32_t apic_id, unsigned int vmpl)
{
    return sev_event(EXIT_AP_CREATION,
                     (uint64_t)apic_id << 32 | vmpl << 16 | AP_DESTROY, 0, 0);
}

/* volatile, as another vCPU writes it */
bool sev_wait(const volatile uint32_t *flag, uint32_t val)
{
    for (uint64_t i = 0; i < 20000000 && *flag != val; i++) {
        asm volatile("pause");
    }
    return *flag == val;
}
