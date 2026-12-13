/*
 * The legacy window and ports of a PCI VGA
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/pci/pci.h"
#include "vga_int.h"

/*
 * Containers of the device's own for its window at A0000h and its ports at
 * 3B0h-3DFh, whose VGA ranges reach its bus through pci_register_vga(): its
 * command register's I/O and Memory Space Enable bits gate them, as all of a
 * PCI device's decoding (PCI Local Bus Specification 3.0, 6.2.2, Table 6-1),
 * and its bridges' VGA Enable bits route them.
 */
void vga_pci_legacy_init(VGACommonState *s, Object *obj, PCIDevice *dev)
{
    memory_region_init(&s->legacy_mem, obj, "vga-legacy",
                       QEMU_PCI_VGA_MEM_BASE + QEMU_PCI_VGA_MEM_SIZE);
    memory_region_init(&s->legacy_io, obj, "vga-legacy-io",
                       QEMU_PCI_VGA_IO_HI_BASE + QEMU_PCI_VGA_IO_HI_SIZE);
    memory_region_init_alias(&s->legacy_window, obj, "vga-legacy-window",
                             &s->legacy_mem, QEMU_PCI_VGA_MEM_BASE,
                             QEMU_PCI_VGA_MEM_SIZE);
    memory_region_init_alias(&s->legacy_io_lo, obj, "vga-legacy-io-lo",
                             &s->legacy_io, QEMU_PCI_VGA_IO_LO_BASE,
                             QEMU_PCI_VGA_IO_LO_SIZE);
    memory_region_init_alias(&s->legacy_io_hi, obj, "vga-legacy-io-hi",
                             &s->legacy_io, QEMU_PCI_VGA_IO_HI_BASE,
                             QEMU_PCI_VGA_IO_HI_SIZE);
    pci_register_vga(dev, &s->legacy_window, &s->legacy_io_lo,
                     &s->legacy_io_hi);
}

/*
 * vga_init() for a PCI VGA, its legacy ranges as vga_pci_legacy_init() has
 * them. VBE's ports at 1CEh, which no PC's VGA has, stay on the bus.
 */
void vga_init_pci(VGACommonState *s, Object *obj, PCIDevice *dev,
                  bool init_vga_ports)
{
    vga_pci_legacy_init(s, obj, dev);
    vga_init(s, obj, &s->legacy_mem, &s->legacy_io, init_vga_ports);
    memory_region_init_alias(&s->legacy_vbe, obj, "vga-vbe", &s->legacy_io,
                             0x1ce, 3);
    memory_region_add_subregion(pci_address_space_io(dev), 0x1ce,
                                &s->legacy_vbe);
}
