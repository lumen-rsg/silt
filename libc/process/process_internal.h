#pragma once

#include "libneva.h"
#include "session_control.h"
#include "filesystem_service.h"
#include "../silt_internal.h"
#include "silt_pipeline.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define SILT_CHILD_MAX 16
#define SILT_EXEC_ARGUMENT_MAX 16
#define SILT_EXEC_BYTES_MAX 127U

typedef struct {
    pid_t pid;
    uint32_t process;
    uint8_t suspended;
    uint8_t constructing;
    pid_t pgid;
    uint32_t group;
} SiltChild;

extern SiltChild g_silt_children[SILT_CHILD_MAX];
extern uint32_t g_silt_pipeline_group;
extern pid_t g_silt_pipeline_leader;
extern int g_silt_pipeline_active;
extern int g_silt_pipeline_foreground;
extern int g_silt_job_enabled;
extern int g_silt_job_foreground;

// wait_jobs.c
void silt_children_clear_in_child(void);
int silt_pipeline_attach(uint32_t process, pid_t pid);
int silt_child_insert(pid_t pid, uint32_t process, int suspended);
int silt_child_index(pid_t pid);
void silt_child_remove(int index);
