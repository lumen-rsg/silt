.global _start
.extern silt_musl_start

.text
_start:
    bl      silt_musl_start
1:
    wfe
    b       1b
