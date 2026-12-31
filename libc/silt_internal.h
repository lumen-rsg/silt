#pragma once

#include <stdint.h>
#include <sys/types.h>

#include "process_image.h"
#include "tty.h"
#include "neva_abi.h"
#include "cleanup.h"

#define SILT_SHEBANG_BYTES 128U

// Time helpers (libc/time.c)
uint64_t silt_monotonic_ns(void);
int silt_sleep_until_ns(uint64_t deadline_ns, uint64_t epoch);

// Caller blocks signals while temporary file/SHM capabilities are acquired.
uint32_t silt_resolve_executable(const char* path, char header[SILT_SHEBANG_BYTES]);
uint32_t silt_group_acquire_guarded(SiltCleanup* cleanup, int process_group);
NevaStatus silt_tty_set_foreground(uint32_t tty, uint32_t group);
NevaStatus silt_controlling_set_foreground(uint32_t group);
int silt_tty_read(uint32_t tty, void* buffer, size_t size, int flags);
int silt_tty_write(uint32_t tty, const void* buffer, size_t size, int flags);
uint32_t silt_pty_open(uint64_t identity, int flags, int master);
int silt_pty_metadata(uint64_t identity, NevaTtyMetadataV1* metadata);
int silt_pty_io(uint32_t master, void* buffer, size_t size, int flags, int writing);
uint32_t silt_descriptor_tty(int descriptor);
uint16_t silt_creation_mask(void);
int silt_tty_is_controlling(uint32_t tty);
void silt_descriptors_process_exit(void);
void silt_stdio_flush_all(void);
int silt_descriptors_exec_export(SiltExecInfoV3* info);
int silt_descriptors_exec_restore(const SiltExecInfoV3* info);
void silt_environment_exec_restore(const SiltExecInfoV3* info);
int silt_descriptor_poll_ready(int descriptor, short events,
                               short* revents_out, int* waitable_out);
uint32_t silt_descriptor_dup_wait_event(int descriptor, short events);
int silt_descriptors_create_socketpair(int flags, int sv[2]);
int silt_descriptor_is_socketpair(int descriptor);
int silt_descriptor_socketpair_shutdown(int descriptor, int how);
#define SILT_SOCK_FLAG_IPV6 1U

int silt_descriptor_alloc_socket(int sock_id, int status_flags, int fd_flags);
int silt_descriptor_alloc_socket_ex(int sock_id, uint32_t sock_flags,
                                    int status_flags, int fd_flags);
int silt_descriptor_get_socket(int descriptor, int* sock_id_out,
                               int* status_flags_out);
int silt_descriptor_get_socket_ex(int descriptor, int* sock_id_out,
                                  int* status_flags_out,
                                  uint32_t* sock_flags_out);
void silt_descriptors_after_fork_parent(void);
void silt_socket_after_fork_child(void);
void silt_socket_addref_id(int sock_id);
void silt_socket_close_id(int sock_id);
int silt_socket_poll_ready(int sock_id, short events, short* revents_out,
                           int* waitable_out);
uint32_t silt_socket_dup_wait_event(void);
ssize_t silt_socket_read_id(int sock_id, int status_flags, void* buf, size_t len);
ssize_t silt_socket_write_id(int sock_id, int status_flags, const void* buf,
                             size_t len);
