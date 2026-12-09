#define SILT_FFI_TRAMP_SLOTS 2048

    .text
    .balign 16
    .globl silt_ffi_tramp_table
    .hidden silt_ffi_tramp_table
    .type silt_ffi_tramp_table, %function
silt_ffi_tramp_table:
    .set _silt_idx, 0
    .rept SILT_FFI_TRAMP_SLOTS
    sub sp, sp, #16
    movz x17, #_silt_idx
    b silt_ffi_tramp_dispatch
    nop
    .set _silt_idx, _silt_idx + 1
    .endr
    .size silt_ffi_tramp_table, . - silt_ffi_tramp_table

    .balign 16
    .type silt_ffi_tramp_dispatch, %function
silt_ffi_tramp_dispatch:
    adrp x16, silt_ffi_tramp_params
    add  x16, x16, :lo12:silt_ffi_tramp_params
    lsl  x17, x17, #4
    add  x16, x16, x17
    ldp  x17, x16, [x16]     /* x17 = data (closure), x16 = target (ffi_closure_SYSV[_V]_alt) */
    str  x17, [sp, #8]       /* ffi_closure_SYSV[_V]_alt loads closure from [sp, #8] and restores sp */
    br   x16
    .size silt_ffi_tramp_dispatch, . - silt_ffi_tramp_dispatch

    .section .note.GNU-stack,"",%progbits
