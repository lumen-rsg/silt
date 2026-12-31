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
#define SILT_FILE_IO_FLAG_INLINE (1U << 0)
#define SILT_FILE_IO_INLINE_MAX (NEVA_SERVICE_PAYLOAD_MAX - sizeof(NevaFileIoV1))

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
    SILT_DESCRIPTION_SHM,
    SILT_DESCRIPTION_UNIX_UNBOUND,
    SILT_DESCRIPTION_UNIX_LISTEN,
    SILT_DESCRIPTION_EVENTFD,
    SILT_DESCRIPTION_TIMERFD,
    SILT_DESCRIPTION_EPOLL,
} SiltDescriptionKind;

typedef struct {
    SiltDescriptionKind kind;
    uint32_t handle;
    uint32_t aux_handle;
    uint32_t rights;
    uint32_t references;
    int status_flags;
    uint8_t dir_writable;
    uint8_t flock_mode;
    uint8_t meta_cached;
    uint8_t no_inline;
    uint64_t offset;
    uint64_t aux_value;
    uint64_t cached_size;
    uint64_t cached_change_gen;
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
    uint64_t cookie;
    uint16_t count;
    uint16_t index;
    uint8_t eof;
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
int silt_fd_remote_lock(uint32_t handle, uint32_t op, uint32_t flags,
                        uint64_t start, uint64_t length, uint32_t want_op,
                        uint32_t* holder_pid_out, uint32_t* holder_op_out);
void silt_fd_release_file_lock(SiltOpenDescription* desc);
int silt_fd_fcntl_lock(int descriptor, SiltOpenDescription* desc,
                       int command, void* flock_ptr);

// Stream helpers (fd_stream.c)
int silt_fd_stream_io(uint32_t handle, int status_flags, void* buffer,
                      size_t size, int writing);
int silt_fd_pipe_io(SiltOpenDescription* description, void* buffer, size_t size,
                    int writing);

// Terminal & PTY helpers (fd_tty.c)
int silt_fd_open_terminal(const char* path, int flags, uint64_t identity, int master);
int silt_fd_pty_path_identity(const char* path, uint64_t* identity);
void silt_fd_fill_terminal_stat(const NevaTtyMetadataV1* metadata, struct stat* status);

// Shared memory FD helpers (shm.c)
int silt_shm_ftruncate(SiltOpenDescription* desc, off_t length);
ssize_t silt_shm_io(SiltOpenDescription* desc, void* buffer, size_t size,
                    int writing);

// Named AF_UNIX + SCM_RIGHTS helpers (socket_unix.c)
int silt_unix_socket(int type);
int silt_unix_bind(int sockfd, const void* addr, uint32_t addrlen);
int silt_unix_listen(int sockfd, int backlog);
int silt_unix_accept(int sockfd, void* addr, uint32_t* addrlen, int flags);
int silt_unix_connect(int sockfd, const void* addr, uint32_t addrlen);
void silt_unix_close_listener(SiltOpenDescription* desc);
ssize_t silt_unix_sendmsg(int sockfd, const void* msg_ptr, int flags);
ssize_t silt_unix_recvmsg(int sockfd, void* msg_ptr, int flags);

// Event/timer/epoll helpers (libc/event/)
ssize_t silt_eventfd_read(SiltOpenDescription* desc, void* buf, size_t size);
ssize_t silt_eventfd_write(SiltOpenDescription* desc, const void* buf,
                           size_t size);
int silt_eventfd_poll_ready(SiltOpenDescription* desc, short events,
                            short* revents_out, int* waitable_out);
void silt_timerfd_release(uint32_t handle);
ssize_t silt_timerfd_read(SiltOpenDescription* desc, void* buf, size_t size);
int silt_timerfd_poll_ready(SiltOpenDescription* desc, short events,
                            short* revents_out, int* waitable_out);
uint64_t silt_timerfd_next_deadline_ns(int fd);
void silt_epoll_release(uint32_t handle);
