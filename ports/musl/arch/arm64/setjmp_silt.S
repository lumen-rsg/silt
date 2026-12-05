.global __setjmp
.global _setjmp
.global setjmp
.type __setjmp,@function
.type _setjmp,@function
.type setjmp,@function
__setjmp:
_setjmp:
setjmp:
	// Save AAPCS64 callee-saved registers and stack pointer.
	stp x19, x20, [x0, #0]
	stp x21, x22, [x0, #16]
	stp x23, x24, [x0, #32]
	stp x25, x26, [x0, #48]
	stp x27, x28, [x0, #64]
	stp x29, x30, [x0, #80]
	mov x2, sp
	str x2, [x0, #104]
	stp  d8,  d9, [x0, #112]
	stp d10, d11, [x0, #128]
	stp d12, d13, [x0, #144]
	stp d14, d15, [x0, #160]
	// Store SiltCleanup checkpoint in unused padding slot at offset #96.
	adrp x2, :got:g_silt_cleanup_head
	ldr x2, [x2, :got_lo12:g_silt_cleanup_head]
	ldr x2, [x2]
	str x2, [x0, #96]
	mov x0, #0
	ret

.global _longjmp
.global longjmp
.type _longjmp,@function
.type longjmp,@function
_longjmp:
longjmp:
	// Unwind SiltCleanup guards before discarding stack frames or signal state.
	stp x0, x1, [sp, #-16]!
	ldr x0, [x0, #96]
	bl silt_cleanup_unwind
	ldp x0, x1, [sp], #16

	// Abandon any active kernel signal frame if target sp lies outside it.
	stp x0, x1, [sp, #-16]!
	ldr x0, [x0, #104]
	bl silt_sys_signal_unwind
	ldp x0, x1, [sp], #16

	ldp x19, x20, [x0, #0]
	ldp x21, x22, [x0, #16]
	ldp x23, x24, [x0, #32]
	ldp x25, x26, [x0, #48]
	ldp x27, x28, [x0, #64]
	ldp x29, x30, [x0, #80]
	ldr x2, [x0, #104]
	mov sp, x2
	ldp  d8,  d9, [x0, #112]
	ldp d10, d11, [x0, #128]
	ldp d12, d13, [x0, #144]
	ldp d14, d15, [x0, #160]

	cmp w1, 0
	csinc w0, w1, wzr, ne
	br x30
