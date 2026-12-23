/*
 * Guest setjmp / longjmp implementation.
 */
	.syntax unified
	.arm
	.text
	.align 2

	.global ios_setjmp
	.type ios_setjmp, %function
ios_setjmp:
	mov	ip, sp
	stmia	r0!, {r4-r11, ip, lr}
	vstmia	r0, {d8-d15}
	mov	r0, #0
	bx	lr
	.size ios_setjmp, . - ios_setjmp

	.global ios_longjmp
	.type ios_longjmp, %function
ios_longjmp:
	mov	ip, r0
	ldmia	ip!, {r4-r11}
	ldmia	ip!, {r2, lr}
	vldmia	ip, {d8-d15}
	mov	sp, r2
	movs	r0, r1
	moveq	r0, #1
	bx	lr
	.size ios_longjmp, . - ios_longjmp
