/*
 * Calling convention bridge between iOS armv6/armv7 guest code and PS Vita
 * softfp AAPCS host code.
 */
	.syntax unified
	.arm
	.text

	.align 2
	.global import_entry
	.type import_entry, %function
import_entry:
	push	{r0-r3}
	mov	r0, sp			@ the word list
	mov	r1, lr			@ guest return address, for logs
	mov	r2, r12			@ the adapter: import_dispatch takes the HLE lock around it
	push	{r4, lr}
	mov	r4, sp
	bic	sp, sp, #7
	bl	import_dispatch
	mov	sp, r4
	pop	{r4, lr}
	add	sp, sp, #16
	bx	lr
	.size import_entry, . - import_entry

	@ import_entry_nolock: the same for the .def's nolock functions (pure,
	@ or thread-safe on their own), which run without the HLE lock: no
	@ waiting for it on the hot calls (the guest mutexes, memcpy, the math).
	@ import_dispatch_nolock (imports.c) only adds the profiler's bookkeeping
	.align 2
	.global import_entry_nolock
	.type import_entry_nolock, %function
import_entry_nolock:
	push	{r0-r3}
	mov	r0, sp			@ the word list
	mov	r1, lr			@ guest return address, for logs
	mov	r2, r12			@ the adapter
	push	{r4, lr}
	mov	r4, sp
	bic	sp, sp, #7
	bl	import_dispatch_nolock
	mov	sp, r4
	pop	{r4, lr}
	add	sp, sp, #16
	bx	lr
	.size import_entry_nolock, . - import_entry_nolock

	@ uint64_t guest_call_raw(uintptr_t fn, const uint32_t *words, int nwords)
	.align 2
	.global guest_call_raw
	.type guest_call_raw, %function
guest_call_raw:
	push	{r4-r11, lr}		@ 36 bytes
	sub	sp, sp, #4		@ keep 8-byte alignment
	mov	r4, r0
	mov	r5, r1
	mov	r8, sp
	subs	r6, r2, #4		@ stack words
	ble	2f
	sub	sp, sp, r6, lsl #2
	bic	sp, sp, #7
	add	r1, r5, #16
	mov	r2, sp
1:	ldr	r3, [r1], #4
	str	r3, [r2], #4
	subs	r6, r6, #1
	bne	1b
2:	ldm	r5, {r0-r3}
	blx	r4
	mov	sp, r8
	add	sp, sp, #4
	pop	{r4-r11, pc}
	.size guest_call_raw, . - guest_call_raw
