// named — bounded EL0 service discovery and catalog-view policy.

#include "libneva.h"
#include "named.h"

#define INITD_CONTROL_READY 1U

typedef struct {
    const char* name;
    uint32_t handle;
    uint32_t rights;
} NamedEntry;

static NamedEntry g_entries[NEVA_NAMED_MAX_ENTRIES];
static uint32_t g_entry_count;
static volatile uint32_t g_sys_ready;
static volatile uint32_t g_admin_ready;
_Alignas(16) static uint8_t g_sys_stack[8192];
_Alignas(16) static uint8_t g_admin_stack[8192];

static int spawn_view_thread(void (*entry)(uint64_t), uint8_t* stack,
                             size_t stack_size) {
    NevaThreadCreateV1 req = {
        .magic = NEVA_THREAD_CREATE_MAGIC,
        .version = NEVA_THREAD_CREATE_VERSION,
        .size = sizeof(req),
        .entry = (uint64_t)(uintptr_t)entry,
        .stack = (uint64_t)(uintptr_t)(stack + stack_size),
    };
    return sys_thread_create(&req) > 0 ? 0 : -1;
}

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int canonical_name(const char* name, uint32_t bytes) {
    if (!name || bytes < 2 || bytes > NEVA_NAMED_NAME_MAX + 1U
        || name[bytes - 1U] != '\0') {
        return 0;
    }
    for (uint32_t index = 0; index + 1U < bytes; index++) {
        char c = name[index];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
              || (c >= '0' && c <= '9') || c == '.' || c == '_'
              || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static void add_entry(const char* name, uint32_t rights) {
    uint32_t handle = startup_handle(name, 0);
    if (!handle || g_entry_count >= NEVA_NAMED_MAX_ENTRIES) return;
    g_entries[g_entry_count++] = (NamedEntry){
        .name = name,
        .handle = handle,
        .rights = rights | HANDLE_RIGHT_TRANSFER,
    };
}

static uint32_t bind_view(const char* port_name) {
    uint32_t port = startup_handle(port_name, NEVA_OBJECT_TYPE_SERVICE_PORT);
    uint32_t domain = startup_handle("domain", NEVA_OBJECT_TYPE_SERVICE_DOMAIN);
    if (!port || !domain) return NEVA_INVALID_HANDLE;
    NevaServicePortInfoV1 info;
    if ((NevaStatus)(int64_t)sys_rpc(
            port, SERVICE_PORT_RPC_QUERY, (uint64_t)(uintptr_t)&info,
            sizeof(info)) != NEVA_STATUS_OK) {
        return NEVA_INVALID_HANDLE;
    }
    NevaServicePortBindV1 bind = {
        .magic = NEVA_SERVICE_BIND_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(bind),
        .expected_generation = info.generation,
        .domain_handle = domain,
    };
    int64_t binding = (int64_t)sys_rpc(
        port, SERVICE_PORT_RPC_BIND, (uint64_t)(uintptr_t)&bind, sizeof(bind));
    return binding > 0 && binding <= UINT32_MAX ? (uint32_t)binding
                                                : NEVA_INVALID_HANDLE;
}

static void notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    if (!control || result.status != NEVA_STATUS_OK) sys_exit(1);
}

static void serve(uint32_t binding, NevaNamedView view) {
    NevaServiceInvocation invocation = sys_service_recv(
        binding, NEVA_DEADLINE_INFINITE);
    if (invocation.status != NEVA_STATUS_OK) return;

    if (invocation.method == NAMED_RPC_COUNT) {
        uint64_t result = view == NEVA_NAMED_VIEW_ADMIN
            ? g_entry_count : (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        (void)sys_service_reply(binding, invocation.invocation, result, 0);
        return;
    }
    if (invocation.method != NAMED_RPC_LOOKUP
        || view == NEVA_NAMED_VIEW_SYSTEM
        || !canonical_name((const char*)(uintptr_t)invocation.arg0,
                           invocation.payload_length)) {
        (void)sys_service_reply(
            binding, invocation.invocation,
            (uint64_t)(int64_t)(invocation.method == NAMED_RPC_LOOKUP
                ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_INVALID_ARGUMENT),
            0);
        return;
    }

    const char* name = (const char*)(uintptr_t)invocation.arg0;
    for (uint32_t index = 0; index < g_entry_count; index++) {
        if (strcmp(name, g_entries[index].name) != 0) continue;
        uint32_t duplicate = sys_handle_dup(
            g_entries[index].handle, g_entries[index].rights);
        if (!duplicate) {
            (void)sys_service_reply(
                binding, invocation.invocation,
                (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
            return;
        }
        NevaStatus status = sys_service_reply(
            binding, invocation.invocation, NEVA_STATUS_OK, duplicate);
        if (status != NEVA_STATUS_OK) (void)sys_handle_close(duplicate);
        return;
    }
    (void)sys_service_reply(
        binding, invocation.invocation,
        (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
}

static void system_view_thread(uint64_t arg) {
    (void)arg;
    uint32_t binding = bind_view("system.port");
    if (!binding) {
        neva_println("named: system binding failed");
        sys_exit(1);
    }
    __atomic_store_n(&g_sys_ready, 1U, __ATOMIC_RELEASE);
    for (;;) {
        serve(binding, NEVA_NAMED_VIEW_SYSTEM);
    }
}

static void admin_view_thread(uint64_t arg) {
    (void)arg;
    uint32_t binding = bind_view("admin.port");
    if (!binding) {
        neva_println("named: admin binding failed");
        sys_exit(1);
    }
    __atomic_store_n(&g_admin_ready, 1U, __ATOMIC_RELEASE);
    for (;;) {
        serve(binding, NEVA_NAMED_VIEW_ADMIN);
    }
}

void main(void) {
    uint32_t system_handle = startup_handle("system", 0);
    uint32_t public_binding = bind_view("public.port");
    if (!system_handle || !public_binding) {
        neva_log_err("named: bootstrap binding failed");
        sys_exit(1);
    }

    add_entry("console", HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
    add_entry("auth", HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
    add_entry("tcpip", HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);
    add_entry("power", HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC);

    if (spawn_view_thread(system_view_thread, g_sys_stack, sizeof(g_sys_stack)) < 0
        || spawn_view_thread(admin_view_thread, g_admin_stack,
                             sizeof(g_admin_stack)) < 0) {
        neva_log_err("named: view thread spawn failed");
        sys_exit(1);
    }
    while (!__atomic_load_n(&g_sys_ready, __ATOMIC_ACQUIRE)
           || !__atomic_load_n(&g_admin_ready, __ATOMIC_ACQUIRE)) {
        sys_yield();
    }

    neva_log_ok("NAMED_READY: PASS");
    notify_ready();
    while (1) {
        serve(public_binding, NEVA_NAMED_VIEW_PUBLIC);
    }
}
