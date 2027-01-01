#include <signal.h>

#ifdef __mips__
// Indexed by Linux MIPS32 signal number (musl NSIG == 128).
_Static_assert(SIGBUS == 10, "MIPS SIGBUS mismatch");
_Static_assert(SIGSYS == 12, "MIPS SIGSYS mismatch");
_Static_assert(SIGUSR1 == 16, "MIPS SIGUSR1 mismatch");
_Static_assert(SIGUSR2 == 17, "MIPS SIGUSR2 mismatch");
_Static_assert(SIGCHLD == 18, "MIPS SIGCHLD mismatch");
_Static_assert(SIGPWR == 19, "MIPS SIGPWR mismatch");
_Static_assert(SIGWINCH == 20, "MIPS SIGWINCH mismatch");
_Static_assert(SIGURG == 21, "MIPS SIGURG mismatch");
_Static_assert(SIGIO == 22, "MIPS SIGIO mismatch");
_Static_assert(SIGSTOP == 23, "MIPS SIGSTOP mismatch");
_Static_assert(SIGTSTP == 24, "MIPS SIGTSTP mismatch");
_Static_assert(SIGCONT == 25, "MIPS SIGCONT mismatch");
_Static_assert(SIGTTIN == 26, "MIPS SIGTTIN mismatch");
_Static_assert(SIGTTOU == 27, "MIPS SIGTTOU mismatch");
_Static_assert(SIGVTALRM == 28, "MIPS SIGVTALRM mismatch");
_Static_assert(SIGPROF == 29, "MIPS SIGPROF mismatch");
_Static_assert(SIGXCPU == 30, "MIPS SIGXCPU mismatch");
_Static_assert(SIGXFSZ == 31, "MIPS SIGXFSZ mismatch");

const char* const signal_names[NSIG + 1] = {
    [0] = "EXIT",
    [SIGHUP] = "HUP",
    [SIGINT] = "INT",
    [SIGQUIT] = "QUIT",
    [SIGILL] = "ILL",
    [SIGTRAP] = "TRAP",
    [SIGABRT] = "ABRT",
    [SIGEMT] = "EMT",
    [SIGFPE] = "FPE",
    [SIGKILL] = "KILL",
    [SIGBUS] = "BUS",
    [SIGSEGV] = "SEGV",
    [SIGSYS] = "SYS",
    [SIGPIPE] = "PIPE",
    [SIGALRM] = "ALRM",
    [SIGTERM] = "TERM",
    [SIGUSR1] = "USR1",
    [SIGUSR2] = "USR2",
    [SIGCHLD] = "CHLD",
    [SIGPWR] = "PWR",
    [SIGWINCH] = "WINCH",
    [SIGURG] = "URG",
    [SIGIO] = "IO",
    [SIGSTOP] = "STOP",
    [SIGTSTP] = "TSTP",
    [SIGCONT] = "CONT",
    [SIGTTIN] = "TTIN",
    [SIGTTOU] = "TTOU",
    [SIGVTALRM] = "VTALRM",
    [SIGPROF] = "PROF",
    [SIGXCPU] = "XCPU",
    [SIGXFSZ] = "XFSZ",
    [32] = 0,
};
#else
// Indexed by Linux AArch64 signal number (musl NSIG == 65).
_Static_assert(SIGBUS == 7, "AArch64 SIGBUS mismatch");
_Static_assert(SIGUSR1 == 10, "AArch64 SIGUSR1 mismatch");
_Static_assert(SIGUSR2 == 12, "AArch64 SIGUSR2 mismatch");
_Static_assert(SIGSTKFLT == 16, "AArch64 SIGSTKFLT mismatch");
_Static_assert(SIGCHLD == 17, "AArch64 SIGCHLD mismatch");
_Static_assert(SIGCONT == 18, "AArch64 SIGCONT mismatch");
_Static_assert(SIGSTOP == 19, "AArch64 SIGSTOP mismatch");
_Static_assert(SIGTSTP == 20, "AArch64 SIGTSTP mismatch");
_Static_assert(SIGTTIN == 21, "AArch64 SIGTTIN mismatch");
_Static_assert(SIGTTOU == 22, "AArch64 SIGTTOU mismatch");
_Static_assert(SIGURG == 23, "AArch64 SIGURG mismatch");
_Static_assert(SIGXCPU == 24, "AArch64 SIGXCPU mismatch");
_Static_assert(SIGXFSZ == 25, "AArch64 SIGXFSZ mismatch");
_Static_assert(SIGVTALRM == 26, "AArch64 SIGVTALRM mismatch");
_Static_assert(SIGPROF == 27, "AArch64 SIGPROF mismatch");
_Static_assert(SIGWINCH == 28, "AArch64 SIGWINCH mismatch");
_Static_assert(SIGIO == 29, "AArch64 SIGIO mismatch");
_Static_assert(SIGPWR == 30, "AArch64 SIGPWR mismatch");
_Static_assert(SIGSYS == 31, "AArch64 SIGSYS mismatch");

const char* const signal_names[NSIG + 1] = {
    [0] = "EXIT",
    [SIGHUP] = "HUP",
    [SIGINT] = "INT",
    [SIGQUIT] = "QUIT",
    [SIGILL] = "ILL",
    [SIGTRAP] = "TRAP",
    [SIGABRT] = "ABRT",
    [SIGBUS] = "BUS",
    [SIGFPE] = "FPE",
    [SIGKILL] = "KILL",
    [SIGUSR1] = "USR1",
    [SIGSEGV] = "SEGV",
    [SIGUSR2] = "USR2",
    [SIGPIPE] = "PIPE",
    [SIGALRM] = "ALRM",
    [SIGTERM] = "TERM",
    [SIGSTKFLT] = "STKFLT",
    [SIGCHLD] = "CHLD",
    [SIGCONT] = "CONT",
    [SIGSTOP] = "STOP",
    [SIGTSTP] = "TSTP",
    [SIGTTIN] = "TTIN",
    [SIGTTOU] = "TTOU",
    [SIGURG] = "URG",
    [SIGXCPU] = "XCPU",
    [SIGXFSZ] = "XFSZ",
    [SIGVTALRM] = "VTALRM",
    [SIGPROF] = "PROF",
    [SIGWINCH] = "WINCH",
    [SIGIO] = "IO",
    [SIGPWR] = "PWR",
    [SIGSYS] = "SYS",
    [32] = 0,
};
#endif
