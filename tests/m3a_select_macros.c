#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <sys/select.h>

int main(void) {
    fd_set set;
    FD_ZERO(&set);
    for (int fd = 0; fd < FD_SETSIZE; fd++) {
        assert(!FD_ISSET(fd, &set));
    }

    static const int probe_fds[] = { 0, 1, 31, 32, 63 };
    for (size_t i = 0; i < sizeof(probe_fds) / sizeof(probe_fds[0]); i++) {
        int fd = probe_fds[i];
        FD_SET(fd, &set);
        assert(FD_ISSET(fd, &set));
    }
    assert(!FD_ISSET(2, &set));

    FD_CLR(31, &set);
    assert(!FD_ISSET(31, &set));
    assert(FD_ISSET(32, &set));

    FD_CLR(32, &set);
    assert(!FD_ISSET(32, &set));

    assert(POLLIN != 0 && POLLOUT != 0 && POLLERR != 0 && POLLHUP != 0 && POLLNVAL != 0);
    puts("m3a_select_macros: PASS");
    return 0;
}
