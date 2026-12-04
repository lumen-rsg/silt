#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static size_t silt_environ_count(char* const* env) {
    size_t count = 0;
    if (!env) return 0;
    while (env[count]) count++;
    return count;
}

static int silt_environ_ensure_mutable(char*** env_ptr, char*** heap_env,
                                       size_t* heap_cap, size_t extra) {
    size_t count = silt_environ_count(*env_ptr);
    if (*env_ptr != *heap_env) {
        size_t cap = count + extra + 1U;
        if (cap < 16U) cap = 16U;
        char** next = malloc(cap * sizeof(char*));
        if (!next) { errno = ENOMEM; return -1; }
        for (size_t i = 0; i < count; i++) next[i] = (*env_ptr)[i];
        next[count] = NULL;
        *heap_env = next;
        *heap_cap = cap;
        *env_ptr = next;
        return 0;
    }
    if (count + extra + 1U > *heap_cap) {
        size_t cap = *heap_cap ? *heap_cap * 2U : 16U;
        while (cap < count + extra + 1U) cap *= 2U;
        char** next = realloc(*heap_env, cap * sizeof(char*));
        if (!next) { errno = ENOMEM; return -1; }
        *heap_env = next;
        *heap_cap = cap;
        *env_ptr = next;
    }
    return 0;
}

static char* silt_getenv_impl(char* const* env, const char* name) {
    if (!env || !name || !*name || strchr(name, '=')) return NULL;
    size_t length = strlen(name);
    for (size_t index = 0; env[index]; index++) {
        if (strncmp(env[index], name, length) == 0 && env[index][length] == '=') {
            return env[index] + length + 1U;
        }
    }
    return NULL;
}

static int silt_putenv_impl(char*** env_ptr, char*** heap_env,
                          size_t* heap_cap, char* assignment) {
    if (!assignment || !strchr(assignment, '=')) {
        errno = EINVAL;
        return -1;
    }
    size_t name_length = (size_t)(strchr(assignment, '=') - assignment);
    if (name_length == 0) {
        errno = EINVAL;
        return -1;
    }
    if (silt_environ_ensure_mutable(env_ptr, heap_env, heap_cap, 1U) < 0) return -1;
    size_t index = 0;
    for (; (*env_ptr)[index]; index++) {
        if (strncmp((*env_ptr)[index], assignment, name_length) == 0
            && (*env_ptr)[index][name_length] == '=') {
            (*env_ptr)[index] = assignment;
            return 0;
        }
    }
    (*env_ptr)[index] = assignment;
    (*env_ptr)[index + 1U] = NULL;
    return 0;
}

static int silt_setenv_impl(char*** env_ptr, char*** heap_env, size_t* heap_cap,
                          const char* name, const char* value, int overwrite) {
    if (!name || !*name || strchr(name, '=') || !value) {
        errno = EINVAL;
        return -1;
    }
    size_t name_len = strlen(name);
    if (*env_ptr) {
        for (size_t index = 0; (*env_ptr)[index]; index++) {
            if (strncmp((*env_ptr)[index], name, name_len) == 0
                && (*env_ptr)[index][name_len] == '=') {
                if (!overwrite) return 0;
                break;
            }
        }
    }
    size_t val_len = strlen(value);
    char* entry = malloc(name_len + 1U + val_len + 1U);
    if (!entry) { errno = ENOMEM; return -1; }
    memcpy(entry, name, name_len);
    entry[name_len] = '=';
    memcpy(entry + name_len + 1U, value, val_len + 1U);
    if (silt_putenv_impl(env_ptr, heap_env, heap_cap, entry) < 0) {
        free(entry);
        return -1;
    }
    return 0;
}

static int silt_unsetenv_impl(char*** env_ptr, char* const* static_env,
                            char*** heap_env, size_t* heap_cap, const char* name) {
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    if (!*env_ptr) return 0;
    if (*env_ptr != static_env && *env_ptr != *heap_env) {
        if (silt_environ_ensure_mutable(env_ptr, heap_env, heap_cap, 0U) < 0) return -1;
    }
    size_t name_len = strlen(name);
    size_t write_idx = 0;
    for (size_t read_idx = 0; (*env_ptr)[read_idx]; read_idx++) {
        if (strncmp((*env_ptr)[read_idx], name, name_len) == 0
            && (*env_ptr)[read_idx][name_len] == '=') {
            continue;
        }
        (*env_ptr)[write_idx++] = (*env_ptr)[read_idx];
    }
    (*env_ptr)[write_idx] = NULL;
    return 0;
}
