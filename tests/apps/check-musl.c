#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <getopt.h>
#include <grp.h>
#include <iconv.h>
#include <math.h>
#include <pwd.h>
#include <regex.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

static __thread int g_tls_counter = 42;

static int fail(const char* what) {
    fprintf(stderr, "M8B_FAIL: %s (errno=%d: %s)\n", what, errno, strerror(errno));
    return 1;
}

static int test_mallocng(void) {
    void* small = malloc(16);
    void* med = calloc(16, 256);
    void* aligned = NULL;
    if (!small || !med) return fail("malloc/calloc");
    if (posix_memalign(&aligned, 256, 4096) != 0 || ((uintptr_t)aligned & 255U) != 0) {
        return fail("posix_memalign");
    }
    memset(small, 0xA5, 16);
    for (size_t i = 0; i < 4096; i++) {
        if (((const uint8_t*)med)[i] != 0) return fail("calloc non-zero");
    }
    void* big = realloc(med, 262144);
    if (!big) return fail("realloc 256K");
    memset(big, 0x5A, 262144);
    free(small);
    free(aligned);
    free(big);
    return 0;
}

static int test_libm(void) {
    if (fabs(sin(0.0)) > 1e-12 || fabs(cos(0.0) - 1.0) > 1e-12) return fail("sin/cos");
    if (fabs(sqrt(144.0) - 12.0) > 1e-12) return fail("sqrt");
    if (fabs(exp(0.0) - 1.0) > 1e-12 || fabs(log(1.0)) > 1e-12) return fail("exp/log");
    if (fabs(pow(2.0, 10.0) - 1024.0) > 1e-9) return fail("pow");
    if (fabs(atan2(1.0, 1.0) - 0.7853981633974483) > 1e-12) return fail("atan2");
    if (floor(3.9) != 3.0 || ceil(3.1) != 4.0) return fail("floor/ceil");
    return 0;
}

static int test_stdio(void) {
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%.2f %lld %zu", 3.5, -123456789LL, (size_t)42);
    if (n <= 0 || strcmp(buf, "3.50 -123456789 42") != 0) return fail("snprintf");
    double d = 0.0;
    long long ll = 0;
    size_t sz = 0;
    if (sscanf(buf, "%lf %lld %zu", &d, &ll, &sz) != 3
        || fabs(d - 3.5) > 1e-9 || ll != -123456789LL || sz != 42U) {
        return fail("sscanf");
    }
    const char* path = "/tmp/m8b_stdio.txt";
    FILE* f = fopen(path, "w+b");
    if (!f) return fail("fopen w+b");
    const char msg[] = "musl-stdio-ok";
    if (fwrite(msg, 1, sizeof(msg) - 1U, f) != sizeof(msg) - 1U) return fail("fwrite");
    if (fseek(f, 0, SEEK_SET) != 0) return fail("fseek");
    char rbuf[32] = { 0 };
    if (fread(rbuf, 1, sizeof(msg) - 1U, f) != sizeof(msg) - 1U) return fail("fread");
    fclose(f);
    unlink(path);
    if (strcmp(rbuf, msg) != 0) return fail("stdio roundtrip");
    return 0;
}

static int cmp_int(const void* a, const void* b) {
    int va = *(const int*)a;
    int vb = *(const int*)b;
    return (va > vb) - (va < vb);
}

static int test_string_stdlib_regex_iconv(void) {
    regex_t rx;
    if (regcomp(&rx, "^[a-z]+-[0-9]+$", REG_EXTENDED) != 0) return fail("regcomp");
    int m1 = regexec(&rx, "silt-125", 0, NULL, 0);
    int m2 = regexec(&rx, "SILT", 0, NULL, 0);
    regfree(&rx);
    if (m1 != 0 || m2 == 0) return fail("regexec");

    iconv_t cd = iconv_open("UTF-8", "ASCII");
    if (cd == (iconv_t)-1) return fail("iconv_open");
    char inbuf[] = "hello";
    char outbuf[16] = { 0 };
    char* pin = inbuf;
    char* pout = outbuf;
    size_t inleft = 5;
    size_t outleft = sizeof(outbuf) - 1U;
    if (iconv(cd, &pin, &inleft, &pout, &outleft) == (size_t)-1 || inleft != 0
        || strcmp(outbuf, "hello") != 0) {
        iconv_close(cd);
        return fail("iconv");
    }
    iconv_close(cd);

    static const struct option long_opts[] = {
        { "mode", required_argument, NULL, 'm' },
        { NULL, 0, NULL, 0 },
    };
    char arg0[] = "prog";
    char arg1[] = "--mode=fast";
    char* argv[] = { arg0, arg1, NULL };
    optind = 1;
    int ch = getopt_long(2, argv, "m:", long_opts, NULL);
    if (ch != 'm' || !optarg || strcmp(optarg, "fast") != 0) return fail("getopt_long");

    int arr[] = { 9, 1, 7, 3, 5 };
    qsort(arr, 5, sizeof(arr[0]), cmp_int);
    int key = 7;
    int* found = bsearch(&key, arr, 5, sizeof(arr[0]), cmp_int);
    if (!found || *found != 7 || arr[0] != 1 || arr[4] != 9) return fail("qsort/bsearch");

    if (fnmatch("lib*.so.*", "libmusl_silt.so.1", 0) != 0
        || fnmatch("lib*.so.*", "check-musl", 0) == 0) {
        return fail("fnmatch");
    }
    return 0;
}

static int test_events(void) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) return fail("epoll_create1");

    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) return fail("eventfd");

    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0) return fail("timerfd_create");

    sigset_t mask, oldmask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &mask, &oldmask) != 0) return fail("sigprocmask");

    int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd < 0) return fail("signalfd");

    struct epoll_event ev = { .events = EPOLLIN, .data.fd = efd };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) != 0) return fail("epoll_ctl efd");
    ev.data.fd = tfd;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev) != 0) return fail("epoll_ctl tfd");
    ev.data.fd = sfd;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, sfd, &ev) != 0) return fail("epoll_ctl sfd");

    uint64_t val = 1;
    if (write(efd, &val, sizeof(val)) != sizeof(val)) return fail("eventfd write");

    struct itimerspec its = {
        .it_value = { .tv_sec = 0, .tv_nsec = 5000000L },
    };
    if (timerfd_settime(tfd, 0, &its, NULL) != 0) return fail("timerfd_settime");

    if (kill(getpid(), SIGUSR1) != 0) return fail("kill SIGUSR1");

    int seen_efd = 0, seen_tfd = 0, seen_sfd = 0;
    for (int round = 0; round < 10 && (!seen_efd || !seen_tfd || !seen_sfd); round++) {
        struct epoll_event events[4];
        int n = epoll_wait(ep, events, 4, 200);
        if (n < 0) return fail("epoll_wait");
        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == efd) {
                uint64_t r = 0;
                if (read(efd, &r, sizeof(r)) == sizeof(r) && r == 1) seen_efd = 1;
            } else if (fd == tfd) {
                uint64_t exp = 0;
                if (read(tfd, &exp, sizeof(exp)) == sizeof(exp) && exp >= 1) seen_tfd = 1;
            } else if (fd == sfd) {
                struct signalfd_siginfo si;
                if (read(sfd, &si, sizeof(si)) == sizeof(si) && si.ssi_signo == SIGUSR1) {
                    seen_sfd = 1;
                }
            }
        }
    }
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
    close(sfd);
    close(tfd);
    close(efd);
    close(ep);
    if (!seen_efd || !seen_tfd || !seen_sfd) return fail("epoll/eventfd/timerfd/signalfd");
    return 0;
}

static int test_mem(void) {
    int mfd = memfd_create("m8b-memfd", MFD_CLOEXEC);
    if (mfd < 0) return fail("memfd_create");
    if (ftruncate(mfd, 4096) != 0) return fail("ftruncate memfd");
    uint8_t* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (p == MAP_FAILED) return fail("mmap memfd");
    memcpy(p, "MEMFD_OK", 8);
    if (memcmp(p, "MEMFD_OK", 8) != 0) return fail("memfd readback");
    munmap(p, 4096);
    close(mfd);

    uint8_t* anon = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (anon == MAP_FAILED) return fail("mmap anon");
    memcpy(anon, "ANON_OK", 7);
    if (mprotect(anon, 4096, PROT_READ) != 0) return fail("mprotect");
    if (memcmp(anon, "ANON_OK", 7) != 0) return fail("anon readback");
    munmap(anon, 4096);

    const char* fpath = "/tmp/m8b_mmap.bin";
    int fd = open(fpath, O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (fd < 0) return fail("open mmap file");
    const char payload[] = "FILE_MMAP_OK";
    if (write(fd, payload, sizeof(payload)) != sizeof(payload)) return fail("write mmap file");
    char* fp = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    if (fp == MAP_FAILED) return fail("mmap file");
    int ok = (memcmp(fp, payload, sizeof(payload)) == 0);
    munmap(fp, 4096);
    close(fd);
    unlink(fpath);
    if (!ok) return fail("file mmap compare");
    return 0;
}

static int test_proc_and_tls(char* const envp[]) {
    g_tls_counter = 100;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return fail("pipe2");

    pid_t pid = fork();
    if (pid < 0) return fail("fork");
    if (pid == 0) {
        g_tls_counter += 7;
        if (g_tls_counter != 107) _exit(2);
        (void)open("/nonexistent-m8b-child", O_RDONLY);
        if (errno != ENOENT) _exit(3);
        const char* msg = "P";
        if (write(pfd[1], msg, 1) != 1) _exit(4);
        char* const argv[] = { (char*)"/bin/check-musl", (char*)"--child", NULL };
        execve("/bin/check-musl", argv, envp);
        _exit(127);
    }

    close(pfd[1]);
    char ch = 0;
    if (read(pfd[0], &ch, 1) != 1 || ch != 'P') return fail("pipe2 child byte");
    close(pfd[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return fail("waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return fail("child exit status");
    if (g_tls_counter != 100) return fail("parent TLS clobbered by fork");

    errno = 0;
    if (open("/nonexistent-m8b-parent", O_RDONLY) >= 0 || errno != ENOENT) {
        return fail("errno ENOENT");
    }
    return 0;
}

static int test_unix_scm_rights(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return fail("socketpair");

    int mfd = memfd_create("m8b-scm", MFD_CLOEXEC);
    if (mfd < 0) return fail("memfd scm");
    if (ftruncate(mfd, 64) != 0) return fail("ftruncate scm");
    if (pwrite(mfd, "SCM_RIGHTS_OK", 13, 0) != 13) return fail("pwrite scm");

    char data = 'X';
    struct iovec iov = { .iov_base = &data, .iov_len = 1 };
    union {
        struct cmsghdr hdr;
        uint8_t buf[CMSG_SPACE(sizeof(int))];
    } cmsg_u;
    memset(&cmsg_u, 0, sizeof(cmsg_u));
    struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = cmsg_u.buf,
        .msg_controllen = sizeof(cmsg_u.buf),
    };
    struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &mfd, sizeof(int));

    if (sendmsg(sv[0], &msg, 0) != 1) return fail("sendmsg SCM_RIGHTS");
    close(mfd);

    char rdata = 0;
    struct iovec riov = { .iov_base = &rdata, .iov_len = 1 };
    union {
        struct cmsghdr hdr;
        uint8_t buf[CMSG_SPACE(sizeof(int))];
    } rmsg_u;
    memset(&rmsg_u, 0, sizeof(rmsg_u));
    struct msghdr rmsg = {
        .msg_iov = &riov,
        .msg_iovlen = 1,
        .msg_control = rmsg_u.buf,
        .msg_controllen = sizeof(rmsg_u.buf),
    };
    if (recvmsg(sv[1], &rmsg, 0) != 1 || rdata != 'X') return fail("recvmsg SCM_RIGHTS");

    int rfd = -1;
    struct cmsghdr* c = CMSG_FIRSTHDR(&rmsg);
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS
        && c->cmsg_len >= CMSG_LEN(sizeof(int))) {
        memcpy(&rfd, CMSG_DATA(c), sizeof(int));
    }
    if (rfd < 0) return fail("missing received fd");
    char sbuf[16] = { 0 };
    if (pread(rfd, sbuf, 13, 0) != 13 || strcmp(sbuf, "SCM_RIGHTS_OK") != 0) {
        return fail("received memfd content");
    }
    close(rfd);
    close(sv[0]);
    close(sv[1]);
    return 0;
}

static int test_nss(void) {
    struct passwd* pw = getpwuid(0);
    if (!pw || !pw->pw_name || strcmp(pw->pw_name, "root") != 0) return fail("getpwuid(0)");
    struct group* gr = getgrgid(0);
    if (!gr || !gr->gr_name || strcmp(gr->gr_name, "root") != 0) return fail("getgrgid(0)");
    return 0;
}

static int test_dl(void) {
    void* h = dlopen("/lib/libdyn_plugin.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) return fail("dlopen libdyn_plugin.so");
    typedef int (*mul_fn)(int, int);
    mul_fn fn = (mul_fn)dlsym(h, "plugin_mul");
    if (!fn || fn(6, 7) != 42) return fail("dlsym plugin_mul");
    Dl_info info;
    if (dladdr((void*)fn, &info) == 0 || !info.dli_sname) return fail("dladdr");
    if (dlclose(h) != 0) return fail("dlclose");
    return 0;
}

int main(int argc, char* argv[], char* envp[]) {
    if (argc > 1 && strcmp(argv[1], "--child") == 0) {
        printf("M8B_CHILD: PASS\n");
        return 0;
    }

    printf("[m8b] 1 mallocng\n"); fflush(stdout);
    if (test_mallocng() != 0) return 1;
    printf("[m8b] 2 libm\n"); fflush(stdout);
    if (test_libm() != 0) return 1;
    printf("[m8b] 3 stdio\n"); fflush(stdout);
    if (test_stdio() != 0) return 1;
    printf("[m8b] 4 string/regex/iconv\n"); fflush(stdout);
    if (test_string_stdlib_regex_iconv() != 0) return 1;
    printf("[m8b] 5 events\n"); fflush(stdout);
    if (test_events() != 0) return 1;
    printf("[m8b] 6 mem\n"); fflush(stdout);
    if (test_mem() != 0) return 1;
    printf("[m8b] 7 proc/tls\n"); fflush(stdout);
    if (test_proc_and_tls(envp) != 0) return 1;
    printf("[m8b] 8 unix-scm\n"); fflush(stdout);
    if (test_unix_scm_rights() != 0) return 1;
    printf("[m8b] 9 nss\n"); fflush(stdout);
    if (test_nss() != 0) return 1;
    printf("[m8b] 10 dl\n"); fflush(stdout);
    if (test_dl() != 0) return 1;

    printf("M8B_MUSL_ALL: PASS\n");
    return 0;
}
