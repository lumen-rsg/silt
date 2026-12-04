#pragma once

#include <errno.h>
#include <sys/types.h>

#define POSIX_SPAWN_USEVFORK 0x0001

typedef struct { short flags; } posix_spawnattr_t;
typedef struct { int unused; } posix_spawn_file_actions_t;

static inline int posix_spawnattr_init(posix_spawnattr_t* attr) {
    if (attr) attr->flags = 0;
    return 0;
}
static inline int posix_spawnattr_destroy(posix_spawnattr_t* attr) {
    (void)attr;
    return 0;
}
static inline int posix_spawnattr_setflags(posix_spawnattr_t* attr, short flags) {
    if (attr) attr->flags = flags;
    return 0;
}
static inline int posix_spawn_file_actions_init(posix_spawn_file_actions_t* fa) {
    (void)fa;
    return 0;
}
static inline int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t* fa) {
    (void)fa;
    return 0;
}
static inline int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t* fa, int fd) {
    (void)fa; (void)fd;
    return 0;
}
static inline int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t* fa, int f1, int f2) {
    (void)fa; (void)f1; (void)f2;
    return 0;
}
static inline int posix_spawnp(pid_t* pid, const char* file,
                               const posix_spawn_file_actions_t* fa,
                               const posix_spawnattr_t* attr,
                               char* const argv[], char* const envp[]) {
    (void)pid; (void)file; (void)fa; (void)attr; (void)argv; (void)envp;
    return ENOSYS;
}
