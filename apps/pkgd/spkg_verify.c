#include "pkgd_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

static uint16_t read_le16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t* p) {
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

int sha256_hex_buf(const uint8_t* data, size_t len, char out_hex[65]) {
    uint8_t digest[32];
    if (EVP_Digest(data, len, digest, NULL, EVP_sha256(), NULL) != 1) {
        return -1;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = hex[digest[i] & 0xF];
    }
    out_hex[64] = '\0';
    return 0;
}

int sha256_hex_file(const char* path, char out_hex[65], uint64_t* out_size) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        if (ctx) EVP_MD_CTX_free(ctx);
        close(fd);
        return -1;
    }
    uint8_t* heap_buf = malloc(65536U);
    uint8_t stack_buf[4096];
    uint8_t* buf = heap_buf ? heap_buf : stack_buf;
    size_t buf_sz = heap_buf ? 65536U : sizeof(stack_buf);
    uint64_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf, buf_sz);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(heap_buf);
            EVP_MD_CTX_free(ctx);
            close(fd);
            return -1;
        }
        if (n == 0) break;
        if (EVP_DigestUpdate(ctx, buf, (size_t)n) != 1) {
            free(heap_buf);
            EVP_MD_CTX_free(ctx);
            close(fd);
            return -1;
        }
        total += (uint64_t)n;
    }
    free(heap_buf);
    uint8_t digest[32];
    unsigned int dlen = 0;
    if (EVP_DigestFinal_ex(ctx, digest, &dlen) != 1 || dlen != 32) {
        EVP_MD_CTX_free(ctx);
        close(fd);
        return -1;
    }
    EVP_MD_CTX_free(ctx);
    close(fd);

    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = hex[digest[i] & 0xF];
    }
    out_hex[64] = '\0';
    if (out_size) *out_size = total;
    return 0;
}

void pkg_package_free(PkgPackage* pkg) {
    if (!pkg) return;
    free(pkg->name);
    free(pkg->version);
    free(pkg->arch);
    free(pkg->summary);
    free(pkg->license);
    for (size_t i = 0; i < pkg->provides_count; i++) free(pkg->provides[i]);
    free(pkg->provides);
    for (size_t i = 0; i < pkg->requires_count; i++) free(pkg->requires[i]);
    free(pkg->requires);
    for (size_t i = 0; i < pkg->conflicts_count; i++) free(pkg->conflicts[i]);
    free(pkg->conflicts);
    for (size_t i = 0; i < pkg->files_count; i++) {
        free(pkg->files[i].path);
        free(pkg->files[i].data);
        free(pkg->files[i].staged_path);
    }
    free(pkg->files);
    free(pkg->raw_manifest_json);
    free(pkg->install_reason);
    memset(pkg, 0, sizeof(*pkg));
}

static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int decode_b64(const char* in, size_t in_len, uint8_t* out, size_t out_cap, size_t* out_len) {
    size_t i = 0;
    size_t o = 0;
    while (i < in_len) {
        while (i < in_len && isspace((unsigned char)in[i])) i++;
        if (i >= in_len) break;
        if (i + 4 > in_len) return -1;
        int v0 = b64_val(in[i]);
        int v1 = b64_val(in[i + 1]);
        int pad2 = (in[i + 2] == '=');
        int pad3 = (in[i + 3] == '=');
        int v2 = pad2 ? 0 : b64_val(in[i + 2]);
        int v3 = pad3 ? 0 : b64_val(in[i + 3]);
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0) return -1;
        uint32_t triple = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12) | ((uint32_t)v2 << 6) | (uint32_t)v3;
        if (o >= out_cap) return -1;
        out[o++] = (uint8_t)((triple >> 16) & 0xFF);
        if (!pad2) {
            if (o >= out_cap) return -1;
            out[o++] = (uint8_t)((triple >> 8) & 0xFF);
        }
        if (!pad3) {
            if (o >= out_cap) return -1;
            out[o++] = (uint8_t)(triple & 0xFF);
        }
        i += 4;
    }
    *out_len = o;
    return 0;
}

static int verify_ed25519_with_keys_file(const char* keys_path,
                                         const uint8_t* msg1,
                                         size_t msg1_len,
                                         const uint8_t* msg2,
                                         size_t msg2_len,
                                         const uint8_t sig[64]) {
    FILE* fp = fopen(keys_path, "r");
    if (!fp) return -1;

    uint8_t* combined = malloc(msg1_len + msg2_len);
    if (!combined) {
        fclose(fp);
        return -1;
    }
    if (msg1_len > 0) memcpy(combined, msg1, msg1_len);
    if (msg2_len > 0) memcpy(combined + msg1_len, msg2, msg2_len);

    char line[256];
    int verified = 0;
    while (fgets(line, sizeof(line), fp)) {
        char* p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#') continue;
        if (strncmp(p, "ed25519:", 8) != 0) continue;
        p += 8;
        size_t plen = strlen(p);
        while (plen > 0 && isspace((unsigned char)p[plen - 1])) {
            p[--plen] = '\0';
        }
        uint8_t pub_raw[32];
        size_t pub_len = 0;
        if (decode_b64(p, plen, pub_raw, sizeof(pub_raw), &pub_len) != 0 || pub_len != 32) {
            continue;
        }
        EVP_PKEY* pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, pub_raw, 32);
        if (!pkey) continue;
        EVP_MD_CTX* mctx = EVP_MD_CTX_new();
        if (mctx && EVP_DigestVerifyInit(mctx, NULL, NULL, NULL, pkey) == 1 &&
            EVP_DigestVerify(mctx, sig, 64, combined, msg1_len + msg2_len) == 1) {
            verified = 1;
        }
        if (mctx) EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(pkey);
        if (verified) break;
    }

    free(combined);
    fclose(fp);
    return verified ? 0 : -1;
}

int spkg_verify_ed25519_detached(const char* keys_path,
                                 const uint8_t* data,
                                 size_t data_len,
                                 const uint8_t sig[64]) {
    return verify_ed25519_with_keys_file(keys_path, data, data_len, NULL, 0, sig);
}

/* Minimal, strict JSON reader for mkpkg.py manifest and repo index */
#define JSON_MAX_DEPTH 32

typedef struct {
    const char* p;
    const char* end;
    int depth;
} JsonCur;

static void json_skip_ws(JsonCur* c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r')) {
        c->p++;
    }
}

static int json_expect(JsonCur* c, char ch) {
    json_skip_ws(c);
    if (c->p >= c->end || *c->p != ch) return -1;
    c->p++;
    return 0;
}

static int hex_digit_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int json_buf_append_byte(char** buf, size_t* len, size_t* cap, char ch) {
    if (*len + 2 > *cap) {
        size_t ncap = (*cap == 0) ? 64 : (*cap * 2);
        char* nb = realloc(*buf, ncap);
        if (!nb) return -1;
        *buf = nb;
        *cap = ncap;
    }
    (*buf)[(*len)++] = ch;
    return 0;
}

static int json_parse_string(JsonCur* c, char** out_str) {
    json_skip_ws(c);
    if (c->p >= c->end || *c->p != '"') return -1;
    c->p++;
    size_t cap = 64;
    size_t len = 0;
    char* buf = malloc(cap);
    if (!buf) return -1;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            buf[len] = '\0';
            *out_str = buf;
            return 0;
        }
        if (ch == '\\') {
            if (c->p >= c->end) {
                free(buf);
                return -1;
            }
            char esc = *c->p++;
            if (esc == 'u') {
                if (c->end - c->p < 4) {
                    free(buf);
                    return -1;
                }
                int h0 = hex_digit_val(c->p[0]);
                int h1 = hex_digit_val(c->p[1]);
                int h2 = hex_digit_val(c->p[2]);
                int h3 = hex_digit_val(c->p[3]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) {
                    free(buf);
                    return -1;
                }
                c->p += 4;
                uint32_t cp = ((uint32_t)h0 << 12) | ((uint32_t)h1 << 8) | ((uint32_t)h2 << 4) | (uint32_t)h3;
                if (cp < 0x80U) {
                    if (json_buf_append_byte(&buf, &len, &cap, (char)cp) != 0) {
                        free(buf);
                        return -1;
                    }
                } else if (cp < 0x800U) {
                    if (json_buf_append_byte(&buf, &len, &cap, (char)(0xC0U | (cp >> 6))) != 0 ||
                        json_buf_append_byte(&buf, &len, &cap, (char)(0x80U | (cp & 0x3FU))) != 0) {
                        free(buf);
                        return -1;
                    }
                } else {
                    if (json_buf_append_byte(&buf, &len, &cap, (char)(0xE0U | (cp >> 12))) != 0 ||
                        json_buf_append_byte(&buf, &len, &cap, (char)(0x80U | ((cp >> 6) & 0x3FU))) != 0 ||
                        json_buf_append_byte(&buf, &len, &cap, (char)(0x80U | (cp & 0x3FU))) != 0) {
                        free(buf);
                        return -1;
                    }
                }
                continue;
            }
            switch (esc) {
            case '"': ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/': ch = '/'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            default:
                free(buf);
                return -1;
            }
        }
        if (json_buf_append_byte(&buf, &len, &cap, ch) != 0) {
            free(buf);
            return -1;
        }
    }
    free(buf);
    return -1;
}

static int json_parse_string_replace(JsonCur* c, char** slot) {
    char* val = NULL;
    if (json_parse_string(c, &val) != 0) return -1;
    free(*slot);
    *slot = val;
    return 0;
}

static int json_parse_u64(JsonCur* c, uint64_t* out_val) {
    json_skip_ws(c);
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return -1;
    uint64_t v = 0;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) {
        uint64_t d = (uint64_t)(*c->p - '0');
        if (v > (UINT64_MAX - d) / 10ULL) return -1;
        v = v * 10ULL + d;
        c->p++;
    }
    *out_val = v;
    return 0;
}

static int json_skip_value(JsonCur* c);

static int json_skip_array(JsonCur* c) {
    if (c->depth >= JSON_MAX_DEPTH) return -1;
    if (json_expect(c, '[') != 0) return -1;
    c->depth++;
    json_skip_ws(c);
    if (c->p < c->end && *c->p == ']') {
        c->p++;
        c->depth--;
        return 0;
    }
    for (;;) {
        if (json_skip_value(c) != 0) {
            c->depth--;
            return -1;
        }
        json_skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        int rc = json_expect(c, ']');
        c->depth--;
        return rc;
    }
}

static int json_skip_object(JsonCur* c) {
    if (c->depth >= JSON_MAX_DEPTH) return -1;
    if (json_expect(c, '{') != 0) return -1;
    c->depth++;
    json_skip_ws(c);
    if (c->p < c->end && *c->p == '}') {
        c->p++;
        c->depth--;
        return 0;
    }
    for (;;) {
        char* k = NULL;
        if (json_parse_string(c, &k) != 0) {
            c->depth--;
            return -1;
        }
        free(k);
        if (json_expect(c, ':') != 0 || json_skip_value(c) != 0) {
            c->depth--;
            return -1;
        }
        json_skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        int rc = json_expect(c, '}');
        c->depth--;
        return rc;
    }
}

static int json_skip_value(JsonCur* c) {
    if (c->depth >= JSON_MAX_DEPTH) return -1;
    json_skip_ws(c);
    if (c->p >= c->end) return -1;
    if (*c->p == '"') {
        char* s = NULL;
        int rc = json_parse_string(c, &s);
        free(s);
        return rc;
    }
    if (*c->p == '{') return json_skip_object(c);
    if (*c->p == '[') return json_skip_array(c);
    if (isdigit((unsigned char)*c->p) || *c->p == '-') {
        if (*c->p == '-') c->p++;
        uint64_t dummy = 0;
        if (json_parse_u64(c, &dummy) != 0) return -1;
        /* Optional fractional/exponent part if present in skipped metadata */
        if (c->p < c->end && *c->p == '.') {
            c->p++;
            if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return -1;
            while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        }
        if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
            c->p++;
            if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
            if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return -1;
            while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        }
        return 0;
    }
    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) { c->p += 4; return 0; }
    if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) { c->p += 5; return 0; }
    if (c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) { c->p += 4; return 0; }
    return -1;
}

static int json_parse_str_array(JsonCur* c, char*** out_arr, size_t* out_count) {
    if (c->depth >= JSON_MAX_DEPTH) return -1;
    if (json_expect(c, '[') != 0) return -1;
    /* Free any previous entries on duplicate JSON key */
    if (*out_arr) {
        for (size_t i = 0; i < *out_count; i++) free((*out_arr)[i]);
        free(*out_arr);
        *out_arr = NULL;
        *out_count = 0;
    }
    c->depth++;
    json_skip_ws(c);
    if (c->p < c->end && *c->p == ']') {
        c->p++;
        c->depth--;
        return 0;
    }
    size_t cap = 0;
    for (;;) {
        char* item = NULL;
        if (json_parse_string(c, &item) != 0) {
            c->depth--;
            return -1;
        }
        if (*out_count == cap) {
            size_t ncap = (cap == 0) ? 8 : (cap * 2);
            char** na = realloc(*out_arr, ncap * sizeof(char*));
            if (!na) {
                free(item);
                c->depth--;
                return -1;
            }
            *out_arr = na;
            cap = ncap;
        }
        (*out_arr)[(*out_count)++] = item;
        json_skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        int rc = json_expect(c, ']');
        c->depth--;
        return rc;
    }
}

static int json_parse_files_array(JsonCur* c, PkgPackage* pkg) {
    if (c->depth >= JSON_MAX_DEPTH) return -1;
    if (json_expect(c, '[') != 0) return -1;
    /* Free any previous file entries on duplicate JSON key */
    if (pkg->files) {
        for (size_t i = 0; i < pkg->files_count; i++) {
            free(pkg->files[i].path);
            free(pkg->files[i].data);
            free(pkg->files[i].staged_path);
        }
        free(pkg->files);
        pkg->files = NULL;
        pkg->files_count = 0;
    }
    c->depth++;
    json_skip_ws(c);
    if (c->p < c->end && *c->p == ']') {
        c->p++;
        c->depth--;
        return 0;
    }
    size_t cap = 0;
    for (;;) {
        if (c->depth >= JSON_MAX_DEPTH || json_expect(c, '{') != 0) {
            c->depth--;
            return -1;
        }
        c->depth++;
        PkgFileEntry fe;
        memset(&fe, 0, sizeof(fe));
        json_skip_ws(c);
        if (c->p < c->end && *c->p != '}') {
            for (;;) {
                char* key = NULL;
                if (json_parse_string(c, &key) != 0) {
                    free(fe.path);
                    c->depth -= 2;
                    return -1;
                }
                if (json_expect(c, ':') != 0) {
                    free(key);
                    free(fe.path);
                    c->depth -= 2;
                    return -1;
                }
                if (strcmp(key, "path") == 0) {
                    if (json_parse_string_replace(c, &fe.path) != 0) {
                        free(key);
                        free(fe.path);
                        c->depth -= 2;
                        return -1;
                    }
                } else if (strcmp(key, "mode") == 0) {
                    char* mstr = NULL;
                    if (json_parse_string(c, &mstr) != 0) {
                        free(key);
                        free(fe.path);
                        c->depth -= 2;
                        return -1;
                    }
                    fe.mode = (uint32_t)strtoul(mstr, NULL, 8);
                    free(mstr);
                } else if (strcmp(key, "size") == 0) {
                    if (json_parse_u64(c, &fe.size) != 0) {
                        free(key);
                        free(fe.path);
                        c->depth -= 2;
                        return -1;
                    }
                } else if (strcmp(key, "sha256") == 0) {
                    char* hstr = NULL;
                    if (json_parse_string(c, &hstr) != 0) {
                        free(key);
                        free(fe.path);
                        c->depth -= 2;
                        return -1;
                    }
                    if (strlen(hstr) == 64) {
                        memcpy(fe.sha256_hex, hstr, 65);
                    }
                    free(hstr);
                } else if (strcmp(key, "config") == 0) {
                    json_skip_ws(c);
                    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
                        fe.is_config = 1;
                        c->p += 4;
                    } else if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
                        fe.is_config = 0;
                        c->p += 5;
                    } else {
                        free(key);
                        free(fe.path);
                        c->depth -= 2;
                        return -1;
                    }
                } else {
                    if (json_skip_value(c) != 0) {
                        free(key);
                        free(fe.path);
                        c->depth -= 2;
                        return -1;
                    }
                }
                free(key);
                json_skip_ws(c);
                if (c->p < c->end && *c->p == ',') {
                    c->p++;
                    continue;
                }
                if (json_expect(c, '}') != 0) {
                    free(fe.path);
                    c->depth -= 2;
                    return -1;
                }
                break;
            }
        } else {
            c->p++;
        }
        c->depth--;
        if (fe.path && strncmp(fe.path, "/etc/", 5) == 0) {
            fe.is_config = 1;
        }
        if (pkg->files_count == cap) {
            size_t ncap = (cap == 0) ? 16 : (cap * 2);
            PkgFileEntry* nf = realloc(pkg->files, ncap * sizeof(PkgFileEntry));
            if (!nf) {
                free(fe.path);
                c->depth--;
                return -1;
            }
            pkg->files = nf;
            cap = ncap;
        }
        pkg->files[pkg->files_count++] = fe;
        json_skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        int rc = json_expect(c, ']');
        c->depth--;
        return rc;
    }
}

int spkg_parse_manifest_json(const char* json, size_t json_len, PkgPackage* out_pkg, char* err, size_t err_sz) {
    memset(out_pkg, 0, sizeof(*out_pkg));
    out_pkg->raw_manifest_json = malloc(json_len + 1);
    if (!out_pkg->raw_manifest_json) {
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    memcpy(out_pkg->raw_manifest_json, json, json_len);
    out_pkg->raw_manifest_json[json_len] = '\0';

    JsonCur cur = {.p = json, .end = json + json_len, .depth = 0};
    if (json_expect(&cur, '{') != 0) {
        snprintf(err, err_sz, "invalid manifest JSON object");
        pkg_package_free(out_pkg);
        return -1;
    }
    cur.depth++;
    json_skip_ws(&cur);
    if (cur.p < cur.end && *cur.p != '}') {
        for (;;) {
            char* key = NULL;
            if (json_parse_string(&cur, &key) != 0 || json_expect(&cur, ':') != 0) {
                free(key);
                snprintf(err, err_sz, "invalid manifest JSON key");
                pkg_package_free(out_pkg);
                return -1;
            }
            int rc = 0;
            if (strcmp(key, "name") == 0) rc = json_parse_string_replace(&cur, &out_pkg->name);
            else if (strcmp(key, "version") == 0) rc = json_parse_string_replace(&cur, &out_pkg->version);
            else if (strcmp(key, "arch") == 0) rc = json_parse_string_replace(&cur, &out_pkg->arch);
            else if (strcmp(key, "summary") == 0) rc = json_parse_string_replace(&cur, &out_pkg->summary);
            else if (strcmp(key, "license") == 0) rc = json_parse_string_replace(&cur, &out_pkg->license);
            else if (strcmp(key, "release") == 0) {
                uint64_t r = 0;
                rc = json_parse_u64(&cur, &r);
                out_pkg->release = (int64_t)r;
            } else if (strcmp(key, "provides") == 0) {
                rc = json_parse_str_array(&cur, &out_pkg->provides, &out_pkg->provides_count);
            } else if (strcmp(key, "requires") == 0) {
                rc = json_parse_str_array(&cur, &out_pkg->requires, &out_pkg->requires_count);
            } else if (strcmp(key, "conflicts") == 0) {
                rc = json_parse_str_array(&cur, &out_pkg->conflicts, &out_pkg->conflicts_count);
            } else if (strcmp(key, "files") == 0) {
                rc = json_parse_files_array(&cur, out_pkg);
            } else {
                rc = json_skip_value(&cur);
            }
            free(key);
            if (rc != 0) {
                snprintf(err, err_sz, "failed parsing manifest JSON field");
                pkg_package_free(out_pkg);
                return -1;
            }
            json_skip_ws(&cur);
            if (cur.p < cur.end && *cur.p == ',') {
                cur.p++;
                continue;
            }
            if (json_expect(&cur, '}') != 0) {
                snprintf(err, err_sz, "expected closing brace in manifest JSON");
                pkg_package_free(out_pkg);
                return -1;
            }
            break;
        }
    }
    if (!out_pkg->name || !out_pkg->version || !out_pkg->arch) {
        snprintf(err, err_sz, "manifest missing name, version, or arch");
        pkg_package_free(out_pkg);
        return -1;
    }
    return 0;
}

static int is_valid_sha256_hex(const char* s) {
    if (!s || strlen(s) != 64) return 0;
    for (size_t i = 0; i < 64; i++) {
        if (hex_digit_val(s[i]) < 0) return 0;
    }
    return 1;
}

static int parse_repo_pkg_object(JsonCur* cur,
                                 const char* repo_name,
                                 const char* repo_url,
                                 PkgCachedEntry* out_ce,
                                 char* err,
                                 size_t err_sz) {
    memset(out_ce, 0, sizeof(*out_ce));
    json_skip_ws(cur);
    const char* obj_start = cur->p;
    if (cur->depth >= JSON_MAX_DEPTH || json_expect(cur, '{') != 0) {
        snprintf(err, err_sz, "unexpected token in packages array");
        return -1;
    }
    cur->depth++;

    char* fname = NULL;
    char* sha = NULL;
    uint64_t comp_size = 0;
    uint64_t raw_size = 0;

    json_skip_ws(cur);
    if (cur->p < cur->end && *cur->p != '}') {
        for (;;) {
            char* key = NULL;
            if (json_parse_string(cur, &key) != 0 || json_expect(cur, ':') != 0) {
                free(key);
                free(fname);
                free(sha);
                cur->depth--;
                snprintf(err, err_sz, "invalid package object key in index.json");
                return -1;
            }
            int rc = 0;
            if (strcmp(key, "filename") == 0) {
                rc = json_parse_string_replace(cur, &fname);
            } else if (strcmp(key, "pkg_sha256") == 0) {
                rc = json_parse_string_replace(cur, &sha);
            } else if (strcmp(key, "comp_size") == 0) {
                rc = json_parse_u64(cur, &comp_size);
            } else if (strcmp(key, "raw_size") == 0) {
                rc = json_parse_u64(cur, &raw_size);
            } else {
                rc = json_skip_value(cur);
            }
            free(key);
            if (rc != 0) {
                free(fname);
                free(sha);
                cur->depth--;
                snprintf(err, err_sz, "malformed package object field in index.json");
                return -1;
            }
            json_skip_ws(cur);
            if (cur->p < cur->end && *cur->p == ',') {
                cur->p++;
                continue;
            }
            if (json_expect(cur, '}') != 0) {
                free(fname);
                free(sha);
                cur->depth--;
                snprintf(err, err_sz, "unterminated package object in index.json");
                return -1;
            }
            break;
        }
    } else if (cur->p < cur->end && *cur->p == '}') {
        cur->p++;
    } else {
        free(fname);
        free(sha);
        cur->depth--;
        snprintf(err, err_sz, "unterminated package object in index.json");
        return -1;
    }
    cur->depth--;

    size_t obj_len = (size_t)(cur->p - obj_start);
    if (spkg_parse_manifest_json(obj_start, obj_len, &out_ce->pkg, err, err_sz) != 0) {
        free(fname);
        free(sha);
        return -1;
    }
    if (!fname || !sha || !is_valid_sha256_hex(sha)) {
        snprintf(err, err_sz, "package %s missing valid filename or pkg_sha256",
                 out_ce->pkg.name ? out_ce->pkg.name : "?");
        free(fname);
        free(sha);
        pkg_package_free(&out_ce->pkg);
        return -1;
    }
    if (!pkgd_repo_valid_filename(fname)) {
        snprintf(err, err_sz, "package %s has invalid filename '%s'",
                 out_ce->pkg.name ? out_ce->pkg.name : "?", fname);
        free(fname);
        free(sha);
        pkg_package_free(&out_ce->pkg);
        return -1;
    }
    memcpy(out_ce->pkg_sha256, sha, 65);
    free(sha);
    out_ce->comp_size = comp_size;
    out_ce->raw_size = raw_size;
    out_ce->filename = fname;
    out_ce->repo_name = strdup(repo_name);
    out_ce->repo_url = strdup(repo_url);
    if (!out_ce->repo_name || !out_ce->repo_url) {
        free(out_ce->repo_name);
        free(out_ce->repo_url);
        free(out_ce->filename);
        pkg_package_free(&out_ce->pkg);
        memset(out_ce, 0, sizeof(*out_ce));
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    return 0;
}

int spkg_parse_repo_index_json(const char* repo_name,
                               const char* repo_url,
                               const uint8_t* idx_buf,
                               size_t idx_len,
                               PkgCachedEntry** out_entries,
                               size_t* out_count,
                               PkgRepoIndexMeta* out_meta,
                               char* err,
                               size_t err_sz) {
    *out_entries = NULL;
    *out_count = 0;
    if (out_meta) memset(out_meta, 0, sizeof(*out_meta));

    JsonCur cur = {.p = (const char*)idx_buf, .end = (const char*)idx_buf + idx_len, .depth = 0};
    if (json_expect(&cur, '{') != 0) {
        snprintf(err, err_sz, "index.json is not a JSON object");
        return -1;
    }
    cur.depth++;

    int saw_packages = 0;
    size_t cap = 0;

    json_skip_ws(&cur);
    if (cur.p < cur.end && *cur.p != '}') {
        for (;;) {
            char* key = NULL;
            if (json_parse_string(&cur, &key) != 0 || json_expect(&cur, ':') != 0) {
                free(key);
                pkgd_cached_entries_free(*out_entries, *out_count);
                *out_entries = NULL;
                *out_count = 0;
                snprintf(err, err_sz, "invalid key in index.json");
                return -1;
            }
            if (strcmp(key, "packages") == 0) {
                free(key);
                /* Free previous entries if duplicate "packages" key */
                if (*out_entries) {
                    pkgd_cached_entries_free(*out_entries, *out_count);
                    *out_entries = NULL;
                    *out_count = 0;
                    cap = 0;
                }
                if (json_expect(&cur, '[') != 0) {
                    snprintf(err, err_sz, "index.json malformed 'packages' array");
                    return -1;
                }
                saw_packages = 1;
                cur.depth++;
                json_skip_ws(&cur);
                if (cur.p < cur.end && *cur.p == ']') {
                    cur.p++;
                } else {
                    for (;;) {
                        PkgCachedEntry ce;
                        if (parse_repo_pkg_object(&cur, repo_name, repo_url, &ce, err, err_sz) != 0) {
                            pkgd_cached_entries_free(*out_entries, *out_count);
                            *out_entries = NULL;
                            *out_count = 0;
                            return -1;
                        }
                        if (*out_count == cap) {
                            size_t ncap = (cap == 0) ? 16 : (cap * 2);
                            PkgCachedEntry* na = realloc(*out_entries, ncap * sizeof(PkgCachedEntry));
                            if (!na) {
                                pkg_package_free(&ce.pkg);
                                free(ce.repo_name);
                                free(ce.repo_url);
                                free(ce.filename);
                                pkgd_cached_entries_free(*out_entries, *out_count);
                                *out_entries = NULL;
                                *out_count = 0;
                                snprintf(err, err_sz, "out of memory");
                                return -1;
                            }
                            *out_entries = na;
                            cap = ncap;
                        }
                        (*out_entries)[(*out_count)++] = ce;
                        json_skip_ws(&cur);
                        if (cur.p < cur.end && *cur.p == ',') {
                            cur.p++;
                            continue;
                        }
                        if (json_expect(&cur, ']') != 0) {
                            pkgd_cached_entries_free(*out_entries, *out_count);
                            *out_entries = NULL;
                            *out_count = 0;
                            snprintf(err, err_sz, "unterminated 'packages' array in index.json");
                            return -1;
                        }
                        break;
                    }
                }
                cur.depth--;
            } else if (strcmp(key, "expires_at") == 0) {
                free(key);
                uint64_t val = 0;
                if (json_parse_u64(&cur, &val) != 0 || val > (uint64_t)INT64_MAX) {
                    pkgd_cached_entries_free(*out_entries, *out_count);
                    *out_entries = NULL;
                    *out_count = 0;
                    snprintf(err, err_sz, "invalid 'expires_at' in index.json");
                    return -1;
                }
                if (out_meta) {
                    out_meta->has_expires_at = 1;
                    out_meta->expires_at = (int64_t)val;
                }
            } else if (strcmp(key, "serial") == 0) {
                free(key);
                uint64_t val = 0;
                if (json_parse_u64(&cur, &val) != 0 || val > (uint64_t)INT64_MAX) {
                    pkgd_cached_entries_free(*out_entries, *out_count);
                    *out_entries = NULL;
                    *out_count = 0;
                    snprintf(err, err_sz, "invalid 'serial' in index.json");
                    return -1;
                }
                if (out_meta) {
                    out_meta->has_serial = 1;
                    out_meta->serial = (int64_t)val;
                }
            } else {
                free(key);
                if (json_skip_value(&cur) != 0) {
                    pkgd_cached_entries_free(*out_entries, *out_count);
                    *out_entries = NULL;
                    *out_count = 0;
                    snprintf(err, err_sz, "malformed value in index.json");
                    return -1;
                }
            }
            json_skip_ws(&cur);
            if (cur.p < cur.end && *cur.p == ',') {
                cur.p++;
                continue;
            }
            if (json_expect(&cur, '}') != 0) {
                pkgd_cached_entries_free(*out_entries, *out_count);
                *out_entries = NULL;
                *out_count = 0;
                snprintf(err, err_sz, "expected closing brace in index.json");
                return -1;
            }
            break;
        }
    }
    if (!saw_packages) {
        pkgd_cached_entries_free(*out_entries, *out_count);
        *out_entries = NULL;
        *out_count = 0;
        snprintf(err, err_sz, "index.json missing 'packages' array");
        return -1;
    }
    return 0;
}

int spkg_load_and_verify(const uint8_t* blob,
                         size_t blob_len,
                         const char* keys_path,
                         PkgPackage* out_pkg,
                         char* err,
                         size_t err_sz) {
    if (blob_len < sizeof(SpkgHeaderV1)) {
        snprintf(err, err_sz, "spkg truncated header");
        return -1;
    }
    if (memcmp(blob, SPKG_MAGIC, SPKG_MAGIC_LEN) != 0) {
        snprintf(err, err_sz, "invalid spkg magic");
        return -1;
    }
    uint16_t version = read_le16(blob + 8);
    uint16_t comp_type = read_le16(blob + 10);
    uint32_t manifest_size = read_le32(blob + 12);
    uint64_t payload_comp_size = read_le64(blob + 16);
    uint64_t payload_raw_size = read_le64(blob + 24);
    const uint8_t* payload_sha256 = blob + 32;
    const uint8_t* signature = blob + 64;

    if (version != SPKG_VERSION_1) {
        snprintf(err, err_sz, "unsupported spkg version %u", version);
        return -1;
    }
    if (comp_type != SPKG_COMP_NONE && comp_type != SPKG_COMP_ZLIB) {
        snprintf(err, err_sz, "unsupported spkg compression %u", comp_type);
        return -1;
    }
    if (manifest_size == 0 || manifest_size > 1024U * 1024U) {
        snprintf(err, err_sz, "invalid manifest size");
        return -1;
    }
    if (payload_raw_size > 64ULL * 1024ULL * 1024ULL || payload_comp_size > 64ULL * 1024ULL * 1024ULL) {
        snprintf(err, err_sz, "payload too large");
        return -1;
    }
    size_t expected_len = sizeof(SpkgHeaderV1) + (size_t)manifest_size + (size_t)payload_comp_size;
    if (blob_len != expected_len) {
        snprintf(err, err_sz, "spkg length mismatch");
        return -1;
    }

    const uint8_t* manifest_ptr = blob + sizeof(SpkgHeaderV1);
    const uint8_t* payload_ptr = manifest_ptr + manifest_size;

    if (verify_ed25519_with_keys_file(keys_path, blob, 64, manifest_ptr, manifest_size, signature) != 0) {
        snprintf(err, err_sz, "Ed25519 signature verification failed");
        return -1;
    }

    uint8_t actual_sha[32];
    if (EVP_Digest(payload_ptr, (size_t)payload_comp_size, actual_sha, NULL, EVP_sha256(), NULL) != 1 ||
        memcmp(actual_sha, payload_sha256, 32) != 0) {
        snprintf(err, err_sz, "payload SHA-256 verification failed");
        return -1;
    }

    if (spkg_parse_manifest_json((const char*)manifest_ptr, manifest_size, out_pkg, err, err_sz) != 0) {
        return -1;
    }

    uint8_t* raw_buf = NULL;
    if (payload_raw_size > 0) {
        raw_buf = malloc((size_t)payload_raw_size);
        if (!raw_buf) {
            pkg_package_free(out_pkg);
            snprintf(err, err_sz, "out of memory for payload");
            return -1;
        }
        if (comp_type == SPKG_COMP_ZLIB) {
            uLongf dest_len = (uLongf)payload_raw_size;
            int zrc = uncompress(raw_buf, &dest_len, payload_ptr, (uLong)payload_comp_size);
            if (zrc != Z_OK || dest_len != (uLongf)payload_raw_size) {
                free(raw_buf);
                pkg_package_free(out_pkg);
                snprintf(err, err_sz, "zlib decompression failed (%d)", zrc);
                return -1;
            }
        } else {
            if (payload_comp_size != payload_raw_size) {
                free(raw_buf);
                pkg_package_free(out_pkg);
                snprintf(err, err_sz, "uncompressed payload size mismatch");
                return -1;
            }
            memcpy(raw_buf, payload_ptr, (size_t)payload_raw_size);
        }
    }

    size_t off = 0;
    size_t rec_idx = 0;
    while (off < (size_t)payload_raw_size) {
        if (off + sizeof(SpkgFileRecHeader) > (size_t)payload_raw_size || rec_idx >= out_pkg->files_count) {
            free(raw_buf);
            pkg_package_free(out_pkg);
            snprintf(err, err_sz, "corrupt payload record stream");
            return -1;
        }
        uint32_t path_len = read_le32(raw_buf + off);
        uint32_t mode = read_le32(raw_buf + off + 4);
        uint64_t data_len = read_le64(raw_buf + off + 8);
        off += sizeof(SpkgFileRecHeader);
        uint64_t remaining = payload_raw_size - (uint64_t)off;
        if ((uint64_t)path_len > remaining || data_len > remaining - (uint64_t)path_len) {
            free(raw_buf);
            pkg_package_free(out_pkg);
            snprintf(err, err_sz, "truncated payload file record");
            return -1;
        }
        PkgFileEntry* fe = &out_pkg->files[rec_idx];
        if (!fe->path || strlen(fe->path) != path_len || memcmp(fe->path, raw_buf + off, path_len) != 0 ||
            fe->size != data_len || fe->mode != mode) {
            free(raw_buf);
            pkg_package_free(out_pkg);
            snprintf(err, err_sz, "payload record does not match signed manifest");
            return -1;
        }
        off += path_len;
        char calc_hex[65];
        if (sha256_hex_buf(raw_buf + off, (size_t)data_len, calc_hex) != 0 ||
            strcmp(calc_hex, fe->sha256_hex) != 0) {
            free(raw_buf);
            pkg_package_free(out_pkg);
            snprintf(err, err_sz, "file %s SHA-256 mismatch", fe->path);
            return -1;
        }
        if (data_len > 0) {
            fe->data = malloc((size_t)data_len);
            if (!fe->data) {
                free(raw_buf);
                pkg_package_free(out_pkg);
                snprintf(err, err_sz, "out of memory");
                return -1;
            }
            memcpy(fe->data, raw_buf + off, (size_t)data_len);
        }
        off += (size_t)data_len;
        rec_idx++;
    }
    free(raw_buf);
    if (rec_idx != out_pkg->files_count) {
        pkg_package_free(out_pkg);
        snprintf(err, err_sz, "payload file count mismatch");
        return -1;
    }
    return 0;
}

static int read_exact_fd(int fd, uint8_t* dst, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, dst + off, len - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

typedef struct {
    int fd;
    uint16_t comp_type;
    uint64_t comp_rem;
    uint64_t raw_read;
    EVP_MD_CTX* payload_md;
    z_stream zs;
    int z_init;
    int z_eof;
    uint8_t in_buf[65536];
} SpkgStreamReader;

static int spkg_stream_init(SpkgStreamReader* sr,
                            int fd,
                            uint16_t comp_type,
                            uint64_t comp_size,
                            EVP_MD_CTX* payload_md) {
    memset(sr, 0, sizeof(*sr));
    sr->fd = fd;
    sr->comp_type = comp_type;
    sr->comp_rem = comp_size;
    sr->payload_md = payload_md;
    if (comp_type == SPKG_COMP_ZLIB) {
        if (inflateInit(&sr->zs) != Z_OK) return -1;
        sr->z_init = 1;
    }
    return 0;
}

static void spkg_stream_free(SpkgStreamReader* sr) {
    if (sr->z_init) {
        inflateEnd(&sr->zs);
        sr->z_init = 0;
    }
}

static int spkg_stream_read_exact(SpkgStreamReader* sr, uint8_t* dst, size_t len) {
    if (len == 0) return 0;
    if (sr->comp_type == SPKG_COMP_NONE) {
        if (len > sr->comp_rem) return -1;
        if (read_exact_fd(sr->fd, dst, len) != 0) return -1;
        if (sr->payload_md && EVP_DigestUpdate(sr->payload_md, dst, len) != 1) return -1;
        sr->comp_rem -= len;
        sr->raw_read += len;
        return 0;
    }
    sr->zs.next_out = dst;
    sr->zs.avail_out = (uInt)len;
    while (sr->zs.avail_out > 0) {
        if (sr->zs.avail_in == 0 && sr->comp_rem > 0) {
            size_t want = sizeof(sr->in_buf);
            if (sr->comp_rem < want) want = (size_t)sr->comp_rem;
            if (read_exact_fd(sr->fd, sr->in_buf, want) != 0) return -1;
            if (sr->payload_md && EVP_DigestUpdate(sr->payload_md, sr->in_buf, want) != 1) return -1;
            sr->comp_rem -= want;
            sr->zs.next_in = sr->in_buf;
            sr->zs.avail_in = (uInt)want;
        }
        if (sr->zs.avail_in == 0 && sr->z_eof) return -1;
        int zrc = inflate(&sr->zs, Z_NO_FLUSH);
        if (zrc == Z_STREAM_END) {
            sr->z_eof = 1;
        } else if (zrc != Z_OK) {
            return -1;
        }
        if (sr->zs.avail_out > 0 && sr->z_eof) return -1;
    }
    sr->raw_read += len;
    return 0;
}

static int spkg_stream_finish(SpkgStreamReader* sr) {
    if (sr->comp_type == SPKG_COMP_ZLIB) {
        uint8_t extra = 0;
        while (!sr->z_eof) {
            if (sr->zs.avail_in == 0 && sr->comp_rem > 0) {
                size_t want = sizeof(sr->in_buf);
                if (sr->comp_rem < want) want = (size_t)sr->comp_rem;
                if (read_exact_fd(sr->fd, sr->in_buf, want) != 0) return -1;
                if (sr->payload_md && EVP_DigestUpdate(sr->payload_md, sr->in_buf, want) != 1) return -1;
                sr->comp_rem -= want;
                sr->zs.next_in = sr->in_buf;
                sr->zs.avail_in = (uInt)want;
            }
            sr->zs.next_out = &extra;
            sr->zs.avail_out = 1;
            int zrc = inflate(&sr->zs, Z_NO_FLUSH);
            if (sr->zs.avail_out == 0) {
                /* Unexpected trailing uncompressed bytes */
                return -1;
            }
            if (zrc == Z_STREAM_END) {
                sr->z_eof = 1;
                break;
            }
            if (zrc != Z_OK) return -1;
            if (sr->zs.avail_in == 0 && sr->comp_rem == 0) return -1;
        }
    }
    while (sr->comp_rem > 0) {
        size_t want = sizeof(sr->in_buf);
        if (sr->comp_rem < want) want = (size_t)sr->comp_rem;
        if (read_exact_fd(sr->fd, sr->in_buf, want) != 0) return -1;
        if (sr->payload_md && EVP_DigestUpdate(sr->payload_md, sr->in_buf, want) != 1) return -1;
        sr->comp_rem -= want;
    }
    return 0;
}

static void cleanup_staged_files(PkgPackage* pkg) {
    if (!pkg || !pkg->files) return;
    for (size_t i = 0; i < pkg->files_count; i++) {
        if (pkg->files[i].staged_path) {
            unlink(pkg->files[i].staged_path);
        }
    }
}

int spkg_load_and_verify_file(const char* spkg_path,
                              const char* keys_path,
                              const char* dl_stage_dir,
                              size_t step_idx,
                              PkgPackage* out_pkg,
                              char* err,
                              size_t err_sz) {
    int fd = open(spkg_path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        snprintf(err, err_sz, "cannot open %s", spkg_path);
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(SpkgHeaderV1)) {
        close(fd);
        snprintf(err, err_sz, "spkg truncated header");
        return -1;
    }
    uint64_t blob_len = (uint64_t)st.st_size;

    uint8_t hdr[sizeof(SpkgHeaderV1)];
    if (read_exact_fd(fd, hdr, sizeof(hdr)) != 0) {
        close(fd);
        snprintf(err, err_sz, "spkg read header failed");
        return -1;
    }
    if (memcmp(hdr, SPKG_MAGIC, SPKG_MAGIC_LEN) != 0) {
        close(fd);
        snprintf(err, err_sz, "invalid spkg magic");
        return -1;
    }
    uint16_t version = read_le16(hdr + 8);
    uint16_t comp_type = read_le16(hdr + 10);
    uint32_t manifest_size = read_le32(hdr + 12);
    uint64_t payload_comp_size = read_le64(hdr + 16);
    uint64_t payload_raw_size = read_le64(hdr + 24);
    const uint8_t* payload_sha256 = hdr + 32;
    const uint8_t* signature = hdr + 64;

    if (version != SPKG_VERSION_1) {
        close(fd);
        snprintf(err, err_sz, "unsupported spkg version %u", version);
        return -1;
    }
    if (comp_type != SPKG_COMP_NONE && comp_type != SPKG_COMP_ZLIB) {
        close(fd);
        snprintf(err, err_sz, "unsupported spkg compression %u", comp_type);
        return -1;
    }
    if (manifest_size == 0 || manifest_size > 1024U * 1024U) {
        close(fd);
        snprintf(err, err_sz, "invalid manifest size");
        return -1;
    }
    if (payload_raw_size > 512ULL * 1024ULL * 1024ULL || payload_comp_size > 512ULL * 1024ULL * 1024ULL) {
        close(fd);
        snprintf(err, err_sz, "payload too large");
        return -1;
    }
    uint64_t expected_len = (uint64_t)sizeof(SpkgHeaderV1) + (uint64_t)manifest_size + payload_comp_size;
    if (blob_len != expected_len) {
        close(fd);
        snprintf(err, err_sz, "spkg length mismatch");
        return -1;
    }

    uint8_t* manifest_ptr = malloc(manifest_size);
    if (!manifest_ptr) {
        close(fd);
        snprintf(err, err_sz, "out of memory");
        return -1;
    }
    if (read_exact_fd(fd, manifest_ptr, manifest_size) != 0) {
        free(manifest_ptr);
        close(fd);
        snprintf(err, err_sz, "spkg read manifest failed");
        return -1;
    }
    if (verify_ed25519_with_keys_file(keys_path, hdr, 64, manifest_ptr, manifest_size, signature) != 0) {
        free(manifest_ptr);
        close(fd);
        snprintf(err, err_sz, "Ed25519 signature verification failed");
        return -1;
    }
    if (spkg_parse_manifest_json((const char*)manifest_ptr, manifest_size, out_pkg, err, err_sz) != 0) {
        free(manifest_ptr);
        close(fd);
        return -1;
    }
    free(manifest_ptr);

    /* Single pass: hash compressed payload bytes as they are streamed into decompression */
    EVP_MD_CTX* pctx = EVP_MD_CTX_new();
    uint8_t* io_buf = malloc(65536);
    SpkgStreamReader* sr = malloc(sizeof(SpkgStreamReader));
    if (!pctx || !io_buf || !sr || EVP_DigestInit_ex(pctx, EVP_sha256(), NULL) != 1 ||
        spkg_stream_init(sr, fd, comp_type, payload_comp_size, pctx) != 0) {
        if (pctx) EVP_MD_CTX_free(pctx);
        free(sr);
        free(io_buf);
        pkg_package_free(out_pkg);
        close(fd);
        snprintf(err, err_sz, "stream init failed");
        return -1;
    }

#define SPKG_MEM_FILE_MAX 16384U
#define SPKG_MEM_PKG_BUDGET (2U * 1024U * 1024U)

    static const char hex[] = "0123456789abcdef";
    size_t mem_used = 0;
    for (size_t rec_idx = 0; rec_idx < out_pkg->files_count; rec_idx++) {
        uint8_t rec_hdr[sizeof(SpkgFileRecHeader)];
        if (spkg_stream_read_exact(sr, rec_hdr, sizeof(rec_hdr)) != 0) {
            snprintf(err, err_sz, "corrupt payload record stream");
            goto fail_stream;
        }
        uint32_t path_len = read_le32(rec_hdr);
        uint32_t mode = read_le32(rec_hdr + 4);
        uint64_t data_len = read_le64(rec_hdr + 8);
        if (path_len == 0 || path_len >= 4096) {
            snprintf(err, err_sz, "invalid payload path length");
            goto fail_stream;
        }
        char path_buf[4096];
        if (spkg_stream_read_exact(sr, (uint8_t*)path_buf, path_len) != 0) {
            snprintf(err, err_sz, "truncated payload path");
            goto fail_stream;
        }
        PkgFileEntry* fe = &out_pkg->files[rec_idx];
        if (!fe->path || strlen(fe->path) != path_len || memcmp(fe->path, path_buf, path_len) != 0 ||
            fe->size != data_len || fe->mode != mode) {
            snprintf(err, err_sz, "payload record does not match signed manifest");
            goto fail_stream;
        }

        EVP_MD_CTX* fctx = EVP_MD_CTX_new();
        if (!fctx || EVP_DigestInit_ex(fctx, EVP_sha256(), NULL) != 1) {
            if (fctx) EVP_MD_CTX_free(fctx);
            snprintf(err, err_sz, "out of memory");
            goto fail_stream;
        }

        if (S_ISLNK(fe->mode)) {
            if (data_len > 0) {
                if (data_len > 4096) {
                    EVP_MD_CTX_free(fctx);
                    snprintf(err, err_sz, "symlink target too large");
                    goto fail_stream;
                }
                fe->data = malloc((size_t)data_len);
                if (!fe->data ||
                    spkg_stream_read_exact(sr, fe->data, (size_t)data_len) != 0 ||
                    EVP_DigestUpdate(fctx, fe->data, (size_t)data_len) != 1) {
                    EVP_MD_CTX_free(fctx);
                    snprintf(err, err_sz, "failed reading symlink %s", fe->path);
                    goto fail_stream;
                }
            }
        } else if (data_len <= SPKG_MEM_FILE_MAX && mem_used + (size_t)data_len <= SPKG_MEM_PKG_BUDGET) {
            fe->data = malloc(data_len > 0 ? (size_t)data_len : 1U);
            if (!fe->data) {
                EVP_MD_CTX_free(fctx);
                snprintf(err, err_sz, "out of memory");
                goto fail_stream;
            }
            if (data_len > 0 &&
                (spkg_stream_read_exact(sr, fe->data, (size_t)data_len) != 0 ||
                 EVP_DigestUpdate(fctx, fe->data, (size_t)data_len) != 1)) {
                EVP_MD_CTX_free(fctx);
                snprintf(err, err_sz, "failed decompressing %s", fe->path);
                goto fail_stream;
            }
            mem_used += (size_t)data_len;
        } else {
            char st_path[512];
            snprintf(st_path, sizeof(st_path), "%s/p%zu_f%zu", dl_stage_dir, step_idx, rec_idx);
            mode_t old_um = umask(0);
            int out_fd = open(st_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, mode & 0777U);
            umask(old_um);
            if (out_fd < 0) {
                EVP_MD_CTX_free(fctx);
                snprintf(err, err_sz, "failed staging %s", fe->path);
                goto fail_stream;
            }
            uint64_t f_rem = data_len;
            while (f_rem > 0) {
                size_t chunk = f_rem > 65536ULL ? 65536U : (size_t)f_rem;
                if (spkg_stream_read_exact(sr, io_buf, chunk) != 0 ||
                    EVP_DigestUpdate(fctx, io_buf, chunk) != 1) {
                    close(out_fd);
                    unlink(st_path);
                    EVP_MD_CTX_free(fctx);
                    snprintf(err, err_sz, "failed decompressing %s", fe->path);
                    goto fail_stream;
                }
                size_t woff = 0;
                while (woff < chunk) {
                    ssize_t w = write(out_fd, io_buf + woff, chunk - woff);
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        close(out_fd);
                        unlink(st_path);
                        EVP_MD_CTX_free(fctx);
                        snprintf(err, err_sz, "failed writing %s", fe->path);
                        goto fail_stream;
                    }
                    if (w == 0) {
                        close(out_fd);
                        unlink(st_path);
                        EVP_MD_CTX_free(fctx);
                        snprintf(err, err_sz, "short write staging %s", fe->path);
                        goto fail_stream;
                    }
                    woff += (size_t)w;
                }
                f_rem -= chunk;
            }
            close(out_fd);
            fe->staged_path = strdup(st_path);
            if (!fe->staged_path) {
                unlink(st_path);
                EVP_MD_CTX_free(fctx);
                snprintf(err, err_sz, "out of memory");
                goto fail_stream;
            }
        }

        uint8_t fdig[32];
        unsigned int fdlen = 0;
        if (EVP_DigestFinal_ex(fctx, fdig, &fdlen) != 1 || fdlen != 32) {
            EVP_MD_CTX_free(fctx);
            snprintf(err, err_sz, "SHA-256 finalize failed");
            goto fail_stream;
        }
        EVP_MD_CTX_free(fctx);
        char calc_hex[65];
        for (size_t b = 0; b < 32; b++) {
            calc_hex[b * 2] = hex[(fdig[b] >> 4) & 0xF];
            calc_hex[b * 2 + 1] = hex[fdig[b] & 0xF];
        }
        calc_hex[64] = '\0';
        if (strcmp(calc_hex, fe->sha256_hex) != 0) {
            snprintf(err, err_sz, "file %s SHA-256 mismatch", fe->path);
            goto fail_stream;
        }
    }

    if (spkg_stream_finish(sr) != 0) {
        snprintf(err, err_sz, "payload stream trailer invalid");
        goto fail_stream;
    }

    uint8_t actual_sha[32];
    unsigned int dlen = 0;
    if (EVP_DigestFinal_ex(pctx, actual_sha, &dlen) != 1 || dlen != 32 ||
        memcmp(actual_sha, payload_sha256, 32) != 0) {
        snprintf(err, err_sz, "payload SHA-256 verification failed");
        goto fail_stream;
    }

    uint64_t total_raw = sr->raw_read;
    spkg_stream_free(sr);
    free(sr);
    EVP_MD_CTX_free(pctx);
    free(io_buf);
    close(fd);
    if (total_raw != payload_raw_size) {
        cleanup_staged_files(out_pkg);
        pkg_package_free(out_pkg);
        snprintf(err, err_sz, "payload raw size mismatch");
        return -1;
    }
    return 0;

fail_stream:
    spkg_stream_free(sr);
    free(sr);
    EVP_MD_CTX_free(pctx);
    free(io_buf);
    close(fd);
    cleanup_staged_files(out_pkg);
    pkg_package_free(out_pkg);
    return -1;
}
