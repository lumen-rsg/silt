#include "silt_sys_internal.h"

#include <bits/syscall.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static inline int silt_uid_arg_exact(long arg, uint16_t* out) {
    unsigned long raw = (unsigned long)arg;
    if (raw > (unsigned long)UINT16_MAX) return -EINVAL;
    *out = (uint16_t)raw;
    return 0;
}

static inline int silt_uid_arg_optional(long arg, uid_t* out) {
    unsigned long raw = (unsigned long)arg;
    if (arg == -1L || raw == (unsigned long)(uid_t)-1) {
        *out = (uid_t)-1;
        return 0;
    }
    if (raw > (unsigned long)UINT16_MAX) return -EINVAL;
    *out = (uid_t)raw;
    return 0;
}

#ifdef SYS_statx
typedef struct {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t pad1;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct {
        int64_t tv_sec;
        uint32_t tv_nsec;
        int32_t pad;
    } stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t spare[14];
} SiltStatx;
#endif

__attribute__((visibility("hidden")))
long __silt_syscall(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a6;
    switch (n) {
        // FD & I/O
        case SYS_close:
            return silt_sys_close((int)a1);
        case SYS_dup:
            return silt_sys_dup((int)a1);
#ifdef SYS_dup2
        case SYS_dup2: {
            if ((int)a1 == (int)a2) {
                long r = silt_sys_fcntl((int)a1, F_GETFD, 0);
                return r < 0 ? -EBADF : (long)(int)a1;
            }
            return silt_sys_dup3((int)a1, (int)a2, 0);
        }
#endif
        case SYS_dup3:
            return silt_sys_dup3((int)a1, (int)a2, (int)a3);
        case SYS_fcntl:
            return silt_sys_fcntl((int)a1, (int)a2, a3);
#ifdef SYS_fcntl64
        case SYS_fcntl64:
            return silt_sys_fcntl((int)a1, (int)a2, a3);
#endif
#ifdef SYS_pipe
        case SYS_pipe:
            return silt_sys_pipe2((int*)(uintptr_t)a1, 0);
#endif
        case SYS_pipe2:
            return silt_sys_pipe2((int*)(uintptr_t)a1, (int)a2);
        case SYS_lseek:
            return silt_sys_lseek((int)a1, (off_t)a2, (int)a3);
#ifdef SYS__llseek
        case SYS__llseek: {
            off_t off = (off_t)(((uint64_t)(uint32_t)a2 << 32) | (uint32_t)a3);
            long res = silt_sys_lseek((int)a1, off, (int)a5);
            if (res < 0) return res;
            if (a4) {
                off_t* out = (off_t*)(uintptr_t)a4;
                *out = res;
            }
            return 0;
        }
#endif
        case SYS_read:
            return silt_sys_read((int)a1, (void*)(uintptr_t)a2, (size_t)a3);
        case SYS_write:
            return silt_sys_write((int)a1, (const void*)(uintptr_t)a2, (size_t)a3);
        case SYS_readv:
            return silt_sys_readv((int)a1, (const struct iovec*)(uintptr_t)a2, (int)a3);
        case SYS_writev:
            return silt_sys_writev((int)a1, (const struct iovec*)(uintptr_t)a2, (int)a3);
        case SYS_pread64:
#if defined(__mips__)
            return silt_sys_pread64(
                (int)a1, (void*)(uintptr_t)a2, (size_t)a3,
                (off_t)(((uint64_t)(uint32_t)a6 << 32) | (uint32_t)a5));
#else
            return silt_sys_pread64((int)a1, (void*)(uintptr_t)a2, (size_t)a3, (off_t)a4);
#endif
        case SYS_pwrite64:
#if defined(__mips__)
            return silt_sys_pwrite64(
                (int)a1, (const void*)(uintptr_t)a2, (size_t)a3,
                (off_t)(((uint64_t)(uint32_t)a6 << 32) | (uint32_t)a5));
#else
            return silt_sys_pwrite64((int)a1, (const void*)(uintptr_t)a2, (size_t)a3, (off_t)a4);
#endif
        case SYS_ioctl:
            return silt_sys_ioctl((int)a1, (unsigned long)a2, a3);
        case SYS_getdents64:
            return silt_sys_getdents64((int)a1, (void*)(uintptr_t)a2, (unsigned int)a3);

        // Filesystem
#ifdef SYS_open
        case SYS_open:
            return silt_sys_openat(AT_FDCWD, (const char*)(uintptr_t)a1, (int)a2, (mode_t)a3);
#endif
        case SYS_openat:
            return silt_sys_openat((int)a1, (const char*)(uintptr_t)a2, (int)a3, (mode_t)a4);
#ifdef SYS_fstat
        case SYS_fstat:
            return silt_sys_fstat((int)a1, (struct stat*)(uintptr_t)a2);
#endif
#ifdef SYS_newfstatat
        case SYS_newfstatat:
            return silt_sys_newfstatat((int)a1, (const char*)(uintptr_t)a2,
                                       (struct stat*)(uintptr_t)a3, (int)a4);
#endif
#ifdef SYS_statx
        case SYS_statx: {
            struct stat st;
            long rc = silt_sys_newfstatat(
                (int)a1, (const char*)(uintptr_t)a2, &st, (int)a3);
            if (rc < 0) return rc;
            SiltStatx* stx = (SiltStatx*)(uintptr_t)a5;
            if (!stx) return -EFAULT;
            memset(stx, 0, sizeof(*stx));
            stx->stx_mask = 0x7ffU;
            stx->stx_blksize = (uint32_t)st.st_blksize;
            stx->stx_nlink = (uint32_t)st.st_nlink;
            stx->stx_uid = st.st_uid;
            stx->stx_gid = st.st_gid;
            stx->stx_mode = (uint16_t)st.st_mode;
            stx->stx_ino = (uint64_t)st.st_ino;
            stx->stx_size = (uint64_t)st.st_size;
            stx->stx_blocks = (uint64_t)st.st_blocks;
            stx->stx_atime.tv_sec = st.st_atim.tv_sec;
            stx->stx_atime.tv_nsec = (uint32_t)st.st_atim.tv_nsec;
            stx->stx_mtime.tv_sec = st.st_mtim.tv_sec;
            stx->stx_mtime.tv_nsec = (uint32_t)st.st_mtim.tv_nsec;
            stx->stx_ctime.tv_sec = st.st_ctim.tv_sec;
            stx->stx_ctime.tv_nsec = (uint32_t)st.st_ctim.tv_nsec;
            stx->stx_rdev_major = major(st.st_rdev);
            stx->stx_rdev_minor = minor(st.st_rdev);
            stx->stx_dev_major = major(st.st_dev);
            stx->stx_dev_minor = minor(st.st_dev);
            return 0;
        }
#endif
#ifdef SYS_access
        case SYS_access:
            return silt_sys_faccessat(AT_FDCWD, (const char*)(uintptr_t)a1, (int)a2, 0);
#endif
        case SYS_faccessat:
        case SYS_faccessat2:
            return silt_sys_faccessat((int)a1, (const char*)(uintptr_t)a2, (int)a3, (int)a4);
#ifdef SYS_mkdir
        case SYS_mkdir:
            return silt_sys_mkdirat(AT_FDCWD, (const char*)(uintptr_t)a1, (mode_t)a2);
#endif
        case SYS_mkdirat:
            return silt_sys_mkdirat((int)a1, (const char*)(uintptr_t)a2, (mode_t)a3);
#ifdef SYS_unlink
        case SYS_unlink:
            return silt_sys_unlinkat(AT_FDCWD, (const char*)(uintptr_t)a1, 0);
#endif
#ifdef SYS_rmdir
        case SYS_rmdir:
            return silt_sys_unlinkat(AT_FDCWD, (const char*)(uintptr_t)a1, AT_REMOVEDIR);
#endif
        case SYS_unlinkat:
            return silt_sys_unlinkat((int)a1, (const char*)(uintptr_t)a2, (int)a3);
#ifdef SYS_rename
        case SYS_rename:
            return silt_sys_renameat2(AT_FDCWD, (const char*)(uintptr_t)a1,
                                      AT_FDCWD, (const char*)(uintptr_t)a2, 0);
#endif
        case SYS_renameat:
            return silt_sys_renameat2((int)a1, (const char*)(uintptr_t)a2,
                                      (int)a3, (const char*)(uintptr_t)a4, 0);
        case SYS_renameat2:
            return silt_sys_renameat2((int)a1, (const char*)(uintptr_t)a2,
                                      (int)a3, (const char*)(uintptr_t)a4, (unsigned int)a5);
#ifdef SYS_link
        case SYS_link:
            return silt_sys_linkat(AT_FDCWD, (const char*)(uintptr_t)a1,
                                   AT_FDCWD, (const char*)(uintptr_t)a2, 0);
#endif
        case SYS_linkat:
            return silt_sys_linkat((int)a1, (const char*)(uintptr_t)a2,
                                   (int)a3, (const char*)(uintptr_t)a4, (int)a5);
#ifdef SYS_symlink
        case SYS_symlink:
            return silt_sys_symlinkat((const char*)(uintptr_t)a1, AT_FDCWD,
                                      (const char*)(uintptr_t)a2);
#endif
        case SYS_symlinkat:
            return silt_sys_symlinkat((const char*)(uintptr_t)a1, (int)a2,
                                      (const char*)(uintptr_t)a3);
#ifdef SYS_readlink
        case SYS_readlink:
            return silt_sys_readlinkat(AT_FDCWD, (const char*)(uintptr_t)a1,
                                       (char*)(uintptr_t)a2, (size_t)a3);
#endif
        case SYS_readlinkat:
            return silt_sys_readlinkat((int)a1, (const char*)(uintptr_t)a2,
                                       (char*)(uintptr_t)a3, (size_t)a4);
#ifdef SYS_chmod
        case SYS_chmod:
            return silt_sys_fchmodat(AT_FDCWD, (const char*)(uintptr_t)a1, (mode_t)a2, 0);
#endif
        case SYS_fchmod:
            return silt_sys_fchmod((int)a1, (mode_t)a2);
        case SYS_fchmodat:
            return silt_sys_fchmodat((int)a1, (const char*)(uintptr_t)a2, (mode_t)a3, (int)a4);
#ifdef SYS_chown
        case SYS_chown:
            return silt_sys_fchownat(AT_FDCWD, (const char*)(uintptr_t)a1,
                                     (uid_t)a2, (gid_t)a3, 0);
#endif
#ifdef SYS_lchown
        case SYS_lchown:
            return silt_sys_fchownat(AT_FDCWD, (const char*)(uintptr_t)a1,
                                     (uid_t)a2, (gid_t)a3, AT_SYMLINK_NOFOLLOW);
#endif
        case SYS_fchown:
            return silt_sys_fchown((int)a1, (uid_t)a2, (gid_t)a3);
        case SYS_fchownat:
            return silt_sys_fchownat((int)a1, (const char*)(uintptr_t)a2,
                                     (uid_t)a3, (gid_t)a4, (int)a5);
        case SYS_ftruncate:
            return silt_sys_ftruncate((int)a1, (off_t)a2);
        case SYS_truncate:
            return silt_sys_truncate((const char*)(uintptr_t)a1, (off_t)a2);
#ifdef SYS_ftruncate64
        case SYS_ftruncate64:
            return silt_sys_ftruncate(
                (int)a1, (off_t)(((uint64_t)(uint32_t)a4 << 32) | (uint32_t)a3));
#endif
#ifdef SYS_truncate64
        case SYS_truncate64:
            return silt_sys_truncate(
                (const char*)(uintptr_t)a1,
                (off_t)(((uint64_t)(uint32_t)a4 << 32) | (uint32_t)a3));
#endif
        case SYS_fallocate:
            return silt_sys_fallocate((int)a1, (int)a2, (off_t)a3, (off_t)a4);
        case SYS_fsync:
        case SYS_fdatasync:
            return silt_sys_fsync((int)a1);
        case SYS_sync:
            return silt_sys_sync();
#ifdef SYS_syncfs
        case SYS_syncfs:
            if (silt_sys_fd_desc_index((int)a1) < 0) return -EBADF;
            return silt_sys_sync();
#endif
#ifdef SYS_sendfile
        case SYS_sendfile:
            return silt_sys_sendfile((int)a1, (int)a2,
                                     (off_t*)(uintptr_t)a3, (size_t)a4);
#endif
#if defined(SYS_sendfile64) && (!defined(SYS_sendfile) || SYS_sendfile64 != SYS_sendfile)
        case SYS_sendfile64:
            return silt_sys_sendfile((int)a1, (int)a2,
                                     (off_t*)(uintptr_t)a3, (size_t)a4);
#endif
#ifdef SYS_copy_file_range
        case SYS_copy_file_range:
            return silt_sys_copy_file_range(
                (int)a1, (off_t*)(uintptr_t)a2, (int)a3,
                (off_t*)(uintptr_t)a4, (size_t)a5, (unsigned int)a6);
#endif
        case SYS_fstatfs:
            return silt_sys_fstatfs((int)a1, (struct statfs*)(uintptr_t)a2);
        case SYS_statfs:
            return silt_sys_statfs((const char*)(uintptr_t)a1, (struct statfs*)(uintptr_t)a2);
#ifdef SYS_fstatfs64
        case SYS_fstatfs64:
            return silt_sys_fstatfs((int)a1, (struct statfs*)(uintptr_t)a3);
#endif
#ifdef SYS_statfs64
        case SYS_statfs64:
            return silt_sys_statfs((const char*)(uintptr_t)a1, (struct statfs*)(uintptr_t)a3);
#endif
        case SYS_getcwd:
            return silt_sys_getcwd((char*)(uintptr_t)a1, (size_t)a2);
        case SYS_chdir:
            return silt_sys_chdir((const char*)(uintptr_t)a1);
        case SYS_fchdir:
            return silt_sys_fchdir((int)a1);
        case SYS_umask:
            return silt_sys_umask((mode_t)a1);
        case SYS_utimensat:
            return silt_sys_utimensat((int)a1, (const char*)(uintptr_t)a2,
                                      (const struct timespec*)(uintptr_t)a3, (int)a4);
#ifdef SYS_utimes
        case SYS_utimes: {
            if (!a2) {
                return silt_sys_utimensat(AT_FDCWD, (const char*)(uintptr_t)a1, NULL, 0);
            }
            struct timespec ts[2];
            if (sizeof(time_t) > sizeof(long)) {
                const long* tv32 = (const long*)(uintptr_t)a2;
                ts[0].tv_sec = (time_t)tv32[0];
                ts[0].tv_nsec = tv32[1] * 1000L;
                ts[1].tv_sec = (time_t)tv32[2];
                ts[1].tv_nsec = tv32[3] * 1000L;
            } else {
                const struct timeval* tv = (const struct timeval*)(uintptr_t)a2;
                ts[0].tv_sec = tv[0].tv_sec;
                ts[0].tv_nsec = tv[0].tv_usec * 1000L;
                ts[1].tv_sec = tv[1].tv_sec;
                ts[1].tv_nsec = tv[1].tv_usec * 1000L;
            }
            return silt_sys_utimensat(AT_FDCWD, (const char*)(uintptr_t)a1, ts, 0);
        }
#endif
#ifdef SYS_utimensat_time64
        case SYS_utimensat_time64:
            return silt_sys_utimensat((int)a1, (const char*)(uintptr_t)a2,
                                      (const struct timespec*)(uintptr_t)a3, (int)a4);
#endif
        case SYS_flock:
            return silt_sys_flock((int)a1, (int)a2);
        case SYS_mknodat:
            return silt_sys_mknodat((int)a1, (const char*)(uintptr_t)a2,
                                    (mode_t)a3, (dev_t)a4);

        // Memory
        case SYS_mmap:
            return silt_sys_mmap((void*)(uintptr_t)a1, (size_t)a2, (int)a3,
                                 (int)a4, (int)a5, (off_t)a6);
#ifdef SYS_mmap2
        case SYS_mmap2:
            return silt_sys_mmap((void*)(uintptr_t)a1, (size_t)a2, (int)a3,
                                 (int)a4, (int)a5,
                                 (off_t)((uint64_t)(uint32_t)a6 * 4096ULL));
#endif
        case SYS_munmap:
            return silt_sys_munmap((void*)(uintptr_t)a1, (size_t)a2);
        case SYS_mprotect:
            return silt_sys_mprotect((void*)(uintptr_t)a1, (size_t)a2, (int)a3);
        case SYS_mremap:
            return silt_sys_mremap((void*)(uintptr_t)a1, (size_t)a2, (size_t)a3,
                                   (int)a4, (void*)(uintptr_t)a5);
        case SYS_msync:
            return silt_sys_msync((void*)(uintptr_t)a1, (size_t)a2, (int)a3);
        case SYS_madvise:
            return silt_sys_madvise((void*)(uintptr_t)a1, (size_t)a2, (int)a3);
        case SYS_mlock:
        case SYS_munlock:
        case SYS_mlockall:
        case SYS_munlockall:
            return 0;
        case SYS_brk:
            return silt_sys_brk((uintptr_t)a1);
        case SYS_memfd_create:
            return silt_sys_memfd_create((const char*)(uintptr_t)a1, (unsigned int)a2);

        // Network & UNIX sockets
        case SYS_socket:
            return silt_sys_socket((int)a1, (int)a2, (int)a3);
        case SYS_socketpair:
            return silt_sys_socketpair((int)a1, (int)a2, (int)a3, (int*)(uintptr_t)a4);
        case SYS_bind:
            return silt_sys_bind((int)a1, (const struct sockaddr*)(uintptr_t)a2, (socklen_t)a3);
        case SYS_listen:
            return silt_sys_listen((int)a1, (int)a2);
        case SYS_accept:
            return silt_sys_accept4((int)a1, (struct sockaddr*)(uintptr_t)a2,
                                    (socklen_t*)(uintptr_t)a3, 0);
        case SYS_accept4:
            return silt_sys_accept4((int)a1, (struct sockaddr*)(uintptr_t)a2,
                                    (socklen_t*)(uintptr_t)a3, (int)a4);
        case SYS_connect:
            return silt_sys_connect((int)a1, (const struct sockaddr*)(uintptr_t)a2,
                                    (socklen_t)a3);
        case SYS_getsockname:
            return silt_sys_getsockname((int)a1, (struct sockaddr*)(uintptr_t)a2,
                                        (socklen_t*)(uintptr_t)a3);
        case SYS_getpeername:
            return silt_sys_getpeername((int)a1, (struct sockaddr*)(uintptr_t)a2,
                                        (socklen_t*)(uintptr_t)a3);
        case SYS_setsockopt:
            return silt_sys_setsockopt((int)a1, (int)a2, (int)a3,
                                       (const void*)(uintptr_t)a4, (socklen_t)a5);
        case SYS_getsockopt:
            return silt_sys_getsockopt((int)a1, (int)a2, (int)a3,
                                       (void*)(uintptr_t)a4, (socklen_t*)(uintptr_t)a5);
        case SYS_sendto:
            return silt_sys_sendto((int)a1, (const void*)(uintptr_t)a2, (size_t)a3,
                                   (int)a4, (const struct sockaddr*)(uintptr_t)a5,
                                   (socklen_t)a6);
        case SYS_recvfrom:
            return silt_sys_recvfrom((int)a1, (void*)(uintptr_t)a2, (size_t)a3,
                                     (int)a4, (struct sockaddr*)(uintptr_t)a5,
                                     (socklen_t*)(uintptr_t)a6);
        case SYS_sendmsg:
            return silt_sys_sendmsg((int)a1, (const struct msghdr*)(uintptr_t)a2, (int)a3);
        case SYS_recvmsg:
            return silt_sys_recvmsg((int)a1, (struct msghdr*)(uintptr_t)a2, (int)a3);
        case SYS_shutdown:
            return silt_sys_shutdown((int)a1, (int)a2);

        // Events & multiplexing
#ifdef SYS_poll
        case SYS_poll: {
            int timeout_ms = (int)a3;
            struct timespec ts;
            if (timeout_ms >= 0) {
                ts.tv_sec = timeout_ms / 1000;
                ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
            }
            return silt_sys_ppoll((struct pollfd*)(uintptr_t)a1, (nfds_t)a2,
                                  timeout_ms >= 0 ? &ts : NULL, NULL, 0);
        }
#endif
        case SYS_ppoll:
            return silt_sys_ppoll((struct pollfd*)(uintptr_t)a1, (nfds_t)a2,
                                  (const struct timespec*)(uintptr_t)a3,
                                  (const sigset_t*)(uintptr_t)a4, (size_t)a5);
#ifdef SYS_ppoll_time64
        case SYS_ppoll_time64:
            return silt_sys_ppoll((struct pollfd*)(uintptr_t)a1, (nfds_t)a2,
                                  (const struct timespec*)(uintptr_t)a3,
                                  (const sigset_t*)(uintptr_t)a4, (size_t)a5);
#endif
        case SYS_pselect6:
            return silt_sys_pselect6((int)a1, (void*)(uintptr_t)a2,
                                     (void*)(uintptr_t)a3, (void*)(uintptr_t)a4,
                                     (const struct timespec*)(uintptr_t)a5,
                                     (const void*)(uintptr_t)a6);
#ifdef SYS_pselect6_time64
        case SYS_pselect6_time64:
            return silt_sys_pselect6((int)a1, (void*)(uintptr_t)a2,
                                     (void*)(uintptr_t)a3, (void*)(uintptr_t)a4,
                                     (const struct timespec*)(uintptr_t)a5,
                                     (const void*)(uintptr_t)a6);
#endif
        case SYS_epoll_create1:
            return silt_sys_epoll_create1((int)a1);
        case SYS_epoll_ctl:
            return silt_sys_epoll_ctl((int)a1, (int)a2, (int)a3,
                                      (struct epoll_event*)(uintptr_t)a4);
        case SYS_epoll_pwait:
            return silt_sys_epoll_pwait((int)a1, (struct epoll_event*)(uintptr_t)a2,
                                        (int)a3, (int)a4,
                                        (const sigset_t*)(uintptr_t)a5, (size_t)a6);
        case SYS_eventfd2:
            return silt_sys_eventfd2((unsigned int)a1, (int)a2);
        case SYS_timerfd_create:
            return silt_sys_timerfd_create((int)a1, (int)a2);
#ifdef SYS_timerfd_settime
        case SYS_timerfd_settime:
            return silt_sys_timerfd_settime((int)a1, (int)a2,
                                            (const struct itimerspec*)(uintptr_t)a3,
                                            (struct itimerspec*)(uintptr_t)a4);
#endif
#ifdef SYS_timerfd_settime64
        case SYS_timerfd_settime64:
            return silt_sys_timerfd_settime((int)a1, (int)a2,
                                            (const struct itimerspec*)(uintptr_t)a3,
                                            (struct itimerspec*)(uintptr_t)a4);
#endif
#ifdef SYS_timerfd_gettime
        case SYS_timerfd_gettime:
            return silt_sys_timerfd_gettime((int)a1,
                                            (struct itimerspec*)(uintptr_t)a2);
#endif
#ifdef SYS_timerfd_gettime64
        case SYS_timerfd_gettime64:
            return silt_sys_timerfd_gettime((int)a1,
                                            (struct itimerspec*)(uintptr_t)a2);
#endif
        case SYS_signalfd4:
            return silt_sys_signalfd4((int)a1, (const sigset_t*)(uintptr_t)a2,
                                      (size_t)a3, (int)a4);

        // Process & signals
        case SYS_getpid:
            return (long)sys_getpid();
        case SYS_gettid:
            return (long)sys_gettid();
        case SYS_getppid:
            return silt_sys_getppid();
        case SYS_getuid:
            return (long)neva_getuid();
        case SYS_geteuid:
            return (long)neva_geteuid();
        case SYS_getgid:
            return (long)neva_getgid();
        case SYS_getegid:
            return (long)neva_getegid();
#ifdef SYS_getresuid
        case SYS_getresuid: {
            uid_t euid = neva_geteuid();
            if (a1) *(uid_t*)(uintptr_t)a1 = neva_getuid();
            if (a2) *(uid_t*)(uintptr_t)a2 = euid;
            if (a3) *(uid_t*)(uintptr_t)a3 = euid;
            return 0;
        }
#endif
#ifdef SYS_getresgid
        case SYS_getresgid: {
            gid_t egid = neva_getegid();
            if (a1) *(gid_t*)(uintptr_t)a1 = neva_getgid();
            if (a2) *(gid_t*)(uintptr_t)a2 = egid;
            if (a3) *(gid_t*)(uintptr_t)a3 = egid;
            return 0;
        }
#endif
        case SYS_getgroups:
            return silt_sys_getgroups((int)a1, (gid_t*)(uintptr_t)a2);
        case SYS_setgroups:
            return silt_sys_setgroups((size_t)a1, (const gid_t*)(uintptr_t)a2);
        case SYS_setuid: {
            uint16_t uid = 0;
            if (silt_uid_arg_exact(a1, &uid) < 0) return -EINVAL;
            NevaStatus st = neva_setuid(uid);
            return st == NEVA_STATUS_OK ? 0
                : (st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -EPERM);
        }
        case SYS_setgid: {
            uint16_t gid = 0;
            if (silt_uid_arg_exact(a1, &gid) < 0) return -EINVAL;
            NevaStatus st = neva_setgid(gid);
            return st == NEVA_STATUS_OK ? 0
                : (st == NEVA_STATUS_INVALID_ARGUMENT ? -EINVAL : -EPERM);
        }
        case SYS_setreuid: {
            uid_t ruid = 0, euid = 0;
            if (silt_uid_arg_optional(a1, &ruid) < 0
                || silt_uid_arg_optional(a2, &euid) < 0) {
                return -EINVAL;
            }
            return silt_sys_setresuid(ruid, euid, (uid_t)-1);
        }
        case SYS_setregid: {
            gid_t rgid = 0, egid = 0;
            if (silt_uid_arg_optional(a1, &rgid) < 0
                || silt_uid_arg_optional(a2, &egid) < 0) {
                return -EINVAL;
            }
            return silt_sys_setresgid(rgid, egid, (gid_t)-1);
        }
        case SYS_setresuid: {
            uid_t ruid = 0, euid = 0, suid = 0;
            if (silt_uid_arg_optional(a1, &ruid) < 0
                || silt_uid_arg_optional(a2, &euid) < 0
                || silt_uid_arg_optional(a3, &suid) < 0) {
                return -EINVAL;
            }
            return silt_sys_setresuid(ruid, euid, suid);
        }
        case SYS_setresgid: {
            gid_t rgid = 0, egid = 0, sgid = 0;
            if (silt_uid_arg_optional(a1, &rgid) < 0
                || silt_uid_arg_optional(a2, &egid) < 0
                || silt_uid_arg_optional(a3, &sgid) < 0) {
                return -EINVAL;
            }
            return silt_sys_setresgid(rgid, egid, sgid);
        }
#ifdef SYS_setfsuid
        case SYS_setfsuid: {
            uid_t fsuid = 0;
            if (silt_uid_arg_optional(a1, &fsuid) < 0) return -EINVAL;
            return -ENOSYS;
        }
#endif
#ifdef SYS_setfsgid
        case SYS_setfsgid: {
            gid_t fsgid = 0;
            if (silt_uid_arg_optional(a1, &fsgid) < 0) return -EINVAL;
            return -ENOSYS;
        }
#endif
        case SYS_setpgid:
            return silt_sys_setpgid((pid_t)a1, (pid_t)a2);
        case SYS_getpgid:
            return silt_sys_getpgid((pid_t)a1);
        case SYS_setsid:
            return silt_sys_setsid();
        case SYS_getsid:
            return silt_sys_getsid((pid_t)a1);
#ifdef SYS_fork
        case SYS_fork:
            return silt_sys_clone(SIGCHLD, NULL, NULL, NULL, NULL);
#endif
        case SYS_clone:
            return silt_sys_clone((unsigned long)a1, (void*)(uintptr_t)a2,
                                  (int*)(uintptr_t)a3, (void*)(uintptr_t)a4,
                                  (int*)(uintptr_t)a5);
        case SYS_execve:
            return silt_sys_execve((const char*)(uintptr_t)a1,
                                   (char* const*)(uintptr_t)a2,
                                   (char* const*)(uintptr_t)a3);
        case SYS_wait4:
            return silt_sys_wait4((pid_t)a1, (int*)(uintptr_t)a2, (int)a3,
                                  (void*)(uintptr_t)a4);
        case SYS_waitid:
            return silt_sys_waitid((int)a1, (pid_t)a2,
                                   (siginfo_t*)(uintptr_t)a3,
                                   (int)a4, (void*)(uintptr_t)a5);
        case SYS_exit:
            sys_thread_exit((int)a1, 0, 0);
        case SYS_exit_group:
            silt_sys_fd_exit();
            sys_exit((int)a1);
        case SYS_kill:
            return silt_sys_kill((pid_t)a1, (int)a2);
        case SYS_tkill:
            return silt_sys_tgkill(0, (pid_t)a1, (int)a2);
        case SYS_tgkill:
            return silt_sys_tgkill((pid_t)a1, (pid_t)a2, (int)a3);
        case SYS_rt_sigaction:
            return silt_sys_rt_sigaction((int)a1, (const void*)(uintptr_t)a2,
                                         (void*)(uintptr_t)a3, (size_t)a4);
        case SYS_rt_sigprocmask:
            return silt_sys_rt_sigprocmask((int)a1, (const sigset_t*)(uintptr_t)a2,
                                           (sigset_t*)(uintptr_t)a3, (size_t)a4);
        case SYS_rt_sigsuspend:
            return silt_sys_rt_sigsuspend((const sigset_t*)(uintptr_t)a1, (size_t)a2);
#ifdef SYS_rt_sigpending
        case SYS_rt_sigpending:
            return silt_sys_rt_sigpending((sigset_t*)(uintptr_t)a1, (size_t)a2);
#endif
#ifdef SYS_sigaltstack
        case SYS_sigaltstack:
            return silt_sys_sigaltstack((const stack_t*)(uintptr_t)a1,
                                        (stack_t*)(uintptr_t)a2);
#endif
#ifdef SYS_pause
        case SYS_pause: {
            sigset_t cur;
            memset(&cur, 0, sizeof(cur));
            (void)silt_sys_rt_sigprocmask(
                SIG_SETMASK, NULL, &cur, sizeof(uint64_t));
            return silt_sys_rt_sigsuspend(&cur, sizeof(uint64_t));
        }
#endif
        case SYS_set_tid_address:
            return (long)sys_set_tid_address((uintptr_t)a1);
#ifdef SYS_set_thread_area
        case SYS_set_thread_area:
            return sys_set_tls_base((uintptr_t)a1) == NEVA_STATUS_OK ? 0 : -EINVAL;
#endif
        case SYS_set_robust_list:
            return 0;
        case SYS_futex:
            return silt_sys_futex((volatile int*)(uintptr_t)a1, (int)a2, (int)a3,
                                  (uintptr_t)a4, (volatile int*)(uintptr_t)a5,
                                  (int)a6);
#ifdef SYS_futex_time64
        case SYS_futex_time64:
            return silt_sys_futex((volatile int*)(uintptr_t)a1, (int)a2, (int)a3,
                                  (uintptr_t)a4, (volatile int*)(uintptr_t)a5,
                                  (int)a6);
#endif
        case SYS_sched_yield:
            sys_yield();
            return 0;
        case SYS_sched_getaffinity:
            return silt_sys_sched_getaffinity((pid_t)a1, (size_t)a2,
                                              (unsigned char*)(uintptr_t)a3);
        case SYS_times:
            return silt_sys_times((struct tms*)(uintptr_t)a1);
        case SYS_getrusage:
            return silt_sys_getrusage((int)a1, (struct rusage*)(uintptr_t)a2);
        case SYS_sysinfo:
            return silt_sys_sysinfo((struct sysinfo*)(uintptr_t)a1);

        // Time, RNG, & misc
#ifdef SYS_clock_gettime
        case SYS_clock_gettime:
            return silt_sys_clock_gettime((clockid_t)a1, (struct timespec*)(uintptr_t)a2);
#endif
#ifdef SYS_clock_gettime64
        case SYS_clock_gettime64:
            return silt_sys_clock_gettime((clockid_t)a1, (struct timespec*)(uintptr_t)a2);
#endif
#ifdef SYS_clock_getres
        case SYS_clock_getres:
            return silt_sys_clock_getres((clockid_t)a1, (struct timespec*)(uintptr_t)a2);
#endif
#ifdef SYS_clock_getres_time64
        case SYS_clock_getres_time64:
            return silt_sys_clock_getres((clockid_t)a1, (struct timespec*)(uintptr_t)a2);
#endif
#ifdef SYS_clock_nanosleep
        case SYS_clock_nanosleep:
            return silt_sys_clock_nanosleep((clockid_t)a1, (int)a2,
                                            (const struct timespec*)(uintptr_t)a3,
                                            (struct timespec*)(uintptr_t)a4);
#endif
#ifdef SYS_clock_nanosleep_time64
        case SYS_clock_nanosleep_time64:
            return silt_sys_clock_nanosleep((clockid_t)a1, (int)a2,
                                            (const struct timespec*)(uintptr_t)a3,
                                            (struct timespec*)(uintptr_t)a4);
#endif
        case SYS_nanosleep:
            return silt_sys_nanosleep((const struct timespec*)(uintptr_t)a1,
                                      (struct timespec*)(uintptr_t)a2);
#ifdef SYS_gettimeofday
        case SYS_gettimeofday:
            return silt_sys_gettimeofday((struct timeval*)(uintptr_t)a1,
                                         (void*)(uintptr_t)a2);
#endif
        case SYS_setitimer:
            return silt_sys_setitimer((int)a1, (const void*)(uintptr_t)a2,
                                      (void*)(uintptr_t)a3);
#ifdef SYS_getitimer
        case SYS_getitimer:
            return silt_sys_getitimer((int)a1, (void*)(uintptr_t)a2);
#endif
#ifdef SYS_alarm
        case SYS_alarm: {
            struct itimerval nv = { 0 }, ov = { 0 };
            nv.it_value.tv_sec = (time_t)(unsigned int)a1;
            if (sizeof(time_t) > sizeof(long)) {
                long nv32[4] = { 0, 0, (long)(unsigned int)a1, 0 };
                long ov32[4] = { 0, 0, 0, 0 };
                (void)silt_sys_setitimer(ITIMER_REAL, nv32, ov32);
                long rem = ov32[2] + (ov32[3] ? 1L : 0L);
                return rem > 0 ? rem : 0;
            }
            (void)silt_sys_setitimer(ITIMER_REAL, &nv, &ov);
            time_t rem = ov.it_value.tv_sec + (ov.it_value.tv_usec ? 1 : 0);
            return rem > 0 ? (long)rem : 0;
        }
#endif
        case SYS_getrandom:
            return silt_sys_getrandom((void*)(uintptr_t)a1, (size_t)a2,
                                      (unsigned int)a3);
        case SYS_uname:
            return silt_sys_uname((struct utsname*)(uintptr_t)a1);
#ifdef SYS_sethostname
        case SYS_sethostname:
            return silt_sys_sethostname((const char*)(uintptr_t)a1, (size_t)a2);
#endif
        case SYS_prlimit64:
            return silt_sys_prlimit64((pid_t)a1, (unsigned int)a2,
                                      (const void*)(uintptr_t)a3,
                                      (void*)(uintptr_t)a4);
#ifdef SYS_getrlimit
        case SYS_getrlimit: {
            struct rlimit r;
            long rc = silt_sys_prlimit64(0, (unsigned int)a1, NULL, &r);
            if (rc < 0) return rc;
            unsigned long* k_rlim = (unsigned long*)(uintptr_t)a2;
            if (!k_rlim) return -EFAULT;
            k_rlim[0] = (r.rlim_cur == RLIM_INFINITY || r.rlim_cur >= (rlim_t)~0UL)
                ? ~0UL : (unsigned long)r.rlim_cur;
            k_rlim[1] = (r.rlim_max == RLIM_INFINITY || r.rlim_max >= (rlim_t)~0UL)
                ? ~0UL : (unsigned long)r.rlim_max;
            return 0;
        }
#endif
#ifdef SYS_setrlimit
        case SYS_setrlimit:
            return 0;
#endif
        case SYS_prctl:
            return silt_sys_prctl((int)a1, (unsigned long)a2,
                                  (unsigned long)a3, (unsigned long)a4,
                                  (unsigned long)a5);
        case SYS_reboot:
            return silt_sys_reboot((int)a1, (int)a2, (int)a3,
                                   (void*)(uintptr_t)a4);
        default:
            return -ENOSYS;
    }
}
