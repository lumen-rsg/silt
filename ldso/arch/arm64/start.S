.global _dl_start_entry
.extern _dl_start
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
