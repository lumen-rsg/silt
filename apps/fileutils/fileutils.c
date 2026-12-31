// Small Silt file tools. These are native utilities, separate from GNU coreutils.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char* program;
static int fail(const char* path) {
    fprintf(stderr, "%s: %s: %s\n", program, path, strerror(errno));
    return 1;
}

static int make_parents(const char* path) {
    char copy[257];
    struct stat info;
    if (stat(path, &info) == 0) {
        if (S_ISDIR(info.st_mode)) return 0;
        errno = ENOTDIR; return -1;
    }
    if (mkdir(path, 0777) == 0) return 0;
    if (errno != ENOENT) return -1;
    if (strlen(path) >= sizeof(copy)) { errno = ENAMETOOLONG; return -1; }
    strcpy(copy, path);
    size_t length = strlen(copy);
    while (length > 1 && copy[length - 1] == '/') copy[--length] = 0;
    char* slash = strrchr(copy, '/');
    if (!slash) return -1;
    if (slash == copy) slash[1] = 0;
    else *slash = 0;
    // Resolve the nearest existing granted ancestor. Namespace prefixes such
    // as /var need not themselves be visible through the session capability.
    if (make_parents(copy) < 0) return -1;
    return mkdir(path, 0777);
}

static int list(const char* path, int all) {
    struct stat info;
    if (stat(path, &info) < 0) return fail(path);
    if (!S_ISDIR(info.st_mode)) { puts(path); return 0; }
    DIR* directory = opendir(path);
    if (!directory) return fail(path);
    struct dirent* entry;
    errno = 0;
    while ((entry = readdir(directory))) {
        if (all || entry->d_name[0] != '.') puts(entry->d_name);
    }
    int error = errno;
    closedir(directory);
    errno = error;
    return error ? fail(path) : 0;
}

static int preserve_mode(int fd, const char* target, mode_t mode) {
    if (fchmod(fd, mode) == 0) return 0;
    if ((mode & ~0777U) != 0 && (errno == EPERM || errno == ENOTSUP || errno == EINVAL)) {
        if (fchmod(fd, mode & 0777U) == 0) return 0;
    }
    if (errno == ENOSYS) {
        if (chmod(target, mode) == 0) return 0;
        if ((mode & ~0777U) != 0 && (errno == EPERM || errno == ENOTSUP || errno == EINVAL)) {
            if (chmod(target, mode & 0777U) == 0) return 0;
        }
    }
    return -1;
}

static int copy(const char* source, const char* target) {
    struct stat a, b;
    int in = open(source, O_RDONLY);
    if (in < 0) return fail(source);
    if (fstat(in, &a) < 0) { int err = errno; close(in); errno = err; return fail(source); }
    if (!S_ISREG(a.st_mode)) { close(in); errno = EISDIR; return fail(source); }
    if (stat(target, &b) == 0) {
        if (a.st_dev == b.st_dev && a.st_ino == b.st_ino) {
            close(in);
            errno = EINVAL;
            return fail(target);
        }
        if (!S_ISREG(b.st_mode)) { close(in); errno = EISDIR; return fail(target); }
    } else if (errno != ENOENT) {
        int err = errno;
        close(in);
        errno = err;
        return fail(target);
    }
    mode_t mode = a.st_mode & 07777U;
    int out = open(target, O_WRONLY | O_CREAT | O_TRUNC, mode & 0777U);
    if (out < 0) { close(in); return fail(target); }
    static char buffer[65536];
    int result = 0;
    ssize_t count;
    while ((count = read(in, buffer, sizeof(buffer))) > 0) {
        ssize_t sent = 0;
        while (sent < count) {
            ssize_t n = write(out, buffer + sent, (size_t)(count - sent));
            if (n <= 0) { if (!n) errno = EIO; result = fail(target); break; }
            sent += n;
        }
        if (result) break;
    }
    if (count < 0) result = fail(source);
    if (!result && preserve_mode(out, target, mode) < 0) result = fail(target);
    if (!result && fsync(out) < 0) result = fail(target);
    close(in);
    if (close(out) < 0) result = fail(target);
    return result;
}

int main(int argc, char** argv) {
    program = strrchr(argv[0], '/');
    program = program ? program + 1 : argv[0];
    if (!strcmp(program, "fileutils") && argc > 1) { argc--; argv++; program = argv[0]; }
    int parents = 0, force = 0, all = 0, no_create = 0, first = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        const char* option = argv[first];
        if (!strcmp(option, "--")) { first++; break; }
        if (!strcmp(option, "--help")) {
            puts("Silt fileutils: mkdir [-p], rm [-f], rmdir, touch [-c], ls [-a], cp SRC DST, sync FILE...");
            puts("touch creates files; timestamps are not supported. rm is non-recursive.");
            return 0;
        }
        if (!strcmp(program, "mkdir") && !strcmp(option, "-p")) parents = 1;
        else if (!strcmp(program, "rm") && !strcmp(option, "-f")) force = 1;
        else if (!strcmp(program, "ls") && !strcmp(option, "-a")) all = 1;
        else if (!strcmp(program, "touch") && !strcmp(option, "-c")) no_create = 1;
        else { fprintf(stderr, "%s: unsupported option: %s\n", program, option); return 2; }
    }
    if (!strcmp(program, "cp")) {
        if (argc - first != 2) { fputs("cp: requires source and destination\n", stderr); return 2; }
        return copy(argv[first], argv[first+1]);
    }
    if (first == argc && !strcmp(program, "ls")) return list(".", all);
    if (first == argc) { if (force) return 0; fprintf(stderr, "%s: missing operand\n", program); return 2; }
    int result = 0;
    for (int i = first; i < argc; i++) {
        int status;
        if (!strcmp(program, "ls")) { result |= list(argv[i], all); continue; }
        if (!strcmp(program, "mkdir")) status = parents ? make_parents(argv[i]) : mkdir(argv[i], 0777);
        else if (!strcmp(program, "rmdir")) status = rmdir(argv[i]);
        else if (!strcmp(program, "rm")) {
            status = unlink(argv[i]);
            if (status < 0 && force && errno == ENOENT) status = 0;
        } else if (!strcmp(program, "touch")) {
            struct stat info;
            status = stat(argv[i], &info);
            if (status < 0 && errno == ENOENT) {
                if (no_create) status = 0;
                else { int fd = open(argv[i], O_WRONLY | O_CREAT, 0666); status = fd < 0 ? -1 : close(fd); }
            }
        } else if (!strcmp(program, "sync")) {
            int fd = open(argv[i], O_RDWR);
            status = fd < 0 ? -1 : fsync(fd);
            if (fd >= 0) close(fd);
        } else { fprintf(stderr, "fileutils: unknown command: %s\n", program); return 2; }
        if (status < 0) result |= fail(argv[i]);
    }
    return result;
}
