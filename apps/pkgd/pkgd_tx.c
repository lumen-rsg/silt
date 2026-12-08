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

int pkgd_ensure_dir(const char* path) {
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (strcmp(tmp, "/sysroot") != 0 && strcmp(tmp, "/sysroot/usr") != 0 &&
                strcmp(tmp, "/sysroot/etc") != 0 &&
                strcmp(tmp, "/var") != 0 && strcmp(tmp, "/var/lib") != 0 &&
                !(stat(tmp, &st) == 0 && S_ISDIR(st.st_mode))) {
                if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            }
            tmp[i] = '/';
        }
    }
    if (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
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

int pkgd_sysroot_path(const char* pkg_path, char* out, size_t out_sz) {
    if (!pkg_path || pkg_path[0] != '/') return -1;
    if (strstr(pkg_path, "..") != NULL) return -1;
    if (strncmp(pkg_path, "/bin/", 5) != 0 &&
        strncmp(pkg_path, "/lib/", 5) != 0 &&
        strncmp(pkg_path, "/usr/libexec/", 13) != 0 &&
        strncmp(pkg_path, "/usr/share/", 11) != 0 &&
        strncmp(pkg_path, "/etc/conf.d/", 12) != 0) {
        return -1;
    }
    int n = snprintf(out, out_sz, "%s%s", PKGD_SYSROOT_PREFIX, pkg_path);
    if (n < 0 || (size_t)n >= out_sz) return -1;
    return 0;
}

static int copy_file_contents(const char* src, const char* dst, uint32_t mode) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return -1;
    if (ensure_parent_dir(dst) != 0) {
        close(in_fd);
        return -1;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode & 0777U);
    if (out_fd < 0) {
        close(in_fd);
        return -1;
    }
    size_t buf_sz = 65536U;
    uint8_t* buf = malloc(buf_sz);
    if (!buf) {
        close(in_fd);
        close(out_fd);
        return -1;
    }
    for (;;) {
        ssize_t r = read(in_fd, buf, buf_sz);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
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
                free(buf);
                close(in_fd);
                close(out_fd);
                return -1;
            }
            off += w;
        }
    }
    free(buf);
    fsync(out_fd);
    close(out_fd);
    close(in_fd);
    chmod(dst, mode & 0777U);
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

static int move_or_copy_file_cached(const char* src,
                                     const char* dst,
                                     uint32_t mode,
                                     char* last_parent,
                                     size_t last_parent_sz) {
    if (ensure_parent_dir_cached(dst, last_parent, last_parent_sz) != 0) return -1;
    unlink(dst);
    if (rename(src, dst) == 0) {
        chmod(dst, mode & 0777U);
        return 0;
    }
    if (copy_file_contents(src, dst, mode) == 0) {
        unlink(src);
        return 0;
    }
    return -1;
}

static int move_or_copy_file(const char* src, const char* dst, uint32_t mode) {
    return move_or_copy_file_cached(src, dst, mode, NULL, 0);
}

static int write_staged_file(const char* dst, const uint8_t* data, uint64_t len, uint32_t mode) {
    if (ensure_parent_dir(dst) != 0) return -1;
    int fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode & 0777U);
    if (fd < 0) return -1;
    uint64_t off = 0;
    while (off < len) {
        size_t chunk = (len - off > 65536ULL) ? 65536U : (size_t)(len - off);
        ssize_t w = write(fd, data + off, chunk);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (uint64_t)w;
    }
    close(fd);
    chmod(dst, mode & 0777U);
    return 0;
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

static void sb_app_json_str(char** buf, size_t* len, size_t* cap, const char* s) {
    sb_app(buf, len, cap, "\"");
    for (const char* p = s ? s : ""; *p; p++) {
        if (*p == '"' || *p == '\\') sb_app(buf, len, cap, "\\");
        char ch[2] = {*p, '\0'};
        sb_app(buf, len, cap, ch);
    }
    sb_app(buf, len, cap, "\"");
}

static char* serialize_pkg_meta_json(const PkgPackage* pkg) {
    if (!pkg) return NULL;
    if (pkg->raw_manifest_json) return strdup(pkg->raw_manifest_json);
    char* b = NULL;
    size_t l = 0, c = 0;
    char num[64];
    sb_app(&b, &l, &c, "{\"name\":");
    sb_app_json_str(&b, &l, &c, pkg->name);
    sb_app(&b, &l, &c, ",\"version\":");
    sb_app_json_str(&b, &l, &c, pkg->version);
    snprintf(num, sizeof(num), ",\"release\":%lld,\"arch\":", (long long)pkg->release);
    sb_app(&b, &l, &c, num);
    sb_app_json_str(&b, &l, &c, pkg->arch ? pkg->arch : "aarch64");
    sb_app(&b, &l, &c, ",\"summary\":");
    sb_app_json_str(&b, &l, &c, pkg->summary ? pkg->summary : "");
    sb_app(&b, &l, &c, ",\"license\":");
    sb_app_json_str(&b, &l, &c, pkg->license ? pkg->license : "");

    sb_app(&b, &l, &c, ",\"provides\":[");
    for (size_t i = 0; i < pkg->provides_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        sb_app_json_str(&b, &l, &c, pkg->provides[i]);
    }
    sb_app(&b, &l, &c, "],\"requires\":[");
    for (size_t i = 0; i < pkg->requires_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        sb_app_json_str(&b, &l, &c, pkg->requires[i]);
    }
    sb_app(&b, &l, &c, "],\"conflicts\":[");
    for (size_t i = 0; i < pkg->conflicts_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        sb_app_json_str(&b, &l, &c, pkg->conflicts[i]);
    }
    sb_app(&b, &l, &c, "],\"files\":[");
    for (size_t i = 0; i < pkg->files_count; i++) {
        if (i > 0) sb_app(&b, &l, &c, ",");
        sb_app(&b, &l, &c, "{\"path\":");
        sb_app_json_str(&b, &l, &c, pkg->files[i].path);
        snprintf(num, sizeof(num), ",\"mode\":\"0%o\",\"size\":%llu,\"sha256\":",
                 pkg->files[i].mode,
                 (unsigned long long)pkg->files[i].size);
        sb_app(&b, &l, &c, num);
        sb_app_json_str(&b, &l, &c, pkg->files[i].sha256_hex);
        if (pkg->files[i].is_config) sb_app(&b, &l, &c, ",\"config\":true");
        sb_app(&b, &l, &c, "}");
    }
    sb_app(&b, &l, &c, "]}");
    return b;
}

static int pkg_in_steps(const PkgdTxStep* steps, size_t step_count, const char* pkg_name) {
    for (size_t i = 0; i < step_count; i++) {
        if (strcmp(steps[i].pkg_name, pkg_name) == 0) return 1;
    }
    return 0;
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
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* pkg_path = (const char*)sqlite3_column_text(st, 0);
        int existed = sqlite3_column_int(st, 1);
        const char* backup_path = (const char*)sqlite3_column_text(st, 2);
        uint32_t old_mode = (uint32_t)sqlite3_column_int64(st, 3);
        char sys_path[512];
        if (pkgd_sysroot_path(pkg_path, sys_path, sizeof(sys_path)) != 0) continue;
        if (!existed) {
            unlink(sys_path);
        } else if (backup_path) {
            move_or_copy_file(backup_path, sys_path, old_mode ? old_mode : 0644U);
        }
    }
    sqlite3_finalize(st);
    return 0;
}

static void append_note(char* notes, size_t notes_sz, const char* msg) {
    if (!notes || notes_sz == 0 || !msg) return;
    size_t cur = strlen(notes);
    if (cur + 1 >= notes_sz) return;
    snprintf(notes + cur, notes_sz - cur, "%s", msg);
}

static const PkgFileEntry* find_file_entry(const PkgPackage* pkg, const char* path) {
    if (!pkg || !path) return NULL;
    for (size_t i = 0; i < pkg->files_count; i++) {
        if (pkg->files[i].path && strcmp(pkg->files[i].path, path) == 0) {
            return &pkg->files[i];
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
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_dir_recursive(child, out_files, out_bytes);
        } else if (lstat(child, &st) == 0) {
            if (unlink(child) == 0) {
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

static void prune_empty_sysroot_parents(const char* sys_file_path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", sys_file_path);
    for (;;) {
        char* slash = strrchr(tmp, '/');
        if (!slash || slash == tmp) break;
        *slash = '\0';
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
        sqlite3_stmt* ust = NULL;
        if (sqlite3_prepare_v2(db, "UPDATE tx_file_backups SET backup_path = NULL WHERE tx_id = ?1", -1, &ust, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(ust, 1, tid);
            (void)sqlite3_step(ust);
            sqlite3_finalize(ust);
        }
    }
    closedir(dir);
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
        if (np) {
            if (np->files_count > 0) {
                for (size_t f = 0; f < np->files_count; f++) {
                    if (!S_ISLNK(np->files[f].mode)) {
                        uint64_t blk_sz = (np->files[f].size + 4095ULL) & ~4095ULL;
                        if (blk_sz == 0) blk_sz = 4096ULL;
                        new_bytes += 2ULL * blk_sz;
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
                new_bytes += 2ULL * blk_sz;
            }
        }
        if (op) {
            for (size_t f = 0; f < op->files_count; f++) {
                if (np && find_file_entry(np, op->files[f].path)) continue;
                char sys_path[512];
                if (pkgd_sysroot_path(op->files[f].path, sys_path, sizeof(sys_path)) != 0) continue;
                struct stat st;
                if (lstat(sys_path, &st) == 0 && S_ISREG(st.st_mode)) {
                    uint64_t blk_sz = ((uint64_t)st.st_size + 4095ULL) & ~4095ULL;
                    bk_bytes += blk_sz;
                }
            }
        }
    }

    if (dl_bytes + new_bytes > 0) {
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

int pkgd_execute_tx(sqlite3* db,
                    const char* op_name,
                    const PkgdTxStep* steps,
                    size_t step_count,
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

    /* Validate paths and check file ownership conflicts */
    for (size_t i = 0; i < step_count; i++) {
        const PkgPackage* np = steps[i].new_pkg;
        if (np) {
            for (size_t f = 0; f < np->files_count; f++) {
                char sys_path[512];
                if (pkgd_sysroot_path(np->files[f].path, sys_path, sizeof(sys_path)) != 0) {
                    snprintf(err, err_sz, "disallowed package file path: %s", np->files[f].path);
                    return -1;
                }
                char owner[128] = {0};
                int orc = pkgd_db_find_file_owner(db, np->files[f].path, owner, sizeof(owner));
                if (orc < 0) {
                    snprintf(err, err_sz, "database error checking file conflict");
                    return -1;
                }
                if (orc == 0 && !pkg_in_steps(steps, step_count, owner)) {
                    snprintf(err, err_sz, "file %s conflicts with installed package %s", np->files[f].path, owner);
                    return -1;
                }
            }
        }
    }

    if (pkgd_check_disk_space(steps, step_count, NULL, err, err_sz) != 0) {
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

    int64_t tx_id = 0;
    if (pkgd_db_begin_tx(db, op_name, summary, "STAGING", &tx_id) != 0) {
        snprintf(err, err_sz, "failed to create transaction record");
        return -1;
    }

    for (size_t i = 0; i < step_count; i++) {
        const char* act = steps[i].action == PKGD_STEP_INSTALL
                              ? "INSTALL"
                              : (steps[i].action == PKGD_STEP_UPGRADE ? "UPGRADE" : "ERASE");
        char* old_j = serialize_pkg_meta_json(steps[i].old_pkg);
        char* new_j = serialize_pkg_meta_json(steps[i].new_pkg);
        int rc = pkgd_db_record_tx_op(db,
                                      tx_id,
                                      (int)i,
                                      act,
                                      steps[i].pkg_name,
                                      steps[i].old_pkg ? steps[i].old_pkg->version : NULL,
                                      steps[i].new_pkg ? steps[i].new_pkg->version : NULL,
                                      old_j,
                                      new_j);
        free(old_j);
        free(new_j);
        if (rc != 0) {
            pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
            snprintf(err, err_sz, "failed to record tx op");
            return -1;
        }
    }

    char stage_dir[256];
    char undo_dir[256];
    snprintf(stage_dir, sizeof(stage_dir), "%s/%lld", PKGD_STAGE_DIR, (long long)tx_id);
    snprintf(undo_dir, sizeof(undo_dir), "%s/%lld", PKGD_UNDO_DIR, (long long)tx_id);
    if (pkgd_ensure_dir(stage_dir) != 0 || pkgd_ensure_dir(undo_dir) != 0) {
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        snprintf(err, err_sz, "failed to create stage/undo directories");
        return -1;
    }

    /* Stage new files */
    size_t stage_idx = 0;
    for (size_t i = 0; i < step_count; i++) {
        const PkgPackage* np = steps[i].new_pkg;
        if (!np) continue;
        for (size_t f = 0; f < np->files_count; f++) {
            const PkgFileEntry* fe = &np->files[f];
            if (S_ISLNK(fe->mode)) continue;
            char st_path[512];
            snprintf(st_path, sizeof(st_path), "%s/s%zu", stage_dir, stage_idx++);
            int s_rc = fe->staged_path
                ? ((rename(fe->staged_path, st_path) == 0) ? 0
                   : move_or_copy_file(fe->staged_path, st_path, fe->mode))
                : write_staged_file(st_path, fe->data, fe->size, fe->mode);
            if (s_rc != 0) {
                remove_dir_recursive(stage_dir, NULL, NULL);
                remove_dir_recursive(undo_dir, NULL, NULL);
                pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
                snprintf(err, err_sz, "failed staging %s", fe->path);
                return -1;
            }
        }
    }

    /* Backup all affected existing files (from old_pkg and new_pkg paths) */
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        remove_dir_recursive(stage_dir, NULL, NULL);
        remove_dir_recursive(undo_dir, NULL, NULL);
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        snprintf(err, err_sz, "failed beginning backup transaction");
        return -1;
    }
    size_t backup_idx = 0;
    for (size_t i = 0; i < step_count; i++) {
        const PkgPackage* pkgs[2] = {steps[i].old_pkg, steps[i].new_pkg};
        for (int p = 0; p < 2; p++) {
            const PkgPackage* pkg = pkgs[p];
            if (!pkg) continue;
            for (size_t f = 0; f < pkg->files_count; f++) {
                const char* pkg_path = pkg->files[f].path;
                if (p == 1 && steps[i].old_pkg && find_file_entry(steps[i].old_pkg, pkg_path)) {
                    continue;
                }
                char sys_path[512];
                if (pkgd_sysroot_path(pkg_path, sys_path, sizeof(sys_path)) != 0) continue;
                struct stat st;
                if (lstat(sys_path, &st) == 0) {
                    char bk_path[512];
                    snprintf(bk_path, sizeof(bk_path), "%s/b%zu", undo_dir, backup_idx++);
                    const PkgFileEntry* old_fe = find_file_entry(steps[i].old_pkg, pkg_path);
                    const PkgFileEntry* new_fe = find_file_entry(steps[i].new_pkg, pkg_path);
                    int keep_live_cfg = 0;
                    if (new_fe && new_fe->is_config && S_ISREG(st.st_mode)) {
                        char live_hex[65];
                        uint64_t fsz = 0;
                        if (sha256_hex_file(sys_path, live_hex, &fsz) == 0) {
                            int mod = (!old_fe || strcmp(live_hex, old_fe->sha256_hex) != 0);
                            if (mod && strcmp(live_hex, new_fe->sha256_hex) != 0) {
                                keep_live_cfg = 1;
                            }
                        }
                    } else if (!new_fe && old_fe && old_fe->is_config && S_ISREG(st.st_mode)) {
                        char live_hex[65];
                        uint64_t fsz = 0;
                        if (sha256_hex_file(sys_path, live_hex, &fsz) == 0 &&
                            strcmp(live_hex, old_fe->sha256_hex) != 0) {
                            char save_path[544];
                            snprintf(save_path, sizeof(save_path), "%s.pkgsave", sys_path);
                            if (copy_file_contents(sys_path, save_path, (uint32_t)st.st_mode) == 0) {
                                char wmsg[512];
                                snprintf(wmsg, sizeof(wmsg), "warning: %s saved as %s.pkgsave\n",
                                         pkg_path, pkg_path);
                                append_note(notes, notes_sz, wmsg);
                            }
                        }
                    }
                    int brc = keep_live_cfg
                        ? copy_file_contents(sys_path, bk_path, (uint32_t)st.st_mode)
                        : move_or_copy_file(sys_path, bk_path, (uint32_t)st.st_mode);
                    if (brc != 0) {
                        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
                        rollback_tx_files(db, tx_id);
                        remove_dir_recursive(stage_dir, NULL, NULL);
                        remove_dir_recursive(undo_dir, NULL, NULL);
                        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
                        snprintf(err, err_sz, "failed backing up %s", pkg_path);
                        return -1;
                    }
                    pkgd_db_record_backup(db,
                                          tx_id,
                                          pkg_path,
                                          1,
                                          bk_path,
                                          (uint32_t)st.st_mode,
                                          (uint64_t)st.st_size,
                                          pkg->files[f].sha256_hex);
                } else {
                    pkgd_db_record_backup(db, tx_id, pkg_path, 0, NULL, 0, 0, NULL);
                }
            }
        }
    }
    if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        (void)sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        rollback_tx_files(db, tx_id);
        remove_dir_recursive(stage_dir, NULL, NULL);
        remove_dir_recursive(undo_dir, NULL, NULL);
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        snprintf(err, err_sz, "failed committing backup transaction");
        return -1;
    }

    pkgd_db_set_tx_state(db, tx_id, "APPLYING");

    /* Move staged files into /sysroot */
    stage_idx = 0;
    char last_parent[512] = {0};
    for (size_t i = 0; i < step_count; i++) {
        const PkgPackage* np = steps[i].new_pkg;
        if (!np) continue;
        for (size_t f = 0; f < np->files_count; f++) {
            const PkgFileEntry* fe = &np->files[f];
            char sys_path[512];
            if (pkgd_sysroot_path(fe->path, sys_path, sizeof(sys_path)) != 0) continue;
            if (S_ISLNK(fe->mode)) {
                char target[512];
                size_t tlen = fe->size < sizeof(target) - 1 ? (size_t)fe->size : sizeof(target) - 1;
                memcpy(target, fe->data, tlen);
                target[tlen] = '\0';
                ensure_parent_dir_cached(sys_path, last_parent, sizeof(last_parent));
                unlink(sys_path);
                if (symlink(target, sys_path) != 0) {
                    rollback_tx_files(db, tx_id);
                    remove_dir_recursive(stage_dir, NULL, NULL);
                    remove_dir_recursive(undo_dir, NULL, NULL);
                    pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
                    snprintf(err, err_sz, "failed creating symlink %s", fe->path);
                    return -1;
                }
            } else {
                char st_path[512];
                snprintf(st_path, sizeof(st_path), "%s/s%zu", stage_dir, stage_idx++);
                char dst_path[544];
                snprintf(dst_path, sizeof(dst_path), "%s", sys_path);
                if (fe->is_config) {
                    struct stat cst;
                    char live_hex[65];
                    uint64_t fsz = 0;
                    if (lstat(sys_path, &cst) == 0 && S_ISREG(cst.st_mode) &&
                        sha256_hex_file(sys_path, live_hex, &fsz) == 0 &&
                        strcmp(live_hex, fe->sha256_hex) != 0) {
                        snprintf(dst_path, sizeof(dst_path), "%s.pkgnew", sys_path);
                        char wmsg[512];
                        snprintf(wmsg, sizeof(wmsg), "warning: %s saved as %s.pkgnew\n",
                                 fe->path, fe->path);
                        append_note(notes, notes_sz, wmsg);
                    }
                }
                if (move_or_copy_file_cached(st_path, dst_path, fe->mode,
                                             last_parent, sizeof(last_parent)) != 0) {
                    rollback_tx_files(db, tx_id);
                    remove_dir_recursive(stage_dir, NULL, NULL);
                    remove_dir_recursive(undo_dir, NULL, NULL);
                    pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
                    snprintf(err, err_sz, "failed installing %s", fe->path);
                    return -1;
                }
            }
        }
    }

    if (pkgd_db_apply_pkg_changes(db, steps, step_count) != 0) {
        rollback_tx_files(db, tx_id);
        remove_dir_recursive(stage_dir, NULL, NULL);
        remove_dir_recursive(undo_dir, NULL, NULL);
        pkgd_db_set_tx_state(db, tx_id, "ROLLED_BACK");
        snprintf(err, err_sz, "failed committing package database");
        return -1;
    }

    pkgd_db_set_tx_state(db, tx_id, "COMMITTED");
    remove_dir_recursive(stage_dir, NULL, NULL);
    for (size_t i = 0; i < step_count; i++) {
        if (!steps[i].old_pkg) continue;
        for (size_t f = 0; f < steps[i].old_pkg->files_count; f++) {
            if (steps[i].new_pkg && find_file_entry(steps[i].new_pkg, steps[i].old_pkg->files[f].path)) {
                continue;
            }
            char sys_path[512];
            if (pkgd_sysroot_path(steps[i].old_pkg->files[f].path, sys_path, sizeof(sys_path)) == 0) {
                prune_empty_sysroot_parents(sys_path);
            }
        }
    }
    refresh_touched_icon_caches(steps, step_count);
    prune_old_undo_dirs(db, PKGD_UNDO_KEEP, NULL, NULL);
    if (out_tx_id) *out_tx_id = tx_id;
    return 0;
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
            if (existed && (!bpath || access(bpath, F_OK) != 0)) {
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
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* act = (const char*)sqlite3_column_text(st, 0);
        const char* pkg_name = (const char*)sqlite3_column_text(st, 1);
        const char* old_meta = (const char*)sqlite3_column_text(st, 2);
        PkgdTxStep step;
        memset(&step, 0, sizeof(step));
        step.pkg_name = strdup(pkg_name);
        if (strcmp(act, "INSTALL") == 0) {
            step.action = PKGD_STEP_ERASE;
        } else {
            step.action = (strcmp(act, "ERASE") == 0) ? PKGD_STEP_INSTALL : PKGD_STEP_UPGRADE;
            if (!old_meta) {
                sqlite3_finalize(st);

                pkgd_steps_free(inv_steps, inv_count);
                snprintf(err, err_sz, "missing old metadata for undo");
                return -1;
            }
            step.new_pkg = calloc(1, sizeof(PkgPackage));
            if (spkg_parse_manifest_json(old_meta, strlen(old_meta), step.new_pkg, err, err_sz) != 0) {
                free(step.new_pkg);
                sqlite3_finalize(st);

                pkgd_steps_free(inv_steps, inv_count);
                return -1;
            }
        }
        PkgdTxStep* ns = realloc(inv_steps, (inv_count + 1) * sizeof(PkgdTxStep));
        inv_steps = ns;
        inv_steps[inv_count++] = step;
    }
    sqlite3_finalize(st);


    char undo_summary[128];
    snprintf(undo_summary, sizeof(undo_summary), "undo tx %lld", (long long)target_tx_id);
    int64_t new_tx_id = 0;
    if (pkgd_db_begin_tx(db, "undo", undo_summary, "APPLYING", &new_tx_id) != 0) {
        for (size_t i = 0; i < inv_count; i++) {
            if (inv_steps[i].new_pkg) {
                pkg_package_free(inv_steps[i].new_pkg);
                free(inv_steps[i].new_pkg);
            }
        }
        pkgd_steps_free(inv_steps, inv_count);
        snprintf(err, err_sz, "failed to start undo transaction");
        return -1;
    }

    if (rollback_tx_files(db, target_tx_id) != 0 ||
        pkgd_db_apply_pkg_changes(db, inv_steps, inv_count) != 0) {
        pkgd_db_set_tx_state(db, new_tx_id, "ROLLED_BACK");
        for (size_t i = 0; i < inv_count; i++) {
            if (inv_steps[i].new_pkg) {
                pkg_package_free(inv_steps[i].new_pkg);
                free(inv_steps[i].new_pkg);
            }
        }
        pkgd_steps_free(inv_steps, inv_count);
        snprintf(err, err_sz, "failed applying undo");
        return -1;
    }

    pkgd_db_set_tx_state(db, target_tx_id, "UNDONE");
    pkgd_db_set_tx_state(db, new_tx_id, "COMMITTED");
    char udir[256];
    snprintf(udir, sizeof(udir), "%s/%lld", PKGD_UNDO_DIR, (long long)target_tx_id);
    remove_dir_recursive(udir, NULL, NULL);
    for (size_t i = 0; i < inv_count; i++) {
        if (inv_steps[i].new_pkg) {
            pkg_package_free(inv_steps[i].new_pkg);
            free(inv_steps[i].new_pkg);
        }
    }
    pkgd_steps_free(inv_steps, inv_count);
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
        rollback_tx_files(db, tx_id);
        char sdir[256], udir[256];
        snprintf(sdir, sizeof(sdir), "%s/%lld", PKGD_STAGE_DIR, (long long)tx_id);
        snprintf(udir, sizeof(udir), "%s/%lld", PKGD_UNDO_DIR, (long long)tx_id);
        remove_dir_recursive(sdir, NULL, NULL);
        remove_dir_recursive(udir, NULL, NULL);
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
            if (!S_ISLNK(fe->mode)) {
                char hex[65];
                uint64_t fsz = 0;
                if (sha256_hex_file(sys_path, hex, &fsz) != 0 || fsz != fe->size ||
                    strcmp(hex, fe->sha256_hex) != 0) {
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
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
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
