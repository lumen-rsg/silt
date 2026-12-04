#include "libneva.h"
#include "random-helpers.h"
#include "system.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

static int fill_system_entropy(uint8_t* buffer, size_t length) {
    NevaStartupHandleV1 record;
    if (neva_startup_find("system", &record) != NEVA_STATUS_OK) {
        errno = ENOSYS;
        return -1;
    }
    size_t done = 0;
    while (done < length) {
        size_t chunk = length - done;
        if (chunk > NEVA_SYSTEM_ENTROPY_MAX) chunk = NEVA_SYSTEM_ENTROPY_MAX;
        int64_t filled = (int64_t)sys_rpc(
            record.handle, SYSTEM_RPC_ENTROPY,
            (uint64_t)(uintptr_t)(buffer + done), (uint64_t)chunk);
        if (filled <= 0 || (size_t)filled > chunk) {
            errno = EIO;
            return -1;
        }
        done += (size_t)filled;
    }
    return 0;
}

ssize_t getrandom(void* buffer, size_t length, unsigned int flags) {
    if (flags & ~(GRND_NONBLOCK | GRND_RANDOM)) {
        errno = EINVAL;
        return -1;
    }
    if (length == 0) return 0;
    if (!buffer) {
        errno = EFAULT;
        return -1;
    }
    const size_t max_ssize = (size_t)((~(size_t)0) >> 1);
    size_t bounded = length > max_ssize ? max_ssize : length;
    if (fill_system_entropy((uint8_t*)buffer, bounded) < 0) return -1;
    return (ssize_t)bounded;
}

int getentropy(void* buffer, size_t length) {
    if (length > 256U) {
        errno = EIO;
        return -1;
    }
    if (length == 0) return 0;
    if (!buffer) {
        errno = EFAULT;
        return -1;
    }
    uint8_t* out = (uint8_t*)buffer;
    size_t done = 0;
    while (done < length) {
        ssize_t n = getrandom(out + done, length - done, 0);
        if (n < 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

int mkostemp(char* template_path, int flags) {
    char* suffix = silt_validate_mktemp_template(template_path);
    if (!suffix) return -1;
    int open_flags = O_RDWR | O_CREAT | O_EXCL | (flags & O_CLOEXEC);
    for (unsigned int attempt = 0; attempt < 1000U; attempt++) {
        uint8_t bytes[6];
        if (getrandom(bytes, sizeof(bytes), GRND_NONBLOCK) != (ssize_t)sizeof(bytes)) {
            return -1;
        }
        silt_fill_base62_suffix(suffix, bytes);
        int fd = open(template_path, open_flags, S_IRUSR | S_IWUSR);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -1;
    }
    errno = EEXIST;
    return -1;
}

int mkstemp(char* template_path) {
    return mkostemp(template_path, 0);
}

char* mkdtemp(char* template_path) {
    char* suffix = silt_validate_mktemp_template(template_path);
    if (!suffix) return NULL;
    for (unsigned int attempt = 0; attempt < 1000U; attempt++) {
        uint8_t bytes[6];
        if (getrandom(bytes, sizeof(bytes), GRND_NONBLOCK) != (ssize_t)sizeof(bytes)) {
            return NULL;
        }
        silt_fill_base62_suffix(suffix, bytes);
        if (mkdir(template_path, S_IRUSR | S_IWUSR | S_IXUSR) == 0) return template_path;
        if (errno != EEXIST) return NULL;
    }
    errno = EEXIST;
    return NULL;
}
