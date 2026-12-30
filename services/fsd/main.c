#include "fsd_internal.h"

uint32_t fsd_startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}


static int notify_ready(void) {
    uint32_t control = fsd_startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    if (!control) return 0;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return result.status == NEVA_STATUS_OK;
}


void main(int argc, char* argv[]) {
    static FsdState state = {
        .health_generation = 1,
        .directory_generation = 1,
    };
    if (argc < 1 || !argv[0]) {
        neva_log_err("FSD: FAIL argv");
        sys_exit(1);
    }
    if (strcmp(argv[0], "fat32") == 0) state.kind = FSD_FAT32;
    else if (strcmp(argv[0], "ext4") == 0) state.kind = FSD_EXT4;
    else if (strcmp(argv[0], "nevfs") == 0) state.kind = FSD_NEVFS;
    else {
        neva_log_err("FSD: FAIL kind");
        sys_exit(1);
    }
    state.volume = fsd_startup_handle("volume", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!state.volume) {
        neva_log_err("FSD: FAIL volume");
        sys_exit(1);
    }
    state.system = fsd_startup_handle("system", NEVA_OBJECT_SYSTEM);
    if (fsd_open_block_queue(&state) < 0) {
        neva_log_err("FSD: FAIL queue");
        sys_exit(1);
    }
    int parsed = state.kind == FSD_FAT32 ? fsd_parse_fat32(&state)
        : state.kind == FSD_EXT4 ? fsd_parse_ext4(&state) : fsd_parse_nevfs(&state);
    if (parsed == 0) {
        parsed = state.kind == FSD_FAT32 ? fsd_init_fat32_nodes(&state)
            : state.kind == FSD_EXT4 ? fsd_init_ext4_nodes(&state)
                                     : fsd_init_nevfs_nodes(&state);
    }
    if (parsed == 0 && state.kind == FSD_NEVFS && state.nevfs_native) {
        if (state.nevfs.journal_replayed) {
            neva_log_warn("NEVFS_JOURNAL_RECOVERY: replayed committed transaction");
        }
        neva_log_ok("SILT_WRITABLE_TREE: ready (nevfs native rw)");
    } else if (parsed == 0 && state.kind == FSD_NEVFS) {
        parsed = fsd_journal_load(&state);
        if (parsed == 0 && state.overlay.generation != 0) {
            state.directory_generation = state.overlay.generation + 1U;
        }
        if (parsed == 0
            && (state.overlay.primary_present || state.overlay.link_present)) {
            state.nodes[FSD_OVERLAY_NODE] = (FsdNode){
                .name = state.overlay.primary_present
                    ? state.overlay.primary : state.overlay.link,
                .name_length = state.overlay.primary_present
                    ? state.overlay.primary_length : state.overlay.link_length,
                .parent = state.overlay.parent,
                .kind = NEVA_FS_KIND_FILE,
                .active = 1,
                .mode = 0644,
                .generation = 1,
            };
        }
    }
    if (parsed == 0 && state.kind == FSD_NEVFS && !state.nevfs_native
        && state.tree_reserved) {
        state.tree.io = (FsdTreeIo){.context = &state, .transfer = fsd_tree_transfer,
            .flush = fsd_tree_flush, .directory = fsd_tree_directory};
        parsed = fsd_tree_load(&state.tree);
        if (parsed == 0) {
            fsd_tree_publish(&state);
            neva_log_ok("SILT_WRITABLE_TREE: ready (16 entries, 8 files, 8 KiB/file)");
        }
    }
    if (parsed < 0) {
        neva_log_u64(NEVA_LOG_ERR, "FSD: FAIL parse kind=", state.kind);
        sys_exit(1);
    }
    uint32_t port = fsd_startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    state.health_generation = startup->instance_generation;
    uint32_t binding = neva_activation_bind();
    if (!port || !binding || !notify_ready()) {
        neva_log_err("FSD: FAIL activation");
        sys_exit(1);
    }
    int pager_test = fsd_initialize_pager_administration(&state, port);
    if (pager_test != 0) {
        neva_log_u64(NEVA_LOG_ERR, "PAGER_TEST: FAIL stage=",
                     (uint64_t)pager_test);
        sys_exit(1);
    }
    neva_log_ok("PAGER_TEST: PASS");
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
        NevaStatus status;
        if (call.interface_id == NEVA_MOUNT_PROVIDER_INTERFACE_ID) {
            status = fsd_serve_mount(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_DIRECTORY_INTERFACE_ID) {
            status = fsd_serve_directory(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_FILE_INTERFACE_ID) {
            status = fsd_serve_file(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_PAGER_FILE_INTERFACE_ID) {
            status = fsd_serve_pager(&state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_PAGER_INTERFACE_ID) {
            status = fsd_serve_page_fault(&state, &call);
        } else {
            status = NEVA_STATUS_BAD_HANDLE;
        }
        (void)sys_service_reply(binding, call.invocation,
                                (uint64_t)(int64_t)status, reply_handle);
        // Successful reply transfer already consumed this token; closing the
        // stale token is harmless and also covers a failed receiver admission.
        if (reply_handle) (void)sys_handle_close(reply_handle);
    }
}
