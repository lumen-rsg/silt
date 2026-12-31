#include "pkgd_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

static int is_fixed_mount_ancestor(const char* p) {
    return strcmp(p, "/sysroot") == 0 ||
           strcmp(p, "/sysroot/usr") == 0 ||
           strcmp(p, "/sysroot/etc") == 0 ||
           strcmp(p, "/sysroot/boot") == 0 ||
           strcmp(p, "/var") == 0 ||
           strcmp(p, "/var/lib") == 0;
}

int pkgd_ensure_dir(const char* path) {
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    struct stat st;
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (!is_fixed_mount_ancestor(tmp)) {
                if (lstat(tmp, &st) == 0) {
                    if (!S_ISDIR(st.st_mode)) return -1;
                } else {
                    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
                    if (lstat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
                }
            }
            tmp[i] = '/';
        }
    }
    if (!is_fixed_mount_ancestor(tmp)) {
        if (lstat(tmp, &st) == 0) {
            if (!S_ISDIR(st.st_mode)) return -1;
            return 0;
        }
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
        if (lstat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) return -1;
    }
    return 0;
}

static int ensure_parent_dir(const char* file_path) {
    const char* slash = strrchr(file_path, '/');
    if (!slash || slash == file_path) return 0;
    size_t plen = (size_t)(slash - file_path);
    char* dir = malloc(plen + 1);
    if (!dir) return -1;
    memcpy(dir, file_path, plen);
    dir[plen] = '\0';
    int rc = pkgd_ensure_dir(dir);
    free(dir);
    return rc;
}

static int pkgd_path_is_allowed(const char* pkg_path) {
    if (!pkg_path || pkg_path[0] != '/') return 0;
    size_t len = strlen(pkg_path);
    if (len < 2 || len >= 480) return 0;
    if (pkg_path[len - 1] == '/') return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)pkg_path[i];
        if (c < 0x20U || c == 0x7fU || c == '\\') return 0;
        if (c == '/' && i + 1 < len && pkg_path[i + 1] == '/') return 0;
    }
    if (strstr(pkg_path, "..") != NULL) return 0;
    /* Reject any "." or ".." path component */
    const char* p = pkg_path + 1;
    while (*p) {
        const char* slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        if (clen == 0 || (clen == 1 && p[0] == '.') || (clen == 2 && p[0] == '.' && p[1] == '.')) {
            return 0;
        }
        if (!slash) break;
        p = slash + 1;
    }
    if (strncmp(pkg_path, "/bin/", 5) == 0 && pkg_path[5] != '\0') return 1;
    if (strncmp(pkg_path, "/lib/", 5) == 0 && pkg_path[5] != '\0') return 1;
    if (strcmp(pkg_path, "/boot/neva") == 0 ||
        (strncmp(pkg_path, "/boot/neva/", 11) == 0 && pkg_path[11] != '\0')) {
        return 1;
    }
    if (strncmp(pkg_path, "/usr/libexec/", 13) == 0 && pkg_path[13] != '\0') return 1;
    if (strncmp(pkg_path, "/usr/share/", 11) == 0 && pkg_path[11] != '\0') return 1;
    if (strncmp(pkg_path, "/etc/conf.d/", 12) == 0 && pkg_path[12] != '\0') return 1;
    return 0;
}

static int validate_symlink_target(const char* link_pkg_path, const uint8_t* data, uint64_t size) {
    if (!link_pkg_path || !data || size == 0 || size >= 512) return -1;
    char target[512];
    for (uint64_t i = 0; i < size; i++) {
        unsigned char c = data[i];
        if (c < 0x20U || c == 0x7fU || c == '\\') return -1;
        target[i] = (char)c;
    }
    target[size] = '\0';

    char combined[1024];
    if (target[0] == '/') {
        int n = snprintf(combined, sizeof(combined), "%s", target);
        if (n <= 0 || (size_t)n >= sizeof(combined)) return -1;
    } else {
        const char* slash = strrchr(link_pkg_path, '/');
        if (!slash) return -1;
        size_t dlen = (slash == link_pkg_path) ? 1U : (size_t)(slash - link_pkg_path);
        int n = snprintf(combined, sizeof(combined), "%.*s/%s", (int)dlen, link_pkg_path, target);
        if (n <= 0 || (size_t)n >= sizeof(combined)) return -1;
    }

    /* Normalize '.' and '..' components; reject escaping root */
    const char* comps[64];
    size_t clens[64];
    size_t depth = 0;
    const char* p = combined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - start);
        if (clen == 1 && start[0] == '.') {
            continue;
        }
        if (clen == 2 && start[0] == '.' && start[1] == '.') {
            if (depth == 0) return -1;
            depth--;
            continue;
        }
        if (depth >= 64) return -1;
        comps[depth] = start;
        clens[depth] = clen;
        depth++;
    }
    if (depth == 0) return -1;

    char norm[512];
    size_t pos = 0;
    for (size_t i = 0; i < depth; i++) {
        if (pos + 1 + clens[i] >= sizeof(norm)) return -1;
        norm[pos++] = '/';
        memcpy(norm + pos, comps[i], clens[i]);
        pos += clens[i];
    }
    norm[pos] = '\0';
    return pkgd_path_is_allowed(norm) ? 0 : -1;
}

int pkgd_sysroot_path(const char* pkg_path, char* out, size_t out_sz) {
    if (!pkgd_path_is_allowed(pkg_path)) return -1;
    int n = snprintf(out, out_sz, "%s%s", PKGD_SYSROOT_PREFIX, pkg_path);
    if (n < 0 || (size_t)n >= out_sz) return -1;
    return 0;
}

#define PKGD_TX_COPY_BUF_SZ 262144U

/* Copy regular file without per-file fsync (transaction commits issue phase-level sync()). */
static int copy_file_contents_buf(const char* src,
                                  const char* dst,
                                  uint32_t mode,
                                  int skip_ensure_parent,
                                  uint8_t* scratch,
                                  size_t scratch_sz) {
    int in_fd = open(src, O_RDONLY | O_NOFOLLOW);
    if (in_fd < 0) return -1;
    struct stat ist;
    if (fstat(in_fd, &ist) != 0 || !S_ISREG(ist.st_mode)) {
        close(in_fd);
        return -1;
    }
    if (!skip_ensure_parent && ensure_parent_dir(dst) != 0) {
        close(in_fd);
        return -1;
    }
    mode_t want_mode = (mode_t)(mode & 0777U);
    mode_t old_um = umask(0);
    int created_fresh = 1;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, want_mode);
    if (out_fd < 0 && errno == EEXIST) {
        created_fresh = 0;
        out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, want_mode);
    }
    umask(old_um);
    if (out_fd < 0) {
        close(in_fd);
        return -1;
    }
    if (!created_fresh) {
        (void)fchmod(out_fd, want_mode);
    }

    uint8_t* heap_buf = NULL;
    uint8_t* buf = scratch;
    size_t buf_sz = scratch_sz;
    if (!buf || buf_sz == 0) {
        buf_sz = 65536U;
        heap_buf = malloc(buf_sz);
        if (!heap_buf) {
            close(in_fd);
            close(out_fd);
            return -1;
        }
        buf = heap_buf;
    }
    for (;;) {
        ssize_t r = read(in_fd, buf, buf_sz);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(heap_buf);
            close(in_fd);
            close(out_fd);
            return -1;
        }
        if (r == 0) break;
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out_fd, buf + off, (size_t)(r - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                free(heap_buf);
                close(in_fd);
                close(out_fd);
                return -1;
            }
            if (w == 0) {
                free(heap_buf);
                close(in_fd);
                close(out_fd);
                return -1;
            }
            off += w;
        }
    }
    free(heap_buf);
    close(out_fd);
    close(in_fd);
    return 0;
}

static int ensure_parent_dir_cached(const char* file_path, char* last_parent, size_t last_parent_sz) {
    const char* slash = strrchr(file_path, '/');
    if (!slash || slash == file_path) return 0;
    size_t len = (size_t)(slash - file_path);
    if (len >= 512) return -1;
    char dir[512];
    memcpy(dir, file_path, len);
    dir[len] = '\0';
    if (last_parent && last_parent_sz > 0 && strcmp(dir, last_parent) == 0) {
        return 0;
    }
    if (pkgd_ensure_dir(dir) != 0) return -1;
    if (last_parent && len < last_parent_sz) {
        memcpy(last_parent, dir, len + 1);
    }
    return 0;
}

static void pkgd_fsync_barrier(const char* path) {
    /* SYS_sync is a no-op on Silt; fsync() on a writable NevFS file issues
     * REMOTE_FILE_RPC_SYNC to flush pending filesystem journal state. */
    int synced = 0;
    if (path && path[0] != '\0') {
        int fd = open(path, O_RDWR | O_NOFOLLOW);
        if (fd >= 0) {
            if (fsync(fd) == 0) synced = 1;
            close(fd);
        }
    }
    if (!synced && (!path || strcmp(path, PKGD_DB_PATH) != 0)) {
        int fd = open(PKGD_DB_PATH, O_RDWR | O_NOFOLLOW);
        if (fd >= 0) {
            (void)fsync(fd);
            close(fd);
        }
    }
    sync();
}

static int copy_symlink_backup(const char* src, const char* dst) {
    char target[512];
    ssize_t rlen = readlink(src, target, sizeof(target) - 1);
    if (rlen <= 0 || (size_t)rlen >= sizeof(target)) return -1;
    target[rlen] = '\0';
    unlink(dst);
    return symlink(target, dst) == 0 ? 0 : -1;
}

static int restore_symlink_atomic(const char* bk_path,
                                  const char* dst,
                                  char* last_parent,
                                  size_t last_parent_sz) {
    if (ensure_parent_dir_cached(dst, last_parent, last_parent_sz) != 0) return -1;
    struct stat dst_st;
    if (lstat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
        return -1;
    }
    char target[512];
    ssize_t rlen = readlink(bk_path, target, sizeof(target) - 1);
    if (rlen <= 0 || (size_t)rlen >= sizeof(target)) return -1;
    target[rlen] = '\0';

    char tmp_dst[576];
    int tn = snprintf(tmp_dst, sizeof(tmp_dst), "%s.pkgtmp", dst);
    if (tn > 0 && (size_t)tn < sizeof(tmp_dst)) {
        unlink(tmp_dst);
        if (symlink(target, tmp_dst) == 0) {
            if (rename(tmp_dst, dst) == 0) {
                if (last_parent && last_parent_sz > 0) last_parent[0] = '\0';
                return 0;
            }
            unlink(dst);
            if (rename(tmp_dst, dst) == 0) {
                if (last_parent && last_parent_sz > 0) last_parent[0] = '\0';
                return 0;
            }
            unlink(tmp_dst);
        }
    }
    unlink(dst);
    if (symlink(target, dst) == 0) {
        if (last_parent && last_parent_sz > 0) last_parent[0] = '\0';
        return 0;
    }
    return -1;
}

static int copy_file_atomic_buf(const char* src,
                                const char* dst,
                                uint32_t mode,
                                char* last_parent,
                                size_t last_parent_sz,
                                uint8_t* scratch,
                                size_t scratch_sz) {
    if (ensure_parent_dir_cached(dst, last_parent, last_parent_sz) != 0) return -1;
    struct stat dst_st;
    if (lstat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
        return -1;
    }
    char tmp_dst[576];
    int tn = snprintf(tmp_dst, sizeof(tmp_dst), "%s.pkgtmp", dst);
    if (tn > 0 && (size_t)tn < sizeof(tmp_dst)) {
        unlink(tmp_dst);
        if (copy_file_contents_buf(src, tmp_dst, mode, 1, scratch, scratch_sz) == 0) {
            if (rename(tmp_dst, dst) == 0) {
                return 0;
            }
            unlink(dst);
            if (rename(tmp_dst, dst) == 0) {
                return 0;
            }
            unlink(tmp_dst);
        }
    }
    return copy_file_contents_buf(src, dst, mode, 1, scratch, scratch_sz);
}

static int move_or_copy_file_buf(const char* src,
                                 const char* dst,
                                 uint32_t mode,
                                 int skip_lstat_dst,
                                 char* last_parent,
                                 size_t last_parent_sz,
                                 uint8_t* scratch,
                                 size_t scratch_sz) {
    if (ensure_parent_dir_cached(dst, last_parent, last_parent_sz) != 0) return -1;
    if (!skip_lstat_dst) {
        struct stat dst_st;
        if (lstat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
            return -1;
        }
    }
    if (rename(src, dst) == 0) {
        (void)chmod(dst, (mode_t)(mode & 0777U));
        return 0;
    }
    int rerr = errno;
    if (rerr != EXDEV) {
        if (rerr == EEXIST || rerr == EPERM || rerr == EACCES || rerr == ENOTEMPTY) {
            unlink(dst);
            if (rename(src, dst) == 0) {
                (void)chmod(dst, (mode_t)(mode & 0777U));
                return 0;
            }
            rerr = errno;
        }
    }
    /* Cross-device or fallback copy: write to sibling temp file and atomically rename
     * so live dst is never unlinked before the new file is complete. */
    char tmp_dst[576];
    int tn = snprintf(tmp_dst, sizeof(tmp_dst), "%s.pkgtmp", dst);
    if (tn > 0 && (size_t)tn < sizeof(tmp_dst)) {
        unlink(tmp_dst);
        if (copy_file_contents_buf(src, tmp_dst, mode, 1, scratch, scratch_sz) == 0) {
            if (rename(tmp_dst, dst) == 0) {
                unlink(src);
                return 0;
            }
            unlink(dst);
            if (rename(tmp_dst, dst) == 0) {
                unlink(src);
                return 0;
            }
            unlink(tmp_dst);
        }
    }
    if (copy_file_contents_buf(src, dst, mode, 1, scratch, scratch_sz) == 0) {
        unlink(src);
        return 0;
    }
    return -1;
}

static int write_file_direct(const char* dst, const uint8_t* data, uint64_t len, uint32_t mode) {
    mode_t want_mode = (mode_t)(mode & 0777U);
    mode_t old_um = umask(0);
    int created_fresh = 1;
    int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, want_mode);
    if (fd < 0 && errno == EEXIST) {
        created_fresh = 0;
        fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, want_mode);
    }
    umask(old_um);
    if (fd < 0) return -1;
    if (!created_fresh) {
        (void)fchmod(fd, want_mode);
    }
    uint64_t off = 0;
    while (off < len) {
        size_t chunk = (len - off > 65536ULL) ? 65536U : (size_t)(len - off);
        ssize_t w = write(fd, data + off, chunk);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (w == 0) {
            close(fd);
            return -1;
        }
        off += (uint64_t)w;
    }
    close(fd);
    return 0;
}

static int write_file_cached(const char* dst,
                             const uint8_t* data,
                             uint64_t len,
                             uint32_t mode,
                             char* last_parent,
                             size_t last_parent_sz) {
    if (ensure_parent_dir_cached(dst, last_parent, last_parent_sz) != 0) return -1;
    struct stat dst_st;
    if (lstat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode)) {
        return -1;
    }
    char tmp_dst[576];
    int tn = snprintf(tmp_dst, sizeof(tmp_dst), "%s.pkgtmp", dst);
    if (tn > 0 && (size_t)tn < sizeof(tmp_dst)) {
        unlink(tmp_dst);
        if (write_file_direct(tmp_dst, data, len, mode) == 0) {
            if (rename(tmp_dst, dst) == 0) {
                return 0;
            }
            unlink(dst);
            if (rename(tmp_dst, dst) == 0) {
                return 0;
            }
            unlink(tmp_dst);
        }
    }
    return write_file_direct(dst, data, len, mode);
}

static int write_staged_file(const char* dst, const uint8_t* data, uint64_t len, uint32_t mode) {
    return write_file_cached(dst, data, len, mode, NULL, 0);
}

static void sb_app(char** buf, size_t* len, size_t* cap, const char* s) {
    size_t slen = strlen(s);
    if (*len + slen + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 512 : *cap;
        while (ncap < *len + slen + 1) ncap *= 2;
        char* nb = realloc(*buf, ncap);
        if (!nb) return;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, slen);
    *len += slen;
    (*buf)[*len] = '\0';
}

static char* serialize_pkg_meta_json(const PkgPackage* pkg) {
    if (!pkg) return NULL;
    if (pkg->raw_manifest_json) return strdup(pkg->raw_manifest_json);
    char* b = NULL;
    size_t l = 0, c = 0;
    char num[64];
    sb_app(&b, &l, &c, "{\"name\":");
    pkgd_json_append_escaped(&b, &l, &c, pkg->name);
    sb_app(&b, &l, &c, ",\"version\":");
    pkgd_json_append_escaped(&b, &l, &c, pkg->version);
    snprintf(num, sizeof(num), ",\"release\":%lld,\"arch\":", (long long)pkg->release);
    sb_app(&b, &l, &c, num);
    pkgd_json_append_escaped(&b, &l, &c, pkg->arch ? pkg->arch : "aarch64");
    sb_app(&b, &l, &c, ",\"summary\":");
    pkgd_json_append_escaped(&b, &l, &c, pkg->summary ? pkg->summary : "");
    sb_app(&b, &l, &c, ",\"license\":");
    pkgd_json_append_escaped(&b, &l, &c, pkg->license ? pkg->license : "");

    sb_app(&b, &l, &c, ",\"provides\":[");
    for (size_t i = 0; i < pkg->provides_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        pkgd_json_append_escaped(&b, &l, &c, pkg->provides[i]);
    }
    sb_app(&b, &l, &c, "],\"requires\":[");
    for (size_t i = 0; i < pkg->requires_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        pkgd_json_append_escaped(&b, &l, &c, pkg->requires[i]);
    }
    sb_app(&b, &l, &c, "],\"conflicts\":[");
    for (size_t i = 0; i < pkg->conflicts_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        pkgd_json_append_escaped(&b, &l, &c, pkg->conflicts[i]);
    }
    sb_app(&b, &l, &c, "],\"files\":[");
    for (size_t i = 0; i < pkg->files_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        sb_app(&b, &l, &c, "{\"path\":");
        pkgd_json_append_escaped(&b, &l, &c, pkg->files[i].path);
        snprintf(num, sizeof(num), ",\"mode\":\"0%o\",\"size\":%llu,\"sha256\":",
                 pkg->files[i].mode,
                 (unsigned long long)pkg->files[i].size);
        sb_app(&b, &l, &c, num);
        pkgd_json_append_escaped(&b, &l, &c, pkg->files[i].sha256_hex);
        if (pkg->files[i].is_config) sb_app(&b, &l, &c, ",\"config\":true");
        sb_app(&b, &l, &c, "}");
    }
    sb_app(&b, &l, &c, "]}");
    return b;
}

static ssize_t find_step_index(const PkgdTxStep* steps, size_t step_count, const char* pkg_name) {
    if (!pkg_name) return -1;
    for (size_t i = 0; i < step_count; i++) {
        if (steps[i].pkg_name && strcmp(steps[i].pkg_name, pkg_name) == 0) {
            return (ssize_t)i;
        }
    }
    return -1;
}

static int rollback_tx_files(sqlite3* db, int64_t tx_id) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT path, existed, backup_path, old_mode FROM tx_file_backups WHERE tx_id = ?1",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, tx_id);
    uint8_t* copy_buf = malloc(PKGD_TX_COPY_BUF_SZ);
    char last_parent[512] = {0};
    int failed = 0;
    int step_rc = SQLITE_DONE;
    while ((step_rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char* pkg_path = (const char*)sqlite3_column_text(st, 0);
        int existed = sqlite3_column_int(st, 1);
        const char* backup_path = (const char*)sqlite3_column_text(st, 2);
        uint32_t old_mode = (uint32_t)sqlite3_column_int64(st, 3);
        char sys_path[512];
        if (pkgd_sysroot_path(pkg_path, sys_path, sizeof(sys_path)) != 0) {
            failed = 1;
            continue;
        }
        if (!existed) {
            if (unlink(sys_path) != 0 && errno != ENOENT) {
                failed = 1;
            }
        } else if (backup_path) {
            struct stat bst;
            int is_symlink_bk = S_ISLNK(old_mode) ||
                                (lstat(backup_path, &bst) == 0 && S_ISLNK(bst.st_mode));
            if (is_symlink_bk) {
                if (restore_symlink_atomic(backup_path, sys_path, last_parent, sizeof(last_parent)) != 0) {
                    failed = 1;
                }
            } else {
                /* Copy backups atomically without deleting backup_path so interrupted
                 * recovery/undo remains idempotent until the caller removes undo_dir. */
                uint32_t perm = (old_mode & 0777U) ? (old_mode & 0777U) : 0644U;
                if (copy_file_atomic_buf(backup_path, sys_path, perm,
                                         last_parent, sizeof(last_parent),
                                         copy_buf, copy_buf ? PKGD_TX_COPY_BUF_SZ : 0) != 0) {
                    failed = 1;
                }
            }
        } else {
            failed = 1;
        }
    }
    if (step_rc != SQLITE_DONE) failed = 1;
    sqlite3_finalize(st);
    free(copy_buf);
    return failed ? -1 : 0;
}

static void append_note(char* notes, size_t notes_sz, const char* msg) {
    if (!notes || notes_sz == 0 || !msg) return;
    size_t cur = strlen(notes);
    if (cur + 1 >= notes_sz) return;
    snprintf(notes + cur, notes_sz - cur, "%s", msg);
}

/* O(log F) file-entry index: uses direct binary search if already sorted, else sorts pointers */
typedef struct {
    PkgFileEntry** sorted;
    const PkgPackage* pkg;
    size_t count;
    int directly_sorted;
} PkgFileIndex;

static int cmp_file_entry_ptr(const void* a, const void* b) {
    const PkgFileEntry* fa = *(const PkgFileEntry* const*)a;
    const PkgFileEntry* fb = *(const PkgFileEntry* const*)b;
    const char* pa = (fa && fa->path) ? fa->path : "";
    const char* pb = (fb && fb->path) ? fb->path : "";
    return strcmp(pa, pb);
}

static void pkg_file_index_init(PkgFileIndex* idx, const PkgPackage* pkg) {
    memset(idx, 0, sizeof(*idx));
    if (!pkg || pkg->files_count == 0) return;
    idx->pkg = pkg;
    idx->count = pkg->files_count;
    int sorted = 1;
    for (size_t i = 1; i < pkg->files_count; i++) {
        const char* prev = pkg->files[i - 1].path ? pkg->files[i - 1].path : "";
        const char* cur = pkg->files[i].path ? pkg->files[i].path : "";
        if (strcmp(prev, cur) > 0) {
            sorted = 0;
            break;
        }
    }
    if (sorted) {
        idx->directly_sorted = 1;
        return;
    }
    idx->sorted = malloc(pkg->files_count * sizeof(PkgFileEntry*));
    if (!idx->sorted) return;
    for (size_t i = 0; i < pkg->files_count; i++) {
        idx->sorted[i] = &pkg->files[i];
    }
    qsort(idx->sorted, pkg->files_count, sizeof(PkgFileEntry*), cmp_file_entry_ptr);
}

static void pkg_file_index_free(PkgFileIndex* idx) {
    free(idx->sorted);
    memset(idx, 0, sizeof(*idx));
}

static PkgFileEntry* pkg_file_index_find(const PkgFileIndex* idx, const char* path) {
    if (!idx || !idx->pkg || idx->count == 0 || !path) return NULL;
    if (idx->directly_sorted) {
        size_t lo = 0, hi = idx->count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2U;
            const char* mp = idx->pkg->files[mid].path ? idx->pkg->files[mid].path : "";
            int c = strcmp(mp, path);
            if (c == 0) return &idx->pkg->files[mid];
            if (c < 0) lo = mid + 1U;
            else hi = mid;
        }
        return NULL;
    }
    if (idx->sorted) {
        size_t lo = 0, hi = idx->count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2U;
            const char* mp = idx->sorted[mid]->path ? idx->sorted[mid]->path : "";
            int c = strcmp(mp, path);
            if (c == 0) return idx->sorted[mid];
            if (c < 0) lo = mid + 1U;
            else hi = mid;
        }
        return NULL;
    }
    for (size_t i = 0; i < idx->count; i++) {
        if (idx->pkg->files[i].path && strcmp(idx->pkg->files[i].path, path) == 0) {
            return &idx->pkg->files[i];
        }
    }
    return NULL;
}

static void remove_dir_recursive(const char* dir_path, size_t* out_files, uint64_t* out_bytes) {
    DIR* dir = opendir(dir_path);
    if (!dir) return;
    struct dirent* de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[512];
        snprintf(child, sizeof(child), "%s/%s", dir_path, de->d_name);
        struct stat st;
        if (lstat(child, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                remove_dir_recursive(child, out_files, out_bytes);
            } else if (unlink(child) == 0) {
                if (out_files) (*out_files)++;
                if (out_bytes && S_ISREG(st.st_mode)) (*out_bytes) += (uint64_t)st.st_size;
            }
        }
    }
    closedir(dir);
    rmdir(dir_path);
}

void pkgd_remove_dir_tree(const char* path) {
    if (path && *path) remove_dir_recursive(path, NULL, NULL);
}

int pkgd_stage_pkg_files(PkgPackage* pkg, const char* dl_stage_dir, size_t step_idx, char* err, size_t err_sz) {
    if (!pkg || !dl_stage_dir) return 0;
    for (size_t f = 0; f < pkg->files_count; f++) {
        PkgFileEntry* fe = &pkg->files[f];
        if (S_ISLNK(fe->mode) || !fe->data) continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/p%zu_f%zu", dl_stage_dir, step_idx, f);
        if (write_staged_file(path, fe->data, fe->size, fe->mode) != 0) {
            snprintf(err, err_sz, "failed staging %s", fe->path);
            return -1;
        }
        fe->staged_path = strdup(path);
        if (!fe->staged_path) {
            snprintf(err, err_sz, "out of memory");
            return -1;
        }
        free(fe->data);
        fe->data = NULL;
    }
    return 0;
}

static void prune_empty_sysroot_parents(const char* sys_file_path, char* last_parent, size_t last_parent_sz) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", sys_file_path);
    char* first_slash = strrchr(tmp, '/');
    if (!first_slash || first_slash == tmp) return;
    *first_slash = '\0';
    if (last_parent && last_parent_sz > 0 && strcmp(tmp, last_parent) == 0) {
        return;
    }
    if (last_parent && last_parent_sz > 0) {
        snprintf(last_parent, last_parent_sz, "%s", tmp);
    }
    for (;;) {
        if (strcmp(tmp, "/sysroot") == 0 ||
            strcmp(tmp, "/sysroot/bin") == 0 ||
            strcmp(tmp, "/sysroot/lib") == 0 ||
            strcmp(tmp, "/sysroot/usr") == 0 ||
            strcmp(tmp, "/sysroot/usr/share") == 0 ||
            strcmp(tmp, "/sysroot/etc") == 0 ||
            strcmp(tmp, "/sysroot/etc/conf.d") == 0) {
            break;
        }
        if (rmdir(tmp) != 0) break;
        char* slash = strrchr(tmp, '/');
        if (!slash || slash == tmp) break;
        *slash = '\0';
    }
}

static void prune_old_undo_dirs(sqlite3* db, int keep_count, size_t* out_files, uint64_t* out_bytes) {
    DIR* dir = opendir(PKGD_UNDO_DIR);
    if (!dir) return;
    int64_t min_keep_id = 0;
    if (keep_count > 0) {
        sqlite3_stmt* st = NULL;
        if (sqlite3_prepare_v2(
                db,
                "SELECT tx_id FROM transactions WHERE state = 'COMMITTED' ORDER BY tx_id DESC LIMIT 1 OFFSET ?1",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, keep_count - 1);
            if (sqlite3_step(st) == SQLITE_ROW) {
                min_keep_id = sqlite3_column_int64(st, 0);
            }
            sqlite3_finalize(st);
        }
    }
    int64_t pruned_ids[128];
    size_t pruned_cnt = 0;
    struct dirent* de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char* endp = NULL;
        int64_t tid = strtoll(de->d_name, &endp, 10);
        if (!endp || *endp != '\0' || tid <= 0) continue;
        int should_prune = (keep_count <= 0) || (min_keep_id > 0 && tid < min_keep_id);
        if (!should_prune) continue;
        char udir[512];
        snprintf(udir, sizeof(udir), "%s/%s", PKGD_UNDO_DIR, de->d_name);
        remove_dir_recursive(udir, out_files, out_bytes);
        if (pruned_cnt < sizeof(pruned_ids) / sizeof(pruned_ids[0])) {
            pruned_ids[pruned_cnt++] = tid;
        }
    }
    closedir(dir);

    if (pruned_cnt > 0 && sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK) {
        sqlite3_stmt* ust = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE tx_file_backups SET backup_path = NULL WHERE tx_id = ?1",
                               -1, &ust, NULL) == SQLITE_OK) {
            for (size_t i = 0; i < pruned_cnt; i++) {
                sqlite3_reset(ust);
                sqlite3_clear_bindings(ust);
                sqlite3_bind_int64(ust, 1, pruned_ids[i]);
                (void)sqlite3_step(ust);
            }
            sqlite3_finalize(ust);
        }
        (void)sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
    }
}

int pkgd_check_disk_space(const PkgdTxStep* steps,
                          size_t step_count,
                          const PkgCachedEntry* const* sources,
                          char* err,
                          size_t err_sz) {
    uint64_t dl_bytes = 0;
    uint64_t new_bytes = 0;
    uint64_t bk_bytes = 0;

    for (size_t i = 0; i < step_count; i++) {
        if (sources && sources[i] && sources[i]->comp_size > 0) {
            dl_bytes += (sources[i]->comp_size + 4095ULL) & ~4095ULL;
        }
        const PkgPackage* np = steps[i].new_pkg
                                   ? steps[i].new_pkg
                                   : (sources && sources[i] ? &sources[i]->pkg : NULL);
        const PkgPackage* op = steps[i].old_pkg;
        PkgFileIndex np_idx;
        pkg_file_index_init(&np_idx, np);

        if (np) {
            if (np->files_count > 0) {
                for (size_t f = 0; f < np->files_count; f++) {
                    if (!S_ISLNK(np->files[f].mode) && !np->files[f].staged_path) {
                        uint64_t blk_sz = (np->files[f].size + 4095ULL) & ~4095ULL;
                        if (blk_sz == 0) blk_sz = 4096ULL;
                        new_bytes += blk_sz;
                    }
                    char sys_path[512];
                    struct stat st;
                    if (pkgd_sysroot_path(np->files[f].path, sys_path, sizeof(sys_path)) == 0 &&
                        lstat(sys_path, &st) == 0 && S_ISREG(st.st_mode)) {
                        uint64_t blk_sz = ((uint64_t)st.st_size + 4095ULL) & ~4095ULL;
                        bk_bytes += blk_sz;
                    }
                }
            } else if (sources && sources[i] && sources[i]->raw_size > 0) {
                uint64_t blk_sz = (sources[i]->raw_size + 4095ULL) & ~4095ULL;
                new_bytes += blk_sz;
            }
        }
        if (op) {
            for (size_t f = 0; f < op->files_count; f++) {
                if (np && pkg_file_index_find(&np_idx, op->files[f].path)) continue;
                if (!S_ISLNK(op->files[f].mode)) {
                    uint64_t blk_sz = (op->files[f].size + 4095ULL) & ~4095ULL;
                    bk_bytes += blk_sz;
                }
            }
        }
        pkg_file_index_free(&np_idx);
    }

    if (dl_bytes + new_bytes + bk_bytes > 0) {
        uint64_t required_bytes = dl_bytes + new_bytes + bk_bytes + 256ULL * 1024ULL;
        struct statfs sfs;
        if (statfs("/var/lib/pkg", &sfs) == 0 && sfs.f_bsize > 0) {
            uint64_t avail_bytes = (uint64_t)sfs.f_bavail * (uint64_t)sfs.f_bsize;
            if (avail_bytes < required_bytes) {
                char req_buf[32], av_buf[32];
                pkgd_format_size(required_bytes, req_buf, sizeof(req_buf));
                pkgd_format_size(avail_bytes, av_buf, sizeof(av_buf));
                snprintf(err, err_sz, "insufficient disk space: need %s, only %s available (try 'pkg clean')",
                         req_buf, av_buf);
                return -1;
            }
        }
    }
    return 0;
}

static void collect_icon_themes_from_pkg(const PkgPackage* pkg,
                                         char themes[16][64],
                                         size_t* nthemes) {
    static const char k_prefix[] = "/usr/share/icons/";
    const size_t prefix_len = sizeof(k_prefix) - 1;
    if (!pkg) return;

    for (size_t f = 0; f < pkg->files_count && *nthemes < 16; f++) {
        const char* p = pkg->files[f].path;
        if (strncmp(p, k_prefix, prefix_len) != 0) continue;
        const char* start = p + prefix_len;
        const char* slash = strchr(start, '/');
        size_t len = slash ? (size_t)(slash - start) : strlen(start);
        if (len == 0 || len >= 64) continue;
        if ((len == 1 && start[0] == '.') || (len == 2 && start[0] == '.' && start[1] == '.')) {
            continue;
        }
        int seen = 0;
        for (size_t t = 0; t < *nthemes; t++) {
            if (strlen(themes[t]) == len && strncmp(themes[t], start, len) == 0) {
                seen = 1;
                break;
            }
        }
        if (!seen) {
            memcpy(themes[*nthemes], start, len);
            themes[*nthemes][len] = '\0';
            (*nthemes)++;
        }
    }
}

static void refresh_touched_icon_caches(const PkgdTxStep* steps, size_t step_count) {
    char themes[16][64];
    size_t nthemes = 0;
    for (size_t i = 0; i < step_count && nthemes < 16; i++) {
        collect_icon_themes_from_pkg(steps[i].new_pkg, themes, &nthemes);
        collect_icon_themes_from_pkg(steps[i].old_pkg, themes, &nthemes);
    }
    for (size_t t = 0; t < nthemes; t++) {
        char cache_path[128];
        char sys_path[512];
        snprintf(cache_path, sizeof(cache_path), "/usr/share/icons/%s/icon-theme.cache", themes[t]);
        if (pkgd_sysroot_path(cache_path, sys_path, sizeof(sys_path)) == 0) {
            (void)utimensat(AT_FDCWD, sys_path, NULL, 0);
        }
    }
}

typedef struct {
    const char* path;
    size_t step_idx;
} TxPathClaim;

static int cmp_tx_path_claim(const void* a, const void* b) {
    const TxPathClaim* ca = (const TxPathClaim*)a;
    const TxPathClaim* cb = (const TxPathClaim*)b;
    int c = strcmp(ca->path, cb->path);
    if (c != 0) return c;
    if (ca->step_idx < cb->step_idx) return -1;
    if (ca->step_idx > cb->step_idx) return 1;
    return 0;
}

static void free_step_indexes(PkgFileIndex* old_idxs, PkgFileIndex* new_idxs, size_t step_count) {
    for (size_t i = 0; i < step_count; i++) {
        if (old_idxs) pkg_file_index_free(&old_idxs[i]);
        if (new_idxs) pkg_file_index_free(&new_idxs[i]);
    }
    free(old_idxs);
    free(new_idxs);
}

static PkgFileEntry* find_file_in_indexes(const PkgFileIndex* idxs, size_t step_count, const char* path) {
    if (!idxs || !path) return NULL;
    for (size_t i = 0; i < step_count; i++) {
        PkgFileEntry* fe = pkg_file_index_find(&idxs[i], path);
        if (fe) return fe;
    }
    return NULL;
}

int pkgd_execute_tx_ex(sqlite3* db,
                       const char* op_name,
                       const PkgdTxStep* steps,
                       size_t step_count,
                       int skip_space_check,
                       int64_t* out_tx_id,
                       char* notes,
                       size_t notes_sz,
                       char* err,
                       size_t err_sz) {
    if (notes && notes_sz > 0) notes[0] = '\0';
    if (step_count == 0) {
        snprintf(err, err_sz, "nothing to do");
        return -1;
    }

    PkgFileIndex* old_idxs = calloc(step_count, sizeof(PkgFileIndex));
    PkgFileIndex* new_idxs = calloc(step_count, sizeof(PkgFileIndex));
    if (!old_idxs || !new_idxs) {
        free_step_indexes(old_idxs, new_idxs, step_count);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    size_t total_new_files = 0;
    for (size_t i = 0; i < step_count; i++) {
        pkg_file_index_init(&old_idxs[i], steps[i].old_pkg);
        pkg_file_index_init(&new_idxs[i], steps[i].new_pkg);
        if (steps[i].new_pkg) total_new_files += steps[i].new_pkg->files_count;
    }

    TxPathClaim* claims = NULL;
    size_t claim_count = 0;
    if (total_new_files > 0) {
        claims = malloc(total_new_files * sizeof(TxPathClaim));
        if (!claims) {
            free_step_indexes(old_idxs, new_idxs, step_count);
            snprintf(err, err_sz, "out of memory");
            return -1;
        }
    }

    /* Validate paths, mode bits, symlink targets, and check file ownership conflicts:
     * (a) intra-transaction / intra-package collisions,
     * (b) conflicts with installed or co-upgraded packages that still own a path,
     * (c) untracked pre-existing files or directories on /sysroot. */
    sqlite3_stmt* owner_st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT pkg_name FROM pkg_files WHERE path = ?1", -1, &owner_st, NULL) !=
        SQLITE_OK) {
        free(claims);
        free_step_indexes(old_idxs, new_idxs, step_count);
        snprintf(err, err_sz, "database error preparing file conflict query");
        return -1;
    }
    for (size_t i = 0; i < step_count; i++) {
        PkgPackage* np = steps[i].new_pkg;
        if (!np) continue;
        for (size_t f = 0; f < np->files_count; f++) {
            PkgFileEntry* fe = &np->files[f];
            fe->save_pkgnew = 0;
            char sys_path[512];
            if (pkgd_sysroot_path(fe->path, sys_path, sizeof(sys_path)) != 0) {
                snprintf(err, err_sz, "disallowed package file path: %s", fe->path ? fe->path : "(null)");
                goto fail_preflight;
            }
            if ((fe->mode & 07000U) != 0) {
                snprintf(err, err_sz, "disallowed special mode bits (0%o) on %s",
                         (unsigned)(fe->mode & 07777U), fe->path);
                goto fail_preflight;
            }
            if (S_ISLNK(fe->mode)) {
                if (validate_symlink_target(fe->path, fe->data, fe->size) != 0) {
                    snprintf(err, err_sz, "disallowed symlink target for %s", fe->path);
                    goto fail_preflight;
                }
            }
            claims[claim_count].path = fe->path;
            claims[claim_count].step_idx = i;
            claim_count++;

            sqlite3_reset(owner_st);
            sqlite3_clear_bindings(owner_st);
            sqlite3_bind_text(owner_st, 1, fe->path, -1, SQLITE_STATIC);
            int owned_by_self = 0;
            int owned_by_released = 0;
            int sstep = SQLITE_DONE;
            while ((sstep = sqlite3_step(owner_st)) == SQLITE_ROW) {
                const char* owner = (const char*)sqlite3_column_text(owner_st, 0);
                if (!owner) continue;
                if (strcmp(owner, steps[i].pkg_name) == 0) {
                    owned_by_self = 1;
                    continue;
                }
                ssize_t oidx = find_step_index(steps, step_count, owner);
                if (oidx < 0) {
                    char owner_copy[128];
                    snprintf(owner_copy, sizeof(owner_copy), "%s", owner);
                    snprintf(err, err_sz, "file %s conflicts with installed package %s", fe->path, owner_copy);
                    goto fail_preflight;
                }
                if (steps[oidx].new_pkg != NULL &&
                    pkg_file_index_find(&new_idxs[oidx], fe->path) != NULL) {
                    char owner_copy[128];
                    snprintf(owner_copy, sizeof(owner_copy), "%s", owner);
                    snprintf(err, err_sz, "file %s conflicts with co-upgraded package %s", fe->path, owner_copy);
                    goto fail_preflight;
                }
                owned_by_released = 1;
            }
            if (sstep != SQLITE_DONE) {
                snprintf(err, err_sz, "database error checking file conflict");
                goto fail_preflight;
            }

            struct stat live_st;
            if (lstat(sys_path, &live_st) == 0) {
                if (S_ISDIR(live_st.st_mode)) {
                    snprintf(err, err_sz, "file %s conflicts with existing directory", fe->path);
                    goto fail_preflight;
                }
                if (!owned_by_self && !owned_by_released) {
                    snprintf(err, err_sz,
                             "file %s already exists on filesystem and is not owned by any tracked package",
                             fe->path);
                    goto fail_preflight;
                }
            }
        }
    }
    sqlite3_finalize(owner_st);
    owner_st = NULL;

    if (claim_count > 1) {
        qsort(claims, claim_count, sizeof(TxPathClaim), cmp_tx_path_claim);
        for (size_t k = 0; k + 1 < claim_count; k++) {
            if (strcmp(claims[k].path, claims[k + 1].path) == 0) {
                if (claims[k].step_idx == claims[k + 1].step_idx) {
                    snprintf(err, err_sz, "package %s contains duplicate file path %s",
                             steps[claims[k].step_idx].pkg_name, claims[k].path);
                } else {
                    snprintf(err, err_sz, "file %s conflicts between packages %s and %s in transaction",
                             claims[k].path,
                             steps[claims[k].step_idx].pkg_name,
                             steps[claims[k + 1].step_idx].pkg_name);
                }
                goto fail_preflight;
            }
        }
    }
    free(claims);
    claims = NULL;

    if (!skip_space_check && pkgd_check_disk_space(steps, step_count, NULL, err, err_sz) != 0) {
        free_step_indexes(old_idxs, new_idxs, step_count);
        return -1;
    }

    char summary[512] = {0};
    for (size_t i = 0; i < step_count; i++) {
        char part[128];
        const char* act = steps[i].action == PKGD_STEP_INSTALL
                              ? "install"
                              : (steps[i].action == PKGD_STEP_UPGRADE ? "upgrade" : "remove");
        const char* ver = steps[i].new_pkg ? steps[i].new_pkg->version
                                           : (steps[i].old_pkg ? steps[i].old_pkg->version : "");
        snprintf(part, sizeof(part), "%s%s %s-%s", i > 0 ? ", " : "", act, steps[i].pkg_name, ver);
        strncat(summary, part, sizeof(summary) - strlen(summary) - 1);
    }

    /* Commit 1: INSERT transactions + ALL tx_ops in ONE SQLite transaction */
    char** old_jsons = calloc(step_count, sizeof(char*));
    char** new_jsons = calloc(step_count, sizeof(char*));
    if (!old_jsons || !new_jsons) {
        free(old_jsons);
        free(new_jsons);
        free_step_indexes(old_idxs, new_idxs, step_count);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    for (size_t i = 0; i < step_count; i++) {
        old_jsons[i] = serialize_pkg_meta_json(steps[i].old_pkg);
        new_jsons[i] = serialize_pkg_meta_json(steps[i].new_pkg);
    }
    int64_t tx_id = 0;
    int brc_tx = pkgd_db_begin_tx_batch(db, op_name, summary, "STAGING",
                                        steps, step_count, old_jsons, new_jsons, &tx_id);
    for (size_t i = 0; i < step_count; i++) {
        free(old_jsons[i]);
        free(new_jsons[i]);
    }
    free(old_jsons);
    free(new_jsons);
    if (brc_tx != 0) {
        free_step_indexes(old_idxs, new_idxs, step_count);
        snprintf(err, err_sz, "failed to create transaction record");
        return -1;
    }

    char undo_dir[256];
    snprintf(undo_dir, sizeof(undo_dir), "%s/%lld", PKGD_UNDO_DIR, (long long)tx_id);
    if (pkgd_ensure_dir(undo_dir) != 0) {
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        free_step_indexes(old_idxs, new_idxs, step_count);
        snprintf(err, err_sz, "failed to create undo directory");
        return -1;
    }

    /* Reusable 256 KiB copy scratch buffer */
    uint8_t* copy_buf = malloc(PKGD_TX_COPY_BUF_SZ);
    size_t copy_buf_sz = copy_buf ? PKGD_TX_COPY_BUF_SZ : 0;

    /* Commit 2: COPY (never move/unlink) affected existing live files into undo/<tx_id>/
     * and transition state to APPLYING in one DB tx. Live /sysroot remains untouched until
     * Commit 2 commits durably, so a crash in STAGING never loses live files. */
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        free_step_indexes(old_idxs, new_idxs, step_count);
        free(copy_buf);
        remove_dir_recursive(undo_dir, NULL, NULL);
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        snprintf(err, err_sz, "failed beginning backup transaction");
        return -1;
    }
    sqlite3_stmt* bk_st = NULL;
    sqlite3_stmt* bk_chk_st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "INSERT OR IGNORE INTO tx_file_backups "
            "(tx_id, path, existed, backup_path, old_mode, old_size, old_sha256) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
            -1,
            &bk_st,
            NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM tx_file_backups WHERE tx_id = ?1 AND path = ?2 LIMIT 1",
            -1,
            &bk_chk_st,
            NULL) != SQLITE_OK) {
        if (bk_st) sqlite3_finalize(bk_st);
        if (bk_chk_st) sqlite3_finalize(bk_chk_st);
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        free_step_indexes(old_idxs, new_idxs, step_count);
        free(copy_buf);
        remove_dir_recursive(undo_dir, NULL, NULL);
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        snprintf(err, err_sz, "failed preparing backup statement");
        return -1;
    }

    uint32_t backup_idx = 0;
    int backup_err = 0;
    char last_bk_path[512] = {0};

    for (size_t i = 0; i < step_count && !backup_err; i++) {
        const PkgPackage* pkgs[2] = {steps[i].old_pkg, steps[i].new_pkg};
        for (int p = 0; p < 2 && !backup_err; p++) {
            const PkgPackage* pkg = pkgs[p];
            if (!pkg) continue;
            for (size_t f = 0; f < pkg->files_count && !backup_err; f++) {
                const char* pkg_path = pkg->files[f].path;
                if (p == 1 && steps[i].old_pkg &&
                    pkg_file_index_find(&old_idxs[i], pkg_path) != NULL) {
                    continue;
                }
                sqlite3_reset(bk_chk_st);
                sqlite3_clear_bindings(bk_chk_st);
                sqlite3_bind_int64(bk_chk_st, 1, tx_id);
                sqlite3_bind_text(bk_chk_st, 2, pkg_path, -1, SQLITE_STATIC);
                int chk_rc = sqlite3_step(bk_chk_st);
                if (chk_rc == SQLITE_ROW) {
                    continue;
                }
                if (chk_rc != SQLITE_DONE) {
                    snprintf(err, err_sz, "database error checking backup record for %s", pkg_path);
                    backup_err = 1;
                    break;
                }

                char sys_path[512];
                if (pkgd_sysroot_path(pkg_path, sys_path, sizeof(sys_path)) != 0) continue;
                struct stat st;
                if (lstat(sys_path, &st) == 0) {
                    uint32_t cur_bk_idx = backup_idx++;
                    char bk_path[512];
                    snprintf(bk_path, sizeof(bk_path), "%s/b%u", undo_dir, cur_bk_idx);
                    PkgFileEntry* old_fe = find_file_in_indexes(old_idxs, step_count, pkg_path);
                    PkgFileEntry* new_fe = find_file_in_indexes(new_idxs, step_count, pkg_path);
                    if (new_fe && new_fe->is_config && S_ISREG(st.st_mode)) {
                        char live_hex[65];
                        uint64_t fsz = 0;
                        if (sha256_hex_file(sys_path, live_hex, &fsz) == 0) {
                            int mod = (!old_fe || strcmp(live_hex, old_fe->sha256_hex) != 0);
                            if (mod && strcmp(live_hex, new_fe->sha256_hex) != 0) {
                                new_fe->save_pkgnew = 1;
                            }
                        }
                    }
                    if (S_ISLNK(st.st_mode)) {
                        if (copy_symlink_backup(sys_path, bk_path) != 0) {
                            snprintf(err, err_sz, "failed backing up symlink %s", pkg_path);
                            backup_err = 1;
                            break;
                        }
                    } else {
                        if (copy_file_contents_buf(sys_path, bk_path, (uint32_t)st.st_mode,
                                                   1, copy_buf, copy_buf_sz) != 0) {
                            snprintf(err, err_sz, "failed backing up %s", pkg_path);
                            backup_err = 1;
                            break;
                        }
                        snprintf(last_bk_path, sizeof(last_bk_path), "%s", bk_path);
                    }

                    sqlite3_reset(bk_st);
                    sqlite3_clear_bindings(bk_st);
                    sqlite3_bind_int64(bk_st, 1, tx_id);
                    sqlite3_bind_text(bk_st, 2, pkg_path, -1, SQLITE_STATIC);
                    sqlite3_bind_int(bk_st, 3, 1);
                    sqlite3_bind_text(bk_st, 4, bk_path, -1, SQLITE_STATIC);
                    sqlite3_bind_int64(bk_st, 5, (sqlite3_int64)(uint32_t)(st.st_mode & (S_IFMT | 0777U)));
                    sqlite3_bind_int64(bk_st, 6, (sqlite3_int64)(uint64_t)st.st_size);
                    sqlite3_bind_text(bk_st, 7, old_fe ? old_fe->sha256_hex : pkg->files[f].sha256_hex,
                                      -1, SQLITE_STATIC);
                    if (sqlite3_step(bk_st) != SQLITE_DONE) {
                        snprintf(err, err_sz, "failed recording backup for %s", pkg_path);
                        backup_err = 1;
                        break;
                    }
                } else {
                    sqlite3_reset(bk_st);
                    sqlite3_clear_bindings(bk_st);
                    sqlite3_bind_int64(bk_st, 1, tx_id);
                    sqlite3_bind_text(bk_st, 2, pkg_path, -1, SQLITE_STATIC);
                    sqlite3_bind_int(bk_st, 3, 0);
                    sqlite3_bind_null(bk_st, 4);
                    sqlite3_bind_int64(bk_st, 5, 0);
                    sqlite3_bind_int64(bk_st, 6, 0);
                    sqlite3_bind_null(bk_st, 7);
                    if (sqlite3_step(bk_st) != SQLITE_DONE) {
                        snprintf(err, err_sz, "failed recording new file %s", pkg_path);
                        backup_err = 1;
                        break;
                    }
                }
            }
        }
    }
    sqlite3_finalize(bk_chk_st);
    sqlite3_finalize(bk_st);

    if (!backup_err) {
        /* Flush backup copies before committing APPLYING to SQLite */
        pkgd_fsync_barrier(last_bk_path[0] ? last_bk_path : PKGD_DB_PATH);
        if (pkgd_db_set_tx_state(db, tx_id, "APPLYING") != 0) {
            snprintf(err, err_sz, "failed transitioning transaction to APPLYING");
            backup_err = 1;
        }
    }

    if (backup_err || sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        if (!backup_err) snprintf(err, err_sz, "failed committing backup transaction");
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        free_step_indexes(old_idxs, new_idxs, step_count);
        free(copy_buf);
        /* Safe to remove undo_dir: live /sysroot files were only copied, never moved. */
        remove_dir_recursive(undo_dir, NULL, NULL);
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        return -1;
    }

    /* Install files from in-memory or dl-tmp staged path into /sysroot */
    char last_parent[512] = {0};
    char last_sys_path[544] = {0};
    int apply_failed = 0;
    for (size_t i = 0; i < step_count && !apply_failed; i++) {
        const PkgPackage* np = steps[i].new_pkg;
        if (!np) continue;
        for (size_t f = 0; f < np->files_count; f++) {
            const PkgFileEntry* fe = &np->files[f];
            char sys_path[512];
            if (pkgd_sysroot_path(fe->path, sys_path, sizeof(sys_path)) != 0) continue;
            if (S_ISLNK(fe->mode)) {
                if (!fe->data || fe->size == 0 || fe->size >= 512 ||
                    validate_symlink_target(fe->path, fe->data, fe->size) != 0) {
                    snprintf(err, err_sz, "invalid symlink target %s", fe->path);
                    apply_failed = 1;
                    break;
                }
                char target[512];
                size_t tlen = (size_t)fe->size;
                memcpy(target, fe->data, tlen);
                target[tlen] = '\0';
                if (ensure_parent_dir_cached(sys_path, last_parent, sizeof(last_parent)) != 0) {
                    snprintf(err, err_sz, "failed creating parent dir for symlink %s", fe->path);
                    apply_failed = 1;
                    break;
                }
                unlink(sys_path);
                if (symlink(target, sys_path) != 0) {
                    snprintf(err, err_sz, "failed creating symlink %s", fe->path);
                    apply_failed = 1;
                    break;
                }
                /* Invalidate cached parent so any subsequent file verifies intermediate components */
                last_parent[0] = '\0';
            } else {
                char dst_path[544];
                snprintf(dst_path, sizeof(dst_path), "%s", sys_path);
                if (fe->is_config && fe->save_pkgnew) {
                    snprintf(dst_path, sizeof(dst_path), "%s.pkgnew", sys_path);
                    char wmsg[512];
                    snprintf(wmsg, sizeof(wmsg), "warning: %s saved as %s.pkgnew\n",
                             fe->path, fe->path);
                    append_note(notes, notes_sz, wmsg);
                }
                int inst_rc = fe->staged_path
                    ? move_or_copy_file_buf(fe->staged_path, dst_path, fe->mode,
                                            0, last_parent, sizeof(last_parent),
                                            copy_buf, copy_buf_sz)
                    : write_file_cached(dst_path, fe->data, fe->size, fe->mode,
                                        last_parent, sizeof(last_parent));
                if (inst_rc != 0) {
                    snprintf(err, err_sz, "failed installing %s", fe->path);
                    apply_failed = 1;
                    break;
                }
                snprintf(last_sys_path, sizeof(last_sys_path), "%s", dst_path);
            }
        }
    }

    /* Remove obsolete files from erased or upgraded packages only AFTER Commit 2 committed */
    for (size_t i = 0; i < step_count && !apply_failed; i++) {
        const PkgPackage* op = steps[i].old_pkg;
        if (!op) continue;
        for (size_t f = 0; f < op->files_count; f++) {
            const PkgFileEntry* old_fe = &op->files[f];
            if (find_file_in_indexes(new_idxs, step_count, old_fe->path) != NULL) {
                continue;
            }
            char sys_path[512];
            if (pkgd_sysroot_path(old_fe->path, sys_path, sizeof(sys_path)) != 0) continue;
            struct stat st;
            if (lstat(sys_path, &st) != 0) continue;
            if (old_fe->is_config && S_ISREG(st.st_mode)) {
                char live_hex[65];
                uint64_t fsz = 0;
                if (sha256_hex_file(sys_path, live_hex, &fsz) == 0 &&
                    strcmp(live_hex, old_fe->sha256_hex) != 0) {
                    char save_path[544];
                    snprintf(save_path, sizeof(save_path), "%s.pkgsave", sys_path);
                    if (copy_file_contents_buf(sys_path, save_path, (uint32_t)st.st_mode,
                                               1, copy_buf, copy_buf_sz) == 0) {
                        char wmsg[512];
                        snprintf(wmsg, sizeof(wmsg), "warning: %s saved as %s.pkgsave\n",
                                 old_fe->path, old_fe->path);
                        append_note(notes, notes_sz, wmsg);
                    }
                }
            }
            if (unlink(sys_path) != 0 && errno != ENOENT) {
                snprintf(err, err_sz, "failed removing obsolete file %s", old_fe->path);
                apply_failed = 1;
                break;
            }
        }
    }

    free(copy_buf);

    if (apply_failed) {
        free_step_indexes(old_idxs, new_idxs, step_count);
        if (rollback_tx_files(db, tx_id) == 0) {
            remove_dir_recursive(undo_dir, NULL, NULL);
        }
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        return -1;
    }

    /* Phase-level durability barrier for installed sysroot files before DB COMMIT */
    pkgd_fsync_barrier(last_sys_path[0] ? last_sys_path : PKGD_DB_PATH);

    /* Commit 3: Atomically commit package metadata AND transactions.state = 'COMMITTED' */
    if (pkgd_db_apply_pkg_changes_and_commit_tx(db, tx_id, steps, step_count) != 0) {
        free_step_indexes(old_idxs, new_idxs, step_count);
        if (rollback_tx_files(db, tx_id) == 0) {
            remove_dir_recursive(undo_dir, NULL, NULL);
        }
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        snprintf(err, err_sz, "failed committing package database");
        return -1;
    }

    char last_pruned[512] = {0};
    for (size_t i = 0; i < step_count; i++) {
        if (!steps[i].old_pkg) continue;
        for (size_t f = 0; f < steps[i].old_pkg->files_count; f++) {
            if (find_file_in_indexes(new_idxs, step_count, steps[i].old_pkg->files[f].path) != NULL) {
                continue;
            }
            char sys_path[512];
            if (pkgd_sysroot_path(steps[i].old_pkg->files[f].path, sys_path, sizeof(sys_path)) == 0) {
                prune_empty_sysroot_parents(sys_path, last_pruned, sizeof(last_pruned));
            }
        }
    }
    free_step_indexes(old_idxs, new_idxs, step_count);

    refresh_touched_icon_caches(steps, step_count);
    prune_old_undo_dirs(db, PKGD_UNDO_KEEP, NULL, NULL);
    if (out_tx_id) *out_tx_id = tx_id;
    return 0;

fail_preflight:
    if (owner_st) sqlite3_finalize(owner_st);
    free(claims);
    free_step_indexes(old_idxs, new_idxs, step_count);
    return -1;
}

int pkgd_execute_tx(sqlite3* db,
                    const char* op_name,
                    const PkgdTxStep* steps,
                    size_t step_count,
                    int64_t* out_tx_id,
                    char* notes,
                    size_t notes_sz,
                    char* err,
                    size_t err_sz) {
    return pkgd_execute_tx_ex(db, op_name, steps, step_count, 0, out_tx_id, notes, notes_sz, err, err_sz);
}

static void free_inv_steps(PkgdTxStep* inv_steps, size_t inv_count) {
    for (size_t i = 0; i < inv_count; i++) {
        if (inv_steps[i].new_pkg) {
            pkg_package_free(inv_steps[i].new_pkg);
            free(inv_steps[i].new_pkg);
        }
    }
    pkgd_steps_free(inv_steps, inv_count);
}

int pkgd_undo_tx(sqlite3* db, int64_t target_tx_id, char* err, size_t err_sz) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT state, summary FROM transactions WHERE tx_id = ?1", -1, &st, NULL) !=
        SQLITE_OK) {
        snprintf(err, err_sz, "db error");
        return -1;
    }
    sqlite3_bind_int64(st, 1, target_tx_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
        sqlite3_finalize(st);
        snprintf(err, err_sz, "transaction %lld not found", (long long)target_tx_id);
        return -1;
    }
    const char* state = (const char*)sqlite3_column_text(st, 0);
    if (!state || strcmp(state, "COMMITTED") != 0) {
        snprintf(err, err_sz, "transaction %lld is in state '%s' and cannot be undone",
                 (long long)target_tx_id,
                 state ? state : "unknown");
        sqlite3_finalize(st);
        return -1;
    }
    sqlite3_finalize(st);

    /* Ensure no later committed transaction touched overlapping packages or files (LIMIT 1) */
    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM transactions t "
            "JOIN tx_ops o1 ON o1.tx_id = t.tx_id "
            "JOIN tx_ops o2 ON o2.tx_id = ?1 "
            "WHERE t.tx_id > ?1 AND t.state = 'COMMITTED' AND o1.pkg_name = o2.pkg_name LIMIT 1",
            -1, &st, NULL) != SQLITE_OK) {
        snprintf(err, err_sz, "db error checking overlapping transactions");
        return -1;
    }
    sqlite3_bind_int64(st, 1, target_tx_id);
    int overlap_pkgs = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    if (overlap_pkgs) {
        snprintf(err, err_sz,
                 "cannot undo transaction %lld: later committed transaction modified overlapping packages",
                 (long long)target_tx_id);
        return -1;
    }

    if (sqlite3_prepare_v2(
            db,
            "SELECT 1 FROM transactions t "
            "JOIN tx_file_backups b1 ON b1.tx_id = t.tx_id "
            "JOIN tx_file_backups b2 ON b2.tx_id = ?1 "
            "WHERE t.tx_id > ?1 AND t.state = 'COMMITTED' AND b1.path = b2.path LIMIT 1",
            -1, &st, NULL) != SQLITE_OK) {
        snprintf(err, err_sz, "db error checking overlapping file backups");
        return -1;
    }
    sqlite3_bind_int64(st, 1, target_tx_id);
    int overlap_files = (sqlite3_step(st) == SQLITE_ROW);
    sqlite3_finalize(st);
    if (overlap_files) {
        snprintf(err, err_sz,
                 "cannot undo transaction %lld: later committed transaction modified overlapping files",
                 (long long)target_tx_id);
        return -1;
    }

    /* Verify required backup files were not pruned */
    if (sqlite3_prepare_v2(
            db,
            "SELECT existed, backup_path FROM tx_file_backups WHERE tx_id = ?1",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, target_tx_id);
        int missing = 0;
        while (sqlite3_step(st) == SQLITE_ROW) {
            int existed = sqlite3_column_int(st, 0);
            const char* bpath = (const char*)sqlite3_column_text(st, 1);
            struct stat bst;
            if (existed && (!bpath || lstat(bpath, &bst) != 0)) {
                missing = 1;
                break;
            }
        }
        sqlite3_finalize(st);
        if (missing) {
            snprintf(err, err_sz, "undo backup for transaction %lld was pruned or missing",
                     (long long)target_tx_id);
            return -1;
        }
    }

    /* Load inverse ops from tx_ops */
    if (sqlite3_prepare_v2(
            db,
            "SELECT action, pkg_name, old_meta_json FROM tx_ops WHERE tx_id = ?1 ORDER BY seq DESC",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        snprintf(err, err_sz, "db error loading tx_ops");
        return -1;
    }
    sqlite3_bind_int64(st, 1, target_tx_id);
    PkgdTxStep* inv_steps = NULL;
    size_t inv_count = 0;
    size_t inv_cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* act = (const char*)sqlite3_column_text(st, 0);
        const char* pkg_name = (const char*)sqlite3_column_text(st, 1);
        const char* old_meta = (const char*)sqlite3_column_text(st, 2);
        PkgdTxStep step;
        memset(&step, 0, sizeof(step));
        step.pkg_name = strdup(pkg_name ? pkg_name : "");
        if (!step.pkg_name) {
            sqlite3_finalize(st);
            free_inv_steps(inv_steps, inv_count);
            snprintf(err, err_sz, "out of memory");
            return -1;
        }
        if (act && strcmp(act, "INSTALL") == 0) {
            step.action = PKGD_STEP_ERASE;
        } else {
            step.action = (act && strcmp(act, "ERASE") == 0) ? PKGD_STEP_INSTALL : PKGD_STEP_UPGRADE;
            if (!old_meta) {
                free(step.pkg_name);
                sqlite3_finalize(st);
                free_inv_steps(inv_steps, inv_count);
                snprintf(err, err_sz, "missing old metadata for undo");
                return -1;
            }
            step.new_pkg = calloc(1, sizeof(PkgPackage));
            if (!step.new_pkg) {
                free(step.pkg_name);
                sqlite3_finalize(st);
                free_inv_steps(inv_steps, inv_count);
                snprintf(err, err_sz, "out of memory");
                return -1;
            }
            if (spkg_parse_manifest_json(old_meta, strlen(old_meta), step.new_pkg, err, err_sz) != 0) {
                free(step.new_pkg);
                free(step.pkg_name);
                sqlite3_finalize(st);
                free_inv_steps(inv_steps, inv_count);
                return -1;
            }
        }
        if (inv_count == inv_cap) {
            size_t ncap = (inv_cap == 0) ? 8 : (inv_cap * 2);
            PkgdTxStep* ns = realloc(inv_steps, ncap * sizeof(PkgdTxStep));
            if (!ns) {
                free(step.pkg_name);
                if (step.new_pkg) {
                    pkg_package_free(step.new_pkg);
                    free(step.new_pkg);
                }
                sqlite3_finalize(st);
                free_inv_steps(inv_steps, inv_count);
                snprintf(err, err_sz, "out of memory");
                return -1;
            }
            inv_steps = ns;
            inv_cap = ncap;
        }
        inv_steps[inv_count++] = step;
    }
    sqlite3_finalize(st);

    char undo_summary[128];
    snprintf(undo_summary, sizeof(undo_summary), "undo tx %lld", (long long)target_tx_id);
    int64_t new_tx_id = 0;
    if (pkgd_db_begin_tx(db, "undo", undo_summary, "APPLYING", &new_tx_id) != 0) {
        free_inv_steps(inv_steps, inv_count);
        snprintf(err, err_sz, "failed to start undo transaction");
        return -1;
    }

    if (rollback_tx_files(db, target_tx_id) != 0) {
        pkgd_db_set_tx_state(db, new_tx_id, "ROLLED_BACK");
        free_inv_steps(inv_steps, inv_count);
        snprintf(err, err_sz, "failed restoring files for undo");
        return -1;
    }
    pkgd_fsync_barrier(PKGD_DB_PATH);
    if (pkgd_db_apply_undo_changes(db, target_tx_id, new_tx_id, inv_steps, inv_count) != 0) {
        pkgd_db_set_tx_state(db, new_tx_id, "ROLLED_BACK");
        free_inv_steps(inv_steps, inv_count);
        snprintf(err, err_sz, "failed applying undo");
        return -1;
    }

    char udir[256];
    snprintf(udir, sizeof(udir), "%s/%lld", PKGD_UNDO_DIR, (long long)target_tx_id);
    remove_dir_recursive(udir, NULL, NULL);
    free_inv_steps(inv_steps, inv_count);
    return 0;
}

int pkgd_recover_incomplete(sqlite3* db, char* err, size_t err_sz) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT tx_id FROM transactions WHERE state IN ('STAGING', 'APPLYING') ORDER BY tx_id DESC",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        snprintf(err, err_sz, "failed querying incomplete transactions");
        return -1;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        int64_t tx_id = sqlite3_column_int64(st, 0);
        int rrc = rollback_tx_files(db, tx_id);
        char sdir[256], udir[256];
        snprintf(sdir, sizeof(sdir), "%s/%lld", PKGD_STAGE_DIR, (long long)tx_id);
        snprintf(udir, sizeof(udir), "%s/%lld", PKGD_UNDO_DIR, (long long)tx_id);
        remove_dir_recursive(sdir, NULL, NULL);
        if (rrc == 0) {
            remove_dir_recursive(udir, NULL, NULL);
        }
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
    }
    sqlite3_finalize(st);
    return 0;
}

int pkgd_verify_installed(sqlite3* db, const char* pkg_name, char** out_text, int* out_ok) {
    *out_ok = 1;
    PkgPackage* pkgs = NULL;
    size_t count = 0;
    if (pkg_name && pkg_name[0] != '\0') {
        pkgs = calloc(1, sizeof(PkgPackage));
        if (!pkgs) {
            *out_ok = 0;
            return -1;
        }
        int rc = pkgd_db_get_package(db, pkg_name, &pkgs[0]);
        if (rc != 0) {
            free(pkgs);
            char msg[256];
            snprintf(msg, sizeof(msg), "Package '%s' is not installed.\n", pkg_name);
            *out_text = strdup(msg);
            *out_ok = 0;
            return 0;
        }
        count = 1;
    } else {
        if (pkgd_db_load_installed(db, &pkgs, &count) != 0) {
            *out_ok = 0;
            return -1;
        }
    }

    char* buf = NULL;
    size_t len = 0, cap = 0;
    void* sha_ctx = pkgd_sha256_ctx_new();
    uint8_t* io_buf = malloc(PKGD_TX_COPY_BUF_SZ);
    size_t io_buf_sz = io_buf ? PKGD_TX_COPY_BUF_SZ : 0;

    for (size_t i = 0; i < count; i++) {
        int pkg_ok = 1;
        for (size_t f = 0; f < pkgs[i].files_count; f++) {
            const PkgFileEntry* fe = &pkgs[i].files[f];
            char sys_path[512];
            if (pkgd_sysroot_path(fe->path, sys_path, sizeof(sys_path)) != 0) continue;
            struct stat st;
            if (lstat(sys_path, &st) != 0) {
                char line[512];
                snprintf(line, sizeof(line), "MISSING %s (%s)\n", fe->path, pkgs[i].name);
                sb_app(&buf, &len, &cap, line);
                pkg_ok = 0;
                *out_ok = 0;
                continue;
            }
            if (S_ISLNK(fe->mode)) {
                char lbuf[512];
                char hex[65];
                ssize_t rlen = S_ISLNK(st.st_mode) ? readlink(sys_path, lbuf, sizeof(lbuf) - 1) : -1;
                if (!S_ISLNK(st.st_mode) || rlen < 0 || (uint64_t)rlen != fe->size ||
                    sha256_hex_buf((const uint8_t*)lbuf, (size_t)rlen, hex) != 0 ||
                    strcmp(hex, fe->sha256_hex) != 0) {
                    char line[512];
                    snprintf(line, sizeof(line), "MISMATCH %s (%s)\n", fe->path, pkgs[i].name);
                    sb_app(&buf, &len, &cap, line);
                    pkg_ok = 0;
                    *out_ok = 0;
                }
            } else {
                if (!S_ISREG(st.st_mode)) {
                    char line[512];
                    snprintf(line, sizeof(line), "MISMATCH %s (%s)\n", fe->path, pkgs[i].name);
                    sb_app(&buf, &len, &cap, line);
                    pkg_ok = 0;
                    *out_ok = 0;
                    continue;
                }
                if ((st.st_mode & 07777U) != (fe->mode & 07777U)) {
                    char line[512];
                    snprintf(line, sizeof(line), "MODE_MISMATCH %s (%s)\n", fe->path, pkgs[i].name);
                    sb_app(&buf, &len, &cap, line);
                    pkg_ok = 0;
                    *out_ok = 0;
                    continue;
                }
                int content_mismatch = 0;
                if ((uint64_t)st.st_size != fe->size) {
                    content_mismatch = 1;
                } else {
                    char hex[65];
                    uint64_t fsz = 0;
                    if (sha256_hex_file_reusable(sys_path, hex, &fsz, sha_ctx, io_buf, io_buf_sz) != 0 ||
                        fsz != fe->size ||
                        strcmp(hex, fe->sha256_hex) != 0) {
                        content_mismatch = 1;
                    }
                }
                if (content_mismatch) {
                    if (fe->is_config) {
                        char line[512];
                        snprintf(line, sizeof(line), "CONFIG_MODIFIED %s (%s)\n", fe->path, pkgs[i].name);
                        sb_app(&buf, &len, &cap, line);
                    } else {
                        char line[512];
                        snprintf(line, sizeof(line), "MISMATCH %s (%s)\n", fe->path, pkgs[i].name);
                        sb_app(&buf, &len, &cap, line);
                        pkg_ok = 0;
                        *out_ok = 0;
                    }
                }
            }
        }
        if (pkg_ok) {
            char line[256];
            snprintf(line, sizeof(line), "OK %s-%s-%lld (%zu files)\n",
                     pkgs[i].name,
                     pkgs[i].version,
                     (long long)pkgs[i].release,
                     pkgs[i].files_count);
            sb_app(&buf, &len, &cap, line);
        }
        pkg_package_free(&pkgs[i]);
    }
    free(io_buf);
    pkgd_sha256_ctx_free(sha_ctx);
    free(pkgs);
    if (count == 0) sb_app(&buf, &len, &cap, "(no packages installed)\n");
    *out_text = buf ? buf : strdup("");
    return 0;
}

int pkgd_clean_cache(sqlite3* db, int clean_all, char** out_text) {
    size_t count = 0;
    uint64_t bytes = 0;
    DIR* dir = opendir(PKGD_CACHE_DIR);
    if (dir) {
        struct dirent* de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", PKGD_CACHE_DIR, de->d_name);
            struct stat st;
            if (lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
                if (unlink(path) == 0) {
                    count++;
                    bytes += (uint64_t)st.st_size;
                }
            }
        }
        closedir(dir);
    }

    DIR* sdir = opendir(PKGD_STAGE_DIR);
    if (sdir) {
        struct dirent* de;
        while ((de = readdir(sdir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", PKGD_STAGE_DIR, de->d_name);
            remove_dir_recursive(path, &count, &bytes);
        }
        closedir(sdir);
    }

    if (db) {
        prune_old_undo_dirs(db, clean_all ? 0 : PKGD_UNDO_KEEP, &count, &bytes);
    }

    char sz_buf[32], av_buf[32] = "unknown";
    pkgd_format_size(bytes, sz_buf, sizeof(sz_buf));
    struct statfs sfs;
    if (statfs("/var/lib/pkg", &sfs) == 0 && sfs.f_bsize > 0) {
        pkgd_format_size((uint64_t)sfs.f_bavail * (uint64_t)sfs.f_bsize, av_buf, sizeof(av_buf));
    }
    char msg[192];
    snprintf(msg, sizeof(msg), "Cleaned %zu cached file(s) (%s freed; %s available).\n",
             count, sz_buf, av_buf);
    *out_text = strdup(msg);
    return 0;
}
