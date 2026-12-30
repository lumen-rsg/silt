#include "fd_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

SiltDescriptor g_silt_descriptors[SILT_DESCRIPTOR_MAX];
SiltOpenDescription g_silt_descriptions[SILT_DESCRIPTION_MAX];
int g_silt_fd_initialized;
char g_silt_cwd[NEVA_FS_PATH_MAX + 1U] = "/";

int silt_fd_description_alloc(SiltDescriptionKind kind, uint32_t handle,
                              uint32_t rights, int flags, const char* path) {
    for (int index = 0; index < SILT_DESCRIPTION_MAX; index++) {
        if (g_silt_descriptions[index].kind != SILT_DESCRIPTION_FREE) continue;
        g_silt_descriptions[index] = (SiltOpenDescription){
            .kind = kind,
            .handle = handle,
            .rights = rights,
            .references = 1,
            .status_flags = flags,
        };
        if (path) strcpy(g_silt_descriptions[index].path, path);
        return index;
    }
    errno = ENFILE;
    return -1;
}

int silt_fd_alloc_from(int description, int minimum, int flags) {
    if (minimum < 0) minimum = 0;
    for (int descriptor = minimum; descriptor < SILT_DESCRIPTOR_MAX; descriptor++) {
        if (g_silt_descriptors[descriptor].description != 0) continue;
        g_silt_descriptors[descriptor] = (SiltDescriptor){
            .description = (uint8_t)(description + 1),
            .flags = (uint8_t)flags,
        };
        return descriptor;
    }
    errno = EMFILE;
    return -1;
}

int silt_fd_capacity(int required) {
    for (int descriptor = 0; descriptor < SILT_DESCRIPTOR_MAX; descriptor++) {
        if (!g_silt_descriptors[descriptor].description && --required == 0) return 0;
    }
    errno = EMFILE;
    return -1;
}

void silt_fd_initialize(void) {
    if (g_silt_fd_initialized) return;
    g_silt_fd_initialized = 1;
    uint32_t tty = neva_tty_handle();
    if (!tty) {
        int input = silt_fd_description_alloc(SILT_DESCRIPTION_NULL, 0, 0, O_RDONLY, NULL);
        int output = silt_fd_description_alloc(SILT_DESCRIPTION_NULL, 0, 0, O_WRONLY, NULL);
        int error = silt_fd_description_alloc(SILT_DESCRIPTION_NULL, 0, 0, O_WRONLY, NULL);
        if (input >= 0) (void)silt_fd_alloc_from(input, STDIN_FILENO, 0);
        if (output >= 0) (void)silt_fd_alloc_from(output, STDOUT_FILENO, 0);
        if (error >= 0) (void)silt_fd_alloc_from(error, STDERR_FILENO, 0);
        return;
    }
    int input = silt_fd_description_alloc(
        SILT_DESCRIPTION_TTY, tty, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
        O_RDONLY, NULL);
    int output = silt_fd_description_alloc(
        SILT_DESCRIPTION_TTY, tty, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
        O_WRONLY, NULL);
    int error = silt_fd_description_alloc(
        SILT_DESCRIPTION_TTY, tty, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC,
        O_WRONLY, NULL);
    if (input >= 0) (void)silt_fd_alloc_from(input, STDIN_FILENO, 0);
    if (output >= 0) (void)silt_fd_alloc_from(output, STDOUT_FILENO, 0);
    if (error >= 0) (void)silt_fd_alloc_from(error, STDERR_FILENO, 0);
}

SiltOpenDescription* silt_fd_get(int descriptor) {
    silt_fd_initialize();
    if (descriptor < 0 || descriptor >= SILT_DESCRIPTOR_MAX
        || g_silt_descriptors[descriptor].description == 0) {
        errno = EBADF;
        return NULL;
    }
    return &g_silt_descriptions[g_silt_descriptors[descriptor].description - 1U];
}

void silt_fd_sync_cloexec(int index) {
    SiltOpenDescription* description = &g_silt_descriptions[index];
    if ((description->kind != SILT_DESCRIPTION_FILE
         && description->kind != SILT_DESCRIPTION_DIRECTORY
         && description->kind != SILT_DESCRIPTION_PIPE_READ
         && description->kind != SILT_DESCRIPTION_PIPE_WRITE
         && description->kind != SILT_DESCRIPTION_PTY_SLAVE
         && description->kind != SILT_DESCRIPTION_PTY_MASTER
         && description->kind != SILT_DESCRIPTION_SOCKETPAIR
         && description->kind != SILT_DESCRIPTION_SHM
         && description->kind != SILT_DESCRIPTION_UNIX_LISTEN
         && description->kind != SILT_DESCRIPTION_EVENTFD)
        || (!description->handle && !description->aux_handle)) return;
    int all_cloexec = 1;
    for (int descriptor = 0; descriptor < SILT_DESCRIPTOR_MAX; descriptor++) {
        if (g_silt_descriptors[descriptor].description != (uint8_t)(index + 1)) continue;
        if ((g_silt_descriptors[descriptor].flags & FD_CLOEXEC) == 0) {
            all_cloexec = 0;
            break;
        }
    }
    uint32_t flags = all_cloexec ? HANDLE_FLAG_CLOEXEC : 0;
    if (description->handle) (void)sys_handle_set_flags(description->handle, flags);
    if ((description->kind == SILT_DESCRIPTION_SOCKETPAIR
         || description->kind == SILT_DESCRIPTION_EVENTFD)
        && description->aux_handle) {
        (void)sys_handle_set_flags(description->aux_handle, flags);
    }
}

void silt_fd_release_description(int index) {
    SiltOpenDescription* description = &g_silt_descriptions[index];
    if (description->references > 1U) {
        description->references--;
        return;
    }
    if (description->kind == SILT_DESCRIPTION_FILE && description->flock_mode) {
        silt_fd_release_file_lock(description);
    }
    if (description->kind == SILT_DESCRIPTION_SOCKET && description->handle) {
        silt_socket_close_id((int)(description->handle - 1U));
    } else if (description->kind == SILT_DESCRIPTION_UNIX_LISTEN) {
        silt_unix_close_listener(description);
    } else if (description->kind == SILT_DESCRIPTION_TIMERFD) {
        silt_timerfd_release(description->handle);
    } else if (description->kind == SILT_DESCRIPTION_EPOLL) {
        silt_epoll_release(description->handle);
    } else {
        if ((description->kind == SILT_DESCRIPTION_FILE
             || description->kind == SILT_DESCRIPTION_DIRECTORY
             || description->kind == SILT_DESCRIPTION_PIPE_READ
             || description->kind == SILT_DESCRIPTION_PIPE_WRITE
             || description->kind == SILT_DESCRIPTION_PTY_SLAVE
             || description->kind == SILT_DESCRIPTION_PTY_MASTER
             || description->kind == SILT_DESCRIPTION_SOCKETPAIR
             || description->kind == SILT_DESCRIPTION_SHM
             || description->kind == SILT_DESCRIPTION_EVENTFD)
            && description->handle) {
            (void)sys_handle_close(description->handle);
        }
        if ((description->kind == SILT_DESCRIPTION_SOCKETPAIR
             || description->kind == SILT_DESCRIPTION_EVENTFD)
            && description->aux_handle) {
            (void)sys_handle_close(description->aux_handle);
        }
    }
    memset(description, 0, sizeof(*description));
}

int silt_fd_close(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    int index = (int)(description - g_silt_descriptions);
    g_silt_descriptors[descriptor] = (SiltDescriptor){ 0 };
    silt_fd_release_description(index);
    if (g_silt_descriptions[index].kind != SILT_DESCRIPTION_FREE) {
        silt_fd_sync_cloexec(index);
    }
    return 0;
}

int close(int descriptor) {
    return silt_fd_close(descriptor);
}

int dup(int descriptor) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    int index = (int)(description - g_silt_descriptions);
    int duplicate = silt_fd_alloc_from(index, 0, 0);
    if (duplicate >= 0) {
        description->references++;
        silt_fd_sync_cloexec(index);
    }
    return duplicate;
}

int dup2(int source, int destination) {
    SiltOpenDescription* description = silt_fd_get(source);
    if (!description) return -1;
    if (destination < 0 || destination >= SILT_DESCRIPTOR_MAX) {
        errno = EBADF;
        return -1;
    }
    if (source == destination) return destination;
    if (g_silt_descriptors[destination].description != 0) (void)silt_fd_close(destination);
    int index = (int)(description - g_silt_descriptions);
    g_silt_descriptors[destination] = (SiltDescriptor){
        .description = (uint8_t)(index + 1),
    };
    description->references++;
    silt_fd_sync_cloexec(index);
    return destination;
}

int fcntl(int descriptor, int command, ...) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    va_list arguments;
    va_start(arguments, command);
    int result = -1;
    if (command == F_GETFD) result = g_silt_descriptors[descriptor].flags;
    else if (command == F_SETFD) {
        int flags = va_arg(arguments, int);
        g_silt_descriptors[descriptor].flags = (uint8_t)(flags & FD_CLOEXEC);
        silt_fd_sync_cloexec((int)(description - g_silt_descriptions));
        result = 0;
    } else if (command == F_GETFL) {
        result = description->status_flags;
        if (description->kind == SILT_DESCRIPTION_PTY_MASTER || description->kind == SILT_DESCRIPTION_PTY_SLAVE) {
            int64_t flags = (int64_t)sys_rpc(description->handle, REMOTE_OBJECT_RPC_GET_OPEN_FLAGS, 0, 0);
            if (flags < 0) { result = -1; errno = EIO; }
            else result = (result & ~O_NONBLOCK) | ((flags & NEVA_REMOTE_OPEN_NONBLOCK) ? O_NONBLOCK : 0);
        }
    } else if (command == F_SETFL) {
        int flags = va_arg(arguments, int);
        if (description->kind == SILT_DESCRIPTION_PTY_MASTER || description->kind == SILT_DESCRIPTION_PTY_SLAVE) {
            int64_t status = (int64_t)sys_rpc(description->handle, REMOTE_OBJECT_RPC_SET_OPEN_FLAGS,
                (flags & O_NONBLOCK) ? NEVA_REMOTE_OPEN_NONBLOCK : 0, 0);
            va_end(arguments);
            if (status < 0) { errno = EIO; return -1; }
            return 0;
        }
        if (description->kind == SILT_DESCRIPTION_SOCKET
            || description->kind == SILT_DESCRIPTION_SOCKETPAIR
            || description->kind == SILT_DESCRIPTION_PIPE_READ
            || description->kind == SILT_DESCRIPTION_PIPE_WRITE) {
            description->status_flags = (description->status_flags & ~(O_APPEND | O_NONBLOCK))
                | (flags & (O_APPEND | O_NONBLOCK));
            result = 0;
        } else {
            if (flags & O_NONBLOCK) {
                va_end(arguments);
                errno = ENOTSUP;
                return -1;
            }
            description->status_flags = (description->status_flags & ~O_APPEND)
                | (flags & O_APPEND);
            result = 0;
        }
    } else if (command == F_DUPFD || command == F_DUPFD_CLOEXEC) {
        int minimum = va_arg(arguments, int);
        if (minimum < 0 || minimum >= SILT_DESCRIPTOR_MAX) {
            va_end(arguments);
            errno = EINVAL;
            return -1;
        }
        int index = (int)(description - g_silt_descriptions);
        result = silt_fd_alloc_from(index, minimum,
            command == F_DUPFD_CLOEXEC ? FD_CLOEXEC : 0);
        if (result >= 0) {
            description->references++;
            silt_fd_sync_cloexec(index);
        }
    } else if (command == F_GETLK || command == F_SETLK || command == F_SETLKW) {
        void* fl = va_arg(arguments, void*);
        result = silt_fd_fcntl_lock(descriptor, description, command, fl);
    } else errno = EINVAL;
    va_end(arguments);
    return result;
}

void silt_descriptors_process_exit(void) {
    if (!g_silt_fd_initialized) return;
    for (int descriptor = 0; descriptor < SILT_DESCRIPTOR_MAX; descriptor++) {
        if (g_silt_descriptors[descriptor].description != 0) {
            (void)silt_fd_close(descriptor);
        }
    }
}

static int description_exec_survives(int description) {
    for (int descriptor = 0; descriptor < SILT_DESCRIPTOR_MAX; descriptor++) {
        if (g_silt_descriptors[descriptor].description
                == (uint8_t)(description + 1)
            && (g_silt_descriptors[descriptor].flags & FD_CLOEXEC) == 0) {
            return 1;
        }
    }
    return 0;
}

int silt_descriptors_exec_export(SiltExecInfoV3* info) {
    if (!info) return -1;
    silt_fd_initialize();
    info->creation_mask = silt_creation_mask();
    info->working_directory.length = (uint16_t)strlen(g_silt_cwd);
    if (silt_exec_string_append(info, g_silt_cwd, info->working_directory.length,
            &info->working_directory.offset) < 0) return -1;
    for (int description = 0; description < SILT_DESCRIPTION_MAX;
         description++) {
        SiltOpenDescription* source = &g_silt_descriptions[description];
        if (source->references == 0 || !description_exec_survives(description)) {
            continue;
        }
        if (info->description_count == SILT_EXEC_DESCRIPTION_MAX) return -1;
        SiltExecDescriptionV2* target =
            &info->descriptions[info->description_count++];
        *target = (SiltExecDescriptionV2){
            .identifier = (uint8_t)description,
            .kind = (uint8_t)source->kind,
            .handle = source->handle,
            .aux_handle = source->aux_handle,
            .rights = source->rights,
            .status_flags = source->status_flags,
            .offset = source->offset,
        };
        if (source->path[0]) {
            size_t length = strlen(source->path);
            if (length > UINT16_MAX
                || silt_exec_string_append(
                       info, source->path, length, &target->path_offset) < 0) {
                return -1;
            }
            target->path_length = (uint16_t)length;
        }
    }
    for (int descriptor = 0; descriptor < SILT_DESCRIPTOR_MAX; descriptor++) {
        if (g_silt_descriptors[descriptor].description == 0
            || (g_silt_descriptors[descriptor].flags & FD_CLOEXEC) != 0) {
            continue;
        }
        if (info->descriptor_count == SILT_EXEC_DESCRIPTOR_MAX) return -1;
        info->descriptors[info->descriptor_count++] = (SiltExecDescriptorV2){
            .descriptor = (uint8_t)descriptor,
            .description = (uint8_t)(g_silt_descriptors[descriptor].description - 1U),
            .flags = g_silt_descriptors[descriptor].flags,
        };
    }
    return 0;
}

int silt_descriptors_exec_restore(const SiltExecInfoV3* info) {
    if (!info || info->descriptor_count > SILT_EXEC_DESCRIPTOR_MAX
        || info->description_count > SILT_EXEC_DESCRIPTION_MAX
        || info->string_bytes > SILT_EXEC_STRING_BYTES) {
        return -1;
    }
    uint16_t cwd_offset = info->working_directory.offset;
    uint16_t cwd_length = info->working_directory.length;
    if (!cwd_length || cwd_length > NEVA_FS_PATH_MAX || cwd_offset >= info->string_bytes
        || cwd_length >= info->string_bytes - cwd_offset
        || info->strings[cwd_offset] != '/' || info->strings[cwd_offset + cwd_length]
        || strlen(info->strings + cwd_offset) != cwd_length
        || (info->creation_mask & ~0777U)) return -1;
    char normalized[NEVA_FS_PATH_MAX + 1U];
    if (silt_fd_normalize_path(info->strings + cwd_offset, normalized) < 0
        || strcmp(normalized, info->strings + cwd_offset) != 0) return -1;
    strcpy(g_silt_cwd, normalized);
    (void)umask(info->creation_mask);
    memset(g_silt_descriptors, 0, sizeof(g_silt_descriptors));
    memset(g_silt_descriptions, 0, sizeof(g_silt_descriptions));
    for (uint16_t index = 0; index < info->description_count; index++) {
        const SiltExecDescriptionV2* source = &info->descriptions[index];
        if (source->identifier >= SILT_DESCRIPTION_MAX
            || source->kind == SILT_DESCRIPTION_FREE
            || source->kind > SILT_DESCRIPTION_EPOLL
            || g_silt_descriptions[source->identifier].kind
                != SILT_DESCRIPTION_FREE) {
            return -1;
        }
        SiltOpenDescription* target = &g_silt_descriptions[source->identifier];
        int sf = source->status_flags;
        if ((info->dyn_flags & SILT_EXEC_DYN_FLAG_LINUX_FD_FLAGS) != 0) {
            int translated = sf & O_ACCMODE;
            if ((sf & 02000) != 0) translated |= O_APPEND;
            if ((sf & 04000) != 0) translated |= O_NONBLOCK;
            sf = translated;
        }
        *target = (SiltOpenDescription){
            .kind = (SiltDescriptionKind)source->kind,
            .handle = source->handle,
            .aux_handle = source->aux_handle,
            .rights = source->rights,
            .status_flags = sf,
            .offset = source->offset,
        };
        if (source->path_length) {
            if (source->path_length > NEVA_FS_PATH_MAX
                || source->path_offset > info->string_bytes
                || source->path_length >= info->string_bytes
                        - source->path_offset
                || info->strings[source->path_offset + source->path_length]
                    != '\0') {
                return -1;
            }
            memcpy(target->path, &info->strings[source->path_offset],
                   source->path_length + 1U);
        }
    }
    for (uint16_t index = 0; index < info->descriptor_count; index++) {
        const SiltExecDescriptorV2* source = &info->descriptors[index];
        if (source->descriptor >= SILT_DESCRIPTOR_MAX
            || source->description >= SILT_DESCRIPTION_MAX
            || g_silt_descriptors[source->descriptor].description != 0
            || g_silt_descriptions[source->description].kind
                == SILT_DESCRIPTION_FREE) {
            return -1;
        }
        g_silt_descriptors[source->descriptor] = (SiltDescriptor){
            .description = (uint8_t)(source->description + 1U),
            .flags = source->flags,
        };
        g_silt_descriptions[source->description].references++;
    }
    for (int description = 0; description < SILT_DESCRIPTION_MAX;
         description++) {
        if (g_silt_descriptions[description].kind != SILT_DESCRIPTION_FREE
            && g_silt_descriptions[description].references == 0) {
            return -1;
        }
    }
    g_silt_fd_initialized = 1;
    return 0;
}

int silt_descriptor_alloc_socket_ex(int sock_id, uint32_t sock_flags,
                                    int status_flags, int fd_flags) {
    silt_fd_initialize();
    if (sock_id < 0 || silt_fd_capacity(1) < 0) return -1;
    int description = silt_fd_description_alloc(
        SILT_DESCRIPTION_SOCKET, (uint32_t)sock_id + 1U, sock_flags,
        status_flags, NULL);
    if (description < 0) return -1;
    int descriptor = silt_fd_alloc_from(description, 0, fd_flags);
    if (descriptor < 0) silt_fd_release_description(description);
    return descriptor;
}

int silt_descriptor_alloc_socket(int sock_id, int status_flags, int fd_flags) {
    return silt_descriptor_alloc_socket_ex(sock_id, 0U, status_flags, fd_flags);
}

int silt_descriptor_get_socket_ex(int descriptor, int* sock_id_out,
                                  int* status_flags_out,
                                  uint32_t* sock_flags_out) {
    SiltOpenDescription* description = silt_fd_get(descriptor);
    if (!description) return -1;
    if (description->kind != SILT_DESCRIPTION_SOCKET || description->handle == 0) {
        errno = ENOTSOCK;
        return -1;
    }
    if (sock_id_out) *sock_id_out = (int)(description->handle - 1U);
    if (status_flags_out) *status_flags_out = description->status_flags;
    if (sock_flags_out) *sock_flags_out = description->rights;
    return 0;
}

int silt_descriptor_get_socket(int descriptor, int* sock_id_out,
                               int* status_flags_out) {
    return silt_descriptor_get_socket_ex(
        descriptor, sock_id_out, status_flags_out, NULL);
}

void silt_descriptors_after_fork_parent(void) {
    if (!g_silt_fd_initialized) return;
    for (int i = 0; i < SILT_DESCRIPTION_MAX; i++) {
        if (g_silt_descriptions[i].kind == SILT_DESCRIPTION_SOCKET
            && g_silt_descriptions[i].references > 0
            && g_silt_descriptions[i].handle > 0) {
            silt_socket_addref_id((int)(g_silt_descriptions[i].handle - 1U));
        }
    }
}
