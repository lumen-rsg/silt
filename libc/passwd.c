#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char g_passwd_line[512];
static struct passwd g_passwd_entry;
static char g_group_line[512];
static struct group g_group_entry;
static char* g_group_members[16];

static int parse_u32_id(const char* str, uint32_t* out) {
    if (!str || str[0] < '0' || str[0] > '9') return -1;
    errno = 0;
    char* end = NULL;
    unsigned long val = strtoul(str, &end, 10);
    if (errno != 0 || !end || *end != '\0' || val > UINT32_MAX) return -1;
    *out = (uint32_t)val;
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

// Stream one line (discarding remainder if longer than capacity - 1).
static int read_next_line(FILE* fp, char* buf, size_t capacity) {
    if (!fgets(buf, (int)capacity, fp)) return 0;
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1U] == '\n') {
        buf[len - 1U] = '\0';
    } else {
        int ch;
        while ((ch = fgetc(fp)) != EOF && ch != '\n') {}
    }
    return 1;
}

static struct passwd* find_passwd(const char* name, uid_t uid, int by_name) {
    FILE* fp = fopen("/etc/passwd", "r");
    if (!fp) return NULL;
    while (read_next_line(fp, g_passwd_line, sizeof(g_passwd_line))) {
        char* line = g_passwd_line;
        if (line[0] == '\0' || line[0] == '#') continue;
        char* cur = line;
        char* pw_name = next_field(&cur, ':');
        char* pw_passwd = next_field(&cur, ':');
        char* uid_str = next_field(&cur, ':');
        char* gid_str = next_field(&cur, ':');
        char* pw_gecos = next_field(&cur, ':');
        char* pw_dir = next_field(&cur, ':');
        char* pw_shell = next_field(&cur, ':');
        uint32_t entry_uid = 0;
        uint32_t entry_gid = 0;
        if (!pw_name || !pw_name[0]
            || parse_u32_id(uid_str, &entry_uid) < 0
            || parse_u32_id(gid_str, &entry_gid) < 0) {
            continue;
        }
        if ((by_name && strcmp(pw_name, name) == 0)
            || (!by_name && (uid_t)entry_uid == uid)) {
            fclose(fp);
            g_passwd_entry.pw_name = pw_name;
            g_passwd_entry.pw_passwd = pw_passwd ? pw_passwd : "";
            g_passwd_entry.pw_uid = (uid_t)entry_uid;
            g_passwd_entry.pw_gid = (gid_t)entry_gid;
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
    fclose(fp);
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
    FILE* fp = fopen("/etc/group", "r");
    if (!fp) return NULL;
    while (read_next_line(fp, g_group_line, sizeof(g_group_line))) {
        char* line = g_group_line;
        if (line[0] == '\0' || line[0] == '#') continue;
        char* cur = line;
        char* gr_name = next_field(&cur, ':');
        char* gr_passwd = next_field(&cur, ':');
        char* gid_str = next_field(&cur, ':');
        char* mem_str = next_field(&cur, ':');
        uint32_t entry_gid = 0;
        if (!gr_name || !gr_name[0] || parse_u32_id(gid_str, &entry_gid) < 0) {
            continue;
        }
        if ((by_name && strcmp(gr_name, name) == 0)
            || (!by_name && (gid_t)entry_gid == gid)) {
            fclose(fp);
            size_t m = 0;
            while (mem_str && *mem_str
                   && m + 1 < sizeof(g_group_members) / sizeof(g_group_members[0])) {
                char* member = next_field(&mem_str, ',');
                if (member && *member) g_group_members[m++] = member;
            }
            g_group_members[m] = NULL;
            g_group_entry.gr_name = gr_name;
            g_group_entry.gr_passwd = gr_passwd ? gr_passwd : "";
            g_group_entry.gr_gid = (gid_t)entry_gid;
            g_group_entry.gr_mem = g_group_members;
            return &g_group_entry;
        }
    }
    fclose(fp);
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
    gid_t list[16];
    int count = 0;
    list[count++] = group;
    if (user && user[0]) {
        FILE* fp = fopen("/etc/group", "r");
        if (fp) {
            char line[512];
            while (count < 16 && read_next_line(fp, line, sizeof(line))) {
                if (line[0] == '\0' || line[0] == '#') continue;
                char* cur = line;
                (void)next_field(&cur, ':');
                (void)next_field(&cur, ':');
                char* gid_str = next_field(&cur, ':');
                char* mem_str = next_field(&cur, ':');
                uint32_t entry_gid = 0;
                if (parse_u32_id(gid_str, &entry_gid) < 0 || !mem_str) continue;
                while (mem_str && *mem_str) {
                    char* member = next_field(&mem_str, ',');
                    if (member && strcmp(member, user) == 0) {
                        int dup = 0;
                        for (int i = 0; i < count; i++) {
                            if (list[i] == (gid_t)entry_gid) { dup = 1; break; }
                        }
                        if (!dup && count < 16) list[count++] = (gid_t)entry_gid;
                        break;
                    }
                }
            }
            fclose(fp);
        }
    }
    return setgroups(count, list);
}
