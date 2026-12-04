#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "../libc/env-helpers.h"

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

int main(void) {
    char* initial[8] = { "A=1", "DUP=first", "DUP=second", "B=2", NULL };
    char** env = initial;
    char** heap_env = NULL;
    size_t heap_cap = 0;

    CHECK(strcmp(silt_getenv_impl(env, "A"), "1") == 0);
    CHECK(silt_getenv_impl(env, "MISSING") == NULL);
    CHECK(silt_getenv_impl(env, "A=1") == NULL);

    CHECK(silt_putenv_impl(&env, &heap_env, &heap_cap, "C=3") == 0);
    CHECK(strcmp(silt_getenv_impl(env, "C"), "3") == 0);

    CHECK(silt_putenv_impl(&env, &heap_env, &heap_cap, "NOEQUALS") == -1 && errno == EINVAL);
    CHECK(silt_putenv_impl(&env, &heap_env, &heap_cap, "=val") == -1 && errno == EINVAL);

    CHECK(silt_setenv_impl(&env, &heap_env, &heap_cap, "A", "99", 0) == 0);
    CHECK(strcmp(silt_getenv_impl(env, "A"), "1") == 0);
    CHECK(silt_setenv_impl(&env, &heap_env, &heap_cap, "A", "99", 1) == 0);
    char* alloc_a = silt_getenv_impl(env, "A") - 2; // "A=99"
    CHECK(strcmp(silt_getenv_impl(env, "A"), "99") == 0);
    CHECK(silt_setenv_impl(&env, &heap_env, &heap_cap, "D", "4", 0) == 0);
    char* alloc_d = silt_getenv_impl(env, "D") - 2; // "D=4"
    CHECK(strcmp(silt_getenv_impl(env, "D"), "4") == 0);

    CHECK(silt_unsetenv_impl(&env, initial, &heap_env, &heap_cap, "DUP") == 0);
    CHECK(silt_getenv_impl(env, "DUP") == NULL);
    CHECK(strcmp(silt_getenv_impl(env, "B"), "2") == 0);
    CHECK(silt_unsetenv_impl(&env, initial, &heap_env, &heap_cap, "BAD=1") == -1 && errno == EINVAL);

    // Simulate GNU env -i resetting environ to a small static dummy array.
    free(heap_env);
    heap_env = NULL;
    heap_cap = 0;
    char* dummy[] = { NULL };
    env = dummy;
    CHECK(silt_putenv_impl(&env, &heap_env, &heap_cap, "ONLY=yes") == 0);
    CHECK(strcmp(silt_getenv_impl(env, "ONLY"), "yes") == 0);
    CHECK(silt_getenv_impl(env, "A") == NULL);
    free(heap_env);
    free(alloc_a);
    free(alloc_d);
    return 0;
}
