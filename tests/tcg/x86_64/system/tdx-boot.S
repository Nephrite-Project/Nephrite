/*
 * The firmware of a TD, as small as can be, that runs a test's main()
 *
 * All vCPUs start at the reset vector, in protected mode without paging, with
 * the GPA width in EBX and their index in ESI (Intel TDX Module Base
 * Architecture Specification 348549-009, 11.3). The first 4 GiB are mapped as
 * private memory at 0, and as shared memory at SHARED_BASE.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define PAGE            4096
#define STACK_SIZE      0x4000
#define MAX_CPUS        4

#define CS32            0x08
#define DS              0x10
#define CS64            0x18

/* Where the descriptor has the image start in the file. */
#ifndef IMAGE_OFFSET
#define IMAGE_OFFSET    0
#endif

        .code32
        .section .text
        .global start
start:
        cmp     $MAX_CPUS, %esi
        jae     stop
        test    %esi, %esi
        jnz     wait_tables

        /* The last level is pages of 2 MiB; the shared bit is GPAW - 1. */
        lea     -33(%ebx), %ecx
        mov     $1, %edx
        shl     %cl, %edx               /* the entries' upper half */
        xor     %ecx, %ecx
1:      mov     %ecx, %eax
        shl     $21, %eax
        or      $0xe3, %eax             /* present, writable, A, D, 2 MiB */
        mov     %eax, pd(, %ecx, 8)
        movl    $0, pd + 4(, %ecx, 8)
        mov     %eax, pd_shared(, %ecx, 8)
        mov     %edx, pd_shared + 4(, %ecx, 8)
        inc     %ecx
        cmp     $2048, %ecx
        jb      1b
        xor     %ecx, %ecx
2:      mov     %ecx, %eax
        shl     $12, %eax
        lea     pd + 0x23(%eax), %edx
        mov     %edx, pdpt(, %ecx, 8)
        lea     pd_shared + 0x23(%eax), %edx
        mov     %edx, pdpt_shared(, %ecx, 8)
        inc     %ecx
        cmp     $4, %ecx
        jb      2b
        movl    $pdpt + 0x23, pml4
        movl    $pdpt_shared + 0x23, pml4 + 8
        movl    $1, tables_ready

wait_tables:
        pause
        cmpl    $0, tables_ready
        je      wait_tables

        mov     %cr4, %eax
        or      $0x620, %eax            /* PAE, OSFXSR, OSXMMEXCPT */
        mov     %eax, %cr4
        mov     $pml4, %eax
        mov     %eax, %cr3
        lgdt    gdt_desc
        mov     %cr0, %eax
        or      $0x80000000, %eax
        mov     %eax, %cr0
        ljmp    $CS64, $start64
stop:
        pause
        jmp     stop

        .code64
start64:
        mov     $DS, %eax
        mov     %eax, %ds
        mov     %eax, %es
        mov     %eax, %ss
        mov     %esi, %edi
        mov     %ebx, %ebx
        mov     %rbx, %rsi
        lea     1(%rdi), %eax
        imul    $STACK_SIZE, %eax, %eax
        lea     stacks(%rax), %rsp
        xor     %ebp, %ebp
        call    tdx_start
3:      pause
        jmp     3b

        /*
         * Vector N's stub is at stubs + 16 * N: the CPU's error code or 0,
         * then the vector.
         */
        .balign 16
        .global stubs
stubs:
        .set    vector, 0
        .rept   256
        .balign 16
        .if     !(vector == 8 || (vector >= 10 && vector <= 14) || \
                  vector == 17 || vector == 21)
        push    $0
        .endif
        push    $vector
        jmp     common
        .set    vector, vector + 1
        .endr

common:
        push    %rax
        push    %rcx
        push    %rdx
        push    %rbx
        push    %rbp
        push    %rsi
        push    %rdi
        push    %r8
        push    %r9
        push    %r10
        push    %r11
        push    %r12
        push    %r13
        push    %r14
        push    %r15
        mov     %rsp, %rdi
        mov     %rsp, %rbx
        and     $~15, %rsp
        call    trap_handler
        mov     %rbx, %rsp
        pop     %r15
        pop     %r14
        pop     %r13
        pop     %r12
        pop     %r11
        pop     %r10
        pop     %r9
        pop     %r8
        pop     %rdi
        pop     %rsi
        pop     %rbp
        pop     %rbx
        pop     %rdx
        pop     %rcx
        pop     %rax
        add     $16, %rsp
        iretq

        /*
         * void tdcall(struct tdcall_regs *): TDCALL with all of the
         * registers that it can take and change.
         */
        .global tdcall
tdcall:
        push    %rbx
        push    %rbp
        push    %r12
        push    %r13
        push    %r14
        push    %r15
        push    %rdi
        mov     %rdi, %rax
        mov     8(%rax), %rcx
        mov     16(%rax), %rdx
        mov     24(%rax), %rbx
        mov     40(%rax), %rbp
        mov     48(%rax), %rsi
        mov     56(%rax), %rdi
        mov     64(%rax), %r8
        mov     72(%rax), %r9
        mov     80(%rax), %r10
        mov     88(%rax), %r11
        mov     96(%rax), %r12
        mov     104(%rax), %r13
        mov     112(%rax), %r14
        mov     120(%rax), %r15
        mov     (%rax), %rax
4:      .byte   0x66, 0x0f, 0x01, 0xcc
5:      push    %rax
        mov     8(%rsp), %rax
        mov     %rcx, 8(%rax)
        mov     %rdx, 16(%rax)
        mov     %rbx, 24(%rax)
        mov     %rbp, 40(%rax)
        mov     %rsi, 48(%rax)
        mov     %rdi, 56(%rax)
        mov     %r8, 64(%rax)
        mov     %r9, 72(%rax)
        mov     %r10, 80(%rax)
        mov     %r11, 88(%rax)
        mov     %r12, 96(%rax)
        mov     %r13, 104(%rax)
        mov     %r14, 112(%rax)
        mov     %r15, 120(%rax)
        pop     %rcx
        mov     %rcx, (%rax)
        pop     %rdi
        pop     %r15
        pop     %r14
        pop     %r13
        pop     %r12
        pop     %rbp
        pop     %rbx
        ret
        .pushsection .fixups, "a"
        .quad   4b, 5b
        .popsection

        .section .rodata
        .balign 8
        .global gdt
gdt:
        .quad   0
        .quad   0x00cf9b000000ffff      /* CS32 */
        .quad   0x00cf93000000ffff      /* DS */
        .quad   0x00af9b000000ffff      /* CS64 */
        .quad   0x00cff3000000ffff      /* DS, DPL 3 */
        .quad   0x00affb000000ffff      /* CS64, DPL 3 */
gdt_end:
gdt_desc:
        .word   gdt_end - gdt - 1
        .long   gdt

        .section .bss
        .balign PAGE
pml4:   .skip   PAGE
pdpt:   .skip   PAGE
pdpt_shared: .skip PAGE
        .global pd
pd:     .skip   4 * PAGE
        .global pd_shared
pd_shared: .skip 4 * PAGE
stacks: .skip   MAX_CPUS * STACK_SIZE
tables_ready: .skip 4

        /*
         * What the loader reads: the TDVF descriptor (Intel TDX Virtual
         * Firmware Design Guide 344991-004, chapter 11), and the table of
         * GUIDs that ends 32 bytes before the image does, whose entry gives
         * the descriptor's offset from the end.
         */
        .section .tdvf, "a"
        .balign 16
tdvf:
        .ascii  "TDVF"
        .long   tdvf_end - tdvf
        .long   1                       /* version */
        .long   3                       /* sections */
        /* The image, measured. */
        .long   IMAGE_OFFSET
        .long   image_size
        .quad   image
        .quad   image_size
        .long   0, 1
        /* Memory that is there from the start, with this program's .bss. */
        .long   0, 0
        .quad   temp_mem
        .quad   temp_mem_size
        .long   3, 0
        /* The hand-off block list. */
        .long   0, 0
        .quad   hob
        .quad   0x2000
        .long   2, 0
tdvf_end:

        .section .guids, "a"
guids:
        .long   tdvf_offset
        .word   22
        .long   0xe47a6535
        .word   0x984a, 0x4798
        .byte   0x86, 0x5e, 0x46, 0x85, 0xa7, 0xbf, 0x8e, 0xc2
        .word   guids_end - guids
        .long   0x96b582de
        .word   0x1fb2, 0x45f7
        .byte   0xba, 0xea, 0xa3, 0x66, 0xc5, 0x5a, 0x08, 0x2d
guids_end:

        .section .reset, "ax"
        .code32
        jmp     start
