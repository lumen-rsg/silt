// One-shot account-store verifier & filesystem owner/seed initializer.
// Its only filesystem authority is the manifest-derived view supplied by initd.

#include "libneva.h"
#include "filesystem_service.h"

#define INITD_CONTROL_READY 1U
#define PROVISION_BUF_MAX 8192U

// SC-SEC-02: Never auto-unlock root/session with a hardcoded password in
// production builds. Dev/test images that explicitly require a seeded password
// must opt in at build time with -DSILT_DEV_SEED_PASSWORDS=1.
#ifdef SILT_DEV_SEED_PASSWORDS
static const char g_seed_hash[] =
    "$pbkdf2-sha256$10000$73696c74646576303030303030303031"
    "$40ac069d656cb97f50cf856510af91f07a988594ea6a72f6aedb91b48770f2aa";
#endif

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static NevaServiceResult resolve_node(uint32_t root, const char* path,
                                      uint32_t flags, uint32_t rights) {
    size_t slen = strlen(path);
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX] = { 0 };
    if (slen == 0 || slen > NEVA_FS_PATH_MAX) {
        return (NevaServiceResult){ .status = NEVA_STATUS_INVALID_ARGUMENT };
    }
    uint16_t length = (uint16_t)slen;
    NevaFsResolveV1* request = (NevaFsResolveV1*)payload;
    *request = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .path_offset = sizeof(*request),
        .path_length = length,
        .resolve_flags = flags,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*request), path, length);
    return sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*request) + length, NEVA_DEADLINE_INFINITE);
}

static int account_file_present(uint32_t root, const char* path) {
    NevaServiceResult opened = resolve_node(root, path, 0,
                                            HANDLE_RIGHT_METADATA_READ);
    NevaRemoteFileInfoV1 info;
    int valid = opened.status == NEVA_STATUS_OK && opened.handle
        && sys_service_call(
               opened.handle, REMOTE_FILE_RPC_QUERY,
               (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
               NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK
        && info.byte_size != 0;
    if (opened.handle) (void)sys_handle_close(opened.handle);
    return valid;
}

static int ensure_file_meta(uint32_t root, const char* path, uint32_t mode,
                            uint16_t uid, uint16_t gid) {
    NevaServiceResult opened = resolve_node(
        root, path, 0, HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE);
    if (opened.status != NEVA_STATUS_OK || !opened.handle) return -1;
    NevaRemoteFileInfoV1 info = { 0 };
    NevaStatus qst = sys_service_call(
        opened.handle, REMOTE_FILE_RPC_QUERY,
        (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
        NEVA_DEADLINE_INFINITE).status;
    int rc = 0;
    if (qst != NEVA_STATUS_OK) {
        rc = -1;
    } else if (info.uid != uid || info.gid != gid
               || (info.mode & 0777U) != mode) {
        NevaFileMetadataV1 meta = {
            .magic = NEVA_FILE_METADATA_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(meta),
            .fields = NEVA_METADATA_FIELD_MODE | NEVA_METADATA_FIELD_UID
                | NEVA_METADATA_FIELD_GID,
            .mode = mode,
            .expected_change_generation = info.change_generation,
            .owner_uid = uid,
            .owner_gid = gid,
        };
        if (sys_service_call(opened.handle, REMOTE_FILE_RPC_SET_METADATA,
                             (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
                             NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
            rc = -1;
        }
    }
    (void)sys_handle_close(opened.handle);
    return rc;
}

static int ensure_dir(uint32_t root, const char* path, uint32_t mode,
                      uint16_t uid, uint16_t gid) {
    NevaServiceResult opened = resolve_node(
        root, path, NEVA_RESOLVE_FLAG_DIRECTORY,
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
            | HANDLE_RIGHT_METADATA_WRITE);
    if (opened.status == NEVA_STATUS_NOT_FOUND) {
        size_t len = strlen(path);
        const char* last_slash = NULL;
        for (size_t i = 0; i < len; i++) {
            if (path[i] == '/') last_slash = path + i;
        }
        if (!last_slash || last_slash == path || last_slash[1] == '\0') {
            return -1;
        }
        size_t comp_len = strlen(last_slash + 1);
        if (comp_len == 0 || comp_len > NEVA_FS_COMPONENT_MAX) {
            return -1;
        }
        char parent[NEVA_FS_PATH_MAX + 1U];
        size_t plen = (size_t)(last_slash - path);
        if (plen >= sizeof(parent)) return -1;
        memcpy(parent, path, plen);
        parent[plen] = '\0';
        NevaServiceResult pdir = resolve_node(
            root, parent, NEVA_RESOLVE_FLAG_DIRECTORY,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_CREATE
                | HANDLE_RIGHT_METADATA_READ);
        if (pdir.status != NEVA_STATUS_OK || !pdir.handle) return -1;

        int rc = -1;
        NevaDirectoryInfoV1 pinfo = { 0 };
        if (sys_service_call(
                pdir.handle, DIRECTORY_RPC_QUERY,
                (uint64_t)(uintptr_t)&pinfo, 0, 0, sizeof(pinfo),
                NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK) {
            uint16_t llen = (uint16_t)comp_len;
            _Alignas(8) uint8_t mut[sizeof(NevaFsMutationV1)
                        + NEVA_FS_COMPONENT_MAX] = { 0 };
            NevaFsMutationV1* req = (NevaFsMutationV1*)mut;
            *req = (NevaFsMutationV1){
                .magic = NEVA_MUTATION_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(*req),
                .name_offset = sizeof(*req),
                .name_length = llen,
                .kind = NEVA_FS_KIND_DIRECTORY,
                .flags = NEVA_MUTATION_FLAG_SET_OWNER,
                .requested_rights = HANDLE_RIGHT_METADATA_READ,
                .mode = mode,
                .expected_directory_generation =
                    pinfo.directory_generation,
                .owner_uid = uid,
                .owner_gid = gid,
            };
            memcpy(mut + sizeof(*req), last_slash + 1, llen);
            NevaServiceResult created = sys_service_call(
                pdir.handle, DIRECTORY_RPC_CREATE,
                (uint64_t)(uintptr_t)mut, 0, 0,
                sizeof(*req) + llen, NEVA_DEADLINE_INFINITE);
            if (created.handle) (void)sys_handle_close(created.handle);
            if (created.status == NEVA_STATUS_OK
                || created.status == NEVA_STATUS_ALREADY_EXISTS) {
                rc = 0;
            }
        }
        (void)sys_handle_close(pdir.handle);
        return rc;
    }
    if (opened.status != NEVA_STATUS_OK || !opened.handle) return -1;
    NevaDirectoryInfoV1 dinfo = { 0 };
    int rc = 0;
    if (sys_service_call(opened.handle, DIRECTORY_RPC_QUERY,
                         (uint64_t)(uintptr_t)&dinfo, 0, 0, sizeof(dinfo),
                         NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        rc = -1;
    } else if ((dinfo.flags & NEVA_DIRECTORY_INFO_FLAG_HAS_OWNER) == 0
               || dinfo.uid != uid || dinfo.gid != gid
               || (dinfo.mode & 0777U) != mode) {
        NevaFileMetadataV1 meta = {
            .magic = NEVA_FILE_METADATA_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(meta),
            .fields = NEVA_METADATA_FIELD_MODE | NEVA_METADATA_FIELD_UID
                | NEVA_METADATA_FIELD_GID,
            .mode = mode,
            .expected_change_generation = dinfo.directory_generation,
            .owner_uid = uid,
            .owner_gid = gid,
        };
        if (sys_service_call(opened.handle, DIRECTORY_RPC_SET_METADATA,
                             (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
                             NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
            rc = -1;
        }
    }
    (void)sys_handle_close(opened.handle);
    return rc;
}

static int rewrite_account_lines(uint32_t root, const char* path,
                                 int (*transform)(const char* line, size_t len,
                                                  char* out, size_t cap,
                                                  size_t* out_len)) {
    static char src[PROVISION_BUF_MAX];
    static char dst[PROVISION_BUF_MAX];

    NevaServiceResult opened = resolve_node(
        root, path, 0,
        HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
            | HANDLE_RIGHT_METADATA_READ);
    if (opened.status != NEVA_STATUS_OK || !opened.handle) return -1;

    NevaRemoteFileInfoV1 info = { 0 };
    if (sys_service_call(opened.handle, REMOTE_FILE_RPC_QUERY,
                         (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
                         NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK
        || info.magic != NEVA_FILE_INFO_MAGIC || info.byte_size == 0
        || info.byte_size >= sizeof(src)) {
        (void)sys_handle_close(opened.handle);
        return -1;
    }

    uint32_t shm = sys_shm_create(4096U);
    uint8_t* mapping = shm ? (uint8_t*)sys_shm_map(shm) : NULL;
    if (!shm || !mapping || mapping == (void*)-1) {
        if (shm) (void)sys_handle_close(shm);
        (void)sys_handle_close(opened.handle);
        return -1;
    }

    uint64_t off = 0;
    NevaStatus st = NEVA_STATUS_OK;
    while (off < info.byte_size) {
        uint32_t chunk = (uint32_t)(info.byte_size - off > 4096U
                                        ? 4096U : info.byte_size - off);
        uint32_t transfer = sys_handle_dup(
            shm, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (!transfer) {
            st = NEVA_STATUS_NO_MEMORY;
            break;
        }
        NevaFileIoV1 io = {
            .magic = NEVA_FILE_IO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(io),
            .offset = off,
            .data_region_handle = transfer,
            .data_length = chunk,
            .expected_change_generation = info.change_generation,
        };
        st = sys_service_call(opened.handle, REMOTE_FILE_RPC_READ_AT,
                              (uint64_t)(uintptr_t)&io, 0, transfer,
                              sizeof(io), NEVA_DEADLINE_INFINITE).status;
        (void)sys_handle_close(transfer);
        if (st != NEVA_STATUS_OK) break;
        memcpy(src + off, mapping, chunk);
        off += chunk;
    }

    int rc = 0;
    if (st != NEVA_STATUS_OK) {
        rc = -1;
    } else {
        size_t slen = (size_t)info.byte_size;
        size_t pos = 0;
        size_t dpos = 0;
        int changed = 0;
        int overflow = 0;
        while (pos < slen) {
            size_t start = pos;
            while (pos < slen && src[pos] != '\n') pos++;
            int has_nl = pos < slen;
            size_t llen = pos - start;
            if (has_nl) pos++;

            size_t repl_len = 0;
            int mod = transform(src + start, llen, dst + dpos,
                                sizeof(dst) - dpos - (has_nl ? 1U : 0U),
                                &repl_len);
            if (mod < 0) {
                overflow = 1;
                break;
            }
            if (mod > 0) {
                changed = 1;
                dpos += repl_len;
            } else {
                if (dpos + llen + (has_nl ? 1U : 0U) > sizeof(dst)) {
                    overflow = 1;
                    break;
                }
                memcpy(dst + dpos, src + start, llen);
                dpos += llen;
            }
            if (has_nl) dst[dpos++] = '\n';
        }
        if (overflow) {
            rc = -1;
        } else if (changed) {
            NevaStatus wst = NEVA_STATUS_OK;
            uint64_t expected_gen = info.change_generation;
            uint64_t woff = 0;
            while (woff < dpos) {
                uint32_t chunk = (uint32_t)(dpos - woff > 4096U
                                                ? 4096U : dpos - woff);
                uint32_t transfer = sys_handle_dup(
                    shm,
                    HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                        | HANDLE_RIGHT_TRANSFER);
                if (!transfer) {
                    wst = NEVA_STATUS_NO_MEMORY;
                    break;
                }
                memcpy(mapping, dst + woff, chunk);
                NevaFileIoV1 wio = {
                    .magic = NEVA_FILE_IO_MAGIC,
                    .version = NEVA_FILESYSTEM_ABI_VERSION,
                    .size = sizeof(wio),
                    .offset = woff,
                    .data_region_handle = transfer,
                    .data_length = chunk,
                    .expected_change_generation = expected_gen,
                };
                wst = sys_service_call(
                    opened.handle, REMOTE_FILE_RPC_WRITE_AT,
                    (uint64_t)(uintptr_t)&wio, 0, transfer, sizeof(wio),
                    NEVA_DEADLINE_INFINITE).status;
                (void)sys_handle_close(transfer);
                if (wst != NEVA_STATUS_OK) break;
                woff += chunk;
                if (woff < dpos || dpos < slen) {
                    NevaRemoteFileInfoV1 updated = { 0 };
                    wst = sys_service_call(
                        opened.handle, REMOTE_FILE_RPC_QUERY,
                        (uint64_t)(uintptr_t)&updated, 0, 0, sizeof(updated),
                        NEVA_DEADLINE_INFINITE).status;
                    if (wst != NEVA_STATUS_OK) break;
                    expected_gen = updated.change_generation;
                }
            }
            if (wst == NEVA_STATUS_OK && dpos < slen) {
                NevaFileResizeV1 rsz = {
                    .magic = NEVA_FILE_RESIZE_MAGIC,
                    .version = NEVA_FILESYSTEM_ABI_VERSION,
                    .size = sizeof(rsz),
                    .byte_size = dpos,
                    .expected_change_generation = expected_gen,
                };
                wst = sys_service_call(
                    opened.handle, REMOTE_FILE_RPC_RESIZE,
                    (uint64_t)(uintptr_t)&rsz, 0, 0, sizeof(rsz),
                    NEVA_DEADLINE_INFINITE).status;
            }
            if (wst == NEVA_STATUS_OK) {
                wst = sys_service_call(
                    opened.handle, REMOTE_FILE_RPC_SYNC,
                    0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status;
            }
            if (wst != NEVA_STATUS_OK) rc = -1;
        }
    }

    neva_secure_clear(mapping, 4096U);
    neva_secure_clear(src, sizeof(src));
    neva_secure_clear(dst, sizeof(dst));
    (void)sys_shm_unmap(shm);
    (void)sys_handle_close(opened.handle);
    return rc;
}

#ifdef SILT_DEV_SEED_PASSWORDS
static int line_matches(const char* line, size_t len, const char* exact) {
    size_t elen = strlen(exact);
    return len == elen && memcmp(line, exact, elen) == 0;
}

static int seed_shadow_line(const char* line, size_t len, char* out, size_t cap,
                            size_t* out_len) {
    const char* user = NULL;
    if (line_matches(line, len, "root:!:0:0:99999:7:::")) {
        user = "root:";
    } else if (line_matches(line, len, "session:!:0:0:99999:7:::")) {
        user = "session:";
    } else {
        return 0;
    }
    static const char suffix[] = ":0:0:99999:7:::";
    size_t ulen = strlen(user);
    size_t hlen = sizeof(g_seed_hash) - 1U;
    size_t slen = sizeof(suffix) - 1U;
    size_t need = ulen + hlen + slen;
    if (need > cap) return -1;
    memcpy(out, user, ulen);
    memcpy(out + ulen, g_seed_hash, hlen);
    memcpy(out + ulen + hlen, suffix, slen);
    *out_len = need;
    return 1;
}
#endif

static int normalize_passwd_line(const char* line, size_t len, char* out,
                                 size_t cap, size_t* out_len) {
    int is_target = (len > 5U && memcmp(line, "root:", 5U) == 0)
        || (len > 8U && memcmp(line, "session:", 8U) == 0);
    static const char old_sh[] = ":/bin/shell";
    static const char new_sh[] = ":/bin/sh";
    size_t olen = sizeof(old_sh) - 1U;
    size_t nlen = sizeof(new_sh) - 1U;
    if (!is_target || len < olen || memcmp(line + len - olen, old_sh, olen) != 0) {
        return 0;
    }
    size_t base = len - olen;
    if (base + nlen > cap) return -1;
    memcpy(out, line, base);
    memcpy(out + base, new_sh, nlen);
    *out_len = base + nlen;
    return 1;
}

static void notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) {
        neva_log_u64(NEVA_LOG_ERR, "provisiond: readiness status=",
                     (uint64_t)(int64_t)result.status);
        neva_log_err("provisiond: readiness failed");
        sys_exit(1);
    }
}

void main(void) {
    uint32_t root = startup_handle("fs.root", NEVA_OBJECT_TYPE_NAMESPACE_VIEW);
    NevaStartupHandleV1 forbidden;
    if (!root || neva_startup_find("vfs", &forbidden) != NEVA_STATUS_NOT_FOUND
        || !account_file_present(root, "/etc/passwd")
        || !account_file_present(root, "/etc/shadow")
        || !account_file_present(root, "/etc/group")) sys_exit(1);
    neva_log_ok("PROVISION_VIEW: remote account grant/no bootstrap VFS PASS");

    // Non-critical directories may be absent in minimal rootfs test profiles
    // whose provision.service.unit only grants /etc; account-file hardening
    // MUST fail closed.
    (void)ensure_dir(root, "/home", 0755, 0, 0);
    (void)ensure_dir(root, "/home/session", 0755, 1000, 1000);
    (void)ensure_dir(root, "/var/lib/shell", 0755, 1000, 1000);
    (void)ensure_dir(root, "/root", 0700, 0, 0);
    // Persistent SSH host-key directory (isolated from shell/ly namespaces).
    (void)ensure_dir(root, "/etc/ssh", 0700, 1000, 1000);
    (void)ensure_file_meta(root, "/etc/ssh/sshd_config", 0644, 0, 0);

    if (ensure_file_meta(root, "/etc/passwd", 0644, 0, 0) < 0
        || ensure_file_meta(root, "/etc/group", 0644, 0, 0) < 0
        || ensure_file_meta(root, "/etc/shadow", 0600, 0, 0) < 0) {
        neva_log_err("provisiond: account metadata hardening failed");
        sys_exit(1);
    }
#ifdef SILT_DEV_SEED_PASSWORDS
    if (rewrite_account_lines(root, "/etc/shadow", seed_shadow_line) < 0) {
        neva_log_err("provisiond: dev shadow seeding failed");
        sys_exit(1);
    }
#endif
    if (rewrite_account_lines(root, "/etc/passwd", normalize_passwd_line) < 0) {
        neva_log_err("provisiond: passwd normalization failed");
        sys_exit(1);
    }

    neva_log_ok("provisiond: complete");
    notify_ready();
    sys_exit(0);
}
