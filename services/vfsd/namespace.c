#include "vfsd_internal.h"

NevaStatus vfsd_serve_namespace(const NevaServiceInvocation* call,
                                  uint32_t* reply_handle) {
    int empty = empty_namespace_id(call->object_id);
    int system_ro = system_ro_namespace_id(call->object_id);
    int account_ro = account_ro_namespace_id(call->object_id);
    int unit_view = unit_namespace_id(call->object_id);
    if (call->object_id != VFSD_NAMESPACE_ID && !empty && !system_ro
        && !account_ro && !unit_view) {
        return NEVA_STATUS_STALE;
    }
    if (call->method == NAMESPACE_RPC_QUERY
        && call->payload_length == sizeof(NevaNamespaceInfoV1)) {
        NevaNamespaceInfoV1* info =
            (NevaNamespaceInfoV1*)(uintptr_t)call->arg0;
        uint32_t rights = 0;
        uint16_t mount_count = 0;
        uint16_t grant_count = 0;
        uint64_t root_provider_id = 0;
        uint64_t root_object_id = 0;
        if (unit_view) {
            uint16_t unit = namespace_unit(call->object_id);
            if (unit >= g_manifest.unit_count
                || g_manifest.units[unit].kind != INIT_UNIT_SERVICE) {
                return NEVA_STATUS_STALE;
            }
            if (g_manifest.units[unit].root_mode == INIT_ROOT_SYSTEM_RO) {
                rights |= VFSD_SYSTEM_RO_RIGHTS;
                mount_count++;
                root_provider_id = g_mounts[2].provider_id;
                root_object_id = g_mounts[2].root_object_id;
            }
            for (uint16_t index = 0; index < g_manifest.fs_rule_count; index++) {
                if (g_manifest.fs_rules[index].unit != unit) continue;
                rights |= g_manifest.fs_rules[index].rights
                    & VFSD_NAMESPACE_RIGHTS_MASK;
                mount_count++;
                grant_count++;
                root_provider_id = g_mounts[2].provider_id;
                root_object_id = g_mounts[2].root_object_id;
            }
            if (g_manifest.units[unit].private_tmp) {
                rights |= VFSD_WRITABLE_RIGHTS;
                mount_count++;
                grant_count++;
            }
        }
        NevaMountHealthV1 health = { 0 };
        if (!empty && g_mounts[2].provider != 0) {
            NevaServiceResult hres = sys_service_call(
                g_mounts[2].provider, MOUNT_PROVIDER_RPC_HEALTH,
                (uint64_t)(uintptr_t)&health, 0, 0, sizeof(health),
                NEVA_DEADLINE_INFINITE);
            if (hres.status != NEVA_STATUS_OK
                || health.magic != NEVA_MOUNT_HEALTH_MAGIC) {
                memset(&health, 0, sizeof(health));
            }
        }
        *info = (NevaNamespaceInfoV1){
            .magic = NEVA_NAMESPACE_INFO_MAGIC,
            .version = NEVA_FILESYSTEM_ABI_VERSION,
            .size = sizeof(*info),
            .namespace_id = call->object_id,
            .generation = 1,
            .mount_generation = 1,
            .rights = unit_view ? rights
                : empty ? 0 : account_ro ? VFSD_ACCOUNT_RO_RIGHTS
                : system_ro ? VFSD_SYSTEM_RO_RIGHTS
                : HANDLE_RIGHT_LOOKUP | HANDLE_RIGHT_ENUMERATE
                    | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_READ_DATA
                    | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE
                    | HANDLE_RIGHT_REMOVE | HANDLE_RIGHT_RENAME_LINK,
            .mount_count = unit_view ? mount_count : empty ? 0
                : (system_ro || account_ro) ? 1 : VFSD_MOUNT_MAX,
            .grant_count = unit_view ? grant_count : account_ro ? 1 : 0,
            .root_provider_id = unit_view ? root_provider_id
                : empty ? 0 : g_mounts[2].provider_id,
            .root_object_id = unit_view ? root_object_id : empty ? 0
                : account_ro ? g_account_root_object_id
                             : g_mounts[2].root_object_id,
            .total_blocks = health.total_blocks,
            .free_blocks = health.free_blocks,
            .total_inodes = health.total_inodes,
            .free_inodes = health.free_inodes,
        };
        return NEVA_STATUS_OK;
    }
    if (call->method != NAMESPACE_RPC_RESOLVE
        || call->payload_length < sizeof(NevaFsResolveV1)) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    if (empty) {
        VfsComponent components[VFSD_COMPONENT_MAX];
        uint32_t component_count = 0;
        return vfsd_split_path((NevaFsResolveV1*)(uintptr_t)call->arg0,
                          call->payload_length, components, &component_count) < 0
            ? NEVA_STATUS_INVALID_ARGUMENT : NEVA_STATUS_NOT_FOUND;
    }
    if (unit_view) {
        return vfsd_resolve_unit_namespace(
            namespace_unit(call->object_id),
            (NevaFsResolveV1*)(uintptr_t)call->arg0,
            call->payload_length, call->caller_euid, call->caller_egid,
            reply_handle);
    }
    if (system_ro) {
        return vfsd_resolve_system_ro((NevaFsResolveV1*)(uintptr_t)call->arg0,
                                      call->payload_length, call->caller_euid,
                                      call->caller_egid, reply_handle);
    }
    if (account_ro) {
        return vfsd_resolve_account_ro((NevaFsResolveV1*)(uintptr_t)call->arg0,
                                       call->payload_length, call->caller_euid,
                                       call->caller_egid, reply_handle);
    }
    return vfsd_resolve_path((NevaFsResolveV1*)(uintptr_t)call->arg0,
                             call->payload_length, call->caller_euid,
                             call->caller_egid, reply_handle);
}

