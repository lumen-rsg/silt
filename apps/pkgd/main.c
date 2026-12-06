#include "pkgd_internal.h"

#include <errno.h>
#include "libneva.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define INITD_CONTROL_READY 1U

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

static int read_exact(int fd, void* buf, size_t len) {
    uint8_t* p = buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, p + got, len - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_exact(int fd, const void* buf, size_t len) {
    const uint8_t* p = buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, p + sent, len - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static void send_resp(int fd, int32_t status, const char* text) {
    const char* body = text ? text : "";
    uint32_t blen = (uint32_t)strlen(body);
    PkgdRespHeader resp = {
        .magic = PKGD_PROTO_MAGIC,
        .status = status,
        .flags = 0,
        .payload_len = blen,
    };
    if (write_exact(fd, &resp, sizeof(resp)) == 0 && blen > 0) {
        (void)write_exact(fd, body, blen);
    }
}

static uint32_t read_u32_le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void handle_install_or_upgrade(sqlite3* db,
                                      int fd,
                                      bool is_upgrade,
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
    char err[512] = {0};
    for (uint32_t i = 0; i < count; i++) {
        if (off + 4 > payload_len) {
            for (uint32_t j = 0; j < i; j++) pkg_package_free(&pkgs[j]);
            free(pkgs);
            send_resp(fd, -1, "truncated package stream\n");
            return;
        }
        uint32_t blen = read_u32_le(payload + off);
        off += 4;
        if (off + blen > payload_len) {
            for (uint32_t j = 0; j < i; j++) pkg_package_free(&pkgs[j]);
            free(pkgs);
            send_resp(fd, -1, "truncated package blob\n");
            return;
        }
        if (spkg_load_and_verify(payload + off, blen, PKGD_KEYS_PATH, &pkgs[i], err, sizeof(err)) != 0) {
            for (uint32_t j = 0; j < i; j++) pkg_package_free(&pkgs[j]);
            free(pkgs);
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
        char msg[600];
        snprintf(msg, sizeof(msg), "solve failed: %s\n", err);
        send_resp(fd, -1, msg);
        return;
    }

    int64_t tx_id = 0;
    if (pkgd_execute_tx(db, is_upgrade ? "upgrade" : "install", steps, step_count, &tx_id, err, sizeof(err)) != 0) {
        pkgd_steps_free(steps, step_count);
        for (uint32_t i = 0; i < count; i++) pkg_package_free(&pkgs[i]);
        free(pkgs);
        char msg[600];
        snprintf(msg, sizeof(msg), "transaction failed: %s\n", err);
        send_resp(fd, -1, msg);
        return;
    }

    char out[512];
    snprintf(out, sizeof(out), "Transaction %lld committed (%zu package(s)).\n", (long long)tx_id, step_count);
    pkgd_steps_free(steps, step_count);
    for (uint32_t i = 0; i < count; i++) pkg_package_free(&pkgs[i]);
    free(pkgs);
    send_resp(fd, 0, out);
}

static void handle_client(sqlite3* db, int cfd) {
    PkgdReqHeader req;
    if (read_exact(cfd, &req, sizeof(req)) != 0) return;
    if (req.magic != PKGD_PROTO_MAGIC) {
        send_resp(cfd, -1, "invalid protocol magic\n");
        return;
    }
    if (req.payload_len > 16U * 1024U * 1024U) {
        send_resp(cfd, -1, "request too large\n");
        return;
    }
    uint8_t* payload = NULL;
    if (req.payload_len > 0) {
        payload = malloc(req.payload_len + 1);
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

    char* text = NULL;
    char err[512] = {0};
    switch (req.cmd) {
    case PKGD_CMD_INSTALL_LOCAL:
        handle_install_or_upgrade(db, cfd, false, payload, req.payload_len);
        break;
    case PKGD_CMD_UPGRADE_LOCAL:
        handle_install_or_upgrade(db, cfd, true, payload, req.payload_len);
        break;
    case PKGD_CMD_REMOVE: {
        PkgdTxStep* steps = NULL;
        size_t step_count = 0;
        if (pkgd_solve_remove(db, arg, &steps, &step_count, err, sizeof(err)) != 0) {
            char msg[600];
            snprintf(msg, sizeof(msg), "%s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        int64_t tx_id = 0;
        if (pkgd_execute_tx(db, "remove", steps, step_count, &tx_id, err, sizeof(err)) != 0) {
            pkgd_steps_free(steps, step_count);
            char msg[600];
            snprintf(msg, sizeof(msg), "remove failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        pkgd_steps_free(steps, step_count);
        char msg[256];
        snprintf(msg, sizeof(msg), "Transaction %lld committed (removed %s).\n", (long long)tx_id, arg);
        send_resp(cfd, 0, msg);
        break;
    }
    case PKGD_CMD_LIST:
        if (pkgd_db_format_list(db, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "list failed\n");
        free(text);
        break;
    case PKGD_CMD_INFO: {
        int rc = pkgd_db_format_info(db, arg, &text);
        send_resp(cfd, rc == 0 ? 0 : -1, text ? text : "info failed\n");
        free(text);
        break;
    }
    case PKGD_CMD_SEARCH:
        if (pkgd_db_format_search(db, arg, &text) == 0) send_resp(cfd, 0, text);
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
        if (pkgd_db_format_history(db, &text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "history failed\n");
        free(text);
        break;
    case PKGD_CMD_HISTORY_UNDO: {
        int64_t tx_id = strtoll(arg, NULL, 10);
        if (tx_id <= 0) {
            send_resp(cfd, -1, "invalid transaction id\n");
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
        if (pkgd_repo_format_list(db, &text) == 0) send_resp(cfd, 0, text);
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
        if (copy[0] == '\0' || sp[0] == '\0' || pkgd_db_repo_add(db, copy, sp) != 0) {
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
        char* names_buf = strdup(arg);
        char** names = NULL;
        size_t name_count = 0;
        if (names_buf) {
            char* line = names_buf;
            while (*line) {
                char* nl = strchr(line, '\n');
                if (nl) *nl++ = '\0';
                if (line[0] != '\0') {
                    names = realloc(names, (name_count + 1) * sizeof(char*));
                    names[name_count++] = line;
                }
                if (!nl) break;
                line = nl;
            }
        }
        if (!is_upgrade && name_count == 0) {
            free(names);
            free(names_buf);
            send_resp(cfd, -1, "no package names specified\n");
            break;
        }
        PkgCachedEntry* cached = NULL;
        size_t cached_count = 0;
        if (pkgd_db_load_repo_cache(db, &cached, &cached_count) != 0 || cached_count == 0) {
            pkgd_cached_entries_free(cached, cached_count);
            free(names);
            free(names_buf);
            send_resp(cfd, -1, "repository cache is empty; run 'pkg update' first\n");
            break;
        }
        PkgdTxStep* steps = NULL;
        size_t step_count = 0;
        const PkgCachedEntry** sources = NULL;
        if (pkgd_solve_remote(db, cached, cached_count, names, name_count, is_upgrade,
                              &steps, &step_count, &sources, err, sizeof(err)) != 0) {
            pkgd_cached_entries_free(cached, cached_count);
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
            free(sources);
            pkgd_cached_entries_free(cached, cached_count);
            send_resp(cfd, 0, "Nothing to do.\n");
            break;
        }
        int dl_ok = 1;
        for (size_t i = 0; i < step_count; i++) {
            if (sources[i]) {
                steps[i].new_pkg = calloc(1, sizeof(PkgPackage));
                if (!steps[i].new_pkg ||
                    pkgd_download_and_verify_spkg(sources[i], steps[i].new_pkg, err, sizeof(err)) != 0) {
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
        if (!dl_ok) {
            for (size_t i = 0; i < step_count; i++) {
                if (steps[i].new_pkg) {
                    pkg_package_free(steps[i].new_pkg);
                    free(steps[i].new_pkg);
                }
            }
            pkgd_steps_free(steps, step_count);
            free(sources);
            pkgd_cached_entries_free(cached, cached_count);
            char msg[600];
            snprintf(msg, sizeof(msg), "download/verify failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        int64_t tx_id = 0;
        int txrc = pkgd_execute_tx(db, is_upgrade ? "upgrade" : "install", steps, step_count, &tx_id, err, sizeof(err));
        for (size_t i = 0; i < step_count; i++) {
            if (steps[i].new_pkg) {
                pkg_package_free(steps[i].new_pkg);
                free(steps[i].new_pkg);
            }
        }
        pkgd_steps_free(steps, step_count);
        free(sources);
        pkgd_cached_entries_free(cached, cached_count);
        if (txrc != 0) {
            char msg[600];
            snprintf(msg, sizeof(msg), "transaction failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        char msg[256];
        snprintf(msg, sizeof(msg), "Transaction %lld committed (%zu package(s)).\n", (long long)tx_id, step_count);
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
            send_resp(cfd, 0, "Nothing to autoremove.\n");
            break;
        }
        int64_t tx_id = 0;
        if (pkgd_execute_tx(db, "autoremove", steps, step_count, &tx_id, err, sizeof(err)) != 0) {
            pkgd_steps_free(steps, step_count);
            char msg[600];
            snprintf(msg, sizeof(msg), "autoremove failed: %s\n", err);
            send_resp(cfd, -1, msg);
            break;
        }
        pkgd_steps_free(steps, step_count);
        char msg[256];
        snprintf(msg, sizeof(msg), "Transaction %lld committed (autoremoved %zu package(s)).\n",
                 (long long)tx_id, step_count);
        send_resp(cfd, 0, msg);
        break;
    }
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
        if (pkgd_clean_cache(&text) == 0) send_resp(cfd, 0, text);
        else send_resp(cfd, -1, "clean failed\n");
        free(text);
        break;
    default:
        send_resp(cfd, -1, "unknown command\n");
        break;
    }
    free(payload);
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
    if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "pkgd: bind(%s) failed: %s\n", PKGD_SOCK_PATH, strerror(errno));
        close(srv);
        pkgd_db_close(db);
        return 1;
    }
    if (listen(srv, 16) != 0) {
        fprintf(stderr, "pkgd: listen failed: %s\n", strerror(errno));
        close(srv);
        pkgd_db_close(db);
        return 1;
    }

    fprintf(stderr, "pkgd: ready on %s\n", PKGD_SOCK_PATH);
    notify_initd_ready();

    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        handle_client(db, cfd);
        close(cfd);
    }

    close(srv);
    pkgd_db_close(db);
    return 0;
}
