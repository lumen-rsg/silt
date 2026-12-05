#pragma once

#include <stdint.h>

void silt_test_trigger_read_fault(void);
void silt_test_trigger_write_fault(void);
void silt_test_trigger_exec_fault(void);
void silt_test_trigger_ro_write_fault(uintptr_t code_addr);
void silt_test_trigger_nx_exec_fault(void);
void silt_test_trigger_illegal_insn(void);
void silt_test_trigger_alignment_fault(void);
void silt_test_trigger_crash(void);
void cleanup_cold_handler(int sig);
