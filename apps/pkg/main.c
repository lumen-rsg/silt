#include "spkg.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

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

static void write_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint8_t* read_file_bytes(const char* path, size_t* out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return NULL;
    }
    size_t cap = (size_t)st.st_size;
    uint8_t* buf = malloc(cap > 0 ? cap : 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t off = 0;
    while (off < cap) {
        ssize_t r = read(fd, buf + off, cap - off);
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
    *out_len = off;
    return buf;
}

static int send_pkgd_request(uint32_t cmd, const void* payload, uint32_t payload_len) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "pkg: socket failed: %s\n", strerror(errno));
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", PKGD_SOCK_PATH);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "pkg: cannot connect to %s: %s\n", PKGD_SOCK_PATH, strerror(errno));
        close(fd);
        return 1;
    }

    PkgdReqHeader req = {
        .magic = PKGD_PROTO_MAGIC,
        .cmd = cmd,
        .flags = 0,
        .payload_len = payload_len,
    };
    if (write_exact(fd, &req, sizeof(req)) != 0 ||
        (payload_len > 0 && write_exact(fd, payload, payload_len) != 0)) {
        fprintf(stderr, "pkg: write failed\n");
        close(fd);
        return 1;
    }

    PkgdRespHeader resp;
    if (read_exact(fd, &resp, sizeof(resp)) != 0 || resp.magic != PKGD_PROTO_MAGIC) {
        fprintf(stderr, "pkg: invalid response from pkgd\n");
        close(fd);
        return 1;
    }
    if (resp.payload_len > 0) {
        char* body = malloc(resp.payload_len + 1);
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
        FILE* out = (resp.status == 0) ? stdout : stderr;
        fputs(body, out);
        free(body);
    }
    close(fd);
    return resp.status == 0 ? 0 : 1;
}

static int do_spkg_cmd(uint32_t cmd, int count, char** paths) {
    if (count <= 0) {
        fprintf(stderr, "pkg: expected at least one .spkg path\n");
        return 1;
    }
    size_t total = 4;
    uint8_t** blobs = calloc((size_t)count, sizeof(uint8_t*));
    size_t* lens = calloc((size_t)count, sizeof(size_t));
    if (!blobs || !lens) return 1;

    for (int i = 0; i < count; i++) {
        blobs[i] = read_file_bytes(paths[i], &lens[i]);
        if (!blobs[i]) {
            fprintf(stderr, "pkg: cannot read %s: %s\n", paths[i], strerror(errno));
            for (int j = 0; j < i; j++) free(blobs[j]);
            free(blobs);
            free(lens);
            return 1;
        }
        total += 4 + lens[i];
    }

    uint8_t* payload = malloc(total);
    if (!payload) {
        for (int i = 0; i < count; i++) free(blobs[i]);
        free(blobs);
        free(lens);
        return 1;
    }
    write_u32_le(payload, (uint32_t)count);
    size_t off = 4;
    for (int i = 0; i < count; i++) {
        write_u32_le(payload + off, (uint32_t)lens[i]);
        off += 4;
        memcpy(payload + off, blobs[i], lens[i]);
        off += lens[i];
        free(blobs[i]);
    }
    free(blobs);
    free(lens);

    int rc = send_pkgd_request(cmd, payload, (uint32_t)total);
    free(payload);
    return rc;
}

static int is_local_spkg_arg(const char* arg) {
    size_t len = strlen(arg);
    if (len >= 5 && strcmp(arg + len - 5, ".spkg") == 0) return 1;
    return access(arg, R_OK) == 0;
}

static int do_remote_names_cmd(uint32_t cmd, int count, char** names) {
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        total += strlen(names[i]) + 1;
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
    int rc = send_pkgd_request(cmd, payload, (uint32_t)off);
    free(payload);
    return rc;
}

static void usage(void) {
    fprintf(stderr,
            "Usage: pkg <command> [args...]\n"
            "  update\n"
            "  repo list | add <name> <url> | remove <name>\n"
            "  install <pkg-or-file.spkg> [...]\n"
            "  upgrade [<pkg-or-file.spkg> ...]\n"
            "  remove <name>\n"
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
    if (argc < 2) {
        usage();
        return 1;
    }
    const char* cmd = argv[1];
    if (strcmp(cmd, "update") == 0) {
        return send_pkgd_request(PKGD_CMD_UPDATE, NULL, 0);
    }
    if (strcmp(cmd, "repo") == 0) {
        if (argc == 3 && strcmp(argv[2], "list") == 0) {
            return send_pkgd_request(PKGD_CMD_REPO_LIST, NULL, 0);
        }
        if (argc == 5 && strcmp(argv[2], "add") == 0) {
            size_t len = strlen(argv[3]) + 1 + strlen(argv[4]) + 1;
            char* buf = malloc(len);
            if (!buf) return 1;
            snprintf(buf, len, "%s %s", argv[3], argv[4]);
            int rc = send_pkgd_request(PKGD_CMD_REPO_ADD, buf, (uint32_t)strlen(buf));
            free(buf);
            return rc;
        }
        if (argc == 4 && strcmp(argv[2], "remove") == 0) {
            return send_pkgd_request(PKGD_CMD_REPO_REMOVE, argv[3], (uint32_t)strlen(argv[3]));
        }
        usage();
        return 1;
    }
    if (strcmp(cmd, "install") == 0) {
        if (argc < 3) { usage(); return 1; }
        if (is_local_spkg_arg(argv[2])) {
            return do_spkg_cmd(PKGD_CMD_INSTALL_LOCAL, argc - 2, argv + 2);
        }
        return do_remote_names_cmd(PKGD_CMD_INSTALL_REMOTE, argc - 2, argv + 2);
    }
    if (strcmp(cmd, "upgrade") == 0) {
        if (argc == 2) {
            return send_pkgd_request(PKGD_CMD_UPGRADE_REMOTE, NULL, 0);
        }
        if (is_local_spkg_arg(argv[2])) {
            return do_spkg_cmd(PKGD_CMD_UPGRADE_LOCAL, argc - 2, argv + 2);
        }
        return do_remote_names_cmd(PKGD_CMD_UPGRADE_REMOTE, argc - 2, argv + 2);
    }
    if (strcmp(cmd, "remove") == 0) {
        if (argc != 3) { usage(); return 1; }
        return send_pkgd_request(PKGD_CMD_REMOVE, argv[2], (uint32_t)strlen(argv[2]));
    }
    if (strcmp(cmd, "autoremove") == 0) {
        return send_pkgd_request(PKGD_CMD_AUTOREMOVE, NULL, 0);
    }
    if (strcmp(cmd, "clean") == 0) {
        return send_pkgd_request(PKGD_CMD_CLEAN, NULL, 0);
    }
    if (strcmp(cmd, "list") == 0) {
        return send_pkgd_request(PKGD_CMD_LIST, NULL, 0);
    }
    if (strcmp(cmd, "info") == 0) {
        if (argc != 3) { usage(); return 1; }
        return send_pkgd_request(PKGD_CMD_INFO, argv[2], (uint32_t)strlen(argv[2]));
    }
    if (strcmp(cmd, "search") == 0) {
        if (argc != 3) { usage(); return 1; }
        return send_pkgd_request(PKGD_CMD_SEARCH, argv[2], (uint32_t)strlen(argv[2]));
    }
    if (strcmp(cmd, "provides") == 0) {
        if (argc != 3) { usage(); return 1; }
        return send_pkgd_request(PKGD_CMD_PROVIDES, argv[2], (uint32_t)strlen(argv[2]));
    }
    if (strcmp(cmd, "verify") == 0) {
        const char* target = (argc >= 3) ? argv[2] : "";
        return send_pkgd_request(PKGD_CMD_VERIFY, target, (uint32_t)strlen(target));
    }
    if (strcmp(cmd, "history") == 0) {
        if (argc == 2) {
            return send_pkgd_request(PKGD_CMD_HISTORY, NULL, 0);
        }
        if (argc == 4 && strcmp(argv[2], "undo") == 0) {
            return send_pkgd_request(PKGD_CMD_HISTORY_UNDO, argv[3], (uint32_t)strlen(argv[3]));
        }
        if (argc == 4 && strcmp(argv[2], "info") == 0) {
            return send_pkgd_request(PKGD_CMD_HISTORY_INFO, argv[3], (uint32_t)strlen(argv[3]));
        }
        usage();
        return 1;
    }
    usage();
    return 1;
}
