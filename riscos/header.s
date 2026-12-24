@ EtnaRender: the i.MX6's GPU (a Vivante GC core: GC2000 on the Quad and
@ Dual, GC880 on the DualLite and Solo) for RISC OS, as Linux's etnaviv
@ driver drives it. Mesa's etnaviv driver, in the program, sends it work
@ through EtnaRender_Ioctl; RISC3D lists it as a 3D driver.
@
@ The SWI chunk (&5B040) and the error block (&824000) were allocated by
@ RISC OS Allocations on 17 December 2026 (until 0.19: &C3D80 and
@ &81D380, provisional).
@
@ SPDX-License-Identifier: GPL-2.0-only
@ Copyright (c) 2026 Andrew Youll

	.syntax	unified
	.arm
	.section .text.header, "ax"
	.global	module_start
module_start:
	.word	0				@ start
	.word	cm_init - module_start
	.word	cm_final - module_start
	.word	service - module_start
	.word	title - module_start
	.word	help - module_start
	.word	commands - module_start
	.word	0x5B040				@ SWI chunk (allocated 17 Dec 2026)
	.word	cm_swi - module_start
	.word	swi_names - module_start
	.word	0				@ SWI decoding code
	.word	0				@ messages file
	.word	flags - module_start

title:	.asciz	"EtnaRender"
help:	.asciz	"EtnaRender\t0.39 (24 Dec 2026) i.MX6 GPU driver (Vivante GC), after Linux's etnaviv"
swi_names:
	.asciz	"EtnaRender\0Info\0Open\0Close\0Ioctl\0Reset\0Debug\0"
	.align	2
commands:
	.asciz	"EtnaRender"
	.align	2
	.word	cm_command_0 - module_start
	.word	0x00210000			@ (0.07) 0-33 parameters: counters <event> ... (32)
	.word	0
	.word	cmd_help - module_start
	.asciz	"EtnaPower"
	.align	2
	.word	cm_command_1 - module_start
	.word	0x00000000
	.word	0
	.word	power_help - module_start
	.asciz	"EtnaReset"
	.align	2
	.word	cm_command_2 - module_start
	.word	0x00010000			@ 0-1 parameters
	.word	0
	.word	reset_help - module_start
	.word	0
cmd_help:
	.asciz	"*EtnaRender shows the GPU, its memory and what it has done. *EtnaRender counters <event> ... counts up to 32 of the GPU's performance counter events (by number or name), for every program; *EtnaRender counters shows the totals, *EtnaRender counters list the events, *EtnaRender counters off stops them. *EtnaRender cache <KB> sets from what size a cached buffer's cleaning does the whole cache. *EtnaRender sleep on|off sets whether a GPU wait another thread or task takes ends with EINTR. *EtnaRender memory <keep MB> <ahead MB> sets the buffer memory kept between programs and claimed ahead. *EtnaRender upcalls off makes GPU waits simply poll, with no OS_UpCall 6 and no OS_SetCallBack (on: the default). *EtnaRender irqack off turns off the interrupt's acknowledging the GPU outside the driver's life (on: the default). *EtnaRender claimclean off stops new buffer pages being cleaned from the caches when claimed (on: the default, by address). *EtnaRender gpuclock 2, 4 or 8 divides the GPU's clock (less current, less speed); 1 is full speed. *EtnaRender 2d on uses the 2D core (GC320) for video, 2d off doesn't, 2d zero starts its times again. *EtnaRender cleancost measures again what cleaning the caches costs. *EtnaRender hang on keeps the commands of the next job that hangs the GPU, hang save <file> writes them, hang off stops.\rSyntax: *EtnaRender [counters [list | off | <event> ...] | cache [<KB>] | cleancost | sleep on|off | memory [<keep MB> [<ahead MB>]] | upcalls on|off | irqack on|off | claimclean on|off | gpuclock 1|2|4|8 | 2d on|off|zero | hang on|off|save <file>]"
power_help:
	.asciz	"*EtnaPower shows the i.MX6's power and clock registers for the GPU, as they are now and as they were when EtnaRender started.\rSyntax: *EtnaPower"
reset_help:
	.asciz	"*EtnaReset recovers the GPU after a program failed: every job running or waiting is ended (as failed) and the GPU is reset. *EtnaReset all also closes every EtnaRender file, with its buffers, for programs that stopped without closing theirs (any program still using the GPU must start again).\rSyntax: *EtnaReset [all]"
	.align	2
flags:	.word	1				@ 32-bit compatible

	.word	0				@ (no fast table)
@ Service_PreReset (&45), Service_WimpCloseDown (&53),
@ Service_ModulePostInit (&DA: RISC3D has arrived),
@ (0.13) Service_PreModeChange (&4D), (0.15) Service_PagesUnsafe/Safe
@ (&8E, &8F) and their 64-bit forms (&E3, &E4)
service:
	teq	r1, #0x53
	teqne	r1, #0x45
	teqne	r1, #0xDA
	teqne	r1, #0x4D
	teqne	r1, #0x8E			@ (0.15) Service_PagesUnsafe, PagesSafe
	teqne	r1, #0x8F
	teqne	r1, #0xE3			@ Service_PagesUnsafe64, PagesSafe64
	teqne	r1, #0xE4
	movne	pc, lr
	b	cm_service

@ The interrupt: IRQ mode, interrupts off, r12 = our private word. The
@ vector is claimed unshared and the interrupt always taken, so the
@ return is through lr (PRM: OS_ClaimDeviceVector).
	.global	irq_entry
irq_entry:
	@ (0.04) irq_c runs in SVC mode (interrupts still off), with SVC's
	@ r14 and SPSR kept: a SWI made in IRQ mode overwrites them, and the
	@ SVC code the interrupt had stopped then returns through a wrong
	@ r14 (V3DRender 0.34: a CM4's "abort on instruction fetch at &0").
	@ (0.15) irq_c now makes OS_SetCallBack (plat_wake: a wait parked in
	@ OS_UpCall 6 to look again), as V3DRender's does, which this allows.
	stmfd	sp!, {r0-r5, r12, lr}
	mrs	r4, cpsr			@ IRQ mode, I set
	bic	r5, r4, #0x1F
	orr	r5, r5, #0x13
	msr	cpsr_c, r5			@ SVC mode, I still set
	mrs	r1, spsr
	stmfd	sp!, {r1, lr}			@ SVC's SPSR and r14
	mov	r5, sp
	bic	sp, sp, #7			@ C wants an 8-byte aligned stack
	bl	irq_c
	mov	sp, r5
	ldmfd	sp!, {r1, lr}
	msr	spsr_cxsf, r1
	msr	cpsr_c, r4			@ back to IRQ mode
	ldmfd	sp!, {r0-r5, r12, pc}

@ (0.27) The 2D core's interrupt (device 42): as irq_entry, calling irq2d_c
	.global	irq2d_entry
irq2d_entry:
	stmfd	sp!, {r0-r5, r12, lr}
	mrs	r4, cpsr
	bic	r5, r4, #0x1F
	orr	r5, r5, #0x13
	msr	cpsr_c, r5
	mrs	r1, spsr
	stmfd	sp!, {r1, lr}
	mov	r5, sp
	bic	sp, sp, #7
	bl	irq2d_c
	mov	sp, r5
	ldmfd	sp!, {r1, lr}
	msr	spsr_cxsf, r1
	msr	cpsr_c, r4
	ldmfd	sp!, {r0-r5, r12, pc}

@ (0.07) The counters' ticker (OS_CallEvery): IRQ or SVC mode, interrupts
@ off, r12 = our private word. ticker_c runs in SVC mode, with SVC's r14
@ and SPSR kept, as irq_c does; the return is through lr.
	.global	ticker_entry
ticker_entry:
	stmfd	sp!, {r0-r5, r12, lr}
	mrs	r4, cpsr
	orr	r5, r4, #0x13			@ (from IRQ, 0x12, or SVC, 0x13)
	orr	r5, r5, #0x80			@ interrupts still off
	msr	cpsr_c, r5
	mrs	r1, spsr
	stmfd	sp!, {r1, lr}
	mov	r5, sp
	bic	sp, sp, #7
	bl	ticker_c
	mov	sp, r5
	ldmfd	sp!, {r1, lr}
	msr	spsr_cxsf, r1
	msr	cpsr_c, r4
	ldmfd	sp!, {r0-r5, r12, pc}

@ (0.33) EventV: the VSync event (4) calls vsync_c, as the ticker calls
@ ticker_c; every event is passed on (the return is through lr)
	.global	event_entry
event_entry:
	teq	r0, #4
	movne	pc, lr
	stmfd	sp!, {r0-r5, r12, lr}
	mrs	r4, cpsr
	orr	r5, r4, #0x13			@ (from IRQ, 0x12, or SVC, 0x13)
	orr	r5, r5, #0x80			@ interrupts still off
	msr	cpsr_c, r5
	mrs	r1, spsr
	stmfd	sp!, {r1, lr}
	mov	r5, sp
	bic	sp, sp, #7
	bl	vsync_c
	mov	sp, r5
	ldmfd	sp!, {r1, lr}
	msr	spsr_cxsf, r1
	msr	cpsr_c, r4
	ldmfd	sp!, {r0-r5, r12, pc}

@ (0.15) The callback (OS_AddCallBack, from the ticker): SVC mode;
@ callback_c runs with interrupts on, every register kept (V3DRender's)
	.global	callback_entry
callback_entry:
	stmfd	sp!, {r0-r12, lr}
	mrs	r4, cpsr
	mov	r5, sp
	bic	sp, sp, #7			@ C wants an 8-byte aligned stack
	cpsie	i
	bl	callback_c
	msr	cpsr_cxsf, r4
	mov	sp, r5
	ldmfd	sp!, {r0-r12, pc}

@ void call_hal (unsigned arg, void *routine, unsigned sb): a HAL routine
@ found with OS_Hardware 1, called directly (no SWI from the interrupt)
	.global	call_hal
call_hal:
	stmfd	sp!, {r4, r9, r12, lr}
	mov	r9, r2
	blx	r1
	ldmfd	sp!, {r4, r9, r12, pc}

@ The memory areas' handler: a PMP is never grown or shrunk by
@ OS_ChangeDynamicArea (r0 = 0 PreGrow, 2 PreShrink are refused)
	.global	pmp_handler
pmp_handler:
	cmp	r0, #0
	cmpne	r0, #2
	beq	1f
	msr	APSR_nzcvq, #0
	mov	pc, lr
1:	adr	r0, pmp_error
	msr	APSR_nzcvq, #0x10000000
	mov	pc, lr
pmp_error:
	.word	0x82400A
	.asciz	"EtnaRender's memory can't be resized"
	.align	2

@ RISC3D's call to a driver: r0 = 0 open, 1 close, 2 sync, 3 describe,
@ 4 hardware, 6 statistics
	.global	driver_entry
driver_entry:
	stmfd	sp!, {r0-r9, lr}
	mov	r0, sp
	bl	driver_call
	cmp	r0, #0
	bne	1f
	ldmfd	sp!, {r0-r9, lr}
	msr	APSR_nzcvq, #0
	mov	pc, lr
1:	add	sp, sp, #4			@ r0 = the error
	ldmfd	sp!, {r1-r9, lr}
	msr	APSR_nzcvq, #0x10000000
	mov	pc, lr

	.include "cmodule.inc"
	CM_COMMAND 0
	CM_COMMAND 1
	CM_COMMAND 2
