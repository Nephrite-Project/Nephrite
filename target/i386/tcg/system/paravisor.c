/*
 * Guests under a paravisor
 *
 * Hyper-V puts software of its own into its confidential VMs, the paravisor,
 * which runs at VMPL0 of a SEV-SNP guest, or as the L1 VMM of a TD. It does
 * what the guest's operating system would else have to do for itself, and which
 * finds an ordinary machine but for this: the hypervisor's CPUID leaves say
 * that the guest is a confidential one, what is shared with the host is at
 * guest-physical addresses with one more bit, there are no MTRRs, and the
 * processor holds the guest to what it holds a confidential one to.
 *
 * That is what is here, as Microsoft's OpenHCL has it (OpenVMM 0.6.0,
 * openhcl/virt_mshv_vtl). Hyper-V's hypercalls, synthetic MSRs, and VMBus are
 * not, and CPUID does not claim them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "qapi/qapi-builtin-visit.h"
#include "qapi/qapi-type-infos-qom.h"
#include "qapi/qapi-types-qom.h"
#include "cpu.h"
#include "coco.h"
#include "confidential-guest.h"
#include "hw/acpi/tpm.h"
#include "hw/core/boards.h"
#include "hw/i386/apic.h"
#include "hw/intc/ioapic.h"
#include "qom/object_interfaces.h"

X86Paravisor x86_paravisor;

/*
 * Hyper-V's leaves: the Hypervisor Top-Level Functional Specification has them
 * up to 4000000Ah, and hvdef of OpenVMM the isolation configuration.
 */
#define HV_CPUID_VENDOR         0x40000000
#define HV_CPUID_INTERFACE      0x40000001
#define HV_CPUID_FEATURES       0x40000003
#define HV_CPUID_LIMITS         0x40000005
#define HV_CPUID_ISOLATION      0x4000000c

#define HV_FEATURES_EBX_ISOLATION       (1U << 22)
#define HV_ISOLATION_EAX_PARAVISOR      (1U << 0)
#define HV_ISOLATION_EBX_SNP            2
#define HV_ISOLATION_EBX_TDX            3
#define HV_ISOLATION_EBX_SHARED         (1U << 5)
#define HV_ISOLATION_EBX_SHARED_SHIFT   6

bool x86_paravisor_cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx,
                         uint32_t *ecx, uint32_t *edx)
{
    if (!x86_paravisor.shared || leaf < HV_CPUID_VENDOR ||
        leaf > HV_CPUID_ISOLATION) {
        return false;
    }
    *eax = *ebx = *ecx = *edx = 0;
    switch (leaf) {
    case HV_CPUID_VENDOR:
        *eax = HV_CPUID_ISOLATION;
        *ebx = 0x7263694d; /* "Micr" */
        *ecx = 0x666f736f; /* "osof" */
        *edx = 0x76482074; /* "t Hv" */
        break;
    case HV_CPUID_INTERFACE:
        *eax = 0x31237648; /* "Hv#1" */
        break;
    case HV_CPUID_FEATURES:
        *ebx = HV_FEATURES_EBX_ISOLATION;
        break;
    case HV_CPUID_LIMITS:
        *eax = *ebx = current_machine->smp.max_cpus;
        break;
    case HV_CPUID_ISOLATION:
        *eax = HV_ISOLATION_EAX_PARAVISOR;
        *ebx = (x86_paravisor.tdx ? HV_ISOLATION_EBX_TDX :
                                    HV_ISOLATION_EBX_SNP) |
               HV_ISOLATION_EBX_SHARED |
               ctz64(x86_paravisor.shared) << HV_ISOLATION_EBX_SHARED_SHIFT;
        break;
    }
    return true;
}

/* The MTRRs, but for the PAT, which has a number among theirs. */
static bool is_mtrr(uint32_t msr)
{
    return msr >= MSR_MTRRphysBase(0) && msr <= MSR_MTRRdefType &&
           msr != MSR_PAT;
}

bool x86_paravisor_rdmsr(uint32_t msr, uint64_t *val)
{
    if (!x86_paravisor.shared) {
        return false;
    }
    if (msr == MSR_MTRRcap) {
        *val = MSR_MTRRcap_WC_SUPPORTED;
        return true;
    }
    if (is_mtrr(msr)) {
        *val = 0;
        return true;
    }
    return false;
}

bool x86_paravisor_ignores_wrmsr(uint32_t msr)
{
    return x86_paravisor.shared && is_mtrr(msr);
}

static bool is_guest_ram(hwaddr gpa)
{
    MachineState *ms = current_machine;
    ram_addr_t offset;
    RAMBlock *rb;

    RCU_READ_LOCK_GUARD();
    rb = coco_ram_block(gpa, &offset, NULL);
    return rb && (rb == ms->ram->ram_block ||
                  (ms->device_memory && gpa >= ms->device_memory->base &&
                   gpa - ms->device_memory->base <
                   memory_region_size(&ms->device_memory->mr)));
}

/* What the paravisor emulates, where the host has nothing. */
static bool is_paravisor_device(hwaddr gpa)
{
#ifdef CONFIG_TPM
    if (gpa >= TPM_TIS_ADDR_BASE &&
        gpa < TPM_TIS_ADDR_BASE + TPM_TIS_ADDR_SIZE) {
        return true;
    }
#endif
    return (gpa & ~0xfffULL) == APIC_DEFAULT_ADDRESS ||
           (gpa & ~0xfffULL) == IO_APIC_DEFAULT_ADDRESS;
}

/*
 * The guest has all of its memory as private memory, as it has no hypercall to
 * share any of it by.
 */
hwaddr x86_paravisor_gpa(CPUX86State *env, hwaddr gpa, bool probe,
                         uintptr_t ra)
{
    hwaddr plain = gpa & ~x86_paravisor.shared;

    if (plain == gpa || is_paravisor_device(plain)) {
        return gpa;
    }
    if (!probe && is_guest_ram(plain)) {
        x86_coco_fatal(env, ra, "a guest under a paravisor accessed its "
                       "private memory at 0x%" HWADDR_PRIx " as shared memory",
                       plain);
    }
    return plain;
}

#ifdef TARGET_X86_64
#define TYPE_PARAVISOR_GUEST "paravisor-guest"
OBJECT_DECLARE_SIMPLE_TYPE(ParavisorGuest, PARAVISOR_GUEST)

struct ParavisorGuest {
    X86ConfidentialGuest parent_obj;

    ParavisorIsolation isolation;
    uint8_t shared_bit;
};

static int paravisor_tcg_init(ConfidentialGuestSupport *cgs, Error **errp)
{
    ParavisorGuest *pv = PARAVISOR_GUEST(cgs);

    x86_paravisor.shared = 1ULL << pv->shared_bit;
    x86_paravisor.tdx = pv->isolation == PARAVISOR_ISOLATION_TDX;
    cgs->ready = true;
    return 0;
}

/* The bit is the highest of the addresses. */
static void paravisor_cpu_instance_init(X86ConfidentialGuest *cg, CPUState *cs)
{
    ParavisorGuest *pv = PARAVISOR_GUEST(cg);

    object_property_set_uint(OBJECT(cs), "phys-bits", pv->shared_bit + 1,
                             &error_abort);
}

static int paravisor_get_isolation(Object *obj, Error **errp)
{
    return PARAVISOR_GUEST(obj)->isolation;
}

static void paravisor_set_isolation(Object *obj, int value, Error **errp)
{
    PARAVISOR_GUEST(obj)->isolation = value;
}

static void paravisor_set_shared_bit(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    uint8_t value;

    if (!visit_type_uint8(v, name, &value, errp)) {
        return;
    }
    if (value < 39 || value > 51) {
        error_setg(errp, "'%s' has to be from 39 to 51", name);
        return;
    }
    PARAVISOR_GUEST(obj)->shared_bit = value;
}

static void paravisor_get_shared_bit(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    visit_type_uint8(v, name, &PARAVISOR_GUEST(obj)->shared_bit, errp);
}

OBJECT_DEFINE_SIMPLE_TYPE_WITH_INTERFACES(ParavisorGuest,
                                          paravisor_guest,
                                          PARAVISOR_GUEST,
                                          X86_CONFIDENTIAL_GUEST,
                                          { TYPE_USER_CREATABLE },
                                          { NULL })

static void paravisor_guest_init(Object *obj)
{
    PARAVISOR_GUEST(obj)->shared_bit = 47;
}

static void paravisor_guest_finalize(Object *obj)
{
}

static void paravisor_guest_class_init(ObjectClass *oc, const void *data)
{
    CONFIDENTIAL_GUEST_SUPPORT_CLASS(oc)->tcg_init = paravisor_tcg_init;
    X86_CONFIDENTIAL_GUEST_CLASS(oc)->cpu_instance_init =
        paravisor_cpu_instance_init;

    object_class_property_add_enum(oc, "isolation", "ParavisorIsolation",
                                   &ParavisorIsolation_type_info,
                                   paravisor_get_isolation,
                                   paravisor_set_isolation);
    object_class_property_set_description(oc, "isolation",
        "what the guest is told that it is");
    object_class_property_add(oc, "shared-bit", "uint8", &uint8_type_info,
                              paravisor_get_shared_bit,
                              paravisor_set_shared_bit, NULL, NULL);
    object_class_property_set_description(oc, "shared-bit",
        "the bit of the addresses of shared memory");
}
#endif
