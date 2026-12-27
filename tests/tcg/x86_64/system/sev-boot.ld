/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * A 64 KiB firmware image. The program is copied to memory that the guest is
 * launched with (sev_metadata in sev-boot.S) and runs there.
 */
SECTIONS {
	. = 0x20000;
	.text : AT(0xffff0000) {
		__program = .;
		*(.text*)
		*(.rodata*)
		*(.data*)
		. = ALIGN(4);
		__program_end = .;
	}
	ASSERT(__program_end - __program <= 0xf000, "the program is too large")

	.bss (NOLOAD) : {
		__bss_start = .;
		*(.bss*)
		*(COMMON)
		. = ALIGN(4);
		__bss_end = .;
	}
	ASSERT(__bss_end <= 0x60000, "the guest's memory is too small")

	.boot 0xfffff000 : AT(0xfffff000) { *(.boot) }
	.metadata 0xffffff00 : AT(0xffffff00) { *(.metadata) }
	.guids 0xffffffa2 : AT(0xffffffa2) { *(.guids) }
	.reset 0xfffffff0 : AT(0xfffffff0) { *(.reset) }

	/DISCARD/ : {
		*(.note*)
		*(.comment)
		*(.eh_frame*)
	}
}
