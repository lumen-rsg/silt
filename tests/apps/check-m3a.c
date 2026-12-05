#include "libneva.h"
#include "system.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int check_csprng(void) {
    NevaStartupHandleV1 sys;
    if (neva_startup_find("system", &sys) != NEVA_STATUS_OK) return 1;
    uint64_t status = sys_rpc(sys.handle, SYSTEM_RPC_ENTROPY_STATUS, 0, 0);
    if (!(status & NEVA_ENTROPY_STATUS_READY)) return 2;
    printf("csprng: ready=1 hw_rng=%d\n",
           (status & NEVA_ENTROPY_STATUS_HW_RNG) ? 1 : 0);

    uint8_t a[32], b[32], c[256];
    if (getentropy(a, 0) != 0) return 3;
    if (getentropy(a, sizeof(a)) != 0) return 4;
    if (getentropy(b, sizeof(b)) != 0) return 5;
    if (memcmp(a, b, sizeof(a)) == 0) return 6;
    if (getentropy(c, sizeof(c)) != 0) return 7;
    if (getentropy(c, 257) != -1 || errno != EIO) return 8;
    if (getentropy(NULL, 16) != -1 || errno != EFAULT) return 9;

    if (getrandom(a, sizeof(a), 0) != (ssize_t)sizeof(a)) return 10;
    if (getrandom(b, sizeof(b), GRND_NONBLOCK) != (ssize_t)sizeof(b)) return 11;
    if (memcmp(a, b, sizeof(a)) == 0) return 12;
    if (getrandom(a, sizeof(a), 0x80U) != -1 || errno != EINVAL) return 13;

    int ufd = open("/dev/urandom", O_RDONLY);
    int rfd = open("/dev/random", O_RDWR);
    int zfd = open("/dev/zero", O_RDWR);
    if (ufd < 0 || rfd < 0 || zfd < 0) return 14;

    struct stat st;
    if (fstat(ufd, &st) != 0 || !S_ISCHR(st.st_mode)) return 15;
    if (stat("/dev/urandom", &st) != 0 || !S_ISCHR(st.st_mode)) return 16;
    if (stat("/dev/zero", &st) != 0 || !S_ISCHR(st.st_mode)) return 17;

    if (read(ufd, a, sizeof(a)) != (ssize_t)sizeof(a)) return 18;
    if (read(rfd, b, sizeof(b)) != (ssize_t)sizeof(b)) return 19;
    if (memcmp(a, b, sizeof(a)) == 0) return 20;
    if (write(rfd, "seed", 4) != 4) return 21;

    memset(a, 0x5A, sizeof(a));
    if (read(zfd, a, sizeof(a)) != (ssize_t)sizeof(a)) return 22;
    for (size_t i = 0; i < sizeof(a); i++) {
        if (a[i] != 0) return 23;
    }
    if (write(zfd, "drop", 4) != 4) return 24;

    close(ufd);
    close(rfd);
    close(zfd);
    printf("M3A_CSPRNG: PASS\n");
    return 0;
}

static int check_poll_pipe(void) {
    int pfd[2];
    if (pipe(pfd) < 0) return 1;

    struct pollfd fds[3];
    fds[0] = (struct pollfd){ .fd = pfd[0], .events = POLLIN };
    fds[1] = (struct pollfd){ .fd = pfd[1], .events = POLLOUT };
    fds[2] = (struct pollfd){ .fd = -1, .events = POLLIN };
    if (poll(fds, 3, 0) != 1 || fds[0].revents != 0
        || !(fds[1].revents & POLLOUT) || fds[2].revents != 0) {
        return 2;
    }

    fds[0] = (struct pollfd){ .fd = pfd[0], .events = POLLIN };
    if (poll(fds, 1, 20) != 0 || fds[0].revents != 0) return 3;

    fds[0] = (struct pollfd){ .fd = 29, .events = POLLIN };
    if (poll(fds, 1, 0) != 1 || fds[0].revents != POLLNVAL) return 4;

    pid_t pid = fork();
    if (pid < 0) return 5;
    if (pid == 0) {
        close(pfd[0]);
        sys_sleep(30);
        if (write(pfd[1], "ping", 4) != 4) _exit(10);
        sys_sleep(20);
        close(pfd[1]);
        _exit(0);
    }

    close(pfd[1]);
    fds[0] = (struct pollfd){ .fd = pfd[0], .events = POLLIN };
    if (poll(fds, 1, 2000) != 1 || !(fds[0].revents & POLLIN)) return 6;
    char buf[8];
    if (read(pfd[0], buf, sizeof(buf)) != 4 || memcmp(buf, "ping", 4) != 0) return 7;

    fds[0] = (struct pollfd){ .fd = pfd[0], .events = POLLIN };
    if (poll(fds, 1, 2000) != 1 || !(fds[0].revents & POLLHUP)) return 8;
    close(pfd[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return 9;
    }

    int p2[2];
    if (pipe(p2) < 0) return 10;
    close(p2[0]);
    fds[0] = (struct pollfd){ .fd = p2[1], .events = POLLOUT };
    if (poll(fds, 1, 0) != 1 || !(fds[0].revents & POLLERR)) return 11;
    close(p2[1]);

    printf("M3A_POLL_PIPE: PASS\n");
    return 0;
}

static int check_poll_multi(void) {
    int p1[2], p2[2];
    if (pipe(p1) < 0 || pipe(p2) < 0) return 1;

    pid_t pid = fork();
    if (pid < 0) return 2;
    if (pid == 0) {
        close(p1[0]);
        close(p2[0]);
        sys_sleep(30);
        if (write(p2[1], "two", 3) != 3) _exit(11);
        sys_sleep(150);
        close(p1[1]);
        close(p2[1]);
        _exit(0);
    }

    close(p1[1]);
    close(p2[1]);

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(p1[0], &rfds);
    FD_SET(p2[0], &rfds);
    struct timeval tv0 = { .tv_sec = 0, .tv_usec = 0 };
    if (select((p1[0] > p2[0] ? p1[0] : p2[0]) + 1, &rfds, NULL, NULL, &tv0) != 0) {
        return 3;
    }

    FD_ZERO(&rfds);
    FD_SET(p1[0], &rfds);
    FD_SET(p2[0], &rfds);
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    int nfds = (p1[0] > p2[0] ? p1[0] : p2[0]) + 1;
    int rc = select(nfds, &rfds, NULL, NULL, &tv);
    if (rc != 1 || FD_ISSET(p1[0], &rfds) || !FD_ISSET(p2[0], &rfds)) return 4;

    char buf[8];
    if (read(p2[0], buf, sizeof(buf)) != 3 || memcmp(buf, "two", 3) != 0) return 5;

    FD_ZERO(&rfds);
    FD_SET(28, &rfds);
    if (select(29, &rfds, NULL, NULL, &tv0) != -1 || errno != EBADF) return 6;

    close(p1[0]);
    close(p2[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return 7;
    }
    printf("M3A_POLL_MULTI: PASS\n");
    return 0;
}

static int check_poll_pty(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0) return 1;
    const char* name = ptsname(master);
    if (!name) return 2;
    int slave = open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) return 3;

    struct pollfd pfds[2] = {
        { .fd = master, .events = POLLIN | POLLOUT },
        { .fd = slave, .events = POLLIN | POLLOUT },
    };
    if (poll(pfds, 2, 0) != 2 || !(pfds[0].revents & POLLOUT)
        || !(pfds[1].revents & POLLOUT)) {
        return 4;
    }

    if (write(slave, "out", 3) != 3) return 5;
    pfds[0] = (struct pollfd){ .fd = master, .events = POLLIN };
    if (poll(pfds, 1, 1000) != 1 || !(pfds[0].revents & POLLIN)) return 6;
    char buf[16];
    if (read(master, buf, 3) != 3 || memcmp(buf, "out", 3) != 0) return 7;

    if (write(master, "in\n", 3) != 3) return 8;
    pfds[0] = (struct pollfd){ .fd = slave, .events = POLLIN };
    if (poll(pfds, 1, 1000) != 1 || !(pfds[0].revents & POLLIN)) return 9;
    if (read(slave, buf, 3) != 3 || memcmp(buf, "in\n", 3) != 0) return 10;

    close(slave);
    pfds[0] = (struct pollfd){ .fd = master, .events = POLLIN };
    if (poll(pfds, 1, 1000) != 1 || !(pfds[0].revents & POLLHUP)) return 11;
    close(master);
    printf("M3A_POLL_PTY: PASS\n");
    return 0;
}

static int check_getpass(void) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) < 0 || unlockpt(master) < 0) return 1;
    const char* name = ptsname(master);
    if (!name) return 2;
    int slave = open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) return 3;

    int res_pipe[2];
    if (pipe(res_pipe) < 0) return 4;

    pid_t pid = fork();
    if (pid < 0) return 5;
    if (pid == 0) {
        close(master);
        close(res_pipe[0]);
        if (setsid() < 0) _exit(10);
        int ctty = open(name, O_RDWR);
        close(slave);
        if (ctty < 0) _exit(11);
        dup2(ctty, STDIN_FILENO);
        dup2(ctty, STDOUT_FILENO);
        dup2(ctty, STDERR_FILENO);
        if (ctty > STDERR_FILENO) close(ctty);
        char* pw = getpass("Pass: ");
        if (!pw || strcmp(pw, "s3cr3t") != 0) _exit(12);
        if (write(res_pipe[1], pw, strlen(pw)) != 6) _exit(13);
        close(res_pipe[1]);
        _exit(0);
    }

    close(slave);
    close(res_pipe[1]);

    // Wait for prompt, then send password
    char out[64];
    size_t out_len = 0;
    struct pollfd pfd = { .fd = master, .events = POLLIN };
    while (out_len < 6) {
        if (poll(&pfd, 1, 2000) != 1) break;
        ssize_t n = read(master, out + out_len, sizeof(out) - 1 - out_len);
        if (n <= 0) break;
        out_len += (size_t)n;
    }
    out[out_len] = '\0';
    if (strstr(out, "Pass: ") == NULL) return 6;

    if (write(master, "s3cr3t\n", 7) != 7) return 7;

    // Drain remainder of master output and verify secret was not echoed
    for (int i = 0; i < 10; i++) {
        if (poll(&pfd, 1, 50) <= 0) break;
        ssize_t n = read(master, out + out_len, sizeof(out) - 1 - out_len);
        if (n <= 0) break;
        out_len += (size_t)n;
    }
    out[out_len] = '\0';
    if (strstr(out, "s3cr3t") != NULL) return 8;

    char got[16] = { 0 };
    if (read(res_pipe[0], got, sizeof(got)) != 6 || strcmp(got, "s3cr3t") != 0) {
        return 9;
    }
    close(res_pipe[0]);
    close(master);

    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return 10;
    }
    printf("M3A_GETPASS: PASS\n");
    return 0;
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "all";
    int rc = 0;
    if (strcmp(mode, "csprng") == 0) rc = check_csprng();
    else if (strcmp(mode, "poll-pipe") == 0) rc = check_poll_pipe();
    else if (strcmp(mode, "poll-multi") == 0) rc = check_poll_multi();
    else if (strcmp(mode, "poll-pty") == 0) rc = check_poll_pty();
    else if (strcmp(mode, "getpass") == 0) rc = check_getpass();
    else if (strcmp(mode, "all") == 0) {
        if ((rc = check_csprng()) != 0) return rc;
        if ((rc = check_poll_pipe()) != 0) return rc + 20;
        if ((rc = check_poll_multi()) != 0) return rc + 40;
        if ((rc = check_poll_pty()) != 0) return rc + 60;
        if ((rc = check_getpass()) != 0) return rc + 80;
        printf("M3A_ALL: PASS\n");
    } else {
        fprintf(stderr, "unknown mode: %s\n", mode);
        return 1;
    }
    return rc;
}
