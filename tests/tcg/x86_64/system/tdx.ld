/*
 * A TD's firmware as a flat image that ends at 4 GiB
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
OUTPUT_FORMAT("elf64-x86-64")
ENTRY(start)

image_size = 0x20000;
image = 0x100000000 - image_size;
temp_mem = 0x100000;
temp_mem_size = 0x80000;
hob = temp_mem + temp_mem_size;

SECTIONS
{
    . = image;
    .text : { *(.text .text.*) }
    .rodata : {
        *(.rodata .rodata.*)
        . = ALIGN(8);
        fixups_start = .;
        *(.fixups)
        fixups_end = .;
    }
    .data : { *(.data .data.*) }
    .tdvf : { *(.tdvf) }
    tdvf_offset = 0x100000000 - ADDR(.tdvf);
    .guids 0xffffffe0 - 40 : { *(.guids) }
    .reset 0xfffffff0 : { *(.reset) . = 0xf; BYTE(0) }

    .bss temp_mem (NOLOAD) : { *(.bss .bss.* COMMON) }
    ASSERT(SIZEOF(.bss) <= temp_mem_size, "The .bss outgrows its memory")

    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) }
}
