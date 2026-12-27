/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Firmware for bare SEV, SEV-ES, and SEV-SNP guests: enters main() in long
 * mode, with 4 GiB mapped one to one as private memory, the first 2 MiB of
 * them by 4 KiB pages, and exceptions taken by sev_exception().
 *
 * It needs the C-bit at 51. Nothing here may be intercepted: a SEV-ES guest
 * has no handler for #VC before main().
 */

#define CBIT_HIGH	(1 << (51 - 32))
#define MSR_EFER	0xc0000080
#define MSR_SEV_STATUS	0xc0010131
#define STATUS_VTOM	(1 << 3)

	/* Where the linker script has .boot, from CS's base on. */
#define BOOT_OFFSET	0xf000

	.section .reset, "ax"
	.code16
	jmp	start16
	.balign	16

	.section .boot, "ax"
	.code16
start16:
	cli
	lgdtl	%cs:(gdtr - start16 + BOOT_OFFSET)
	movl	%cr0, %eax
	orl	$1, %eax
	movl	%eax, %cr0
	ljmpl	$8, $start32

	.code32
start32:
	movw	$16, %ax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %ss

	/* Without paging, all accesses are private, as tables have to be. */
	cld
	movl	$0xffff0000, %esi
	movl	$__program, %edi
	movl	$__program_end, %ecx
	subl	%edi, %ecx
	shrl	$2, %ecx
	rep movsl
	movl	$__bss_start, %edi
	movl	$__bss_end, %ecx
	subl	%edi, %ecx
	shrl	$2, %ecx
	xorl	%eax, %eax
	rep stosl

	/* Virtual TOM reserves the C-bit, and all below it is private. */
	movl	$MSR_SEV_STATUS, %ecx
	rdmsr
	movl	$CBIT_HIGH, %ebx
	testl	$STATUS_VTOM, %eax
	jz	1f
	xorl	%ebx, %ebx
1:
	movl	$sev_pdpt + 3, pml4
	movl	%ebx, pml4 + 4
	movl	$pd + 3, %eax
	xorl	%ecx, %ecx
1:	movl	%eax, sev_pdpt(, %ecx, 8)
	movl	%ebx, sev_pdpt + 4(, %ecx, 8)
	addl	$0x1000, %eax
	incl	%ecx
	cmpl	$4, %ecx
	jb	1b

	movl	$0x83, %eax
	xorl	%ecx, %ecx
2:	movl	%eax, pd(, %ecx, 8)
	movl	%ebx, pd + 4(, %ecx, 8)
	addl	$0x200000, %eax
	incl	%ecx
	cmpl	$2048, %ecx
	jb	2b
	movl	$sev_pt + 3, pd
	movl	%ebx, pd + 4

	movl	$3, %eax
	xorl	%ecx, %ecx
3:	movl	%eax, sev_pt(, %ecx, 8)
	movl	%ebx, sev_pt + 4(, %ecx, 8)
	addl	$0x1000, %eax
	incl	%ecx
	cmpl	$512, %ecx
	jb	3b

	/* PAE, OSFXSR, and OSXMMEXCPT. */
	movl	$0x620, %eax
	movl	%eax, %cr4
	movl	$pml4, %eax
	movl	%eax, %cr3
	movl	$MSR_EFER, %ecx
	rdmsr
	orl	$0x100, %eax
	wrmsr
	movl	%cr0, %eax
	andl	$~0x6000000c, %eax
	orl	$0x80010022, %eax
	movl	%eax, %cr0
	ljmpl	$24, $start64

	/* APs that nobody asked for. */
	.code16
ap_start16:
	cli
	hlt
	jmp	ap_start16

	.balign	8
gdt:
	.quad	0
	.quad	0x00cf9b000000ffff
	.quad	0x00cf93000000ffff
	.quad	0x00af9b000000ffff
gdtr:
	.word	. - gdt - 1
	.long	gdt

	.text
	.code64
start64:
	movw	$16, %ax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %ss
	leaq	stack_end(%rip), %rsp

	/* The IDT, of 32 gates that are 16 bytes apart, as their stubs are. */
	leaq	idt(%rip), %rdi
	movl	$stubs, %eax
	xorl	%ecx, %ecx
4:	movw	%ax, (%rdi)
	movw	$24, 2(%rdi)
	movw	$0x8e00, 4(%rdi)
	movl	%eax, %edx
	shrl	$16, %edx
	movw	%dx, 6(%rdi)
	addq	$16, %rdi
	addl	$16, %eax
	incl	%ecx
	cmpl	$32, %ecx
	jb	4b
	lidt	idtr(%rip)

	call	main
	movl	%eax, %edi
	call	sev_exit
5:	hlt
	jmp	5b

	/* An exception that sev_fixup is set for goes on there. */
	.balign	16
stubs:
	.set	vector, 0
	.rept	32
	.balign	16
	.if	!((0x60227d00 >> vector) & 1)
	pushq	$0
	.endif
	pushq	$vector
	jmp	exception
	.set	vector, vector + 1
	.endr

exception:
	/* #HV says that there is something in the doorbell page, no more. */
	cmpq	$28, (%rsp)
	jne	7f
	lock incl	sev_hv_count(%rip)
	addq	$16, %rsp
	iretq
7:	pushq	%rax
	movq	8(%rsp), %rax
	movq	%rax, sev_exc(%rip)
	movq	16(%rsp), %rax
	movq	%rax, sev_exc + 8(%rip)
	movq	%cr2, %rax
	movq	%rax, sev_exc + 16(%rip)
	movq	24(%rsp), %rax
	movq	%rax, sev_exc + 24(%rip)
	movq	sev_fixup(%rip), %rax
	testq	%rax, %rax
	jz	6f
	movq	%rax, 24(%rsp)
	movq	$0, sev_fixup(%rip)
	/* IRET compares it with what the shadow stack has, if there is one. */
	pushq	%rbx
	movq	%rax, %rbx
	xorl	%eax, %eax
	rdsspq	%rax
	testq	%rax, %rax
	jz	8f
	wrssq	%rbx, 8(%rax)
8:	popq	%rbx
	popq	%rax
	addq	$16, %rsp
	iretq
6:	call	sev_unexpected
	jmp	5b

	.balign	8
idtr:
	.word	32 * 16 - 1
	.quad	idt

	/* What SEV-SNP guests are launched with: base, length, and type. */
	.section .metadata, "a"
	.ascii	"ASEV"
	.long	metadata_end - .metadata
	.long	1
	.long	3
	/* Validated memory, the secrets page, and the CPUID page. */
	.long	0x20000, 0x40000, 1
	.long	0x60000, 0x1000, 2
	.long	0x61000, 0x1000, 3
metadata_end:

	/* OVMF's table, which ends 32 bytes before the image does. */
	.section .guids, "a"
	/* 00f771de-1a7e-4fcb-890e-68c77e2fb44e: where SEV-ES's APs start. */
	.long	ap_start16
	.word	22
	.byte	0xde, 0x71, 0xf7, 0x00, 0x7e, 0x1a, 0xcb, 0x4f
	.byte	0x89, 0x0e, 0x68, 0xc7, 0x7e, 0x2f, 0xb4, 0x4e
	/* dc886566-984a-4798-a75e-5585a7bf67cc: the metadata, from the end. */
	.long	0x100
	.word	22
	.byte	0x66, 0x65, 0x88, 0xdc, 0x4a, 0x98, 0x98, 0x47
	.byte	0xa7, 0x5e, 0x55, 0x85, 0xa7, 0xbf, 0x67, 0xcc
	/* 96b582de-1fb2-45f7-baea-a366c55a082d: the table's end. */
	.word	62
	.byte	0xde, 0x82, 0xb5, 0x96, 0xb2, 0x1f, 0xf7, 0x45
	.byte	0xba, 0xea, 0xa3, 0x66, 0xc5, 0x5a, 0x08, 0x2d

	.bss
	.balign	4096
pml4:	.skip	4096
	.globl	sev_pdpt
sev_pdpt:	.skip	4096
pd:	.skip	4 * 4096
	.globl	sev_pt
sev_pt:	.skip	4096
idt:	.skip	512
	.skip	16384
stack_end:

	.globl	sev_hv_count
sev_hv_count:	.skip	8
	.globl	sev_exc, sev_fixup
sev_exc:	.skip	32
sev_fixup:	.skip	8
