#pragma once

#include <stddef.h>

#define PROT_NONE  0x0
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4

#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS
#define MAP_FAILED    ((void*)-1)

// dash includes this header for portability but does not use mappings in the
// current SMALL configuration. The declarations define Silt's future libc
// surface without claiming that the adapter is implemented yet.
void* mmap(void* address, size_t length, int protection, int flags,
           int descriptor, long offset);
int munmap(void* address, size_t length);
