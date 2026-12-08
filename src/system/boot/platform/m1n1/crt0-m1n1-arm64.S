/*
 * RenkuMobileOS m1n1 boot platform entry.
 *
 * The loader is an arm64 Linux "Image": m1n1 (iPhone X, Apple silicon) and
 * QEMU's -kernel both load it at a 2 MiB aligned address of their choosing
 * and jump to offset 0 with the MMU off and x0 = physical address of the
 * flattened device tree.
 *
 * Distributed under the terms of the MIT License.
 */

#include <arch/arm64/arch_page_size.h>

#if ARM64_PAGE_SIZE == 16384
#	define IMAGE_PAGE_FLAGS	(2 << 1)
#else
#	define IMAGE_PAGE_FLAGS	(1 << 1)
#endif
	// bit 3: may be placed anywhere in physical memory
#define IMAGE_FLAGS		(IMAGE_PAGE_FLAGS | (1 << 3))


	.section	.text.head, "ax"

	.globl	ImageBase
ImageBase:
	b		m1n1_entry			// code0
	.long	0					// code1
	.quad	0					// text_offset
	.quad	_end - ImageBase	// image_size
	.quad	IMAGE_FLAGS			// flags
	.quad	0					// res2
	.quad	0					// res3
	.quad	0					// res4
	.long	0x644d5241			// magic "ARM\x64"
	.long	0					// res5

	.align	12

	.globl	_start
_start:
m1n1_entry:
	mov		x19, x0				// device tree, or iBoot boot_args (PongoOS)

	// mask everything, we run with polling only
	msr		daifset, #0xf

	// PongoOS "bootr" jumps here at EL1 with its identity map and caches
	// still on. Write back and drop what the caches hold for this image,
	// the payload behind it and boot_args, then turn the MMU off, which is
	// how m1n1 and QEMU hand over.
	mrs		x0, CurrentEL
	cmp		x0, #(1 << 2)
	b.ne	5f
	mrs		x0, sctlr_el1
	tbz		x0, #0, 5f
	adr		x20, ImageBase
	ldr		x1, [x20, #16]			// image_size
	mov		x2, #0x3fff
	add		x1, x1, x2
	and		x1, x1, #~0x3fff
	add		x2, x20, x1				// where the installer puts its payload
	mov		x21, x2					// end of the range to clean
	ldr		x3, [x2]
	ldr		x4, =0x31594150534f4d52	// "RMOSPAY1"
	cmp		x3, x4
	b.ne	4f
	ldr		w4, [x2, #8]			// dtb size
	ldr		w5, [x2, #12]			// compressed image size
	add		x4, x4, #15
	and		x4, x4, #~15
	add		x21, x2, #32
	add		x21, x21, x4
	add		x21, x21, x5
4:	mrs		x3, ctr_el0
	ubfx	x3, x3, #16, #4			// DminLine: log2(words)
	mov		x4, #4
	lsl		x4, x4, x3				// line size in bytes
	sub		x5, x4, #1
	bic		x0, x20, x5
6:	dc		civac, x0
	add		x0, x0, x4
	cmp		x0, x21
	b.lo	6b
	bic		x0, x19, x5
	add		x21, x19, #0x400		// boot_args
7:	dc		civac, x0
	add		x0, x0, x4
	cmp		x0, x21
	b.lo	7b
	dsb		sy
	mrs		x0, sctlr_el1
	mov		x1, #((1 << 0) | (1 << 2) | (1 << 12))	// M, C, I
	bic		x0, x0, x1
	msr		sctlr_el1, x0
	isb
	ic		iallu
	tlbi	vmalle1
	dsb		sy
	isb
5:

	// drop from EL2 to EL1 if we were entered at EL2 (QEMU virtualization=on)
	mrs		x0, CurrentEL
	lsr		x0, x0, #2
	cmp		x0, #2
	b.ne	1f
	mov		x0, #(1 << 31)		// HCR_EL2.RW: EL1 is AArch64
	msr		hcr_el2, x0
	mov		x0, #3				// CNTHCTL_EL2: EL1 may use the timers
	msr		cnthctl_el2, x0
	msr		cntvoff_el2, xzr
	mov		x0, #0x3c5			// SPSR: EL1h, DAIF masked
	msr		spsr_el2, x0
	adr		x0, 1f
	msr		elr_el2, x0
	isb
	eret
1:
	// allow FP/SIMD at EL1, the compiler uses it for memcpy and friends
	mov		x0, #(3 << 20)
	msr		cpacr_el1, x0
	isb

	adrp	x0, m1n1_stack_top
	add		x0, x0, #:lo12:m1n1_stack_top
	mov		sp, x0

	// early exception vectors: report and stop
	adr		x0, m1n1_vectors
	msr		vbar_el1, x0
	isb

	// apply our own R_AARCH64_RELATIVE relocations
	adr		x0, ImageBase
	adrp	x1, _DYNAMIC
	add		x1, x1, #:lo12:_DYNAMIC
	mov		x2, xzr
	mov		x3, xzr
	bl		_relocate
	cbnz	x0, 2f

	mov		x0, x19
	adr		x1, ImageBase
	bl		m1n1_main

2:	wfe
	b		2b


	.macro	m1n1_vector kind
	.align	7
	mov		x0, #\kind
	b		m1n1_vector_common
	.endm

	.align	11
	.globl	m1n1_vectors
m1n1_vectors:
	.irp	kind, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	m1n1_vector \kind
	.endr

m1n1_vector_common:
	mrs		x1, esr_el1
	mrs		x2, elr_el1
	mrs		x3, far_el1
	mov		x4, sp
	bl		m1n1_exception
3:	wfe
	b		3b


	.section	.data
	.align	16
m1n1_stack:
	.skip	256 * 1024
	.globl	m1n1_stack_top
m1n1_stack_top:
