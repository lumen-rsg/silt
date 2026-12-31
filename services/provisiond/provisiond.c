// One-shot account-store verifier & filesystem owner/seed initializer.
// Its only filesystem authority is the manifest-derived view supplied by initd.

#include "libneva.h"
#include "filesystem_service.h"

#define INITD_CONTROL_READY 1U
#define PROVISION_BUF_MAX 8192U
#define PROVISION_SENTINEL_PATH "/etc/.silt-provisioned"

// SC-SEC-02: Never auto-unlock root/session with a hardcoded password in
// production builds. Dev/test images that explicitly require a seeded password
// must opt in at build time with -DSILT_DEV_SEED_PASSWORDS=1.
#ifdef SILT_DEV_SEED_PASSWORDS
static const char g_seed_hash[] =
    "$pbkdf2-sha256$10000$73696c74646576303030303030303031"
    "$40ac069d656cb97f50cf856510af91f07a988594ea6a72f6aedb91b48770f2aa";
#define PROVISION_SENTINEL_DATA "2\n"
#define PROVISION_SENTINEL_SIZE 2U
#else
#define PROVISION_SENTINEL_DATA "1"
#define PROVISION_SENTINEL_SIZE 1U
#endif

// Lazy shared 4 KiB I/O SHM reused across cold-boot rewrites and sentinel write.
static uint32_t g_io_shm;
static uint8_t* g_io_mapping;

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int ensure_io_shm(void) {
    if (g_io_shm && g_io_mapping) return 0;
    g_io_shm = sys_shm_create(4096U);
    if (!g_io_shm) return -1;
    g_io_mapping = (uint8_t*)sys_shm_map(g_io_shm);
    if (!g_io_mapping || g_io_mapping == (void*)-1) {
        (void)sys_handle_close(g_io_shm);
        g_io_shm = 0;
        g_io_mapping = NULL;
        return -1;
    }
    return 0;
}

static void release_io_shm(void) {
    if (g_io_shm) {
        (void)sys_shm_unmap(g_io_shm);
        g_io_shm = 0;
        g_io_mapping = NULL;
    }
}

static size_t build_resolve_payload(uint8_t* payload, const char* path,
                                    uint32_t flags, uint32_t rights) {
    size_t slen = strlen(path);
    if (slen == 0 || slen > NEVA_FS_PATH_MAX) return 0;
    NevaFsResolveV1* request = (NevaFsResolveV1*)payload;
    memset(request, 0, sizeof(*request));
    *request = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*request),
        .path_offset = sizeof(*request),
        .path_length = (uint16_t)slen,
        .resolve_flags = flags,
        .requested_rights = rights,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*request), path, slen);
    return sizeof(*request) + slen;
}

static NevaServiceResult resolve_node(uint32_t root, const char* path,
                                      uint32_t flags, uint32_t rights) {
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX];
    size_t len = build_resolve_payload(payload, path, flags, rights);
    if (len == 0) {
        return (NevaServiceResult){ .status = NEVA_STATUS_INVALID_ARGUMENT };
    }
    return sys_service_call(
        root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, (uint32_t)len, NEVA_DEADLINE_INFINITE);
}

typedef struct {
    const char* path;
    uint32_t flags;
    uint32_t rights;
    NevaServiceResult result;
} BatchResolveItem;

// Pipeline up to 4 NAMESPACE_RPC_RESOLVE IPCs concurrently (SILT-H39).
static void resolve_batch(uint32_t root, BatchResolveItem* items,
                          uint32_t count) {
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX];
    int64_t slots[4] = { -1, -1, -1, -1 };
    uint32_t cursor = 0;
    while (cursor < count) {
        uint32_t batch = count - cursor;
        if (batch > 4U) batch = 4U;
        for (uint32_t i = 0; i < batch; i++) {
            size_t len = build_resolve_payload(
                payload, items[cursor + i].path,
                items[cursor + i].flags, items[cursor + i].rights);
            if (len == 0) {
                slots[i] = -1;
                items[cursor + i].result = (NevaServiceResult){
                    .status = NEVA_STATUS_INVALID_ARGUMENT,
                };
                continue;
            }
            int64_t slot = sys_service_async_call(
                root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
                0, 0, (uint32_t)len, NEVA_DEADLINE_INFINITE);
            if (slot < 0) {
                slots[i] = -1;
                items[cursor + i].result = sys_service_call(
                    root, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
                    0, 0, (uint32_t)len, NEVA_DEADLINE_INFINITE);
            } else {
                slots[i] = slot;
            }
        }
        for (uint32_t i = 0; i < batch; i++) {
            if (slots[i] >= 0) {
                items[cursor + i].result = sys_service_wait(
                    (uint64_t)slots[i], NEVA_DEADLINE_INFINITE);
            }
        }
        cursor += batch;
    }
}

static int ensure_open_file_meta(uint32_t handle, const NevaRemoteFileInfoV1* info,
                                 uint32_t mode, uint16_t uid, uint16_t gid,
                                 uint64_t* gen_inout) {
    if (!handle || !info) return -1;
    if (info->uid == uid && info->gid == gid
        && (info->mode & 0777U) == mode) {
        return 0;
    }
    NevaFileMetadataV1 meta = {
        .magic = NEVA_FILE_METADATA_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(meta),
        .fields = NEVA_METADATA_FIELD_MODE | NEVA_METADATA_FIELD_UID
            | NEVA_METADATA_FIELD_GID,
        .mode = mode,
        .expected_change_generation = info->change_generation,
        .owner_uid = uid,
        .owner_gid = gid,
    };
    if (sys_service_call(handle, REMOTE_FILE_RPC_SET_METADATA,
                         (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
                         NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
        return -1;
    }
    if (gen_inout) {
        NevaRemoteFileInfoV1 updated = { 0 };
        if (sys_service_call(handle, REMOTE_FILE_RPC_QUERY,
                             (uint64_t)(uintptr_t)&updated, 0, 0,
                             sizeof(updated), NEVA_DEADLINE_INFINITE).status
            != NEVA_STATUS_OK) {
            return -1;
        }
        *gen_inout = updated.change_generation;
    }
    return 0;
}

static int create_missing_dir(uint32_t root, const char* path, uint32_t mode,
                              uint16_t uid, uint16_t gid) {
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
        HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_METADATA_READ);
    if (pdir.status != NEVA_STATUS_OK || !pdir.handle) return -1;

    int rc = -1;
    NevaDirectoryInfoV1 pinfo = { 0 };
    if (sys_service_call(
            pdir.handle, DIRECTORY_RPC_QUERY,
            (uint64_t)(uintptr_t)&pinfo, 0, 0, sizeof(pinfo),
            NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK) {
        uint16_t llen = (uint16_t)comp_len;
        _Alignas(8) uint8_t mut[sizeof(NevaFsMutationV1)
                                + NEVA_FS_COMPONENT_MAX];
        NevaFsMutationV1* req = (NevaFsMutationV1*)mut;
        memset(req, 0, sizeof(*req));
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
            .expected_directory_generation = pinfo.directory_generation,
            .owner_uid = uid,
            .owner_gid = gid,
        };
        memcpy(mut + sizeof(*req), last_slash + 1, llen);
        NevaServiceResult created = sys_service_call(
            pdir.handle, DIRECTORY_RPC_CREATE,
            (uint64_t)(uintptr_t)mut, 0, 0,
            (uint32_t)(sizeof(*req) + llen), NEVA_DEADLINE_INFINITE);
        if (created.handle) (void)sys_handle_close(created.handle);
        if (created.status == NEVA_STATUS_OK
            || created.status == NEVA_STATUS_ALREADY_EXISTS) {
            rc = 0;
        }
    }
    (void)sys_handle_close(pdir.handle);
    return rc;
}

static int ensure_resolved_dir(uint32_t root, const char* path,
                               const NevaServiceResult* opened,
                               uint32_t mode, uint16_t uid, uint16_t gid) {
    if (opened->status == NEVA_STATUS_NOT_FOUND) {
        return create_missing_dir(root, path, mode, uid, gid);
    }
    if (opened->status != NEVA_STATUS_OK || !opened->handle) return -1;
    NevaDirectoryInfoV1 dinfo = { 0 };
    int rc = 0;
    if (sys_service_call(opened->handle, DIRECTORY_RPC_QUERY,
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
        if (sys_service_call(opened->handle, DIRECTORY_RPC_SET_METADATA,
                             (uint64_t)(uintptr_t)&meta, 0, 0, sizeof(meta),
                             NEVA_DEADLINE_INFINITE).status != NEVA_STATUS_OK) {
            rc = -1;
        }
    }
    (void)sys_handle_close(opened->handle);
    return rc;
}

static int rewrite_open_account_lines(
    uint32_t handle, uint64_t byte_size, uint64_t change_generation,
    int is_secret,
    int (*transform)(const char* line, size_t len, char* out, size_t cap,
                     size_t* out_len)) {
    static char src[PROVISION_BUF_MAX];
    static char dst[PROVISION_BUF_MAX];

    if (!handle || byte_size == 0 || byte_size >= sizeof(src)) return -1;
    if (ensure_io_shm() < 0) return -1;

    uint64_t off = 0;
    uint32_t max_chunk = 0;
    NevaStatus st = NEVA_STATUS_OK;
    while (off < byte_size) {
        uint32_t chunk = (uint32_t)(byte_size - off > 4096U
                                        ? 4096U : byte_size - off);
        uint32_t transfer = sys_handle_dup(
            g_io_shm,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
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
            .expected_change_generation = change_generation,
        };
        st = sys_service_call(handle, REMOTE_FILE_RPC_READ_AT,
                              (uint64_t)(uintptr_t)&io, 0, transfer,
                              sizeof(io), NEVA_DEADLINE_INFINITE).status;
        (void)sys_handle_close(transfer);
        if (st != NEVA_STATUS_OK) break;
        memcpy(src + off, g_io_mapping, chunk);
        if (chunk > max_chunk) max_chunk = chunk;
        off += chunk;
    }

    int rc = 0;
    size_t dpos = 0;
    if (st != NEVA_STATUS_OK) {
        rc = -1;
    } else {
        size_t slen = (size_t)byte_size;
        size_t pos = 0;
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
            uint64_t expected_gen = change_generation;
            uint64_t woff = 0;
            while (woff < dpos) {
                uint32_t chunk = (uint32_t)(dpos - woff > 4096U
                                                ? 4096U : dpos - woff);
                uint32_t transfer = sys_handle_dup(
                    g_io_shm,
                    HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                        | HANDLE_RIGHT_TRANSFER);
                if (!transfer) {
                    wst = NEVA_STATUS_NO_MEMORY;
                    break;
                }
                memcpy(g_io_mapping, dst + woff, chunk);
                if (chunk > max_chunk) max_chunk = chunk;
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
                    handle, REMOTE_FILE_RPC_WRITE_AT,
                    (uint64_t)(uintptr_t)&wio, 0, transfer, sizeof(wio),
                    NEVA_DEADLINE_INFINITE).status;
                (void)sys_handle_close(transfer);
                if (wst != NEVA_STATUS_OK) break;
                woff += chunk;
                if (woff < dpos || dpos < slen) {
                    NevaRemoteFileInfoV1 updated = { 0 };
                    wst = sys_service_call(
                        handle, REMOTE_FILE_RPC_QUERY,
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
                    handle, REMOTE_FILE_RPC_RESIZE,
                    (uint64_t)(uintptr_t)&rsz, 0, 0, sizeof(rsz),
                    NEVA_DEADLINE_INFINITE).status;
            }
            if (wst == NEVA_STATUS_OK) {
                wst = sys_service_call(
                    handle, REMOTE_FILE_RPC_SYNC,
                    0, 0, 0, 0, NEVA_DEADLINE_INFINITE).status;
            }
            if (wst != NEVA_STATUS_OK) rc = -1;
        }
    }

    if (is_secret) {
        if (max_chunk > 0U) neva_secure_clear(g_io_mapping, max_chunk);
        if (off > 0U) neva_secure_clear(src, (size_t)off);
        if (dpos > 0U) neva_secure_clear(dst, dpos);
    }
    return rc;
}

// Best-effort creation of /etc/.silt-provisioned (0600 root:root) so
// persistent warm boots skip redundant cold-boot VFS IPCs (SILT-H39).
static void write_warm_boot_sentinel(uint32_t root, uint32_t existing_handle) {
    uint32_t file = existing_handle;
    if (!file) {
        NevaServiceResult etc_dir = resolve_node(
            root, "/etc", NEVA_RESOLVE_FLAG_DIRECTORY,
            HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_CREATE
                | HANDLE_RIGHT_METADATA_READ);
        if (etc_dir.status != NEVA_STATUS_OK || !etc_dir.handle) return;
        NevaDirectoryInfoV1 dinfo = { 0 };
        if (sys_service_call(etc_dir.handle, DIRECTORY_RPC_QUERY,
                             (uint64_t)(uintptr_t)&dinfo, 0, 0, sizeof(dinfo),
                             NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK) {
            static const char name[] = ".silt-provisioned";
            uint16_t nlen = (uint16_t)(sizeof(name) - 1U);
            _Alignas(8) uint8_t mut[sizeof(NevaFsMutationV1) + sizeof(name)];
            NevaFsMutationV1* req = (NevaFsMutationV1*)mut;
            memset(req, 0, sizeof(*req));
            *req = (NevaFsMutationV1){
                .magic = NEVA_MUTATION_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(*req),
                .name_offset = sizeof(*req),
                .name_length = nlen,
                .kind = NEVA_FS_KIND_FILE,
                .flags = NEVA_MUTATION_FLAG_SET_OWNER,
                .requested_rights = HANDLE_RIGHT_WRITE_DATA
                    | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE,
                .mode = 0600U,
                .expected_directory_generation = dinfo.directory_generation,
                .owner_uid = 0,
                .owner_gid = 0,
            };
            memcpy(mut + sizeof(*req), name, nlen);
            NevaServiceResult created = sys_service_call(
                etc_dir.handle, DIRECTORY_RPC_CREATE,
                (uint64_t)(uintptr_t)mut, 0, 0,
                (uint32_t)(sizeof(*req) + nlen), NEVA_DEADLINE_INFINITE);
            if (created.status == NEVA_STATUS_OK && created.handle) {
                file = created.handle;
            }
        }
        (void)sys_handle_close(etc_dir.handle);
        if (!file) return;
    }

    NevaRemoteFileInfoV1 info = { 0 };
    if (sys_service_call(file, REMOTE_FILE_RPC_QUERY,
                         (uint64_t)(uintptr_t)&info, 0, 0, sizeof(info),
                         NEVA_DEADLINE_INFINITE).status == NEVA_STATUS_OK
        && ensure_io_shm() == 0) {
        uint64_t gen = info.change_generation;
        (void)ensure_open_file_meta(file, &info, 0600U, 0, 0, &gen);
        uint32_t transfer = sys_handle_dup(
            g_io_shm,
            HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
        if (transfer) {
            memcpy(g_io_mapping, PROVISION_SENTINEL_DATA,
                   PROVISION_SENTINEL_SIZE);
            NevaFileIoV1 wio = {
                .magic = NEVA_FILE_IO_MAGIC,
                .version = NEVA_FILESYSTEM_ABI_VERSION,
                .size = sizeof(wio),
                .offset = 0,
                .data_region_handle = transfer,
                .data_length = PROVISION_SENTINEL_SIZE,
                .expected_change_generation = gen,
            };
            if (sys_service_call(file, REMOTE_FILE_RPC_WRITE_AT,
                                 (uint64_t)(uintptr_t)&wio, 0, transfer,
                                 sizeof(wio), NEVA_DEADLINE_INFINITE).status
                == NEVA_STATUS_OK) {
                if (info.byte_size > PROVISION_SENTINEL_SIZE) {
                    NevaRemoteFileInfoV1 cur = { 0 };
                    if (sys_service_call(file, REMOTE_FILE_RPC_QUERY,
                                         (uint64_t)(uintptr_t)&cur, 0, 0,
                                         sizeof(cur), NEVA_DEADLINE_INFINITE).status
                        == NEVA_STATUS_OK) {
                        NevaFileResizeV1 rsz = {
                            .magic = NEVA_FILE_RESIZE_MAGIC,
                            .version = NEVA_FILESYSTEM_ABI_VERSION,
                            .size = sizeof(rsz),
                            .byte_size = PROVISION_SENTINEL_SIZE,
                            .expected_change_generation = cur.change_generation,
                        };
                        (void)sys_service_call(
                            file, REMOTE_FILE_RPC_RESIZE,
                            (uint64_t)(uintptr_t)&rsz, 0, 0, sizeof(rsz),
                            NEVA_DEADLINE_INFINITE);
                    }
                }
                (void)sys_service_call(
                    file, REMOTE_FILE_RPC_SYNC, 0, 0, 0, 0,
                    NEVA_DEADLINE_INFINITE);
            }
            (void)sys_handle_close(transfer);
        }
    }
    if (!existing_handle) (void)sys_handle_close(file);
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
    // Use lastchg=1 so dev-seeded accounts are not rejected by authd's
    // shadow lastchg==0 must-change policy.
    static const char suffix[] = ":1:0:99999:7:::";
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
    if (!root || neva_startup_find("vfs", &forbidden) != NEVA_STATUS_NOT_FOUND) {
        sys_exit(1);
    }

    // SILT-H39: Pipeline initial account-file + warm-boot sentinel resolves in
    // one 4-way batch and reuse open handles without re-resolving.
    BatchResolveItem core_files[4] = {
        { "/etc/passwd", 0,
          HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA
              | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE,
          { 0 } },
        { "/etc/shadow", 0,
#ifdef SILT_DEV_SEED_PASSWORDS
          HANDLE_RIGHT_READ_DATA | HANDLE_RIGHT_WRITE_DATA |
#endif
              HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE,
          { 0 } },
        { "/etc/group", 0,
          HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE,
          { 0 } },
        { PROVISION_SENTINEL_PATH, 0,
          HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_WRITE_DATA
              | HANDLE_RIGHT_METADATA_WRITE,
          { 0 } },
    };
    resolve_batch(root, core_files, 4U);

    if (core_files[0].result.status != NEVA_STATUS_OK
        || !core_files[0].result.handle
        || core_files[1].result.status != NEVA_STATUS_OK
        || !core_files[1].result.handle
        || core_files[2].result.status != NEVA_STATUS_OK
        || !core_files[2].result.handle) {
        sys_exit(1);
    }

    NevaRemoteFileInfoV1 info[4] = { { 0 }, { 0 }, { 0 }, { 0 } };
    for (uint32_t i = 0; i < 3U; i++) {
        if (sys_service_call(core_files[i].result.handle, REMOTE_FILE_RPC_QUERY,
                             (uint64_t)(uintptr_t)&info[i], 0, 0,
                             sizeof(info[i]), NEVA_DEADLINE_INFINITE).status
                != NEVA_STATUS_OK
            || info[i].magic != NEVA_FILE_INFO_MAGIC
            || info[i].byte_size == 0) {
            sys_exit(1);
        }
    }
    neva_log_ok("PROVISION_VIEW: remote account grant/no bootstrap VFS PASS");

    // Warm-boot fast path: if root-owned 0600 sentinel matches build flavor
    // and core account metadata is intact, skip redundant directory/file IPCs.
    uint32_t sentinel_h = core_files[3].result.status == NEVA_STATUS_OK
        ? core_files[3].result.handle : 0;
    if (sentinel_h
        && sys_service_call(sentinel_h, REMOTE_FILE_RPC_QUERY,
                            (uint64_t)(uintptr_t)&info[3], 0, 0,
                            sizeof(info[3]), NEVA_DEADLINE_INFINITE).status
               == NEVA_STATUS_OK
        && info[3].magic == NEVA_FILE_INFO_MAGIC
        && info[3].uid == 0 && info[3].gid == 0
        && (info[3].mode & 0777U) == 0600U
        && info[3].byte_size == PROVISION_SENTINEL_SIZE
        && info[0].uid == 0 && info[0].gid == 0
        && (info[0].mode & 0777U) == 0644U
        && info[1].uid == 0 && info[1].gid == 0
        && (info[1].mode & 0777U) == 0600U
        && info[2].uid == 0 && info[2].gid == 0
        && (info[2].mode & 0777U) == 0644U) {
        for (uint32_t i = 0; i < 4U; i++) {
            if (core_files[i].result.handle) {
                (void)sys_handle_close(core_files[i].result.handle);
            }
        }
        neva_log_ok("provisiond: complete");
        notify_ready();
        sys_exit(0);
    }

    // Cold-boot path: pipeline directory + sshd_config resolves (2 batches).
    uint32_t dir_rights = HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_METADATA_READ
        | HANDLE_RIGHT_METADATA_WRITE;
    BatchResolveItem aux_nodes[7] = {
        { "/home", NEVA_RESOLVE_FLAG_DIRECTORY, dir_rights, { 0 } },
        { "/home/session", NEVA_RESOLVE_FLAG_DIRECTORY, dir_rights, { 0 } },
        { "/var/lib/shell", NEVA_RESOLVE_FLAG_DIRECTORY, dir_rights, { 0 } },
        { "/root", NEVA_RESOLVE_FLAG_DIRECTORY, dir_rights, { 0 } },
        { "/etc/ssh", NEVA_RESOLVE_FLAG_DIRECTORY, dir_rights, { 0 } },
        { "/etc/ssh/sshd_config", 0,
          HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE, { 0 } },
        { "/var/lib/pkg", NEVA_RESOLVE_FLAG_DIRECTORY, dir_rights, { 0 } },
    };
    resolve_batch(root, aux_nodes, 7U);

    // Non-critical directories may be absent in minimal rootfs test profiles
    // whose provision.service.unit only grants /etc; account-file hardening
    // MUST fail closed.
    (void)ensure_resolved_dir(root, "/home", &aux_nodes[0].result, 0755, 0, 0);
    (void)ensure_resolved_dir(root, "/home/session", &aux_nodes[1].result,
                              0755, 1000, 1000);
    (void)ensure_resolved_dir(root, "/var/lib/shell", &aux_nodes[2].result,
                              0755, 1000, 1000);
    (void)ensure_resolved_dir(root, "/root", &aux_nodes[3].result, 0700, 0, 0);
    (void)ensure_resolved_dir(root, "/etc/ssh", &aux_nodes[4].result,
                              0700, 1000, 1000);
    (void)ensure_resolved_dir(root, "/var/lib/pkg", &aux_nodes[6].result,
                              0700, 0, 0);
    if (aux_nodes[5].result.status == NEVA_STATUS_OK
        && aux_nodes[5].result.handle) {
        NevaRemoteFileInfoV1 ssh_info = { 0 };
        if (sys_service_call(aux_nodes[5].result.handle, REMOTE_FILE_RPC_QUERY,
                             (uint64_t)(uintptr_t)&ssh_info, 0, 0,
                             sizeof(ssh_info), NEVA_DEADLINE_INFINITE).status
            == NEVA_STATUS_OK) {
            (void)ensure_open_file_meta(aux_nodes[5].result.handle, &ssh_info,
                                        0644, 0, 0, NULL);
        }
        (void)sys_handle_close(aux_nodes[5].result.handle);
    }

    uint64_t passwd_gen = info[0].change_generation;
    uint64_t shadow_gen = info[1].change_generation;
    if (ensure_open_file_meta(core_files[0].result.handle, &info[0],
                              0644, 0, 0, &passwd_gen) < 0
        || ensure_open_file_meta(core_files[2].result.handle, &info[2],
                                 0644, 0, 0, NULL) < 0
        || ensure_open_file_meta(core_files[1].result.handle, &info[1],
                                 0600, 0, 0, &shadow_gen) < 0) {
        neva_log_err("provisiond: account metadata hardening failed");
        sys_exit(1);
    }
#ifdef SILT_DEV_SEED_PASSWORDS
    if (rewrite_open_account_lines(core_files[1].result.handle,
                                   info[1].byte_size, shadow_gen, 1,
                                   seed_shadow_line) < 0) {
        neva_log_err("provisiond: dev shadow seeding failed");
        sys_exit(1);
    }
#endif
    if (rewrite_open_account_lines(core_files[0].result.handle,
                                   info[0].byte_size, passwd_gen, 0,
                                   normalize_passwd_line) < 0) {
        neva_log_err("provisiond: passwd normalization failed");
        sys_exit(1);
    }

    write_warm_boot_sentinel(root, sentinel_h);
    for (uint32_t i = 0; i < 4U; i++) {
        if (core_files[i].result.handle) {
            (void)sys_handle_close(core_files[i].result.handle);
        }
    }
    release_io_shm();

    neva_log_ok("provisiond: complete");
    notify_ready();
    sys_exit(0);
}
