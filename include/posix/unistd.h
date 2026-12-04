#pragma once

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <unistd.h>
#pragma GCC diagnostic pop

pid_t getsid(pid_t process);
pid_t getpgid(pid_t process);
int execvp(const char* file, char* const argv[]);
unsigned int sleep(unsigned int seconds);
int getentropy(void* buffer, size_t length);
int ftruncate(int descriptor, off_t length);
int unlinkat(int directory, const char* path, int flags);
int access(const char* path, int mode);
int fchdir(int descriptor);
int fdatasync(int descriptor);
void sync(void);
