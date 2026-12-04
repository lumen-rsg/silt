#include "silt-text.h"
#include "../../vendor/coreutils-9.11/src/iopoll.h"

// Proactive peer-close detection while blocked on stdin awaits Silt's
// poll/select milestone. Write errors (including EPIPE) are still handled
// synchronously by write_wait().
int iopoll(int fdin, int fdout, bool block) {
    (void)fdin;
    (void)fdout;
    (void)block;
    return 0;
}

bool iopoll_input_ok(int fdin) {
    (void)fdin;
    return false;
}

bool iopoll_output_ok(int fdout) {
    (void)fdout;
    return false;
}

bool close_wait(int fd) {
    return close(fd) == 0;
}

bool write_wait(int fd, void const* buffer, size_t size) {
    const unsigned char* cursor = buffer;
    size_t remaining = size;
    while (remaining > 0) {
        ssize_t written = write(fd, cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (written == 0) {
            errno = EIO;
            return false;
        }
        cursor += (size_t)written;
        remaining -= (size_t)written;
    }
    return true;
}
