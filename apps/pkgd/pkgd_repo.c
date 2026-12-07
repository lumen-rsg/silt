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

static int load_conf_repos(PkgRepoEntry** out_repos, size_t* out_count) {
    *out_repos = NULL;
    *out_count = 0;
    FILE* fp = fopen(PKGD_REPOS_CONF_PATH, "r");
    if (!fp) return 0;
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
        PkgRepoEntry* nr = realloc(*out_repos, (*out_count + 1) * sizeof(PkgRepoEntry));
        if (!nr) break;
        *out_repos = nr;
        (*out_repos)[*out_count].name = strdup(name);
        (*out_repos)[*out_count].url = strdup(url);
        (*out_count)++;
    }
    fclose(fp);
    return 0;
}

int pkgd_repo_list_effective(sqlite3* db, PkgRepoEntry** out_repos, size_t* out_count) {
    *out_repos = NULL;
    *out_count = 0;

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
        PkgRepoEntry* nr = realloc(*out_repos, (*out_count + 1) * sizeof(PkgRepoEntry));
        if (!nr) break;
        *out_repos = nr;
        (*out_repos)[*out_count].name = strdup(conf[i].name);
        (*out_repos)[*out_count].url = strdup(conf[i].url);
        (*out_count)++;
    }
    pkgd_repos_free(conf, conf_cnt);

    for (size_t i = 0; i < db_cnt; i++) {
        int replaced = 0;
        for (size_t j = 0; j < *out_count; j++) {
            if (strcmp((*out_repos)[j].name, db_repos[i].name) == 0) {
                free((*out_repos)[j].url);
                (*out_repos)[j].url = strdup(db_repos[i].url);
                replaced = 1;
                break;
            }
        }
        if (!replaced) {
            PkgRepoEntry* nr = realloc(*out_repos, (*out_count + 1) * sizeof(PkgRepoEntry));
            if (!nr) break;
            *out_repos = nr;
            (*out_repos)[*out_count].name = strdup(db_repos[i].name);
            (*out_repos)[*out_count].url = strdup(db_repos[i].url);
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
    if (as_json) {
        repo_sb_append(&buf, &len, &cap, "[");
        for (size_t i = 0; i < count; i++) {
            int64_t synced_at = 0;
            (void)pkgd_db_get_repo_synced_at(db, repos[i].name, &synced_at);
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
            int64_t synced_at = 0;
            (void)pkgd_db_get_repo_synced_at(db, repos[i].name, &synced_at);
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

static int extract_json_string_field(const char* obj, size_t obj_len, const char* field, char* out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", field);
    size_t plen = strlen(pat);
    const char* end = obj + obj_len;
    for (const char* p = obj; p + plen < end; p++) {
        if (memcmp(p, pat, plen) != 0) continue;
        const char* q = p + plen;
        while (q < end && isspace((unsigned char)*q)) q++;
        if (q >= end || *q != ':') continue;
        q++;
        while (q < end && isspace((unsigned char)*q)) q++;
        if (q >= end || *q != '"') continue;
        q++;
        size_t o = 0;
        while (q < end && *q != '"') {
            if (*q == '\\' && q + 1 < end) q++;
            if (o + 1 < out_sz) out[o++] = *q;
            q++;
        }
        out[o] = '\0';
        return 0;
    }
    return -1;
}

static int extract_json_u64_field(const char* obj, size_t obj_len, const char* field, uint64_t* out_val) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", field);
    size_t plen = strlen(pat);
    const char* end = obj + obj_len;
    for (const char* p = obj; p + plen < end; p++) {
        if (memcmp(p, pat, plen) != 0) continue;
        const char* q = p + plen;
        while (q < end && isspace((unsigned char)*q)) q++;
        if (q >= end || *q != ':') continue;
        q++;
        while (q < end && isspace((unsigned char)*q)) q++;
        if (q >= end || !isdigit((unsigned char)*q)) continue;
        uint64_t v = 0;
        while (q < end && isdigit((unsigned char)*q)) {
            v = v * 10ULL + (uint64_t)(*q - '0');
            q++;
        }
        *out_val = v;
        return 0;
    }
    return -1;
}

static int parse_repo_index_json(const char* repo_name,
                                 const char* repo_url,
                                 const uint8_t* idx_buf,
                                 size_t idx_len,
                                 PkgCachedEntry** out_entries,
                                 size_t* out_count,
                                 char* err,
                                 size_t err_sz) {
    *out_entries = NULL;
    *out_count = 0;

    const char* s = (const char*)idx_buf;
    const char* end = s + idx_len;
    const char* pkgs_key = NULL;
    for (const char* p = s; p + 10 < end; p++) {
        if (memcmp(p, "\"packages\"", 10) == 0) {
            pkgs_key = p + 10;
            break;
        }
    }
    if (!pkgs_key) {
        snprintf(err, err_sz, "index.json missing 'packages' array");
        return -1;
    }
    const char* arr = pkgs_key;
    while (arr < end && *arr != '[') arr++;
    if (arr >= end) {
        snprintf(err, err_sz, "index.json malformed 'packages' array");
        return -1;
    }
    arr++;

    const char* cur = arr;
    while (cur < end) {
        while (cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\n' || *cur == '\r' || *cur == ',')) cur++;
        if (cur >= end || *cur == ']') break;
        if (*cur != '{') {
            pkgd_cached_entries_free(*out_entries, *out_count);
            *out_entries = NULL;
            *out_count = 0;
            snprintf(err, err_sz, "unexpected token in packages array");
            return -1;
        }
        const char* obj_start = cur;
        int depth = 0;
        int in_str = 0;
        while (cur < end) {
            char ch = *cur++;
            if (in_str) {
                if (ch == '\\' && cur < end) cur++;
                else if (ch == '"') in_str = 0;
            } else {
                if (ch == '"') in_str = 1;
                else if (ch == '{') depth++;
                else if (ch == '}') {
                    depth--;
                    if (depth == 0) break;
                }
            }
        }
        if (depth != 0) {
            pkgd_cached_entries_free(*out_entries, *out_count);
            *out_entries = NULL;
            *out_count = 0;
            snprintf(err, err_sz, "unterminated package object in index.json");
            return -1;
        }
        size_t obj_len = (size_t)(cur - obj_start);

        PkgCachedEntry ce;
        memset(&ce, 0, sizeof(ce));
        if (spkg_parse_manifest_json(obj_start, obj_len, &ce.pkg, err, err_sz) != 0) {
            pkgd_cached_entries_free(*out_entries, *out_count);
            *out_entries = NULL;
            *out_count = 0;
            return -1;
        }
        char fname[256] = {0};
        if (extract_json_string_field(obj_start, obj_len, "filename", fname, sizeof(fname)) != 0 ||
            extract_json_string_field(obj_start, obj_len, "pkg_sha256", ce.pkg_sha256, sizeof(ce.pkg_sha256)) != 0) {
            pkg_package_free(&ce.pkg);
            pkgd_cached_entries_free(*out_entries, *out_count);
            *out_entries = NULL;
            *out_count = 0;
            snprintf(err, err_sz, "package %s missing filename or pkg_sha256", ce.pkg.name);
            return -1;
        }
        (void)extract_json_u64_field(obj_start, obj_len, "comp_size", &ce.comp_size);
        (void)extract_json_u64_field(obj_start, obj_len, "raw_size", &ce.raw_size);
        ce.repo_name = strdup(repo_name);
        ce.repo_url = strdup(repo_url);
        ce.filename = strdup(fname);

        PkgCachedEntry* na = realloc(*out_entries, (*out_count + 1) * sizeof(PkgCachedEntry));
        if (!na) {
            pkg_package_free(&ce.pkg);
            free(ce.repo_name);
            free(ce.repo_url);
            free(ce.filename);
            pkgd_cached_entries_free(*out_entries, *out_count);
            *out_entries = NULL;
            *out_count = 0;
            snprintf(err, err_sz, "out of memory");
            return -1;
        }
        *out_entries = na;
        (*out_entries)[(*out_count)++] = ce;
    }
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
        snprintf(idx_url, sizeof(idx_url), "%s%sindex.json", repos[i].url, sep);
        snprintf(sig_url, sizeof(sig_url), "%s%sindex.json.sig", repos[i].url, sep);

        uint8_t *idx_buf = NULL, *sig_buf = NULL;
        size_t idx_len = 0, sig_len = 0;
        if (pkgd_http_get(idx_url, &idx_buf, &idx_len, err, err_sz) != 0) {
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            return -1;
        }
        if (pkgd_http_get(sig_url, &sig_buf, &sig_len, err, err_sz) != 0) {
            free(idx_buf);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            return -1;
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
        if (parse_repo_index_json(repos[i].name, repos[i].url, idx_buf, idx_len, &entries, &entry_cnt, err, err_sz) != 0) {
            free(idx_buf);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            return -1;
        }
        free(idx_buf);

        if (pkgd_db_replace_repo_cache(db, repos[i].name, repos[i].url, entries, entry_cnt) != 0) {
            pkgd_cached_entries_free(entries, entry_cnt);
            free(out);
            pkgd_repos_free(repos, repo_cnt);
            snprintf(err, err_sz, "failed caching metadata for '%s'", repos[i].name);
            return -1;
        }

        char line[256];
        int n = snprintf(line, sizeof(line), "Updated '%s': %zu package(s).\n", repos[i].name, entry_cnt);
        if (n > 0) {
            if (len + (size_t)n + 1 > cap) {
                while (cap < len + (size_t)n + 1) cap *= 2;
                out = realloc(out, cap);
            }
            memcpy(out + len, line, (size_t)n + 1);
            len += (size_t)n;
        }
        pkgd_cached_entries_free(entries, entry_cnt);
    }

    pkgd_repos_free(repos, repo_cnt);
    *out_text = out;
    return 0;
}

static uint8_t* read_file_all(const char* path, size_t* out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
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
    if (pkgd_ensure_dir(PKGD_CACHE_DIR) != 0) {
        snprintf(err, err_sz, "cannot create %s", PKGD_CACHE_DIR);
        return -1;
    }
    char cache_path[512];
    snprintf(cache_path, sizeof(cache_path), "%s/%s", PKGD_CACHE_DIR, entry->filename);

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
        snprintf(url, sizeof(url), "%s%s%s", entry->repo_url, sep, entry->filename);
        if (pkgd_http_get(url, &blob, &blob_len, err, err_sz) != 0) {
            return -1;
        }
        if (sha256_hex_buf(blob, blob_len, hex) != 0 || strcmp(hex, entry->pkg_sha256) != 0) {
            free(blob);
            snprintf(err, err_sz, "downloaded %s SHA-256 mismatch", entry->filename);
            return -1;
        }
        int wfd = open(cache_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (wfd >= 0) {
            size_t off = 0;
            while (off < blob_len) {
                ssize_t w = write(wfd, blob + off, blob_len - off);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                off += (size_t)w;
            }
            close(wfd);
        }
    }

    int rc = spkg_load_and_verify(blob, blob_len, PKGD_KEYS_PATH, out_pkg, err, err_sz);
    free(blob);
    return rc;
}

int pkgd_download_and_verify_spkg_to_dir(const PkgCachedEntry* entry,
                                         const char* dl_stage_dir,
                                         size_t step_idx,
                                         PkgPackage* out_pkg,
                                         char* err,
                                         size_t err_sz) {
    if (pkgd_ensure_dir(PKGD_CACHE_DIR) != 0) {
        snprintf(err, err_sz, "cannot create %s", PKGD_CACHE_DIR);
        return -1;
    }
    char cache_path[512];
    snprintf(cache_path, sizeof(cache_path), "%s/%s", PKGD_CACHE_DIR, entry->filename);

    char hex[65] = {0};
    int have_cached = (sha256_hex_file(cache_path, hex, NULL) == 0 && strcmp(hex, entry->pkg_sha256) == 0);
    if (!have_cached) {
        char url[1024];
        size_t ulen = strlen(entry->repo_url);
        const char* sep = (ulen > 0 && entry->repo_url[ulen - 1] == '/') ? "" : "/";
        snprintf(url, sizeof(url), "%s%s%s", entry->repo_url, sep, entry->filename);

        char tmp_path[544];
        snprintf(tmp_path, sizeof(tmp_path), "%s.part", cache_path);
        if (pkgd_http_get_to_file(url, tmp_path, err, err_sz) != 0) {
            return -1;
        }
        if (sha256_hex_file(tmp_path, hex, NULL) != 0 || strcmp(hex, entry->pkg_sha256) != 0) {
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
    }

    return spkg_load_and_verify_file(cache_path, PKGD_KEYS_PATH, dl_stage_dir, step_idx, out_pkg, err, err_sz);
}
