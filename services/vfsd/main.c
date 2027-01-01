#include "vfsd_internal.h"

VfsMount g_mounts[VFSD_MOUNT_MAX];
uint32_t g_activation;
uint32_t g_system;
uint64_t g_account_root_object_id;
uint8_t* g_manifest_bytes;
InitManifest g_manifest;

uint64_t vfsd_now_sec(void) {
    if (!g_system) return 0;
    uint64_t ns = sys_rpc(g_system, SYSTEM_RPC_REALTIME_NS, 0, 0);
    if ((int64_t)ns <= 0) return 0;
    return ns / 1000000000ULL;
}

uint64_t vfsd_uptime_ms(void) {
    if (!g_system) return 0;
    uint64_t ms = sys_rpc(g_system, SYSTEM_RPC_UPTIME, 0, 0);
    return (int64_t)ms < 0 ? 0 : ms;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int read_manifest(void) {
    uint32_t bundle = startup_handle("bundle", NEVA_OBJECT_TYPE_BOOT_BUNDLE);
    uint32_t file = bundle ? (uint32_t)sys_rpc(
        bundle, BOOT_BUNDLE_RPC_OPEN_MANIFEST,
        (uint64_t)(uintptr_t)"manifest.base", 13) : 0;
    if (!file) return -1;
    uint64_t size = sys_rpc(file, FILE_RPC_SIZE, 0, 0);
    if (size == 0 || size > VFSD_MANIFEST_BUFFER_SIZE) {
        (void)sys_handle_close(file);
        return -1;
    }
    g_manifest_bytes = (uint8_t*)vfsd_mmap_anon((size_t)size);
    if (!g_manifest_bytes) {
        (void)sys_handle_close(file);
        return -1;
    }
    size_t offset = 0;
    while (offset < size) {
        size_t chunk = size - offset > FILE_RPC_IO_MAX
            ? FILE_RPC_IO_MAX : size - offset;
        uint64_t count = sys_rpc(
            file, FILE_RPC_READ,
            (uint64_t)(uintptr_t)(g_manifest_bytes + offset), chunk);
        if (count == 0 || count == (uint64_t)-1 || count > chunk) {
            (void)sys_handle_close(file);
            return -1;
        }
        offset += count;
    }
    (void)sys_handle_close(file);
    return init_manifest_parse(g_manifest_bytes, offset, &g_manifest)
            == INIT_STATUS_OK
        ? 0 : -1;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    return sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE).status
        == NEVA_STATUS_OK;
}

uint32_t vfsd_mint_object(uint32_t type, uint64_t interface_id,
                          uint64_t object_id, uint32_t methods) {
    NevaRemoteMintV2 mint = {
        .magic = NEVA_REMOTE_MINT_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(mint),
        .rights = methods,
        .object_type = type,
        .interface_id = interface_id,
        .object_id = object_id,
    };
    int64_t handle = (int64_t)sys_rpc(
        g_activation, SERVICE_PORT_RPC_MINT_REMOTE_V2,
        (uint64_t)(uintptr_t)&mint, sizeof(mint));
    return handle > 0 && handle <= UINT32_MAX ? (uint32_t)handle : 0;
}

void main(void) {
    if (read_manifest() < 0) sys_exit(1);
    vfsd_init_rule_index();
    g_mounts[0] = (VfsMount){
        .name = "fat32", .name_length = 5,
        .provider = startup_handle("fat32", NEVA_OBJECT_TYPE_MOUNT_PROVIDER),
    };
    g_mounts[1] = (VfsMount){
        .name = "ext4", .name_length = 4,
        .provider = startup_handle("ext4", NEVA_OBJECT_TYPE_MOUNT_PROVIDER),
    };
    g_mounts[2] = (VfsMount){
        .name = "nevfs", .name_length = 5,
        .provider = startup_handle("nevfs", NEVA_OBJECT_TYPE_MOUNT_PROVIDER),
    };
    g_mounts[3] = (VfsMount){
        .name = "dev", .name_length = 3, .synthetic = 1,
    };
    g_mounts[4] = (VfsMount){
        .name = "proc", .name_length = 4, .synthetic = 2,
    };
    for (uint32_t i = 0; i < 3; i++) {
        if (NEVA_SILT_MINIMAL && i < 2 && !g_mounts[i].provider) continue;
        if (!g_mounts[i].provider || vfsd_provider_probe(&g_mounts[i]) < 0) {
            sys_exit(1);
        }
    }
    if (vfsd_probe_account_root() < 0) sys_exit(1);
    g_system = startup_handle("system", NEVA_OBJECT_SYSTEM);
    g_activation = startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    neva_log_ok(NEVA_SILT_MINIMAL ? "SILT_VFS: NevFS provider ready"
                                : "EL0_PROVIDERS: fat32/ext4/nevfs PASS");
    uint32_t binding = neva_activation_bind();
    if (!g_activation || !binding || !notify_ready()) sys_exit(1);
    while (1) {
        NevaServiceInvocation call = sys_service_recv(
            binding, NEVA_DEADLINE_INFINITE);
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_CANCELLED) continue;
        if (call.status != NEVA_STATUS_OK) {
            if (call.status == NEVA_STATUS_BAD_HANDLE
                || call.status == NEVA_STATUS_STALE
                || call.status == NEVA_STATUS_PEER_CLOSED) {
                sys_exit(1);
            }
            continue;
        }
        uint32_t reply_handle = 0;
        int64_t status = call.interface_id == NEVA_NAMESPACE_INTERFACE_ID
            ? (int64_t)vfsd_serve_namespace(&call, &reply_handle)
            : call.interface_id == NEVA_DIRECTORY_INTERFACE_ID
                ? (int64_t)vfsd_serve_private_tmp_directory(&call, &reply_handle)
                : call.interface_id == NEVA_FILE_INTERFACE_ID
                    ? (vfsd_private_tmp_file_slot(call.object_id, NULL, NULL) >= 0
                           ? vfsd_serve_private_tmp_file(&call)
                           : vfsd_serve_synthetic_file(&call))
                    : (int64_t)NEVA_STATUS_BAD_HANDLE;
        (void)sys_service_reply(binding, call.invocation,
                                (uint64_t)(int64_t)status, reply_handle);
        // Successful reply transfer already consumed this token; closing the
        // stale token is harmless and prevents leaks on dead caller / full table.
        if (reply_handle) (void)sys_handle_close(reply_handle);
    }
}
