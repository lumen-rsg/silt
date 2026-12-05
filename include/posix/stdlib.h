#pragma once

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <stdlib.h>
#pragma GCC diagnostic pop

int posix_openpt(int flags);
int grantpt(int descriptor);
int unlockpt(int descriptor);
char* ptsname(int descriptor);
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);
int mkstemp(char* template_path);
int mkostemp(char* template_path, int flags);
char* mkdtemp(char* template_path);
void* reallocarray(void* pointer, size_t count, size_t size);
char* secure_getenv(const char* name);
