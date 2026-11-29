/*
 * FreeBSD IA-64 register structures
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_REG_H
#define TARGET_ARCH_REG_H

/* compare to sys/ia64/include/_regset.h (stable/10) */

/* union _ia64_fpreg: a register in the spill format of stf.spill. */
typedef struct target_ia64_fpreg {
    uint64_t bits[2];
} QEMU_ALIGNED(16) target_ia64_fpreg_t;

struct target_ia64_special {
    uint64_t sp;
    uint64_t unat;          /* NaT before spilling */
    uint64_t rp;
    uint64_t pr;
    uint64_t pfs;
    uint64_t bspstore;
    uint64_t rnat;
    uint64_t __spare;
    /* Userland context and syscalls */
    uint64_t tp;
    uint64_t rsc;
    uint64_t fpsr;
    uint64_t psr;
    /* ASYNC: Interrupt specific */
    uint64_t gp;
    uint64_t ndirty;
    uint64_t cfm;
    uint64_t iip;
    uint64_t ifa;
    uint64_t isr;
};

struct target_ia64_high_fp {
    target_ia64_fpreg_t fr[96];         /* f32-f127 */
};

struct target_ia64_callee_saved {
    uint64_t unat;          /* NaT after spilling. */
    uint64_t gr4;
    uint64_t gr5;
    uint64_t gr6;
    uint64_t gr7;
    uint64_t br1;
    uint64_t br2;
    uint64_t br3;
    uint64_t br4;
    uint64_t br5;
    uint64_t lc;
    uint64_t __spare;
};

struct target_ia64_callee_saved_fp {
    target_ia64_fpreg_t fr2_5[4];       /* f2-f5 */
    target_ia64_fpreg_t fr16_31[16];    /* f16-f31 */
};

struct target_ia64_caller_saved {
    uint64_t unat;          /* NaT after spilling. */
    uint64_t gr2;
    uint64_t gr3;
    uint64_t gr8;
    uint64_t gr9;
    uint64_t gr10;
    uint64_t gr11;
    uint64_t gr14_31[18];   /* gr14-gr31 */
    uint64_t br6;
    uint64_t br7;
    uint64_t ccv;
    uint64_t csd;
    uint64_t ssd;
};

struct target_ia64_caller_saved_fp {
    target_ia64_fpreg_t fr6_15[10];     /* f6-f15 */
};

/* compare to sys/ia64/include/reg.h */
typedef struct target_reg {
    struct target_ia64_special r_special;
    struct target_ia64_callee_saved r_preserved;
    struct target_ia64_caller_saved r_scratch;
} target_reg_t;

typedef struct target_fpreg {
    struct target_ia64_callee_saved_fp fpr_preserved;
    struct target_ia64_caller_saved_fp fpr_scratch;
    struct target_ia64_high_fp fpr_high;
} target_fpreg_t;

QEMU_BUILD_BUG_ON(sizeof(struct target_ia64_special) != 144);
QEMU_BUILD_BUG_ON(sizeof(struct target_ia64_callee_saved) != 96);
QEMU_BUILD_BUG_ON(sizeof(struct target_ia64_callee_saved_fp) != 320);
QEMU_BUILD_BUG_ON(sizeof(struct target_ia64_caller_saved) != 240);
QEMU_BUILD_BUG_ON(sizeof(struct target_ia64_caller_saved_fp) != 160);
QEMU_BUILD_BUG_ON(sizeof(struct target_ia64_high_fp) != 1536);

#endif /* TARGET_ARCH_REG_H */
