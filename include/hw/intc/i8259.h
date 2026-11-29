#ifndef HW_I8259_H
#define HW_I8259_H

#include "hw/intc/intc.h"

/* i8259.c */

typedef struct I8259PICState I8259PICState;

extern I8259PICState *isa_pic;

/*
 * i8259_init()
 *
 * Create a i8259 device on an ISA @bus,
 * connect its output to @parent_irq_in,
 * return an (allocated) array of 16 input IRQs.
 */
qemu_irq *i8259_init(ISABus *bus, qemu_irq parent_irq_in);

/*
 * Create an emulated master/slave pair without changing the legacy isa_pic
 * global.  If @pic is non-NULL, return the pair through it.
 * The returned input array is allocated as for i8259_init().
 */
qemu_irq *i8259_init_pair(ISABus *bus, qemu_irq parent_irq_in,
                          I8259PICState **pic);
qemu_irq *kvm_i8259_init(ISABus *bus);
qemu_irq *bhyve_i8259_init(ISABus *bus);
int pic_get_output(I8259PICState *s);
int pic_read_irq(I8259PICState *s);
void i8259_pic_print_info(InterruptStatsProvider *obj, GString *buf);

#endif
