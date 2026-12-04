#include "silt-text.h"
#include "mkdir-p.h"
#include "savewd.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int ensure_parents_recursive(char* path,
                                    int (*make_ancestor)(const char*, const char*, void*),
                                    void* options) {
    struct stat st;
    if (stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return 0;
        errno = ENOTDIR;
        return -1;
    }
    size_t len = strlen(path);
    while (len > 1U && path[len - 1U] == '/') path[--len] = '\0';
    char* slash = strrchr(path, '/');
    if (slash) {
        char saved = *slash;
        if (slash == path) slash[1] = '\0';
        else *slash = '\0';
        int parent_ok = 0;
        if (strcmp(path, "/") != 0) {
            char* copy = xstrdup(path);
            parent_ok = ensure_parents_recursive(copy, make_ancestor, options);
            free(copy);
        }
        if (slash != path) *slash = saved;
        if (parent_ok < 0) return -1;
    }
    if (make_ancestor(path, path, options) < 0) {
        if (errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
        return -1;
    }
    return 0;
}

bool make_dir_parents(char* dir, struct savewd* wd,
                      int (*make_ancestor)(const char*, const char*, void*),
                      void* options, mode_t mode,
                      void (*announce)(const char*, void*),
                      mode_t mode_bits, uid_t owner, gid_t group,
                      bool preserve_existing) {
    (void)wd; (void)mode_bits; (void)owner; (void)group; (void)preserve_existing;
    if (make_ancestor) {
        struct stat st;
        if (stat(dir, &st) == 0) {
            if (S_ISDIR(st.st_mode)) return true;
            error(0, EEXIST, "cannot create directory %s", quote(dir));
            return false;
        }
        char* copy = xstrdup(dir);
        size_t len = strlen(copy);
        while (len > 1U && copy[len - 1U] == '/') copy[--len] = '\0';
        char* slash = strrchr(copy, '/');
        if (slash && slash != copy) {
            *slash = '\0';
            int rc = ensure_parents_recursive(copy, make_ancestor, options);
            free(copy);
            if (rc < 0) {
                error(0, errno, "cannot create directory %s", quote(dir));
                return false;
            }
        } else {
            free(copy);
        }
    }
    if (mkdir(dir, mode) != 0) {
        if (make_ancestor && errno == EEXIST) {
            struct stat st;
            if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) return true;
        }
        error(0, errno, "cannot create directory %s", quote(dir));
        return false;
    }
    if (announce) announce(dir, options);
    return true;
}

int savewd_process_files(int n_files, char** file,
                         int (*act)(char*, struct savewd*, void*),
                         void* options) {
    struct savewd wd;
    savewd_init(&wd);
    int status = 0;
    for (int i = 0; i < n_files; i++) {
        int s = act(file[i], &wd, options);
        if (status < s) status = s;
    }
    return status;
}
