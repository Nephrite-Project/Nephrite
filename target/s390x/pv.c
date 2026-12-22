/*
 * Protected Virtualization, whoever provides it: KVM with the machine's
 * Ultravisor, or TCG with one that it emulates
 *
 * Copyright IBM Corp. 2020
 * Author(s):
 *  Janosch Frank <frankja@linux.ibm.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "cpu.h"
#include "s390x-internal.h"
#include "hw/s390x/ipl.h"
#include "hw/s390x/sclp.h"
#include "qom/object_interfaces.h"
#include "system/confidential-guest-support.h"
#include "system/kvm.h"
#include "system/tcg.h"
#include "target/s390x/kvm/pv.h"
#ifdef CONFIG_TCG
#include "tcg/uv.h"
#endif

bool s390_is_pv(void)
{
    static S390CcwMachineState *ccw;
    Object *obj;

    if (ccw) {
        return ccw->pv;
    }

    /* we have to bail out for the "none" machine */
    obj = object_dynamic_cast(qdev_get_machine(), TYPE_S390_CCW_MACHINE);
    if (!obj) {
        return false;
    }
    ccw = S390_CCW_MACHINE(obj);
    return ccw->pv;
}

bool s390_pv_sida(void)
{
    return kvm_enabled() && s390_is_pv();
}

MemTxAttrs s390_cpu_memattrs(void)
{
    return (MemTxAttrs) { .confidential = tcg_enabled() && s390_is_pv() };
}

int s390_pv_query_info(void)
{
    return kvm_enabled() ? kvm_s390_pv_query_info() : 0;
}

int s390_pv_vm_enable(void)
{
#ifdef CONFIG_TCG
    if (tcg_enabled()) {
        return s390_uv_enable();
    }
#endif
    return kvm_s390_pv_vm_enable();
}

void s390_pv_vm_disable(void)
{
#ifdef CONFIG_TCG
    if (tcg_enabled()) {
        s390_uv_disable();
        return;
    }
#endif
    kvm_s390_pv_vm_disable();
}

bool s390_pv_vm_try_disable_async(S390CcwMachineState *ms)
{
    return kvm_enabled() && kvm_s390_pv_vm_try_disable_async(ms);
}

int s390_pv_set_sec_parms(uint64_t origin, uint64_t length,
                          struct S390PVResponse *pv_resp, Error **errp)
{
    int ret;

#ifdef CONFIG_TCG
    if (tcg_enabled()) {
        ret = s390_uv_set_sec_parms((void *)(uintptr_t)origin, length,
                                    pv_resp);
    } else
#endif
    {
        ret = kvm_s390_pv_set_sec_parms(origin, length, pv_resp);
    }
    if (ret) {
        error_setg(errp, "Failed to set secure execution parameters");
        if (pv_resp->rc == UV_RC_SSC_INVAL_HOSTKEY) {
            error_append_hint(errp, "Please check whether the image is "
                                    "correctly encrypted for this host\n");
        }
    }

    return ret;
}

/*
 * Called for each component in the SE type IPL parameter block 0.
 */
int s390_pv_unpack(uint64_t addr, uint64_t size, uint64_t tweak,
                   struct S390PVResponse *pv_resp)
{
#ifdef CONFIG_TCG
    if (tcg_enabled()) {
        return s390_uv_unpack(addr, size, tweak, pv_resp);
    }
#endif
    return kvm_s390_pv_unpack(addr, size, tweak, pv_resp);
}

void s390_pv_prep_reset(void)
{
    if (kvm_enabled()) {
        kvm_s390_pv_prep_reset();
    }
}

int s390_pv_verify(struct S390PVResponse *pv_resp)
{
#ifdef CONFIG_TCG
    if (tcg_enabled()) {
        return s390_uv_verify(pv_resp);
    }
#endif
    return kvm_s390_pv_verify(pv_resp);
}

void s390_pv_unshare(void)
{
#ifdef CONFIG_TCG
    if (tcg_enabled()) {
        s390_uv_unshare_all();
        return;
    }
#endif
    kvm_s390_pv_unshare();
}

/* The register that TCG's guest started PV mode with, DIAGNOSE's R1 field. */
static int pv_start_r1;

void s390_pv_set_start_reg(int r1)
{
    pv_start_r1 = r1;
}

void s390_pv_inject_reset_error(CPUState *cs, struct S390PVResponse pv_resp)
{
    CPUS390XState *env = &S390_CPU(cs)->env;
    int r1 = pv_start_r1;

    if (kvm_enabled()) {
        r1 = kvm_s390_pv_start_reg(cs);
    } else {
        /* TCG left the DIAGNOSE before it completed. */
        env->psw.addr += env->int_pgm_ilen;
    }

    /* Report that we are unable to enter protected mode */
    env->regs[r1 + 1] = (uint64_t)pv_resp.cmd << 48 |
                        (uint64_t)pv_resp.rrc << 32 |
                        (uint64_t)pv_resp.rc << 16 | DIAG_308_RC_INVAL_FOR_PV;
}

#define TYPE_S390_PV_GUEST "s390-pv-guest"
OBJECT_DECLARE_SIMPLE_TYPE(S390PVGuest, S390_PV_GUEST)

/**
 * S390PVGuest:
 *
 * The S390PVGuest object is basically a dummy used to tell the
 * confidential guest support system to use s390's PV mechanism.
 *
 * # $QEMU \
 *         -object s390-pv-guest,id=pv0 \
 *         -machine ...,confidential-guest-support=pv0
 */
struct S390PVGuest {
    ConfidentialGuestSupport parent_obj;
};

typedef struct S390PVGuestClass S390PVGuestClass;

struct S390PVGuestClass {
    ConfidentialGuestSupportClass parent_class;
};

/*
 * If protected virtualization is enabled, the amount of data that the
 * Read SCP Info Service Call can use is limited to one page. The
 * available space also depends on the Extended-Length SCCB (ELS)
 * feature which can take more buffer space to store feature
 * information. This impacts the maximum number of CPUs supported in
 * the machine.
 */
static uint32_t s390_pv_get_max_cpus(void)
{
    int offset_cpu = s390_has_feat(S390_FEAT_EXTENDED_LENGTH_SCCB) ?
        offsetof(ReadInfo, entries) : SCLP_READ_SCP_INFO_FIXED_CPU_OFFSET;

    return (TARGET_PAGE_SIZE - offset_cpu) / sizeof(CPUEntry);
}

static bool s390_pv_check_cpus(Error **errp)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    uint32_t pv_max_cpus = s390_pv_get_max_cpus();

    if (ms->smp.max_cpus > pv_max_cpus) {
        error_setg(errp, "Protected VMs support a maximum of %d CPUs",
                   pv_max_cpus);
        return false;
    }

    return true;
}

static bool s390_pv_guest_check(ConfidentialGuestSupport *cgs, Error **errp)
{
    return s390_pv_check_cpus(errp);
}

/* The machine calls it for TCG too, once it has the CPU model. */
static int s390_pv_kvm_init(ConfidentialGuestSupport *cgs, Error **errp)
{
    if (!object_dynamic_cast(OBJECT(cgs), TYPE_S390_PV_GUEST)) {
        return 0;
    }

    if (!kvm_enabled() && !tcg_enabled()) {
        error_setg(errp, "Protected Virtualization requires KVM or TCG");
        return -1;
    }

    if (!s390_has_feat(S390_FEAT_UNPACK)) {
        error_setg(errp,
                   "CPU model does not support Protected Virtualization");
        return -1;
    }

    if (!s390_pv_guest_check(cgs, errp)) {
        return -1;
    }

    cgs->ready = true;

    return 0;
}

OBJECT_DEFINE_TYPE_WITH_INTERFACES(S390PVGuest,
                                   s390_pv_guest,
                                   S390_PV_GUEST,
                                   CONFIDENTIAL_GUEST_SUPPORT,
                                   { TYPE_USER_CREATABLE },
                                   { NULL })

static void s390_pv_guest_class_init(ObjectClass *oc, const void *data)
{
    ConfidentialGuestSupportClass *klass = CONFIDENTIAL_GUEST_SUPPORT_CLASS(oc);

    klass->kvm_init = s390_pv_kvm_init;
}

static void s390_pv_guest_init(Object *obj)
{
}

static void s390_pv_guest_finalize(Object *obj)
{
}
