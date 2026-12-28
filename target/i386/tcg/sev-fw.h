/*
 * AMD's SEV firmware, and KVM's part in launching guests, for TCG
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_I386_TCG_SEV_FW_H
#define TARGET_I386_TCG_SEV_FW_H

struct kvm_cpuid2;
struct sev_es_save_area;

/* The version that the firmware reports. */
#define SEV_FW_API_MAJOR 1
#define SEV_FW_API_MINOR 58
#define SEV_FW_API_BUILD 1

/*
 * PAGE_TYPE_VMSA (SEV Secure Nested Paging Firmware ABI, 56860 rev. 1.60, Table
 * 74), which KVM_SEV_SNP_LAUNCH_UPDATE only takes here.
 */
#define SNP_PAGE_TYPE_VMSA  2

/* The C-bit's position on Zen 3 and later. */
#define SEV_FW_CBITPOS 51

/* Before the machine is built: what kind of guest it is for. */
bool sev_fw_init(bool snp, bool es, int cbitpos, Error **errp);
/* Memory that the guest can encrypt. */
void sev_fw_add_ram(RAMBlock *rb);
/* SEV-SNP: memory that is the guest's own from the start. */
void sev_fw_add_private_ram(RAMBlock *rb);
int sev_fw_set_tsc_khz(uint32_t tsc_khz);
/* Where shared memory starts for a guest with virtual TOM. */
void sev_fw_set_virtual_tom(uint64_t vtom);
/*
 * Whether the hypervisor runs vCPUs at several VMPLs, and which SEV_FEATURES
 * those beyond VMPL0 can have more than the launch's.
 */
void sev_fw_set_multi_vmpl(bool on, uint64_t features, int device_vmpl);
/* After sev_fw_init(): whether pages change hands without a request. */
void sev_fw_set_implicit_conversion(bool on);
/* Whether the hypervisor does page state changes as if it debugged them. */
void sev_fw_set_page_state_debug(bool on);
/*
 * As KVM_GET_CPUID2: the CPUID leaves of a vCPU, or -E2BIG where they are
 * more than the entries given.
 */
int sev_fw_get_cpuid(CPUState *cs, struct kvm_cpuid2 *cpuid);

/*
 * As KVM_MEMORY_ENCRYPT_OP with the KVM_SEV_* command CMD, and as the
 * SEV_ISSUE_CMD of /dev/sev: 0, or a negative error number with the
 * firmware's status in *ERROR.
 */
int sev_fw_guest_command(int cmd, void *data, int *error);
int sev_fw_platform_command(int cmd, void *data, int *error);

/* For the firmware's own files. */
void sev_fw_build_vmsa(CPUX86State *env, struct sev_es_save_area *vmsa);
int snp_fw_command(int cmd, void *data, int *error);
/* What the chip makes of its secret for LABEL and DATA. */
void sev_fw_chip_derive(const char *label, const void *data, size_t len,
                        uint8_t out[48]);

#endif
