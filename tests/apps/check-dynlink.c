#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

extern int dyn_base_value(void);
extern int dyn_tls_get_init(void);
extern void dyn_tls_set_init(int v);
extern int dyn_tls_get_bss(void);
extern void dyn_tls_set_bss(int v);
extern void dyn_init_log_append(int id);
extern int dyn_init_log_get(int index);
extern int dyn_init_log_len(void);
extern int (*const dyn_relro_fn)(void);
extern int dyn_mid_compute(void);
extern int dyn_call_override(void);

__thread int main_tls_init = 555;
__thread int main_tls_bss;

int dyn_override_me(void) {
    return 99;
}

__attribute__((constructor))
static void main_ctor(void) {
    dyn_init_log_append(3);
}

static int fail(const char* msg) {
    printf("M6B_DYNLINK_FAIL: %s\n", msg);
    return 1;
}

int main(int argc, char* argv[]) {
    if (argc >= 2 && strcmp(argv[1], "--child") == 0) {
        const char* marker = getenv("M6B_CHILD_ENV");
        if (!marker || strcmp(marker, "ok") != 0) {
            return 2;
        }
        if (dyn_mid_compute() != 42 || dyn_call_override() != 99) {
            return 3;
        }
        puts("M6B_CHILD: PASS");
        return 0;
    }

    // 1. Recursive DT_NEEDED (main -> libdyn_mid.so -> libdyn_base.so)
    if (dyn_base_value() != 41 || dyn_mid_compute() != 42) {
        return fail("recursive DT_NEEDED call");
    }

    // 2. DT_INIT_ARRAY order: base (1) -> mid (2) -> main (3)
    if (dyn_init_log_len() != 3 || dyn_init_log_get(0) != 1
        || dyn_init_log_get(1) != 2 || dyn_init_log_get(2) != 3) {
        return fail("DT_INIT_ARRAY order");
    }

    // 3. Symbol interposition: main's strong dyn_override_me overrides mid's weak
    if (dyn_call_override() != 99) {
        return fail("symbol interposition");
    }

    // 4. PT_GNU_RELRO fault enforcement in child process
    if (dyn_relro_fn() != 41) {
        return fail("RELRO function pointer call");
    }
    pid_t relro_pid = fork();
    if (relro_pid < 0) return fail("fork for RELRO");
    if (relro_pid == 0) {
        volatile uintptr_t* ro_slot = (volatile uintptr_t*)(uintptr_t)&dyn_relro_fn;
        *ro_slot = 0x1234ULL;
        _exit(0);
    }
    int relro_status = 0;
    if (waitpid(relro_pid, &relro_status, 0) != relro_pid
        || !WIFSIGNALED(relro_status) || WTERMSIG(relro_status) != SIGSEGV) {
        return fail("PT_GNU_RELRO write did not fault with SIGSEGV");
    }

    // 5. fork() + execve() of PT_INTERP dynamic executable
    setenv("M6B_CHILD_ENV", "ok", 1);
    pid_t exec_pid = fork();
    if (exec_pid < 0) return fail("fork for execve");
    if (exec_pid == 0) {
        char* child_argv[] = { "check-dynlink", "--child", NULL };
        execve("/bin/check-dynlink", child_argv, environ);
        _exit(127);
    }
    int exec_status = 0;
    if (waitpid(exec_pid, &exec_status, 0) != exec_pid
        || !WIFEXITED(exec_status) || WEXITSTATUS(exec_status) != 0) {
        return fail("fork + execve dynamic child");
    }

    // 6. TLS in main PIE and shared libraries + fork() SMP tpidr_el0 isolation
    if (main_tls_init != 555 || main_tls_bss != 0
        || dyn_tls_get_init() != 1234 || dyn_tls_get_bss() != 0) {
        return fail("initial TLS values");
    }
    main_tls_init = 1001;
    main_tls_bss = 1002;
    dyn_tls_set_init(2002);
    dyn_tls_set_bss(2003);
    if (main_tls_init != 1001 || main_tls_bss != 1002
        || dyn_tls_get_init() != 2002 || dyn_tls_get_bss() != 2003) {
        return fail("TLS mutation");
    }

    pid_t tls_pid = fork();
    if (tls_pid < 0) return fail("fork for TLS");
    if (tls_pid == 0) {
        if (main_tls_init != 1001 || dyn_tls_get_init() != 2002) _exit(10);
        main_tls_init = 9001;
        dyn_tls_set_init(9002);
        for (int iter = 0; iter < 5; iter++) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000L };
            nanosleep(&ts, NULL);
            if (main_tls_init != 9001 || dyn_tls_get_init() != 9002) _exit(11);
        }
        _exit(0);
    }
    for (int iter = 0; iter < 5; iter++) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000L };
        nanosleep(&ts, NULL);
        if (main_tls_init != 1001 || dyn_tls_get_init() != 2002) {
            return fail("parent TLS clobbered across SMP context switch");
        }
    }
    int tls_status = 0;
    if (waitpid(tls_pid, &tls_status, 0) != tls_pid
        || !WIFEXITED(tls_status) || WEXITSTATUS(tls_status) != 0) {
        return fail("fork child TLS isolation");
    }

    // 7. dlopen (RTLD_LOCAL + RTLD_NOLOAD + TLS surplus) / dlsym / dladdr / dlclose
    if (dlopen("/lib/nonexistent.so", RTLD_NOW) != NULL || dlerror() == NULL) {
        return fail("dlopen missing library");
    }
    if (dlopen("/lib/nonexistent.so", RTLD_NOW | RTLD_NOLOAD) != NULL) {
        return fail("RTLD_NOLOAD missing library");
    }
    void* plugin = dlopen("/lib/libdyn_plugin.so", RTLD_NOW | RTLD_LOCAL);
    if (!plugin) return fail("dlopen libdyn_plugin.so");
    void* plugin_noload = dlopen("/lib/libdyn_plugin.so", RTLD_NOW | RTLD_NOLOAD);
    if (plugin_noload != plugin) return fail("RTLD_NOLOAD existing library");

    typedef int (*MulFn)(int, int);
    typedef int (*BumpFn)(int);
    typedef int (*LocalFn)(void);
    void* sym = dlsym(plugin, "plugin_mul");
    MulFn mul = NULL;
    memcpy(&mul, &sym, sizeof(mul));
    if (!mul || mul(6, 7) != 42) {
        return fail("dlsym plugin_mul");
    }
    void* bump_sym = dlsym(plugin, "plugin_tls_bump");
    BumpFn bump = NULL;
    memcpy(&bump, &bump_sym, sizeof(bump));
    if (!bump || bump(3) != 80 || bump(5) != 85) {
        return fail("dlopen TLS surplus bump");
    }
    if (dlsym(RTLD_DEFAULT, "plugin_local_only") != NULL) {
        return fail("RTLD_LOCAL symbol leaked into RTLD_DEFAULT");
    }
    void* local_sym = dlsym(plugin, "plugin_local_only");
    LocalFn local_fn = NULL;
    memcpy(&local_fn, &local_sym, sizeof(local_fn));
    if (!local_fn || local_fn() != 31337) {
        return fail("dlsym RTLD_LOCAL plugin_local_only");
    }

    Dl_info di;
    memset(&di, 0, sizeof(di));
    if (dladdr((void*)(uintptr_t)dyn_base_value, &di) == 0
        || !di.dli_fname || !strstr(di.dli_fname, "libdyn_base.so")
        || !di.dli_sname || strcmp(di.dli_sname, "dyn_base_value") != 0
        || di.dli_saddr != (void*)(uintptr_t)dyn_base_value) {
        return fail("dladdr dyn_base_value");
    }

    if (dyn_init_log_len() != 4 || dyn_init_log_get(3) != 4) {
        return fail("dlopen constructor");
    }
    if (dlclose(plugin_noload) != 0) {
        return fail("dlclose RTLD_NOLOAD ref");
    }
    if (dlclose(plugin) != 0 || dyn_init_log_len() != 5
        || dyn_init_log_get(4) != 5) {
        return fail("dlclose destructor");
    }

    puts("M6B_DYNLINK_ALL: PASS");
    return 0;
}
