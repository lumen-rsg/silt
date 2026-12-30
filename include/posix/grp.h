#pragma once

#include <sys/types.h>

struct group {
    char* gr_name;
    char* gr_passwd;
    gid_t gr_gid;
    char** gr_mem;
};

struct group* getgrgid(gid_t gid);
struct group* getgrnam(const char* name);
void setgrent(void);
struct group* getgrent(void);
void endgrent(void);
int setgroups(int ngroups, const gid_t* grouplist);
int initgroups(const char* user, gid_t group);
