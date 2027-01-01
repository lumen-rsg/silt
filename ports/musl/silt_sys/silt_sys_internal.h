#pragma once

#include "byte_stream.h"
#include "cleanup.h"
#include "filesystem_service.h"
#include "libneva.h"
#include "process_image.h"
#include "tty.h"

// Frozen Neva Perf Wave 2 syscall ABI (#222): compatible before and after
// neva-microkernel/ports/neva_abi.h + apps/libneva/{vm_ops,sync}.h merge.
#ifndef SYS_MADVISE
#define SYS_MADVISE 81
#ifndef VM_MADV_NORMAL
#define VM_MADV_NORMAL   0U
#define VM_MADV_DONTNEED 4U
#endif
static inline NevaStatus sys_madvise(void* address, size_t length,
                                     uint32_t advice) {
    return (NevaStatus)(int64_t)neva_arch_syscall3(
        SYS_MADVISE, (uint64_t)(uintptr_t)address, length, advice);
}
#endif

#ifndef SYS_EVENT_WAIT_ANY_EX
#define SYS_EVENT_WAIT_ANY_EX 82
#ifndef NEVA_EVENT_INDEX_NONE
#define NEVA_EVENT_INDEX_NONE UINT32_MAX
#endif
static inline NevaStatus sys_event_wait_any_ex(
        const uint32_t* handles, uint32_t count, uint64_t deadline_ns,
        uint32_t flags, uint64_t signal_epoch,
        uint32_t* ready_index_out, uint64_t* ready_mask_out) {
    NevaArchSyscallRet5 ret;
    neva_arch_syscall_ret5(
        SYS_EVENT_WAIT_ANY_EX, (uint64_t)(uintptr_t)handles, (uint64_t)count,
        deadline_ns, (uint64_t)flags, signal_epoch, &ret);
    if (ready_index_out) *ready_index_out = (uint32_t)ret.r1;
    if (ready_mask_out) *ready_mask_out = ret.r2;
    return (NevaStatus)(int64_t)ret.r0;
}
#endif

#ifndef SYS_WAITSET_CREATE
#define SYS_WAITSET_CREATE 83
#define SYS_WAITSET_CTL    84
#define SYS_WAITSET_WAIT   85
#ifndef NEVA_WAITSET_MAX_ENTRIES
#define NEVA_WAITSET_MAX_ENTRIES 128U
#define NEVA_WAITSET_CTL_ADD     1U
#define NEVA_WAITSET_CTL_MOD     2U
#define NEVA_WAITSET_CTL_DEL     3U
#endif
typedef struct {
    uint64_t key;
    uint32_t flags;
    int32_t  status;
} NevaWaitSetReadyItem;
static inline int64_t sys_waitset_create(uint32_t capacity, uint32_t flags) {
    return (int64_t)neva_arch_syscall2(SYS_WAITSET_CREATE, capacity, flags);
}
static inline NevaStatus sys_waitset_ctl(uint32_t waitset, uint32_t op,
                                         uint32_t event_handle, uint64_t key,
                                         uint32_t flags) {
    return (NevaStatus)(int64_t)neva_arch_syscall5(
        SYS_WAITSET_CTL, waitset, op, event_handle, key, flags);
}
static inline int64_t sys_waitset_wait(uint32_t waitset,
                                       NevaWaitSetReadyItem* out_items,
                                       uint32_t max_items,
                                       uint64_t deadline_ns, uint32_t flags,
                                       uint64_t signal_epoch) {
    return (int64_t)neva_arch_syscall6(
        SYS_WAITSET_WAIT, waitset, (uint64_t)(uintptr_t)out_items,
        max_items, deadline_ns, flags, signal_epoch);
}
#endif

#ifndef SYS_TGKILL
#define SYS_TGKILL          86
#define SYS_SIGNAL_PENDING  87
#define SYS_SIGNAL_ALTSTACK 88

#ifndef NEVA_SIGALTSTACK_MAGIC
#define NEVA_SIGALTSTACK_MAGIC   0x3153414EU // "NAS1"
#define NEVA_SIGALTSTACK_VERSION 1U
#define NEVA_SS_ONSTACK          (1U << 0)
#define NEVA_SS_DISABLE          (1U << 1)
#define NEVA_MINSIGSTKSZ         4096U
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t sp;
    uint64_t size_bytes;
    uint32_t flags;
    uint32_t reserved;
} NevaSignalAltStackV1;
#endif

static inline NevaStatus neva_tgkill(uint32_t tgid, uint32_t tid, int sig) {
    return (NevaStatus)(int64_t)neva_arch_syscall3(
        SYS_TGKILL, (uint64_t)tgid, (uint64_t)tid, (uint64_t)(int64_t)sig);
}

static inline uint64_t neva_signal_pending(void) {
    return neva_arch_syscall1(SYS_SIGNAL_PENDING, 0ULL);
}

static inline NevaStatus neva_signal_altstack(const NevaSignalAltStackV1* next,
                                              NevaSignalAltStackV1* prev) {
    return (NevaStatus)(int64_t)neva_arch_syscall2(
        SYS_SIGNAL_ALTSTACK, (uint64_t)(uintptr_t)next,
        (uint64_t)(uintptr_t)prev);
}

static inline uint64_t neva_signal_action(int sig, uint64_t handler,
                                          uint64_t mask, int update,
                                          uint64_t* old_mask) {
    NevaArchSyscallRet2 ret = neva_arch_syscall_ret2_4(
        SYS_SIGNAL_ACTION, (uint64_t)(int64_t)sig, handler, mask,
        (uint64_t)(int64_t)update);
    if (old_mask) *old_mask = ret.r1;
    return ret.r0;
}

static inline uint64_t silt_neva_signal_mask(uint32_t op, uint64_t mask) {
    return neva_arch_syscall2(SYS_SIGNAL_MASK, op, mask);
}

static inline NevaStatus silt_neva_signal_suspend(uint64_t mask) {
    return (NevaStatus)(int64_t)neva_arch_syscall1(SYS_SIGNAL_SUSPEND, mask);
}
#else
static inline uint64_t silt_neva_signal_mask(uint32_t op, uint64_t mask) {
    return sys_signal_mask(op, mask);
}

static inline NevaStatus silt_neva_signal_suspend(uint64_t mask) {
    return sys_signal_suspend(mask);
}
#endif

#ifndef NEVA_FILE_FLAG_SYMLINK
#define NEVA_FILE_FLAG_SYMLINK (1U << 2)
#endif

#define SILT_VM_MAP_FIXED              (1U << 6)
#define SILT_DIRECTORY_RPC_SYMLINK     9U
#define SILT_DIRECTORY_RPC_SYNC        10U
#define SILT_REMOTE_FILE_RPC_READLINK  10U
#define SILT_PTY_SLAVE_RPC_SET_WINDOW  18U

// Capture Neva's native signal numbers before undefining so musl's <signal.h>
// defines Linux architecture signal numbers without macro redefinition warnings.
enum {
    NEVA_NATIVE_SIGBUS = SIGBUS,
    NEVA_NATIVE_SIGUSR1 = SIGUSR1,
    NEVA_NATIVE_SIGUSR2 = SIGUSR2,
    NEVA_NATIVE_SIGCHLD = SIGCHLD,
    NEVA_NATIVE_SIGCONT = SIGCONT,
    NEVA_NATIVE_SIGSTOP = SIGSTOP,
    NEVA_NATIVE_SIGTSTP = SIGTSTP,
    NEVA_NATIVE_SIGTTIN = SIGTTIN,
    NEVA_NATIVE_SIGTTOU = SIGTTOU,
    NEVA_NATIVE_SIGXCPU = 24,
    NEVA_NATIVE_SIGXFSZ = 25,
    NEVA_NATIVE_SIGVTALRM = 26,
    NEVA_NATIVE_SIGPROF = 27,
    NEVA_NATIVE_SIGWINCH = 28,
    NEVA_NATIVE_SIGIO = 29,
    NEVA_NATIVE_SIGPWR = 30,
    NEVA_NATIVE_SIGSYS = 31,
};

#undef SIGHUP
#undef SIGINT
#undef SIGQUIT
#undef SIGILL
#undef SIGTRAP
#undef SIGABRT
#undef SIGBUS
#undef SIGFPE
#undef SIGKILL
#undef SIGSEGV
#undef SIGPIPE
#undef SIGALRM
#undef SIGTERM
#undef SIGUSR1
#undef SIGUSR2
#undef SIGCHLD
#undef SIGCONT
#undef SIGSTOP
#undef SIGTSTP
#undef SIGTTIN
#undef SIGTTOU
#undef SIGXCPU
#undef SIGXFSZ
#undef SIGVTALRM
#undef SIGPROF
#undef SIGWINCH
#undef SIGIO
#undef SIGPWR
#undef SIGSYS
#undef SIGRTMIN
#undef SIGRTMAX
#undef NSIG
#undef SIG_DFL
#undef SIG_IGN
#undef SIG_ERR

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <termios.h>
#include <time.h>

#define SILT_SYS_FD_MAX   512
#define SILT_SYS_DESC_MAX 512
#define SILT_SYS_IO_BYTES 4096U
#define SILT_SYS_SHM_MAX  128U

#define SILT_FILE_IO_FLAG_INLINE (1U << 0)
#define SILT_FILE_IO_INLINE_MAX  (NEVA_SERVICE_PAYLOAD_MAX - sizeof(NevaFileIoV1))

#pragma GCC visibility push(hidden)

NevaServiceResult silt_sys_service_call_retry(
    uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
    uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline,
    NevaServiceResult first);

static inline NevaServiceResult silt_sys_service_call(
        uint32_t remote, uint32_t method, uint64_t arg0, uint64_t arg1,
        uint32_t transfer_handle, uint32_t payload_length, uint64_t deadline) {
    NevaServiceResult res = sys_service_call(
        remote, method, arg0, arg1, transfer_handle, payload_length, deadline);
    if (__builtin_expect(res.status != NEVA_STATUS_LIMIT_REACHED, 1)) {
        return res;
    }
    return silt_sys_service_call_retry(
        remote, method, arg0, arg1, transfer_handle, payload_length,
        deadline, res);
}

typedef enum {
    SILT_SYS_FREE = 0,
    SILT_SYS_TTY,
    SILT_SYS_NULL,
    SILT_SYS_FILE,
    SILT_SYS_DIRECTORY,
    SILT_SYS_PIPE_READ,
    SILT_SYS_PIPE_WRITE,
    SILT_SYS_PTY_SLAVE,
    SILT_SYS_PTY_MASTER,
    SILT_SYS_URANDOM,
    SILT_SYS_ZERO,
    SILT_SYS_SOCKET,
    SILT_SYS_SOCKETPAIR,
    SILT_SYS_SHM,
    SILT_SYS_UNIX_UNBOUND,
    SILT_SYS_UNIX_LISTEN,
    SILT_SYS_EVENTFD,
    SILT_SYS_TIMERFD,
    SILT_SYS_EPOLL,
    SILT_SYS_SIGNALFD,
    SILT_SYS_PROC_STATM,
    SILT_SYS_PROC_FILE,
    SILT_SYS_PROC_DIR,
    SILT_SYS_ROOT_DIR,
    SILT_SYS_DRM,
    SILT_SYS_DRM_DIR,
    SILT_SYS_DRM_PRIME,
    SILT_SYS_SYSFS_DIR,
    SILT_SYS_SYSFS_FILE,
    SILT_SYS_SND_DSP,
    SILT_SYS_SND_MIXER,
    SILT_SYS_SND_STAT,
    SILT_SYS_UNIX_DGRAM,
    SILT_SYS_NETLINK,
} SiltSysKind;

#define SILT_SOCK_OPT_REUSEADDR (1U << 0)
#define SILT_SOCK_OPT_NODELAY   (1U << 1)
#define SILT_SOCK_OPT_REUSEPORT (1U << 2)
#define SILT_SOCK_OPT_ABSTRACT  (1U << 3)

typedef struct {
    SiltSysKind kind;
    uint32_t handle;
    uint32_t aux_handle;
    uint32_t rights;
    uint32_t references;
    uint32_t io_refs;
    int status_flags;
    uint8_t closing;
    uint8_t dir_writable;
    uint8_t dir_eof;
    uint8_t meta_cached;
    uint8_t lock_id_valid;
    uint8_t handle_cloexec;
    uint8_t no_inline;
    uint8_t sock_type;
    uint8_t sock_opts;
    uint16_t path_len;
    int32_t last_sock_err;
    uint32_t wait_event;
    uint32_t aux_wait_event;
    uint64_t dir_cookie;
    uint64_t offset;
    uint64_t aux_value;
    uint64_t cached_size;
    uint64_t cached_change_gen;
    uint64_t lock_vol_id;
    uint64_t lock_obj_id;
    uint64_t rcv_timeo_us;
    uint64_t snd_timeo_us;
    uint16_t shm_seals;
    char* proc_buf;
    size_t proc_len;
    size_t proc_cap;
    char path[NEVA_FS_PATH_MAX + 1U];
} SiltSysDesc;

typedef struct {
    uint16_t desc_idx; // 1-based index into g_silt_sys_descs, 0 = closed
    uint8_t fd_flags;  // FD_CLOEXEC
} SiltSysFd;

extern SiltSysFd g_silt_sys_fds[SILT_SYS_FD_MAX];
extern SiltSysDesc g_silt_sys_descs[SILT_SYS_DESC_MAX];
extern int g_silt_sys_fd_ready;
extern char g_silt_sys_cwd[NEVA_FS_PATH_MAX + 1U];
extern char g_silt_sys_exe[NEVA_FS_PATH_MAX + 1U];
extern mode_t g_silt_sys_umask;
extern volatile uint32_t g_silt_open_tcp_sockets;

// Startup & exec handoff
void silt_sys_startup_init(uintptr_t exec_info_addr,
                           char*** envp_out, size_t* envc_out);
void silt_sys_init_self_exe(const char* argv0);
const char* silt_sys_get_self_exe(void);
int silt_sys_is_multithreaded(void);
int silt_sys_file_read_head(uint32_t handle, uint64_t change_gen,
                            void* out, uint32_t len);
int silt_sys_fd_export(SiltExecInfoV3* info);
void silt_sys_fd_exit(void);
void silt_sys_fd_after_fork_parent(void);
void silt_sys_fd_after_fork_child(void);

// FD table helpers (sys_fd.c)
void silt_sys_fd_init(void);
int silt_sys_desc_alloc(SiltSysKind kind, uint32_t handle, uint32_t rights,
                        int status_flags, const char* path);
int silt_sys_fd_alloc_from(int desc_idx, int min_fd, int fd_flags);
int silt_sys_fd_capacity(int required);
SiltSysDesc* silt_sys_fd_get(int fd, int* err_out);
SiltSysDesc* silt_sys_fd_acquire(int fd, int* desc_idx_out, int* err_out);
void silt_sys_fd_release(int desc_idx);
int silt_sys_fd_desc_index(int fd);
void silt_sys_desc_release(int desc_idx);
void silt_sys_fd_sync_cloexec(int desc_idx);
int silt_sys_status_errno(NevaStatus status);

long silt_sys_close(int fd);
long silt_sys_dup(int oldfd);
long silt_sys_dup3(int oldfd, int newfd, int flags);
long silt_sys_fcntl(int fd, int cmd, long arg);
long silt_sys_fd_flock(int fd, int op);
long silt_sys_pipe2(int pipefd[2], int flags);
long silt_sys_lseek(int fd, off_t offset, int whence);
long silt_sys_read(int fd, void* buf, size_t count);
long silt_sys_write(int fd, const void* buf, size_t count);
long silt_sys_readv(int fd, const struct iovec* iov, int iovcnt);
long silt_sys_writev(int fd, const struct iovec* iov, int iovcnt);
long silt_sys_pread64(int fd, void* buf, size_t count, off_t offset);
long silt_sys_pwrite64(int fd, const void* buf, size_t count, off_t offset);
long silt_sys_ioctl(int fd, unsigned long req, long arg);
long silt_sys_getdents64(int fd, void* dirp, unsigned int count);
long silt_sys_stream_io(uint32_t handle, int status_flags, void* buf,
                        size_t count, int writing);
long silt_sys_stream_io_timeout(uint32_t handle, int status_flags, void* buf,
                                size_t count, int writing, uint64_t timeout_ns);

// Filesystem helpers (sys_fs.c)
uint32_t silt_sys_fs_root(void);
int silt_sys_normalize_path(const char* path, char out[NEVA_FS_PATH_MAX + 1U]);
int silt_sys_resolve_at_path(int dirfd, const char* path,
                             char out[NEVA_FS_PATH_MAX + 1U]);
NevaServiceResult silt_sys_resolve_path(const char* path, uint32_t flags,
                                        uint32_t rights);
long silt_sys_root_getdents(SiltSysDesc* d, void* dirp, unsigned int count);
int silt_sys_query_file(uint32_t handle, NevaRemoteFileInfoV1* info);
long silt_sys_openat(int dirfd, const char* path, int flags, mode_t mode);
long silt_sys_fstat(int fd, struct stat* st);
long silt_sys_newfstatat(int dirfd, const char* path, struct stat* st, int flags);
long silt_sys_faccessat(int dirfd, const char* path, int mode, int flags);
long silt_sys_mkdirat(int dirfd, const char* path, mode_t mode);
long silt_sys_unlinkat(int dirfd, const char* path, int flags);
long silt_sys_renameat2(int olddirfd, const char* oldpath,
                        int newdirfd, const char* newpath, unsigned int flags);
long silt_sys_linkat(int olddirfd, const char* oldpath,
                     int newdirfd, const char* newpath, int flags);
long silt_sys_symlinkat(const char* target, int newdirfd, const char* linkpath);
long silt_sys_readlinkat(int dirfd, const char* path, char* buf, size_t bufsiz);
long silt_sys_fchmod(int fd, mode_t mode);
long silt_sys_fchmodat(int dirfd, const char* path, mode_t mode, int flags);
long silt_sys_fchown(int fd, uid_t owner, gid_t group);
long silt_sys_fchownat(int dirfd, const char* path, uid_t owner, gid_t group,
                       int flags);
long silt_sys_ftruncate(int fd, off_t length);
long silt_sys_truncate(const char* path, off_t length);
long silt_sys_fallocate(int fd, int mode, off_t offset, off_t len);
long silt_sys_fsync(int fd);
long silt_sys_sync(void);
long silt_sys_sendfile(int out_fd, int in_fd, off_t* offset, size_t count);
long silt_sys_copy_file_range(int fd_in, off_t* off_in, int fd_out,
                              off_t* off_out, size_t len, unsigned int flags);
long silt_sys_fstatfs(int fd, struct statfs* buf);
long silt_sys_statfs(const char* path, struct statfs* buf);
long silt_sys_getcwd(char* buf, size_t size);
long silt_sys_chdir(const char* path);
long silt_sys_fchdir(int fd);
long silt_sys_umask(mode_t mask);
long silt_sys_utimensat(int dirfd, const char* path,
                        const struct timespec times[2], int flags);
long silt_sys_flock(int fd, int op);
long silt_sys_mknodat(int dirfd, const char* path, mode_t mode, dev_t dev);

// SHM helpers (sys_mem.c)
int silt_sys_shm_open_path(const char* path, int flags);
int silt_sys_shm_unlink_path(const char* path);
long silt_sys_shm_ftruncate(SiltSysDesc* desc, off_t length);
long silt_sys_shm_io(SiltSysDesc* desc, void* buf, size_t len, int writing,
                     off_t* offset_override);
void silt_sys_file_shared_invalidate(uint64_t volume_id, uint64_t object_id);

// Memory syscalls (sys_mem.c)
long silt_sys_mmap(void* addr, size_t len, int prot, int flags, int fd,
                   off_t offset);
long silt_sys_munmap(void* addr, size_t len);
long silt_sys_mprotect(void* addr, size_t len, int prot);
long silt_sys_mremap(void* old_addr, size_t old_size, size_t new_size,
                     int flags, void* new_addr);
long silt_sys_msync(void* addr, size_t len, int flags);
long silt_sys_mem_estimated_pages(void);
long silt_sys_madvise(void* addr, size_t len, int advice);
long silt_sys_brk(uintptr_t addr);
long silt_sys_memfd_create(const char* name, unsigned int flags);

// TTY helpers (sys_tty.c)
int silt_sys_open_terminal(const char* path, int flags, uint64_t identity,
                           int master);
int silt_sys_pty_path_identity(const char* path, uint64_t* identity);
void silt_sys_pty_record_identity(uint64_t identity);
int silt_sys_pty_stat_path(const char* path, struct stat* st);
void silt_sys_fill_terminal_stat(const NevaTtyMetadataV1* meta,
                                 struct stat* st);
int silt_sys_tty_is_controlling(uint32_t tty);
NevaStatus silt_sys_tty_set_foreground(uint32_t tty, uint32_t group);
NevaStatus silt_sys_controlling_set_foreground(uint32_t group);
long silt_sys_tty_read(uint32_t tty, void* buf, size_t len, int status_flags);
long silt_sys_tty_write(uint32_t tty, const void* buf, size_t len,
                        int status_flags);
long silt_sys_pty_io(uint32_t master, void* buf, size_t len, int status_flags,
                     int writing);
long silt_sys_tty_ioctl(int fd, SiltSysDesc* desc, unsigned long req, long arg);

// Network & AF_UNIX helpers (sys_net.c)
long silt_sys_socket(int domain, int type, int protocol);
long silt_sys_socketpair(int domain, int type, int protocol, int sv[2]);
long silt_sys_bind(int fd, const struct sockaddr* addr, socklen_t addrlen);
long silt_sys_listen(int fd, int backlog);
long silt_sys_accept4(int fd, struct sockaddr* addr, socklen_t* addrlen,
                      int flags);
long silt_sys_connect(int fd, const struct sockaddr* addr, socklen_t addrlen);
long silt_sys_getsockname(int fd, struct sockaddr* addr, socklen_t* addrlen);
long silt_sys_getpeername(int fd, struct sockaddr* addr, socklen_t* addrlen);
long silt_sys_setsockopt(int fd, int level, int optname, const void* optval,
                         socklen_t optlen);
long silt_sys_getsockopt(int fd, int level, int optname, void* optval,
                         socklen_t* optlen);
long silt_sys_sendto(int fd, const void* buf, size_t len, int flags,
                     const struct sockaddr* addr, socklen_t addrlen);
long silt_sys_recvfrom(int fd, void* buf, size_t len, int flags,
                       struct sockaddr* addr, socklen_t* addrlen);
long silt_sys_sendmsg(int fd, const struct msghdr* msg, int flags);
long silt_sys_recvmsg(int fd, struct msghdr* msg, int flags);
long silt_sys_shutdown(int fd, int how);
void silt_sys_socket_addref(int sock_id);
void silt_sys_socket_close_id(int sock_id);
long silt_sys_socket_read_id(int sock_id, int status_flags, void* buf, size_t len);
long silt_sys_socket_read_id_timeout(int sock_id, int status_flags, void* buf,
                                     size_t len, uint64_t timeout_ns);
long silt_sys_socket_write_id(int sock_id, int status_flags, const void* buf,
                              size_t len);
long silt_sys_socket_write_id_timeout(int sock_id, int status_flags,
                                      const void* buf, size_t len,
                                      uint64_t timeout_ns);
void silt_sys_unix_close_listener(SiltSysDesc* desc);
void silt_sys_unix_close_dgram(SiltSysDesc* desc);
void silt_sys_netlink_close(SiltSysDesc* desc);
long silt_sys_unix_dgram_io(SiltSysDesc* desc, void* buf, size_t len, int writing);
long silt_sys_unix_seqpacket_io(SiltSysDesc* desc, void* buf, size_t len, int writing);
long silt_sys_netlink_read(SiltSysDesc* desc, void* buf, size_t len);
long silt_sys_netlink_write(SiltSysDesc* desc, const void* buf, size_t len);
long silt_sys_net_ioctl(SiltSysDesc* desc, unsigned long req, long arg);
int silt_sys_unix_dgram_poll_ready(SiltSysDesc* desc, short events,
                                   short* revents_out, int* waitable_out);
int silt_sys_netlink_poll_ready(SiltSysDesc* desc, short events,
                                short* revents_out, int* waitable_out);
int silt_sys_socket_poll_ready(int sock_id, short events, short* revents_out,
                               int* waitable_out);
uint32_t silt_sys_socket_dup_wait_event(void);
uint32_t silt_sys_socket_wait_event_cached(void);
uint32_t silt_sys_socket_wait_event_cached_ex(int* newly_acquired_out);
void silt_sys_net_after_fork_child(void);
int silt_sys_unix_listen_poll_ready(SiltSysDesc* desc, short events,
                                    short* revents_out, int* waitable_out);

// Event/poll/signalfd helpers (sys_event.c)
int silt_sys_desc_poll_ready(int fd, short events, short* revents_out,
                             int* waitable_out);
uint32_t silt_sys_desc_dup_wait_event(int fd, short events);
long silt_sys_ppoll(struct pollfd* fds, nfds_t nfds, const struct timespec* ts,
                    const sigset_t* sigmask, size_t sigsetsize);
long silt_sys_pselect6(int nfds, void* rfds, void* wfds, void* efds,
                       const struct timespec* ts, const void* sigmask_arg);
long silt_sys_epoll_create1(int flags);
long silt_sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event* ev);
long silt_sys_epoll_pwait(int epfd, struct epoll_event* events, int maxevents,
                          int timeout, const sigset_t* sigmask, size_t sigsetsize);
long silt_sys_eventfd2(unsigned int initval, int flags);
long silt_sys_timerfd_create(int clockid, int flags);
long silt_sys_timerfd_settime(int fd, int flags, const struct itimerspec* new_v,
                              struct itimerspec* old_v);
long silt_sys_timerfd_gettime(int fd, struct itimerspec* curr_v);
long silt_sys_signalfd4(int fd, const sigset_t* mask, size_t sigsetsize,
                        int flags);
long silt_sys_eventfd_io(SiltSysDesc* desc, void* buf, size_t len, int writing);
long silt_sys_timerfd_read(SiltSysDesc* desc, void* buf, size_t len);
long silt_sys_signalfd_read(SiltSysDesc* desc, void* buf, size_t len);
void silt_sys_epoll_release(uint32_t handle);
void silt_sys_epoll_notify_fd_closed(int fd, int desc_idx);
void silt_sys_timerfd_release(uint32_t handle);
void silt_sys_signalfd_release(uint32_t handle);
uint64_t silt_sys_signalfd_watched_mask(void);

// Signal number translation (sys_proc.c)
int silt_linux_to_neva_sig(int linux_sig);
int silt_neva_to_linux_sig(int neva_sig);
uint64_t silt_linux_to_neva_sigmask(uint64_t linux_mask);

// Process & signal syscalls (sys_proc.c)
long silt_sys_getppid(void);
uint32_t silt_sys_own_group_handle(void);
void silt_sys_own_group_invalidate(void);
uint32_t silt_sys_group_acquire_guarded(SiltCleanup* cleanup, pid_t process_group);
__attribute__((visibility("default")))
void silt_sys_signal_unwind(uintptr_t target_sp);
long silt_sys_clone(unsigned long flags, void* stack, int* ptid, void* tls,
                    int* ctid);
long silt_sys_execve(const char* pathname, char* const argv[],
                     char* const envp[]);
long silt_sys_wait4(pid_t pid, int* wstatus, int options, void* rusage);
long silt_sys_waitid(int which, pid_t upid, siginfo_t* infop,
                     int options, void* rusage);
long silt_sys_kill(pid_t pid, int sig);
long silt_sys_tgkill(pid_t tgid, pid_t tid, int sig);
long silt_sys_rt_sigaction(int sig, const void* act, void* oldact,
                           size_t sigsetsize);
long silt_sys_rt_sigprocmask(int how, const sigset_t* set, sigset_t* oldset,
                             size_t sigsetsize);
long silt_sys_rt_sigsuspend(const sigset_t* mask, size_t sigsetsize);
long silt_sys_rt_sigpending(sigset_t* set, size_t sigsetsize);
long silt_sys_sigaltstack(const stack_t* ss, stack_t* old_ss);
long silt_sys_setpgid(pid_t pid, pid_t pgid);
long silt_sys_getpgid(pid_t pid);
long silt_sys_setsid(void);
long silt_sys_getsid(pid_t pid);
long silt_sys_getgroups(int size, gid_t list[]);
long silt_sys_setgroups(size_t size, const gid_t list[]);
long silt_sys_setresuid(uid_t ruid, uid_t euid, uid_t suid);
long silt_sys_setresgid(gid_t rgid, gid_t egid, gid_t sgid);
long silt_sys_futex(volatile int* uaddr, int op, int val,
                    uintptr_t arg4, volatile int* uaddr2, int val3);
long silt_sys_prctl(int option, unsigned long arg2, unsigned long arg3,
                    unsigned long arg4, unsigned long arg5);
void silt_sys_children_clear_in_child(void);

typedef struct {
    volatile uint32_t state;
} SiltSysLock;

void silt_sys_lock(SiltSysLock* lock);
void silt_sys_unlock(SiltSysLock* lock);
void silt_sys_lock_reset(SiltSysLock* lock);
void silt_sys_event_reset_locks_in_child(void);
void silt_sys_mem_reset_locks_in_child(void);
void silt_sys_procfs_reset_locks_in_child(void);
void silt_sys_syslog_reset_locks_in_child(void);
extern SiltSysLock g_silt_fd_lock;

// Time, RNG, & misc syscalls (sys_time_misc.c)
uint64_t silt_sys_now_ns(void);
uint32_t silt_sys_cached_cpu_count(void);
void silt_sys_time_after_fork_child(void);
long silt_sys_clock_gettime(clockid_t clk_id, struct timespec* tp);
long silt_sys_clock_getres(clockid_t clk_id, struct timespec* res);
long silt_sys_clock_nanosleep(clockid_t clk_id, int flags,
                              const struct timespec* req, struct timespec* rem);
long silt_sys_nanosleep(const struct timespec* req, struct timespec* rem);
long silt_sys_gettimeofday(struct timeval* tv, void* tz);
long silt_sys_setitimer(int which, const void* new_v, void* old_v);
long silt_sys_getitimer(int which, void* old_v);
long silt_sys_getrandom(void* buf, size_t buflen, unsigned int flags);
long silt_sys_uname(struct utsname* buf);
long silt_sys_sethostname(const char* name, size_t len);
long silt_sys_prlimit64(pid_t pid, unsigned int resource, const void* new_rlim,
                        void* old_rlim);
long silt_sys_reboot(int magic1, int magic2, int cmd, void* arg);

// Synthetic /proc & Linux telemetry syscalls (sys_procfs.c)
struct sysinfo;
struct rusage;
struct tms;
int silt_sys_proc_is_path(const char* norm);
long silt_sys_proc_open(const char* norm, int flags);
long silt_sys_proc_stat(const char* norm, struct stat* st, int flags);
long silt_sys_proc_fstat(SiltSysDesc* d, struct stat* st);
long silt_sys_proc_access(const char* norm, int mode);
long silt_sys_proc_readlink(const char* norm, char* buf, size_t bufsiz);
long silt_sys_proc_read(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov);
long silt_sys_proc_getdents(SiltSysDesc* d, void* dirp, unsigned int count);
void silt_sys_proc_close(SiltSysDesc* d);
int silt_sys_proc_set_comm(const char* name, size_t len);
long silt_sys_sysinfo(struct sysinfo* info);
long silt_sys_sched_getaffinity(pid_t pid, size_t cpusetsize, unsigned char* mask);
long silt_sys_getrusage(int who, struct rusage* ru);
long silt_sys_times(struct tms* buf);

// DRM / Virgl render node capability bridge (sys_drm.c)
int silt_sys_drm_is_path(const char* norm);
size_t silt_sys_drm_uevent_size(void);
long silt_sys_drm_open(const char* norm, int flags);
long silt_sys_drm_stat(const char* norm, struct stat* st, int flags);
long silt_sys_drm_fstat(SiltSysDesc* d, struct stat* st);
long silt_sys_drm_access(const char* norm, int mode);
long silt_sys_drm_readlink(const char* norm, char* buf, size_t bufsiz);
long silt_sys_drm_read(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov);
long silt_sys_drm_getdents(SiltSysDesc* d, void* dirp, unsigned int count);
long silt_sys_drm_ioctl(SiltSysDesc* d, unsigned long req, long arg);
long silt_sys_drm_mmap(SiltSysDesc* d, void* addr, size_t len, int prot,
                       int flags, off_t offset);
void silt_sys_drm_close(SiltSysDesc* d);
void silt_sys_drm_after_fork_child(void);

// Audio / OSS capability bridge (sys_snd.c)
int silt_sys_snd_is_path(const char* norm);
size_t silt_sys_snd_stat_size(void);
long silt_sys_snd_open(const char* norm, int flags);
long silt_sys_snd_stat(const char* norm, struct stat* st, int flags);
long silt_sys_snd_fstat(SiltSysDesc* d, struct stat* st);
long silt_sys_snd_access(const char* norm, int mode);
long silt_sys_snd_read(SiltSysDesc* d, void* buf, size_t count, off_t* off_ov);
long silt_sys_snd_write(SiltSysDesc* d, const void* buf, size_t count);
long silt_sys_snd_ioctl(SiltSysDesc* d, unsigned long req, long arg);
void silt_sys_snd_close(SiltSysDesc* d);
void silt_sys_snd_after_fork_child(void);
int silt_sys_snd_poll_ready(SiltSysDesc* d, short events, short* revents_out,
                            int* waitable_out);
uint32_t silt_sys_snd_dup_wait_event(void);

#pragma GCC visibility pop
