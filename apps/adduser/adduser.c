//
// adduser — Add a new user (root only)
//
// Usage: adduser <username>
//

#include "libneva.h"

#define ADDUSER_NAME_MAX 32U
#define ADDUSER_UID_MIN 1000U
#define ADDUSER_UID_MAX 59999U
#define ADDUSER_FILE_MAX (1024U * 1024U)

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    int overflow;
} SafeBuf;

static void sbuf_init(SafeBuf* sb, char* data, size_t cap) {
    sb->data = data;
    sb->len = 0;
    sb->cap = cap;
    sb->overflow = (cap == 0);
    if (cap > 0) sb->data[0] = '\0';
}

static void sbuf_append_bytes(SafeBuf* sb, const char* src, size_t n) {
    if (sb->overflow || n > sb->cap - 1U - sb->len) {
        sb->overflow = 1;
        return;
    }
    if (n > 0) memcpy(sb->data + sb->len, src, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sbuf_append_str(SafeBuf* sb, const char* s) {
    sbuf_append_bytes(sb, s, strlen(s));
}

static void sbuf_append_char(SafeBuf* sb, char c) {
    sbuf_append_bytes(sb, &c, 1U);
}

static void sbuf_append_u32(SafeBuf* sb, uint32_t value) {
    char num[16];
    int_to_str_buf((uint64_t)value, num, (int)sizeof(num));
    sbuf_append_str(sb, num);
}

// Strict POSIX username validation: ^[a-z_][a-z0-9_-]{0,31}$
static int is_valid_username(const char* name) {
    if (!name || name[0] == '\0') return 0;
    char first = name[0];
    if (!((first >= 'a' && first <= 'z') || first == '_')) return 0;
    size_t len = 1U;
    while (name[len] != '\0') {
        if (len >= ADDUSER_NAME_MAX) return 0;
        char c = name[len];
        int ok = (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9')
            || c == '_' || c == '-';
        if (!ok) return 0;
        len++;
    }
    return 1;
}

static char* alloc_pages(size_t bytes, size_t* mapped_out) {
    if (bytes == 0 || bytes > ADDUSER_FILE_MAX + USER_PAGE_SIZE) return NULL;
    size_t rounded = (bytes + (size_t)USER_PAGE_SIZE - 1U)
        & ~((size_t)USER_PAGE_SIZE - 1U);
    if (rounded < bytes) return NULL;
    void* p = sys_mmap(
        NULL, rounded, (VmProt)(VM_PROT_READ | VM_PROT_WRITE),
        VM_MAP_PRIVATE | VM_MAP_ANONYMOUS | VM_MAP_DONTFORK, 0, 0);
    if (p == NEVA_MAP_FAILED) return NULL;
    *mapped_out = rounded;
    return (char*)p;
}

static void free_pages(char* ptr, size_t mapped, int sensitive) {
    if (!ptr || mapped == 0) return;
    if (sensitive) neva_secure_clear(ptr, mapped);
    (void)sys_munmap(ptr, mapped);
}

static void vfs_close_handle(uint32_t h) {
    if (h == 0 || h == UINT32_MAX) return;
    (void)sys_rpc(h, FILE_RPC_CLOSE, 0, 0);
    (void)sys_handle_close(h);
}

// Read entire file dynamically into page-backed memory. Returns 0 on success,
// 1 if the file does not exist (out_buf=NULL, out_len=0), or -1 on error.
static int vfs_read_all(uint32_t vfs_h, const char* path,
                        char** out_buf, size_t* out_len, size_t* out_mapped) {
    *out_buf = NULL;
    *out_len = 0;
    *out_mapped = 0;

    uint64_t opened = sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)(uintptr_t)path, 0);
    if (opened == 0 || opened > UINT32_MAX || (uint32_t)opened == UINT32_MAX) {
        return 1;
    }
    uint32_t rh = (uint32_t)opened;

    uint64_t fsize = sys_rpc(rh, FILE_RPC_SIZE, 0, 0);
    if ((int64_t)fsize < 0 || fsize > ADDUSER_FILE_MAX) {
        vfs_close_handle(rh);
        return -1;
    }

    size_t cap = (size_t)fsize + 1U;
    size_t mapped = 0;
    char* buf = alloc_pages(cap, &mapped);
    if (!buf) {
        vfs_close_handle(rh);
        return -1;
    }

    size_t total = 0;
    while (total < (size_t)fsize) {
        size_t chunk = (size_t)fsize - total;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        uint64_t rd = sys_rpc(
            rh, FILE_RPC_READ, (uint64_t)(uintptr_t)(buf + total),
            (uint64_t)chunk);
        if ((int64_t)rd < 0 || rd > chunk) {
            vfs_close_handle(rh);
            free_pages(buf, mapped, 1);
            return -1;
        }
        if (rd == 0) break;
        total += (size_t)rd;
    }
    vfs_close_handle(rh);

    buf[total] = '\0';
    *out_buf = buf;
    *out_len = total;
    *out_mapped = mapped;
    return 0;
}

static int vfs_write_all_handle(uint32_t wh, const char* data, size_t len) {
    size_t written = 0;
    while (written < len) {
        size_t chunk = len - written;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        uint64_t wr = sys_rpc(
            wh, FILE_RPC_WRITE, (uint64_t)(uintptr_t)(data + written),
            (uint64_t)chunk);
        if ((int64_t)wr < 0 || wr == 0 || wr > chunk) return -1;
        written += (size_t)wr;
    }
    return 0;
}

// Atomically replace path via temp file created with `mode` before any data is written.
static int vfs_write_atomic(uint32_t vfs_h, const char* path,
                            const char* tmp_path, const char* data,
                            size_t len, uint32_t mode) {
    (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);

    uint64_t created = sys_rpc(
        vfs_h, VFS_RPC_CREATE, (uint64_t)(uintptr_t)tmp_path, (uint64_t)mode);
    if (created == 0 || created > UINT32_MAX || (uint32_t)created == UINT32_MAX) {
        return -1;
    }
    uint32_t wh = (uint32_t)created;

    // Enforce restrictive permissions BEFORE writing any bytes.
    if (sys_rpc(wh, FILE_RPC_CHMOD, (uint64_t)mode, 0) == (uint64_t)-1) {
        vfs_close_handle(wh);
        (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);
        return -1;
    }

    if (vfs_write_all_handle(wh, data, len) < 0) {
        vfs_close_handle(wh);
        (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);
        return -1;
    }
    vfs_close_handle(wh);

    if ((int64_t)sys_rpc(vfs_h, VFS_RPC_RENAME,
                         (uint64_t)(uintptr_t)tmp_path,
                         (uint64_t)(uintptr_t)path) < 0) {
        (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);
        return -1;
    }
    return 0;
}

static int file_append_atomic(uint32_t vfs_h, const char* path,
                              const char* tmp_path, const char* data,
                              size_t len, uint32_t mode, int sensitive) {
    char* existing = NULL;
    size_t existing_len = 0;
    size_t existing_mapped = 0;
    int rrc = vfs_read_all(vfs_h, path, &existing, &existing_len, &existing_mapped);
    if (rrc < 0) return -1;

    size_t need_nl = (existing_len > 0 && existing[existing_len - 1U] != '\n') ? 1U : 0U;
    if (len > ADDUSER_FILE_MAX || existing_len > ADDUSER_FILE_MAX - len - need_nl) {
        free_pages(existing, existing_mapped, sensitive);
        return -1;
    }

    size_t total = existing_len + need_nl + len;
    size_t out_mapped = 0;
    char* out_buf = alloc_pages(total + 1U, &out_mapped);
    if (!out_buf) {
        free_pages(existing, existing_mapped, sensitive);
        return -1;
    }

    size_t pos = 0;
    if (existing_len > 0) {
        memcpy(out_buf, existing, existing_len);
        pos += existing_len;
    }
    if (need_nl) out_buf[pos++] = '\n';
    if (len > 0) {
        memcpy(out_buf + pos, data, len);
        pos += len;
    }
    out_buf[pos] = '\0';

    free_pages(existing, existing_mapped, sensitive);
    int wrc = vfs_write_atomic(vfs_h, path, tmp_path, out_buf, pos, mode);
    free_pages(out_buf, out_mapped, sensitive);
    return wrc;
}

static int passwd_has_user(const char* passwd_data, size_t data_len,
                           const char* username) {
    size_t ulen = strlen(username);
    size_t pos = 0;
    while (pos < data_len) {
        size_t line_start = pos;
        while (pos < data_len && passwd_data[pos] != '\n') pos++;
        size_t line_len = pos - line_start;
        if (pos < data_len) pos++;

        if (line_len > ulen && passwd_data[line_start + ulen] == ':'
            && memcmp(passwd_data + line_start, username, ulen) == 0) {
            return 1;
        }
    }
    return 0;
}

// Allocate the next available regular UID in [ADDUSER_UID_MIN, ADDUSER_UID_MAX].
// Returns 0 on success, -1 if UIDs are exhausted.
static int allocate_next_uid(const char* passwd_data, size_t data_len,
                             uint32_t* uid_out) {
    uint32_t max_uid = 0;
    size_t pos = 0;
    while (pos < data_len) {
        size_t line_start = pos;
        while (pos < data_len && passwd_data[pos] != '\n') pos++;
        size_t line_len = pos - line_start;
        if (pos < data_len) pos++;

        int colon = 0;
        size_t fstart = line_start;
        for (size_t i = line_start; i < line_start + line_len; i++) {
            if (passwd_data[i] == ':') {
                colon++;
                if (colon == 2) {
                    fstart = i + 1U;
                } else if (colon == 3) {
                    if (i > fstart) {
                        uint32_t uid = 0;
                        int valid = 1;
                        for (size_t j = fstart; j < i; j++) {
                            char c = passwd_data[j];
                            if (c < '0' || c > '9') {
                                valid = 0;
                                break;
                            }
                            uint32_t digit = (uint32_t)(c - '0');
                            if (uid > (UINT32_MAX - digit) / 10U) {
                                valid = 0;
                                break;
                            }
                            uid = uid * 10U + digit;
                        }
                        // Track regular/system UIDs up to ADDUSER_UID_MAX
                        // (ignore reserved high UIDs such as nobody=65534).
                        if (valid && uid <= ADDUSER_UID_MAX && uid > max_uid) {
                            max_uid = uid;
                        }
                    }
                    break;
                }
            }
        }
    }

    if (max_uid < ADDUSER_UID_MIN) {
        *uid_out = ADDUSER_UID_MIN;
        return 0;
    }
    if (max_uid >= ADDUSER_UID_MAX) {
        return -1;
    }
    *uid_out = max_uid + 1U;
    return 0;
}

void main(int argc, char* argv[]) {
    if (neva_getuid() != 0) {
        neva_println("adduser: only root can add users");
        return;
    }

    char username_buf[64];
    const char* username = NULL;
    if (argc > 1 && argv && argv[1] && argv[1][0] != '\0') {
        username = argv[1];
    }
    if (!username || username[0] == '\0') {
        neva_print("Username: ");
        int n = neva_readline(username_buf, (int)sizeof(username_buf));
        if (n <= 0) return;
        username = username_buf;
    }

    if (!is_valid_username(username)) {
        neva_println("adduser: invalid username (must match ^[a-z_][a-z0-9_-]{0,31}$)");
        return;
    }

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h == 0) {
        neva_println("adduser: filesystem unavailable");
        return;
    }

    char* passwd_buf = NULL;
    size_t plen = 0;
    size_t passwd_mapped = 0;
    if (vfs_read_all(vfs_h, "/etc/passwd", &passwd_buf, &plen, &passwd_mapped) != 0) {
        neva_println("adduser: cannot open /etc/passwd");
        (void)sys_handle_close(vfs_h);
        return;
    }

    if (passwd_has_user(passwd_buf, plen, username)) {
        neva_println("adduser: user already exists");
        free_pages(passwd_buf, passwd_mapped, 0);
        (void)sys_handle_close(vfs_h);
        return;
    }

    uint32_t new_uid = 0;
    if (allocate_next_uid(passwd_buf, plen, &new_uid) < 0) {
        neva_println("adduser: no available UIDs");
        free_pages(passwd_buf, passwd_mapped, 0);
        (void)sys_handle_close(vfs_h);
        return;
    }
    free_pages(passwd_buf, passwd_mapped, 0);

    // Build passwd line: username:x:uid:gid:username:/home/username:/bin/nsh\n
    char line[256];
    SafeBuf pb;
    sbuf_init(&pb, line, sizeof(line));
    sbuf_append_str(&pb, username);
    sbuf_append_str(&pb, ":x:");
    sbuf_append_u32(&pb, new_uid);
    sbuf_append_char(&pb, ':');
    sbuf_append_u32(&pb, new_uid);
    sbuf_append_char(&pb, ':');
    sbuf_append_str(&pb, username);
    sbuf_append_str(&pb, ":/home/");
    sbuf_append_str(&pb, username);
    sbuf_append_str(&pb, ":/bin/nsh\n");

    // New accounts are locked until an administrator sets a password.
    char sline[128];
    SafeBuf sb;
    sbuf_init(&sb, sline, sizeof(sline));
    sbuf_append_str(&sb, username);
    sbuf_append_str(&sb, ":!:0:0:99999:7:::\n");

    // Build group line: username:x:gid:\n
    char gline[128];
    SafeBuf gb;
    sbuf_init(&gb, gline, sizeof(gline));
    sbuf_append_str(&gb, username);
    sbuf_append_str(&gb, ":x:");
    sbuf_append_u32(&gb, new_uid);
    sbuf_append_str(&gb, ":\n");

    // Build home directory path: /home/username
    char home_path[128];
    SafeBuf hb;
    sbuf_init(&hb, home_path, sizeof(home_path));
    sbuf_append_str(&hb, "/home/");
    sbuf_append_str(&hb, username);

    if (pb.overflow || sb.overflow || gb.overflow || hb.overflow) {
        neva_secure_clear(sline, sizeof(sline));
        neva_println("adduser: internal buffer overflow");
        (void)sys_handle_close(vfs_h);
        return;
    }

    if (file_append_atomic(vfs_h, "/etc/passwd", "/etc/.passwd.tmp",
                           pb.data, pb.len, 0644U, 0) < 0) {
        neva_secure_clear(sline, sizeof(sline));
        neva_println("adduser: failed to update /etc/passwd");
        (void)sys_handle_close(vfs_h);
        return;
    }

    int shadow_rc = file_append_atomic(vfs_h, "/etc/shadow", "/etc/.shadow.tmp",
                                       sb.data, sb.len, 0600U, 1);
    neva_secure_clear(sline, sizeof(sline));
    if (shadow_rc < 0) {
        neva_println("adduser: failed to update /etc/shadow");
        (void)sys_handle_close(vfs_h);
        return;
    }

    if (file_append_atomic(vfs_h, "/etc/group", "/etc/.group.tmp",
                           gb.data, gb.len, 0644U, 0) < 0) {
        neva_println("adduser: failed to update /etc/group");
        (void)sys_handle_close(vfs_h);
        return;
    }

    // Create and chown home directory to new_uid:new_uid.
    if ((int64_t)sys_rpc(vfs_h, VFS_RPC_MKDIR,
                         (uint64_t)(uintptr_t)hb.data, 0) >= 0) {
        uint64_t hh = sys_rpc(vfs_h, VFS_RPC_OPEN,
                              (uint64_t)(uintptr_t)hb.data, 0);
        if (hh != 0 && hh <= UINT32_MAX && (uint32_t)hh != UINT32_MAX) {
            if (sys_rpc((uint32_t)hh, FILE_RPC_CHOWN,
                        (uint64_t)new_uid, (uint64_t)new_uid) == (uint64_t)-1) {
                neva_println("adduser: warning: failed to chown home directory");
            }
            (void)sys_rpc((uint32_t)hh, FILE_RPC_CHMOD, 0700U, 0);
            vfs_close_handle((uint32_t)hh);
        }
    }

    (void)sys_handle_close(vfs_h);

    neva_print("adduser: user '");
    neva_print(username);
    neva_print("' added with uid=");
    neva_print_int(new_uid);
    neva_println("");
}
