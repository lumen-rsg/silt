#pragma once

#include <stddef.h>
#include <sys/types.h>

#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS
#define MAP_FAILED    ((void*)-1)

#define MFD_CLOEXEC       0x0001U
#define MFD_ALLOW_SEALING 0x0002U

#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

void* mmap(void* address, size_t length, int protection, int flags,
           int descriptor, long offset);
int munmap(void* address, size_t length);
int mprotect(void* address, size_t length, int protection);
int msync(void* address, size_t length, int flags);
int memfd_create(const char* name, unsigned int flags);
int shm_open(const char* name, int oflag, mode_t mode);
int shm_unlink(const char* name);
