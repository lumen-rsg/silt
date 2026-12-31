#include "pkgd_internal.h"

#include <errno.h>
#include "libneva.h"
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define INITD_CONTROL_READY       1U
#define PKGD_CLIENT_IO_TIMEOUT_S  30
#define PKGD_CLIENT_IO_TIMEOUT_MS (PKGD_CLIENT_IO_TIMEOUT_S * 1000)
#define PKGD_MAX_WORKERS          8

static pthread_mutex_t g_db_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_worker_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_active_workers = 0;

static void notify_initd_ready(void) {
    NevaStartupHandleV1 rec;
    if (neva_startup_find("control", &rec) == NEVA_STATUS_OK && rec.handle != NEVA_INVALID_HANDLE) {
        const NevaStartupInfoV1* startup = (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
        (void)sys_service_call(rec.handle,
                               INITD_CONTROL_READY,
                               startup->unit_id,
                               startup->instance_generation,
                               0,
                               0,
                               NEVA_DEADLINE_INFINITE);
    }
}

static int wait_client_io(int fd, short events) {
    for (;;) {
        struct pollfd pfd = {.fd = fd, .events = events, .revents = 0};
        int rc = poll(&pfd, 1, PKGD_CLIENT_IO_TIMEOUT_MS);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            errno = EBADF;
            return -1;
        }
        return 0;
    }
}

static int read_exact(int fd, void* buf, size_t len) {
    /* Client socket has SO_RCVTIMEO; read directly and only poll() on EAGAIN. */
    uint8_t* p = buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, p + got, len - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (wait_client_io(fd, POLLIN) != 0) return -1;
                continue;
            }
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_exact(int fd, const void* buf, size_t len) {
    /* Client socket has SO_SNDTIMEO; write directly and only poll() on EAGAIN. */
    const uint8_t* p = buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, p + sent, len - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (wait_client_io(fd, POLLOUT) != 0) return -1;
                continue;
            }
            return -1;
        }
        if (w == 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

static void send_resp_flags(int fd, int32_t status, uint32_t flags, const char* text) {
    const char* body = text ? text : "";
    uint32_t blen = (uint32_t)strlen(body);
    PkgdRespHeader resp = {
        .magic = PKGD_PROTO_MAGIC,
        .status = status,
        .flags = flags,
        .payload_len = blen,
    };
    if (write_exact(fd, &resp, sizeof(resp)) == 0 && blen > 0) {
        (void)write_exact(fd, body, blen);
    }
}

static void send_resp(int fd, int32_t status, const char* text) {
    send_resp_flags(fd, status, 0, text);
}

static void send_progress(int fd, uint32_t req_flags, const char* text) {
    if ((req_flags & PKGD_REQ_FLAG_JSON) != 0) return;
    send_resp_flags(fd, 0, PKGD_RESP_FLAG_PROGRESS, text);
}

static void main_sb_append(char** buf, size_t* len, size_t* cap, const char* s) {
    size_t slen = strlen(s);
    if (*len + slen + 1 > *cap) {
        size_t ncap = (*cap == 0) ? 512 : *cap;
        while (ncap < *len + slen + 1) ncap *= 2;
        char* nb = realloc(*buf, ncap);
        if (!nb) return;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, slen + 1);
    *len += slen;
}

static uint64_t pkg_installed_bytes(const PkgPackage* pkg) {
    if (!pkg) return 0;
    uint64_t total = 0;
    for (size_t i = 0; i < pkg->files_count; i++) total += pkg->files[i].size;
    return total;
}

int pkgd_format_tx_preview(const char* op_name,
                           const PkgdTxStep* steps,
                           size_t step_count,
                           const PkgCachedEntry* const* sources,
                           int dry_run,
                           int as_json,
                           char** out_text) {
    size_t install_cnt = 0, upgrade_cnt = 0, remove_cnt = 0;
    uint64_t download_bytes = 0;
    int64_t net_bytes = 0;
    for (size_t i = 0; i < step_count; i++) {
        const PkgPackage* npkg = steps[i].new_pkg ? steps[i].new_pkg
            : ((sources && sources[i]) ? &sources[i]->pkg : NULL);
        uint64_t new_b = pkg_installed_bytes(npkg);
        if (new_b == 0 && sources && sources[i]) new_b = sources[i]->raw_size;
        uint64_t old_b = pkg_installed_bytes(steps[i].old_pkg);
        if (steps[i].action == PKGD_STEP_INSTALL) {
            install_cnt++;
            net_bytes += (int64_t)new_b;
            download_bytes += (sources && sources[i]) ? sources[i]->comp_size : new_b;
        } else if (steps[i].action == PKGD_STEP_UPGRADE) {
            upgrade_cnt++;
            net_bytes += (int64_t)new_b - (int64_t)old_b;
            download_bytes += (sources && sources[i]) ? sources[i]->comp_size : new_b;
        } else if (steps[i].action == PKGD_STEP_ERASE) {
            remove_cnt++;
            net_bytes -= (int64_t)old_b;
        }
    }

    char* buf = NULL;
    size_t len = 0, cap = 0;
    char line[512];
    if (as_json) {
        main_sb_append(&buf, &len, &cap, "{\"op\":");
        pkgd_json_append_escaped(&buf, &len, &cap, op_name ? op_name : "tx");
        snprintf(line, sizeof(line),
                 ",\"dry_run\":%s,\"install\":%zu,\"upgrade\":%zu,\"remove\":%zu,"
                 "\"download_bytes\":%llu,\"net_bytes\":%lld,\"steps\":[",
                 dry_run ? "true" : "false",
                 install_cnt, upgrade_cnt, remove_cnt,
                 (unsigned long long)download_bytes, (long long)net_bytes);
        main_sb_append(&buf, &len, &cap, line);
        for (size_t i = 0; i < step_count; i++) {
            const PkgPackage* npkg = steps[i].new_pkg ? steps[i].new_pkg
                : ((sources && sources[i]) ? &sources[i]->pkg : NULL);
            if (i > 0) main_sb_append(&buf, &len, &cap, ",");
            const char* act = steps[i].action == PKGD_STEP_INSTALL ? "install"
                : (steps[i].action == PKGD_STEP_UPGRADE ? "upgrade" : "remove");
            main_sb_append(&buf, &len, &cap, "{\"action\":");
            pkgd_json_append_escaped(&buf, &len, &cap, act);
            main_sb_append(&buf, &len, &cap, ",\"name\":");
            pkgd_json_append_escaped(&buf, &len, &cap, steps[i].pkg_name);
            if (steps[i].old_pkg) {
                char evr[128];
                snprintf(evr, sizeof(evr), "%s-%lld", steps[i].old_pkg->version, (long long)steps[i].old_pkg->release);
                main_sb_append(&buf, &len, &cap, ",\"old_version\":");
                pkgd_json_append_escaped(&buf, &len, &cap, evr);
            }
            if (npkg) {
                char evr[128];
                snprintf(evr, sizeof(evr), "%s-%lld", npkg->version, (long long)npkg->release);
                main_sb_append(&buf, &len, &cap, ",\"new_version\":");
                pkgd_json_append_escaped(&buf, &len, &cap, evr);
            }
            main_sb_append(&buf, &len, &cap, "}");
        }
        main_sb_append(&buf, &len, &cap, "]}\n");
    } else {
        if (install_cnt > 0) {
            main_sb_append(&buf, &len, &cap, "Installing:\n");
            for (size_t i = 0; i < step_count; i++) {
                const PkgPackage* npkg = steps[i].new_pkg ? steps[i].new_pkg
                    : ((sources && sources[i]) ? &sources[i]->pkg : NULL);
                if (steps[i].action != PKGD_STEP_INSTALL || !npkg) continue;
                uint64_t new_b = pkg_installed_bytes(npkg);
                if (new_b == 0 && sources && sources[i]) new_b = sources[i]->raw_size;
                char sz[32];
                pkgd_format_size(new_b, sz, sizeof(sz));
                snprintf(line, sizeof(line), "  %-20s %-16s %-10s %s\n",
                         steps[i].pkg_name,
                         npkg->version,
                         npkg->arch ? npkg->arch : "aarch64",
                         sz);
                main_sb_append(&buf, &len, &cap, line);
            }
        }
        if (upgrade_cnt > 0) {
            main_sb_append(&buf, &len, &cap, "Upgrading:\n");
            for (size_t i = 0; i < step_count; i++) {
                const PkgPackage* npkg = steps[i].new_pkg ? steps[i].new_pkg
                    : ((sources && sources[i]) ? &sources[i]->pkg : NULL);
                if (steps[i].action != PKGD_STEP_UPGRADE || !npkg) continue;
                uint64_t new_b = pkg_installed_bytes(npkg);
                if (new_b == 0 && sources && sources[i]) new_b = sources[i]->raw_size;
                char sz[32];
                pkgd_format_size(new_b, sz, sizeof(sz));
                snprintf(line, sizeof(line), "  %-20s %s-%lld -> %s-%lld (%s)\n",
                         steps[i].pkg_name,
                         steps[i].old_pkg ? steps[i].old_pkg->version : "?",
                         steps[i].old_pkg ? (long long)steps[i].old_pkg->release : 0LL,
                         npkg->version,
                         (long long)npkg->release,
                         sz);
                main_sb_append(&buf, &len, &cap, line);
            }
        }
        if (remove_cnt > 0) {
            main_sb_append(&buf, &len, &cap, "Removing:\n");
            for (size_t i = 0; i < step_count; i++) {
                if (steps[i].action != PKGD_STEP_ERASE) continue;
                char sz[32];
                pkgd_format_size(pkg_installed_bytes(steps[i].old_pkg), sz, sizeof(sz));
                snprintf(line, sizeof(line), "  %-20s %-16s %s\n",
                         steps[i].pkg_name,
                         steps[i].old_pkg ? steps[i].old_pkg->version : "",
                         sz);
                main_sb_append(&buf, &len, &cap, line);
            }
        }
        char dl_buf[32], net_buf[32];
        pkgd_format_size(download_bytes, dl_buf, sizeof(dl_buf));
        pkgd_format_signed_size(net_bytes, net_buf, sizeof(net_buf));
        snprintf(line, sizeof(line),
                 "\nTransaction Summary: Install %zu, Upgrade %zu, Remove %zu | Download: %s | Net size: %s\n",
                 install_cnt, upgrade_cnt, remove_cnt, dl_buf, net_buf);
        main_sb_append(&buf, &len, &cap, line);
        if (dry_run) {
            main_sb_append(&buf, &len, &cap, "Dry run complete; no changes were made.\n");
        }
    }
    *out_text = buf ? buf : strdup("");
    return 0;
}

static uint32_t read_u32_le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void handle_install_or_upgrade(sqlite3* db,
                                      int fd,
                                      bool is_upgrade,
                                      uint32_t req_flags,
                                      const uint8_t* payload,
                                      uint32_t payload_len) {
    if (payload_len < 4) {
        send_resp(fd, -1, "empty package payload\n");
        return;
    }
    uint32_t count = read_u32_le(payload);
    if (count == 0 || count > 32U) {
        send_resp(fd, -1, "invalid package count\n");
        return;
    }
    size_t off = 4;
    PkgPackage* pkgs = calloc(count, sizeof(PkgPackage));
    if (!pkgs) {
        send_resp(fd, -1, "out of memory\n");
        return;
    }
    int is_dry_run = (req_flags & PKGD_REQ_FLAG_DRY_RUN) != 0;
    const char* local_stage_dir = PKGD_STAGE_DIR "/local-tmp";
    if (!is_dry_run) {
        pkgd_remove_dir_tree(local_stage_dir);
        if (pkgd_ensure_dir(local_stage_dir) != 0) {
            free(pkgs);
            send_resp(fd, -1, "cannot create local staging directory\n");
            return;
        }
    }
    size_t tx_mem_budget = PKGD_TX_MEM_BUDGET;
    char err[512] = {0};
    for (uint32_t i = 0; i < count; i++) {
        if (off > payload_len || payload_len - off < 4U) {
            for (uint32_t j = 0; j < i; j++) pkg_package_free(&pkgs[j]);
            free(pkgs);
            if (!is_dry_run) pkgd_remove_dir_tree(local_stage_dir);
            send_resp(fd, -1, "truncated package stream\n");
            return;
        }
        uint32_t blen = read_u32_le(payload + off);
        off += 4;
        if (blen > payload_len - off) {
            for (uint32_t j = 0; j < i; j++) pkg_package_free(&pkgs[j]);
            free(pkgs);
            if (!is_dry_run) pkgd_remove_dir_tree(local_stage_dir);
            send_resp(fd, -1, "truncated package blob\n");
            return;
        }
        if (spkg_load_and_verify_ex(payload + off, blen, PKGD_KEYS_PATH,
                                    is_dry_run ? 1 : 0,
                                    is_dry_run ? NULL : local_stage_dir,
                                    (size_t)i,
                                    is_dry_run ? NULL : &tx_mem_budget,
                                    &pkgs[i], err, sizeof(err)) != 0) {
            for (uint32_t j = 0; j < i; j++) pkg_package_free(&pkgs[j]);
            free(pkgs);
            if (!is_dry_run) pkgd_remove_dir_tree(local_stage_dir);
            char msg[600];
            snprintf(msg, sizeof(msg), "verification failed: %s\n", err);
            send_resp(fd, -1, msg);
            return;
        }
        off += blen;
    }

    PkgdTxStep* steps = NULL;
    size_t step_count = 0;
    if (pkgd_solve_install_or_upgrade(db, pkgs, count, is_upgrade, &steps, &step_count, err, sizeof(err)) != 0) {
        for (uint32_t i = 0; i < count; i++) pkg_package_free(&pkgs[i]);
        free(pkgs);
        if (!is_dry_run) pkgd_remove_dir_tree(local_stage_dir);
        char msg[600];
        snprintf(msg, sizeof(msg), "solve failed: %s\n", err);
        send_resp(fd, -1, msg);
        return;
    }

    if (is_dry_run) {
        char* preview = NULL;
        int show_dry_footer = ((req_flags & PKGD_REQ_FLAG_PREVIEW) == 0);
        (void)pkgd_format_tx_preview(is_upgrade ? "upgrade" : "install", steps, step_count, NULL,
                                     show_dry_footer, (req_flags & PKGD_REQ_FLAG_JSON) != 0, &preview);
        pkgd_steps_free(steps, step_count);
        for (uint32_t i = 0; i < count; i++) pkg_package_free(&pkgs[i]);
        free(pkgs);
        send_resp(fd, 0, preview ? preview : "");
        free(preview);
        return;
    }

    send_progress(fd, req_flags, "Staging & applying transaction...\n");
    int64_t tx_id = 0;
    char notes[1024] = {0};
    int txrc = pkgd_execute_tx(db, is_upgrade ? "upgrade" : "install", steps, step_count, &tx_id,
                               notes, sizeof(notes), err, sizeof(err));
    pkgd_remove_dir_tree(local_stage_dir);
    pkgd_steps_free(steps, step_count);
    for (uint32_t i = 0; i < count; i++) pkg_package_free(&pkgs[i]);
    free(pkgs);
    if (txrc != 0) {
        char msg[600];
        snprintf(msg, sizeof(msg), "transaction failed: %s\n", err);
        send_resp(fd, -1, msg);
        return;
    }

    char out[1536];
    snprintf(out, sizeof(out), "%sTransaction %lld committed (%zu package(s)).\n",
             notes, (long long)tx_id, step_count);
    send_resp(fd, 0, out);
}

static int cmd_is_mutating(uint32_t cmd) {
    switch (cmd) {
    case PKGD_CMD_INSTALL_LOCAL:
    case PKGD_CMD_UPGRADE_LOCAL:
    case PKGD_CMD_REMOVE:
    case PKGD_CMD_HISTORY_UNDO:
    case PKGD_CMD_UPDATE:
    case PKGD_CMD_INSTALL_REMOTE:
    case PKGD_CMD_UPGRADE_REMOTE:
    case PKGD_CMD_REPO_ADD:
    case PKGD_CMD_REPO_REMOVE:
    case PKGD_CMD_AUTOREMOVE:
    case PKGD_CMD_CLEAN:
        return 1;
    default:
        return 0;
    }
}

static int verify_peer_root(int cfd, char* err, size_t err_sz) {
    if (cfd < 0) {
        snprintf(err, err_sz, "permission denied: invalid peer descriptor\n");
        return -1;
    }
    struct ucred cred;
    socklen_t clen = sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    errno = 0;
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0) {
        int saved_errno = errno;
        snprintf(err, err_sz, "permission denied: peer credentials unavailable (%s)\n",
                 strerror(saved_errno));
        return -1;
    }
    if (clen != sizeof(cred)) {
        snprintf(err, err_sz, "permission denied: invalid peer credentials size\n");
        return -1;
    }
    if (cred.uid != 0) {
        snprintf(err, err_sz, "permission denied: root required (uid=%u)\n", (unsigned)cred.uid);
        return -1;
    }
    return 0;
}

static int valid_repo_name(const char* name) {
    if (!name || name[0] == '\0' || strlen(name) >= 64) return 0;
    for (const unsigned char* p = (const unsigned char*)name; *p; p++) {
        int ok = (*p >= 'A' && *p <= 'Z') ||
                 (*p >= 'a' && *p <= 'z') ||
                 (*p >= '0' && *p <= '9') ||
                 *p == '.' || *p == '_' || *p == '-';
        if (!ok) return 0;
    }
    return 1;
}

static int valid_repo_url(const char* url) {
    return url && strlen(url) < 512 && pkgd_valid_repo_url(url);
}

static int split_newline_names(const char* arg, char** out_buf, char*** out_names, size_t* out_count) {
    *out_buf = NULL;
    *out_names = NULL;
    *out_count = 0;
    if (!arg || arg[0] == '\0') return 0;
    char* buf = strdup(arg);
    if (!buf) return -1;
    char** names = NULL;
    size_t count = 0;
    size_t cap = 0;
    char* line = buf;
    while (*line) {
        char* nl = strchr(line, '\n');
        if (nl) *nl++ = '\0';
        if (line[0] != '\0') {
            if (count == cap) {
                size_t ncap = (cap == 0) ? 8 : (cap * 2);
                char** nn = realloc(names, ncap * sizeof(char*));
                if (!nn) {
                    free(names);
                    free(buf);
                    return -1;
                }
                names = nn;
                cap = ncap;
            }
            names[count++] = line;
        }
        if (!nl) break;
        line = nl;
    }
    *out_buf = buf;
    *out_names = names;
    *out_count = count;
    return 0;
}

static void handle_client(sqlite3* rw_db, int cfd, int allow_concurrent_ro) {
    struct timeval tv;
    tv.tv_sec = PKGD_CLIENT_IO_TIMEOUT_S;
    tv.tv_usec = 0;
    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    PkgdReqHeader req;
    if (read_exact(cfd, &req, sizeof(req)) != 0) return;
    if (req.magic != PKGD_PROTO_MAGIC) {
        send_resp(cfd, -1, "invalid protocol magic\n");
        return;
    }
    int mutating = cmd_is_mutating(req.cmd);
    if (mutating) {
        char auth_err[192] = {0};
        if (verify_peer_root(cfd, auth_err, sizeof(auth_err)) != 0) {
            send_resp(cfd, -1, auth_err);
            return;
        }
    }
    if (req.payload_len > 16U * 1024U * 1024U) {
        send_resp(cfd, -1, "request too large\n");
        return;
    }
    uint8_t* payload = NULL;
    if (req.payload_len > 0) {
        payload = malloc((size_t)req.payload_len + 1U);
        if (!payload) {
            send_resp(cfd, -1, "out of memory\n");
            return;
        }
        if (read_exact(cfd, payload, req.payload_len) != 0) {
            free(payload);
            return;
        }
        payload[req.payload_len] = '\0';
    }
    const char* arg = payload ? (const char*)payload : "";

    /* In WAL mode, read-only queries use a dedicated read-only SQLite connection so they
     * execute concurrently with active downloads/installs without contending on g_db_mutex. */
    sqlite3* db = rw_db;
    sqlite3* ro_db = NULL;
    int locked_rw = 0;
    if (allow_concurrent_ro && !mutating) {
        char db_err[128] = {0};
        if (pkgd_db_open_readonly(&ro_db, db_err, sizeof(db_err)) == 0) {
            db = ro_db;
        } else {
            pthread_mutex_lock(&g_db_mutex);
            locked_rw = 1;
            db = rw_db;
        }
    } else if (allow_concurrent_ro) {
        pthread_mutex_lock(&g_db_mutex);
        locked_rw = 1;
        db = rw_db;
    }

    char* text = NULL;
    char err[512] = {0};
    int dry_run = (req.flags & PKGD_REQ_FLAG_DRY_RUN) != 0;
    int show_dry_footer = dry_run && ((req.flags & PKGD_REQ_FLAG_PREVIEW) == 0);
    int as_json = (req.flags & PKGD_REQ_FLAG_JSON) != 0;
    switch (req.cmd) {
    case PKGD_CMD_INSTALL_LOCAL:
        handle_install_or_upgrade(db, cfd, false, req.flags, payload, req.payload_len);
        break;
    case PKGD_CMD_UPGRADE_LOCAL:
        handle_install_or_upgrade(db, cfd, true, req.flags, payload, req.payload_len);
        break;
    case PKGD_CMD_REMOVE: {
        char* names_buf = NULL;
        char** names = NULL;
        size_t name_count = 0;
        if (split_newline_names(arg, &names_buf, &names, &name_count) != 0) {
            send_resp(cfd, -1, "out of memory\n");
            break;
        }
        PkgdTxStep* steps = NULL;
        size_t step_count = 0;
        if (pkgd_solve_remove(db, (const char* const*)names, name_count, &steps, &step_count, err, sizeof(err)) != 0) {
            free(names);
            free(names_buf);
            char msg[600];
            snprintf(msg, sizeof(msg), "%s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        free(names);
        free(names_buf);
        if (dry_run) {
            (void)pkgd_format_tx_preview("remove", steps, step_count, NULL, show_dry_footer, as_json, &text);
            pkgd_steps_free(steps, step_count);
            send_resp(cfd, 0, text ? text : "");
            free(text);
            break;
        }
        send_progress(cfd, req.flags, "Removing package(s)...\n");
        int64_t tx_id = 0;
        char notes[1024] = {0};
        if (pkgd_execute_tx(db, "remove", steps, step_count, &tx_id,
                            notes, sizeof(notes), err, sizeof(err)) != 0) {
            pkgd_steps_free(steps, step_count);
            char msg[600];
            snprintf(msg, sizeof(msg), "remove failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        pkgd_steps_free(steps, step_count);
        char msg[1280];
        snprintf(msg, sizeof(msg), "%sTransaction %lld committed (removed %zu package(s)).\n",
                 notes, (long long)tx_id, step_count);
        send_resp(cfd, 0, msg);
        break;
    }
    case PKGD_CMD_LIST:
        if (pkgd_db_format_list(db, as_json, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "list failed\n");
        free(text);
        break;
    case PKGD_CMD_INFO: {
        int rc = pkgd_db_format_info(db, arg, as_json, &text);
        send_resp(cfd, rc == 0 ? 0 : -1, text ? text : "info failed\n");
        free(text);
        break;
    }
    case PKGD_CMD_SEARCH:
        if (pkgd_db_format_search(db, arg, as_json, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "search failed\n");
        free(text);
        break;
    case PKGD_CMD_PROVIDES:
        if (pkgd_db_format_provides(db, arg, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "provides failed\n");
        free(text);
        break;
    case PKGD_CMD_VERIFY: {
        int ok = 0;
        if (pkgd_verify_installed(db, arg, &text, &ok) == 0) {
            send_resp(cfd, ok ? 0 : -1, text);
        } else {
            send_resp(cfd, -1, "verify failed\n");
        }
        free(text);
        break;
    }
    case PKGD_CMD_HISTORY:
        if (pkgd_db_format_history(db, as_json, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "history failed\n");
        free(text);
        break;
    case PKGD_CMD_HISTORY_UNDO: {
        int64_t tx_id = strtoll(arg, NULL, 10);
        if (tx_id <= 0) {
            send_resp(cfd, -1, "invalid transaction id\n");
            break;
        }
        if (dry_run) {
            int rc = pkgd_db_format_history_info(db, tx_id, &text);
            if (rc == 0 && text) {
                char* out = malloc(strlen(text) + 64);
                if (out) {
                    sprintf(out, "%s%s", text, show_dry_footer ? "Dry run complete; no changes were made.\n" : "");
                    send_resp(cfd, 0, out);
                    free(out);
                } else {
                    send_resp(cfd, 0, text);
                }
            } else {
                send_resp(cfd, -1, text ? text : "history undo preview failed\n");
            }
            free(text);
            break;
        }
        if (pkgd_undo_tx(db, tx_id, err, sizeof(err)) != 0) {
            char msg[600];
            snprintf(msg, sizeof(msg), "undo failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "Transaction %lld undone.\n", (long long)tx_id);
        send_resp(cfd, 0, msg);
        break;
    }
    case PKGD_CMD_UPDATE:
        send_progress(cfd, req.flags, "Syncing repositories...\n");
        if (pkgd_repo_update_all(db, &text, err, sizeof(err)) == 0) {
            send_resp(cfd, 0, text);
            free(text);
        } else {
            char msg[600];
            snprintf(msg, sizeof(msg), "update failed: %s\n", err);
            send_resp(cfd, -1, msg);
        }
        break;
    case PKGD_CMD_REPO_LIST:
        if (pkgd_repo_format_list(db, as_json, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "repo list failed\n");
        free(text);
        break;
    case PKGD_CMD_REPO_ADD: {
        char* copy = strdup(arg);
        char* sp = copy ? strchr(copy, ' ') : NULL;
        if (!copy || !sp) {
            free(copy);
            send_resp(cfd, -1, "usage: repo add <name> <url>\n");
            break;
        }
        *sp++ = '\0';
        while (*sp == ' ') sp++;
        if (!valid_repo_name(copy) || !valid_repo_url(sp)) {
            int rejected_http = (strncmp(sp, "http://", 7) == 0);
            free(copy);
            if (rejected_http) {
                send_resp(cfd, -1,
                          "invalid repository URL: plaintext http:// is only allowed for "
                          "localhost, 127.0.0.1, or 10.0.2.2 (use https://)\n");
            } else {
                send_resp(cfd, -1, "invalid repository name or URL\n");
            }
            break;
        }
        if (pkgd_db_repo_add(db, copy, sp) != 0) {
            free(copy);
            send_resp(cfd, -1, "repo add failed\n");
            break;
        }
        char msg[512];
        snprintf(msg, sizeof(msg), "Repository '%s' -> %s saved.\n", copy, sp);
        free(copy);
        send_resp(cfd, 0, msg);
        break;
    }
    case PKGD_CMD_REPO_REMOVE: {
        int deleted = 0;
        if (arg[0] == '\0' || pkgd_db_repo_remove(db, arg, &deleted) != 0) {
            send_resp(cfd, -1, "repo remove failed\n");
            break;
        }
        char msg[256];
        if (deleted > 0) snprintf(msg, sizeof(msg), "Repository '%s' removed.\n", arg);
        else snprintf(msg, sizeof(msg), "Repository '%s' not found in database (note: /etc/pkg/repos.conf entries are read-only).\n", arg);
        send_resp(cfd, deleted > 0 ? 0 : -1, msg);
        break;
    }
    case PKGD_CMD_INSTALL_REMOTE:
    case PKGD_CMD_UPGRADE_REMOTE: {
        bool is_upgrade = (req.cmd == PKGD_CMD_UPGRADE_REMOTE);
        char* names_buf = NULL;
        char** names = NULL;
        size_t name_count = 0;
        if (split_newline_names(arg, &names_buf, &names, &name_count) != 0) {
            send_resp(cfd, -1, "out of memory\n");
            break;
        }
        if (!is_upgrade && name_count == 0) {
            free(names);
            free(names_buf);
            send_resp(cfd, -1, "no package names specified\n");
            break;
        }
        PkgdTxStep* steps = NULL;
        size_t step_count = 0;
        PkgCachedEntry* owned_sources = NULL;
        int src_rc = pkgd_solve_remote_fast(db, names, name_count, is_upgrade,
                                            &steps, &step_count, &owned_sources, err, sizeof(err));
        if (src_rc == 1) {
            free(names);
            free(names_buf);
            send_resp(cfd, -1, "repository cache is empty; run 'pkg update' first\n");
            break;
        }
        if (src_rc != 0) {
            free(names);
            free(names_buf);
            char msg[600];
            snprintf(msg, sizeof(msg), "solve failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        if (step_count == 0) {
            free(names);
            free(names_buf);
            pkgd_cached_entries_free(owned_sources, step_count);
            send_resp_flags(cfd, 0, PKGD_RESP_FLAG_NOOP,
                            as_json ? "{\"op\":\"remote\",\"steps\":[]}\n" : "Nothing to do.\n");
            break;
        }
        const PkgCachedEntry** sources = calloc(step_count, sizeof(PkgCachedEntry*));
        if (!sources) {
            free(names);
            free(names_buf);
            pkgd_steps_free(steps, step_count);
            pkgd_cached_entries_free(owned_sources, step_count);
            send_resp(cfd, -1, "out of memory\n");
            break;
        }
        for (size_t i = 0; i < step_count; i++) {
            sources[i] = (steps[i].action != PKGD_STEP_ERASE && owned_sources[i].filename)
                             ? &owned_sources[i]
                             : NULL;
        }
        if (dry_run) {
            (void)pkgd_format_tx_preview(is_upgrade ? "upgrade" : "install",
                                         steps, step_count, sources, show_dry_footer, as_json, &text);
            free(names);
            free(names_buf);
            pkgd_steps_free(steps, step_count);
            free(sources);
            pkgd_cached_entries_free(owned_sources, step_count);
            send_resp(cfd, 0, text ? text : "");
            free(text);
            break;
        }
        if (pkgd_check_disk_space(steps, step_count, sources, err, sizeof(err)) != 0) {
            free(names);
            free(names_buf);
            pkgd_steps_free(steps, step_count);
            free(sources);
            pkgd_cached_entries_free(owned_sources, step_count);
            char msg[600];
            snprintf(msg, sizeof(msg), "transaction failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        const char* dl_stage_dir = PKGD_STAGE_DIR "/dl-tmp";
        pkgd_remove_dir_tree(dl_stage_dir);
        if (pkgd_ensure_dir(dl_stage_dir) != 0) {
            free(names);
            free(names_buf);
            pkgd_steps_free(steps, step_count);
            free(sources);
            pkgd_cached_entries_free(owned_sources, step_count);
            send_resp(cfd, -1, "transaction failed: cannot create download staging directory\n");
            break;
        }
        size_t dl_total = 0;
        for (size_t i = 0; i < step_count; i++) {
            if (sources[i]) dl_total++;
        }
        size_t tx_mem_budget = PKGD_TX_MEM_BUDGET;
        size_t dl_idx = 0;
        int dl_ok = 1;
        for (size_t i = 0; i < step_count; i++) {
            if (sources[i]) {
                dl_idx++;
                char sz[32], pmsg[256];
                pkgd_format_size(sources[i]->comp_size, sz, sizeof(sz));
                snprintf(pmsg, sizeof(pmsg), "[%zu/%zu] Downloading %s-%s-%lld (%s)...\n",
                         dl_idx, dl_total, sources[i]->pkg.name, sources[i]->pkg.version,
                         (long long)sources[i]->pkg.release, sz);
                send_progress(cfd, req.flags, pmsg);
                steps[i].new_pkg = calloc(1, sizeof(PkgPackage));
                if (!steps[i].new_pkg ||
                    pkgd_download_and_verify_spkg_to_dir_budget(sources[i], dl_stage_dir, i,
                                                                &tx_mem_budget, steps[i].new_pkg,
                                                                err, sizeof(err)) != 0) {
                    dl_ok = 0;
                    break;
                }
                if (steps[i].old_pkg && steps[i].old_pkg->install_reason) {
                    steps[i].new_pkg->install_reason = strdup(steps[i].old_pkg->install_reason);
                } else {
                    int is_exp = 0;
                    for (size_t k = 0; k < name_count; k++) {
                        if (strcmp(names[k], steps[i].pkg_name) == 0) {
                            is_exp = 1;
                            break;
                        }
                    }
                    steps[i].new_pkg->install_reason = strdup(is_exp ? "explicit" : "dep");
                }
            }
        }
        free(names);
        free(names_buf);
        free(sources);
        pkgd_cached_entries_free(owned_sources, step_count);
        if (!dl_ok) {
            pkgd_remove_dir_tree(dl_stage_dir);
            for (size_t i = 0; i < step_count; i++) {
                if (steps[i].new_pkg) {
                    pkg_package_free(steps[i].new_pkg);
                    free(steps[i].new_pkg);
                }
            }
            pkgd_steps_free(steps, step_count);
            char msg[600];
            snprintf(msg, sizeof(msg), "download/verify failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        int64_t tx_id = 0;
        char notes[1024] = {0};
        int txrc = pkgd_execute_tx_ex(db, is_upgrade ? "upgrade" : "install", steps, step_count,
                                      1, &tx_id, notes, sizeof(notes), err, sizeof(err));
        pkgd_remove_dir_tree(dl_stage_dir);
        for (size_t i = 0; i < step_count; i++) {
            if (steps[i].new_pkg) {
                pkg_package_free(steps[i].new_pkg);
                free(steps[i].new_pkg);
            }
        }
        pkgd_steps_free(steps, step_count);
        if (txrc != 0) {
            char msg[600];
            snprintf(msg, sizeof(msg), "transaction failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        char msg[1280];
        snprintf(msg, sizeof(msg), "%sTransaction %lld committed (%zu package(s)).\n",
                 notes, (long long)tx_id, step_count);
        send_resp(cfd, 0, msg);
        break;
    }
    case PKGD_CMD_AUTOREMOVE: {
        PkgdTxStep* steps = NULL;
        size_t step_count = 0;
        if (pkgd_solve_autoremove(db, &steps, &step_count, err, sizeof(err)) != 0) {
            char msg[600];
            snprintf(msg, sizeof(msg), "%s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        if (step_count == 0) {
            send_resp_flags(cfd, 0, PKGD_RESP_FLAG_NOOP,
                            as_json ? "{\"op\":\"autoremove\",\"steps\":[]}\n" : "Nothing to autoremove.\n");
            break;
        }
        if (dry_run) {
            (void)pkgd_format_tx_preview("autoremove", steps, step_count, NULL, show_dry_footer, as_json, &text);
            pkgd_steps_free(steps, step_count);
            send_resp(cfd, 0, text ? text : "");
            free(text);
            break;
        }
        send_progress(cfd, req.flags, "Removing unused dependencies...\n");
        int64_t tx_id = 0;
        char notes[1024] = {0};
        if (pkgd_execute_tx(db, "autoremove", steps, step_count, &tx_id,
                            notes, sizeof(notes), err, sizeof(err)) != 0) {
            pkgd_steps_free(steps, step_count);
            char msg[600];
            snprintf(msg, sizeof(msg), "autoremove failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        pkgd_steps_free(steps, step_count);
        char msg[1280];
        snprintf(msg, sizeof(msg), "%sTransaction %lld committed (autoremoved %zu package(s)).\n",
                 notes, (long long)tx_id, step_count);
        send_resp(cfd, 0, msg);
        break;
    }
    case PKGD_CMD_CHECK_UPDATE:
        if (pkgd_solve_check_update(db, as_json, &text, err, sizeof(err)) == 0) {
            send_resp(cfd, 0, text ? text : "");
        } else {
            char msg[600];
            snprintf(msg, sizeof(msg), "check-update failed: %s\n", err);
            send_resp(cfd, -1, msg);
        }
        free(text);
        break;
    case PKGD_CMD_HISTORY_INFO: {
        int64_t tx_id = strtoll(arg, NULL, 10);
        if (tx_id <= 0) {
            send_resp(cfd, -1, "invalid transaction id\n");
            break;
        }
        int rc = pkgd_db_format_history_info(db, tx_id, &text);
        send_resp(cfd, rc == 0 ? 0 : -1, text ? text : "history info failed\n");
        free(text);
        break;
    }
    case PKGD_CMD_CLEAN:
        if (pkgd_clean_cache(db, (req.flags & PKGD_REQ_FLAG_ALL) != 0, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "clean failed\n");
        free(text);
        break;
    default:
        send_resp(cfd, -1, "unknown command\n");
        break;
    }
    if (ro_db) pkgd_db_close(ro_db);
    if (locked_rw) pthread_mutex_unlock(&g_db_mutex);
    free(payload);
}

typedef struct {
    sqlite3* rw_db;
    int cfd;
} ClientWorkerArg;

static void* client_worker_main(void* arg) {
    ClientWorkerArg* w = (ClientWorkerArg*)arg;
    sqlite3* rw_db = w->rw_db;
    int cfd = w->cfd;
    free(w);
    handle_client(rw_db, cfd, 1);
    close(cfd);
    pthread_mutex_lock(&g_worker_mutex);
    g_active_workers--;
    pthread_mutex_unlock(&g_worker_mutex);
    return NULL;
}

int main(void) {
    char err[256] = {0};
    sqlite3* db = NULL;
    if (pkgd_db_open(&db, err, sizeof(err)) != 0) {
        fprintf(stderr, "pkgd: db open failed: %s\n", err);
        return 1;
    }
    if (pkgd_recover_incomplete(db, err, sizeof(err)) != 0) {
        fprintf(stderr, "pkgd: recovery warning: %s\n", err);
    }
    (void)pkgd_db_seed_base_packages(db);

    (void)chmod("/var/lib/pkg", 0700);
    unlink(PKGD_SOCK_PATH);
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        fprintf(stderr, "pkgd: socket failed: %s\n", strerror(errno));
        pkgd_db_close(db);
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PKGD_SOCK_PATH);
    mode_t old_um = umask(0077);
    int bind_rc = bind(srv, (struct sockaddr*)&addr, sizeof(addr));
    umask(old_um);
    if (bind_rc != 0) {
        fprintf(stderr, "pkgd: bind(%s) failed: %s\n", PKGD_SOCK_PATH, strerror(errno));
        close(srv);
        pkgd_db_close(db);
        return 1;
    }
    (void)chmod(PKGD_SOCK_PATH, 0600);
    if (listen(srv, 16) != 0) {
        fprintf(stderr, "pkgd: listen failed: %s\n", strerror(errno));
        close(srv);
        pkgd_db_close(db);
        return 1;
    }

    int wal_concurrent = pkgd_db_is_wal_mode();
    fprintf(stderr, "pkgd: ready on %s\n", PKGD_SOCK_PATH);
    notify_initd_ready();

    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (wal_concurrent) {
            int spawn_slot = 0;
            pthread_mutex_lock(&g_worker_mutex);
            if (g_active_workers < PKGD_MAX_WORKERS) {
                g_active_workers++;
                spawn_slot = 1;
            }
            pthread_mutex_unlock(&g_worker_mutex);
            if (spawn_slot) {
                ClientWorkerArg* warg = malloc(sizeof(ClientWorkerArg));
                if (warg) {
                    warg->rw_db = db;
                    warg->cfd = cfd;
                    pthread_attr_t attr;
                    pthread_attr_init(&attr);
                    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
                    pthread_attr_setstacksize(&attr, 262144U);
                    pthread_t tid;
                    if (pthread_create(&tid, &attr, client_worker_main, warg) == 0) {
                        pthread_attr_destroy(&attr);
                        continue;
                    }
                    pthread_attr_destroy(&attr);
                    free(warg);
                }
                pthread_mutex_lock(&g_worker_mutex);
                g_active_workers--;
                pthread_mutex_unlock(&g_worker_mutex);
            }
        }
        handle_client(db, cfd, wal_concurrent);
        close(cfd);
    }

    close(srv);
    pkgd_db_close(db);
    return 0;
}
