#pragma once

#include "../silt_internal.h"
#include "byte_stream.h"
#include "filesystem_service.h"
#include "libneva.h"

#include <dirent.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#define SILT_DESCRIPTOR_MAX 32
#define SILT_DESCRIPTION_MAX 32
#define SILT_IO_BYTES 4096U

typedef enum {
    SILT_DESCRIPTION_FREE = 0,
    SILT_DESCRIPTION_TTY,
    SILT_DESCRIPTION_NULL,
    SILT_DESCRIPTION_FILE,
    SILT_DESCRIPTION_DIRECTORY,
    SILT_DESCRIPTION_PIPE_READ,
    SILT_DESCRIPTION_PIPE_WRITE,
    SILT_DESCRIPTION_PTY_SLAVE,
    SILT_DESCRIPTION_PTY_MASTER,
    SILT_DESCRIPTION_URANDOM,
    SILT_DESCRIPTION_ZERO,
    SILT_DESCRIPTION_SOCKET,
    SILT_DESCRIPTION_SOCKETPAIR,
} SiltDescriptionKind;

typedef struct {
    SiltDescriptionKind kind;
    uint32_t handle;
    uint32_t aux_handle;
    uint32_t rights;
    uint32_t references;
    int status_flags;
    uint8_t dir_writable;
    uint64_t offset;
    char path[NEVA_FS_PATH_MAX + 1U];
} SiltOpenDescription;

typedef struct {
    uint8_t description;
    uint8_t flags;
} SiltDescriptor;

struct SiltDirectory {
    int fd;
    uint32_t handle;
    uint32_t shm;
    uint8_t* mapping;
    uint16_t count;
    uint16_t index;
    struct dirent current;
};

extern SiltDescriptor g_silt_descriptors[SILT_DESCRIPTOR_MAX];
extern SiltOpenDescription g_silt_descriptions[SILT_DESCRIPTION_MAX];
extern int g_silt_fd_initialized;
extern char g_silt_cwd[NEVA_FS_PATH_MAX + 1U];

// Table lifecycle & descriptor allocation (fd_table.c)
void silt_fd_initialize(void);
int silt_fd_description_alloc(SiltDescriptionKind kind, uint32_t handle,
                              uint32_t rights, int flags, const char* path);
int silt_fd_alloc_from(int description, int minimum, int flags);
int silt_fd_capacity(int required);
SiltOpenDescription* silt_fd_get(int descriptor);
void silt_fd_sync_cloexec(int index);
void silt_fd_release_description(int index);
int silt_fd_close(int descriptor);

// Path & status helpers (fd_path.c)
int silt_fd_status_errno(NevaStatus status);
uint32_t silt_fd_root_handle(void);
int silt_fd_normalize_path(const char* path, char output[NEVA_FS_PATH_MAX + 1U]);
NevaServiceResult silt_fd_resolve_path(const char* path, uint32_t flags,
                                       uint32_t rights);
int silt_fd_resolve_at_path(int directory, const char* path,
                            char normalized[NEVA_FS_PATH_MAX + 1U]);
int silt_fd_split_parent_leaf(const char* normalized,
                              char parent[NEVA_FS_PATH_MAX + 1U],
                              char leaf[NEVA_FS_COMPONENT_MAX + 1U]);

// File I/O & open helpers (fd_io.c)
int silt_fd_query_file(uint32_t handle, NevaRemoteFileInfoV1* info);
int silt_fd_resize_file(uint32_t handle, uint64_t size);
int silt_fd_open_normalized(const char* path, int flags, mode_t mode);

// Metadata & directory mutation helpers (fd_meta.c)
NevaServiceResult silt_fd_mutate_path(const char* path, uint32_t rights,
                                      mode_t mode, uint32_t kind, uint32_t method);
void silt_fd_fill_file_stat(const NevaRemoteFileInfoV1* info, struct stat* status);

// Stream helpers (fd_stream.c)
int silt_fd_stream_io(uint32_t handle, int status_flags, void* buffer,
                      size_t size, int writing);
int silt_fd_pipe_io(SiltOpenDescription* description, void* buffer, size_t size,
                    int writing);

// Terminal & PTY helpers (fd_tty.c)
int silt_fd_open_terminal(const char* path, int flags, uint64_t identity, int master);
int silt_fd_pty_path_identity(const char* path, uint64_t* identity);
void silt_fd_fill_terminal_stat(const NevaTtyMetadataV1* metadata, struct stat* status);
