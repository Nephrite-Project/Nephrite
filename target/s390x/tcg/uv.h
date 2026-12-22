/*
 * The Ultravisor of s390x Protected Virtualization, as TCG emulates it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TCG_S390X_UV_H
#define TCG_S390X_UV_H

#include "target/s390x/cpu.h"
#include "target/s390x/kvm/pv.h"

/* What KVM and the Ultravisor do for the KVM_PV_* commands of these names. */
int s390_uv_enable(void);
void s390_uv_disable(void);
int s390_uv_set_sec_parms(const void *header, uint64_t length,
                          struct S390PVResponse *resp);
int s390_uv_unpack(uint64_t addr, uint64_t size, uint64_t tweak,
                   struct S390PVResponse *resp);
int s390_uv_verify(struct S390PVResponse *resp);
void s390_uv_unshare_all(void);

/* The PSW that a protected guest's CPU starts with, or starts again with. */
void s390_uv_load_psw(CPUS390XState *env);

/* Whether the guest's header lets it encrypt AES keys with PCKMO. */
bool s390_uv_pckmo_aes(void);

/*
 * The guest is about to use the page at the absolute address ADDR: does not
 * return where that was written from outside.
 */
void s390_uv_access(CPUS390XState *env, hwaddr addr, uintptr_t ra);

#endif
