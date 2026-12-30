//
// login — authenticate through authd and apply a bound credential token
//

#include "libneva.h"
#include "filesystem_service.h"
#include "process_image.h"

#define AUTH_LOGIN 1U
#define LOGIN_NAME_MAX 32U

static int is_valid_username(const char* name) {
    if (!name || name[0] == '\0') return 0;
    char first = name[0];
    if (!((first >= 'a' && first <= 'z') || first == '_')) return 0;
    size_t len = 1U;
    while (name[len] != '\0') {
        if (len >= LOGIN_NAME_MAX) return 0;
        char c = name[len];
        int ok = (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9')
            || c == '_' || c == '-';
        if (!ok) return 0;
        len++;
    }
    return 1;
}

// Strict environment allowlist across login privilege transitions: reject LD_*,
// ENV, BASH_ENV, IFS, CDPATH, TMPDIR, GCONV_PATH, and any non-allowlisted key.
static int is_allowed_env_entry(const char* entry) {
    if (!entry) return 0;
    if (strncmp(entry, "LD_", 3U) == 0) return 0;
    static const char* const allowed_prefixes[] = {
        "PATH=",
        "TERM=",
        "LANG=",
        "USER=",
        "LOGNAME=",
        "HOME=",
        "SHELL=",
    };
    for (size_t i = 0; i < sizeof(allowed_prefixes) / sizeof(allowed_prefixes[0]); i++) {
        size_t plen = strlen(allowed_prefixes[i]);
        if (strncmp(entry, allowed_prefixes[i], plen) == 0) return 1;
    }
    return 0;
}

static int append_sanitized_env(SiltExecInfoV3* info, const char* entry) {
    if (!info || !is_allowed_env_entry(entry)) return -1;
    if (info->environment_count >= SILT_EXEC_ENVIRONMENT_MAX) return -1;
    size_t len = strlen(entry);
    uint16_t offset = 0;
    if (silt_exec_string_append(info, entry, len, &offset) < 0) return -1;
    info->environment[info->environment_count].offset = offset;
    info->environment[info->environment_count].length = (uint16_t)len;
    info->environment_count++;
    return 0;
}

static int build_kv(char* out, size_t cap, const char* prefix, const char* val) {
    size_t plen = strlen(prefix);
    size_t vlen = strlen(val);
    if (plen + vlen + 1U > cap) return -1;
    memcpy(out, prefix, plen);
    memcpy(out + plen, val, vlen);
    out[plen + vlen] = '\0';
    return 0;
}

static void build_sanitized_exec_info(SiltExecInfoV3* info,
                                      const char* username, uint16_t uid) {
    memset(info, 0, sizeof(*info));
    info->magic = SILT_EXEC_INFO_MAGIC;
    info->version = SILT_EXEC_INFO_VERSION;
    info->total_size = sizeof(*info);
    info->creation_mask = 022U;

    char home[64];
    if (uid == 0) {
        memcpy(home, "/root", 6U);
    } else if (build_kv(home, sizeof(home), "/home/", username) < 0) {
        memcpy(home, "/", 2U);
    }

    size_t home_len = strlen(home);
    if (silt_exec_string_append(
            info, home, home_len, &info->working_directory.offset) == 0) {
        info->working_directory.length = (uint16_t)home_len;
    }

    // Reset PATH to safe default and populate only allowlisted variables.
    (void)append_sanitized_env(info, "PATH=/usr/bin:/bin");
    (void)append_sanitized_env(info, "TERM=xterm");
    (void)append_sanitized_env(info, "LANG=C.UTF-8");
    (void)append_sanitized_env(info, "SHELL=/bin/nsh");

    char kv[96];
    if (build_kv(kv, sizeof(kv), "USER=", username) == 0) {
        (void)append_sanitized_env(info, kv);
    }
    if (build_kv(kv, sizeof(kv), "LOGNAME=", username) == 0) {
        (void)append_sanitized_env(info, kv);
    }
    if (build_kv(kv, sizeof(kv), "HOME=", home) == 0) {
        (void)append_sanitized_env(info, kv);
    }
}

static uint32_t open_shell_from_fs_root(const char* path) {
    NevaStartupHandleV1 root_rec;
    if (neva_startup_find("fs.root", &root_rec) != NEVA_STATUS_OK
        || root_rec.handle == NEVA_INVALID_HANDLE) {
        return NEVA_INVALID_HANDLE;
    }
    size_t plen = strlen(path);
    if (plen == 0 || plen > NEVA_FS_PATH_MAX) return NEVA_INVALID_HANDLE;
    _Alignas(8) uint8_t payload[sizeof(NevaFsResolveV1) + NEVA_FS_PATH_MAX];
    memset(payload, 0, sizeof(NevaFsResolveV1));
    NevaFsResolveV1* req = (NevaFsResolveV1*)payload;
    *req = (NevaFsResolveV1){
        .magic = NEVA_RESOLVE_MAGIC,
        .version = NEVA_FILESYSTEM_ABI_VERSION,
        .size = sizeof(*req),
        .path_offset = sizeof(*req),
        .path_length = (uint16_t)plen,
        .requested_rights = HANDLE_RIGHT_READ_DATA
            | HANDLE_RIGHT_EXECUTE_MAP | HANDLE_RIGHT_METADATA_READ,
        .expected_namespace_generation = 1,
    };
    memcpy(payload + sizeof(*req), path, plen);
    NevaServiceResult resolved = sys_service_call(
        root_rec.handle, NAMESPACE_RPC_RESOLVE, (uint64_t)(uintptr_t)payload,
        0, 0, sizeof(*req) + (uint32_t)plen, NEVA_DEADLINE_INFINITE);
    if (resolved.status != NEVA_STATUS_OK || !resolved.handle) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult pager = sys_service_call(
        resolved.handle, REMOTE_FILE_RPC_OPEN_PAGER, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(resolved.handle);
    if (pager.status != NEVA_STATUS_OK || !pager.handle) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServiceResult vmo = sys_service_call(
        pager.handle, PAGER_FILE_RPC_CREATE_VM_OBJECT, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(pager.handle);
    if (vmo.status != NEVA_STATUS_OK || !vmo.handle) {
        return NEVA_INVALID_HANDLE;
    }
    if (neva_prepare_exec_vmo(vmo.handle) < 0) {
        (void)sys_handle_close(vmo.handle);
        return NEVA_INVALID_HANDLE;
    }
    return vmo.handle;
}

static void exec_shell_sanitized(const char* username, uint16_t uid) {
    static SiltExecInfoV3 exec_info;
    build_sanitized_exec_info(&exec_info, username, uid);

    static const char argv_buf[] = "shell";
    uint32_t exec_h = open_shell_from_fs_root("/bin/shell");
    if (exec_h == NEVA_INVALID_HANDLE) {
        exec_h = open_shell_from_fs_root("/bin/nsh");
    }
    if (exec_h != NEVA_INVALID_HANDLE) {
        (void)sys_handle_set_flags(exec_h, HANDLE_FLAG_CLOEXEC);
        (void)sys_exec_image(exec_h, argv_buf, sizeof(argv_buf), 1,
                             &exec_info, sizeof(exec_info));
        (void)sys_handle_close(exec_h);
    }

    uint32_t vfs = neva_catalog_lookup("vfs");
    if (vfs != NEVA_INVALID_HANDLE) {
        uint64_t opened = sys_rpc(
            vfs, VFS_RPC_OPEN_EXEC, (uint64_t)(uintptr_t)"/bin/shell", 0);
        if (opened == 0 || opened > UINT32_MAX || (uint32_t)opened == UINT32_MAX) {
            opened = sys_rpc(
                vfs, VFS_RPC_OPEN_EXEC, (uint64_t)(uintptr_t)"shell", 0);
        }
        (void)sys_handle_close(vfs);
        if (opened > 0 && opened < UINT32_MAX) {
            uint32_t executable = (uint32_t)opened;
            if (sys_handle_set_flags(executable, HANDLE_FLAG_CLOEXEC)
                == NEVA_STATUS_OK) {
                (void)sys_exec_image(executable, argv_buf, sizeof(argv_buf), 1,
                                     &exec_info, sizeof(exec_info));
            }
            (void)sys_handle_close(executable);
        }
    }
}

static int authenticate(const char* username, const char* password) {
    if (!is_valid_username(username)) return -1;
    uint32_t auth = neva_service_resolve("auth");
    if (auth == 0) return -1;

    char request[160];
    size_t username_length = strlen(username);
    size_t password_length = strlen(password);
    if (username_length == 0 || username_length > LOGIN_NAME_MAX
        || password_length >= 128U
        || username_length + password_length + 2U > sizeof(request)) {
        (void)sys_handle_close(auth);
        return -1;
    }

    size_t position = 0;
    for (size_t i = 0; i <= username_length; i++) request[position++] = username[i];
    for (size_t i = 0; i <= password_length; i++) request[position++] = password[i];

    uint32_t token = 0;
    uint64_t result = sys_ipc_call_buf_handle(
        auth, AUTH_LOGIN, request, (uint32_t)position, 0, 0, &token);
    neva_secure_clear(request, sizeof(request));
    (void)sys_handle_close(auth);
    if (result == (uint64_t)-1 || token == 0) return -1;

    result = (uint64_t)sys_credential_apply(token);
    if (result != 0) (void)sys_handle_close(token);
    return result == 0 ? 0 : -1;
}

void main(void) {
    while (1) {
        char username[64];
        char password[128];
        memset(username, 0, sizeof(username));
        memset(password, 0, sizeof(password));
        neva_print("neva login: ");
        (void)neva_readline(username, (int)sizeof(username));
        if (username[0] == '\0') continue;

        neva_print("Password: ");
        (void)neva_readline_mask(password, (int)sizeof(password), '*');
        int result = authenticate(username, password);
        neva_secure_clear(password, sizeof(password));
        if (result < 0) {
            neva_println("Login incorrect");
            sys_sleep(1000);
            continue;
        }

        neva_print("login: welcome, ");
        neva_println(username);
        exec_shell_sanitized(username, neva_getuid());
        neva_println("login: failed to exec shell");
    }
}
