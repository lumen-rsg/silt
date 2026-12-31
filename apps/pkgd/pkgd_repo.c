#include "pkgd_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int pkgd_repo_valid_filename(const char* name) {
    if (!name || name[0] == '\0') return 0;
    size_t len = strlen(name);
    if (len >= 200U) return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strstr(name, "..") != NULL) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        int ok = (c >= 'A' && c <= 'Z') ||
                 (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') ||
                 c == '.' || c == '_' || c == '+' || c == '-';
        if (!ok) return 0;
    }
    return 1;
}

static int str_array_matches(char* const* a, size_t ac, char* const* b, size_t bc) {
    if (ac != bc) return 0;
    for (size_t i = 0; i < ac; i++) {
        const char* sa = a[i] ? a[i] : "";
        const char* sb = b[i] ? b[i] : "";
        if (strcmp(sa, sb) != 0) return 0;
    }
    return 1;
}

static int verify_pkg_matches_entry(const PkgCachedEntry* entry,
                                    const PkgPackage* pkg,
                                    char* err,
                                    size_t err_sz) {
    if (!entry || !pkg || !pkg->name || !pkg->version || !pkg->arch ||
        !entry->pkg.name || !entry->pkg.version || !entry->pkg.arch) {
        snprintf(err, err_sz, "invalid package metadata for cross-verification");
        return -1;
    }
    if (strcmp(pkg->name, entry->pkg.name) != 0 ||
        strcmp(pkg->version, entry->pkg.version) != 0 ||
        pkg->release != entry->pkg.release ||
        strcmp(pkg->arch, entry->pkg.arch) != 0) {
        snprintf(err, err_sz, "downloaded package %s-%s-%lld (%s) does not match solved %s-%s-%lld (%s)",
                 pkg->name, pkg->version, (long long)pkg->release, pkg->arch,
                 entry->pkg.name, entry->pkg.version, (long long)entry->pkg.release, entry->pkg.arch);
        return -1;
    }
    if (!str_array_matches(pkg->provides, pkg->provides_count, entry->pkg.provides, entry->pkg.provides_count) ||
        !str_array_matches(pkg->requires, pkg->requires_count, entry->pkg.requires, entry->pkg.requires_count) ||
        !str_array_matches(pkg->conflicts, pkg->conflicts_count, entry->pkg.conflicts, entry->pkg.conflicts_count)) {
        snprintf(err, err_sz, "downloaded package %s dependency metadata does not match repository index",
                 pkg->name);
        return -1;
    }
    return 0;
}

static int load_conf_repos(PkgRepoEntry** out_repos, size_t* out_count) {
    *out_repos = NULL;
    *out_count = 0;
    FILE* fp = fopen(PKGD_REPOS_CONF_PATH, "r");
    if (!fp) return 0;
    size_t cap = 0;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char* p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#') continue;
        char* name = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p == '\0') continue;
        *p++ = '\0';
        while (*p && isspace((unsigned char)*p)) p++;
        char* url = p;
        size_t ulen = strlen(url);
        while (ulen > 0 && isspace((unsigned char)url[ulen - 1])) url[--ulen] = '\0';
        if (ulen == 0) continue;
        if (*out_count == cap) {
            size_t ncap = (cap == 0) ? 8 : (cap * 2);
            PkgRepoEntry* nr = realloc(*out_repos, ncap * sizeof(PkgRepoEntry));
            if (!nr) break;
            *out_repos = nr;
            cap = ncap;
        }
        char* dn = strdup(name);
        char* du = strdup(url);
        if (!dn || !du) {
            free(dn);
            free(du);
            break;
        }
        (*out_repos)[*out_count].name = dn;
        (*out_repos)[*out_count].url = du;
        (*out_repos)[*out_count].synced_at = 0;
        (*out_count)++;
    }
    fclose(fp);
    return 0;
}

int pkgd_repo_list_effective(sqlite3* db, PkgRepoEntry** out_repos, size_t* out_count) {
    *out_repos = NULL;
    *out_count = 0;
    size_t cap = 0;

    PkgRepoEntry* conf = NULL;
    size_t conf_cnt = 0;
    load_conf_repos(&conf, &conf_cnt);

    PkgRepoEntry* db_repos = NULL;
    size_t db_cnt = 0;
    if (pkgd_db_load_repos(db, &db_repos, &db_cnt) != 0) {
        pkgd_repos_free(conf, conf_cnt);
        return -1;
    }

    for (size_t i = 0; i < conf_cnt; i++) {
        if (*out_count == cap) {
            size_t ncap = (cap == 0) ? 8 : (cap * 2);
            PkgRepoEntry* nr = realloc(*out_repos, ncap * sizeof(PkgRepoEntry));
            if (!nr) break;
            *out_repos = nr;
            cap = ncap;
        }
        char* dn = strdup(conf[i].name);
        char* du = strdup(conf[i].url);
        if (!dn || !du) {
            free(dn);
            free(du);
            break;
        }
        (*out_repos)[*out_count].name = dn;
        (*out_repos)[*out_count].url = du;
        (*out_repos)[*out_count].synced_at = 0;
        (*out_count)++;
    }
    pkgd_repos_free(conf, conf_cnt);

    for (size_t i = 0; i < db_cnt; i++) {
        int replaced = 0;
        for (size_t j = 0; j < *out_count; j++) {
            if (strcmp((*out_repos)[j].name, db_repos[i].name) == 0) {
                char* du = strdup(db_repos[i].url);
                if (du) {
                    free((*out_repos)[j].url);
                    (*out_repos)[j].url = du;
                }
                replaced = 1;
                break;
            }
        }
        if (!replaced) {
            if (*out_count == cap) {
                size_t ncap = (cap == 0) ? 8 : (cap * 2);
                PkgRepoEntry* nr = realloc(*out_repos, ncap * sizeof(PkgRepoEntry));
                if (!nr) break;
                *out_repos = nr;
                cap = ncap;
            }
            char* dn = strdup(db_repos[i].name);
            char* du = strdup(db_repos[i].url);
            if (!dn || !du) {
                free(dn);
                free(du);
                break;
            }
            (*out_repos)[*out_count].name = dn;
            (*out_repos)[*out_count].url = du;
            (*out_repos)[*out_count].synced_at = 0;
            (*out_count)++;
        }
    }
    pkgd_repos_free(db_repos, db_cnt);
    return 0;
}

static void repo_sb_append(char** buf, size_t* len, size_t* cap, const char* s) {
    size_t slen = strlen(s);
    if (*len + slen + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 256 : *cap;
        while (ncap < *len + slen + 1) ncap *= 2;
        char* nb = realloc(*buf, ncap);
        if (!nb) return;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, slen + 1);
    *len += slen;
}

int pkgd_repo_format_list(sqlite3* db, int as_json, char** out_text) {
    PkgRepoEntry* repos = NULL;
    size_t count = 0;
    if (pkgd_repo_list_effective(db, &repos, &count) != 0) return -1;
    size_t cap = 256;
    size_t len = 0;
    char* buf = malloc(cap);
    if (!buf) {
        pkgd_repos_free(repos, count);
        return -1;
    }
    buf[0] = '\0';
    if (count > 0) {
        (void)pkgd_db_fill_repos_synced_at(db, repos, count);
    }
    if (as_json) {
        repo_sb_append(&buf, &len, &cap, "[");
        for (size_t i = 0; i < count; i++) {
            int64_t synced_at = repos[i].synced_at;
            if (i > 0) repo_sb_append(&buf, &len, &cap, ",");
            repo_sb_append(&buf, &len, &cap, "{\"name\":");
            pkgd_json_append_escaped(&buf, &len, &cap, repos[i].name);
            repo_sb_append(&buf, &len, &cap, ",\"url\":");
            pkgd_json_append_escaped(&buf, &len, &cap, repos[i].url);
            char tail[64];
            snprintf(tail, sizeof(tail), ",\"synced_at\":%lld}", (long long)synced_at);
            repo_sb_append(&buf, &len, &cap, tail);
        }
        repo_sb_append(&buf, &len, &cap, "]\n");
    } else if (count == 0) {
        snprintf(buf, cap, "(no repositories configured)\n");
    } else {
        for (size_t i = 0; i < count; i++) {
            int64_t synced_at = repos[i].synced_at;
            char sync_buf[48] = "never";
            if (synced_at > 0) {
                time_t tt = (time_t)synced_at;
                struct tm tm_utc;
                if (gmtime_r(&tt, &tm_utc) != NULL) {
                    strftime(sync_buf, sizeof(sync_buf), "%Y-%m-%d %H:%M:%S UTC", &tm_utc);
                }
            }
            char line[512];
            snprintf(line, sizeof(line), "%-16s %-44s (last sync: %s)\n",
                     repos[i].name, repos[i].url, sync_buf);
            repo_sb_append(&buf, &len, &cap, line);
        }
    }
    pkgd_repos_free(repos, count);
    *out_text = buf;
    return 0;
}

int pkgd_repo_update_all(sqlite3* db, char** out_text, char* err, size_t err_sz) {
    PkgRepoEntry* repos = NULL;
    size_t repo_cnt = 0;
    if (pkgd_repo_list_effective(db, &repos, &repo_cnt) != 0) {
        snprintf(err, err_sz, "failed loading repositories");
        return -1;
    }
    if (repo_cnt == 0) {
        pkgd_repos_free(repos, repo_cnt);
        snprintf(err, err_sz, "no repositories configured");
        return -1;
    }

    size_t cap = 512, len = 0;
    char* out = malloc(cap);
    if (!out) {
        pkgd_repos_free(repos, repo_cnt);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    out[0] = '\0';

    for (size_t i = 0; i < repo_cnt; i++) {
        char idx_url[1024], sig_url[1024];
        size_t ulen = strlen(repos[i].url);
        const char* sep = (ulen > 0 && repos[i].url[ulen - 1] == '/') ? "" : "/";
        int n1 = snprintf(idx_url, sizeof(idx_url), "%s%sindex.json", repos[i].url, sep);
        int n2 = snprintf(sig_url, sizeof(sig_url), "%s%sindex.json.sig", repos[i].url, sep);
        if (n1 <= 0 || (size_t)n1 >= sizeof(idx_url) || n2 <= 0 || (size_t)n2 >= sizeof(sig_url)) {
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            snprintf(err, err_sz, "repository '%s' URL too long", repos[i].name);
            return -1;
        }

        int64_t prev_serial = 0;
        int64_t prev_expires_at = 0;
        char prev_url[512] = {0};
        char prev_etag[256] = {0};
        char prev_sig_etag[256] = {0};
        (void)pkgd_db_get_repo_sync_meta(db, repos[i].name,
                                         &prev_serial, &prev_expires_at,
                                         prev_url, sizeof(prev_url),
                                         prev_etag, sizeof(prev_etag),
                                         prev_sig_etag, sizeof(prev_sig_etag));

        time_t now_ts = time(NULL);
        int same_url = (prev_url[0] != '\0' && strcmp(prev_url, repos[i].url) == 0);
        int can_cond = same_url && prev_etag[0] != '\0' && prev_sig_etag[0] != '\0' &&
                       prev_serial > 0 && prev_expires_at > 0 &&
                       now_ts > 0 && (int64_t)now_ts <= prev_expires_at;

        uint8_t *idx_buf = NULL, *sig_buf = NULL;
        size_t idx_len = 0, sig_len = 0;
        char new_etag[256] = {0};
        char new_sig_etag[256] = {0};
        int idx_not_mod = 0;
        int sig_not_mod = 0;

        if (pkgd_http_get_conditional(idx_url,
                                      can_cond ? prev_etag : NULL,
                                      1,
                                      &idx_buf,
                                      &idx_len,
                                      new_etag,
                                      sizeof(new_etag),
                                      &idx_not_mod,
                                      err,
                                      err_sz) != 0) {
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            return -1;
        }
        if (idx_not_mod) {
            /* Verify index.json.sig is also unchanged before trusting 304 fast path */
            if (pkgd_http_get_conditional(sig_url,
                                          prev_sig_etag,
                                          0,
                                          &sig_buf,
                                          &sig_len,
                                          new_sig_etag,
                                          sizeof(new_sig_etag),
                                          &sig_not_mod,
                                          err,
                                          err_sz) != 0) {
                free(out);
                pkgd_repos_free(repos, repo_cnt);
                return -1;
            }
            if (sig_not_mod) {
                size_t cached_cnt = 0;
                const char* keep_etag = new_etag[0] ? new_etag : prev_etag;
                const char* keep_sig_etag = new_sig_etag[0] ? new_sig_etag : prev_sig_etag;
                (void)pkgd_db_touch_repo_sync(db, repos[i].name, repos[i].url,
                                              prev_serial, prev_expires_at,
                                              keep_etag, keep_sig_etag, &cached_cnt);
                char line[256];
                snprintf(line, sizeof(line), "Updated '%s': %zu package(s).\n", repos[i].name, cached_cnt);
                repo_sb_append(&out, &len, &cap, line);
                continue;
            }
            /* Signature changed while index returned 304: re-fetch index unconditionally */
            if (pkgd_http_get_conditional(idx_url, NULL, 1, &idx_buf, &idx_len,
                                          new_etag, sizeof(new_etag), NULL, err, err_sz) != 0) {
                free(sig_buf);
                free(out);
                pkgd_repos_free(repos, repo_cnt);
                return -1;
            }
        } else {
            if (pkgd_http_get_conditional(sig_url, NULL, 0, &sig_buf, &sig_len,
                                          new_sig_etag, sizeof(new_sig_etag), NULL, err, err_sz) != 0) {
                free(idx_buf);
                free(out);
                pkgd_repos_free(repos, repo_cnt);
                return -1;
            }
        }

        if (sig_len != 64 || spkg_verify_ed25519_detached(PKGD_KEYS_PATH, idx_buf, idx_len, sig_buf) != 0) {
            free(sig_buf);
            free(idx_buf);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            snprintf(err, err_sz, "repository '%s' index.json signature verification failed", repos[i].name);
            return -1;
        }
        free(sig_buf);

        PkgCachedEntry* entries = NULL;
        size_t entry_cnt = 0;
        PkgRepoIndexMeta meta;
        memset(&meta, 0, sizeof(meta));
        if (spkg_parse_repo_index_json(repos[i].name, repos[i].url, idx_buf, idx_len,
                                       &entries, &entry_cnt, &meta, err, err_sz) != 0) {
            free(idx_buf);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            return -1;
        }
        free(idx_buf);

        if (!meta.has_serial || meta.serial <= 0) {
            pkgd_cached_entries_free(entries, entry_cnt);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            snprintf(err, err_sz, "repository '%s' metadata missing valid 'serial'", repos[i].name);
            return -1;
        }
        if (!meta.has_expires_at || meta.expires_at <= 0) {
            pkgd_cached_entries_free(entries, entry_cnt);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            snprintf(err, err_sz, "repository '%s' metadata missing valid 'expires_at'", repos[i].name);
            return -1;
        }
        {
            time_t now = time(NULL);
            if (now <= 0 || (int64_t)now > meta.expires_at) {
                pkgd_cached_entries_free(entries, entry_cnt);
                free(out);
                pkgd_repos_free(repos, repo_cnt);
                snprintf(err, err_sz, "repository '%s' metadata has expired", repos[i].name);
                return -1;
            }
        }
        if (prev_serial > 0 && meta.serial < prev_serial) {
            pkgd_cached_entries_free(entries, entry_cnt);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            snprintf(err, err_sz,
                     "repository '%s' metadata rollback detected (serial %lld < %lld)",
                     repos[i].name, (long long)meta.serial, (long long)prev_serial);
            return -1;
        }

        if (same_url && prev_serial > 0 && meta.serial == prev_serial) {
            /* Signed serial unchanged on same URL: skip full repo_cache rewrite */
            if (pkgd_db_touch_repo_sync(db, repos[i].name, repos[i].url,
                                        meta.serial, meta.expires_at,
                                        new_etag, new_sig_etag, NULL) != 0) {
                pkgd_cached_entries_free(entries, entry_cnt);
                free(out);
                pkgd_repos_free(repos, repo_cnt);
                snprintf(err, err_sz, "failed updating sync metadata for '%s'", repos[i].name);
                return -1;
            }
        } else if (pkgd_db_replace_repo_cache_ex(db, repos[i].name, repos[i].url, entries, entry_cnt,
                                                 meta.serial, meta.expires_at,
                                                 new_etag, new_sig_etag) != 0) {
            pkgd_cached_entries_free(entries, entry_cnt);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            snprintf(err, err_sz, "failed caching metadata for '%s'", repos[i].name);
            return -1;
        }

        char line[256];
        snprintf(line, sizeof(line), "Updated '%s': %zu package(s).\n", repos[i].name, entry_cnt);
        repo_sb_append(&out, &len, &cap, line);
        pkgd_cached_entries_free(entries, entry_cnt);
    }

    pkgd_repos_free(repos, repo_cnt);
    *out_text = out;
    return 0;
}

static uint8_t* read_file_all(const char* path, size_t* out_len) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > 64ULL * 1024ULL * 1024ULL) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t* buf = malloc(sz);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t off = 0;
    while (off < sz) {
        ssize_t r = read(fd, buf + off, sz - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    close(fd);
    if (off != sz) {
        free(buf);
        return NULL;
    }
    *out_len = sz;
    return buf;
}

int pkgd_download_and_verify_spkg(const PkgCachedEntry* entry, PkgPackage* out_pkg, char* err, size_t err_sz) {
    if (!entry || !pkgd_repo_valid_filename(entry->filename)) {
        snprintf(err, err_sz, "invalid package filename");
        return -1;
    }
    if (pkgd_ensure_dir(PKGD_CACHE_DIR) != 0) {
        snprintf(err, err_sz, "cannot create %s", PKGD_CACHE_DIR);
        return -1;
    }
    char cache_path[512];
    int cn = snprintf(cache_path, sizeof(cache_path), "%s/%s", PKGD_CACHE_DIR, entry->filename);
    if (cn <= 0 || (size_t)cn >= sizeof(cache_path)) {
        snprintf(err, err_sz, "cache path too long");
        return -1;
    }

    uint8_t* blob = NULL;
    size_t blob_len = 0;
    char hex[65] = {0};

    blob = read_file_all(cache_path, &blob_len);
    if (blob) {
        if (sha256_hex_buf(blob, blob_len, hex) != 0 || strcmp(hex, entry->pkg_sha256) != 0) {
            free(blob);
            blob = NULL;
            blob_len = 0;
        }
    }

    if (!blob) {
        char url[1024];
        size_t ulen = strlen(entry->repo_url);
        const char* sep = (ulen > 0 && entry->repo_url[ulen - 1] == '/') ? "" : "/";
        int un = snprintf(url, sizeof(url), "%s%s%s", entry->repo_url, sep, entry->filename);
        if (un <= 0 || (size_t)un >= sizeof(url)) {
            snprintf(err, err_sz, "package URL too long");
            return -1;
        }
        if (pkgd_http_get(url, &blob, &blob_len, err, err_sz) != 0) {
            return -1;
        }
        if (sha256_hex_buf(blob, blob_len, hex) != 0 || strcmp(hex, entry->pkg_sha256) != 0) {
            free(blob);
            snprintf(err, err_sz, "downloaded %s SHA-256 mismatch", entry->filename);
            return -1;
        }
        unlink(cache_path);
        int wfd = open(cache_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
        if (wfd >= 0) {
            size_t off = 0;
            while (off < blob_len) {
                ssize_t w = write(wfd, blob + off, blob_len - off);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (w == 0) break;
                off += (size_t)w;
            }
            close(wfd);
        }
    }

    int rc = spkg_load_and_verify(blob, blob_len, PKGD_KEYS_PATH, out_pkg, err, err_sz);
    free(blob);
    if (rc != 0) return rc;
    if (verify_pkg_matches_entry(entry, out_pkg, err, err_sz) != 0) {
        pkg_package_free(out_pkg);
        return -1;
    }
    return 0;
}

int pkgd_download_and_verify_spkg_to_dir_budget(const PkgCachedEntry* entry,
                                                const char* dl_stage_dir,
                                                size_t step_idx,
                                                size_t* tx_mem_budget,
                                                PkgPackage* out_pkg,
                                                char* err,
                                                size_t err_sz) {
    if (!entry || !pkgd_repo_valid_filename(entry->filename)) {
        snprintf(err, err_sz, "invalid package filename");
        return -1;
    }
    if (pkgd_ensure_dir(PKGD_CACHE_DIR) != 0) {
        snprintf(err, err_sz, "cannot create %s", PKGD_CACHE_DIR);
        return -1;
    }
    char cache_path[512];
    int cn = snprintf(cache_path, sizeof(cache_path), "%s/%s", PKGD_CACHE_DIR, entry->filename);
    if (cn <= 0 || (size_t)cn >= sizeof(cache_path)) {
        snprintf(err, err_sz, "cache path too long");
        return -1;
    }

    /* Cache-hit single-pass fast path: verify full-file SHA-256, Ed25519 signature,
     * payload SHA-256, and extract in ONE read pass without pre-scanning cache_path. */
    struct stat cst;
    if (lstat(cache_path, &cst) == 0 && S_ISREG(cst.st_mode)) {
        size_t saved_budget = tx_mem_budget ? *tx_mem_budget : 0;
        char cache_err[256] = {0};
        if (spkg_load_and_verify_file_ex(cache_path, PKGD_KEYS_PATH, dl_stage_dir, step_idx,
                                         entry->pkg_sha256, tx_mem_budget, out_pkg,
                                         cache_err, sizeof(cache_err)) == 0) {
            if (verify_pkg_matches_entry(entry, out_pkg, err, err_sz) != 0) {
                for (size_t i = 0; i < out_pkg->files_count; i++) {
                    if (out_pkg->files[i].staged_path) unlink(out_pkg->files[i].staged_path);
                }
                pkg_package_free(out_pkg);
                return -1;
            }
            return 0;
        }
        /* Cached file was stale or corrupt; restore budget, remove it, and re-download */
        if (tx_mem_budget) *tx_mem_budget = saved_budget;
        unlink(cache_path);
    }

    char url[1024];
    size_t ulen = strlen(entry->repo_url);
    const char* sep = (ulen > 0 && entry->repo_url[ulen - 1] == '/') ? "" : "/";
    int un = snprintf(url, sizeof(url), "%s%s%s", entry->repo_url, sep, entry->filename);
    if (un <= 0 || (size_t)un >= sizeof(url)) {
        snprintf(err, err_sz, "package URL too long");
        return -1;
    }

    char tmp_path[544];
    snprintf(tmp_path, sizeof(tmp_path), "%s.part", cache_path);
    unlink(tmp_path);
    uint64_t max_dl = 0;
    if (entry->comp_size > 0 && entry->comp_size <= 510ULL * 1024ULL * 1024ULL) {
        max_dl = entry->comp_size + 2ULL * 1024ULL * 1024ULL;
    }
    char dl_hex[65] = {0};
    if (pkgd_http_get_to_file_ex(url, tmp_path, max_dl, dl_hex, err, err_sz) != 0) {
        return -1;
    }
    if (strcmp(dl_hex, entry->pkg_sha256) != 0) {
        unlink(tmp_path);
        snprintf(err, err_sz, "downloaded %s SHA-256 mismatch", entry->filename);
        return -1;
    }
    unlink(cache_path);
    if (rename(tmp_path, cache_path) != 0) {
        unlink(tmp_path);
        snprintf(err, err_sz, "failed caching %s", entry->filename);
        return -1;
    }

    if (spkg_load_and_verify_file_ex(cache_path, PKGD_KEYS_PATH, dl_stage_dir, step_idx,
                                     NULL, tx_mem_budget, out_pkg, err, err_sz) != 0) {
        return -1;
    }
    if (verify_pkg_matches_entry(entry, out_pkg, err, err_sz) != 0) {
        for (size_t i = 0; i < out_pkg->files_count; i++) {
            if (out_pkg->files[i].staged_path) unlink(out_pkg->files[i].staged_path);
        }
        pkg_package_free(out_pkg);
        return -1;
    }
    return 0;
}

int pkgd_download_and_verify_spkg_to_dir(const PkgCachedEntry* entry,
                                         const char* dl_stage_dir,
                                         size_t step_idx,
                                         PkgPackage* out_pkg,
                                         char* err,
                                         size_t err_sz) {
    return pkgd_download_and_verify_spkg_to_dir_budget(entry, dl_stage_dir, step_idx, NULL, out_pkg, err, err_sz);
}
