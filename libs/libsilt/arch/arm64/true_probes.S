// Neva's pager acceptance invokes this fixed position-independent leaf from a
// freshly mapped executable VMO. It is part of the current NevFS ABI fixture.
    .pushsection .text.pager_exec_probe, "ax"
    .balign 16
    .global pager_exec_probe
    .type pager_exec_probe, %function
pager_exec_probe:
    .inst 0xd298dc20
    .inst 0xf2ab47a0
    .inst 0xd65f03c0
    .size pager_exec_probe, . - pager_exec_probe
    .popsection

    .pushsection .text.silt_arch_fp_state_is_zero, "ax"
    .global silt_arch_fp_state_is_zero
    .type silt_arch_fp_state_is_zero, %function
silt_arch_fp_state_is_zero:
    umov x0, v31.d[0]
    umov x1, v31.d[1]
    mrs x2, fpcr
    mrs x3, fpsr
    orr x0, x0, x1
    orr x2, x2, x3
    orr x0, x0, x2
    cmp x0, #0
    cset w0, eq
    ret
    .size silt_arch_fp_state_is_zero, . - silt_arch_fp_state_is_zero
    .popsection
