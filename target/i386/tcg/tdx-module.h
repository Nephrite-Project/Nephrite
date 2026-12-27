/*
 * The TDX module, and KVM's part in running TDs, for TCG
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_I386_TCG_TDX_MODULE_H
#define TARGET_I386_TCG_TDX_MODULE_H

/*
 * As KVM_MEMORY_ENCRYPT_OP with the KVM_TDX_* command CMD, of the VM or of
 * the vCPU CS: 0, or a negative error number.
 */
int tdx_module_command(CPUState *cs, int cmd, uint32_t flags, void *data);
void tdx_module_add_private_ram(RAMBlock *rb);
/* The rate of the TD's TSC, a multiple of 25 MHz, or 0: about TCG's. */
int tdx_module_set_tsc_khz(uint32_t khz);
/*
 * What the host does: whether it converts pages that the TD accesses as what
 * they are not, and maps private memory by pages of 2 MiB.
 */
void tdx_module_set_host(bool implicit_conversion, bool huge_pages);
/* The machine's reset: a new TD takes the place of the last one. */
void tdx_module_restart(void);

#endif
