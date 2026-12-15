#pragma once

#include "libneva.h"
#include "libsilt.h"
#include "filesystem_service.h"
#include "named.h"
#include "session_control.h"

#include <stddef.h>
#include <stdint.h>

#define SHELL_JOB_MAX 8
#define SHELL_ARGUMENT_MAX 8
#define SHELL_ARGUMENT_BYTES_MAX 128

typedef struct {
    uint32_t process;
    uint32_t group;
    uint32_t pid;
    uint8_t stopped;
    char command[32];
} ShellJob;

// jobs.c
int nsh_split_arguments(char* input, char* arguments[], int capacity);
uint32_t nsh_catalog(void);
uint32_t nsh_own_group(void);
int nsh_group_signal(uint32_t group, uint32_t signal_number);
void nsh_consume_continued(const ShellJob* job);
int nsh_job_slot(ShellJob jobs[SHELL_JOB_MAX]);
void nsh_job_close(ShellJob* job);
void nsh_job_print(int slot, const ShellJob* job);
void nsh_jobs_reap(ShellJob jobs[SHELL_JOB_MAX]);
int nsh_wait_foreground(ShellJob* job, uint32_t shell_group,
                        int* exit_status);
int nsh_job_index(const char* text);

// self_tests.c
int nsh_test_tty_authority(uint32_t tty, uint32_t group);
int nsh_test_vmo_contract(void);
int nsh_check_user_catalog(void);
int nsh_check_session_manager(void);
int nsh_test_fork_exec(void);

// exec.c
uint32_t nsh_resolve(uint32_t root, const char* path,
                     uint32_t flags, uint32_t rights);
int nsh_cat(uint32_t root, const char* path);
int nsh_exec(uint32_t root, const char* name,
             const char* arguments, size_t argument_length,
             uint16_t argument_count,
             int background, uint32_t shell_group,
             ShellJob jobs[SHELL_JOB_MAX]);
void nsh_start_session(uint32_t root, uint32_t group,
                       ShellJob jobs[SHELL_JOB_MAX]);
void nsh_launch_sshd(void);
void nsh_launch_waylandd(void);
void nsh_launch_pkgd(void);
void nsh_launch_ly(void);

// dyn_exec.c
uint32_t nsh_open_exec_vmo(uint32_t root, const char* path);
int nsh_exec_vmo_vector(uint32_t root, uint32_t vmo,
                        const char* arguments, size_t argument_length,
                        uint16_t argument_count);
int nsh_exec_vmo_vector_env(uint32_t root, uint32_t vmo,
                            const char* arguments, size_t argument_length,
                            uint16_t argument_count,
                            const char* const* envp, uint16_t env_count);
