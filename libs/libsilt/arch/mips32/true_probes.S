    .set noreorder
    .pushsection .text.pager_exec_probe, "ax"
    .balign 16
    .global pager_exec_probe
    .type pager_exec_probe, @function
pager_exec_probe:
    lui $v0, 0x5a3d
    ori $v0, $v0, 0xc6e1
    jr $ra
    nop
    .size pager_exec_probe, . - pager_exec_probe
    .popsection

    .pushsection .text.silt_arch_fp_state_is_zero, "ax"
    .global silt_arch_fp_state_is_zero
    .type silt_arch_fp_state_is_zero, @function
silt_arch_fp_state_is_zero:
    jr $ra
    li $v0, 1
    .size silt_arch_fp_state_is_zero, . - silt_arch_fp_state_is_zero
    .popsection
