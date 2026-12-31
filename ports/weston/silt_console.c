#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "libneva.h"

void
weston_silt_console_puts(const char *s)
{
    if (!s || !*s)
        return;

    static int cached_isatty = -1;
    if (cached_isatty < 0)
        cached_isatty = isatty(STDERR_FILENO) ? 1 : 0;
    if (cached_isatty)
        return;

    static uint32_t cached_con = 0U;
    uint32_t con = __atomic_load_n(&cached_con, __ATOMIC_ACQUIRE);
    if (!con) {
        NevaStartupHandleV1 rec;
        con = 1U;
        if (neva_startup_find("console", &rec) == NEVA_STATUS_OK && rec.handle)
            con = rec.handle;
        __atomic_store_n(&cached_con, con, __ATOMIC_RELEASE);
    }

    (void)sys_rpc(con, CONSOLE_RPC_PRINT, (uintptr_t)s, strlen(s));
}
