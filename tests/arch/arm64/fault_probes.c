#include "test_arch.h"

void silt_test_trigger_read_fault(void) {
    uintptr_t zero = 0;
    __asm__ volatile("ldr wzr, [%0]" : : "r"(zero) : "memory");
}

void silt_test_trigger_write_fault(void) {
    uintptr_t zero = 0;
    __asm__ volatile("str wzr, [%0]" : : "r"(zero) : "memory");
}

void silt_test_trigger_exec_fault(void) {
    uintptr_t zero = 0;
    __asm__ volatile("blr %0" : : "r"(zero) : "x30", "memory");
}

void silt_test_trigger_ro_write_fault(uintptr_t code_addr) {
    __asm__ volatile("str wzr, [%0]" : : "r"(code_addr) : "memory");
}

void silt_test_trigger_nx_exec_fault(void) {
    uint32_t code[4] = { 0xd65f03c0U, 0, 0, 0 }; // ret, on a writable NX stack
    __asm__ volatile("blr %0" : : "r"(code) : "x30", "memory");
}

void silt_test_trigger_illegal_insn(void) {
    __asm__ volatile(".inst 0x00000000" : : : "memory");
}

void silt_test_trigger_alignment_fault(void) {
    uint64_t storage[2] = { 0, 0 };
    uintptr_t unaligned = (uintptr_t)storage + 1;
    uint64_t value;
    // Exclusive accesses require natural alignment even with SCTLR.A=0.
    __asm__ volatile("ldxr %0, [%1]" : "=&r"(value) : "r"(unaligned) : "memory");
}

void silt_test_trigger_crash(void) {
    __asm__ volatile("br xzr" : : : "memory");
}
