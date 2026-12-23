/*
 * objc_msgSend and friends (objc_internal.h). The fast path probes the
 * receiver class's method cache and jumps to the IMP with r0-r3, the stack
 * and lr untouched, so the IMP (native Thumb code or an HLE stub into
 * import_entry) runs as if the caller had called it. Like Apple's armv7
 * objc_msgSend, it only uses r9 and r12, both scratch for iOS code.
 *
 * A miss saves r0-r3, r7 and lr and calls objc_msg_lookup (C, 8-byte aligned
 * stack), which sends +initialize when needed, fills the cache and returns
 * the IMP to jump to.
 *
 * Cache layout (method_cache): mask, used, then {sel, imp} entries; the entry
 * after the last one is {1, &e[0]}; a free entry has sel 0.
 */
	.syntax unified
	.arm
	.text

@ probe: r12 = method_cache, \sel = selector register; jumps to the IMP on a
@ hit, falls through on a miss. Uses r9 and r12.
.macro PROBE sel
	ldr	r9, [r12]		@ mask
	and	r9, r9, \sel, lsr #2
	add	r12, r12, #8
	add	r12, r12, r9, lsl #3	@ &e[(sel >> 2) & mask]
1:	ldr	r9, [r12]
	cmp	r9, \sel
	ldreq	r12, [r12, #4]
	bxeq	r12
	cmp	r9, #1
	addhi	r12, r12, #8		@ another selector: next entry
	bhi	1b
	ldreq	r12, [r12, #4]		@ the sentinel: back to e[0]
	beq	1b
.endm

	@ objc_msgSend(self, sel, ...)
	.align 2
	.global objc_msgSend_asm
	.type objc_msgSend_asm, %function
objc_msgSend_asm:
	cmp	r0, #0
	beq	2f
	ldr	r12, [r0]		@ isa
	ldr	r12, [r12, #8]		@ cls_info
	ldr	r12, [r12]		@ method_cache
	PROBE	r1
	push	{r0-r3, r7, lr}		@ miss
	mov	r7, sp
	bic	sp, sp, #7
	ldr	r2, [r0]		@ the receiver's class
	mov	r0, r7
	mov	r1, #0
	bl	objc_msg_lookup
	mov	r12, r0
	mov	sp, r7
	pop	{r0-r3, r7, lr}
	bx	r12
2:	mov	r1, #0			@ nil: r0:r1 = 0
	bx	lr
	.size objc_msgSend_asm, . - objc_msgSend_asm

	@ objc_msgSend_stret(result, self, sel, ...)
	.align 2
	.global objc_msgSend_stret_asm
	.type objc_msgSend_stret_asm, %function
objc_msgSend_stret_asm:
	cmp	r1, #0
	beq	2f
	ldr	r12, [r1]
	ldr	r12, [r12, #8]
	ldr	r12, [r12]
	PROBE	r2
	push	{r0-r3, r7, lr}		@ miss
	mov	r7, sp
	bic	sp, sp, #7
	ldr	r2, [r1]
	mov	r0, r7
	mov	r1, #1
	bl	objc_msg_lookup
	mov	r12, r0
	mov	sp, r7
	pop	{r0-r3, r7, lr}
	bx	r12
2:	push	{r0-r3, r7, lr}		@ nil: zero-fill the result
	mov	r7, sp
	bic	sp, sp, #7
	mov	r1, r2
	bl	objc_stret_nil
	mov	sp, r7
	pop	{r0-r3, r7, lr}
	bx	lr
	.size objc_msgSend_stret_asm, . - objc_msgSend_stret_asm

	@ objc_msgSendSuper2(&{receiver, current class}, sel, ...): the lookup
	@ starts at the current class's superclass; the IMP gets the receiver in r0
	.align 2
	.global objc_msgSendSuper2_asm
	.type objc_msgSendSuper2_asm, %function
objc_msgSendSuper2_asm:
	ldr	r12, [r0]		@ receiver
	cmp	r12, #0
	beq	2f
	ldr	r12, [r0, #4]		@ current class
	ldr	r12, [r12, #4]		@ its superclass
	ldr	r12, [r12, #8]
	ldr	r12, [r12]
	ldr	r9, [r12]
	and	r9, r9, r1, lsr #2
	add	r12, r12, #8
	add	r12, r12, r9, lsl #3
1:	ldr	r9, [r12]
	cmp	r9, r1
	ldreq	r12, [r12, #4]
	ldreq	r0, [r0]		@ hit: r0 = receiver
	bxeq	r12
	cmp	r9, #1
	addhi	r12, r12, #8
	bhi	1b
	ldreq	r12, [r12, #4]
	beq	1b
	push	{r0-r3, r7, lr}		@ miss: objc_msg_lookup sets the saved r0 to the receiver
	mov	r7, sp
	bic	sp, sp, #7
	mov	r0, r7
	mov	r1, #2
	mov	r2, #0
	bl	objc_msg_lookup
	mov	r12, r0
	mov	sp, r7
	pop	{r0-r3, r7, lr}
	bx	r12
2:	mov	r0, #0
	mov	r1, #0
	bx	lr
	.size objc_msgSendSuper2_asm, . - objc_msgSendSuper2_asm

	@ IMPs for selectors nobody implements: C adapters through import_entry
	.align 2
	.global objc_unknown_imp
	.type objc_unknown_imp, %function
objc_unknown_imp:
	ldr	r12, 1f
	b	import_entry
1:	.word	objc_unknown_adapter
	.size objc_unknown_imp, . - objc_unknown_imp

	.align 2
	.global objc_unknown_stret_imp
	.type objc_unknown_stret_imp, %function
objc_unknown_stret_imp:
	ldr	r12, 1f
	b	import_entry
1:	.word	objc_unknown_stret_adapter
	.size objc_unknown_stret_imp, . - objc_unknown_stret_imp
