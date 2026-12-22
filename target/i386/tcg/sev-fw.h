/*
 * AMD's SEV firmware, and KVM's part in launching guests, for TCG
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_I386_TCG_SEV_FW_H
#define TARGET_I386_TCG_SEV_FW_H

struct sev_es_save_area;

/* The version that the firmware reports. */
#define SEV_FW_API_MAJOR 1
#define SEV_FW_API_MINOR 58
#define SEV_FW_API_BUILD 1

/* The C-bit's position on Zen 3 and later. */
#define SEV_FW_CBITPOS 51

/* Before the machine is built: what kind of guest it is for. */
bool sev_fw_init(bool snp, bool es, int cbitpos, Error **errp);
/* Memory that the guest can encrypt. */
void sev_fw_add_ram(RAMBlock *rb);
/*
 * As KVM_MEMORY_ENCRYPT_OP with the KVM_SEV_* command CMD, and as the
 * SEV_ISSUE_CMD of /dev/sev: 0, or a negative error number with the
 * firmware's status in *ERROR.
 */
int sev_fw_guest_command(int cmd, void *data, int *error);
int sev_fw_platform_command(int cmd, void *data, int *error);

/* For the firmware's own files. */
void sev_fw_build_vmsa(CPUX86State *env, struct sev_es_save_area *vmsa);
/* What the chip makes of its secret for LABEL and DATA. */
void sev_fw_chip_derive(const char *label, const void *data, size_t len,
                        uint8_t out[48]);

#endif
