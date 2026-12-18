// Silt process entry for MIPS32.

.set noreorder
.global _start
.extern silt_start

.text
_start:
    addiu $sp, $sp, -16
    jal silt_start
    nop
1:
    sll $zero, $zero, 1
    b 1b
    nop
