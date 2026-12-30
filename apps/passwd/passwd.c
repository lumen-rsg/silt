//
// passwd — Change user password
//
// Usage: passwd [username]
// Root can change any user's password. Non-root can only change their own.
//

#include "libneva.h"

#define PASSWD_NAME_MAX 32U
#define PASSWD_FILE_MAX (1024U * 1024U)
#define PASSWORD_KDF_ITERATIONS 100000U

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

static int is_valid_username(const char* name) {
    if (!name || name[0] == '\0') return 0;
    char first = name[0];
    if (!((first >= 'a' && first <= 'z') || first == '_')) return 0;
    size_t len = 1U;
    while (name[len] != '\0') {
        if (len >= PASSWD_NAME_MAX) return 0;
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
    if (bytes == 0 || bytes > PASSWD_FILE_MAX + USER_PAGE_SIZE) return NULL;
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

static void free_pages(char* ptr, size_t mapped) {
    if (!ptr || mapped == 0) return;
    neva_secure_clear(ptr, mapped);
    (void)sys_munmap(ptr, mapped);
}

static void vfs_close_handle(uint32_t h) {
    if (h == 0 || h == UINT32_MAX) return;
    (void)sys_rpc(h, FILE_RPC_CLOSE, 0, 0);
    (void)sys_handle_close(h);
}

// Fill buffer using kernel CSPRNG via looked-up System capability.
// Fails closed if the System capability or entropy source is unavailable.
static int fill_entropy_strict(uint8_t* out, size_t len) {
    if (!out || len == 0) return -1;

    uint32_t sys_h = 0;
    int close_sys = 0;
    NevaStartupHandleV1 rec;
    if (neva_startup_find("system", &rec) == NEVA_STATUS_OK
        && rec.handle != 0) {
        sys_h = rec.handle;
    } else {
        sys_h = neva_catalog_lookup("system");
        if (sys_h != 0) close_sys = 1;
    }
    if (sys_h == 0) return -1;

    uint64_t status = sys_rpc(sys_h, SYSTEM_RPC_ENTROPY_STATUS, 0, 0);
    if ((int64_t)status < 0 || (status & NEVA_ENTROPY_STATUS_READY) == 0) {
        if (close_sys) (void)sys_handle_close(sys_h);
        return -1;
    }

    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done;
        if (chunk > NEVA_SYSTEM_ENTROPY_MAX) chunk = NEVA_SYSTEM_ENTROPY_MAX;
        int64_t filled = (int64_t)sys_rpc(
            sys_h, SYSTEM_RPC_ENTROPY,
            (uint64_t)(uintptr_t)(out + done), (uint64_t)chunk);
        if (filled <= 0 || (size_t)filled > chunk) {
            neva_secure_clear(out, len);
            if (close_sys) (void)sys_handle_close(sys_h);
            return -1;
        }
        done += (size_t)filled;
    }

    if (close_sys) (void)sys_handle_close(sys_h);
    return 0;
}

static int vfs_read_all(uint32_t vfs_h, const char* path,
                        char** out_buf, size_t* out_len, size_t* out_mapped) {
    *out_buf = NULL;
    *out_len = 0;
    *out_mapped = 0;

    uint64_t opened = sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)(uintptr_t)path, 0);
    if (opened == 0 || opened > UINT32_MAX || (uint32_t)opened == UINT32_MAX) {
        return -1;
    }
    uint32_t rh = (uint32_t)opened;

    uint64_t fsize = sys_rpc(rh, FILE_RPC_SIZE, 0, 0);
    if ((int64_t)fsize <= 0 || fsize > PASSWD_FILE_MAX) {
        vfs_close_handle(rh);
        return -1;
    }

    size_t mapped = 0;
    char* buf = alloc_pages((size_t)fsize + 1U, &mapped);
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
            free_pages(buf, mapped);
            return -1;
        }
        if (rd == 0) break;
        total += (size_t)rd;
    }
    vfs_close_handle(rh);

    if (total == 0) {
        free_pages(buf, mapped);
        return -1;
    }
    buf[total] = '\0';
    *out_buf = buf;
    *out_len = total;
    *out_mapped = mapped;
    return 0;
}

static int vfs_write_shadow_atomic(uint32_t vfs_h, const char* data, size_t len) {
    static const char tmp_path[] = "/etc/.shadow.tmp";
    (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);

    uint64_t created = sys_rpc(
        vfs_h, VFS_RPC_CREATE, (uint64_t)(uintptr_t)tmp_path, 0600U);
    if (created == 0 || created > UINT32_MAX || (uint32_t)created == UINT32_MAX) {
        return -1;
    }
    uint32_t wh = (uint32_t)created;

    // Enforce 0600 permissions BEFORE writing any secret material.
    if (sys_rpc(wh, FILE_RPC_CHMOD, 0600U, 0) == (uint64_t)-1) {
        vfs_close_handle(wh);
        (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);
        return -1;
    }

    size_t written = 0;
    while (written < len) {
        size_t chunk = len - written;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        uint64_t wr = sys_rpc(
            wh, FILE_RPC_WRITE, (uint64_t)(uintptr_t)(data + written),
            (uint64_t)chunk);
        if ((int64_t)wr < 0 || wr == 0 || wr > chunk) {
            vfs_close_handle(wh);
            (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);
            return -1;
        }
        written += (size_t)wr;
    }
    vfs_close_handle(wh);

    if ((int64_t)sys_rpc(vfs_h, VFS_RPC_RENAME,
                         (uint64_t)(uintptr_t)tmp_path,
                         (uint64_t)(uintptr_t)"/etc/shadow") < 0) {
        (void)sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)tmp_path, 0);
        return -1;
    }
    return 0;
}

// Find a line in file data matching the username at the start (before first ':').
// Returns 0 and sets *off_out on match, or -1 if not found.
static int find_line_for_user(const char* data, size_t len,
                              const char* username, size_t* off_out) {
    size_t pos = 0;
    size_t ulen = strlen(username);
    while (pos < len) {
        size_t line_start = pos;
        while (pos < len && data[pos] != '\n') pos++;
        size_t line_len = pos - line_start;
        if (pos < len) pos++;

        if (line_len > ulen && data[line_start + ulen] == ':'
            && memcmp(data + line_start, username, ulen) == 0) {
            *off_out = line_start;
            return 0;
        }
    }
    return -1;
}

void main(int argc, char* argv[]) {
    uint16_t my_uid = neva_getuid();
    const char* target_user = "root";

    if (argc > 1 && argv && argv[1] && argv[1][0] != '\0') {
        target_user = argv[1];
    }

    if (!is_valid_username(target_user)) {
        neva_println("passwd: invalid username");
        return;
    }

    // If not root, reject cleanly (non-root password changes require authd flow).
    if (my_uid != 0) {
        neva_print("Current password: ");
        char cur_pw[128];
        (void)neva_readline_mask(cur_pw, (int)sizeof(cur_pw), '*');
        neva_secure_clear(cur_pw, sizeof(cur_pw));
        neva_println("\npasswd: only root can change passwords currently");
        return;
    }

    char new_pw[128];
    char new_pw2[128];
    uint8_t salt_bytes[16];
    char salt_hex[33];
    uint8_t hash[32];
    char hash_hex[65];

    char* shadow_buf = NULL;
    size_t slen = 0;
    size_t shadow_mapped = 0;
    char* new_line = NULL;
    size_t new_line_mapped = 0;
    char* new_shadow = NULL;
    size_t new_shadow_mapped = 0;
    uint32_t vfs_h = 0;

    memset(new_pw, 0, sizeof(new_pw));
    memset(new_pw2, 0, sizeof(new_pw2));
    memset(salt_bytes, 0, sizeof(salt_bytes));
    memset(salt_hex, 0, sizeof(salt_hex));
    memset(hash, 0, sizeof(hash));
    memset(hash_hex, 0, sizeof(hash_hex));

    neva_print("New password: ");
    int pw1 = neva_readline_mask(new_pw, (int)sizeof(new_pw), '*');

    neva_print("Retype new password: ");
    int pw2 = neva_readline_mask(new_pw2, (int)sizeof(new_pw2), '*');

    if (pw1 <= 0 || pw1 != pw2 || strcmp(new_pw, new_pw2) != 0) {
        neva_println(pw1 <= 0 ? "\npasswd: empty passwords are not allowed"
                              : "\npasswd: passwords don't match");
        goto cleanup;
    }

    // Generate 128-bit cryptographic salt via SYSTEM_RPC_ENTROPY (fail closed).
    if (fill_entropy_strict(salt_bytes, sizeof(salt_bytes)) < 0) {
        neva_println("\npasswd: entropy source unavailable");
        goto cleanup;
    }
    bytes_to_hex(salt_bytes, sizeof(salt_bytes), salt_hex);

    if (neva_pbkdf2_sha256((const uint8_t*)new_pw, (size_t)pw1,
                           salt_bytes, sizeof(salt_bytes),
                           PASSWORD_KDF_ITERATIONS, hash) < 0) {
        neva_println("\npasswd: password KDF failed");
        goto cleanup;
    }
    neva_secure_clear(new_pw, sizeof(new_pw));
    neva_secure_clear(new_pw2, sizeof(new_pw2));

    bytes_to_hex(hash, sizeof(hash), hash_hex);
    neva_secure_clear(hash, sizeof(hash));

    vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h == 0) {
        neva_println("\npasswd: filesystem unavailable");
        goto cleanup;
    }

    if (vfs_read_all(vfs_h, "/etc/shadow",
                     &shadow_buf, &slen, &shadow_mapped) < 0) {
        neva_println("\npasswd: cannot read /etc/shadow");
        goto cleanup;
    }

    size_t line_off = 0;
    if (find_line_for_user(shadow_buf, slen, target_user, &line_off) < 0) {
        neva_println("\npasswd: user not found in shadow");
        goto cleanup;
    }

    size_t line_end = line_off;
    while (line_end < slen && shadow_buf[line_end] != '\n') line_end++;
    size_t after_line = (line_end < slen && shadow_buf[line_end] == '\n')
        ? line_end + 1U : line_end;

    // Locate remaining fields after the second ':' (name:hash_field:rest...).
    int colon_count = 0;
    size_t rest_start = line_off;
    for (size_t i = line_off; i < line_end; i++) {
        if (shadow_buf[i] == ':') {
            colon_count++;
            if (colon_count == 2) {
                rest_start = i;
                break;
            }
        }
    }
    size_t rest_len = (colon_count >= 2) ? (line_end - rest_start) : 15U;

    // Allocate new_line dynamically with checked bounds.
    size_t ulen = strlen(target_user);
    size_t new_line_cap = ulen + 160U + rest_len + 2U;
    if (new_line_cap > PASSWD_FILE_MAX) {
        neva_println("\npasswd: shadow line too large");
        goto cleanup;
    }
    new_line = alloc_pages(new_line_cap, &new_line_mapped);
    if (!new_line) {
        neva_println("\npasswd: out of memory");
        goto cleanup;
    }

    SafeBuf lb;
    sbuf_init(&lb, new_line, new_line_mapped);
    sbuf_append_str(&lb, target_user);
    sbuf_append_str(&lb, ":$pbkdf2-sha256$");
    sbuf_append_u32(&lb, PASSWORD_KDF_ITERATIONS);
    sbuf_append_char(&lb, '$');
    sbuf_append_str(&lb, salt_hex);
    sbuf_append_char(&lb, '$');
    sbuf_append_str(&lb, hash_hex);
    if (colon_count >= 2) {
        sbuf_append_bytes(&lb, shadow_buf + rest_start, line_end - rest_start);
    } else {
        sbuf_append_str(&lb, ":0:0:99999:7:::");
    }
    sbuf_append_char(&lb, '\n');

    if (lb.overflow) {
        neva_println("\npasswd: shadow line construction overflow");
        goto cleanup;
    }

    size_t tail_len = slen - after_line;
    if (lb.len > PASSWD_FILE_MAX
        || line_off > PASSWD_FILE_MAX - lb.len
        || tail_len > PASSWD_FILE_MAX - line_off - lb.len) {
        neva_println("\npasswd: updated shadow file too large");
        goto cleanup;
    }
    size_t out_len = line_off + lb.len + tail_len;
    new_shadow = alloc_pages(out_len + 1U, &new_shadow_mapped);
    if (!new_shadow) {
        neva_println("\npasswd: out of memory");
        goto cleanup;
    }

    size_t wp = 0;
    if (line_off > 0) {
        memcpy(new_shadow + wp, shadow_buf, line_off);
        wp += line_off;
    }
    // Preserve full new_line including its trailing '\n'.
    memcpy(new_shadow + wp, lb.data, lb.len);
    wp += lb.len;
    if (tail_len > 0) {
        memcpy(new_shadow + wp, shadow_buf + after_line, tail_len);
        wp += tail_len;
    }
    new_shadow[wp] = '\0';

    if (vfs_write_shadow_atomic(vfs_h, new_shadow, wp) < 0) {
        neva_println("\npasswd: failed to update shadow");
        goto cleanup;
    }

    neva_println("\npasswd: password updated");

cleanup:
    neva_secure_clear(new_pw, sizeof(new_pw));
    neva_secure_clear(new_pw2, sizeof(new_pw2));
    neva_secure_clear(salt_bytes, sizeof(salt_bytes));
    neva_secure_clear(salt_hex, sizeof(salt_hex));
    neva_secure_clear(hash, sizeof(hash));
    neva_secure_clear(hash_hex, sizeof(hash_hex));
    free_pages(new_shadow, new_shadow_mapped);
    free_pages(new_line, new_line_mapped);
    free_pages(shadow_buf, shadow_mapped);
    if (vfs_h != 0) (void)sys_handle_close(vfs_h);
}
