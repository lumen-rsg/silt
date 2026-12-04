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

static uint64_t g_silt_random_seq = 0;

static uint64_t silt_entropy_seed(void) {
    uint64_t seq = ++g_silt_random_seq;
    uint64_t seed = (seq * 0x9e3779b97f4a7c15ULL) ^ ((uint64_t)getpid() << 32);
    NevaStartupHandleV1 record;
    if (neva_startup_find("system", &record) == NEVA_STATUS_OK) {
        uint64_t r = sys_rpc(record.handle, SYSTEM_RPC_RANDOM, 0, 0);
        uint64_t t = sys_rpc(record.handle, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
        if (r != (uint64_t)-1) seed ^= r;
        if (t != (uint64_t)-1) seed ^= (t << 17) | (t >> 47);
    }
    return seed;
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
    // Non-cryptographic interim entropy source (SYSTEM_RPC_RANDOM + counter ticks
    // + PID + sequence counter, whitened via splitmix64) for temp names/nonces.
    // M3 replaces this with VirtIO-RNG + ChaCha20/HMAC-DRBG before OpenSSH.
    const size_t max_ssize = (size_t)((~(size_t)0) >> 1);
    size_t bounded = length > max_ssize ? max_ssize : length;
    silt_fill_whitened_bytes((uint8_t*)buffer, bounded, silt_entropy_seed());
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
