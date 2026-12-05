// Keep this handler alone on a complete RX page. Registration must not depend
// on some unrelated function having brought its instruction page into RAM.
    .pushsection .text.cleanup_cold, "ax"
    .balign 4096
    .global cleanup_cold_handler
    .type cleanup_cold_handler, %function
cleanup_cold_handler:
    mov x0, #0
    mov x8, #4
    svc #0
    b .
    .size cleanup_cold_handler, . - cleanup_cold_handler
    .balign 4096
    .popsection
