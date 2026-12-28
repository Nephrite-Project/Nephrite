/*
 * Confidential guests under TCG: SEV, SEV-ES, and SEV-SNP guests and TDs
 *
 * Nephrite plays the processor, the firmware (the AMD Secure Processor's or
 * the TDX module), and the hypervisor that such a guest expects; the guest
 * does not run nested, as it would on a processor's own support.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_I386_TCG_COCO_H
#define TARGET_I386_TCG_COCO_H

#include "cpu.h"
#include "system/ramblock.h"

/*
 * What the guest's memory is tagged with, by ram_addr: a page's guard bit
 * (RAMBlock.guard_bmap) is set where
 *
 * - under SEV and SEV-ES, its memory holds what accesses with the C-bit see,
 *   and those without it, and devices, meet the ciphertext; where clear, it
 *   holds what DRAM would, and accesses with the C-bit decrypt it;
 * - under SEV-SNP, the page is assigned to the guest in the RMP, and in a TD,
 *   it is private. Nothing else reaches it.
 *
 * SEV-SNP's and TDX's further state of a page:
 */
#define COCO_PAGE_VALIDATED     (1U << 0)   /* TDX: accepted */
#define COCO_PAGE_VMSA          (1U << 1)
#define COCO_PAGE_FRESH         (1U << 2)   /* contents undefined so far */
#define COCO_PAGE_2M            (1U << 3)   /* assigned as part of 2 MiB */
/* The permissions of VMPL N, 1 to 3, which VMPL0 always has all of. */
#define COCO_PAGE_PERM_SHIFT(n) (8 * (n))
#define COCO_PERM_READ          (1U << 0)
#define COCO_PERM_WRITE         (1U << 1)
#define COCO_PERM_EXEC_USER     (1U << 2)
#define COCO_PERM_EXEC_SUPER    (1U << 3)
#define COCO_PERM_SSS           (1U << 4)
#define COCO_PERM_ALL           0x1fU

typedef struct X86CocoState {
    X86CocoType type;
    /* One of them is set: private with the C-bit, or without TDX's S-bit. */
    uint64_t c_bit;
    uint64_t s_bit;
    /* SEV_FEATURES of the vCPUs. */
    uint64_t features;
    /* The rate that the guest's TSC is to have, or 0: TCG's. */
    uint32_t tsc_khz;
    /*
     * Virtual TOM of the vCPUs that the guest is launched with, and where the
     * guest's memory ends.
     */
    uint64_t vtom;
    uint64_t ram_top;
    /*
     * The hypervisor runs vCPUs at other VMPLs than 0, whose VMSAs can have
     * these SEV_FEATURES beyond the launch's.
     */
    bool multi_vmpl;
    uint64_t vmpl_features;
    /*
     * The VMPL whose APICs the interrupts of devices go to, as the user has it,
     * or -1.
     */
    int device_vmpl;
    /* The host converts no page that the guest did not ask it to. */
    bool strict;
    /* It does page state changes bit by bit, and tells of needless ones. */
    bool page_state_debug;
} X86CocoState;

extern X86CocoState x86_coco;

typedef enum X86CocoResult {
    /* The access goes on, with the attributes given. */
    COCO_ACCESS_OK,
    /* Nothing backs the address with memory. */
    COCO_ACCESS_MMIO,
    /* A write to memory that is read-only. */
    COCO_ACCESS_ROM,
    /* A private access to a shared page, or the other way around. */
    COCO_ACCESS_CONVERT,
    /* A private page that the guest has yet to validate or accept. */
    COCO_ACCESS_UNACCEPTED,
    /* The VMPL lacks the permission. */
    COCO_ACCESS_DENIED,
} X86CocoResult;

typedef struct X86CocoAccess {
    /* Without the C-bit or S-bit. */
    hwaddr gpa;
    MMUAccessType type;
    bool priv;
    bool user;
    /* An access to the supervisor shadow stack. */
    bool sss;
    bool secure;
    bool probe;
    /* Out: attributes to add, and the permissions left. */
    MemTxAttrs attrs;
    int prot;
} X86CocoAccess;

/* accel init: what the machine's guest is. */
void x86_coco_init(X86CocoType type, uint64_t c_bit, uint64_t s_bit);
void x86_coco_cpu_realize(X86CPU *cpu);

static inline bool x86_coco_is_sev_es(const CPUX86State *env)
{
    return env->coco.type == X86_COCO_SEV_ES ||
           env->coco.type == X86_COCO_SEV_SNP;
}

uint64_t x86_coco_sev_status(CPUX86State *env);

/* Virtual TOM (24593 rev. 3.46, 15.36.8): the bits that count. */
#define X86_COCO_VTOM_MASK      MAKE_64BIT_MASK(21, 31)
/* Whether MSR C001_0135h is there. */
bool x86_coco_vtom_msr(CPUX86State *env);

/* The rate of TCG's TSC, and an 8.32 number that makes KHZ of it. */
uint32_t x86_coco_tsc_khz(void);
uint64_t x86_coco_tsc_scale(uint32_t khz);
/*
 * Secure TSC: MSR C001_0134h, GUEST_TSC_FREQ, in MHz, and TSC_FACTOR, by how
 * many hundred-thousandths the TSC is slower than that.
 */
uint32_t x86_coco_tsc_freq(uint32_t *factor);

/*
 * An instruction or event that the hypervisor or the TDX module takes, by its
 * SVM exit code: #VC or #VE where the guest has to handle it.
 */
void x86_coco_check_intercept(CPUX86State *env, uint32_t type,
                              uint64_t param, uintptr_t ra);
/* Whether the guest reaches the MSR itself, as its VMSA holds it. */
bool x86_coco_msr_direct(CPUX86State *env, uint32_t msr, bool write);
/* The hypervisor's access to a device for the guest. */
void x86_coco_mmio(CPUX86State *env, hwaddr gpa, void *buf, unsigned int len,
                   bool write);
/* What KVM's emulation of a SEV guest's access to a device can end in. */
void x86_sev_emulate_access(CPUX86State *env, vaddr linear, bool write,
                            uintptr_t ra);
/* INIT and SIPI, which reach no register of a vCPU whose state is encrypted. */
void x86_coco_init_ipi(X86CPU *cpu);
void x86_coco_sipi(X86CPU *cpu);

/* ghcb.c */
void x86_ghcb_reset(CPUX86State *env);
/* A new guest starts. */
void x86_ghcb_restart(void);
void x86_ghcb_hold_sipi(CPUX86State *env);

/* TDX: tdx_module.c. */
void x86_tdx_check_intercept(CPUX86State *env, uint32_t type, uint64_t param,
                             uintptr_t ra);
void x86_tdx_check_cr(CPUX86State *env, int reg, uint64_t val, uintptr_t ra);
/*
 * MSR accesses, with the exceptions that they are: whether nothing is left to
 * do for the processor.
 */
bool x86_tdx_rdmsr(CPUX86State *env, uint32_t msr, uint64_t *val,
                   uintptr_t ra);
bool x86_tdx_wrmsr(CPUX86State *env, uint32_t msr, uint64_t *val,
                   uintptr_t ra);
G_NORETURN void x86_tdx_vmcall(CPUX86State *env, uintptr_t ra);

/* SEV-SNP: snp_fw.c, and vmpl.c for the vCPUs' VMSAs. */
uint64_t x86_snp_guest_request(hwaddr req, hwaddr resp);
void x86_snp_reset(CPUX86State *env);
/* The vCPU is launched with a VMSA in the guest's memory, or, for 0, none. */
void x86_snp_launch(CPUX86State *env, hwaddr gpa);
void x86_snp_init_ipi(CPUX86State *env);
bool x86_snp_run_vmpl(CPUX86State *env, uint64_t vmpl);
/* Whether a vCPU runs from a VMSA in this memory right now, under RCU. */
bool x86_snp_vmsa_in_use(hwaddr gpa, hwaddr size);
/* The other VMPL that takes the hypervisor's events, or -1. */
int x86_snp_event_vmpl(const CPUX86State *env);
/*
 * Whether another VMPL has to run now, which the vCPU goes to at the next
 * instruction boundary: for a guest with several, whenever the hypervisor may
 * have something for one.
 */
void x86_snp_poll(CPUX86State *env);
bool x86_snp_ap_creation(CPUX86State *env, uint64_t info1, hwaddr vmsa,
                         uint64_t features);

/* The VMSA of a SEV-SNP guest's vCPU: vmsa.c. */
struct sev_es_save_area;
/* Why VMRUN refuses it, which is to have the features ALLOWED, or NULL. */
const char *x86_vmsa_illegal(CPUX86State *env,
                             const struct sev_es_save_area *v,
                             uint64_t allowed);
void x86_vmsa_load(CPUX86State *env, const struct sev_es_save_area *v);
void x86_vmsa_save(CPUX86State *env, struct sev_es_save_area *v,
                   uint64_t exit_code);
/* Applies or removes VMSA register protection, where V has it. */
void x86_vmsa_tweak(struct sev_es_save_area *v);
void x86_vmsa_tweak_bitmap(uint8_t bitmap[64]);

/*
 * SEV-SNP's Restricted Injection: restricted.c. The hypervisor looks at what
 * the guest did to its doorbell page, before an explicit EOI for EOI; rings,
 * which tells whether it did; and answers the doorbell page's events.
 */
void x86_doorbell_sync(CPUX86State *env, bool eoi);
bool x86_doorbell_ring(CPUX86State *env);
bool x86_doorbell_waiting(CPUX86State *env);
bool x86_doorbell_set(CPUX86State *env, hwaddr gpa);
/* Whether it would ring for a VMPL that does not run. */
bool x86_doorbell_event(CPUX86State *env, const X86CocoVMPL *v);

/*
 * SEV-SNP's Alternate Injection: alternate.c. VMRUN and #VMEXIT by the VMSA,
 * and the events from there; cpu.h has x86_alternate_pending().
 */
const char *x86_alternate_illegal(const struct sev_es_save_area *v);
void x86_alternate_load(CPUX86State *env, const struct sev_es_save_area *v);
void x86_alternate_save(CPUX86State *env, struct sev_es_save_area *v);
bool x86_alternate_event(CPUX86State *env, int request);

/* SEV-SNP's Secure AVIC: savic.c, and avic.c, which asks it for the page. */
bool x86_savic_ctl_valid(uint64_t ctl);
void x86_savic_load(CPUX86State *env, uint64_t ctl);
uint32_t *x86_savic_register(CPUX86State *env, unsigned int reg, uintptr_t ra);
G_NORETURN void x86_savic_exit(CPUX86State *env, uint64_t code, bool trap,
                               uintptr_t ra);
void x86_savic_enter(CPUX86State *env);
bool x86_savic_take_nmi(CPUX86State *env);

/*
 * paravisor.c: the paravisor's answer to a read of an MSR, whether it ignores
 * a write, and where the guest-physical address GPA leads, which has the bit
 * that marks shared memory or not.
 */
bool x86_paravisor_rdmsr(uint32_t msr, uint64_t *val);
bool x86_paravisor_ignores_wrmsr(uint32_t msr);
hwaddr x86_paravisor_gpa(CPUX86State *env, hwaddr gpa, bool probe,
                         uintptr_t ra);

/* coco_mem.c */
void coco_mem_init(void);
/* The memory of a new guest in the place of the last one, all as at first. */
void coco_mem_restart(void);
void coco_mem_cpu_init(CPUState *cs);
/* The RAM block that the guest-physical address is in, or NULL. */
RAMBlock *coco_ram_block(hwaddr gpa, ram_addr_t *offset, bool *writable);
X86CocoResult coco_mem_access(CPUX86State *env, X86CocoAccess *a);

G_NORETURN void x86_tdx_mmio(CPUX86State *env, X86CocoAccess *a, vaddr linear,
                             uintptr_t ra);
G_NORETURN void x86_tdx_pending(CPUX86State *env, X86CocoAccess *a,
                                vaddr linear, uintptr_t ra);
/* HOW the guest accessed the page, for the message of a strict host. */
void x86_coco_implicit_convert(CPUX86State *env, hwaddr gpa, bool to_private,
                               const char *how, uintptr_t ra);
/*
 * Where LINEAR lies by the guest's page tables, for an instruction's operand
 * that is a page, not its contents: with the faults of a load.
 */
hwaddr x86_coco_translate(CPUX86State *env, vaddr linear, bool *priv,
                          uintptr_t ra);
/* The hypervisor cannot go on with the guest: the VM stops. */
void x86_coco_stop(CPUState *cs, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
G_NORETURN void x86_coco_fatal(CPUX86State *env, uintptr_t ra,
                               const char *fmt, ...) G_GNUC_PRINTF(3, 4);

/* Ends the instruction whose access coco_mem_access() did not let through. */
G_NORETURN void x86_coco_access_fault(CPUX86State *env, X86CocoAccess *a,
                                      X86CocoResult result, vaddr linear,
                                      uintptr_t ra);

/* SEV's launch: encrypts what a RAM block holds, in place. */
void coco_sev_new_key(void);
void coco_sev_encrypt(RAMBlock *rb, ram_addr_t offset, size_t len);
void coco_sev_ram_add(RAMBlock *rb);

/*
 * The state of the 4 KiB page at GPA, for SEV-SNP and TDX: NULL where no RAM
 * is there. The flags change with the other vCPUs out of guest code, or by
 * the guest's own instructions, which the page's owner orders.
 */
uint32_t *coco_page_flags(hwaddr gpa, RAMBlock **prb, ram_addr_t *poffset);
bool coco_page_private(hwaddr gpa);
/*
 * Hands LEN bytes at GPA over, with the other vCPUs out of guest code. Under
 * SEV and SEV-ES, the page at GPA is from then on kept as that view has it.
 */
void coco_convert(hwaddr gpa, uint64_t len, bool to_private, bool as_2m);
void coco_smash(hwaddr gpa);
/* Private memory that the guest was not launched with becomes shared. */
void coco_private_withdraw(void);
/* Private memory as the guest or the firmware reads and writes it. */
bool coco_private_read(hwaddr gpa, void *buf, size_t len);
bool coco_private_write(hwaddr gpa, const void *buf, size_t len);
void coco_private_ram_add(RAMBlock *rb);

#endif
