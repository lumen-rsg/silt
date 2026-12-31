#include "fsd_internal.h"

#define FSD_IDLE_FLUSH_MS 50ULL

typedef struct {
    FsdState* state;
    uint32_t port;
    uint32_t binding;
    uint32_t worker_id;
} FsdWorkerArgs;

// Keep 467+ KiB FsdState in zero-initialized .bss (not .data) so fsd.elf
// stays compact and BOOT_BUNDLE SHA-256 stays fast.
static FsdState g_state;
static _Alignas(16) uint8_t g_worker_stack[32768];
static FsdWorkerArgs g_worker_args;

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

static uint64_t fsd_idle_flush_deadline(const FsdState* state) {
    if (!state || !state->nevfs_native || !state->system) {
        return NEVA_DEADLINE_INFINITE;
    }
    if (!nevfs_has_pending_dirty(&state->nevfs) && !fsd_bcache_has_dirty()) {
        return NEVA_DEADLINE_INFINITE;
    }
    uint64_t now_ms = sys_rpc(state->system, SYSTEM_RPC_UPTIME, 0, 0);
    if ((int64_t)now_ms < 0) return NEVA_DEADLINE_INFINITE;
    return (now_ms + FSD_IDLE_FLUSH_MS) * 1000000ULL;
}

static void fsd_serve_loop(FsdState* state, uint32_t port, uint32_t binding,
                           uint32_t worker_id) {
    while (1) {
        uint64_t deadline = (worker_id == 0U)
            ? fsd_idle_flush_deadline(state) : NEVA_DEADLINE_INFINITE;
        NevaServiceInvocation call = sys_service_recv(binding, deadline);
        if (call.status == NEVA_STATUS_TIMED_OUT) {
            if (worker_id == 0U && state->nevfs_native) {
                (void)fsd_nevfs_sync_unlocked(state);
            }
            continue;
        }
        if (call.status == NEVA_STATUS_WOULD_BLOCK
            || call.status == NEVA_STATUS_CANCELLED) {
            continue;
        }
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
            status = fsd_serve_mount(state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_DIRECTORY_INTERFACE_ID) {
            status = fsd_serve_directory(state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_FILE_INTERFACE_ID) {
            status = fsd_serve_file(state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_PAGER_FILE_INTERFACE_ID) {
            status = fsd_serve_pager(state, port, &call, &reply_handle);
        } else if (call.interface_id == NEVA_PAGER_INTERFACE_ID) {
            status = fsd_serve_page_fault(state, &call, worker_id);
        } else {
            status = NEVA_STATUS_BAD_HANDLE;
        }
        // Neva's SYS_SERVICE_REPLY unconditionally consumes/releases
        // reply_handle across commit, transfer-failure, and cancel paths.
        (void)sys_service_reply(binding, call.invocation,
                                (uint64_t)(int64_t)status, reply_handle);
    }
}

static void fsd_worker_entry(uint64_t arg) {
    FsdWorkerArgs* w = (FsdWorkerArgs*)(uintptr_t)arg;
    fsd_serve_loop(w->state, w->port, w->binding, w->worker_id);
    sys_thread_exit(0, 0, 0);
}

void main(int argc, char* argv[]) {
    g_state.health_generation = 1;
    g_state.directory_generation = 1;

    if (argc < 1 || !argv[0]) {
        neva_log_err("FSD: FAIL argv");
        sys_exit(1);
    }
    if (strcmp(argv[0], "fat32") == 0) g_state.kind = FSD_FAT32;
    else if (strcmp(argv[0], "ext4") == 0) g_state.kind = FSD_EXT4;
    else if (strcmp(argv[0], "nevfs") == 0) g_state.kind = FSD_NEVFS;
    else {
        neva_log_err("FSD: FAIL kind");
        sys_exit(1);
    }
    g_state.volume = fsd_startup_handle("volume", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (!g_state.volume) {
        neva_log_err("FSD: FAIL volume");
        sys_exit(1);
    }
    g_state.system = fsd_startup_handle("system", NEVA_OBJECT_SYSTEM);
    if (fsd_open_block_queue(&g_state) < 0) {
        neva_log_err("FSD: FAIL queue");
        sys_exit(1);
    }
    int parsed = g_state.kind == FSD_FAT32 ? fsd_parse_fat32(&g_state)
        : g_state.kind == FSD_EXT4 ? fsd_parse_ext4(&g_state)
                                   : fsd_parse_nevfs(&g_state);
    if (parsed == 0) {
        parsed = g_state.kind == FSD_FAT32 ? fsd_init_fat32_nodes(&g_state)
            : g_state.kind == FSD_EXT4 ? fsd_init_ext4_nodes(&g_state)
                                       : fsd_init_nevfs_nodes(&g_state);
    }
    if (parsed == 0 && g_state.kind == FSD_NEVFS && g_state.nevfs_native) {
        if (g_state.nevfs.journal_replayed) {
            neva_log_warn("NEVFS_JOURNAL_RECOVERY: replayed committed transaction");
        }
        neva_log_ok("SILT_WRITABLE_TREE: ready (nevfs native rw)");
    } else if (parsed == 0 && g_state.kind == FSD_NEVFS) {
        parsed = fsd_journal_load(&g_state);
        if (parsed == 0 && g_state.overlay.generation != 0) {
            g_state.directory_generation = g_state.overlay.generation + 1U;
        }
        if (parsed == 0
            && (g_state.overlay.primary_present || g_state.overlay.link_present)) {
            g_state.nodes[FSD_OVERLAY_NODE] = (FsdNode){
                .name = g_state.overlay.primary_present
                    ? g_state.overlay.primary : g_state.overlay.link,
                .name_length = g_state.overlay.primary_present
                    ? g_state.overlay.primary_length : g_state.overlay.link_length,
                .parent = g_state.overlay.parent,
                .kind = NEVA_FS_KIND_FILE,
                .active = 1,
                .mode = 0644,
                .generation = 1,
            };
        }
    }
    if (parsed == 0 && g_state.kind == FSD_NEVFS && !g_state.nevfs_native
        && g_state.tree_reserved) {
        g_state.tree.io = (FsdTreeIo){
            .context = &g_state,
            .transfer = fsd_tree_transfer,
            .flush = fsd_tree_flush,
            .directory = fsd_tree_directory,
        };
        parsed = fsd_tree_load(&g_state.tree);
        if (parsed == 0) {
            fsd_tree_publish(&g_state);
            neva_log_ok("SILT_WRITABLE_TREE: ready (16 entries, 8 files, 8 KiB/file)");
        }
    }
    if (parsed < 0) {
        neva_log_u64(NEVA_LOG_ERR, "FSD: FAIL parse kind=", g_state.kind);
        sys_exit(1);
    }
    uint32_t port = fsd_startup_handle("activation", NEVA_OBJECT_TYPE_SERVICE_PORT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    g_state.health_generation = startup->instance_generation;
    uint32_t binding = neva_activation_bind();
    if (!port || !binding || !notify_ready()) {
        neva_log_err("FSD: FAIL activation");
        sys_exit(1);
    }
    if (g_state.kind == FSD_NEVFS) {
        int pager_test = fsd_initialize_pager_administration(&g_state, port);
        if (pager_test != 0) {
            neva_log_u64(NEVA_LOG_ERR, "PAGER_TEST: FAIL stage=",
                         (uint64_t)pager_test);
            sys_exit(1);
        }
        neva_log_ok("PAGER_TEST: PASS");
        // Spawn a companion dispatch worker only for native NevFS (where all
        // handlers are lock-guarded) so page faults and cached reads are not
        // head-of-line blocked behind disk flushes or SHM maps.
        if (g_state.nevfs_native) {
            g_worker_args = (FsdWorkerArgs){
                .state = &g_state,
                .port = port,
                .binding = binding,
                .worker_id = 1U,
            };
            g_state.worker_stack_lo = (uintptr_t)g_worker_stack;
            g_state.worker_stack_hi =
                (uintptr_t)(g_worker_stack + sizeof(g_worker_stack));
            g_state.threaded = 1U;
            NevaThreadCreateV1 treq = {
                .magic = NEVA_THREAD_CREATE_MAGIC,
                .version = NEVA_THREAD_CREATE_VERSION,
                .size = sizeof(treq),
                .entry = (uint64_t)(uintptr_t)fsd_worker_entry,
                .stack = (uint64_t)(uintptr_t)(g_worker_stack + sizeof(g_worker_stack)),
                .arg = (uint64_t)(uintptr_t)&g_worker_args,
            };
            if (sys_thread_create(&treq) <= 0) {
                g_state.threaded = 0U;
            }
        }
    }
    fsd_serve_loop(&g_state, port, binding, 0U);
}
