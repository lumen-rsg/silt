#pragma once

#include <stddef.h>
#include <stdint.h>

// The layout is the Silt libc contract consumed by directory enumeration.
// DIR remains opaque so its remote enumeration cursor can evolve without an
// application ABI change.
typedef struct SiltDirectory DIR;

struct dirent {
    uint64_t d_ino;
    uint8_t d_type;
    char d_name[256];
};

#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12
#define DT_WHT 14

#ifndef IFTODT
#define IFTODT(mode) (((mode) & 0170000) >> 12)
#endif

DIR* opendir(const char* path);
DIR* fdopendir(int descriptor);
int dirfd(DIR* directory);
struct dirent* readdir(DIR* directory);
int closedir(DIR* directory);
void rewinddir(DIR* directory);
