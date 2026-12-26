.set noreorder
.extern g_silt_cleanup_head
.extern silt_cleanup_unwind
.extern silt_sys_signal_unwind

.global __setjmp
.global _setjmp
.global setjmp
.type __setjmp,@function
.type _setjmp,@function
.type setjmp,@function
__setjmp:
_setjmp:
setjmp:
    // Save O32 callee-saved registers ($s0-$s7, $gp, $sp, $fp, $ra).
    sw      $16, 0($4)
    sw      $17, 4($4)
    sw      $18, 8($4)
    sw      $19, 12($4)
    sw      $20, 16($4)
    sw      $21, 20($4)
    sw      $22, 24($4)
    sw      $23, 28($4)
    sw      $28, 32($4)
    sw      $29, 36($4)
    sw      $30, 40($4)
    sw      $31, 44($4)
    // Save g_silt_cleanup_head at offset 48 (fits inside jmp_buf[13] = 104B).
    lui     $8, %hi(g_silt_cleanup_head)
    lw      $8, %lo(g_silt_cleanup_head)($8)
    sw      $8, 48($4)
    jr      $31
    move    $2, $0

.global _longjmp
.global longjmp
.type _longjmp,@function
.type longjmp,@function
_longjmp:
longjmp:
    // Unwind SiltCleanup guards before discarding stack frames or signal state.
    // O32 requires a 16-byte caller argument-save area at 0($sp)..15($sp).
    addiu   $sp, $sp, -32
    sw      $4, 16($sp)
    sw      $5, 20($sp)
    lw      $4, 48($4)
    jal     silt_cleanup_unwind
    nop

    // Abandon any active kernel signal frame if target sp lies outside it.
    lw      $4, 16($sp)
    lw      $4, 36($4)
    jal     silt_sys_signal_unwind
    nop

    lw      $4, 16($sp)
    lw      $5, 20($sp)
    addiu   $sp, $sp, 32

    lw      $16, 0($4)
    lw      $17, 4($4)
    lw      $18, 8($4)
    lw      $19, 12($4)
    lw      $20, 16($4)
    lw      $21, 20($4)
    lw      $22, 24($4)
    lw      $23, 28($4)
    lw      $28, 32($4)
    lw      $29, 36($4)
    lw      $30, 40($4)
    lw      $31, 44($4)

    bne     $5, $0, 1f
    move    $2, $5
    li      $2, 1
1:
    jr      $31
    nop

.extern __sigsetjmp_tail
.global sigsetjmp
.global __sigsetjmp
.type sigsetjmp,@function
.type __sigsetjmp,@function
sigsetjmp:
__sigsetjmp:
    beq     $5, $0, 1f
    nop
    sw      $31, 104($4)
    sw      $16, 124($4)
    jal     setjmp
    move    $16, $4
    move    $5, $2
    move    $4, $16
    lw      $31, 104($4)
    lw      $16, 124($4)
    j       __sigsetjmp_tail
    nop
1:
    j       setjmp
    nop
