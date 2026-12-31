    .text
    .globl silt_arch_cntfrq
    .type silt_arch_cntfrq, @function
silt_arch_cntfrq:
    mrs x0, cntfrq_el0
    ret

    .globl silt_arch_cntpct
    .type silt_arch_cntpct, @function
silt_arch_cntpct:
    isb
    mrs x0, cntpct_el0
    ret
