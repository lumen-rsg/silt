.global _dl_start_entry
.extern _dl_start
.extern ldso_tlsdesc_dynamic_resolve
.hidden __ehdr_start
.hidden _DYNAMIC

.text
_dl_start_entry:
    sub     sp, sp, #32
    stp     x0, x1, [sp, #0]
    str     x2, [sp, #16]

    adrp    x3, __ehdr_start
    add     x3, x3, :lo12:__ehdr_start
    adrp    x4, _DYNAMIC
    add     x4, x4, :lo12:_DYNAMIC
    add     x5, sp, #16
    bl      _dl_start

    mov     x9, x0
    mov     x10, x1
    ldp     x0, x1, [sp, #0]
    ldr     x2, [sp, #16]
    add     sp, sp, #32
    cbz     x10, 1f
    mov     sp, x10
1:
    br      x9

.global __ldso_tlsdesc_static
.hidden __ldso_tlsdesc_static
__ldso_tlsdesc_static:
    ldr     x0, [x0, #8]
    ret

// AArch64 dynamic TLSDESC resolver: preserves x1-x30, nzcv, and q0-q31.
.global __ldso_tlsdesc_dynamic
.hidden __ldso_tlsdesc_dynamic
__ldso_tlsdesc_dynamic:
    sub     sp, sp, #688
    stp     x29, x30, [sp, #0]
    mov     x29, sp
    stp     x1, x2, [sp, #16]
    stp     x3, x4, [sp, #32]
    stp     x5, x6, [sp, #48]
    stp     x7, x8, [sp, #64]
    stp     x9, x10, [sp, #80]
    stp     x11, x12, [sp, #96]
    stp     x13, x14, [sp, #112]
    stp     x15, x16, [sp, #128]
    stp     x17, x18, [sp, #144]
    mrs     x1, nzcv
    str     x1, [sp, #160]
    stp     q0, q1, [sp, #176]
    stp     q2, q3, [sp, #208]
    stp     q4, q5, [sp, #240]
    stp     q6, q7, [sp, #272]
    stp     q8, q9, [sp, #304]
    stp     q10, q11, [sp, #336]
    stp     q12, q13, [sp, #368]
    stp     q14, q15, [sp, #400]
    stp     q16, q17, [sp, #432]
    stp     q18, q19, [sp, #464]
    stp     q20, q21, [sp, #496]
    stp     q22, q23, [sp, #528]
    stp     q24, q25, [sp, #560]
    stp     q26, q27, [sp, #592]
    stp     q28, q29, [sp, #624]
    stp     q30, q31, [sp, #656]

    ldr     x0, [x0, #8]
    bl      ldso_tlsdesc_dynamic_resolve

    ldp     q30, q31, [sp, #656]
    ldp     q28, q29, [sp, #624]
    ldp     q26, q27, [sp, #592]
    ldp     q24, q25, [sp, #560]
    ldp     q22, q23, [sp, #528]
    ldp     q20, q21, [sp, #496]
    ldp     q18, q19, [sp, #464]
    ldp     q16, q17, [sp, #432]
    ldp     q14, q15, [sp, #400]
    ldp     q12, q13, [sp, #368]
    ldp     q10, q11, [sp, #336]
    ldp     q8, q9, [sp, #304]
    ldp     q6, q7, [sp, #272]
    ldp     q4, q5, [sp, #240]
    ldp     q2, q3, [sp, #208]
    ldp     q0, q1, [sp, #176]
    ldr     x1, [sp, #160]
    msr     nzcv, x1
    ldp     x17, x18, [sp, #144]
    ldp     x15, x16, [sp, #128]
    ldp     x13, x14, [sp, #112]
    ldp     x11, x12, [sp, #96]
    ldp     x9, x10, [sp, #80]
    ldp     x7, x8, [sp, #64]
    ldp     x5, x6, [sp, #48]
    ldp     x3, x4, [sp, #32]
    ldp     x1, x2, [sp, #16]
    ldp     x29, x30, [sp, #0]
    add     sp, sp, #688
    ret

.global ldso_arch_set_tp
.hidden ldso_arch_set_tp
ldso_arch_set_tp:
    msr     tpidr_el0, x0
    ret

.global ldso_arch_get_tp
.hidden ldso_arch_get_tp
ldso_arch_get_tp:
    mrs     x0, tpidr_el0
    ret
