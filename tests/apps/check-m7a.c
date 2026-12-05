#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "M7A CHECK FAILED (%s:%d): %s (errno=%d)\n",        \
                    __FILE__, __LINE__, #cond, errno);                           \
            return 1;                                                            \
        }                                                                        \
    } while (0)

static int wait_child_ok(pid_t pid) {
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    return 0;
}

static int test_shm(void) {
    int fd = memfd_create("m7a-memfd", MFD_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(ftruncate(fd, 4096) == 0);

    struct stat st;
    memset(&st, 0, sizeof(st));
    CHECK(fstat(fd, &st) == 0);
    CHECK(st.st_size == 4096);

    char* map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    strcpy(map, "M7A_MEMFD_PARENT");

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        char* cmap = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (cmap == MAP_FAILED) _exit(10);
        if (strcmp(cmap, "M7A_MEMFD_PARENT") != 0) _exit(11);
        strcpy(cmap, "M7A_MEMFD_CHILD");
        (void)munmap(cmap, 4096);
        (void)close(fd);
        _exit(0);
    }

    CHECK(wait_child_ok(pid) == 0);
    CHECK(strcmp(map, "M7A_MEMFD_CHILD") == 0);
    CHECK(munmap(map, 4096) == 0);
    CHECK(close(fd) == 0);

    (void)shm_unlink("/m7a_shm_test");
    int sfd = shm_open("/m7a_shm_test", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(sfd >= 0);
    CHECK(ftruncate(sfd, 4096) == 0);
    uint32_t* smap = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    CHECK(smap != MAP_FAILED);
    smap[0] = 0x5a5a5a5aU;
    CHECK(munmap(smap, 4096) == 0);
    CHECK(close(sfd) == 0);

    int sfd2 = shm_open("/m7a_shm_test", O_RDONLY, 0);
    CHECK(sfd2 >= 0);
    const uint32_t* smap2 = mmap(NULL, 4096, PROT_READ, MAP_SHARED, sfd2, 0);
    CHECK(smap2 != MAP_FAILED);
    CHECK(smap2[0] == 0x5a5a5a5aU);
    CHECK(munmap((void*)(uintptr_t)smap2, 4096) == 0);
    CHECK(close(sfd2) == 0);
    CHECK(shm_unlink("/m7a_shm_test") == 0);

    errno = 0;
    CHECK(shm_open("/m7a_shm_test", O_RDONLY, 0) == -1);
    CHECK(errno == ENOENT);

    printf("M7A_SHM: PASS\n");
    return 0;
}

static int send_fd_with_tag(int sock, int fd_to_send, const char tag[4]) {
    char buf[4];
    memcpy(buf, tag, 4);
    struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };

    union {
        struct cmsghdr hdr;
        uint8_t raw[CMSG_SPACE(sizeof(int))];
    } cmsg_buf;
    memset(&cmsg_buf, 0, sizeof(cmsg_buf));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.raw;
    msg.msg_controllen = sizeof(cmsg_buf.raw);

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    CHECK(cmsg != NULL);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));

    ssize_t n = sendmsg(sock, &msg, 0);
    CHECK(n == 4);
    return 0;
}

static int recv_fd_with_tag(int sock, int* fd_out, char tag_out[4], int flags) {
    struct iovec iov = { .iov_base = tag_out, .iov_len = 4 };
    union {
        struct cmsghdr hdr;
        uint8_t raw[CMSG_SPACE(sizeof(int))];
    } cmsg_buf;
    memset(&cmsg_buf, 0, sizeof(cmsg_buf));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.raw;
    msg.msg_controllen = sizeof(cmsg_buf.raw);

    ssize_t n = recvmsg(sock, &msg, flags);
    CHECK(n == 4);

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    CHECK(cmsg != NULL);
    CHECK(cmsg->cmsg_level == SOL_SOCKET);
    CHECK(cmsg->cmsg_type == SCM_RIGHTS);
    CHECK(cmsg->cmsg_len >= CMSG_LEN(sizeof(int)));
    memcpy(fd_out, CMSG_DATA(cmsg), sizeof(int));
    CHECK(*fd_out >= 0);
    return 0;
}

static int test_unix_sockets_and_scm_rights(void) {
    const char* sock_path = "/tmp/m7a_srv.sock";
    (void)unlink(sock_path);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, sock_path);

    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(probe >= 0);
    errno = 0;
    CHECK(connect(probe, (const struct sockaddr*)&addr, sizeof(addr)) == -1);
    CHECK(errno == ENOENT || errno == ECONNREFUSED);
    CHECK(close(probe) == 0);

    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(srv >= 0);
    CHECK(bind(srv, (const struct sockaddr*)&addr, sizeof(addr)) == 0);

    int dup_srv = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(dup_srv >= 0);
    errno = 0;
    CHECK(bind(dup_srv, (const struct sockaddr*)&addr, sizeof(addr)) == -1);
    CHECK(errno == EADDRINUSE);
    CHECK(close(dup_srv) == 0);

    CHECK(listen(srv, 4) == 0);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        (void)close(srv);
        int mfd = memfd_create("m7a-cmsg", 0);
        if (mfd < 0) _exit(20);
        if (ftruncate(mfd, 4096) != 0) _exit(21);
        char* cmap = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        if (cmap == MAP_FAILED) _exit(22);
        strcpy(cmap, "CLIENT_TO_SERVER");

        int cli = socket(AF_UNIX, SOCK_STREAM, 0);
        if (cli < 0) _exit(23);
        if (connect(cli, (const struct sockaddr*)&addr, sizeof(addr)) != 0) _exit(24);
        if (send_fd_with_tag(cli, mfd, "PING") != 0) _exit(25);

        char reply[4];
        if (recv(cli, reply, sizeof(reply), 0) != 4) _exit(26);
        if (memcmp(reply, "PONG", 4) != 0) _exit(27);
        if (strcmp(cmap, "SERVER_TO_CLIENT") != 0) _exit(28);

        (void)munmap(cmap, 4096);
        (void)close(mfd);
        (void)close(cli);
        _exit(0);
    }

    int acc = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
    CHECK(acc >= 0);

    int passed_fd = -1;
    char tag[4];
    CHECK(recv_fd_with_tag(acc, &passed_fd, tag, MSG_CMSG_CLOEXEC) == 0);
    CHECK(memcmp(tag, "PING", 4) == 0);

    char* smap = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, passed_fd, 0);
    CHECK(smap != MAP_FAILED);
    CHECK(strcmp(smap, "CLIENT_TO_SERVER") == 0);
    strcpy(smap, "SERVER_TO_CLIENT");
    CHECK(munmap(smap, 4096) == 0);
    CHECK(close(passed_fd) == 0);

    CHECK(send(acc, "PONG", 4, 0) == 4);
    CHECK(close(acc) == 0);
    CHECK(close(srv) == 0);
    CHECK(wait_child_ok(pid) == 0);
    CHECK(unlink(sock_path) == 0);

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int pfd[2];
    CHECK(pipe(pfd) == 0);
    CHECK(send_fd_with_tag(sv[0], pfd[1], "PIPE") == 0);
    CHECK(close(pfd[1]) == 0);

    int rx_pipe = -1;
    char ptag[4];
    CHECK(recv_fd_with_tag(sv[1], &rx_pipe, ptag, 0) == 0);
    CHECK(memcmp(ptag, "PIPE", 4) == 0);
    CHECK(write(rx_pipe, "OK", 2) == 2);
    char pbuf[2];
    CHECK(read(pfd[0], pbuf, 2) == 2);
    CHECK(memcmp(pbuf, "OK", 2) == 0);
    CHECK(close(rx_pipe) == 0);
    CHECK(close(pfd[0]) == 0);
    CHECK(close(sv[0]) == 0);
    CHECK(close(sv[1]) == 0);

    printf("M7A_UNIX_SCM: PASS\n");
    return 0;
}

static int test_eventfd(void) {
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(efd >= 0);

    uint64_t val = 0;
    errno = 0;
    CHECK(read(efd, &val, sizeof(val)) == -1);
    CHECK(errno == EAGAIN);

    uint64_t add = 5;
    CHECK(write(efd, &add, sizeof(add)) == sizeof(add));
    add = 3;
    CHECK(write(efd, &add, sizeof(add)) == sizeof(add));
    CHECK(read(efd, &val, sizeof(val)) == sizeof(val));
    CHECK(val == 8);

    errno = 0;
    CHECK(read(efd, &val, sizeof(val)) == -1);
    CHECK(errno == EAGAIN);
    CHECK(close(efd) == 0);

    int sfd = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    CHECK(sfd >= 0);
    add = 3;
    CHECK(write(sfd, &add, sizeof(add)) == sizeof(add));
    for (int i = 0; i < 3; i++) {
        CHECK(read(sfd, &val, sizeof(val)) == sizeof(val));
        CHECK(val == 1);
    }
    errno = 0;
    CHECK(read(sfd, &val, sizeof(val)) == -1);
    CHECK(errno == EAGAIN);
    CHECK(close(sfd) == 0);

    int bfd = eventfd(0, 0);
    CHECK(bfd >= 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 15000000L };
        (void)nanosleep(&ts, NULL);
        uint64_t one = 1;
        if (write(bfd, &one, sizeof(one)) != sizeof(one)) _exit(30);
        (void)close(bfd);
        _exit(0);
    }
    CHECK(read(bfd, &val, sizeof(val)) == sizeof(val));
    CHECK(val == 1);
    CHECK(wait_child_ok(pid) == 0);
    CHECK(close(bfd) == 0);

    printf("M7A_EVENTFD: PASS\n");
    return 0;
}

static int test_timerfd_and_epoll(void) {
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(tfd >= 0);

    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(efd >= 0);

    int pfd[2];
    CHECK(pipe(pfd) == 0);

    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.u32 = 101;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev) == 0);

    ev.events = EPOLLIN;
    ev.data.u32 = 102;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) == 0);

    ev.events = EPOLLIN;
    ev.data.u32 = 103;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pfd[0], &ev) == 0);

    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 20000000L;
    CHECK(timerfd_settime(tfd, 0, &its, NULL) == 0);

    struct epoll_event events[4];
    int n = epoll_wait(ep, events, 4, 2000);
    CHECK(n == 1);
    CHECK(events[0].data.u32 == 101);
    CHECK((events[0].events & EPOLLIN) != 0);

    uint64_t exp = 0;
    CHECK(read(tfd, &exp, sizeof(exp)) == sizeof(exp));
    CHECK(exp >= 1);

    // Re-arm timer while EPOLLONESHOT is still disabled -> epoll_wait(0) sees 0.
    its.it_value.tv_nsec = 5000000L;
    CHECK(timerfd_settime(tfd, 0, &its, NULL) == 0);
    struct timespec sleep_ts = { .tv_sec = 0, .tv_nsec = 15000000L };
    (void)nanosleep(&sleep_ts, NULL);
    CHECK(epoll_wait(ep, events, 4, 0) == 0);

    // Re-enable via EPOLL_CTL_MOD -> immediately observed.
    ev.events = EPOLLIN;
    ev.data.u32 = 101;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, tfd, &ev) == 0);
    n = epoll_wait(ep, events, 4, 500);
    CHECK(n == 1);
    CHECK(events[0].data.u32 == 101);
    CHECK(read(tfd, &exp, sizeof(exp)) == sizeof(exp));
    CHECK(exp >= 1);

    // Remove tfd and trigger efd + pipe simultaneously.
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, tfd, NULL) == 0);
    uint64_t one = 1;
    CHECK(write(efd, &one, sizeof(one)) == sizeof(one));
    CHECK(write(pfd[1], "X", 1) == 1);

    n = epoll_wait(ep, events, 4, 500);
    CHECK(n == 2);
    int seen_efd = 0;
    int seen_pipe = 0;
    for (int i = 0; i < n; i++) {
        if (events[i].data.u32 == 102) seen_efd = 1;
        if (events[i].data.u32 == 103) seen_pipe = 1;
    }
    CHECK(seen_efd && seen_pipe);

    CHECK(close(ep) == 0);
    CHECK(close(tfd) == 0);
    CHECK(close(efd) == 0);
    CHECK(close(pfd[0]) == 0);
    CHECK(close(pfd[1]) == 0);

    printf("M7A_TIMERFD_EPOLL: PASS\n");
    return 0;
}

int main(void) {
    if (test_shm() != 0) return 1;
    if (test_unix_sockets_and_scm_rights() != 0) return 1;
    if (test_eventfd() != 0) return 1;
    if (test_timerfd_and_epoll() != 0) return 1;
    printf("M7A_ALL: PASS\n");
    return 0;
}
