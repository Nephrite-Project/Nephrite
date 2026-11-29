/*
 * IA-64 FreeBSD ELF definitions
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_ARCH_ELF_H
#define TARGET_ARCH_ELF_H

/* compare to sys/ia64/include/elf.h and sys/ia64/ia64/elf_machdep.c */
#define elf_check_arch(x) ((x) == EM_IA_64)

#define ELF_START_MMAP          0x80000000
#define ELF_ET_DYN_LOAD_ADDR    0x01021000

#define ELF_CLASS       ELFCLASS64
#define ELF_DATA        ELFDATA2LSB
#define ELF_ARCH        EM_IA_64

/* FreeBSD/ia64 passes no AT_HWCAP. */
#define ELF_HWCAP       0

#define USE_ELF_CORE_DUMP
#define ELF_EXEC_PAGESIZE       4096

#endif /* TARGET_ARCH_ELF_H */
