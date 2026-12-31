#include "spkg.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PKG_MAX_RESP_PAYLOAD (16U * 1024U * 1024U)
#define PKG_MAX_REQ_PAYLOAD  (16U * 1024U * 1024U)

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
        if (w == 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

static void write_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static int read_fd_exact(int fd, uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, buf + off, len - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

static int send_pkgd_request_ex(uint32_t cmd,
                                uint32_t flags,
                                const void* payload,
                                uint32_t payload_len,
                                uint32_t* out_resp_flags) {
    if (out_resp_flags) *out_resp_flags = 0;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PKGD_SOCK_PATH);

    /* pkgd.service may still be initializing right after boot (Wants=);
     * briefly retry ENOENT/ECONNREFUSED, but NEVER retry EACCES/EPERM. */
    int fd = -1;
    int last_err = 0;
    for (int attempt = 0; attempt < 60; attempt++) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            fprintf(stderr, "pkg: socket failed: %s\n", strerror(errno));
            return 1;
        }
        if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            break;
        }
        last_err = errno;
        close(fd);
        fd = -1;
        if ((last_err != ENOENT && last_err != ECONNREFUSED) || attempt + 1 >= 60) {
            fprintf(stderr, "pkg: cannot connect to %s: %s\n", PKGD_SOCK_PATH, strerror(last_err));
            return 1;
        }
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 50L * 1000L * 1000L};
        (void)nanosleep(&ts, NULL);
    }

    PkgdReqHeader req = {
        .magic = PKGD_PROTO_MAGIC,
        .cmd = cmd,
        .flags = flags,
        .payload_len = payload_len,
    };
    if (write_exact(fd, &req, sizeof(req)) != 0 ||
        (payload_len > 0 && write_exact(fd, payload, payload_len) != 0)) {
        fprintf(stderr, "pkg: write failed\n");
        close(fd);
        return 1;
    }

    for (;;) {
        PkgdRespHeader resp;
        if (read_exact(fd, &resp, sizeof(resp)) != 0 || resp.magic != PKGD_PROTO_MAGIC) {
            fprintf(stderr, "pkg: invalid response from pkgd\n");
            close(fd);
            return 1;
        }
        char* body = NULL;
        if (resp.payload_len > PKG_MAX_RESP_PAYLOAD) {
            fprintf(stderr, "pkg: response payload too large (%u bytes)\n", resp.payload_len);
            close(fd);
            return 1;
        }
        if (resp.payload_len > 0) {
            body = malloc((size_t)resp.payload_len + 1U);
            if (!body) {
                close(fd);
                return 1;
            }
            if (read_exact(fd, body, resp.payload_len) != 0) {
                free(body);
                close(fd);
                return 1;
            }
            body[resp.payload_len] = '\0';
        }
        if ((resp.flags & PKGD_RESP_FLAG_PROGRESS) != 0) {
            if (body) {
                fputs(body, stderr);
                fflush(stderr);
                free(body);
            }
            continue;
        }
        if (body) {
            FILE* out = (resp.status == 0) ? stdout : stderr;
            fputs(body, out);
            free(body);
        }
        if (out_resp_flags) *out_resp_flags = resp.flags;
        close(fd);
        return resp.status == 0 ? 0 : 1;
    }
}

static int send_pkgd_request(uint32_t cmd, uint32_t flags, const void* payload, uint32_t payload_len) {
    return send_pkgd_request_ex(cmd, flags, payload, payload_len, NULL);
}

static int confirm_and_run(uint32_t cmd,
                           uint32_t req_flags,
                           int auto_yes,
                           const void* payload,
                           uint32_t payload_len) {
    if ((req_flags & PKGD_REQ_FLAG_DRY_RUN) != 0) {
        return send_pkgd_request(cmd, req_flags, payload, payload_len);
    }
    if (auto_yes) {
        return send_pkgd_request(cmd, req_flags, payload, payload_len);
    }

    uint32_t rflags = 0;
    int rc = send_pkgd_request_ex(cmd, PKGD_REQ_FLAG_DRY_RUN | PKGD_REQ_FLAG_PREVIEW,
                                  payload, payload_len, &rflags);
    if (rc != 0) return rc;
    if ((rflags & PKGD_RESP_FLAG_NOOP) != 0) return 0;

    printf("Proceed with transaction? [y/N] ");
    fflush(stdout);
    char ans[64];
    if (!fgets(ans, sizeof(ans), stdin)) {
        printf("Transaction aborted.\n");
        return 1;
    }
    char* p = ans;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
        p[--len] = '\0';
    }
    if (!(strcmp(p, "y") == 0 || strcmp(p, "Y") == 0 ||
          strcmp(p, "yes") == 0 || strcmp(p, "YES") == 0 || strcmp(p, "Yes") == 0)) {
        printf("Transaction aborted.\n");
        return 1;
    }
    return send_pkgd_request(cmd, req_flags, payload, payload_len);
}

static int do_spkg_cmd(uint32_t cmd, uint32_t req_flags, int auto_yes, int count, char** paths) {
    if (count <= 0) {
        fprintf(stderr, "pkg: expected at least one .spkg path\n");
        return 1;
    }
    /* Single-buffer pack: open + fstat all inputs first so we read directly into
     * payload without holding a second copy in blobs[]. */
    int* fds = malloc((size_t)count * sizeof(int));
    size_t* lens = calloc((size_t)count, sizeof(size_t));
    if (!fds || !lens) {
        free(fds);
        free(lens);
        return 1;
    }
    for (int i = 0; i < count; i++) fds[i] = -1;

    size_t total = 4;
    for (int i = 0; i < count; i++) {
        fds[i] = open(paths[i], O_RDONLY);
        if (fds[i] < 0) {
            fprintf(stderr, "pkg: cannot read %s: %s\n", paths[i], strerror(errno));
            for (int j = 0; j < i; j++) close(fds[j]);
            free(fds);
            free(lens);
            return 1;
        }
        struct stat st;
        if (fstat(fds[i], &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
            (uint64_t)st.st_size > PKG_MAX_REQ_PAYLOAD) {
            int err = (st.st_size >= 0 && (uint64_t)st.st_size > PKG_MAX_REQ_PAYLOAD) ? EFBIG : EINVAL;
            fprintf(stderr, "pkg: cannot read %s: %s\n", paths[i], strerror(err));
            for (int j = 0; j <= i; j++) close(fds[j]);
            free(fds);
            free(lens);
            return 1;
        }
        lens[i] = (size_t)st.st_size;
        if (lens[i] > UINT32_MAX - 4U ||
            total > (size_t)UINT32_MAX - 4U - lens[i] ||
            total + 4U + lens[i] > PKG_MAX_REQ_PAYLOAD) {
            fprintf(stderr, "pkg: combined package payload exceeds limit\n");
            for (int j = 0; j <= i; j++) close(fds[j]);
            free(fds);
            free(lens);
            return 1;
        }
        total += 4U + lens[i];
    }

    uint8_t* payload = malloc(total);
    if (!payload) {
        for (int i = 0; i < count; i++) close(fds[i]);
        free(fds);
        free(lens);
        return 1;
    }
    write_u32_le(payload, (uint32_t)count);
    size_t off = 4;
    for (int i = 0; i < count; i++) {
        write_u32_le(payload + off, (uint32_t)lens[i]);
        off += 4;
        if (lens[i] > 0 && read_fd_exact(fds[i], payload + off, lens[i]) != 0) {
            fprintf(stderr, "pkg: cannot read %s: %s\n", paths[i], strerror(errno ? errno : EIO));
            for (int j = i; j < count; j++) close(fds[j]);
            free(fds);
            free(lens);
            free(payload);
            return 1;
        }
        close(fds[i]);
        fds[i] = -1;
        off += lens[i];
    }
    free(fds);
    free(lens);

    int rc = confirm_and_run(cmd, req_flags, auto_yes, payload, (uint32_t)total);
    free(payload);
    return rc;
}

static int is_local_spkg_arg(const char* arg) {
    size_t len = strlen(arg);
    if (len >= 5 && strcmp(arg + len - 5, ".spkg") == 0) return 1;
    return access(arg, R_OK) == 0;
}

static int do_remote_names_cmd(uint32_t cmd, uint32_t req_flags, int auto_yes, int count, char** names) {
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        size_t nlen = strlen(names[i]);
        if (nlen >= PKG_MAX_REQ_PAYLOAD || total > PKG_MAX_REQ_PAYLOAD - nlen - 1U) {
            fprintf(stderr, "pkg: argument list too large\n");
            return 1;
        }
        total += nlen + 1U;
    }
    char* payload = malloc(total > 0 ? total : 1);
    if (!payload) return 1;
    size_t off = 0;
    for (int i = 0; i < count; i++) {
        size_t nlen = strlen(names[i]);
        memcpy(payload + off, names[i], nlen);
        off += nlen;
        payload[off++] = '\n';
    }
    int rc = confirm_and_run(cmd, req_flags, auto_yes, payload, (uint32_t)off);
    free(payload);
    return rc;
}

static void usage(void) {
    fprintf(stderr,
            "Usage: pkg [options] <command> [args...]\n"
            "Options:\n"
            "  -y, --yes       Skip interactive transaction confirmation\n"
            "  -n, --dry-run   Preview transaction without making changes\n"
            "  --json          Emit machine-readable JSON output\n"
            "  --all           For 'clean': also prune all saved undo backups\n"
            "Commands:\n"
            "  update\n"
            "  check-update\n"
            "  repo list | add <name> <url> | remove <name>\n"
            "  install <pkg-or-file.spkg> [...]\n"
            "  upgrade [<pkg-or-file.spkg> ...]\n"
            "  remove <name> [...]\n"
            "  autoremove\n"
            "  clean\n"
            "  list\n"
            "  info <name>\n"
            "  search <query>\n"
            "  provides <path>\n"
            "  verify [<name>]\n"
            "  history [info <tx_id> | undo <tx_id>]\n");
}

int main(int argc, char** argv) {
    uint32_t req_flags = 0;
    int auto_yes = 0;
    char** args = calloc((size_t)(argc + 1), sizeof(char*));
    if (!args) return 1;
    int nargs = 0;
    int end_opts = 0;
    for (int i = 1; i < argc; i++) {
        if (!end_opts && strcmp(argv[i], "--") == 0) {
            end_opts = 1;
            continue;
        }
        if (!end_opts && (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--yes") == 0)) {
            auto_yes = 1;
            continue;
        }
        if (!end_opts && (strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--dry-run") == 0)) {
            req_flags |= PKGD_REQ_FLAG_DRY_RUN;
            continue;
        }
        if (!end_opts && strcmp(argv[i], "--json") == 0) {
            req_flags |= PKGD_REQ_FLAG_JSON;
            continue;
        }
        if (!end_opts && strcmp(argv[i], "--all") == 0) {
            req_flags |= PKGD_REQ_FLAG_ALL;
            continue;
        }
        args[nargs++] = argv[i];
    }

    int rc = 1;
    if (nargs < 1) {
        usage();
        free(args);
        return 1;
    }
    const char* cmd = args[0];
    if (strcmp(cmd, "update") == 0) {
        rc = send_pkgd_request(PKGD_CMD_UPDATE, req_flags, NULL, 0);
    } else if (strcmp(cmd, "check-update") == 0 || strcmp(cmd, "outdated") == 0) {
        rc = send_pkgd_request(PKGD_CMD_CHECK_UPDATE, req_flags, NULL, 0);
    } else if (strcmp(cmd, "repo") == 0) {
        if (nargs == 2 && strcmp(args[1], "list") == 0) {
            rc = send_pkgd_request(PKGD_CMD_REPO_LIST, req_flags, NULL, 0);
        } else if (nargs == 4 && strcmp(args[1], "add") == 0) {
            size_t len = strlen(args[2]) + 1 + strlen(args[3]) + 1;
            char* buf = malloc(len);
            if (!buf) { free(args); return 1; }
            snprintf(buf, len, "%s %s", args[2], args[3]);
            rc = send_pkgd_request(PKGD_CMD_REPO_ADD, req_flags, buf, (uint32_t)strlen(buf));
            free(buf);
        } else if (nargs == 3 && strcmp(args[1], "remove") == 0) {
            rc = send_pkgd_request(PKGD_CMD_REPO_REMOVE, req_flags, args[2], (uint32_t)strlen(args[2]));
        } else {
            usage();
        }
    } else if (strcmp(cmd, "install") == 0) {
        if (nargs < 2) { usage(); }
        else if (is_local_spkg_arg(args[1])) {
            rc = do_spkg_cmd(PKGD_CMD_INSTALL_LOCAL, req_flags, auto_yes, nargs - 1, args + 1);
        } else {
            rc = do_remote_names_cmd(PKGD_CMD_INSTALL_REMOTE, req_flags, auto_yes, nargs - 1, args + 1);
        }
    } else if (strcmp(cmd, "upgrade") == 0) {
        if (nargs == 1) {
            rc = confirm_and_run(PKGD_CMD_UPGRADE_REMOTE, req_flags, auto_yes, NULL, 0);
        } else if (is_local_spkg_arg(args[1])) {
            rc = do_spkg_cmd(PKGD_CMD_UPGRADE_LOCAL, req_flags, auto_yes, nargs - 1, args + 1);
        } else {
            rc = do_remote_names_cmd(PKGD_CMD_UPGRADE_REMOTE, req_flags, auto_yes, nargs - 1, args + 1);
        }
    } else if (strcmp(cmd, "remove") == 0) {
        if (nargs < 2) { usage(); }
        else {
            rc = do_remote_names_cmd(PKGD_CMD_REMOVE, req_flags, auto_yes, nargs - 1, args + 1);
        }
    } else if (strcmp(cmd, "autoremove") == 0) {
        rc = confirm_and_run(PKGD_CMD_AUTOREMOVE, req_flags, auto_yes, NULL, 0);
    } else if (strcmp(cmd, "clean") == 0) {
        rc = send_pkgd_request(PKGD_CMD_CLEAN, req_flags, NULL, 0);
    } else if (strcmp(cmd, "list") == 0) {
        rc = send_pkgd_request(PKGD_CMD_LIST, req_flags, NULL, 0);
    } else if (strcmp(cmd, "info") == 0) {
        if (nargs != 2) { usage(); }
        else rc = send_pkgd_request(PKGD_CMD_INFO, req_flags, args[1], (uint32_t)strlen(args[1]));
    } else if (strcmp(cmd, "search") == 0) {
        if (nargs != 2) { usage(); }
        else rc = send_pkgd_request(PKGD_CMD_SEARCH, req_flags, args[1], (uint32_t)strlen(args[1]));
    } else if (strcmp(cmd, "provides") == 0) {
        if (nargs != 2) { usage(); }
        else rc = send_pkgd_request(PKGD_CMD_PROVIDES, req_flags, args[1], (uint32_t)strlen(args[1]));
    } else if (strcmp(cmd, "verify") == 0) {
        const char* target = (nargs >= 2) ? args[1] : "";
        rc = send_pkgd_request(PKGD_CMD_VERIFY, req_flags, target, (uint32_t)strlen(target));
    } else if (strcmp(cmd, "history") == 0) {
        if (nargs == 1) {
            rc = send_pkgd_request(PKGD_CMD_HISTORY, req_flags, NULL, 0);
        } else if (nargs == 3 && strcmp(args[1], "undo") == 0) {
            rc = confirm_and_run(PKGD_CMD_HISTORY_UNDO, req_flags, auto_yes, args[2], (uint32_t)strlen(args[2]));
        } else if (nargs == 3 && strcmp(args[1], "info") == 0) {
            rc = send_pkgd_request(PKGD_CMD_HISTORY_INFO, req_flags, args[2], (uint32_t)strlen(args[2]));
        } else {
            usage();
        }
    } else {
        usage();
    }
    free(args);
    return rc;
}
