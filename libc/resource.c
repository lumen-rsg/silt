#include <errno.h>
#include <sys/resource.h>

int getrlimit(int resource, struct rlimit* rlim) {
    if (!rlim) {
        errno = EFAULT;
        return -1;
    }
    switch (resource) {
        case RLIMIT_NOFILE:
            rlim->rlim_cur = 128;
            rlim->rlim_max = 128;
            return 0;
        case RLIMIT_CORE:
            rlim->rlim_cur = 0;
            rlim->rlim_max = 0;
            return 0;
        case RLIMIT_STACK:
            rlim->rlim_cur = 1024U * 1024U;
            rlim->rlim_max = 1024U * 1024U;
            return 0;
        case RLIMIT_CPU:
        case RLIMIT_FSIZE:
        case RLIMIT_DATA:
        case RLIMIT_RSS:
        case RLIMIT_NPROC:
        case RLIMIT_MEMLOCK:
        case RLIMIT_AS:
            rlim->rlim_cur = RLIM_INFINITY;
            rlim->rlim_max = RLIM_INFINITY;
            return 0;
        default:
            errno = EINVAL;
            return -1;
    }
}

int setrlimit(int resource, const struct rlimit* rlim) {
    if (!rlim) {
        errno = EFAULT;
        return -1;
    }
    if (rlim->rlim_cur > rlim->rlim_max) {
        errno = EINVAL;
        return -1;
    }
    switch (resource) {
        case RLIMIT_CPU:
        case RLIMIT_FSIZE:
        case RLIMIT_DATA:
        case RLIMIT_STACK:
        case RLIMIT_CORE:
        case RLIMIT_RSS:
        case RLIMIT_NPROC:
        case RLIMIT_NOFILE:
        case RLIMIT_MEMLOCK:
        case RLIMIT_AS:
            return 0;
        default:
            errno = EINVAL;
            return -1;
    }
}

int getdtablesize(void) {
    return 128;
}
