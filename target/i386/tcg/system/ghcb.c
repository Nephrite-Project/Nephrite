/*
 * SEV-ES's and SEV-SNP's guest-hypervisor communication, for TCG
 *
 * The hypervisor's side of the SEV-ES Guest-Hypervisor Communication Block
 * Standardization, AMD 56421 rev. 2.04, which its section numbers and tables
 * below are of. Where it leaves a choice, this does what Linux 7.3's KVM does.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "cpu.h"
#include "coco.h"
#include "accel/tcg/confidential.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/helper-proto.h"
#include "exec/target_page.h"
#include "sev.h"
#include "svm.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/runstate.h"
#include "tcg/helper-tcg.h"

#define GHCB_VERSION_MAX 2
#define GHCB_VERSION_MIN 1

/* The GHCB MSR protocol (Table 2). */
#define GHCB_MSR_INFO_MASK          0xfffULL
#define GHCB_MSR_SEV_INFO           0x001
#define GHCB_MSR_SEV_INFO_REQ       0x002
#define GHCB_MSR_CPUID_REQ          0x004
#define GHCB_MSR_CPUID_RESP         0x005
#define GHCB_MSR_RESET_HOLD_REQ     0x006
#define GHCB_MSR_RESET_HOLD_RESP    0x007
#define GHCB_MSR_PREF_GPA_REQ       0x010
#define GHCB_MSR_PREF_GPA_RESP      0x011
#define GHCB_MSR_REG_GPA_REQ        0x012
#define GHCB_MSR_REG_GPA_RESP       0x013
#define GHCB_MSR_PSC_REQ            0x014
#define GHCB_MSR_PSC_RESP           0x015
#define GHCB_MSR_RUN_VMPL_REQ       0x016
#define GHCB_MSR_RUN_VMPL_RESP      0x017
#define GHCB_MSR_UNREG_GPA_REQ      0x018
#define GHCB_MSR_UNREG_GPA_RESP     0x019
#define GHCB_MSR_HV_FT_REQ          0x080
#define GHCB_MSR_HV_FT_RESP         0x081
#define GHCB_MSR_TERM_REQ           0x100

/* FEATURES (Table 1). */
#define GHCB_FT_SNP                 (1ULL << 0)
#define GHCB_FT_SNP_AP_CREATION     (1ULL << 1)
#define GHCB_FT_SNP_RESTRICTED      (1ULL << 2)
#define GHCB_FT_SNP_TIMER           (1ULL << 3)
#define GHCB_FT_APIC_IDS            (1ULL << 4)
#define GHCB_FT_SNP_MULTI_VMPL      (1ULL << 5)
#define GHCB_FT_UNREGISTER          (1ULL << 8)

/* The GHCB page (Table 3). */
#define GHCB_CPL                    0x0cb
#define GHCB_RAX                    0x1f8
#define GHCB_RCX                    0x308
#define GHCB_RDX                    0x310
#define GHCB_RBX                    0x318
#define GHCB_SW_EXITCODE            0x390
#define GHCB_SW_EXITINFO1           0x398
#define GHCB_SW_EXITINFO2           0x3a0
#define GHCB_SW_SCRATCH             0x3a8
#define GHCB_XCR0                   0x3e8
#define GHCB_VALID_BITMAP           0x3f0
#define GHCB_SHARED_BUFFER          0x800
#define GHCB_SHARED_BUFFER_END      0xff0
#define GHCB_VERSION                0xffa
#define GHCB_USAGE                  0xffc

/* SW_EXITCODE beyond SVM's exit codes (Table 7). */
#define GHCB_EXIT_MMIO_READ         0x80000001
#define GHCB_EXIT_MMIO_WRITE        0x80000002
#define GHCB_EXIT_NMI_COMPLETE      0x80000003
#define GHCB_EXIT_RESET_HOLD        0x80000004
#define GHCB_EXIT_JUMP_TABLE        0x80000005
#define GHCB_EXIT_PSC               0x80000010
#define GHCB_EXIT_GUEST_REQUEST     0x80000011
#define GHCB_EXIT_EXT_GUEST_REQUEST 0x80000012
#define GHCB_EXIT_AP_CREATION       0x80000013
#define GHCB_EXIT_DOORBELL_PAGE     0x80000014
#define GHCB_EXIT_HV_IPI            0x80000015
#define GHCB_EXIT_HV_TIMER          0x80000016
#define GHCB_EXIT_APIC_IDS          0x80000017
#define GHCB_EXIT_RUN_VMPL          0x80000018
#define GHCB_EXIT_SECURE_AVIC       0x8000001a
#define GHCB_EXIT_HV_FEATURES       0x8000fffd
#define GHCB_EXIT_TERM_REQUEST      0x8000fffe
#define GHCB_EXIT_UNSUPPORTED       0x8000ffff

/* Why a VMGEXIT was malformed (Table 8). */
#define GHCB_ERR_NOT_REGISTERED     1
#define GHCB_ERR_USAGE              2
#define GHCB_ERR_SCRATCH            3
#define GHCB_ERR_MISSING_INPUT      4
#define GHCB_ERR_INPUT              5
#define GHCB_ERR_EVENT              6

/* A Page State Change's failures (4.1.6). */
#define PSC_ERR_HEADER              (1ULL << 32 | 1)
#define PSC_ERR_ENTRY               (1ULL << 32 | 2)
#define PSC_ERR_UNCHANGED           (3ULL << 32 | 1)
#define PSC_ERR_GENERIC             (0x100ULL << 32)
#define PSC_MAX_ENTRIES             253
#define PSC_PRIVATE                 1
#define PSC_SHARED                  2
#define PSC_UNSMASH                 4

/* The #HV Timer's registers, by the x2APIC's MSRs (4.1.12). */
#define HV_TIMER_LVT                (1 << 0)
#define HV_TIMER_DIVIDE             (1 << 1)
#define HV_TIMER_INITIAL            (1 << 2)
#define HV_TIMER_CURRENT            (1 << 3)
#define MSR_X2APIC_LVT_TIMER        (MSR_APIC_START + 0x32)
#define MSR_X2APIC_DIVIDE           (MSR_APIC_START + 0x3e)
#define MSR_X2APIC_INITIAL          (MSR_APIC_START + 0x38)
#define MSR_X2APIC_CURRENT          (MSR_APIC_START + 0x39)
#define MSR_X2APIC_ICR              (MSR_APIC_START + 0x30)
#define MSR_X2APIC_EOI              (MSR_APIC_START + 0x0b)

/* In a guest message's header (SEV-SNP ABI 56860 rev. 1.58, Table 100). */
#define SNP_MSG_TYPE                0x34
#define SNP_MSG_REPORT_REQ          5

/* What the GHCB protocol keeps for the whole guest. */
static uint64_t ap_jump_table;

typedef struct GHCB {
    CPUX86State *env;
    hwaddr gpa;
    uint64_t code;
    uint64_t info1;
    uint64_t info2;
    uint64_t rax, rbx, rcx, rdx;
    uint8_t valid[16];
    uint8_t page[4096];
} GHCB;

/*
 * FEATURES: what Linux 7.3's KVM has, and what the guest object's options have
 * the hypervisor do beyond that.
 */
static uint64_t ghcb_features(void)
{
    uint64_t features = GHCB_FT_SNP | GHCB_FT_SNP_AP_CREATION;

    if (x86_coco.features & SVM_SEV_FEAT_RESTRICTED_INJ) {
        features |= GHCB_FT_SNP_RESTRICTED | GHCB_FT_SNP_TIMER |
                    GHCB_FT_APIC_IDS;
    }
    if (x86_coco.multi_vmpl) {
        features |= GHCB_FT_SNP_MULTI_VMPL | GHCB_FT_APIC_IDS |
                    GHCB_FT_UNREGISTER;
    }
    return features;
}

/*
 * The hypervisor reaches the guest's shared memory, as devices do, by either
 * of the addresses that it has there with virtual TOM.
 */
static bool shared_rw(hwaddr gpa, void *buf, size_t len, bool write)
{
    return address_space_rw(&address_space_memory, x86_coco_vtom_gpa(gpa),
                            MEMTXATTRS_UNSPECIFIED, buf, len, write) ==
           MEMTX_OK;
}

/*
 * A host with implicit-conversion=off reaches no page that the guest still has
 * as private, where another one reads zeroes (WHAT the page is for).
 */
static void strict_shared(CPUX86State *env, hwaddr gpa, const char *what)
{
    if (x86_coco.strict && env->coco.type == X86_COCO_SEV_SNP &&
        coco_page_private(x86_coco_vtom_gpa(gpa))) {
        x86_coco_fatal(env, 0, "implicit-conversion=off: the %s at 0x%"
                       HWADDR_PRIx " that CPU %d gives with the VMGEXIT before "
                       "0x%" PRIx64 " is private", what, gpa & TARGET_PAGE_MASK,
                       env_cpu(env)->cpu_index, (uint64_t)env->eip);
    }
}

/*
 * What such a host ends the guest for as well: a GHCB that was not registered,
 * as 2.3.2 has it, though KVM only answers with an error, and one of a SEV-ES
 * guest that it reads as ciphertext.
 */
static void strict_ghcb(CPUX86State *env, hwaddr gpa, const uint8_t *page)
{
    const char *why = NULL;

    if (!x86_coco.strict) {
        return;
    }
    if (env->coco.type == X86_COCO_SEV_SNP) {
        if (env->coco.ghcb_registered != x86_coco_vtom_gpa(gpa)) {
            why = "was not registered";
        }
    } else if (ldl_le_p(page + GHCB_USAGE)) {
        why = "has no valid usage, as if it were not shared";
    }
    if (why) {
        x86_coco_fatal(env, 0, "implicit-conversion=off: the GHCB at 0x%"
                       HWADDR_PRIx " that CPU %d uses with the VMGEXIT before "
                       "0x%" PRIx64 " %s (usage 0x%x, version %u)", gpa,
                       env_cpu(env)->cpu_index, (uint64_t)env->eip, why,
                       ldl_le_p(page + GHCB_USAGE),
                       lduw_le_p(page + GHCB_VERSION));
    }
}

/*
 * Nor does such a host look over bits of an MSR protocol request that must be
 * zero, which KVM ignores: those of GHCBData, REQUEST[63:12], in MBZ.
 */
static void strict_request(CPUX86State *env, uint64_t request, uint64_t mbz)
{
    if (x86_coco.strict && (request & mbz)) {
        x86_coco_fatal(env, 0, "implicit-conversion=off: the MSR protocol "
                       "request 0x%" PRIx64 " that CPU %d makes with the "
                       "VMGEXIT before 0x%" PRIx64 " has reserved bits set",
                       request, env_cpu(env)->cpu_index, (uint64_t)env->eip);
    }
}

static bool ghcb_valid(const GHCB *g, unsigned int field)
{
    return g->valid[field / 64] & (1 << (field / 8 % 8));
}

static uint64_t ghcb_get(const GHCB *g, unsigned int field)
{
    return ghcb_valid(g, field) ? ldq_le_p(g->page + field) : 0;
}

static void ghcb_set(GHCB *g, unsigned int field, uint64_t val)
{
    stq_le_p(g->page + field, val);
    g->page[GHCB_VALID_BITMAP + field / 64] |= 1 << (field / 8 % 8);
}

static void ghcb_result(GHCB *g, uint64_t info1, uint64_t info2)
{
    ghcb_set(g, GHCB_SW_EXITINFO1, info1);
    ghcb_set(g, GHCB_SW_EXITINFO2, info2);
}

/* The hypervisor asks the guest for an exception, without an error code. */
static void ghcb_exception(GHCB *g, int vector)
{
    ghcb_result(g, 1, vector | SVM_EVTINJ_TYPE_EXEPT | (uint32_t)
                      SVM_EVTINJ_VALID);
}

static void ghcb_malformed(GHCB *g, int reason)
{
    qemu_log_mask(LOG_GUEST_ERROR, "GHCB: malformed VMGEXIT with code 0x%"
                  PRIx64 ", info 0x%" PRIx64 " 0x%" PRIx64 ": reason %d\n",
                  g->code, g->info1, g->info2, reason);
    ghcb_result(g, 2, reason);
}

/*
 * The scratch area's LEN bytes, which protocol version 2 wants within the
 * GHCB's shared buffer, or NULL.
 */
static uint8_t *ghcb_scratch(GHCB *g, uint64_t len)
{
    uint64_t gpa = ghcb_get(g, GHCB_SW_SCRATCH);
    uint64_t offset = x86_coco_vtom_gpa(gpa) - x86_coco_vtom_gpa(g->gpa);

    if (offset < GHCB_SHARED_BUFFER || offset > GHCB_SHARED_BUFFER_END ||
        len > GHCB_SHARED_BUFFER_END - offset) {
        ghcb_malformed(g, GHCB_ERR_SCRATCH);
        return NULL;
    }
    return g->page + offset;
}

/* Whether the state that Table 7 requires with the event is there. */
static bool ghcb_input_valid(const GHCB *g)
{
    bool rax = ghcb_valid(g, GHCB_RAX), rcx = ghcb_valid(g, GHCB_RCX);
    bool rdx = ghcb_valid(g, GHCB_RDX);

    if (!ghcb_valid(g, GHCB_SW_EXITCODE) ||
        !ghcb_valid(g, GHCB_SW_EXITINFO1) ||
        !ghcb_valid(g, GHCB_SW_EXITINFO2)) {
        return false;
    }
    switch (g->code) {
    case SVM_EXIT_WRITE_DR7:
        return rax;
    case SVM_EXIT_RDPMC:
        return rcx;
    case SVM_EXIT_CPUID:
        return rax && rcx && (g->rax != 0xd || ghcb_valid(g, GHCB_XCR0));
    case SVM_EXIT_IOIO:
        if (g->info1 & SVM_IOIO_STR_MASK) {
            return ghcb_valid(g, GHCB_SW_SCRATCH);
        }
        return (g->info1 & SVM_IOIO_TYPE_MASK) || rax;
    case SVM_EXIT_MSR:
        return rcx && (!g->info1 || (rax && rdx));
    case SVM_EXIT_VMMCALL:
        /* CPL is a byte of the quadword that its bit stands for. */
        return rax && ghcb_valid(g, GHCB_CPL);
    case SVM_EXIT_MONITOR:
        return rax && rcx && rdx;
    case SVM_EXIT_MWAIT:
        return rax && rcx;
    case GHCB_EXIT_AP_CREATION:
        return rax || (uint16_t)g->info1 == 2;
    case GHCB_EXIT_HV_TIMER:
        return g->info1 != 0 ||
               ((!(g->info2 & HV_TIMER_LVT) || rax) &&
                (!(g->info2 & HV_TIMER_DIVIDE) || ghcb_valid(g, GHCB_RBX)) &&
                (!(g->info2 & HV_TIMER_INITIAL) || rcx));
    case GHCB_EXIT_APIC_IDS:
        return rax;
    case GHCB_EXIT_SECURE_AVIC:
        return rax && (g->info1 || ghcb_valid(g, GHCB_RBX));
    case GHCB_EXIT_MMIO_READ:
    case GHCB_EXIT_MMIO_WRITE:
    case GHCB_EXIT_PSC:
        return ghcb_valid(g, GHCB_SW_SCRATCH);
    default:
        return true;
    }
}

static void ghcb_cpuid(CPUX86State *env, uint32_t leaf, uint32_t subleaf,
                       uint32_t r[4])
{
    cpu_x86_cpuid(env, leaf, subleaf, &r[0], &r[1], &r[2], &r[3]);
    x86_amd_cpuid_hide(env, leaf, subleaf, &r[0], &r[1], &r[2], &r[3]);
}

static void ghcb_ioio(GHCB *g)
{
    uint16_t port = g->info1 >> 16;
    unsigned int size = (g->info1 >> SVM_IOIO_SIZE_SHIFT) & 7;
    bool in = g->info1 & SVM_IOIO_TYPE_MASK;
    uint8_t buf[8], *data = buf;
    uint64_t count = 1;

    if (!size) {
        return;
    }
    if (g->info1 & SVM_IOIO_STR_MASK) {
        count = g->info2;
        if (count > GHCB_SHARED_BUFFER_END - GHCB_SHARED_BUFFER) {
            ghcb_malformed(g, GHCB_ERR_INPUT);
            return;
        }
        data = ghcb_scratch(g, count * size);
        if (!data) {
            return;
        }
    } else {
        stq_le_p(buf, in ? 0 : g->rax);
    }
    for (uint64_t i = 0; i < count; i++, data += size) {
        address_space_rw(&address_space_io, port,
                         cpu_get_mem_attrs(g->env), data, size, !in);
    }
    if (in && !(g->info1 & SVM_IOIO_STR_MASK)) {
        g->rax = ldq_le_p(buf);
    }
}

static void ghcb_msr(GHCB *g)
{
    CPUX86State *env = g->env;
    uint32_t msr = g->rcx;
    uint64_t val;

    /* What the VMSA holds, the hypervisor cannot reach. */
    if (x86_coco_msr_direct(env, msr, g->info1)) {
        ghcb_exception(g, EXCP0D_GPF);
        return;
    }
    if (g->info1 && msr == MSR_X2APIC_EOI) {
        x86_doorbell_sync(env, true);
    }
    if (g->info1 && msr == MSR_IA32_APICBASE &&
        (env->coco.features & (SVM_SEV_FEAT_SECURE_AVIC |
                               SVM_SEV_FEAT_RESTRICTED_INJ)) &&
        !(g->rax & MSR_IA32_APICBASE_EXTD)) {
        /* There is no APIC but in x2APIC mode. */
        ghcb_exception(g, EXCP0D_GPF);
    } else if (g->info1) {
        if (!x86_cpu_wrmsr(env, msr, (uint32_t)g->rax | g->rdx << 32)) {
            ghcb_exception(g, EXCP0D_GPF);
        }
    } else if (x86_cpu_rdmsr(env, msr, &val)) {
        g->rax = (uint32_t)val;
        g->rdx = val >> 32;
    } else {
        ghcb_exception(g, EXCP0D_GPF);
    }
}

static void ghcb_mmio(GHCB *g, bool write)
{
    uint8_t *data;

    if (!g->info2) {
        return;
    }
    if (g->info2 > 8) {
        ghcb_malformed(g, GHCB_ERR_INPUT);
        return;
    }
    data = ghcb_scratch(g, g->info2);
    if (data) {
        x86_coco_mmio(g->env, g->info1, data, g->info2, write);
    }
}

/*
 * A Page State Change of LEN bytes at GPA. Every other vCPU is out of guest
 * code meanwhile.
 */
static bool psc_one(CPUX86State *env, hwaddr gpa, uint64_t len, bool private)
{
    CPUState *cs = env_cpu(env);
    TCGExclusive x;

    gpa = x86_coco_vtom_gpa(gpa);
    if (private && !coco_page_flags(gpa, NULL, NULL)) {
        return false;
    }
    x = tcg_exclusive_begin(cs);
    coco_convert(gpa, len, private, len != TARGET_PAGE_SIZE);
    tcg_exclusive_end(cs, x);
    return true;
}

/*
 * A SNP Guest Request. The extended one brings a report's certificates as
 * well: none, as with KVM where its user has none to give (4.1.8).
 */
static void ghcb_guest_request(GHCB *g)
{
    static const uint8_t end_of_table[24];
    uint8_t type;

    if (((g->info1 | g->info2) & ~TARGET_PAGE_MASK) || g->info1 == g->info2) {
        ghcb_malformed(g, GHCB_ERR_INPUT);
        return;
    }
    strict_shared(g->env, g->info1, "request page");
    strict_shared(g->env, g->info2, "response page");
    if (g->code == GHCB_EXIT_EXT_GUEST_REQUEST &&
        shared_rw(g->info1 + SNP_MSG_TYPE, &type, 1, false) &&
        type == SNP_MSG_REPORT_REQ) {
        if (!ghcb_valid(g, GHCB_RAX) || !ghcb_valid(g, GHCB_RBX) ||
            (g->rax & ~TARGET_PAGE_MASK)) {
            ghcb_malformed(g, GHCB_ERR_INPUT);
            return;
        }
        if (g->rbx) {
            strict_shared(g->env, g->rax, "certificates' page");
            shared_rw(g->rax, (void *)end_of_table, sizeof(end_of_table),
                      true);
        }
    }
    ghcb_result(g, 0, x86_snp_guest_request(g->info1, g->info2));
}

/*
 * How many of the COUNT pages from GPA on are not in the requested state yet,
 * up to the first that is. Only memory has a state.
 */
static unsigned int psc_unlike(hwaddr gpa, unsigned int count, bool private)
{
    unsigned int i;

    for (i = 0; i < count; i++) {
        hwaddr page = x86_coco_vtom_gpa(gpa + (uint64_t)i * TARGET_PAGE_SIZE);

        if (coco_page_flags(page, NULL, NULL) &&
            coco_page_private(page) == private) {
            break;
        }
    }
    return i;
}

/*
 * With page-state-debug=on, a request comes back unfinished, as it may at any
 * point (4.1.6): in the middle of each 2 MiB and after each entry, and with an
 * error for a page that is in the requested state already.
 */
static void ghcb_psc(GHCB *g)
{
    uint8_t *h = ghcb_scratch(g, 8);
    uint16_t cur, end;

    if (!h) {
        return;
    }
    cur = lduw_le_p(h);
    end = lduw_le_p(h + 2);
    if (end >= PSC_MAX_ENTRIES ||
        !ghcb_scratch(g, 8 + 8 * ((uint64_t)end + 1))) {
        ghcb_result(g, 0, PSC_ERR_HEADER);
        return;
    }
    for (; cur <= end; cur++) {
        uint8_t *e = h + 8 + 8 * cur;
        uint64_t entry = ldq_le_p(e);
        uint64_t gpa = entry & 0xffffffffff000ULL;
        unsigned int op = extract64(entry, 52, 4), page = entry & 0xfff;
        bool huge = extract64(entry, 56, 1);
        unsigned int pages = huge ? 512 : 1;

        stw_le_p(h, cur);
        /* What Table 9 does not define counts as done for KVM. */
        if (page > pages || (huge && (gpa & (2 * MiB - 1))) ||
            (x86_coco.strict && ((entry >> 57) || op < PSC_PRIVATE ||
                                 op > PSC_UNSMASH || (page && !huge)))) {
            if (x86_coco.strict) {
                qemu_log_mask(LOG_GUEST_ERROR, "GHCB: invalid page state "
                              "change entry 0x%" PRIx64 "\n", entry);
            }
            ghcb_result(g, 0, PSC_ERR_ENTRY);
            return;
        }
        /* The hypervisor need not follow the hints about page sizes. */
        if ((op == PSC_PRIVATE || op == PSC_SHARED) && page < pages) {
            hwaddr start = gpa + (uint64_t)page * TARGET_PAGE_SIZE;
            unsigned int stop = pages, count = pages - page;

            if (x86_coco.page_state_debug) {
                stop = page < pages / 2 ? pages / 2 : pages;
                count = psc_unlike(start, stop - page, op == PSC_PRIVATE);
            }
            if (count && !psc_one(g->env, start,
                                  (uint64_t)count * TARGET_PAGE_SIZE,
                                  op == PSC_PRIVATE)) {
                ghcb_result(g, 0, PSC_ERR_GENERIC);
                return;
            }
            page += count;
            if (page < pages) {
                stq_le_p(e, (entry & ~0xfffULL) | page);
                ghcb_result(g, 0, page < stop ? PSC_ERR_UNCHANGED : 0);
                return;
            }
        }
        stq_le_p(e, (entry & ~0xfffULL) | pages);
        if (x86_coco.page_state_debug) {
            cur++;
            break;
        }
    }
    stw_le_p(h, cur);
}

/* The hypervisor ends the guest, as Nephrite does under KVM. */
static void ghcb_terminate(CPUX86State *env, uint64_t set, uint64_t reason,
                           uint64_t info)
{
    CPUState *cs = env_cpu(env);

    error_report("SEV-ES guest requested termination: reason 0x%" PRIx64
                 ":0x%" PRIx64 ", info 0x%" PRIx64, set, reason, info);
    bql_lock();
    qemu_system_guest_panicked(cpu_get_crash_info(cs));
    bql_unlock();
    do_end_instruction(env);
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/*
 * Waits as in HLT, for a SIPI above all (4.3.1). What ends it without one
 * finds the result of 0 that is there already.
 */
static void ghcb_reset_hold(CPUX86State *env, X86CocoHold hold)
{
    CPUState *cs = env_cpu(env);

    env->coco.hold = hold;
    do_end_instruction(env);
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/* The SIPI that a vCPU in a reset hold waits for came. */
void x86_ghcb_hold_sipi(CPUX86State *env)
{
    uint64_t info2 = cpu_to_le64(1);

    switch (env->coco.hold) {
    case X86_COCO_HOLD_MSR:
        env->coco.ghcb = 1ULL << 12 | GHCB_MSR_RESET_HOLD_RESP;
        break;
    case X86_COCO_HOLD_GHCB:
        shared_rw((env->coco.ghcb & ~GHCB_MSR_INFO_MASK) + GHCB_SW_EXITINFO2,
                  &info2, sizeof(info2), true);
        break;
    default:
        break;
    }
    env->coco.hold = X86_COCO_HOLD_NONE;
}

/* An invalid request leaves the MSR as it is (2.3.1). */
static void ghcb_msr_unknown(uint64_t msr)
{
    qemu_log_mask(LOG_GUEST_ERROR, "GHCB: invalid MSR protocol request 0x%"
                  PRIx64 "\n", msr);
}

static void ghcb_msr_protocol(CPUX86State *env)
{
    uint64_t msr = env->coco.ghcb;
    bool snp = env->coco.type == X86_COCO_SEV_SNP;

    switch (msr & GHCB_MSR_INFO_MASK) {
    case GHCB_MSR_SEV_INFO_REQ:
        x86_ghcb_reset(env);
        break;
    case GHCB_MSR_CPUID_REQ: {
        unsigned int reg = extract64(msr, 30, 2);
        uint32_t r[4];

        strict_request(env, msr, MAKE_64BIT_MASK(12, 18));
        ghcb_cpuid(env, msr >> 32, 0, r);
        env->coco.ghcb = (uint64_t)r[reg] << 32 | (uint64_t)reg << 30 |
                         GHCB_MSR_CPUID_RESP;
        break;
    }
    case GHCB_MSR_RESET_HOLD_REQ:
        if (env->coco.features & SVM_SEV_FEAT_RESTRICTED_INJ) {
            /* 2.3.1: an unsupported request, which leaves the MSR as it is. */
            qemu_log_mask(LOG_GUEST_ERROR, "GHCB: AP reset hold with "
                          "Restricted Injection\n");
            break;
        }
        strict_request(env, msr, ~GHCB_MSR_INFO_MASK);
        env->coco.ghcb = GHCB_MSR_RESET_HOLD_RESP;
        ghcb_reset_hold(env, X86_COCO_HOLD_MSR);
        break;
    case GHCB_MSR_HV_FT_REQ:
        strict_request(env, msr, ~GHCB_MSR_INFO_MASK);
        env->coco.ghcb = ghcb_features() << 12 | GHCB_MSR_HV_FT_RESP;
        break;
    case GHCB_MSR_PREF_GPA_REQ:
        if (!snp) {
            ghcb_terminate(env, 0, 0, msr);
        }
        strict_request(env, msr, ~GHCB_MSR_INFO_MASK);
        env->coco.ghcb = ~GHCB_MSR_INFO_MASK | GHCB_MSR_PREF_GPA_RESP;
        break;
    case GHCB_MSR_REG_GPA_REQ:
        if (!snp) {
            ghcb_terminate(env, 0, 0, msr);
        }
        strict_shared(env, msr, "GHCB to register");
        msr &= ~GHCB_MSR_INFO_MASK;
        env->coco.ghcb_registered = x86_coco_vtom_gpa(msr);
        env->coco.ghcb = msr | GHCB_MSR_REG_GPA_RESP;
        break;
    case GHCB_MSR_PSC_REQ: {
        unsigned int op = extract64(msr, 52, 4);
        bool ok;

        if (!snp) {
            ghcb_terminate(env, 0, 0, msr);
        }
        strict_request(env, msr, MAKE_64BIT_MASK(56, 8));
        ok = (op == PSC_PRIVATE || op == PSC_SHARED) &&
             psc_one(env, msr & 0xffffffffff000ULL, TARGET_PAGE_SIZE,
                     op == PSC_PRIVATE);
        env->coco.ghcb = (uint64_t)!ok << 32 | GHCB_MSR_PSC_RESP;
        break;
    }
    case GHCB_MSR_RUN_VMPL_REQ:
        if (!(ghcb_features() & GHCB_FT_SNP_MULTI_VMPL)) {
            ghcb_msr_unknown(msr);
            break;
        }
        strict_request(env, msr, MAKE_64BIT_MASK(40, 24) |
                                 MAKE_64BIT_MASK(12, 20));
        env->coco.ghcb = GHCB_MSR_RUN_VMPL_RESP;
        if (!x86_snp_run_vmpl(env, extract64(msr, 32, 8))) {
            env->coco.ghcb |= 1ULL << 32;
        }
        break;
    case GHCB_MSR_UNREG_GPA_REQ:
        if (!(ghcb_features() & GHCB_FT_UNREGISTER)) {
            ghcb_msr_unknown(msr);
            break;
        }
        strict_request(env, msr, ~GHCB_MSR_INFO_MASK);
        env->coco.ghcb = GHCB_MSR_UNREG_GPA_RESP;
        if (env->coco.ghcb_registered != -1) {
            env->coco.ghcb |= env->coco.ghcb_registered;
        }
        env->coco.ghcb_registered = -1;
        break;
    case GHCB_MSR_TERM_REQ:
        ghcb_terminate(env, extract64(msr, 12, 4), extract64(msr, 16, 8), msr);
        break;
    default:
        ghcb_msr_unknown(msr);
        break;
    }
}

/* The page that Secure AVIC has the APIC of a vCPU in (4.1.16). */
static void ghcb_secure_avic(GHCB *g)
{
    CPUState *cs = g->rax == -1 ? env_cpu(g->env) : cpu_by_arch_id(g->rax);

    if (!cs || g->info1 > 1 || (!g->info1 && (g->rbx & ~TARGET_PAGE_MASK))) {
        ghcb_malformed(g, GHCB_ERR_INPUT);
        return;
    }
    if (g->info1) {
        g->rbx = qatomic_xchg(&cpu_env(cs)->coco.savic_registered, 0);
    } else {
        qatomic_set(&cpu_env(cs)->coco.savic_registered, g->rbx);
    }
}

/* #HV Doorbell Page (4.1.10). */
static void ghcb_doorbell_page(GHCB *g)
{
    CPUX86State *env = g->env;

    switch (g->info1) {
    case 0:
        /* The hypervisor prefers none. */
        ghcb_result(g, 0, -1);
        break;
    case 1:
        if (x86_doorbell_set(env, g->info2)) {
            ghcb_result(g, 0, g->info2);
        } else {
            ghcb_exception(g, EXCP0D_GPF);
        }
        break;
    case 2:
        ghcb_result(g, 0, env->coco.doorbell.gpa);
        break;
    case 3:
        env->coco.doorbell = (X86CocoDoorbell) { 0 };
        break;
    default:
        ghcb_malformed(g, GHCB_ERR_INPUT);
        break;
    }
}

/* #HV Timer (4.1.12): registers of the APIC's timer. */
static void ghcb_hv_timer(GHCB *g)
{
    struct {
        uint32_t msr;
        uint64_t *reg;
    } regs[] = {
        { MSR_X2APIC_LVT_TIMER, &g->rax },
        { MSR_X2APIC_DIVIDE, &g->rbx },
        { MSR_X2APIC_INITIAL, &g->rcx },
        { MSR_X2APIC_CURRENT, &g->rdx },
    };
    bool get = g->info1;

    if (g->info1 > 1 ||
        g->info2 >= (get ? HV_TIMER_CURRENT : HV_TIMER_INITIAL) << 1) {
        ghcb_malformed(g, GHCB_ERR_INPUT);
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(regs); i++) {
        if ((g->info2 & 1 << i) &&
            !(get ? x86_cpu_rdmsr(g->env, regs[i].msr, regs[i].reg)
                  : x86_cpu_wrmsr(g->env, regs[i].msr, *regs[i].reg))) {
            ghcb_exception(g, EXCP0D_GPF);
            return;
        }
    }
}

/* APIC ID List (4.1.13). */
static void ghcb_apic_ids(GHCB *g)
{
    unsigned int count = 0, pages;
    g_autofree uint32_t *list = NULL;
    CPUState *cs;

    CPU_FOREACH(cs) {
        count++;
    }
    pages = DIV_ROUND_UP((count + 1) * sizeof(*list), TARGET_PAGE_SIZE);
    if (g->info1 & ~TARGET_PAGE_MASK) {
        ghcb_malformed(g, GHCB_ERR_INPUT);
        return;
    }
    if (g->rax < pages) {
        g->rax = pages;
        return;
    }
    list = g_new(uint32_t, count + 1);
    list[0] = cpu_to_le32(count);
    count = 1;
    CPU_FOREACH(cs) {
        list[count++] = cpu_to_le32(X86_CPU(cs)->apic_id);
    }
    for (int i = 0; i < pages; i++) {
        strict_shared(g->env, g->info1 + i * TARGET_PAGE_SIZE,
                      "APIC ID list");
    }
    shared_rw(g->info1, list, count * sizeof(*list), true);
}

static void ghcb_event(GHCB *g)
{
    CPUX86State *env = g->env;
    bool snp = env->coco.type == X86_COCO_SEV_SNP;

    switch (g->code) {
    case SVM_EXIT_READ_DR7:
    case SVM_EXIT_WRITE_DR7:
        /* The hypervisor cannot change DR7, which the VMSA holds (4.5). */
    case SVM_EXIT_INVD:
    case SVM_EXIT_WBINVD:
    case SVM_EXIT_MONITOR:
    case SVM_EXIT_MWAIT:
        break;
    case SVM_EXIT_RDTSC:
    case SVM_EXIT_RDTSCP: {
        uint64_t tsc = x86_tsc_read(env);

        g->rax = (uint32_t)tsc;
        g->rdx = tsc >> 32;
        if (g->code == SVM_EXIT_RDTSCP) {
            g->rcx = env->tsc_aux;
        }
        break;
    }
    case SVM_EXIT_RDPMC: {
        uint64_t rax = env->regs[R_EAX], rcx = env->regs[R_ECX];
        uint64_t rdx = env->regs[R_EDX];

        env->regs[R_ECX] = g->rcx;
        if (x86_pmu_rdpmc(env)) {
            g->rax = env->regs[R_EAX];
            g->rdx = env->regs[R_EDX];
        } else {
            ghcb_exception(g, EXCP0D_GPF);
        }
        env->regs[R_EAX] = rax;
        env->regs[R_ECX] = rcx;
        env->regs[R_EDX] = rdx;
        break;
    }
    case SVM_EXIT_CPUID: {
        uint32_t r[4];

        ghcb_cpuid(env, g->rax, g->rcx, r);
        g->rax = r[0];
        g->rbx = r[1];
        g->rcx = r[2];
        g->rdx = r[3];
        break;
    }
    case SVM_EXIT_IOIO:
        ghcb_ioio(g);
        break;
    case SVM_EXIT_MSR:
        ghcb_msr(g);
        break;
    case SVM_EXIT_VMMCALL:
        /* KVM_ENOSYS: TCG has no hypercalls. */
        g->rax = -1000;
        break;
    case GHCB_EXIT_MMIO_READ:
        ghcb_mmio(g, false);
        break;
    case GHCB_EXIT_MMIO_WRITE:
        ghcb_mmio(g, true);
        break;
    case GHCB_EXIT_NMI_COMPLETE:
        env->hflags2 &= ~HF2_NMI_MASK;
        break;
    case GHCB_EXIT_JUMP_TABLE:
        /*
         * Table 7 has it unsupported for SEV-SNP guests, but KVM serves it,
         * and edk2 asks for it there too.
         */
        if (snp && x86_coco.strict) {
            ghcb_malformed(g, GHCB_ERR_EVENT);
        } else if (g->info1 == 0) {
            ap_jump_table = g->info2;
        } else if (g->info1 == 1) {
            ghcb_result(g, 0, ap_jump_table);
        } else {
            ghcb_malformed(g, GHCB_ERR_INPUT);
        }
        break;
    case GHCB_EXIT_HV_FEATURES:
        ghcb_result(g, 0, ghcb_features());
        break;
    case GHCB_EXIT_TERM_REQUEST:
        ghcb_terminate(env, g->info1 & 0xf, extract64(g->info1, 4, 8),
                       g->info2);
        break;
    case GHCB_EXIT_PSC:
        if (!snp) {
            ghcb_malformed(g, GHCB_ERR_EVENT);
            break;
        }
        ghcb_psc(g);
        break;
    case GHCB_EXIT_GUEST_REQUEST:
    case GHCB_EXIT_EXT_GUEST_REQUEST:
        if (!snp) {
            ghcb_malformed(g, GHCB_ERR_EVENT);
            break;
        }
        ghcb_guest_request(g);
        break;
    case GHCB_EXIT_AP_CREATION:
        if (!snp || (!(uint16_t)g->info1 &&
                     (g->rax & SVM_SEV_FEAT_RESTRICTED_INJ))) {
            /* The INIT that the VMSA would wait for never comes to it. */
            ghcb_malformed(g, GHCB_ERR_EVENT);
        } else if (!x86_snp_ap_creation(env, g->info1, g->info2, g->rax)) {
            ghcb_malformed(g, GHCB_ERR_INPUT);
        }
        break;
    case GHCB_EXIT_DOORBELL_PAGE:
    case GHCB_EXIT_HV_IPI:
    case GHCB_EXIT_HV_TIMER:
        if (!(ghcb_features() & GHCB_FT_SNP_RESTRICTED)) {
            ghcb_malformed(g, GHCB_ERR_EVENT);
        } else if (!(env->coco.features & SVM_SEV_FEAT_RESTRICTED_INJ)) {
            ghcb_exception(g, EXCP0D_GPF);
        } else if (g->code == GHCB_EXIT_DOORBELL_PAGE) {
            ghcb_doorbell_page(g);
        } else if (g->code == GHCB_EXIT_HV_TIMER) {
            ghcb_hv_timer(g);
        } else if (!x86_cpu_wrmsr(env, MSR_X2APIC_ICR, g->info1)) {
            ghcb_exception(g, EXCP0D_GPF);
        }
        break;
    case GHCB_EXIT_APIC_IDS:
        if (!(ghcb_features() & GHCB_FT_APIC_IDS)) {
            ghcb_malformed(g, GHCB_ERR_EVENT);
            break;
        }
        ghcb_apic_ids(g);
        break;
    case GHCB_EXIT_RUN_VMPL:
        if (!(ghcb_features() & GHCB_FT_SNP_MULTI_VMPL)) {
            ghcb_malformed(g, GHCB_ERR_EVENT);
        } else if (!x86_snp_run_vmpl(env, (uint32_t)g->info1)) {
            ghcb_malformed(g, GHCB_ERR_INPUT);
        }
        break;
    case GHCB_EXIT_SECURE_AVIC:
        if (!(env->coco.features & SVM_SEV_FEAT_SECURE_AVIC)) {
            ghcb_malformed(g, GHCB_ERR_EVENT);
            break;
        }
        ghcb_secure_avic(g);
        break;
    case GHCB_EXIT_UNSUPPORTED:
        /* The guest met a #VC that it cannot handle: KVM ends it. */
        error_report("SEV-ES guest does not support #VC 0x%" PRIx64, g->info1);
        ghcb_terminate(env, 0, 0, g->info1);
        break;
    default:
        ghcb_malformed(g, GHCB_ERR_EVENT);
        break;
    }
}

static void ghcb_vmgexit(CPUX86State *env)
{
    g_autofree GHCB *g = NULL;
    uint64_t gpa = env->coco.ghcb;
    bool hold;

    x86_doorbell_sync(env, false);
    if (env->coco.doorbell.gpa) {
        /* Once done, the hypervisor looks for interrupts to present. */
        cpu_set_interrupt(env_cpu(env), CPU_INTERRUPT_HARD);
    }
    if (gpa & GHCB_MSR_INFO_MASK) {
        ghcb_msr_protocol(env);
        return;
    }
    if (!gpa) {
        qemu_log_mask(LOG_GUEST_ERROR, "VMGEXIT without a GHCB\n");
        return;
    }
    g = g_new0(GHCB, 1);
    g->env = env;
    g->gpa = gpa;
    if (!shared_rw(gpa, g->page, sizeof(g->page), false)) {
        qemu_log_mask(LOG_GUEST_ERROR, "VMGEXIT with a GHCB at 0x%" PRIx64
                      ", which is no memory\n", gpa);
        return;
    }
    strict_shared(env, gpa, "GHCB");
    strict_ghcb(env, gpa, g->page);
    memcpy(g->valid, g->page + GHCB_VALID_BITMAP, sizeof(g->valid));
    memset(g->page + GHCB_VALID_BITMAP, 0, sizeof(g->valid));
    g->rax = ghcb_get(g, GHCB_RAX);
    g->rbx = ghcb_get(g, GHCB_RBX);
    g->rcx = ghcb_get(g, GHCB_RCX);
    g->rdx = ghcb_get(g, GHCB_RDX);
    g->code = ghcb_get(g, GHCB_SW_EXITCODE);
    g->info1 = ghcb_get(g, GHCB_SW_EXITINFO1);
    g->info2 = ghcb_get(g, GHCB_SW_EXITINFO2);

    if (env->coco.type == X86_COCO_SEV_SNP &&
        env->coco.ghcb_registered != x86_coco_vtom_gpa(gpa)) {
        ghcb_malformed(g, GHCB_ERR_NOT_REGISTERED);
    } else if (ldl_le_p(g->page + GHCB_USAGE)) {
        ghcb_malformed(g, GHCB_ERR_USAGE);
    } else if (g->code == GHCB_EXIT_RESET_HOLD &&
               (env->coco.features & SVM_SEV_FEAT_RESTRICTED_INJ)) {
        /* Nothing could end it (4.3.1). */
        ghcb_malformed(g, GHCB_ERR_EVENT);
    } else if (!ghcb_input_valid(g)) {
        ghcb_malformed(g, GHCB_ERR_MISSING_INPUT);
    } else {
        ghcb_result(g, 0, 0);
        if (g->code != GHCB_EXIT_RESET_HOLD) {
            ghcb_event(g);
        }
    }
    hold = g->code == GHCB_EXIT_RESET_HOLD &&
           ldl_le_p(g->page + GHCB_SW_EXITINFO1) == 0;

    ghcb_set(g, GHCB_RAX, g->rax);
    ghcb_set(g, GHCB_RBX, g->rbx);
    ghcb_set(g, GHCB_RCX, g->rcx);
    ghcb_set(g, GHCB_RDX, g->rdx);
    shared_rw(gpa + GHCB_RAX, g->page + GHCB_RAX,
              GHCB_VALID_BITMAP + sizeof(g->valid) - GHCB_RAX, true);
    if (ghcb_valid(g, GHCB_SW_SCRATCH)) {
        shared_rw(gpa + GHCB_SHARED_BUFFER, g->page + GHCB_SHARED_BUFFER,
                  GHCB_SHARED_BUFFER_END - GHCB_SHARED_BUFFER, true);
    }
    if (hold) {
        g_free(g_steal_pointer(&g));
        ghcb_reset_hold(env, X86_COCO_HOLD_GHCB);
    }
}

void HELPER(vmgexit)(CPUX86State *env)
{
    ghcb_vmgexit(env);
    if (env->coco.leaving) {
        CPUState *cs = env_cpu(env);

        env->coco.leaving = false;
        do_end_instruction(env);
        cs->exception_index = EXCP_INTERRUPT;
        cpu_loop_exit(cs);
    }
}

void x86_ghcb_restart(void)
{
    ap_jump_table = 0;
}

/* What the GHCB MSR holds before the guest writes it. */
void x86_ghcb_reset(CPUX86State *env)
{
    env->coco.ghcb = (uint64_t)GHCB_VERSION_MAX << 48 |
                     (uint64_t)GHCB_VERSION_MIN << 32 |
                     ctz64(env->coco.c_bit) << 24 | GHCB_MSR_SEV_INFO;
}
