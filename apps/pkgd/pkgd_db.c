#include "pkgd_internal.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

static pthread_mutex_t g_gen_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_wal_mode = 0;
static uint64_t g_installed_gen = 1;
static uint64_t g_repo_gen = 1;

int pkgd_db_is_wal_mode(void) {
    return __atomic_load_n(&g_wal_mode, __ATOMIC_ACQUIRE);
}

uint64_t pkgd_db_get_installed_gen(void) {
    pthread_mutex_lock(&g_gen_mutex);
    uint64_t v = g_installed_gen;
    pthread_mutex_unlock(&g_gen_mutex);
    return v;
}

uint64_t pkgd_db_get_repo_gen(void) {
    pthread_mutex_lock(&g_gen_mutex);
    uint64_t v = g_repo_gen;
    pthread_mutex_unlock(&g_gen_mutex);
    return v;
}

static void bump_installed_gen(void) {
    pthread_mutex_lock(&g_gen_mutex);
    g_installed_gen++;
    pthread_mutex_unlock(&g_gen_mutex);
}

static void bump_repo_gen(sqlite3* db) {
    pthread_mutex_lock(&g_gen_mutex);
    g_repo_gen++;
    pthread_mutex_unlock(&g_gen_mutex);
    if (db) {
        sqlite3_stmt* st = NULL;
        int64_t cur_ver = 0;
        if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) cur_ver = sqlite3_column_int64(st, 0);
            sqlite3_finalize(st);
        }
        char sql[64];
        snprintf(sql, sizeof(sql), "PRAGMA user_version=%lld;", (long long)(cur_ver + 1));
        (void)sqlite3_exec(db, sql, NULL, NULL, NULL);
    }
}

int pkgd_db_get_repo_revision(sqlite3* db, int64_t* out_rev, int64_t* out_cache_count) {
    if (out_rev) *out_rev = 0;
    if (out_cache_count) *out_cache_count = 0;
    sqlite3_stmt* st = NULL;
    if (out_rev && sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) *out_rev = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (out_cache_count &&
        sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM repo_cache;", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) *out_cache_count = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    return 0;
}

static int exec_sql(sqlite3* db, const char* sql, char* err, size_t err_sz) {
    char* serr = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &serr);
    if (rc != SQLITE_OK) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "sqlite error (%d): %s", rc, serr ? serr : sqlite3_errmsg(db));
        }
        sqlite3_free(serr);
        return -1;
    }
    return 0;
}

static void sb_append_n(char** buf, size_t* len, size_t* cap, const char* s, size_t slen) {
    if (slen == 0 && *buf != NULL) return;
    if (*len + slen + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 512 : *cap;
        while (ncap < *len + slen + 1) ncap *= 2;
        char* nb = realloc(*buf, ncap);
        if (!nb) return;
        *buf = nb;
        *cap = ncap;
    }
    if (slen > 0) memcpy(*buf + *len, s, slen);
    *len += slen;
    (*buf)[*len] = '\0';
}

static void sb_append(char** buf, size_t* len, size_t* cap, const char* s) {
    sb_append_n(buf, len, cap, s, strlen(s));
}

void pkgd_json_append_escaped(char** buf, size_t* len, size_t* cap, const char* s) {
    sb_append_n(buf, len, cap, "\"", 1);
    if (s) {
        const unsigned char* p = (const unsigned char*)s;
        while (*p) {
            const unsigned char* span = p;
            while (*p && *p >= 0x20U && *p != '"' && *p != '\\') p++;
            if (p > span) {
                sb_append_n(buf, len, cap, (const char*)span, (size_t)(p - span));
            }
            if (!*p) break;
            if (*p == '"') sb_append_n(buf, len, cap, "\\\"", 2);
            else if (*p == '\\') sb_append_n(buf, len, cap, "\\\\", 2);
            else if (*p == '\n') sb_append_n(buf, len, cap, "\\n", 2);
            else if (*p == '\r') sb_append_n(buf, len, cap, "\\r", 2);
            else if (*p == '\t') sb_append_n(buf, len, cap, "\\t", 2);
            else if (*p == '\b') sb_append_n(buf, len, cap, "\\b", 2);
            else if (*p == '\f') sb_append_n(buf, len, cap, "\\f", 2);
            else {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)*p);
                sb_append_n(buf, len, cap, esc, 6);
            }
            p++;
        }
    }
    sb_append_n(buf, len, cap, "\"", 1);
}

static char* str_array_to_json(char** arr, size_t count) {
    char* out = NULL;
    size_t len = 0, cap = 0;
    sb_append_n(&out, &len, &cap, "[", 1);
    for (size_t i = 0; i < count; i++) {
        if (i > 0) sb_append_n(&out, &len, &cap, ",", 1);
        pkgd_json_append_escaped(&out, &len, &cap, arr[i] ? arr[i] : "");
    }
    sb_append_n(&out, &len, &cap, "]", 1);
    return out;
}

static int db_hex_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static void parse_json_str_array_simple(const char* json, char*** out_arr, size_t* out_count) {
    *out_arr = NULL;
    *out_count = 0;
    if (!json || json[0] != '[') return;
    size_t arr_cap = 0;
    const char* p = json + 1;
    while (*p) {
        while (*p && (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (*p == ']' || *p == '\0') break;
        if (*p != '"') break;
        p++;
        size_t cap = 64;
        size_t len = 0;
        char* buf = malloc(cap);
        if (!buf) break;
        while (*p && *p != '"') {
            char ch = *p++;
            if (ch == '\\' && *p != '\0') {
                char esc = *p++;
                if (esc == 'n') ch = '\n';
                else if (esc == 'r') ch = '\r';
                else if (esc == 't') ch = '\t';
                else if (esc == 'b') ch = '\b';
                else if (esc == 'f') ch = '\f';
                else if (esc == 'u' && p[0] && p[1] && p[2] && p[3]) {
                    int h0 = db_hex_val(p[0]);
                    int h1 = db_hex_val(p[1]);
                    int h2 = db_hex_val(p[2]);
                    int h3 = db_hex_val(p[3]);
                    if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                        ch = (char)(((h0 << 12) | (h1 << 8) | (h2 << 4) | h3) & 0xFF);
                        p += 4;
                    } else {
                        ch = esc;
                    }
                } else {
                    ch = esc;
                }
            }
            if (len + 2 > cap) {
                cap *= 2;
                char* nb = realloc(buf, cap);
                if (!nb) {
                    free(buf);
                    return;
                }
                buf = nb;
            }
            buf[len++] = ch;
        }
        if (*p == '"') p++;
        buf[len] = '\0';
        if (*out_count == arr_cap) {
            size_t ncap = (arr_cap == 0) ? 8 : (arr_cap * 2);
            char** na = realloc(*out_arr, ncap * sizeof(char*));
            if (!na) {
                free(buf);
                break;
            }
            *out_arr = na;
            arr_cap = ncap;
        }
        (*out_arr)[(*out_count)++] = buf;
    }
}

static void format_utc_ts(int64_t epoch, char* buf, size_t sz, const char* empty_label) {
    if (epoch <= 0) {
        snprintf(buf, sz, "%s", empty_label ? empty_label : "unknown");
        return;
    }
    time_t tt = (time_t)epoch;
    struct tm tm_utc;
    if (gmtime_r(&tt, &tm_utc) == NULL ||
        strftime(buf, sz, "%Y-%m-%d %H:%M:%S UTC", &tm_utc) == 0) {
        snprintf(buf, sz, "%s", empty_label ? empty_label : "unknown");
    }
}

void pkgd_format_size(uint64_t bytes, char* buf, size_t sz) {
    if (bytes < 1024ULL) {
        snprintf(buf, sz, "%llu B", (unsigned long long)bytes);
    } else if (bytes < 1024ULL * 1024ULL) {
        uint64_t whole = bytes / 1024ULL;
        uint64_t tenths = ((bytes % 1024ULL) * 10ULL) / 1024ULL;
        snprintf(buf, sz, "%llu.%llu KiB", (unsigned long long)whole, (unsigned long long)tenths);
    } else {
        uint64_t mib = 1024ULL * 1024ULL;
        uint64_t whole = bytes / mib;
        uint64_t tenths = ((bytes % mib) * 10ULL) / mib;
        snprintf(buf, sz, "%llu.%llu MiB", (unsigned long long)whole, (unsigned long long)tenths);
    }
}

void pkgd_format_signed_size(int64_t bytes, char* buf, size_t sz) {
    if (bytes == 0) {
        snprintf(buf, sz, "0 B");
        return;
    }
    char mag[32];
    uint64_t abs_b = bytes < 0 ? (uint64_t)(-bytes) : (uint64_t)bytes;
    pkgd_format_size(abs_b, mag, sizeof(mag));
    snprintf(buf, sz, "%c%s", bytes < 0 ? '-' : '+', mag);
}

/* sb_append and pkgd_json_append_escaped defined above */

int pkgd_db_open(sqlite3** out_db, char* err, size_t err_sz) {
    mode_t old_um = umask(0077);
    int dir_rc = pkgd_ensure_dir("/var/lib/pkg");
    umask(old_um);
    if (dir_rc != 0) {
        snprintf(err, err_sz, "cannot create /var/lib/pkg");
        return -1;
    }
    (void)chmod("/var/lib/pkg", 0700);
    sqlite3* db = NULL;
    if (sqlite3_open(PKGD_DB_PATH, &db) != SQLITE_OK) {
        snprintf(err, err_sz, "sqlite3_open(%s): %s", PKGD_DB_PATH, db ? sqlite3_errmsg(db) : "oom");
        if (db) sqlite3_close(db);
        return -1;
    }
    /* Prefer WAL + synchronous=NORMAL; fall back cleanly to EXCLUSIVE + TRUNCATE
     * + synchronous=NORMAL if SQLite was built with SQLITE_OMIT_WAL=1. */
    int wal_ok = 0;
    sqlite3_stmt* wal_st = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA journal_mode=WAL;", -1, &wal_st, NULL) == SQLITE_OK) {
        if (sqlite3_step(wal_st) == SQLITE_ROW) {
            const char* mode = (const char*)sqlite3_column_text(wal_st, 0);
            if (mode && strcasecmp(mode, "wal") == 0) {
                wal_ok = 1;
            }
        }
        sqlite3_finalize(wal_st);
    }
    __atomic_store_n(&g_wal_mode, wal_ok, __ATOMIC_RELEASE);
    const char* pragma_sql = wal_ok
        ? "PRAGMA synchronous=NORMAL;"
          "PRAGMA busy_timeout=5000;"
          "PRAGMA cache_size=-8192;"
          "PRAGMA temp_store=MEMORY;"
        : "PRAGMA locking_mode=EXCLUSIVE;"
          "PRAGMA journal_mode=TRUNCATE;"
          "PRAGMA synchronous=NORMAL;"
          "PRAGMA busy_timeout=5000;"
          "PRAGMA cache_size=-8192;"
          "PRAGMA temp_store=MEMORY;";
    if (exec_sql(db, pragma_sql, err, err_sz) != 0) {
        sqlite3_close(db);
        return -1;
    }

    static const char* kSchema =
        "CREATE TABLE IF NOT EXISTS packages ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  name TEXT UNIQUE NOT NULL,"
        "  version TEXT NOT NULL,"
        "  release INTEGER NOT NULL,"
        "  arch TEXT NOT NULL,"
        "  summary TEXT,"
        "  license TEXT,"
        "  provides_json TEXT,"
        "  requires_json TEXT,"
        "  conflicts_json TEXT,"
        "  install_reason TEXT NOT NULL DEFAULT 'explicit',"
        "  installed_at INTEGER NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS pkg_files ("
        "  pkg_name TEXT NOT NULL,"
        "  path TEXT NOT NULL,"
        "  mode INTEGER NOT NULL,"
        "  size INTEGER NOT NULL,"
        "  sha256 TEXT NOT NULL,"
        "  is_config INTEGER NOT NULL DEFAULT 0,"
        "  PRIMARY KEY(pkg_name, path)"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_pkg_files_path ON pkg_files(path);"
        "CREATE TABLE IF NOT EXISTS transactions ("
        "  tx_id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  op TEXT NOT NULL,"
        "  summary TEXT NOT NULL,"
        "  state TEXT NOT NULL,"
        "  created_at INTEGER NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_transactions_state_id ON transactions(state, tx_id DESC);"
        "CREATE TABLE IF NOT EXISTS tx_ops ("
        "  tx_id INTEGER NOT NULL,"
        "  seq INTEGER NOT NULL,"
        "  action TEXT NOT NULL,"
        "  pkg_name TEXT NOT NULL,"
        "  old_version TEXT,"
        "  new_version TEXT,"
        "  old_meta_json TEXT,"
        "  new_meta_json TEXT,"
        "  PRIMARY KEY(tx_id, seq)"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_tx_ops_pkg ON tx_ops(pkg_name, tx_id);"
        "CREATE TABLE IF NOT EXISTS tx_file_backups ("
        "  tx_id INTEGER NOT NULL,"
        "  path TEXT NOT NULL,"
        "  existed INTEGER NOT NULL,"
        "  backup_path TEXT,"
        "  old_mode INTEGER,"
        "  old_size INTEGER,"
        "  old_sha256 TEXT,"
        "  PRIMARY KEY(tx_id, path)"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_tx_file_backups_path ON tx_file_backups(path, tx_id);"
        "CREATE TABLE IF NOT EXISTS repos ("
        "  name TEXT PRIMARY KEY,"
        "  url TEXT NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS repo_cache ("
        "  repo_name TEXT NOT NULL,"
        "  name TEXT NOT NULL,"
        "  version TEXT NOT NULL,"
        "  release INTEGER NOT NULL,"
        "  arch TEXT NOT NULL,"
        "  summary TEXT,"
        "  filename TEXT NOT NULL,"
        "  pkg_sha256 TEXT NOT NULL,"
        "  comp_size INTEGER NOT NULL,"
        "  raw_size INTEGER NOT NULL,"
        "  repo_url TEXT NOT NULL,"
        "  meta_json TEXT NOT NULL,"
        "  PRIMARY KEY(repo_name, name, version, release)"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_repo_cache_name ON repo_cache(name, release DESC);"
        "CREATE TABLE IF NOT EXISTS repo_sync ("
        "  repo_name TEXT PRIMARY KEY,"
        "  synced_at INTEGER NOT NULL,"
        "  serial INTEGER NOT NULL DEFAULT 0,"
        "  repo_url TEXT,"
        "  expires_at INTEGER NOT NULL DEFAULT 0,"
        "  etag TEXT,"
        "  sig_etag TEXT"
        ");";
    if (exec_sql(db, kSchema, err, err_sz) != 0) {
        sqlite3_close(db);
        return -1;
    }
    /* Upgrade M10c repo_cache schema if missing repo_name column */
    sqlite3_stmt* chk = NULL;
    if (sqlite3_prepare_v2(db, "SELECT repo_name FROM repo_cache LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        static const char* kMigrate =
            "DROP TABLE IF EXISTS repo_cache;"
            "CREATE TABLE repo_cache ("
            "  repo_name TEXT NOT NULL,"
            "  name TEXT NOT NULL,"
            "  version TEXT NOT NULL,"
            "  release INTEGER NOT NULL,"
            "  arch TEXT NOT NULL,"
            "  summary TEXT,"
            "  filename TEXT NOT NULL,"
            "  pkg_sha256 TEXT NOT NULL,"
            "  comp_size INTEGER NOT NULL,"
            "  raw_size INTEGER NOT NULL,"
            "  repo_url TEXT NOT NULL,"
            "  meta_json TEXT NOT NULL,"
            "  PRIMARY KEY(repo_name, name, version, release)"
            ");";
        if (exec_sql(db, kMigrate, err, err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    if (sqlite3_prepare_v2(db, "SELECT install_reason FROM packages LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        if (exec_sql(db,
                     "ALTER TABLE packages ADD COLUMN install_reason TEXT NOT NULL DEFAULT 'explicit';",
                     err,
                     err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    if (sqlite3_prepare_v2(db, "SELECT is_config FROM pkg_files LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        if (exec_sql(db,
                     "ALTER TABLE pkg_files ADD COLUMN is_config INTEGER NOT NULL DEFAULT 0;",
                     err,
                     err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    if (sqlite3_prepare_v2(db, "SELECT serial FROM repo_sync LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        if (exec_sql(db,
                     "ALTER TABLE repo_sync ADD COLUMN serial INTEGER NOT NULL DEFAULT 0;",
                     err,
                     err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    if (sqlite3_prepare_v2(db, "SELECT repo_url FROM repo_sync LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        if (exec_sql(db, "ALTER TABLE repo_sync ADD COLUMN repo_url TEXT;", err, err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    if (sqlite3_prepare_v2(db, "SELECT expires_at FROM repo_sync LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        if (exec_sql(db, "ALTER TABLE repo_sync ADD COLUMN expires_at INTEGER NOT NULL DEFAULT 0;", err, err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    if (sqlite3_prepare_v2(db, "SELECT etag FROM repo_sync LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        if (exec_sql(db, "ALTER TABLE repo_sync ADD COLUMN etag TEXT;", err, err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    if (sqlite3_prepare_v2(db, "SELECT sig_etag FROM repo_sync LIMIT 0", -1, &chk, NULL) != SQLITE_OK) {
        if (exec_sql(db, "ALTER TABLE repo_sync ADD COLUMN sig_etag TEXT;", err, err_sz) != 0) {
            sqlite3_close(db);
            return -1;
        }
    } else {
        sqlite3_finalize(chk);
    }
    *out_db = db;
    return 0;
}

int pkgd_db_open_readonly(sqlite3** out_db, char* err, size_t err_sz) {
    sqlite3* db = NULL;
    if (sqlite3_open_v2(PKGD_DB_PATH, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "sqlite3_open_v2(%s): %s", PKGD_DB_PATH, db ? sqlite3_errmsg(db) : "oom");
        }
        if (db) sqlite3_close(db);
        return -1;
    }
    (void)sqlite3_exec(db,
                       "PRAGMA busy_timeout=5000;"
                       "PRAGMA cache_size=-2048;"
                       "PRAGMA temp_store=MEMORY;",
                       NULL, NULL, NULL);
    *out_db = db;
    return 0;
}

void pkgd_db_close(sqlite3* db) {
    if (db) sqlite3_close(db);
}

static int load_pkg_files_stmt(sqlite3_stmt* st, PkgPackage* pkg) {
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);
    sqlite3_bind_text(st, 1, pkg->name, -1, SQLITE_STATIC);
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* path = (const char*)sqlite3_column_text(st, 0);
        uint32_t mode = (uint32_t)sqlite3_column_int64(st, 1);
        uint64_t size = (uint64_t)sqlite3_column_int64(st, 2);
        const char* sha = (const char*)sqlite3_column_text(st, 3);
        uint8_t is_cfg = (uint8_t)(sqlite3_column_int(st, 4) != 0);
        if (pkg->files_count == cap) {
            size_t ncap = (cap == 0) ? 16 : (cap * 2);
            PkgFileEntry* nf = realloc(pkg->files, ncap * sizeof(PkgFileEntry));
            if (!nf) {
                sqlite3_reset(st);
                return -1;
            }
            pkg->files = nf;
            cap = ncap;
        }
        PkgFileEntry* fe = &pkg->files[pkg->files_count++];
        memset(fe, 0, sizeof(*fe));
        fe->path = strdup(path ? path : "");
        fe->mode = mode;
        fe->size = size;
        fe->is_config = is_cfg;
        if (sha) snprintf(fe->sha256_hex, sizeof(fe->sha256_hex), "%s", sha);
    }
    sqlite3_reset(st);
    return 0;
}

static int load_pkg_files(sqlite3* db, PkgPackage* pkg) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db,
                           "SELECT path, mode, size, sha256, is_config FROM pkg_files WHERE pkg_name = ?1 ORDER BY path",
                           -1,
                           &st,
                           NULL) != SQLITE_OK) {
        return -1;
    }
    int rc = load_pkg_files_stmt(st, pkg);
    sqlite3_finalize(st);
    return rc;
}

int pkgd_db_load_pkg_files(sqlite3* db, PkgPackage* pkg) {
    if (!db || !pkg || !pkg->name) return -1;
    if (pkg->files_count > 0) return 0;
    return load_pkg_files(db, pkg);
}

static void fill_pkg_from_row(sqlite3* db, sqlite3_stmt* st, sqlite3_stmt* files_st, int load_files, PkgPackage* pkg) {
    memset(pkg, 0, sizeof(*pkg));
    const char* name = (const char*)sqlite3_column_text(st, 0);
    const char* ver = (const char*)sqlite3_column_text(st, 1);
    int64_t rel = sqlite3_column_int64(st, 2);
    const char* arch = (const char*)sqlite3_column_text(st, 3);
    const char* sum = (const char*)sqlite3_column_text(st, 4);
    const char* lic = (const char*)sqlite3_column_text(st, 5);
    const char* prov = (const char*)sqlite3_column_text(st, 6);
    const char* req = (const char*)sqlite3_column_text(st, 7);
    const char* conf = (const char*)sqlite3_column_text(st, 8);
    const char* reason = (const char*)sqlite3_column_text(st, 9);
    int64_t installed_at = sqlite3_column_int64(st, 10);
    pkg->name = strdup(name ? name : "");
    pkg->version = strdup(ver ? ver : "");
    pkg->release = rel;
    pkg->arch = strdup(arch ? arch : "aarch64");
    pkg->summary = strdup(sum ? sum : "");
    pkg->license = strdup(lic ? lic : "");
    pkg->install_reason = strdup(reason ? reason : "explicit");
    pkg->installed_at = installed_at;
    parse_json_str_array_simple(prov, &pkg->provides, &pkg->provides_count);
    parse_json_str_array_simple(req, &pkg->requires, &pkg->requires_count);
    parse_json_str_array_simple(conf, &pkg->conflicts, &pkg->conflicts_count);
    if (load_files) {
        if (files_st) (void)load_pkg_files_stmt(files_st, pkg);
        else (void)load_pkg_files(db, pkg);
    }
}

static int load_installed_internal(sqlite3* db, int load_files, PkgPackage** out_pkgs, size_t* out_count) {
    *out_pkgs = NULL;
    *out_count = 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT name, version, release, arch, summary, license, provides_json, requires_json, conflicts_json, install_reason, installed_at "
            "FROM packages ORDER BY name",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_stmt* files_st = NULL;
    if (load_files &&
        sqlite3_prepare_v2(
            db,
            "SELECT path, mode, size, sha256, is_config FROM pkg_files WHERE pkg_name = ?1 ORDER BY path",
            -1,
            &files_st,
            NULL) != SQLITE_OK) {
        sqlite3_finalize(st);
        return -1;
    }
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (*out_count == cap) {
            size_t ncap = (cap == 0) ? 16 : (cap * 2);
            PkgPackage* np = realloc(*out_pkgs, ncap * sizeof(PkgPackage));
            if (!np) {
                if (files_st) sqlite3_finalize(files_st);
                sqlite3_finalize(st);
                for (size_t i = 0; i < *out_count; i++) pkg_package_free(&(*out_pkgs)[i]);
                free(*out_pkgs);
                *out_pkgs = NULL;
                *out_count = 0;
                return -1;
            }
            *out_pkgs = np;
            cap = ncap;
        }
        fill_pkg_from_row(db, st, files_st, load_files, &(*out_pkgs)[(*out_count)++]);
    }
    if (files_st) sqlite3_finalize(files_st);
    sqlite3_finalize(st);
    return 0;
}

int pkgd_db_load_installed(sqlite3* db, PkgPackage** out_pkgs, size_t* out_count) {
    return load_installed_internal(db, 1, out_pkgs, out_count);
}

int pkgd_db_load_installed_meta(sqlite3* db, PkgPackage** out_pkgs, size_t* out_count) {
    return load_installed_internal(db, 0, out_pkgs, out_count);
}

int pkgd_db_get_package(sqlite3* db, const char* name, PkgPackage* out_pkg) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT name, version, release, arch, summary, license, provides_json, requires_json, conflicts_json, install_reason, installed_at "
            "FROM packages WHERE name = ?1",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    int found = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        fill_pkg_from_row(db, st, NULL, 1, out_pkg);
        found = 1;
    }
    sqlite3_finalize(st);
    return found ? 0 : 1; /* 0 = found, 1 = not found, -1 = error */
}

int pkgd_db_find_file_owner(sqlite3* db, const char* path, char* out_owner, size_t out_sz) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT pkg_name FROM pkg_files WHERE path = ?1 LIMIT 1", -1, &st, NULL) !=
        SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, path, -1, SQLITE_STATIC);
    int found = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char* owner = (const char*)sqlite3_column_text(st, 0);
        if (owner) {
            snprintf(out_owner, out_sz, "%s", owner);
            found = 1;
        }
    }
    sqlite3_finalize(st);
    return found ? 0 : 1;
}

int pkgd_db_begin_tx(sqlite3* db, const char* op, const char* summary, const char* state, int64_t* out_tx_id) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "INSERT INTO transactions (op, summary, state, created_at) VALUES (?1, ?2, ?3, ?4)",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, op, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, summary, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, state, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)time(NULL));
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return -1;
    *out_tx_id = sqlite3_last_insert_rowid(db);
    return 0;
}

int pkgd_db_set_tx_state(sqlite3* db, int64_t tx_id, const char* state) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE transactions SET state = ?1 WHERE tx_id = ?2", -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, state, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, tx_id);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

int pkgd_db_record_tx_op(sqlite3* db,
                         int64_t tx_id,
                         int seq,
                         const char* action,
                         const char* pkg_name,
                         const char* old_ver,
                         const char* new_ver,
                         const char* old_meta_json,
                         const char* new_meta_json) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "INSERT INTO tx_ops (tx_id, seq, action, pkg_name, old_version, new_version, old_meta_json, new_meta_json) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, tx_id);
    sqlite3_bind_int(st, 2, seq);
    sqlite3_bind_text(st, 3, action, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, pkg_name, -1, SQLITE_STATIC);
    if (old_ver) sqlite3_bind_text(st, 5, old_ver, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 5);
    if (new_ver) sqlite3_bind_text(st, 6, new_ver, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 6);
    if (old_meta_json) sqlite3_bind_text(st, 7, old_meta_json, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 7);
    if (new_meta_json) sqlite3_bind_text(st, 8, new_meta_json, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 8);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

int pkgd_db_record_backup(sqlite3* db,
                          int64_t tx_id,
                          const char* path,
                          int existed,
                          const char* backup_path,
                          uint32_t old_mode,
                          uint64_t old_size,
                          const char* old_sha256) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "INSERT OR IGNORE INTO tx_file_backups "
            "(tx_id, path, existed, backup_path, old_mode, old_size, old_sha256) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, tx_id);
    sqlite3_bind_text(st, 2, path, -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 3, existed);
    if (backup_path) sqlite3_bind_text(st, 4, backup_path, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 4);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)old_mode);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)old_size);
    if (old_sha256) sqlite3_bind_text(st, 7, old_sha256, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 7);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return rc == SQLITE_DONE ? 0 : -1;
}

int pkgd_db_begin_tx_batch(sqlite3* db,
                           const char* op,
                           const char* summary,
                           const char* state,
                           const PkgdTxStep* steps,
                           size_t step_count,
                           char* const* old_jsons,
                           char* const* new_jsons,
                           int64_t* out_tx_id) {
    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) return -1;
    int64_t tx_id = 0;
    if (pkgd_db_begin_tx(db, op, summary, state, &tx_id) != 0) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    if (step_count > 0) {
        sqlite3_stmt* st = NULL;
        if (sqlite3_prepare_v2(
                db,
                "INSERT INTO tx_ops (tx_id, seq, action, pkg_name, old_version, new_version, old_meta_json, new_meta_json) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)",
                -1,
                &st,
                NULL) != SQLITE_OK) {
            (void)exec_sql(db, "ROLLBACK", NULL, 0);
            return -1;
        }
        for (size_t i = 0; i < step_count; i++) {
            const char* act = steps[i].action == PKGD_STEP_INSTALL
                                  ? "INSTALL"
                                  : (steps[i].action == PKGD_STEP_UPGRADE ? "UPGRADE" : "ERASE");
            const char* ov = steps[i].old_pkg ? steps[i].old_pkg->version : NULL;
            const char* nv = steps[i].new_pkg ? steps[i].new_pkg->version : NULL;
            const char* oj = old_jsons ? old_jsons[i] : NULL;
            const char* nj = new_jsons ? new_jsons[i] : NULL;
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            sqlite3_bind_int64(st, 1, tx_id);
            sqlite3_bind_int(st, 2, (int)i);
            sqlite3_bind_text(st, 3, act, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 4, steps[i].pkg_name, -1, SQLITE_STATIC);
            if (ov) sqlite3_bind_text(st, 5, ov, -1, SQLITE_STATIC);
            else sqlite3_bind_null(st, 5);
            if (nv) sqlite3_bind_text(st, 6, nv, -1, SQLITE_STATIC);
            else sqlite3_bind_null(st, 6);
            if (oj) sqlite3_bind_text(st, 7, oj, -1, SQLITE_STATIC);
            else sqlite3_bind_null(st, 7);
            if (nj) sqlite3_bind_text(st, 8, nj, -1, SQLITE_STATIC);
            else sqlite3_bind_null(st, 8);
            if (sqlite3_step(st) != SQLITE_DONE) {
                sqlite3_finalize(st);
                (void)exec_sql(db, "ROLLBACK", NULL, 0);
                return -1;
            }
        }
        sqlite3_finalize(st);
    }
    if (exec_sql(db, "COMMIT", NULL, 0) != 0) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    *out_tx_id = tx_id;
    return 0;
}

typedef struct {
    sqlite3_stmt* del_files;
    sqlite3_stmt* sel_reason;
    sqlite3_stmt* up_pkg;
    sqlite3_stmt* ins_file;
    sqlite3_stmt* del_pkg;
} ApplyStmts;

static int apply_stmts_init(sqlite3* db, ApplyStmts* s) {
    memset(s, 0, sizeof(*s));
    if (sqlite3_prepare_v2(db, "DELETE FROM pkg_files WHERE pkg_name = ?1", -1, &s->del_files, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT install_reason FROM packages WHERE name = ?1", -1, &s->sel_reason, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
                           "INSERT OR REPLACE INTO packages "
                           "(name, version, release, arch, summary, license, provides_json, requires_json, conflicts_json, install_reason, installed_at) "
                           "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)",
                           -1, &s->up_pkg, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db,
                           "INSERT INTO pkg_files (pkg_name, path, mode, size, sha256, is_config) VALUES (?1, ?2, ?3, ?4, ?5, ?6)",
                           -1, &s->ins_file, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "DELETE FROM packages WHERE name = ?1", -1, &s->del_pkg, NULL) != SQLITE_OK) {
        if (s->del_files) sqlite3_finalize(s->del_files);
        if (s->sel_reason) sqlite3_finalize(s->sel_reason);
        if (s->up_pkg) sqlite3_finalize(s->up_pkg);
        if (s->ins_file) sqlite3_finalize(s->ins_file);
        if (s->del_pkg) sqlite3_finalize(s->del_pkg);
        memset(s, 0, sizeof(*s));
        return -1;
    }
    return 0;
}

static void apply_stmts_free(ApplyStmts* s) {
    if (s->del_files) sqlite3_finalize(s->del_files);
    if (s->sel_reason) sqlite3_finalize(s->sel_reason);
    if (s->up_pkg) sqlite3_finalize(s->up_pkg);
    if (s->ins_file) sqlite3_finalize(s->ins_file);
    if (s->del_pkg) sqlite3_finalize(s->del_pkg);
    memset(s, 0, sizeof(*s));
}

static int upsert_package_stmts(ApplyStmts* s, const PkgPackage* pkg, int64_t now_ts) {
    sqlite3_reset(s->del_files);
    sqlite3_clear_bindings(s->del_files);
    sqlite3_bind_text(s->del_files, 1, pkg->name, -1, SQLITE_STATIC);
    if (sqlite3_step(s->del_files) != SQLITE_DONE) return -1;

    char* prov_j = str_array_to_json(pkg->provides, pkg->provides_count);
    char* req_j = str_array_to_json(pkg->requires, pkg->requires_count);
    char* conf_j = str_array_to_json(pkg->conflicts, pkg->conflicts_count);

    char* existing_reason = NULL;
    if (!pkg->install_reason) {
        sqlite3_reset(s->sel_reason);
        sqlite3_clear_bindings(s->sel_reason);
        sqlite3_bind_text(s->sel_reason, 1, pkg->name, -1, SQLITE_STATIC);
        if (sqlite3_step(s->sel_reason) == SQLITE_ROW) {
            const char* r = (const char*)sqlite3_column_text(s->sel_reason, 0);
            if (r) existing_reason = strdup(r);
        }
        sqlite3_reset(s->sel_reason);
    }
    const char* reason = pkg->install_reason ? pkg->install_reason : (existing_reason ? existing_reason : "explicit");

    sqlite3_reset(s->up_pkg);
    sqlite3_clear_bindings(s->up_pkg);
    sqlite3_bind_text(s->up_pkg, 1, pkg->name, -1, SQLITE_STATIC);
    sqlite3_bind_text(s->up_pkg, 2, pkg->version, -1, SQLITE_STATIC);
    sqlite3_bind_int64(s->up_pkg, 3, pkg->release);
    sqlite3_bind_text(s->up_pkg, 4, pkg->arch ? pkg->arch : "aarch64", -1, SQLITE_STATIC);
    sqlite3_bind_text(s->up_pkg, 5, pkg->summary ? pkg->summary : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(s->up_pkg, 6, pkg->license ? pkg->license : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(s->up_pkg, 7, prov_j ? prov_j : "[]", -1, SQLITE_STATIC);
    sqlite3_bind_text(s->up_pkg, 8, req_j ? req_j : "[]", -1, SQLITE_STATIC);
    sqlite3_bind_text(s->up_pkg, 9, conf_j ? conf_j : "[]", -1, SQLITE_STATIC);
    sqlite3_bind_text(s->up_pkg, 10, reason, -1, SQLITE_STATIC);
    sqlite3_bind_int64(s->up_pkg, 11, (sqlite3_int64)now_ts);
    int rc = sqlite3_step(s->up_pkg);
    free(existing_reason);
    free(prov_j);
    free(req_j);
    free(conf_j);
    if (rc != SQLITE_DONE) return -1;

    for (size_t i = 0; i < pkg->files_count; i++) {
        sqlite3_reset(s->ins_file);
        sqlite3_clear_bindings(s->ins_file);
        sqlite3_bind_text(s->ins_file, 1, pkg->name, -1, SQLITE_STATIC);
        sqlite3_bind_text(s->ins_file, 2, pkg->files[i].path, -1, SQLITE_STATIC);
        sqlite3_bind_int64(s->ins_file, 3, (sqlite3_int64)pkg->files[i].mode);
        sqlite3_bind_int64(s->ins_file, 4, (sqlite3_int64)pkg->files[i].size);
        sqlite3_bind_text(s->ins_file, 5, pkg->files[i].sha256_hex, -1, SQLITE_STATIC);
        sqlite3_bind_int(s->ins_file, 6, pkg->files[i].is_config ? 1 : 0);
        if (sqlite3_step(s->ins_file) != SQLITE_DONE) return -1;
    }
    return 0;
}

static int delete_package_stmts(ApplyStmts* s, const char* name) {
    sqlite3_reset(s->del_files);
    sqlite3_clear_bindings(s->del_files);
    sqlite3_bind_text(s->del_files, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(s->del_files) != SQLITE_DONE) return -1;

    sqlite3_reset(s->del_pkg);
    sqlite3_clear_bindings(s->del_pkg);
    sqlite3_bind_text(s->del_pkg, 1, name, -1, SQLITE_STATIC);
    return sqlite3_step(s->del_pkg) == SQLITE_DONE ? 0 : -1;
}

static int apply_steps_in_tx(sqlite3* db, const PkgdTxStep* steps, size_t step_count) {
    ApplyStmts s;
    if (apply_stmts_init(db, &s) != 0) return -1;
    int64_t now_ts = (int64_t)time(NULL);
    int rc = 0;
    for (size_t i = 0; i < step_count; i++) {
        if (steps[i].action == PKGD_STEP_ERASE) {
            rc = delete_package_stmts(&s, steps[i].pkg_name);
        } else if (steps[i].new_pkg) {
            rc = upsert_package_stmts(&s, steps[i].new_pkg, now_ts);
        }
        if (rc != 0) break;
    }
    apply_stmts_free(&s);
    return rc;
}

int pkgd_db_apply_pkg_changes(sqlite3* db, const PkgdTxStep* steps, size_t step_count) {
    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) return -1;
    if (apply_steps_in_tx(db, steps, step_count) != 0) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    if (exec_sql(db, "COMMIT", NULL, 0) != 0) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    bump_installed_gen();
    return 0;
}

int pkgd_db_apply_pkg_changes_and_commit_tx(sqlite3* db,
                                            int64_t tx_id,
                                            const PkgdTxStep* steps,
                                            size_t step_count) {
    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) return -1;
    if (apply_steps_in_tx(db, steps, step_count) != 0 ||
        pkgd_db_set_tx_state(db, tx_id, "COMMITTED") != 0) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    if (exec_sql(db, "COMMIT", NULL, 0) != 0) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    bump_installed_gen();
    return 0;
}

int pkgd_db_apply_undo_changes(sqlite3* db,
                               int64_t target_tx_id,
                               int64_t new_tx_id,
                               const PkgdTxStep* steps,
                               size_t step_count) {
    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) return -1;
    if (apply_steps_in_tx(db, steps, step_count) != 0 ||
        pkgd_db_set_tx_state(db, target_tx_id, "UNDONE") != 0 ||
        pkgd_db_set_tx_state(db, new_tx_id, "COMMITTED") != 0) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    if (exec_sql(db, "COMMIT", NULL, 0) != 0) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    bump_installed_gen();
    return 0;
}

int pkgd_db_format_list(sqlite3* db, int as_json, char** out_text) {
    char* buf = NULL;
    size_t len = 0, cap = 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT name, version, release, arch, summary, install_reason, installed_at FROM packages ORDER BY name",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    int count = 0;
    if (as_json) sb_append(&buf, &len, &cap, "[");
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* name = (const char*)sqlite3_column_text(st, 0);
        const char* ver = (const char*)sqlite3_column_text(st, 1);
        int64_t rel = sqlite3_column_int64(st, 2);
        const char* arch = (const char*)sqlite3_column_text(st, 3);
        const char* sum = (const char*)sqlite3_column_text(st, 4);
        const char* rsn = (const char*)sqlite3_column_text(st, 5);
        int64_t inst_at = sqlite3_column_int64(st, 6);
        if (as_json) {
            if (count > 0) sb_append(&buf, &len, &cap, ",");
            sb_append(&buf, &len, &cap, "{\"name\":");
            pkgd_json_append_escaped(&buf, &len, &cap, name);
            sb_append(&buf, &len, &cap, ",\"version\":");
            pkgd_json_append_escaped(&buf, &len, &cap, ver);
            char num[128];
            snprintf(num, sizeof(num), ",\"release\":%lld,\"arch\":", (long long)rel);
            sb_append(&buf, &len, &cap, num);
            pkgd_json_append_escaped(&buf, &len, &cap, arch);
            sb_append(&buf, &len, &cap, ",\"reason\":");
            pkgd_json_append_escaped(&buf, &len, &cap, rsn ? rsn : "explicit");
            snprintf(num, sizeof(num), ",\"installed_at\":%lld,\"summary\":", (long long)inst_at);
            sb_append(&buf, &len, &cap, num);
            pkgd_json_append_escaped(&buf, &len, &cap, sum ? sum : "");
            sb_append(&buf, &len, &cap, "}");
        } else {
            char tag[16] = "";
            if (rsn && strcmp(rsn, "base") == 0) snprintf(tag, sizeof(tag), " [base]");
            else if (rsn && strcmp(rsn, "dep") == 0) snprintf(tag, sizeof(tag), " [dep]");
            char line[512];
            snprintf(line,
                     sizeof(line),
                     "%-20s %s-%lld (%s)%s  %s\n",
                     name ? name : "",
                     ver ? ver : "",
                     (long long)rel,
                     arch ? arch : "",
                     tag,
                     sum ? sum : "");
            sb_append(&buf, &len, &cap, line);
        }
        count++;
    }
    sqlite3_finalize(st);
    if (as_json) {
        sb_append(&buf, &len, &cap, "]\n");
    } else if (count == 0) {
        sb_append(&buf, &len, &cap, "(no packages installed)\n");
    }
    *out_text = buf ? buf : strdup("");
    return 0;
}

int pkgd_db_format_info(sqlite3* db, const char* name, int as_json, char** out_text) {
    PkgPackage pkg;
    int rc = pkgd_db_get_package(db, name, &pkg);
    const char* status_tag = "installed";
    if (rc != 0) {
        sqlite3_stmt* st = NULL;
        if (sqlite3_prepare_v2(
                db,
                "SELECT meta_json FROM repo_cache WHERE name = ?1 ORDER BY release DESC LIMIT 1",
                -1,
                &st,
                NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                const char* mj = (const char*)sqlite3_column_text(st, 0);
                char err[128];
                if (mj && spkg_parse_manifest_json(mj, strlen(mj), &pkg, err, sizeof(err)) == 0) {
                    rc = 0;
                    status_tag = "available";
                }
            }
            sqlite3_finalize(st);
        }
    }
    if (rc != 0) {
        char msg[256];
        if (as_json) {
            snprintf(msg, sizeof(msg), "{\"error\":\"Package not installed or cached\"}\n");
        } else {
            snprintf(msg, sizeof(msg), "Package '%s' is not installed or cached.\n", name);
        }
        *out_text = strdup(msg);
        return rc < 0 ? -1 : 1;
    }
    uint64_t total_bytes = 0;
    for (size_t i = 0; i < pkg.files_count; i++) total_bytes += pkg.files[i].size;

    char* buf = NULL;
    size_t len = 0, cap = 0;
    char line[512];
    if (as_json) {
        sb_append(&buf, &len, &cap, "{\"name\":");
        pkgd_json_append_escaped(&buf, &len, &cap, pkg.name);
        sb_append(&buf, &len, &cap, ",\"status\":");
        pkgd_json_append_escaped(&buf, &len, &cap, status_tag);
        sb_append(&buf, &len, &cap, ",\"reason\":");
        pkgd_json_append_escaped(&buf, &len, &cap, pkg.install_reason ? pkg.install_reason : "available");
        sb_append(&buf, &len, &cap, ",\"version\":");
        pkgd_json_append_escaped(&buf, &len, &cap, pkg.version);
        snprintf(line, sizeof(line), ",\"release\":%lld,\"arch\":", (long long)pkg.release);
        sb_append(&buf, &len, &cap, line);
        pkgd_json_append_escaped(&buf, &len, &cap, pkg.arch ? pkg.arch : "");
        sb_append(&buf, &len, &cap, ",\"license\":");
        pkgd_json_append_escaped(&buf, &len, &cap, pkg.license ? pkg.license : "");
        sb_append(&buf, &len, &cap, ",\"summary\":");
        pkgd_json_append_escaped(&buf, &len, &cap, pkg.summary ? pkg.summary : "");
        snprintf(line, sizeof(line), ",\"installed_at\":%lld,\"size_bytes\":%llu,\"file_count\":%zu",
                 (long long)pkg.installed_at, (unsigned long long)total_bytes, pkg.files_count);
        sb_append(&buf, &len, &cap, line);
        sb_append(&buf, &len, &cap, ",\"requires\":[");
        for (size_t i = 0; i < pkg.requires_count; i++) {
            if (i > 0) sb_append(&buf, &len, &cap, ",");
            pkgd_json_append_escaped(&buf, &len, &cap, pkg.requires[i]);
        }
        sb_append(&buf, &len, &cap, "],\"files\":[");
        for (size_t i = 0; i < pkg.files_count; i++) {
            if (i > 0) sb_append(&buf, &len, &cap, ",");
            pkgd_json_append_escaped(&buf, &len, &cap, pkg.files[i].path);
        }
        sb_append(&buf, &len, &cap, "]}\n");
    } else {
        char sz_buf[32];
        pkgd_format_size(total_bytes, sz_buf, sizeof(sz_buf));
        snprintf(line, sizeof(line), "Name        : %s\nStatus      : %s\nReason      : %s\nVersion     : %s\nRelease     : %lld\nArch        : %s\nLicense     : %s\nSize        : %s (%zu file(s))\nSummary     : %s\n",
                 pkg.name,
                 status_tag,
                 pkg.install_reason ? pkg.install_reason : "available",
                 pkg.version,
                 (long long)pkg.release,
                 pkg.arch ? pkg.arch : "",
                 pkg.license ? pkg.license : "",
                 sz_buf,
                 pkg.files_count,
                 pkg.summary ? pkg.summary : "");
        sb_append(&buf, &len, &cap, line);
        if (strcmp(status_tag, "installed") == 0) {
            char ts_buf[48];
            format_utc_ts(pkg.installed_at, ts_buf, sizeof(ts_buf), "unknown");
            snprintf(line, sizeof(line), "Installed   : %s\n", ts_buf);
            sb_append(&buf, &len, &cap, line);
        }
        sb_append(&buf, &len, &cap, "Provides    :");
        for (size_t i = 0; i < pkg.provides_count; i++) {
            sb_append(&buf, &len, &cap, " ");
            sb_append(&buf, &len, &cap, pkg.provides[i]);
        }
        sb_append(&buf, &len, &cap, "\nRequires    :");
        for (size_t i = 0; i < pkg.requires_count; i++) {
            sb_append(&buf, &len, &cap, " ");
            sb_append(&buf, &len, &cap, pkg.requires[i]);
        }
        sb_append(&buf, &len, &cap, "\nFiles       :\n");
        for (size_t i = 0; i < pkg.files_count; i++) {
            snprintf(line, sizeof(line), "  %s (%llu bytes)\n", pkg.files[i].path, (unsigned long long)pkg.files[i].size);
            sb_append(&buf, &len, &cap, line);
        }
    }
    pkg_package_free(&pkg);
    *out_text = buf ? buf : strdup("");
    return 0;
}

int pkgd_db_format_search(sqlite3* db, const char* query, int as_json, char** out_text) {
    char* buf = NULL;
    size_t len = 0, cap = 0;
    sqlite3_stmt* st = NULL;
    char pattern[256];
    snprintf(pattern, sizeof(pattern), "%%%s%%", query ? query : "");
    int count = 0;

    if (sqlite3_prepare_v2(
            db,
            "SELECT name, version, release, summary FROM packages "
            "WHERE name LIKE ?1 OR summary LIKE ?1 ORDER BY name",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    if (as_json) sb_append(&buf, &len, &cap, "[");
    sqlite3_bind_text(st, 1, pattern, -1, SQLITE_STATIC);
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* pn = (const char*)sqlite3_column_text(st, 0);
        const char* pv = (const char*)sqlite3_column_text(st, 1);
        int64_t pr = sqlite3_column_int64(st, 2);
        const char* ps = sqlite3_column_text(st, 3) ? (const char*)sqlite3_column_text(st, 3) : "";
        if (as_json) {
            if (count > 0) sb_append(&buf, &len, &cap, ",");
            sb_append(&buf, &len, &cap, "{\"source\":\"installed\",\"name\":");
            pkgd_json_append_escaped(&buf, &len, &cap, pn);
            sb_append(&buf, &len, &cap, ",\"version\":");
            pkgd_json_append_escaped(&buf, &len, &cap, pv);
            char num[64];
            snprintf(num, sizeof(num), ",\"release\":%lld,\"summary\":", (long long)pr);
            sb_append(&buf, &len, &cap, num);
            pkgd_json_append_escaped(&buf, &len, &cap, ps);
            sb_append(&buf, &len, &cap, "}");
        } else {
            char line[512];
            snprintf(line,
                     sizeof(line),
                     "[installed] %s-%s-%lld : %s\n",
                     pn, pv, (long long)pr, ps);
            sb_append(&buf, &len, &cap, line);
        }
        count++;
    }
    sqlite3_finalize(st);

    if (sqlite3_prepare_v2(
            db,
            "SELECT repo_name, name, version, release, summary FROM repo_cache "
            "WHERE name LIKE ?1 OR summary LIKE ?1 ORDER BY name, release DESC",
            -1,
            &st,
            NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, pattern, -1, SQLITE_STATIC);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char* rn = (const char*)sqlite3_column_text(st, 0);
            const char* pn = (const char*)sqlite3_column_text(st, 1);
            const char* pv = (const char*)sqlite3_column_text(st, 2);
            int64_t pr = sqlite3_column_int64(st, 3);
            const char* ps = sqlite3_column_text(st, 4) ? (const char*)sqlite3_column_text(st, 4) : "";
            if (as_json) {
                if (count > 0) sb_append(&buf, &len, &cap, ",");
                sb_append(&buf, &len, &cap, "{\"source\":");
                pkgd_json_append_escaped(&buf, &len, &cap, rn);
                sb_append(&buf, &len, &cap, ",\"name\":");
                pkgd_json_append_escaped(&buf, &len, &cap, pn);
                sb_append(&buf, &len, &cap, ",\"version\":");
                pkgd_json_append_escaped(&buf, &len, &cap, pv);
                char num[64];
                snprintf(num, sizeof(num), ",\"release\":%lld,\"summary\":", (long long)pr);
                sb_append(&buf, &len, &cap, num);
                pkgd_json_append_escaped(&buf, &len, &cap, ps);
                sb_append(&buf, &len, &cap, "}");
            } else {
                char line[512];
                snprintf(line,
                         sizeof(line),
                         "[%s] %s-%s-%lld : %s\n",
                         rn, pn, pv, (long long)pr, ps);
                sb_append(&buf, &len, &cap, line);
            }
            count++;
        }
        sqlite3_finalize(st);
    }

    if (as_json) sb_append(&buf, &len, &cap, "]\n");
    else if (count == 0) sb_append(&buf, &len, &cap, "No matching packages found.\n");
    *out_text = buf ? buf : strdup("");
    return 0;
}

int pkgd_db_format_provides(sqlite3* db, const char* target, char** out_text) {
    char* buf = NULL;
    size_t len = 0, cap = 0;
    sqlite3_stmt* st = NULL;
    const char* t = target ? target : "";
    int exact_path = (t[0] == '/');
    const char* sql = exact_path
        ? "SELECT p.name, p.version, p.release, f.path "
          "FROM pkg_files f JOIN packages p ON p.name = f.pkg_name "
          "WHERE f.path = ?1 ORDER BY p.name"
        : "SELECT p.name, p.version, p.release, f.path "
          "FROM pkg_files f JOIN packages p ON p.name = f.pkg_name "
          "WHERE f.path = ?1 OR f.path LIKE ?2 ORDER BY p.name";
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, t, -1, SQLITE_STATIC);
    char pattern[256];
    if (!exact_path) {
        snprintf(pattern, sizeof(pattern), "%%%s", t);
        sqlite3_bind_text(st, 2, pattern, -1, SQLITE_STATIC);
    }
    int count = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        char line[512];
        snprintf(line,
                 sizeof(line),
                 "%s-%s-%lld provides %s\n",
                 (const char*)sqlite3_column_text(st, 0),
                 (const char*)sqlite3_column_text(st, 1),
                 (long long)sqlite3_column_int64(st, 2),
                 (const char*)sqlite3_column_text(st, 3));
        sb_append(&buf, &len, &cap, line);
        count++;
    }
    sqlite3_finalize(st);
    if (count == 0) sb_append(&buf, &len, &cap, "No matching files or capabilities found.\n");
    *out_text = buf ? buf : strdup("");
    return 0;
}

int pkgd_db_format_history(sqlite3* db, int as_json, char** out_text) {
    char* buf = NULL;
    size_t len = 0, cap = 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT tx_id, op, state, created_at, summary FROM transactions ORDER BY tx_id DESC LIMIT 32",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    if (as_json) {
        sb_append(&buf, &len, &cap, "[");
    } else {
        sb_append(&buf, &len, &cap, "ID   | Timestamp (UTC)         | Op       | State      | Summary\n");
        sb_append(&buf, &len, &cap, "-----+-------------------------+----------+------------+--------\n");
    }
    int count = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        int64_t tid = sqlite3_column_int64(st, 0);
        const char* op = (const char*)sqlite3_column_text(st, 1);
        const char* state = (const char*)sqlite3_column_text(st, 2);
        int64_t created_at = sqlite3_column_int64(st, 3);
        const char* summary = (const char*)sqlite3_column_text(st, 4);
        if (as_json) {
            if (count > 0) sb_append(&buf, &len, &cap, ",");
            char head[128];
            snprintf(head, sizeof(head), "{\"tx_id\":%lld,\"timestamp\":%lld,\"op\":",
                     (long long)tid, (long long)created_at);
            sb_append(&buf, &len, &cap, head);
            pkgd_json_append_escaped(&buf, &len, &cap, op);
            sb_append(&buf, &len, &cap, ",\"state\":");
            pkgd_json_append_escaped(&buf, &len, &cap, state);
            sb_append(&buf, &len, &cap, ",\"summary\":");
            pkgd_json_append_escaped(&buf, &len, &cap, summary);
            sb_append(&buf, &len, &cap, "}");
        } else {
            char ts_buf[48];
            format_utc_ts(created_at, ts_buf, sizeof(ts_buf), "unknown");
            char line[512];
            snprintf(line,
                     sizeof(line),
                     "%-4lld | %-23s | %-8s | %-10s | %s\n",
                     (long long)tid,
                     ts_buf,
                     op ? op : "",
                     state ? state : "",
                     summary ? summary : "");
            sb_append(&buf, &len, &cap, line);
        }
        count++;
    }
    sqlite3_finalize(st);
    if (as_json) sb_append(&buf, &len, &cap, "]\n");
    else if (count == 0) sb_append(&buf, &len, &cap, "(no transactions recorded)\n");
    *out_text = buf ? buf : strdup("");
    return 0;
}

int pkgd_db_repo_add(sqlite3* db, const char* name, const char* url) {
    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) return -1;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO repos (name, url) VALUES (?1, ?2)", -1, &st, NULL) !=
        SQLITE_OK) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, url, -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    /* Clear cached HTTP validators if the repo URL changed */
    if (sqlite3_prepare_v2(
            db,
            "UPDATE repo_sync SET etag = NULL, sig_etag = NULL, expires_at = 0 "
            "WHERE repo_name = ?1 AND (repo_url IS NULL OR repo_url != ?2)",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, url, -1, SQLITE_STATIC);
        (void)sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (exec_sql(db, "COMMIT", NULL, 0) != 0) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    return 0;
}

int pkgd_db_repo_remove(sqlite3* db, const char* name, int* out_deleted) {
    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) return -1;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM repos WHERE name = ?1", -1, &st, NULL) != SQLITE_OK) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    int deleted = sqlite3_changes(db);
    if (out_deleted) *out_deleted = deleted;

    if (sqlite3_prepare_v2(db, "DELETE FROM repo_cache WHERE repo_name = ?1", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(db, "DELETE FROM repo_sync WHERE repo_name = ?1", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (exec_sql(db, "COMMIT", NULL, 0) != 0) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    if (deleted > 0) {
        bump_repo_gen(db);
        pkgd_solve_invalidate_cache();
    }
    return 0;
}

int pkgd_db_load_repos(sqlite3* db, PkgRepoEntry** out_repos, size_t* out_count) {
    *out_repos = NULL;
    *out_count = 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT r.name, r.url, IFNULL(s.synced_at, 0) "
            "FROM repos r LEFT JOIN repo_sync s ON s.repo_name = r.name "
            "ORDER BY r.name",
            -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        if (*out_count == cap) {
            size_t ncap = (cap == 0) ? 8 : (cap * 2);
            PkgRepoEntry* nr = realloc(*out_repos, ncap * sizeof(PkgRepoEntry));
            if (!nr) {
                sqlite3_finalize(st);
                pkgd_repos_free(*out_repos, *out_count);
                *out_repos = NULL;
                *out_count = 0;
                return -1;
            }
            *out_repos = nr;
            cap = ncap;
        }
        (*out_repos)[*out_count].name = strdup((const char*)sqlite3_column_text(st, 0));
        (*out_repos)[*out_count].url = strdup((const char*)sqlite3_column_text(st, 1));
        (*out_repos)[*out_count].synced_at = sqlite3_column_int64(st, 2);
        (*out_count)++;
    }
    sqlite3_finalize(st);
    return 0;
}

int pkgd_db_fill_repos_synced_at(sqlite3* db, PkgRepoEntry* repos, size_t count) {
    if (!db || !repos || count == 0) return 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT repo_name, synced_at FROM repo_sync", -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* rname = (const char*)sqlite3_column_text(st, 0);
        int64_t ts = sqlite3_column_int64(st, 1);
        if (!rname) continue;
        for (size_t i = 0; i < count; i++) {
            if (repos[i].name && strcmp(repos[i].name, rname) == 0) {
                repos[i].synced_at = ts;
            }
        }
    }
    sqlite3_finalize(st);
    return 0;
}

void pkgd_repos_free(PkgRepoEntry* repos, size_t count) {
    if (!repos) return;
    for (size_t i = 0; i < count; i++) {
        free(repos[i].name);
        free(repos[i].url);
    }
    free(repos);
}

int pkgd_db_replace_repo_cache_ex(sqlite3* db,
                                  const char* repo_name,
                                  const char* repo_url,
                                  const PkgCachedEntry* entries,
                                  size_t count,
                                  int64_t serial,
                                  int64_t expires_at,
                                  const char* etag,
                                  const char* sig_etag) {
    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) return -1;
    sqlite3_stmt* del = NULL;
    if (sqlite3_prepare_v2(db, "DELETE FROM repo_cache WHERE repo_name = ?1", -1, &del, NULL) != SQLITE_OK) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    sqlite3_bind_text(del, 1, repo_name, -1, SQLITE_STATIC);
    int rc = sqlite3_step(del);
    sqlite3_finalize(del);
    if (rc != SQLITE_DONE) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }

    if (count > 0) {
        sqlite3_stmt* ins = NULL;
        if (sqlite3_prepare_v2(
                db,
                "INSERT OR REPLACE INTO repo_cache "
                "(repo_name, name, version, release, arch, summary, filename, pkg_sha256, comp_size, raw_size, repo_url, meta_json) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)",
                -1,
                &ins,
                NULL) != SQLITE_OK) {
            exec_sql(db, "ROLLBACK", NULL, 0);
            return -1;
        }
        for (size_t i = 0; i < count; i++) {
            sqlite3_reset(ins);
            sqlite3_clear_bindings(ins);
            sqlite3_bind_text(ins, 1, repo_name, -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 2, entries[i].pkg.name, -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 3, entries[i].pkg.version, -1, SQLITE_STATIC);
            sqlite3_bind_int64(ins, 4, entries[i].pkg.release);
            sqlite3_bind_text(ins, 5, entries[i].pkg.arch ? entries[i].pkg.arch : "aarch64", -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 6, entries[i].pkg.summary ? entries[i].pkg.summary : "", -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 7, entries[i].filename, -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 8, entries[i].pkg_sha256, -1, SQLITE_STATIC);
            sqlite3_bind_int64(ins, 9, (sqlite3_int64)entries[i].comp_size);
            sqlite3_bind_int64(ins, 10, (sqlite3_int64)entries[i].raw_size);
            sqlite3_bind_text(ins, 11, repo_url, -1, SQLITE_STATIC);
            sqlite3_bind_text(ins, 12, entries[i].pkg.raw_manifest_json ? entries[i].pkg.raw_manifest_json : "{}", -1, SQLITE_STATIC);
            rc = sqlite3_step(ins);
            if (rc != SQLITE_DONE) {
                sqlite3_finalize(ins);
                exec_sql(db, "ROLLBACK", NULL, 0);
                return -1;
            }
        }
        sqlite3_finalize(ins);
    }

    int64_t store_serial = serial;
    if (store_serial <= 0) {
        (void)pkgd_db_get_repo_serial(db, repo_name, &store_serial);
    }
    sqlite3_stmt* sync_st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "INSERT OR REPLACE INTO repo_sync "
            "(repo_name, synced_at, serial, repo_url, expires_at, etag, sig_etag) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
            -1,
            &sync_st,
            NULL) != SQLITE_OK) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    sqlite3_bind_text(sync_st, 1, repo_name, -1, SQLITE_STATIC);
    sqlite3_bind_int64(sync_st, 2, (sqlite3_int64)time(NULL));
    sqlite3_bind_int64(sync_st, 3, store_serial);
    if (repo_url && repo_url[0] != '\0') sqlite3_bind_text(sync_st, 4, repo_url, -1, SQLITE_STATIC);
    else sqlite3_bind_null(sync_st, 4);
    sqlite3_bind_int64(sync_st, 5, expires_at);
    if (etag && etag[0] != '\0') sqlite3_bind_text(sync_st, 6, etag, -1, SQLITE_STATIC);
    else sqlite3_bind_null(sync_st, 6);
    if (sig_etag && sig_etag[0] != '\0') sqlite3_bind_text(sync_st, 7, sig_etag, -1, SQLITE_STATIC);
    else sqlite3_bind_null(sync_st, 7);
    int sync_rc = sqlite3_step(sync_st);
    sqlite3_finalize(sync_st);
    if (sync_rc != SQLITE_DONE) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    if (exec_sql(db, "COMMIT", NULL, 0) != 0) {
        exec_sql(db, "ROLLBACK", NULL, 0);
        return -1;
    }
    bump_repo_gen(db);
    pkgd_solve_invalidate_cache();
    return 0;
}

int pkgd_db_replace_repo_cache(sqlite3* db,
                               const char* repo_name,
                               const char* repo_url,
                               const PkgCachedEntry* entries,
                               size_t count,
                               int64_t serial) {
    return pkgd_db_replace_repo_cache_ex(db, repo_name, repo_url, entries, count, serial, 0, NULL, NULL);
}

int pkgd_db_touch_repo_sync(sqlite3* db,
                            const char* repo_name,
                            const char* repo_url,
                            int64_t serial,
                            int64_t expires_at,
                            const char* etag,
                            const char* sig_etag,
                            size_t* out_cached_count) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "INSERT OR REPLACE INTO repo_sync "
            "(repo_name, synced_at, serial, repo_url, expires_at, etag, sig_etag) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
            -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, repo_name, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)time(NULL));
    sqlite3_bind_int64(st, 3, serial);
    if (repo_url && repo_url[0] != '\0') sqlite3_bind_text(st, 4, repo_url, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 4);
    sqlite3_bind_int64(st, 5, expires_at);
    if (etag && etag[0] != '\0') sqlite3_bind_text(st, 6, etag, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 6);
    if (sig_etag && sig_etag[0] != '\0') sqlite3_bind_text(st, 7, sig_etag, -1, SQLITE_STATIC);
    else sqlite3_bind_null(st, 7);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) return -1;

    if (out_cached_count) {
        *out_cached_count = 0;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM repo_cache WHERE repo_name = ?1", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, repo_name, -1, SQLITE_STATIC);
            if (sqlite3_step(st) == SQLITE_ROW) {
                int64_t cnt = sqlite3_column_int64(st, 0);
                if (cnt > 0) *out_cached_count = (size_t)cnt;
            }
            sqlite3_finalize(st);
        }
    }
    return 0;
}

int pkgd_db_get_repo_sync_meta(sqlite3* db,
                               const char* repo_name,
                               int64_t* out_serial,
                               int64_t* out_expires_at,
                               char* out_url,
                               size_t url_sz,
                               char* out_etag,
                               size_t etag_sz,
                               char* out_sig_etag,
                               size_t sig_etag_sz) {
    if (out_serial) *out_serial = 0;
    if (out_expires_at) *out_expires_at = 0;
    if (out_url && url_sz > 0) out_url[0] = '\0';
    if (out_etag && etag_sz > 0) out_etag[0] = '\0';
    if (out_sig_etag && sig_etag_sz > 0) out_sig_etag[0] = '\0';

    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT serial, expires_at, repo_url, etag, sig_etag FROM repo_sync WHERE repo_name = ?1",
            -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, repo_name, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        if (out_serial) *out_serial = sqlite3_column_int64(st, 0);
        if (out_expires_at) *out_expires_at = sqlite3_column_int64(st, 1);
        const char* u = (const char*)sqlite3_column_text(st, 2);
        const char* e = (const char*)sqlite3_column_text(st, 3);
        const char* se = (const char*)sqlite3_column_text(st, 4);
        if (out_url && url_sz > 0 && u) snprintf(out_url, url_sz, "%s", u);
        if (out_etag && etag_sz > 0 && e) snprintf(out_etag, etag_sz, "%s", e);
        if (out_sig_etag && sig_etag_sz > 0 && se) snprintf(out_sig_etag, sig_etag_sz, "%s", se);
    }
    sqlite3_finalize(st);
    return 0;
}

int pkgd_db_get_repo_synced_at(sqlite3* db, const char* repo_name, int64_t* out_synced_at) {
    if (!out_synced_at) return -1;
    *out_synced_at = 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT synced_at FROM repo_sync WHERE repo_name = ?1", -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, repo_name, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        *out_synced_at = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return 0;
}

int pkgd_db_get_repo_serial(sqlite3* db, const char* repo_name, int64_t* out_serial) {
    if (!out_serial) return -1;
    *out_serial = 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT serial FROM repo_sync WHERE repo_name = ?1", -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, repo_name, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        *out_serial = sqlite3_column_int64(st, 0);
    }
    sqlite3_finalize(st);
    return 0;
}

int pkgd_db_load_repo_cache(sqlite3* db, PkgCachedEntry** out_entries, size_t* out_count) {
    *out_entries = NULL;
    *out_count = 0;
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT repo_name, repo_url, filename, pkg_sha256, comp_size, raw_size, meta_json "
            "FROM repo_cache",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    size_t cap = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        const char* rname = (const char*)sqlite3_column_text(st, 0);
        const char* rurl = (const char*)sqlite3_column_text(st, 1);
        const char* fname = (const char*)sqlite3_column_text(st, 2);
        const char* sha = (const char*)sqlite3_column_text(st, 3);
        uint64_t csz = (uint64_t)sqlite3_column_int64(st, 4);
        uint64_t rsz = (uint64_t)sqlite3_column_int64(st, 5);
        const char* mj = (const char*)sqlite3_column_text(st, 6);
        int mj_len = sqlite3_column_bytes(st, 6);
        PkgCachedEntry ce;
        memset(&ce, 0, sizeof(ce));
        char err[128];
        if (!mj || mj_len <= 0 ||
            spkg_parse_manifest_json_ex(mj, (size_t)mj_len,
                                        SPKG_PARSE_SKIP_FILES | SPKG_PARSE_NO_RAW_COPY,
                                        &ce.pkg, err, sizeof(err)) != 0) {
            continue;
        }
        ce.repo_name = strdup(rname ? rname : "");
        ce.repo_url = strdup(rurl ? rurl : "");
        ce.filename = strdup(fname ? fname : "");
        if (sha) snprintf(ce.pkg_sha256, sizeof(ce.pkg_sha256), "%s", sha);
        ce.comp_size = csz;
        ce.raw_size = rsz;
        if (*out_count == cap) {
            size_t ncap = (cap == 0) ? 16 : (cap * 2);
            PkgCachedEntry* na = realloc(*out_entries, ncap * sizeof(PkgCachedEntry));
            if (!na) {
                pkgd_cached_entry_free(&ce);
                sqlite3_finalize(st);
                pkgd_cached_entries_free(*out_entries, *out_count);
                *out_entries = NULL;
                *out_count = 0;
                return -1;
            }
            *out_entries = na;
            cap = ncap;
        }
        (*out_entries)[(*out_count)++] = ce;
    }
    sqlite3_finalize(st);
    return 0;
}

int pkgd_db_lookup_repo_entry(sqlite3* db,
                              const char* name,
                              const char* version,
                              int64_t release,
                              PkgCachedEntry* out_entry) {
    memset(out_entry, 0, sizeof(*out_entry));
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT repo_name, repo_url, filename, pkg_sha256, comp_size, raw_size, meta_json "
            "FROM repo_cache WHERE name = ?1 AND version = ?2 AND release = ?3 LIMIT 1",
            -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, version, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, release);
    int found = 0;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char* rname = (const char*)sqlite3_column_text(st, 0);
        const char* rurl = (const char*)sqlite3_column_text(st, 1);
        const char* fname = (const char*)sqlite3_column_text(st, 2);
        const char* sha = (const char*)sqlite3_column_text(st, 3);
        uint64_t csz = (uint64_t)sqlite3_column_int64(st, 4);
        uint64_t rsz = (uint64_t)sqlite3_column_int64(st, 5);
        const char* mj = (const char*)sqlite3_column_text(st, 6);
        int mj_len = sqlite3_column_bytes(st, 6);
        char err[128];
        if (mj && mj_len > 0 &&
            spkg_parse_manifest_json_ex(mj, (size_t)mj_len,
                                        SPKG_PARSE_SKIP_FILES | SPKG_PARSE_NO_RAW_COPY,
                                        &out_entry->pkg, err, sizeof(err)) == 0) {
            out_entry->repo_name = strdup(rname ? rname : "");
            out_entry->repo_url = strdup(rurl ? rurl : "");
            out_entry->filename = strdup(fname ? fname : "");
            if (sha) snprintf(out_entry->pkg_sha256, sizeof(out_entry->pkg_sha256), "%s", sha);
            out_entry->comp_size = csz;
            out_entry->raw_size = rsz;
            found = 1;
        }
    }
    sqlite3_finalize(st);
    return found ? 0 : -1;
}

void pkgd_cached_entry_free(PkgCachedEntry* entry) {
    if (!entry) return;
    pkg_package_free(&entry->pkg);
    free(entry->repo_name);
    free(entry->repo_url);
    free(entry->filename);
    memset(entry, 0, sizeof(*entry));
}

void pkgd_cached_entries_free(PkgCachedEntry* entries, size_t count) {
    if (!entries) return;
    for (size_t i = 0; i < count; i++) {
        pkgd_cached_entry_free(&entries[i]);
    }
    free(entries);
}

int pkgd_db_seed_base_packages(sqlite3* db) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM packages", -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    int64_t cnt = 0;
    if (sqlite3_step(st) == SQLITE_ROW) cnt = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (cnt > 0) return 0;

    FILE* fp = fopen(PKGD_BASE_PKGS_PATH, "rb");
    if (!fp) return 0;
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0 || fsz > 1024L * 1024L) {
        fclose(fp);
        return 0;
    }
    char* json = malloc((size_t)fsz + 1);
    if (!json) {
        fclose(fp);
        return -1;
    }
    size_t r = fread(json, 1, (size_t)fsz, fp);
    fclose(fp);
    json[r] = '\0';

    const char* end = json + r;
    const char* p = strstr(json, "\"packages\"");
    if (!p) {
        free(json);
        return 0;
    }
    const char* arr = strchr(p, '[');
    if (!arr) {
        free(json);
        return 0;
    }
    arr++;

    if (exec_sql(db, "BEGIN IMMEDIATE", NULL, 0) != 0) {
        free(json);
        return -1;
    }
    ApplyStmts astmts;
    if (apply_stmts_init(db, &astmts) != 0) {
        (void)exec_sql(db, "ROLLBACK", NULL, 0);
        free(json);
        return -1;
    }
    int64_t now_ts = (int64_t)time(NULL);

    const char* cur = arr;
    while (cur < end) {
        while (cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\n' || *cur == '\r' || *cur == ',')) cur++;
        if (cur >= end || *cur == ']') break;
        if (*cur != '{') break;
        const char* obj_start = cur;
        int depth = 0, in_str = 0;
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
        if (depth != 0) break;
        PkgPackage pkg;
        char err[128];
        if (spkg_parse_manifest_json_ex(obj_start, (size_t)(cur - obj_start),
                                        SPKG_PARSE_NO_RAW_COPY, &pkg, err, sizeof(err)) == 0) {
            pkg.install_reason = strdup("base");
            (void)upsert_package_stmts(&astmts, &pkg, now_ts);
            pkg_package_free(&pkg);
        }
    }

    apply_stmts_free(&astmts);
    (void)exec_sql(db, "COMMIT", NULL, 0);
    bump_installed_gen();
    free(json);
    return 0;
}

int pkgd_db_format_history_info(sqlite3* db, int64_t tx_id, char** out_text) {
    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(
            db,
            "SELECT op, state, created_at, summary FROM transactions WHERE tx_id = ?1",
            -1,
            &st,
            NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, tx_id);
    if (sqlite3_step(st) != SQLITE_ROW) {
        sqlite3_finalize(st);
        char msg[128];
        snprintf(msg, sizeof(msg), "Transaction %lld not found.\n", (long long)tx_id);
        *out_text = strdup(msg);
        return 1;
    }
    char* buf = NULL;
    size_t len = 0, cap = 0;
    char ts_buf[48];
    format_utc_ts(sqlite3_column_int64(st, 2), ts_buf, sizeof(ts_buf), "unknown");
    char line[512];
    snprintf(line,
             sizeof(line),
             "Transaction : %lld\nTimestamp   : %s\nOperation   : %s\nState       : %s\nSummary     : %s\nOperations  :\n",
             (long long)tx_id,
             ts_buf,
             (const char*)sqlite3_column_text(st, 0),
             (const char*)sqlite3_column_text(st, 1),
             (const char*)sqlite3_column_text(st, 3));
    sb_append(&buf, &len, &cap, line);
    sqlite3_finalize(st);

    if (sqlite3_prepare_v2(
            db,
            "SELECT action, pkg_name, old_version, new_version FROM tx_ops WHERE tx_id = ?1 ORDER BY seq",
            -1,
            &st,
            NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, tx_id);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char* act = (const char*)sqlite3_column_text(st, 0);
            const char* pname = (const char*)sqlite3_column_text(st, 1);
            const char* ov = (const char*)sqlite3_column_text(st, 2);
            const char* nv = (const char*)sqlite3_column_text(st, 3);
            snprintf(line,
                     sizeof(line),
                     "  %-8s %-20s %s -> %s\n",
                     act ? act : "",
                     pname ? pname : "",
                     ov ? ov : "-",
                     nv ? nv : "-");
            sb_append(&buf, &len, &cap, line);
        }
        sqlite3_finalize(st);
    }

    sb_append(&buf, &len, &cap, "Files       :\n");
    if (sqlite3_prepare_v2(
            db,
            "SELECT path, existed FROM tx_file_backups WHERE tx_id = ?1 ORDER BY path",
            -1,
            &st,
            NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, tx_id);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char* p = (const char*)sqlite3_column_text(st, 0);
            int existed = sqlite3_column_int(st, 1);
            snprintf(line, sizeof(line), "  %-10s %s\n", existed ? "[replaced]" : "[created]", p ? p : "");
            sb_append(&buf, &len, &cap, line);
        }
        sqlite3_finalize(st);
    }

    *out_text = buf ? buf : strdup("");
    return 0;
}
