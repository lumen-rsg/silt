#include "libneva.h"

static uint32_t rescue_startup_handle(const char* name) {
    NevaStartupHandleV1 record;
    return neva_startup_find(name, &record) == NEVA_STATUS_OK
        ? record.handle : NEVA_INVALID_HANDLE;
}

static void rescue_print_mem(uint32_t system) {
    if (!system) {
        neva_println("mem: system capability unavailable");
        return;
    }
    uint64_t info[4] = { 0 };
    if ((int64_t)sys_rpc(system, SYSTEM_RPC_MEM_INFO,
                         (uint64_t)(uintptr_t)info, sizeof(info)) < 0) {
        neva_println("mem: query failed");
        return;
    }
    neva_print("heap_used=");
    neva_print_int(info[0]);
    neva_print(" heap_size=");
    neva_print_int(info[1]);
    neva_print(" pmm_free_pages=");
    neva_print_int(info[2]);
    neva_print(" pmm_total_pages=");
    neva_print_int(info[3]);
    neva_putc('\n');
}

static void rescue_print_ps(uint32_t system) {
    if (!system) {
        neva_println("ps: system capability unavailable");
        return;
    }
    NevaProcInfoExV1 procs[32];
    int64_t count = (int64_t)sys_rpc(
        system, SYSTEM_RPC_PROC_LIST_EX,
        (uint64_t)(uintptr_t)procs, sizeof(procs));
    if (count < 0) {
        neva_println("ps: query failed");
        return;
    }
    if (count > 32) count = 32;
    neva_println("PID\tPPID\tUID\tSTATE\tCOMM");
    for (int64_t i = 0; i < count; i++) {
        neva_print_int(procs[i].pid);
        neva_putc('\t');
        neva_print_int(procs[i].parent_pid);
        neva_putc('\t');
        neva_print_int(procs[i].uid);
        neva_putc('\t');
        neva_print_int(procs[i].state);
        neva_putc('\t');
        procs[i].comm[15] = '\0';
        neva_println(procs[i].comm[0] ? procs[i].comm : "-");
    }
}

// Initd's graph is gone. This sealed nsh mode needs only the bootstrap console
// (and optional system capability for diagnostics/reboot); it must not wait
// for ttyd, a namespace provider, or the session manager.
void main(void) {
    uint32_t system = rescue_startup_handle("system");

    neva_println("RESCUE_MODE: initd death recovered");
    neva_println("nsh: sealed recovery mode (console only)");
    char line[128];
    for (;;) {
        neva_print("nsh[rescue]> ");
        if (neva_readline(line, sizeof(line)) <= 0) continue;
        if (strcmp(line, "help") == 0) {
            neva_println("Commands: help, about, status, uptime, mem, ps, echo <text>, reboot, halt");
        } else if (strcmp(line, "about") == 0) {
            neva_println("nsh: Neva recovery shell; service graph unavailable");
        } else if (strcmp(line, "status") == 0) {
            neva_println("NSH_RESCUE_STATUS: console available; initd unavailable");
        } else if (strcmp(line, "uptime") == 0) {
            if (!system) {
                neva_println("uptime: system capability unavailable");
            } else {
                uint64_t ms = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
                neva_print("uptime_ms=");
                neva_print_int(ms);
                neva_putc('\n');
            }
        } else if (strcmp(line, "mem") == 0) {
            rescue_print_mem(system);
        } else if (strcmp(line, "ps") == 0) {
            rescue_print_ps(system);
        } else if (strcmp(line, "reboot") == 0) {
            if (!system) {
                neva_println("reboot: system capability unavailable");
            } else {
                neva_println("rescue: requesting system reboot");
                (void)sys_rpc(system, SYSTEM_RPC_REBOOT, 0, 0);
                neva_println("reboot: failed or denied");
            }
        } else if (strcmp(line, "halt") == 0 || strcmp(line, "poweroff") == 0) {
            if (!system) {
                neva_println("halt: system capability unavailable");
            } else {
                neva_println("rescue: requesting system poweroff");
                (void)sys_rpc(system, SYSTEM_RPC_POWEROFF, 0, 0);
                neva_println("halt: failed or denied");
            }
        } else if (strncmp(line, "echo ", 5) == 0) {
            neva_println(line + 5);
        } else {
            neva_println("nsh: command unavailable in sealed recovery mode");
        }
    }
}
