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
int truncate(const char* path, off_t length);
int unlinkat(int directory, const char* path, int flags);
int access(const char* path, int mode);
int fchdir(int descriptor);
int fdatasync(int descriptor);
void sync(void);
ssize_t readlink(const char* path, char* buffer, size_t size);
ssize_t readlinkat(int directory, const char* path, char* buffer, size_t size);
int link(const char* target, const char* linkpath);
int linkat(int olddir, const char* oldpath, int newdir, const char* newpath, int flags);
int symlink(const char* target, const char* linkpath);
int symlinkat(const char* target, int newdir, const char* linkpath);
int chown(const char* path, uid_t owner, gid_t group);
int fchown(int descriptor, uid_t owner, gid_t group);
int lchown(const char* path, uid_t owner, gid_t group);
int fchownat(int directory, const char* path, uid_t owner, gid_t group, int flags);
int gethostname(char* name, size_t length);
char* getpass(const char* prompt);
long syscall(long number, ...);
extern char** environ;
