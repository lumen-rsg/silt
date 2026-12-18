    .set noreorder
    .text
    .globl setjmp
    .type setjmp, @function
setjmp:
    sw $16, 0($a0)
    sw $17, 4($a0)
    sw $18, 8($a0)
    sw $19, 12($a0)
    sw $20, 16($a0)
    sw $21, 20($a0)
    sw $22, 24($a0)
    sw $23, 28($a0)
    sw $28, 32($a0)
    sw $29, 36($a0)
    sw $30, 40($a0)
    sw $31, 44($a0)
    la $t0, g_silt_cleanup_head
    lw $t0, 0($t0)
    sw $t0, 48($a0)
    jr $ra
    move $v0, $zero

    .globl longjmp
    .type longjmp, @function
longjmp:
    /* Unwind ownership before discarding stack frames or signal mask. */
    addiu $sp, $sp, -80
    sw $a0, 64($sp)
    sw $a1, 68($sp)

    lw $a0, 48($a0)
    jal silt_cleanup_unwind
    nop

    /* Invoke SYS_SIGNAL_UNWIND (71) with target_sp. */
    lw $t0, 64($sp)
    lw $t1, 36($t0)
    sw $t1, 0($sp)
    sw $zero, 4($sp)
    li $v0, 71
    move $a0, $sp
    li $a1, 1
    syscall

    lw $t9, 64($sp)
    lw $a1, 68($sp)

    lw $16, 0($t9)
    lw $17, 4($t9)
    lw $18, 8($t9)
    lw $19, 12($t9)
    lw $20, 16($t9)
    lw $21, 20($t9)
    lw $22, 24($t9)
    lw $23, 28($t9)
    lw $28, 32($t9)
    lw $29, 36($t9)
    lw $30, 40($t9)
    lw $31, 44($t9)

    bnez $a1, 1f
    move $v0, $a1
    li $v0, 1
1:
    jr $ra
    nop
