#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

extern int dyn_base_value(void);
extern void dyn_init_log_append(int id);
extern int dyn_init_log_get(int index);
extern int dyn_init_log_len(void);
extern int (*const dyn_relro_fn)(void);
extern int dyn_mid_compute(void);
extern int dyn_call_override(void);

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

    // 6. dlopen / dlsym / dlclose / dlerror
    if (dlopen("/lib/nonexistent.so", RTLD_NOW) != NULL || dlerror() == NULL) {
        return fail("dlopen missing library");
    }
    void* plugin = dlopen("/lib/libdyn_plugin.so", RTLD_NOW);
    if (!plugin) return fail("dlopen libdyn_plugin.so");
    typedef int (*MulFn)(int, int);
    void* sym = dlsym(plugin, "plugin_mul");
    MulFn mul = NULL;
    memcpy(&mul, &sym, sizeof(mul));
    if (!mul || mul(6, 7) != 42) {
        return fail("dlsym plugin_mul");
    }
    if (dyn_init_log_len() != 4 || dyn_init_log_get(3) != 4) {
        return fail("dlopen constructor");
    }
    if (dlclose(plugin) != 0 || dyn_init_log_len() != 5
        || dyn_init_log_get(4) != 5) {
        return fail("dlclose destructor");
    }

    puts("M6B_DYNLINK_ALL: PASS");
    return 0;
}
