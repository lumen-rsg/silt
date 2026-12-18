#include "runtime.h"

int main(void) {
    uint32_t system = silt_startup_handle("system", NEVA_OBJECT_SYSTEM);
    uint64_t memory[4] = { 0 };
    if (!system || sys_rpc(
            system, SYSTEM_RPC_MEM_INFO,
            (uint64_t)(uintptr_t)memory, sizeof(memory)) != 4) {
        neva_println("sysinfo: system capability unavailable");
        return 1;
    }
    neva_println("OS: Silt 0.1.0");
    neva_println("Kernel: Neva 0.1.0");
#ifdef __mips__
    neva_println("Architecture: mips32");
#else
    neva_println("Architecture: aarch64");
#endif
    neva_print("CPU: ");
    neva_print_int(sys_rpc(system, SYSTEM_RPC_GET_CPU_ID, 0, 0));
    neva_println(" (current)");
    neva_print("Uptime: ");
    neva_print_int(sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0));
    neva_println(" ms");
    uint64_t rtc_status = sys_rpc(system, SYSTEM_RPC_RTC_STATUS, 0, 0);
    uint64_t rt_ns = sys_rpc(system, SYSTEM_RPC_REALTIME_NS, 0, 0);
    if ((rtc_status & NEVA_RTC_STATUS_READY) != 0 && (int64_t)rt_ns > 0) {
        neva_print("RTC: pl031 (");
        neva_print_int(rt_ns / 1000000000ULL);
        neva_println(" s)");
    } else {
        neva_println("RTC: unavailable");
    }
    neva_print("Memory: ");
    neva_print_int(memory[3] - memory[2]);
    neva_print(" / ");
    neva_print_int(memory[3]);
    neva_println(" pages");
    neva_print("Identity: uid=");
    neva_print_int(neva_geteuid());
    neva_println("");
    return 0;
}
