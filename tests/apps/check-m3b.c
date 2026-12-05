#include "libneva.h"
#include "../../libc/dns-helpers.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <silt_auth.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int check_inet(void) {
    struct in_addr a;
    if (inet_pton(AF_INET, "10.0.2.15", &a) != 1) return 1;
    if (ntohl(a.s_addr) != 0x0A00020FU) return 2;
    char s[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &a, s, sizeof(s)) || strcmp(s, "10.0.2.15") != 0) return 3;
    if (inet_pton(AF_INET, "999.1.2.3", &a) != 0) return 4;

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = NULL;
    if (getaddrinfo("localhost", "ssh", &hints, &res) != 0 || !res) return 5;
    const struct sockaddr_in* sin = (const struct sockaddr_in*)res->ai_addr;
    if (ntohl(sin->sin_addr.s_addr) != INADDR_LOOPBACK || ntohs(sin->sin_port) != 22) {
        freeaddrinfo(res);
        return 6;
    }
    freeaddrinfo(res);
    printf("M3B_INET: PASS\n");
    return 0;
}

static int check_udp_loopback(void) {
    int srv = socket(AF_INET, SOCK_DGRAM, 0);
    int cli = socket(AF_INET, SOCK_DGRAM, 0);
    if (srv < 0 || cli < 0) return 1;

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(15053);
    if (bind(srv, (const struct sockaddr*)&sa, sizeof(sa)) < 0) return 2;

    if (sendto(cli, "hello-udp", 9, 0, (const struct sockaddr*)&sa, sizeof(sa)) != 9) {
        return 3;
    }

    struct pollfd pfd = { .fd = srv, .events = POLLIN };
    if (poll(&pfd, 1, 1000) != 1 || !(pfd.revents & POLLIN)) return 4;

    char buf[32];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t n = recvfrom(srv, buf, sizeof(buf), 0, (struct sockaddr*)&from, &flen);
    if (n != 9 || memcmp(buf, "hello-udp", 9) != 0) return 5;

    if (sendto(srv, "ack", 3, 0, (const struct sockaddr*)&from, flen) != 3) return 6;
    pfd = (struct pollfd){ .fd = cli, .events = POLLIN };
    if (poll(&pfd, 1, 1000) != 1 || !(pfd.revents & POLLIN)) return 7;
    if (recv(cli, buf, sizeof(buf), 0) != 3 || memcmp(buf, "ack", 3) != 0) return 8;

    close(cli);
    close(srv);
    printf("M3B_UDP_LOOPBACK: PASS\n");
    return 0;
}

static int check_tcp_loopback(void) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) return 1;
    int one = 1;
    (void)setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(15022);
    if (bind(ls, (const struct sockaddr*)&sa, sizeof(sa)) < 0) return 2;
    if (listen(ls, 4) < 0) return 3;

    pid_t pid = fork();
    if (pid < 0) return 4;
    if (pid == 0) {
        close(ls);
        int cs = socket(AF_INET, SOCK_STREAM, 0);
        if (cs < 0) _exit(10);
        if (connect(cs, (const struct sockaddr*)&sa, sizeof(sa)) < 0) _exit(11);
        if (send(cs, "ping-tcp", 8, 0) != 8) _exit(12);
        char reply[16];
        if (recv(cs, reply, sizeof(reply), 0) != 8
            || memcmp(reply, "pong-tcp", 8) != 0) {
            _exit(13);
        }
        close(cs);
        _exit(0);
    }

    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int as = accept(ls, (struct sockaddr*)&peer, &plen);
    if (as < 0) return 5;
    struct stat st;
    if (fstat(as, &st) != 0 || !S_ISSOCK(st.st_mode)) return 6;

    char buf[16];
    if (recv(as, buf, sizeof(buf), 0) != 8 || memcmp(buf, "ping-tcp", 8) != 0) return 7;
    if (send(as, "pong-tcp", 8, 0) != 8) return 8;
    shutdown(as, SHUT_WR);

    char eof_buf[4];
    if (recv(as, eof_buf, sizeof(eof_buf), 0) != 0) return 9;
    close(as);
    close(ls);

    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return 10;
    }
    printf("M3B_TCP_LOOPBACK: PASS\n");
    return 0;
}

static int check_poll_mixed(void) {
    int pfd[2];
    if (pipe(pfd) < 0) return 1;
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) return 2;

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(15023);
    if (bind(ls, (const struct sockaddr*)&sa, sizeof(sa)) < 0 || listen(ls, 2) < 0) return 3;

    int cs = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (cs < 0) return 4;
    int crc = connect(cs, (const struct sockaddr*)&sa, sizeof(sa));
    if (crc != 0 && (crc != -1 || errno != EINPROGRESS)) {
        return 5;
    }

    struct pollfd lpoll = { .fd = ls, .events = POLLIN };
    if (poll(&lpoll, 1, 1000) != 1 || !(lpoll.revents & POLLIN)) return 6;
    int as = accept(ls, NULL, NULL);
    if (as < 0) return 7;

    // Wait on both pipe read-end AND accepted socket simultaneously
    if (send(cs, "mix", 3, 0) != 3) return 8;
    struct pollfd mixed[2] = {
        { .fd = pfd[0], .events = POLLIN },
        { .fd = as, .events = POLLIN },
    };
    if (poll(mixed, 2, 1000) != 1 || mixed[0].revents != 0 || !(mixed[1].revents & POLLIN)) {
        return 9;
    }
    char buf[8];
    if (recv(as, buf, sizeof(buf), 0) != 3 || memcmp(buf, "mix", 3) != 0) return 10;

    if (write(pfd[1], "p", 1) != 1) return 11;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(pfd[0], &rfds);
    FD_SET(as, &rfds);
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    int nfds = (pfd[0] > as ? pfd[0] : as) + 1;
    if (select(nfds, &rfds, NULL, NULL, &tv) != 1 || !FD_ISSET(pfd[0], &rfds)) return 12;

    close(as);
    close(cs);
    close(ls);
    close(pfd[0]);
    close(pfd[1]);
    printf("M3B_POLL_MIXED: PASS\n");
    return 0;
}

static int check_auth_denied(void) {
    uint32_t token = 0;
    errno = 0;
    if (silt_auth_verify_password("root", "wrong", &token) != -1 || errno != EACCES
        || token != NEVA_INVALID_HANDLE) {
        return 1;
    }
    printf("M3B_AUTH_DENIED: PASS\n");
    return 0;
}

static int check_ext_tcp(const char* ip_str, uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, ip_str, &sa.sin_addr) != 1) return 2;
    if (connect(fd, (const struct sockaddr*)&sa, sizeof(sa)) < 0) return 3;
    if (send(fd, "SILT_EXT_TCP", 12, 0) != 12) return 4;
    char buf[32];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n != 12 || memcmp(buf, "SILT_EXT_TCP", 12) != 0) return 5;
    close(fd);
    printf("M3B_EXT_TCP: PASS\n");
    return 0;
}

static int check_ext_listen(uint16_t port) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) return 1;
    int one = 1;
    (void)setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(port);
    if (bind(ls, (const struct sockaddr*)&sa, sizeof(sa)) < 0 || listen(ls, 2) < 0) return 2;
    printf("M3B_LISTENING\n");
    fflush(stdout);

    int as = accept(ls, NULL, NULL);
    if (as < 0) return 3;
    char buf[64];
    ssize_t n = recv(as, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return 4;
    buf[n] = '\0';
    char reply[80];
    snprintf(reply, sizeof(reply), "GUEST_ACK:%s", buf);
    if (send(as, reply, strlen(reply), 0) != (ssize_t)strlen(reply)) return 5;
    close(as);
    close(ls);
    printf("M3B_EXT_LISTEN: PASS\n");
    return 0;
}

static int check_ext_dns(const char* dns_ip_str, uint16_t port, const char* host) {
    uint8_t query[256];
    size_t qlen = 0;
    if (silt_dns_build_query(host, 0x4242U, query, sizeof(query), &qlen) < 0) return 1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 2;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (inet_pton(AF_INET, dns_ip_str, &dst.sin_addr) != 1) return 3;
    if (sendto(fd, query, qlen, 0, (const struct sockaddr*)&dst, sizeof(dst)) != (ssize_t)qlen) {
        return 4;
    }
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    if (poll(&pfd, 1, 2000) != 1 || !(pfd.revents & POLLIN)) return 5;
    uint8_t resp[512];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t rlen = recvfrom(fd, resp, sizeof(resp), 0, (struct sockaddr*)&from, &flen);
    close(fd);
    if (rlen <= 0) return 6;
    uint32_t ips[4];
    size_t count = 0;
    if (silt_dns_parse_response(resp, (size_t)rlen, 0x4242U, ips, 4, &count) < 0) return 7;
    printf("M3B_EXT_DNS: %u.%u.%u.%u PASS\n",
           (ips[0] >> 24) & 0xFFU, (ips[0] >> 16) & 0xFFU,
           (ips[0] >> 8) & 0xFFU, ips[0] & 0xFFU);
    return 0;
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "all";
    if (strcmp(mode, "all") == 0) {
        int rc;
        if ((rc = check_inet()) != 0) return rc;
        if ((rc = check_udp_loopback()) != 0) return rc + 20;
        if ((rc = check_tcp_loopback()) != 0) return rc + 40;
        if ((rc = check_poll_mixed()) != 0) return rc + 60;
        if ((rc = check_auth_denied()) != 0) return rc + 80;
        printf("M3B_ALL: PASS\n");
        return 0;
    }
    if (strcmp(mode, "ext-tcp") == 0 && argc >= 4) {
        return check_ext_tcp(argv[2], (uint16_t)atoi(argv[3]));
    }
    if (strcmp(mode, "ext-listen") == 0 && argc >= 3) {
        return check_ext_listen((uint16_t)atoi(argv[2]));
    }
    if (strcmp(mode, "ext-dns") == 0 && argc >= 5) {
        return check_ext_dns(argv[2], (uint16_t)atoi(argv[3]), argv[4]);
    }
    fprintf(stderr, "usage: check-m3b [all|ext-tcp|ext-listen|ext-dns]\n");
    return 1;
}
