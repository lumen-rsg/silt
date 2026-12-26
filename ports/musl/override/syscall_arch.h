#pragma once

#if defined(__mips__)
#define __SYSCALL_LL_E(x) \
    ((union { long long ll; long l[2]; }){ .ll = (x) }).l[0], \
    ((union { long long ll; long l[2]; }){ .ll = (x) }).l[1]
#define __SYSCALL_LL_O(x) 0, __SYSCALL_LL_E((x))
#define SYSCALL_RLIM_INFINITY (-1UL/2)
#else
#define __SYSCALL_LL_E(x) (x)
#define __SYSCALL_LL_O(x) (x)
#endif
#define IPC_64 0

__attribute__((visibility("hidden")))
long __silt_syscall(long n, long a1, long a2, long a3, long a4, long a5, long a6);

static inline long __syscall0(long n) {
    return __silt_syscall(n, 0, 0, 0, 0, 0, 0);
}

static inline long __syscall1(long n, long a) {
    return __silt_syscall(n, a, 0, 0, 0, 0, 0);
}

static inline long __syscall2(long n, long a, long b) {
    return __silt_syscall(n, a, b, 0, 0, 0, 0);
}

static inline long __syscall3(long n, long a, long b, long c) {
    return __silt_syscall(n, a, b, c, 0, 0, 0);
}

static inline long __syscall4(long n, long a, long b, long c, long d) {
    return __silt_syscall(n, a, b, c, d, 0, 0);
}

static inline long __syscall5(long n, long a, long b, long c, long d, long e) {
    return __silt_syscall(n, a, b, c, d, e, 0);
}

static inline long __syscall6(long n, long a, long b, long c, long d, long e, long f) {
    return __silt_syscall(n, a, b, c, d, e, f);
}

static inline long __syscall7(long n, long a, long b, long c, long d, long e, long f, long g) {
    (void)g;
    return __silt_syscall(n, a, b, c, d, e, f);
}
