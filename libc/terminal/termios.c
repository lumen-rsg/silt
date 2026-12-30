#include "terminal_internal.h"

pid_t tcgetpgrp(int descriptor) {
    uint32_t tty = silt_descriptor_tty(descriptor);
    if (!tty) return -1;
    if (!silt_tty_is_controlling(tty)) { errno = ENOTTY; return -1; }
    NevaServiceResult result = sys_service_call(tty, PTY_SLAVE_RPC_GET_FOREGROUND,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)result.value < 0) return silt_terminal_error(result.status);
    return (pid_t)result.value;
}

pid_t tcgetsid(int descriptor) {
    uint32_t tty = silt_descriptor_tty(descriptor);
    if (!tty) return -1;
    if (!silt_tty_is_controlling(tty)) { errno = ENOTTY; return -1; }
    return getsid(0);
}

int tcsetpgrp(int descriptor, pid_t process_group) {
    uint32_t tty = silt_descriptor_tty(descriptor);
    if (!tty) return -1;
    if (!silt_tty_is_controlling(tty)) { errno = ENOTTY; return -1; }
    if (process_group <= 0) { errno = EINVAL; return -1; }
    SiltCleanup cleanup;
    uint32_t group = silt_group_acquire_guarded(&cleanup, process_group);
    if (!group) { silt_cleanup_end(&cleanup); errno = EPERM; return -1; }
    uint64_t epoch = sys_signal_epoch();
    NevaStatus status;
    do {
        status = silt_tty_set_foreground(tty, group);
    } while (status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch);
    silt_cleanup_end(&cleanup);
    if (status == NEVA_STATUS_ACCESS_DENIED) { errno = EPERM; return -1; }
    return status == NEVA_STATUS_OK ? 0 : silt_terminal_error(status);
}

int tcgetattr(int descriptor, struct termios* attributes) {
    uint32_t tty = silt_descriptor_tty(descriptor);
    if (!tty) return -1;
    if (!attributes) { errno = EFAULT; return -1; }
    NevaServiceResult flags = sys_service_call(tty, PTY_SLAVE_RPC_GET_ATTRIBUTES,
        0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    NevaServiceResult controls = sys_service_call(tty, PTY_SLAVE_RPC_GET_ATTRIBUTES,
        1, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)flags.value < 0 || (int64_t)controls.value < 0) {
        return silt_terminal_error(NEVA_STATUS_IO);
    }
    memset(attributes, 0, sizeof(*attributes));
    if (flags.value & NEVA_TTY_FLAG_CANONICAL) attributes->c_lflag |= ICANON;
    if (flags.value & NEVA_TTY_FLAG_ECHO) attributes->c_lflag |= ECHO;
    if (flags.value & NEVA_TTY_FLAG_SIGNALS) attributes->c_lflag |= ISIG;
    if (flags.value & NEVA_TTY_FLAG_TOSTOP) attributes->c_lflag |= TOSTOP;
    if (flags.value & NEVA_TTY_FLAG_NOFLSH) attributes->c_lflag |= NOFLSH;
    if (flags.value & NEVA_TTY_FLAG_ECHO_ERASE) attributes->c_lflag |= ECHOE;
    if (flags.value & NEVA_TTY_FLAG_ECHO_KILL) attributes->c_lflag |= ECHOK;
    if (flags.value & NEVA_TTY_FLAG_ECHO_NEWLINE) attributes->c_lflag |= ECHONL;
    if (flags.value & NEVA_TTY_FLAG_OPOST) attributes->c_oflag |= OPOST;
    if (flags.value & NEVA_TTY_FLAG_ONLCR) attributes->c_oflag |= ONLCR;
    NevaServiceResult input_flags = sys_service_call(tty, PTY_SLAVE_RPC_GET_ATTRIBUTES,
        3, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)input_flags.value < 0) return silt_terminal_error(input_flags.status);
    attributes->c_iflag = (tcflag_t)input_flags.value;
    attributes->c_cc[VERASE] = (cc_t)controls.value;
    attributes->c_cc[VKILL] = (cc_t)(controls.value >> 8);
    attributes->c_cc[VEOF] = (cc_t)(controls.value >> 16);
    attributes->c_cc[VINTR] = (cc_t)(controls.value >> 24);
    attributes->c_cc[VSUSP] = (cc_t)(controls.value >> 32);
    attributes->c_cc[VQUIT] = (cc_t)(controls.value >> 40);
    NevaServiceResult timing = sys_service_call(tty, PTY_SLAVE_RPC_GET_ATTRIBUTES,
        2, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    if ((int64_t)timing.value < 0) return silt_terminal_error(timing.status);
    attributes->c_cc[VMIN] = (cc_t)timing.value;
    attributes->c_cc[VTIME] = (cc_t)(timing.value >> 8);
    return 0;
}

int tcsetattr(int descriptor, int action, const struct termios* attributes) {
    uint32_t tty = silt_descriptor_tty(descriptor);
    if (!tty) return -1;
    if (!attributes) { errno = EFAULT; return -1; }
    if (action != TCSANOW && action != TCSADRAIN && action != TCSAFLUSH) {
        errno = EINVAL; return -1;
    }
    if ((attributes->c_iflag & ~(ICRNL | INLCR | IGNCR | ISTRIP | IGNPAR | PARMRK | INPCK | IXON | IXANY | IXOFF))
        || (attributes->c_oflag & ~(OPOST | ONLCR))
        || (attributes->c_cflag & ~(CSIZE | PARENB | PARODD))
        || (attributes->c_lflag & ~(ICANON | ECHO | ISIG | TOSTOP | NOFLSH | ECHOE | ECHOK | ECHONL))) {
        errno = ENOTSUP; return -1;
    }
    NevaTtyAttributesV2 request = {
        .base = {
            .magic = NEVA_TTY_ATTRIBUTES_MAGIC, .version = 2, .size = sizeof(request),
            .erase = attributes->c_cc[VERASE], .kill = attributes->c_cc[VKILL],
            .eof = attributes->c_cc[VEOF], .intr = attributes->c_cc[VINTR], .susp = attributes->c_cc[VSUSP],
        },
        .minimum = attributes->c_cc[VMIN], .timeout_deciseconds = attributes->c_cc[VTIME],
        .quit = attributes->c_cc[VQUIT],
        .input_flags = (uint8_t)(attributes->c_iflag & (ICRNL | INLCR | IGNCR | ISTRIP)),
    };
    if (attributes->c_lflag & ICANON) request.base.flags |= NEVA_TTY_FLAG_CANONICAL;
    if (attributes->c_lflag & ECHO) request.base.flags |= NEVA_TTY_FLAG_ECHO;
    if (attributes->c_lflag & ISIG) request.base.flags |= NEVA_TTY_FLAG_SIGNALS;
    if (attributes->c_lflag & TOSTOP) request.base.flags |= NEVA_TTY_FLAG_TOSTOP;
    if (attributes->c_lflag & NOFLSH) request.base.flags |= NEVA_TTY_FLAG_NOFLSH;
    if (attributes->c_lflag & ECHOE) request.base.flags |= NEVA_TTY_FLAG_ECHO_ERASE;
    if (attributes->c_lflag & ECHOK) request.base.flags |= NEVA_TTY_FLAG_ECHO_KILL;
    if (attributes->c_lflag & ECHONL) request.base.flags |= NEVA_TTY_FLAG_ECHO_NEWLINE;
    if (attributes->c_oflag & OPOST) request.base.flags |= NEVA_TTY_FLAG_OPOST;
    if (attributes->c_oflag & ONLCR) request.base.flags |= NEVA_TTY_FLAG_ONLCR;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        SiltCleanup cleanup;
        uint32_t group = silt_group_acquire_guarded(&cleanup, 0);
        if (!group) { silt_cleanup_end(&cleanup); errno = EPERM; return -1; }
        NevaServiceResult result = sys_service_call(tty, PTY_SLAVE_RPC_SET_ATTRIBUTES_V2,
            (uint64_t)(uintptr_t)&request, (uint64_t)action, group, sizeof(request), NEVA_DEADLINE_INFINITE);
        silt_cleanup_end(&cleanup);
        if (result.status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch) continue;
        if (result.status == NEVA_STATUS_WOULD_BLOCK) {
            NevaStatus status = silt_terminal_wait(tty, epoch);
            if (status == NEVA_STATUS_OK) continue;
            return silt_terminal_error(status);
        }
        return result.status == NEVA_STATUS_OK ? 0 : silt_terminal_error(result.status);
    }
}

static int terminal_control(int descriptor, uint32_t method, uint32_t argument) {
    uint32_t tty = silt_descriptor_tty(descriptor);
    if (!tty) return -1;
    uint64_t epoch = sys_signal_epoch();
    for (;;) {
        SiltCleanup cleanup;
        uint32_t group = silt_group_acquire_guarded(&cleanup, 0);
        NevaStatus status = sys_service_call(tty, method, argument, 0, group, 0,
            NEVA_DEADLINE_INFINITE).status;
        silt_cleanup_end(&cleanup);
        if (status == NEVA_STATUS_INTERRUPTED && sys_signal_epoch() == epoch) continue;
        if (status == NEVA_STATUS_WOULD_BLOCK) {
            status = silt_terminal_wait(tty, epoch);
            if (status == NEVA_STATUS_OK) continue;
        }
        return status == NEVA_STATUS_OK ? 0 : silt_terminal_error(status);
    }
}

int tcdrain(int descriptor) { return terminal_control(descriptor, PTY_SLAVE_RPC_DRAIN, 0); }

int tcflush(int descriptor, int selector) {
    if (selector < TCIFLUSH || selector > TCIOFLUSH) { errno = EINVAL; return -1; }
    return terminal_control(descriptor, PTY_SLAVE_RPC_FLUSH, (uint32_t)selector + 1U);
}

static volatile sig_atomic_t g_getpass_sig;

static void getpass_sig_handler(int sig) {
    g_getpass_sig = sig;
}

static void getpass_zero(void* ptr, size_t len) {
    volatile unsigned char* p = (volatile unsigned char*)ptr;
    while (len--) *p++ = 0;
}

char* getpass(const char* prompt) {
    static char buf[128];
    getpass_zero(buf, sizeof(buf));
    int tty_fd = open("/dev/tty", O_RDWR | O_NOCTTY);
    int in_fd = tty_fd >= 0 ? tty_fd : STDIN_FILENO;
    int out_fd = tty_fd >= 0 ? tty_fd : STDERR_FILENO;

    struct sigaction sa_new, sa_old_int, sa_old_tstp;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = getpass_sig_handler;
    g_getpass_sig = 0;
    int have_int = (sigaction(SIGINT, &sa_new, &sa_old_int) == 0);
    int have_tstp = (sigaction(SIGTSTP, &sa_new, &sa_old_tstp) == 0);

    struct termios saved;
    int echo_disabled = 0;
    if (isatty(in_fd) && tcgetattr(in_fd, &saved) == 0) {
        struct termios noecho = saved;
        noecho.c_lflag &= ~(tcflag_t)ECHO;
        if (tcsetattr(in_fd, TCSAFLUSH, &noecho) == 0) {
            echo_disabled = 1;
        }
    }

    if (prompt) {
        size_t len = strlen(prompt);
        if (len > 0) (void)write(out_fd, prompt, len);
    }

    size_t pos = 0;
    int err = 0;
    for (;;) {
        if (g_getpass_sig != 0) {
            err = 1;
            break;
        }
        char ch = 0;
        ssize_t n = read(in_fd, &ch, 1);
        if (n < 0) {
            err = 1;
            break;
        }
        if (n == 0 || ch == '\n' || ch == '\r') break;
        if (pos + 1U < sizeof(buf)) {
            buf[pos++] = ch;
        }
    }
    buf[pos] = '\0';

    if (echo_disabled) {
        (void)tcsetattr(in_fd, TCSAFLUSH, &saved);
    }
    (void)write(out_fd, "\n", 1);
    if (tty_fd >= 0) (void)close(tty_fd);

    if (have_int) (void)sigaction(SIGINT, &sa_old_int, NULL);
    if (have_tstp) (void)sigaction(SIGTSTP, &sa_old_tstp, NULL);

    if (g_getpass_sig != 0) {
        int sig = (int)g_getpass_sig;
        getpass_zero(buf, sizeof(buf));
        (void)raise(sig);
        errno = EINTR;
        return NULL;
    }
    if (err && pos == 0) {
        getpass_zero(buf, sizeof(buf));
        return NULL;
    }
    return buf;
}

int openpty(int* amaster, int* aslave, char* name,
            const struct termios* termp, const struct winsize* winp) {
    if (!amaster || !aslave) {
        errno = EINVAL;
        return -1;
    }
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return -1;
    if (grantpt(master) < 0 || unlockpt(master) < 0) {
        int saved_errno = errno;
        (void)close(master);
        errno = saved_errno;
        return -1;
    }
    char* slave_name = ptsname(master);
    if (!slave_name) {
        int saved_errno = errno;
        (void)close(master);
        errno = saved_errno;
        return -1;
    }
    int slave = open(slave_name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        int saved_errno = errno;
        (void)close(master);
        errno = saved_errno;
        return -1;
    }
    if (name) {
        strcpy(name, slave_name);
    }
    if (termp) {
        (void)tcsetattr(slave, TCSANOW, termp);
    }
    if (winp) {
        (void)ioctl(slave, TIOCSWINSZ, winp);
    }
    *amaster = master;
    *aslave = slave;
    return 0;
}

speed_t cfgetispeed(const struct termios* attributes) {
    return attributes ? attributes->c_ispeed : 0U;
}

speed_t cfgetospeed(const struct termios* attributes) {
    return attributes ? attributes->c_ospeed : 0U;
}

int cfsetispeed(struct termios* attributes, speed_t speed) {
    if (!attributes) {
        errno = EINVAL;
        return -1;
    }
    attributes->c_ispeed = speed;
    return 0;
}

int cfsetospeed(struct termios* attributes, speed_t speed) {
    if (!attributes) {
        errno = EINVAL;
        return -1;
    }
    attributes->c_ospeed = speed;
    return 0;
}
