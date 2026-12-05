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
    ldp     x0, x1, [sp, #0]
    ldr     x2, [sp, #16]
    add     sp, sp, #32
    br      x9
