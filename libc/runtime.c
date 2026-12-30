#include "libneva.h"
#include "silt_internal.h"
#include "env-helpers.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/termios.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#define SILT_ENVIRONMENT_MAX 64U

static int g_errno;
static char* g_environment[SILT_ENVIRONMENT_MAX + 1U];
// The exec handoff page is DONTFORK; environment pointers must outlive it.
static char g_environment_strings[SILT_EXEC_STRING_BYTES];
char** environ = g_environment;
static char** g_heap_environ;
static size_t g_heap_environ_cap;
static mode_t g_umask = 022;

void silt_environment_exec_restore(const SiltExecInfoV3* info) {
    environ = g_environment;
    for (size_t index = 0; index <= SILT_ENVIRONMENT_MAX; index++) {
        g_environment[index] = NULL;
    }
    if (!info || info->environment_count > SILT_ENVIRONMENT_MAX
        || info->string_bytes > SILT_EXEC_STRING_BYTES) {
        return;
    }
    for (uint16_t index = 0; index < info->environment_count; index++) {
        uint16_t offset = info->environment[index].offset;
        uint16_t length = info->environment[index].length;
        if (offset > info->string_bytes || length >= info->string_bytes - offset
            || info->strings[offset + length] != '\0') {
            return;
        }
    }
    memcpy(g_environment_strings, info->strings, info->string_bytes);
    for (uint16_t index = 0; index < info->environment_count; index++) {
        g_environment[index] = &g_environment_strings[info->environment[index].offset];
    }
}

int* __errno(void) {
    return &g_errno;
}

int* __errno_location(void) {
    return &g_errno;
}

long syscall(long number, ...) {
    (void)number;
    errno = ENOSYS;
    return -1;
}

void _exit(int status) {
    silt_descriptors_process_exit();
    sys_exit(status);
}

pid_t getpid(void) {
    return (pid_t)sys_getpid();
}

uid_t getuid(void) {
    return (uid_t)neva_getuid();
}

uid_t geteuid(void) {
    return (uid_t)neva_geteuid();
}

gid_t getgid(void) {
    return (gid_t)neva_getgid();
}

gid_t getegid(void) {
    return (gid_t)neva_getegid();
}

int getgroups(int capacity, gid_t groups[]) {
    if (capacity < 0 || (capacity > 0 && !groups)) {
        errno = EINVAL;
        return -1;
    }
    uint16_t compact[16];
    int count = neva_getgroups(compact, capacity > 16 ? 16 : capacity);
    if (count < 0) {
        errno = EINVAL;
        return -1;
    }
    for (int index = 0; index < count; index++) groups[index] = compact[index];
    return count;
}

int setgroups(int ngroups, const gid_t* grouplist) {
    if (ngroups < 0 || (ngroups > 0 && !grouplist)) {
        errno = EINVAL;
        return -1;
    }
    uint16_t compact[16];
    int count = neva_getgroups(compact, 16);
    if (count >= 0 && ngroups == count) {
        int same = 1;
        for (int index = 0; index < count; index++) {
            if (grouplist[index] != (gid_t)compact[index]) {
                same = 0;
                break;
            }
        }
        if (same) return 0;
    }
    errno = EPERM;
    return -1;
}

int chroot(const char* path) {
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    errno = (geteuid() == 0) ? ENOSYS : EPERM;
    return -1;
}

char* getenv(const char* name) {
    return silt_getenv_impl(environ, name);
}

char* secure_getenv(const char* name) {
    if (getuid() != geteuid() || getgid() != getegid()) return NULL;
    return getenv(name);
}

int putenv(char* assignment) {
    return silt_putenv_impl(&environ, &g_heap_environ, &g_heap_environ_cap, assignment);
}

int setenv(const char* name, const char* value, int overwrite) {
    return silt_setenv_impl(&environ, &g_heap_environ, &g_heap_environ_cap,
                            name, value, overwrite);
}

int unsetenv(const char* name) {
    return silt_unsetenv_impl(&environ, g_environment, &g_heap_environ,
                              &g_heap_environ_cap, name);
}

char* setlocale(int category, const char* locale) {
    static char c_locale[] = "C";
    (void)category;
    if (!locale || locale[0] == '\0' || strcmp(locale, "C") == 0
        || strcmp(locale, "POSIX") == 0) {
        return c_locale;
    }
    return NULL;
}

sighandler_t signal(int signal_number, sighandler_t handler) {
    sighandler_t previous = sys_signal_action(signal_number, handler, 0, 1, NULL);
    if (previous == SIG_ERR) errno = EINVAL;
    return previous;
}

int sigaction(int signal_number, const struct sigaction* action,
              struct sigaction* previous) {
    if (signal_number <= 0 || signal_number >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    if (action && action->sa_flags != 0) {
        errno = ENOTSUP;
        return -1;
    }
    uint32_t old_mask = 0;
    sighandler_t prior = sys_signal_action(signal_number,
        action ? action->sa_handler : SIG_DFL,
        action ? (uint32_t)action->sa_mask : 0, action != NULL, &old_mask);
    if (prior == SIG_ERR) {
        errno = EINVAL;
        return -1;
    }
    if (previous) {
        previous->sa_handler = prior;
        previous->sa_mask = old_mask;
        previous->sa_flags = 0;
    }
    return 0;
}

int sigemptyset(sigset_t* set) {
    if (!set) {
        errno = EINVAL;
        return -1;
    }
    *set = 0;
    return 0;
}

int sigfillset(sigset_t* set) {
    if (!set) {
        errno = EINVAL;
        return -1;
    }
    *set = (sigset_t)((1ULL << NSIG) - 1ULL);
    return 0;
}

int sigaddset(sigset_t* set, int signal_number) {
    if (!set || signal_number <= 0 || signal_number >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    *set |= (sigset_t)(1UL << signal_number);
    return 0;
}

int sigdelset(sigset_t* set, int signal_number) {
    if (!set || signal_number <= 0 || signal_number >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    *set &= (sigset_t)~(1UL << signal_number);
    return 0;
}

int sigismember(const sigset_t* set, int signal_number) {
    if (!set || signal_number <= 0 || signal_number >= NSIG) {
        errno = EINVAL;
        return -1;
    }
    return (*set & (sigset_t)(1UL << signal_number)) != 0;
}

int sigprocmask(int operation, const sigset_t* set, sigset_t* previous) {
    if (set && operation != SIG_SETMASK && operation != SIG_BLOCK
        && operation != SIG_UNBLOCK) {
        errno = EINVAL;
        return -1;
    }
    uint64_t old = sys_signal_mask(set ? (uint32_t)operation : 3,
        set ? (uint32_t)*set : 0);
    if (old == UINT64_MAX) { errno = EINVAL; return -1; }
    if (previous) *previous = (sigset_t)old;
    return 0;
}

int sigsuspend(const sigset_t* mask) {
    if (!mask) { errno = EFAULT; return -1; }
    NevaStatus result = sys_signal_suspend((uint32_t)*mask);
    errno = result == NEVA_STATUS_INTERRUPTED ? EINTR : EINVAL;
    return -1;
}

int raise(int signal_number) {
    return kill(getpid(), signal_number);
}

char* strerror(int error) {
    switch (error) {
        case 0: return "success";
        case EACCES: return "permission denied";
        case EBADF: return "bad file descriptor";
        case EFAULT: return "bad address";
        case EINVAL: return "invalid argument";
        case EEXIST: return "already exists";
        case EISDIR: return "is a directory";
        case ENOTDIR: return "not a directory";
        case ENOTEMPTY: return "directory not empty";
        case ENAMETOOLONG: return "name too long";
        case EIO: return "I/O error";
        case ENOENT: return "not found";
        case EMFILE: return "Too many open files";
        case ENFILE: return "Too many open files in system";
        case ENOMEM: return "out of memory";
        case ENOSYS: return "not implemented";
        case ERANGE: return "out of range";
        case ESRCH: return "no such process";
        default: return "unknown error";
    }
}

char* strsignal(int signal_number) {
    switch (signal_number) {
        case SIGILL: return "Illegal instruction";
        case SIGBUS: return "Bus error";
        case SIGSEGV: return "Segmentation fault";
        case SIGINT: return "Interrupt";
        case SIGKILL: return "Killed";
        case SIGTERM: return "Terminated";
        case SIGSTOP: return "Stopped";
        case SIGTSTP: return "Stopped";
        case SIGTTIN: return "Stopped (tty input)";
        case SIGTTOU: return "Stopped (tty output)";
        case SIGWINCH: return "Window changed";
        default: return "Signal";
    }
}

uint16_t silt_creation_mask(void) { return (uint16_t)g_umask; }

mode_t umask(mode_t mask) {
    mode_t previous = g_umask;
    g_umask = mask & 0777;
    return previous;
}

size_t mbrlen(const char* string, size_t size, mbstate_t* state) {
    return mbrtowc(NULL, string, size, state);
}

int mbsinit(const mbstate_t* state) {
    (void)state;
    return 1;
}

size_t mbrtowc(wchar_t* output, const char* string, size_t size,
               mbstate_t* state) {
    (void)state;
    if (!string) return 0;
    if (size == 0) return (size_t)-2;
    unsigned char byte = (unsigned char)string[0];
    if (byte > 0x7fU) {
        errno = EILSEQ;
        return (size_t)-1;
    }
    if (output) *output = byte;
    return byte == 0 ? 0 : 1;
}

size_t mbsrtowcs(wchar_t* destination, const char** source, size_t capacity,
                 mbstate_t* state) {
    (void)state;
    if (!source || !*source) return 0;
    size_t length = 0;
    while ((*source)[length]) {
        if ((unsigned char)(*source)[length] > 0x7fU) {
            errno = EILSEQ;
            return (size_t)-1;
        }
        if (destination && length < capacity) destination[length] = (*source)[length];
        length++;
        if (destination && length == capacity) return length;
    }
    if (destination) {
        destination[length] = 0;
        *source = NULL;
    }
    return length;
}

wchar_t* wcschr(const wchar_t* string, wchar_t character) {
    do {
        if (*string == character) return (wchar_t*)string;
    } while (*string++ != 0);
    return NULL;
}

wctype_t wctype(const char* property) {
    if (strcmp(property, "blank") == 0) return 1;
    if (strcmp(property, "space") == 0) return 2;
    return 0;
}

int iswctype(wint_t character, wctype_t property) {
    if (property == 1) return character == ' ' || character == '\t';
    if (property == 2) return character == ' ' || (character >= '\t' && character <= '\r');
    return 0;
}

int iswblank(wint_t character) {
    return character == ' ' || character == '\t';
}

int iswspace(wint_t character) {
    return character == ' ' || (character >= '\t' && character <= '\r');
}

int getpagesize(void) { return 4096; }

int gethostname(char* name, size_t length) {
    if (!name) {
        errno = EFAULT;
        return -1;
    }
    const char* host = "silt";
    size_t n = strlen(host);
    if (length == 0 || n >= length) {
        if (length > 0) {
            memcpy(name, host, length - 1U);
            name[length - 1U] = '\0';
        }
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(name, host, n + 1U);
    return 0;
}

int __locale_mb_cur_max(void) { return 1; }

void __assert_func(const char* file, int line, const char* func, const char* expr) {
    (void)file;
    (void)line;
    (void)func;
    (void)expr;
    abort();
}

int uname(struct utsname* buf) {
    if (!buf) {
        errno = EFAULT;
        return -1;
    }
    memset(buf, 0, sizeof(*buf));
    strcpy(buf->sysname, "Neva");
    strcpy(buf->nodename, "silt");
    strcpy(buf->release, "0.1");
    strcpy(buf->version, "Silt OS");
#ifdef __mips__
    strcpy(buf->machine, "mips32");
#else
    strcpy(buf->machine, "aarch64");
#endif
    return 0;
}

int setuid(uid_t uid) {
    if (uid == getuid()) return 0;
    errno = EPERM;
    return -1;
}

int seteuid(uid_t uid) {
    if (uid == geteuid() || uid == getuid()) return 0;
    errno = EPERM;
    return -1;
}

int setgid(gid_t gid) {
    if (gid == getgid()) return 0;
    errno = EPERM;
    return -1;
}

int setegid(gid_t gid) {
    if (gid == getegid() || gid == getgid()) return 0;
    errno = EPERM;
    return -1;
}

#define SILT_PTHREAD_KEY_MAX 32U

typedef unsigned int silt_pthread_key_t;

static void* g_pthread_key_values[SILT_PTHREAD_KEY_MAX];
static uint8_t g_pthread_key_used[SILT_PTHREAD_KEY_MAX];

int pthread_key_create(silt_pthread_key_t* key, void (*destructor)(void*)) {
    (void)destructor;
    if (!key) return EINVAL;
    for (unsigned int i = 1U; i < SILT_PTHREAD_KEY_MAX; i++) {
        if (!g_pthread_key_used[i]) {
            g_pthread_key_used[i] = 1U;
            g_pthread_key_values[i] = NULL;
            *key = (silt_pthread_key_t)i;
            return 0;
        }
    }
    return EAGAIN;
}

int pthread_key_delete(silt_pthread_key_t key) {
    if ((unsigned int)key == 0U || (unsigned int)key >= SILT_PTHREAD_KEY_MAX
        || !g_pthread_key_used[key]) {
        return EINVAL;
    }
    g_pthread_key_used[key] = 0U;
    g_pthread_key_values[key] = NULL;
    return 0;
}

void* pthread_getspecific(silt_pthread_key_t key) {
    if ((unsigned int)key == 0U || (unsigned int)key >= SILT_PTHREAD_KEY_MAX
        || !g_pthread_key_used[key]) {
        return NULL;
    }
    return g_pthread_key_values[key];
}

int pthread_setspecific(silt_pthread_key_t key, const void* value) {
    if ((unsigned int)key == 0U || (unsigned int)key >= SILT_PTHREAD_KEY_MAX
        || !g_pthread_key_used[key]) {
        return EINVAL;
    }
    g_pthread_key_values[key] = (void*)(uintptr_t)value;
    return 0;
}
