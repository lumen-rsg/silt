#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "libneva.h"

void
weston_silt_console_puts(const char *s)
{
    if (!s || !*s || isatty(STDERR_FILENO))
        return;

    NevaStartupHandleV1 rec;
    uint32_t con = 1U;
    if (neva_startup_find("console", &rec) == NEVA_STATUS_OK && rec.handle)
        con = rec.handle;

    (void)sys_rpc(con, CONSOLE_RPC_PRINT, (uintptr_t)s, strlen(s));
}
