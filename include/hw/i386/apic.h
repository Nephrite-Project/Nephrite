#ifndef APIC_H
#define APIC_H

typedef struct APICCommonState APICCommonState;

/* apic.c */
void apic_set_max_apic_id(uint32_t max_apic_id);
int apic_accept_pic_intr(APICCommonState *s);
bool apic_extint_open(APICCommonState *s);
void apic_deliver_pic_intr(APICCommonState *s, int level);
void apic_deliver_nmi(APICCommonState *s);
void apic_deliver_pmi(APICCommonState *s, bool mask);
int apic_get_interrupt(APICCommonState *s);
int cpu_set_apic_base(APICCommonState *s, uint64_t val);
uint64_t cpu_get_apic_base(APICCommonState *s);
bool cpu_is_apic_enabled(APICCommonState *s);
void cpu_set_apic_tpr(APICCommonState *s, uint8_t val);
uint8_t cpu_get_apic_tpr(APICCommonState *s);
void apic_init_reset(APICCommonState *s);
void apic_sipi(APICCommonState *s);
void apic_poll_irq(APICCommonState *s);
/* Whether it has an interrupt that the CPU's RFLAGS.IF alone can block. */
bool apic_has_interrupt(APICCommonState *s);
/*
 * A SEV-SNP guest's vCPU that runs at several VMPLs has an APIC for each: S,
 * one of them, is that of the VMPL that it runs at from now on. IPIs stay
 * within a VMPL, and one VMPL gets what devices send: VMPL, or, where that is
 * negative, the least privileged one that has enabled an APIC so far.
 */
void apic_select(APICCommonState *s);
void apic_set_device_vmpl(int vmpl);
/* The APIC of S's CPU that the pins and the messages of devices reach. */
APICCommonState *apic_for_devices(APICCommonState *s);
void apic_write_eoi(APICCommonState *s);
/*
 * Moves all vectors that wait to IRR, for a guest whose APIC is not this one;
 * level-triggered ones stay in service here until an EOI.
 */
void apic_take_requests(APICCommonState *s, uint32_t irr[8]);
/*
 * For a guest that takes interrupts by itself: the vector to give it next,
 * whatever the TPR, or -1 where none is or one in service goes first; how many
 * wait, and whether any is in service. The guest took VECTOR.
 */
int apic_next_vector(APICCommonState *s, int *waiting, bool *in_service);
void apic_acknowledge(APICCommonState *s, int vector);
int apic_get_sipi_vector(APICCommonState *s);
void apic_send_fixed_ipi(uint32_t dest, uint8_t vector);
void apic_send_user_ipi(APICCommonState *s, uint32_t ndst, uint8_t vector);
void apic_designate_bsp(APICCommonState *s, bool bsp);
int apic_get_highest_priority_irr(APICCommonState *s);
int apic_msr_read(APICCommonState *s, int index, uint64_t *val);
uint64_t apic_get_tsc_deadline(APICCommonState *s);
void apic_set_tsc_deadline(APICCommonState *s, uint64_t deadline);
void apic_tsc_changed(APICCommonState *s);
int apic_msr_write(APICCommonState *s, int index, uint64_t val);
bool is_x2apic_mode(APICCommonState *s);

/* pc.c */
APICCommonState *cpu_get_current_apic(void);

#endif
