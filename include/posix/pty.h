#pragma once

#include <sys/ioctl.h>
#include <termios.h>

int openpty(int* amaster, int* aslave, char* name,
            const struct termios* termp, const struct winsize* winp);
