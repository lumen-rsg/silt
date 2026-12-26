.global _start
.extern silt_musl_start

.text
.set noreorder
_start:
    addiu   $sp, $sp, -16
    jal     silt_musl_start
    nop
1:
    b       1b
    nop
