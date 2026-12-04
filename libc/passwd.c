#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char g_passwd_buf[2048];
static struct passwd g_passwd_entry;
static char g_group_buf[2048];
static struct group g_group_entry;
static char* g_group_members[16];

static int read_etc_file(const char* path, char* buf, size_t capacity) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t total = 0;
    while (total + 1 < capacity) {
        ssize_t n = read(fd, buf + total, capacity - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    return 0;
}

static char* next_field(char** cursor, char sep) {
    char* start = *cursor;
    if (!start) return NULL;
    char* end = strchr(start, sep);
    if (end) {
        *end = '\0';
        *cursor = end + 1;
    } else {
        *cursor = NULL;
    }
    return start;
}

static struct passwd* find_passwd(const char* name, uid_t uid, int by_name) {
    if (read_etc_file("/etc/passwd", g_passwd_buf, sizeof(g_passwd_buf)) < 0) {
        return NULL;
    }
    char* line = g_passwd_buf;
    while (line && *line) {
        char* nl = strchr(line, '\n');
        if (nl) *nl++ = '\0';
        if (line[0] && line[0] != '#') {
            char* cur = line;
            char* pw_name = next_field(&cur, ':');
            char* pw_passwd = next_field(&cur, ':');
            char* uid_str = next_field(&cur, ':');
            char* gid_str = next_field(&cur, ':');
            char* pw_gecos = next_field(&cur, ':');
            char* pw_dir = next_field(&cur, ':');
            char* pw_shell = next_field(&cur, ':');
            if (pw_name && uid_str && gid_str) {
                uid_t entry_uid = (uid_t)strtoul(uid_str, NULL, 10);
                gid_t entry_gid = (gid_t)strtoul(gid_str, NULL, 10);
                if ((by_name && strcmp(pw_name, name) == 0) || (!by_name && entry_uid == uid)) {
                    g_passwd_entry.pw_name = pw_name;
                    g_passwd_entry.pw_passwd = pw_passwd ? pw_passwd : "";
                    g_passwd_entry.pw_uid = entry_uid;
                    g_passwd_entry.pw_gid = entry_gid;
                    g_passwd_entry.pw_gecos = pw_gecos ? pw_gecos : "";
                    g_passwd_entry.pw_dir = pw_dir ? pw_dir : "/";
                    if (pw_shell && strcmp(pw_shell, "/bin/shell") == 0
                        && access("/bin/shell", X_OK) != 0) {
                        g_passwd_entry.pw_shell = "/bin/sh";
                    } else {
                        g_passwd_entry.pw_shell = pw_shell ? pw_shell : "/bin/sh";
                    }
                    return &g_passwd_entry;
                }
            }
        }
        line = nl;
    }
    return NULL;
}

struct passwd* getpwuid(uid_t uid) {
    return find_passwd(NULL, uid, 0);
}

struct passwd* getpwnam(const char* name) {
    if (!name) return NULL;
    return find_passwd(name, 0, 1);
}

void setpwent(void) {}
struct passwd* getpwent(void) { return NULL; }
void endpwent(void) {}

static struct group* find_group(const char* name, gid_t gid, int by_name) {
    if (read_etc_file("/etc/group", g_group_buf, sizeof(g_group_buf)) < 0) {
        return NULL;
    }
    char* line = g_group_buf;
    while (line && *line) {
        char* nl = strchr(line, '\n');
        if (nl) *nl++ = '\0';
        if (line[0] && line[0] != '#') {
            char* cur = line;
            char* gr_name = next_field(&cur, ':');
            char* gr_passwd = next_field(&cur, ':');
            char* gid_str = next_field(&cur, ':');
            char* mem_str = next_field(&cur, ':');
            if (gr_name && gid_str) {
                gid_t entry_gid = (gid_t)strtoul(gid_str, NULL, 10);
                if ((by_name && strcmp(gr_name, name) == 0) || (!by_name && entry_gid == gid)) {
                    size_t m = 0;
                    while (mem_str && *mem_str && m + 1 < sizeof(g_group_members) / sizeof(g_group_members[0])) {
                        char* member = next_field(&mem_str, ',');
                        if (member && *member) g_group_members[m++] = member;
                    }
                    g_group_members[m] = NULL;
                    g_group_entry.gr_name = gr_name;
                    g_group_entry.gr_passwd = gr_passwd ? gr_passwd : "";
                    g_group_entry.gr_gid = entry_gid;
                    g_group_entry.gr_mem = g_group_members;
                    return &g_group_entry;
                }
            }
        }
        line = nl;
    }
    return NULL;
}

struct group* getgrgid(gid_t gid) {
    return find_group(NULL, gid, 0);
}

struct group* getgrnam(const char* name) {
    if (!name) return NULL;
    return find_group(name, 0, 1);
}

void setgrent(void) {}
struct group* getgrent(void) { return NULL; }
void endgrent(void) {}
int initgroups(const char* user, gid_t group) {
    (void)user;
    (void)group;
    return 0;
}
