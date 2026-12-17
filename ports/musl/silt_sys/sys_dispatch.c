#include "silt_sys_internal.h"

#include <bits/syscall.h>
#include <errno.h>
#include <unistd.h>

__attribute__((visibility("hidden")))
long __silt_syscall(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a6;
    switch (n) {
        // FD & I/O
        case SYS_close:
            return silt_sys_close((int)a1);
        case SYS_dup:
            return silt_sys_dup((int)a1);
        case SYS_dup3:
            return silt_sys_dup3((int)a1, (int)a2, (int)a3);
        case SYS_fcntl:
            return silt_sys_fcntl((int)a1, (int)a2, a3);
        case SYS_pipe2:
            return silt_sys_pipe2((int*)(uintptr_t)a1, (int)a2);
        case SYS_lseek:
            return silt_sys_lseek((int)a1, (off_t)a2, (int)a3);
        case SYS_read:
            return silt_sys_read((int)a1, (void*)(uintptr_t)a2, (size_t)a3);
        case SYS_write:
            return silt_sys_write((int)a1, (const void*)(uintptr_t)a2, (size_t)a3);
        case SYS_readv:
            return silt_sys_readv((int)a1, (const struct iovec*)(uintptr_t)a2, (int)a3);
        case SYS_writev:
            return silt_sys_writev((int)a1, (const struct iovec*)(uintptr_t)a2, (int)a3);
        case SYS_pread64:
            return silt_sys_pread64((int)a1, (void*)(uintptr_t)a2, (size_t)a3, (off_t)a4);
        case SYS_pwrite64:
            return silt_sys_pwrite64((int)a1, (const void*)(uintptr_t)a2, (size_t)a3, (off_t)a4);
        case SYS_ioctl:
            return silt_sys_ioctl((int)a1, (unsigned long)a2, a3);
        case SYS_getdents64:
            return silt_sys_getdents64((int)a1, (void*)(uintptr_t)a2, (unsigned int)a3);

        // Filesystem
        case SYS_openat:
            return silt_sys_openat((int)a1, (const char*)(uintptr_t)a2, (int)a3, (mode_t)a4);
        case SYS_fstat:
            return silt_sys_fstat((int)a1, (struct stat*)(uintptr_t)a2);
        case SYS_newfstatat:
            return silt_sys_newfstatat((int)a1, (const char*)(uintptr_t)a2,
                                       (struct stat*)(uintptr_t)a3, (int)a4);
        case SYS_faccessat:
        case SYS_faccessat2:
            return silt_sys_faccessat((int)a1, (const char*)(uintptr_t)a2, (int)a3, (int)a4);
        case SYS_mkdirat:
            return silt_sys_mkdirat((int)a1, (const char*)(uintptr_t)a2, (mode_t)a3);
        case SYS_unlinkat:
            return silt_sys_unlinkat((int)a1, (const char*)(uintptr_t)a2, (int)a3);
        case SYS_renameat:
            return silt_sys_renameat2((int)a1, (const char*)(uintptr_t)a2,
                                      (int)a3, (const char*)(uintptr_t)a4, 0);
        case SYS_renameat2:
            return silt_sys_renameat2((int)a1, (const char*)(uintptr_t)a2,
                                      (int)a3, (const char*)(uintptr_t)a4, (unsigned int)a5);
        case SYS_linkat:
            return silt_sys_linkat((int)a1, (const char*)(uintptr_t)a2,
                                   (int)a3, (const char*)(uintptr_t)a4, (int)a5);
        case SYS_symlinkat:
            return silt_sys_symlinkat((const char*)(uintptr_t)a1, (int)a2,
                                      (const char*)(uintptr_t)a3);
        case SYS_readlinkat:
            return silt_sys_readlinkat((int)a1, (const char*)(uintptr_t)a2,
                                       (char*)(uintptr_t)a3, (size_t)a4);
        case SYS_fchmod:
            return silt_sys_fchmod((int)a1, (mode_t)a2);
        case SYS_fchmodat:
            return silt_sys_fchmodat((int)a1, (const char*)(uintptr_t)a2, (mode_t)a3, (int)a4);
        case SYS_fchown:
            return silt_sys_fchown((int)a1, (uid_t)a2, (gid_t)a3);
        case SYS_fchownat:
            return silt_sys_fchownat((int)a1, (const char*)(uintptr_t)a2,
                                     (uid_t)a3, (gid_t)a4, (int)a5);
        case SYS_ftruncate:
            return silt_sys_ftruncate((int)a1, (off_t)a2);
        case SYS_truncate:
            return silt_sys_truncate((const char*)(uintptr_t)a1, (off_t)a2);
        case SYS_fallocate:
            return silt_sys_fallocate((int)a1, (int)a2, (off_t)a3, (off_t)a4);
        case SYS_fsync:
        case SYS_fdatasync:
            return silt_sys_fsync((int)a1);
        case SYS_sync:
            return 0;
        case SYS_fstatfs:
            return silt_sys_fstatfs((int)a1, (struct statfs*)(uintptr_t)a2);
        case SYS_statfs:
            return silt_sys_statfs((const char*)(uintptr_t)a1, (struct statfs*)(uintptr_t)a2);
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
        case SYS_flock:
            return silt_sys_flock((int)a1, (int)a2);
        case SYS_mknodat:
            return silt_sys_mknodat((int)a1, (const char*)(uintptr_t)a2,
                                    (mode_t)a3, (dev_t)a4);

        // Memory
        case SYS_mmap:
            return silt_sys_mmap((void*)(uintptr_t)a1, (size_t)a2, (int)a3,
                                 (int)a4, (int)a5, (off_t)a6);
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
        case SYS_ppoll:
            return silt_sys_ppoll((struct pollfd*)(uintptr_t)a1, (nfds_t)a2,
                                  (const struct timespec*)(uintptr_t)a3,
                                  (const sigset_t*)(uintptr_t)a4, (size_t)a5);
        case SYS_pselect6:
            return silt_sys_pselect6((int)a1, (void*)(uintptr_t)a2,
                                     (void*)(uintptr_t)a3, (void*)(uintptr_t)a4,
                                     (const struct timespec*)(uintptr_t)a5,
                                     (const void*)(uintptr_t)a6);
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
        case SYS_timerfd_settime:
            return silt_sys_timerfd_settime((int)a1, (int)a2,
                                            (const struct itimerspec*)(uintptr_t)a3,
                                            (struct itimerspec*)(uintptr_t)a4);
        case SYS_timerfd_gettime:
            return silt_sys_timerfd_gettime((int)a1,
                                            (struct itimerspec*)(uintptr_t)a2);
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
        case SYS_getgroups:
            return silt_sys_getgroups((int)a1, (gid_t*)(uintptr_t)a2);
        case SYS_setgroups:
            return silt_sys_setgroups((size_t)a1, (const gid_t*)(uintptr_t)a2);
        case SYS_setuid:
            return neva_setuid((uint32_t)a1) == NEVA_STATUS_OK ? 0 : -EPERM;
        case SYS_setgid:
            return neva_setgid((uint32_t)a1) == NEVA_STATUS_OK ? 0 : -EPERM;
        case SYS_setreuid:
            return silt_sys_setresuid((uid_t)a1, (uid_t)a2, (uid_t)-1);
        case SYS_setregid:
            return silt_sys_setresgid((gid_t)a1, (gid_t)a2, (gid_t)-1);
        case SYS_setresuid:
            return silt_sys_setresuid((uid_t)a1, (uid_t)a2, (uid_t)a3);
        case SYS_setresgid:
            return silt_sys_setresgid((gid_t)a1, (gid_t)a2, (gid_t)a3);
        case SYS_setpgid:
            return silt_sys_setpgid((pid_t)a1, (pid_t)a2);
        case SYS_getpgid:
            return silt_sys_getpgid((pid_t)a1);
        case SYS_setsid:
            return silt_sys_setsid();
        case SYS_getsid:
            return silt_sys_getsid((pid_t)a1);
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
        case SYS_tkill:
            return silt_sys_kill((pid_t)a1, (int)a2);
        case SYS_tgkill:
            return silt_sys_kill((pid_t)a2, (int)a3);
        case SYS_rt_sigaction:
            return silt_sys_rt_sigaction((int)a1, (const void*)(uintptr_t)a2,
                                         (void*)(uintptr_t)a3, (size_t)a4);
        case SYS_rt_sigprocmask:
            return silt_sys_rt_sigprocmask((int)a1, (const sigset_t*)(uintptr_t)a2,
                                           (sigset_t*)(uintptr_t)a3, (size_t)a4);
        case SYS_rt_sigsuspend:
            return silt_sys_rt_sigsuspend((const sigset_t*)(uintptr_t)a1, (size_t)a2);
        case SYS_set_tid_address:
            return (long)sys_set_tid_address((uintptr_t)a1);
        case SYS_set_robust_list:
            return 0;
        case SYS_futex:
            return silt_sys_futex((volatile int*)(uintptr_t)a1, (int)a2, (int)a3,
                                  (uintptr_t)a4, (volatile int*)(uintptr_t)a5,
                                  (int)a6);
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
        case SYS_clock_gettime:
            return silt_sys_clock_gettime((clockid_t)a1, (struct timespec*)(uintptr_t)a2);
        case SYS_clock_getres:
            return silt_sys_clock_getres((clockid_t)a1, (struct timespec*)(uintptr_t)a2);
        case SYS_clock_nanosleep:
            return silt_sys_clock_nanosleep((clockid_t)a1, (int)a2,
                                            (const struct timespec*)(uintptr_t)a3,
                                            (struct timespec*)(uintptr_t)a4);
        case SYS_nanosleep:
            return silt_sys_nanosleep((const struct timespec*)(uintptr_t)a1,
                                      (struct timespec*)(uintptr_t)a2);
        case SYS_gettimeofday:
            return silt_sys_gettimeofday((struct timeval*)(uintptr_t)a1,
                                         (void*)(uintptr_t)a2);
        case SYS_setitimer:
            return silt_sys_setitimer((int)a1, (const struct itimerval*)(uintptr_t)a2,
                                      (struct itimerval*)(uintptr_t)a3);
        case SYS_getrandom:
            return silt_sys_getrandom((void*)(uintptr_t)a1, (size_t)a2,
                                      (unsigned int)a3);
        case SYS_uname:
            return silt_sys_uname((struct utsname*)(uintptr_t)a1);
        case SYS_prlimit64:
            return silt_sys_prlimit64((pid_t)a1, (unsigned int)a2,
                                      (const void*)(uintptr_t)a3,
                                      (void*)(uintptr_t)a4);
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
