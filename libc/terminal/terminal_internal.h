#pragma once

#include "libneva.h"
#include "../silt_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

// tty_io.c
int silt_terminal_error(NevaStatus status);
NevaStatus silt_terminal_wait_until(uint32_t tty, uint64_t epoch, uint64_t deadline);
NevaStatus silt_terminal_wait(uint32_t tty, uint64_t epoch);
