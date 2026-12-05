#include <errno.h>
#include <limits.h>
#include <sys/uio.h>
#include <unistd.h>

static int validate_iov(const struct iovec* iov, int iovcnt) {
    if (iovcnt < 0 || (iovcnt > 0 && !iov)) {
        errno = EINVAL;
        return -1;
    }
    size_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len > (size_t)LONG_MAX - total) {
            errno = EINVAL;
            return -1;
        }
        total += iov[i].iov_len;
    }
    return 0;
}

ssize_t readv(int fd, const struct iovec* iov, int iovcnt) {
    if (validate_iov(iov, iovcnt) < 0) return -1;
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) continue;
        ssize_t got = read(fd, iov[i].iov_base, iov[i].iov_len);
        if (got < 0) return total > 0 ? total : -1;
        total += got;
        if ((size_t)got < iov[i].iov_len) break;
    }
    return total;
}

ssize_t writev(int fd, const struct iovec* iov, int iovcnt) {
    if (validate_iov(iov, iovcnt) < 0) return -1;
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) continue;
        ssize_t put = write(fd, iov[i].iov_base, iov[i].iov_len);
        if (put < 0) return total > 0 ? total : -1;
        total += put;
        if ((size_t)put < iov[i].iov_len) break;
    }
    return total;
}
