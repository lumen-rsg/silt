#include "ldso_internal.h"

#ifndef LDSO_HOST_TEST
#include "libneva.h"
#endif

size_t ld_strlen(const char* s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

int ld_strcmp(const char* a, const char* b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

int ld_strncmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) return (unsigned char)a[i] - (unsigned char)b[i];
        if (!a[i]) return 0;
    }
    return 0;
}

typedef uint64_t __attribute__((__may_alias__)) U64Alias;

void* ld_memcpy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
#if defined(__aarch64__)
    if (n >= 8U) {
        while (n >= 32U) {
            uint64_t v0, v1, v2, v3;
            __builtin_memcpy(&v0, s, 8U);
            __builtin_memcpy(&v1, s + 8U, 8U);
            __builtin_memcpy(&v2, s + 16U, 8U);
            __builtin_memcpy(&v3, s + 24U, 8U);
            __builtin_memcpy(d, &v0, 8U);
            __builtin_memcpy(d + 8U, &v1, 8U);
            __builtin_memcpy(d + 16U, &v2, 8U);
            __builtin_memcpy(d + 24U, &v3, 8U);
            d += 32U;
            s += 32U;
            n -= 32U;
        }
        while (n >= 8U) {
            uint64_t v;
            __builtin_memcpy(&v, s, 8U);
            __builtin_memcpy(d, &v, 8U);
            d += 8U;
            s += 8U;
            n -= 8U;
        }
    }
#else
    if (n >= 16U && ((((uintptr_t)d ^ (uintptr_t)s) & 7U) == 0U)) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = *s++;
            n--;
        }
        U64Alias* dw = (U64Alias*)(uintptr_t)d;
        const U64Alias* sw = (const U64Alias*)(uintptr_t)s;
        while (n >= 32U) {
            dw[0] = sw[0];
            dw[1] = sw[1];
            dw[2] = sw[2];
            dw[3] = sw[3];
            dw += 4;
            sw += 4;
            n -= 32U;
        }
        while (n >= 8U) {
            *dw++ = *sw++;
            n -= 8U;
        }
        d = (uint8_t*)dw;
        s = (const uint8_t*)sw;
    }
#endif
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void* ld_memset(void* dst, int c, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    uint8_t byte = (uint8_t)c;
    if (n >= 16U) {
        while (((uintptr_t)d & 7U) != 0U) {
            *d++ = byte;
            n--;
        }
        uint64_t word = (uint64_t)byte * 0x0101010101010101ULL;
        U64Alias* w = (U64Alias*)(uintptr_t)d;
        while (n >= 32U) {
            w[0] = word;
            w[1] = word;
            w[2] = word;
            w[3] = word;
            w += 4;
            n -= 32U;
        }
        while (n >= 8U) {
            *w++ = word;
            n -= 8U;
        }
        d = (uint8_t*)w;
    }
    for (size_t i = 0; i < n; i++) d[i] = byte;
    return dst;
}

const char* ld_strchr(const char* s, int c) {
    if (!s) return NULL;
    while (*s) {
        if (*s == (char)c) return s;
        s++;
    }
    return NULL;
}

void ld_strlcpy(char* dst, const char* src, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1U < cap && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

const char* ld_basename(const char* path) {
    if (!path) return "";
    const char* last = path;
    for (const char* p = path; *p; p++) {
        if (*p == '/') last = p + 1;
    }
    return last;
}

int ldso_canonicalize_path(const char* path, char* out, size_t cap) {
    if (!path || !out || cap < 2U) return -1;
    if (path[0] == '\0') {
        out[0] = '\0';
        return 0;
    }
    int absolute = (path[0] == '/');
    size_t out_len = 0;
    if (absolute) {
        out[out_len++] = '/';
    }

    size_t seg_starts[64];
    size_t seg_count = 0;
    const char* p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1U && start[0] == '.') {
            continue;
        }
        if (len == 2U && start[0] == '.' && start[1] == '.') {
            if (seg_count > 0U) {
                out_len = seg_starts[--seg_count];
            } else if (!absolute) {
                if (out_len > 0U) {
                    if (out_len + 1U >= cap) return -1;
                    out[out_len++] = '/';
                }
                if (out_len + 2U >= cap) return -1;
                out[out_len++] = '.';
                out[out_len++] = '.';
            }
            continue;
        }
        if (seg_count >= 64U) return -1;
        size_t save_len = out_len;
        if (out_len > (absolute ? 1U : 0U)) {
            if (out_len + 1U >= cap) return -1;
            out[out_len++] = '/';
        }
        if (out_len + len >= cap) return -1;
        ld_memcpy(out + out_len, start, len);
        out_len += len;
        seg_starts[seg_count++] = save_len;
    }

    if (out_len == 0U && !absolute) {
        out[out_len++] = '.';
    }
    out[out_len] = '\0';
    return 0;
}

int ldso_obj_range_valid(const LdsoObject* obj, uintptr_t addr, size_t len,
                         uint32_t req_prot) {
    if (!obj || obj->segment_count == 0U
        || obj->segment_count > LDSO_MAX_SEGMENTS) {
        return 0;
    }
    uintptr_t end = 0;
    if (__builtin_add_overflow(addr, len, &end)) return 0;
    if (len == 0U) {
        for (size_t i = 0; i < obj->segment_count; i++) {
            const LdsoSegment* seg = &obj->segments[i];
            if ((seg->prot & req_prot) != req_prot) continue;
            if (addr >= seg->start && addr - seg->start <= seg->len) return 1;
        }
        return 0;
    }
    uintptr_t cur = addr;
    while (cur < end) {
        int advanced = 0;
        for (size_t i = 0; i < obj->segment_count; i++) {
            const LdsoSegment* seg = &obj->segments[i];
            if ((seg->prot & req_prot) != req_prot) continue;
            uintptr_t seg_end = 0;
            if (__builtin_add_overflow(seg->start, seg->len, &seg_end)) continue;
            if (cur >= seg->start && cur < seg_end) {
                cur = seg_end;
                advanced = 1;
                break;
            }
        }
        if (!advanced) return 0;
    }
    return 1;
}

void ldso_parse_auxv(LdsoState* state, const uintptr_t* auxv) {
    if (!state || !auxv) return;
    int has_uid = 0, has_euid = 0, has_gid = 0, has_egid = 0;
    uintptr_t uid = 0, euid = 0, gid = 0, egid = 0;
    for (size_t i = 0; i < 128U; i++) {
        uintptr_t tag = auxv[i * 2U];
        uintptr_t val = auxv[i * 2U + 1U];
        if (tag == AT_NULL) break;
        switch (tag) {
            case AT_SECURE:
                if (val != 0U) state->secure = 1;
                break;
            case AT_UID:
                uid = val;
                has_uid = 1;
                break;
            case AT_EUID:
                euid = val;
                has_euid = 1;
                break;
            case AT_GID:
                gid = val;
                has_gid = 1;
                break;
            case AT_EGID:
                egid = val;
                has_egid = 1;
                break;
            case AT_RANDOM:
                if (val != 0U) state->aux_random = val;
                break;
            case AT_HWCAP:
                state->aux_hwcap = (uint64_t)val;
                break;
            default:
                break;
        }
    }
    if ((has_uid && has_euid && uid != euid)
        || (has_gid && has_egid && gid != egid)) {
        state->secure = 1;
    }
}

uint64_t ldso_compute_hwcap(void) {
    uint64_t hwcap = 0ULL;
#if defined(__aarch64__) || defined(LDSO_HOST_TEST)
    // ARMv8-A mandates FP and ASIMD (NEON). Advertise optional features only
    // when guaranteed by the target profile, avoiding unemulated EL1 MRS traps.
    hwcap |= LDSO_HWCAP_FP | LDSO_HWCAP_ASIMD;
#if defined(__ARM_FEATURE_AES)
    hwcap |= LDSO_HWCAP_AES | LDSO_HWCAP_PMULL;
#endif
#if defined(__ARM_FEATURE_SHA2)
    hwcap |= LDSO_HWCAP_SHA1 | LDSO_HWCAP_SHA2;
#endif
#if defined(__ARM_FEATURE_CRC32)
    hwcap |= LDSO_HWCAP_CRC32;
#endif
#if defined(__ARM_FEATURE_ATOMICS)
    hwcap |= LDSO_HWCAP_ATOMICS;
#endif
#if defined(__ARM_FEATURE_DOTPROD)
    hwcap |= LDSO_HWCAP_ASIMDDP;
#endif
#endif
    return hwcap;
}

void ldso_populate_auxv(LdsoState* state, uintptr_t uid, uintptr_t euid,
                        uintptr_t gid, uintptr_t egid, const char* execfn) {
    if (!state) return;
    if (state->aux_hwcap == 0ULL) {
        state->aux_hwcap = ldso_compute_hwcap();
    }
    const LdsoObject* main_obj = &state->objects[0];
    const LdsoObject* ldso_obj = &state->objects[1];

    const char* resolved_fn = "";
    if (main_obj->used && main_obj->path[0] == '/') {
        resolved_fn = main_obj->path;
    } else if (execfn && execfn[0] != '\0') {
        resolved_fn = execfn;
    } else if (main_obj->used && main_obj->path[0] != '\0') {
        resolved_fn = main_obj->path;
    }
    ld_strlcpy(state->execfn, resolved_fn, sizeof(state->execfn));

    uintptr_t rand_ptr = state->aux_random
        ? state->aux_random : (uintptr_t)state->aux_random_bytes;
    size_t idx = 0U;
    if (main_obj->used && main_obj->phdr && main_obj->phnum > 0U) {
        state->auxv[idx++] = AT_PHDR;
        state->auxv[idx++] = (uintptr_t)main_obj->phdr;
        state->auxv[idx++] = AT_PHENT;
        state->auxv[idx++] = sizeof(LdsoElf64Phdr);
        state->auxv[idx++] = AT_PHNUM;
        state->auxv[idx++] = (uintptr_t)main_obj->phnum;
    }
    state->auxv[idx++] = AT_PAGESZ;
    state->auxv[idx++] = LDSO_PAGE_SIZE;
    if (ldso_obj->used && ldso_obj->load_bias != 0U) {
        state->auxv[idx++] = AT_BASE;
        state->auxv[idx++] = ldso_obj->load_bias;
    }
    state->auxv[idx++] = AT_FLAGS;
    state->auxv[idx++] = 0U;
    if (main_obj->used && main_obj->entry != 0U) {
        state->auxv[idx++] = AT_ENTRY;
        state->auxv[idx++] = main_obj->entry;
    }
    state->auxv[idx++] = AT_UID;
    state->auxv[idx++] = uid;
    state->auxv[idx++] = AT_EUID;
    state->auxv[idx++] = euid;
    state->auxv[idx++] = AT_GID;
    state->auxv[idx++] = gid;
    state->auxv[idx++] = AT_EGID;
    state->auxv[idx++] = egid;
    state->auxv[idx++] = AT_HWCAP;
    state->auxv[idx++] = (uintptr_t)state->aux_hwcap;
    state->auxv[idx++] = AT_SECURE;
    state->auxv[idx++] = (uintptr_t)(state->secure ? 1U : 0U);
    state->auxv[idx++] = AT_RANDOM;
    state->auxv[idx++] = rand_ptr;
    state->auxv[idx++] = AT_EXECFN;
    state->auxv[idx++] = (uintptr_t)state->execfn;
    state->auxv[idx++] = AT_NULL;
    state->auxv[idx++] = 0U;
}

static int join_and_canonicalize(const char* dir, size_t dir_len,
                                 const char* rel, size_t rel_len,
                                 char* out, size_t cap) {
    char combined[LDSO_PATH_MAX];
    if (dir_len == 0U || rel_len == 0U) return -1;
    if (dir_len + 1U + rel_len >= sizeof(combined)) return -1;
    ld_memcpy(combined, dir, dir_len);
    size_t pos = dir_len;
    if (combined[pos - 1U] != '/') combined[pos++] = '/';
    ld_memcpy(combined + pos, rel, rel_len);
    combined[pos + rel_len] = '\0';
    return ldso_canonicalize_path(combined, out, cap);
}

int ldso_resolve_exec_path(const char* argv0, const char* cwd,
                           const char* path_env, int secure,
                           int (*path_exists)(const char*, void*),
                           void* ctx, char* out, size_t cap) {
    if (!argv0 || !argv0[0] || !out || cap < 2U) return -1;
    size_t alen = ld_strlen(argv0);

    if (argv0[0] == '/') {
        return ldso_canonicalize_path(argv0, out, cap);
    }

    if (ld_strchr(argv0, '/') != NULL) {
        if (cwd && cwd[0] == '/') {
            return join_and_canonicalize(cwd, ld_strlen(cwd), argv0, alen,
                                         out, cap);
        }
        if (secure) return -1;
        return ldso_canonicalize_path(argv0, out, cap);
    }

    if (!path_exists) return -1;
    const char* search = (path_env && path_env[0]) ? path_env : "/bin:/usr/bin";
    const char* cur = search;
    for (;;) {
        const char* colon = ld_strchr(cur, ':');
        size_t dlen = colon ? (size_t)(colon - cur) : ld_strlen(cur);
        char cand[LDSO_PATH_MAX];
        int cand_ok = 0;

        if (dlen == 0U) {
            if (!secure && cwd && cwd[0] == '/') {
                cand_ok = (join_and_canonicalize(cwd, ld_strlen(cwd),
                                                 argv0, alen,
                                                 cand, sizeof(cand)) == 0);
            }
        } else if (cur[0] == '/') {
            cand_ok = (join_and_canonicalize(cur, dlen, argv0, alen,
                                             cand, sizeof(cand)) == 0);
        } else if (!secure && cwd && cwd[0] == '/') {
            char abs_dir[LDSO_PATH_MAX];
            if (dlen < sizeof(abs_dir)) {
                char dir_tmp[LDSO_PATH_MAX];
                ld_memcpy(dir_tmp, cur, dlen);
                dir_tmp[dlen] = '\0';
                if (join_and_canonicalize(cwd, ld_strlen(cwd), dir_tmp, dlen,
                                          abs_dir, sizeof(abs_dir)) == 0) {
                    cand_ok = (join_and_canonicalize(abs_dir, ld_strlen(abs_dir),
                                                     argv0, alen,
                                                     cand, sizeof(cand)) == 0);
                }
            }
        }

        if (cand_ok && cand[0] == '/' && path_exists(cand, ctx)) {
            if (ld_strlen(cand) >= cap) return -1;
            ld_strlcpy(out, cand, cap);
            return 0;
        }
        if (!colon) break;
        cur = colon + 1;
    }

    // Fallback to standard system binary directories if PATH omitted them.
    static const char* const fallback_dirs[] = { "/bin", "/usr/bin" };
    for (size_t i = 0; i < 2U; i++) {
        char cand[LDSO_PATH_MAX];
        if (join_and_canonicalize(fallback_dirs[i], ld_strlen(fallback_dirs[i]),
                                  argv0, alen, cand, sizeof(cand)) == 0
            && path_exists(cand, ctx)) {
            if (ld_strlen(cand) >= cap) return -1;
            ld_strlcpy(out, cand, cap);
            return 0;
        }
    }
    return -1;
}

int ldso_is_secure_scrubbed_env(const char* entry, size_t len) {
    if (!entry || len < 4U) return 0;
    if (ld_strncmp(entry, "LD_", 3U) == 0) {
        for (size_t i = 3U; i < len; i++) {
            if (entry[i] == '=') return 1;
        }
    }
    return 0;
}

static int path_has_dotdot(const char* path) {
    const char* p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') p++;
        if ((size_t)(p - start) == 2U && start[0] == '.' && start[1] == '.') {
            return 1;
        }
    }
    return 0;
}

static int match_dst_token(const char* p, size_t rem, const char* token,
                           size_t* consumed_out) {
    size_t tlen = ld_strlen(token);
    if (rem >= 1U + tlen && p[0] == '$'
        && ld_strncmp(p + 1U, token, tlen) == 0) {
        if (rem == 1U + tlen || p[1U + tlen] == '/' || p[1U + tlen] == ':') {
            *consumed_out = 1U + tlen;
            return 1;
        }
    }
    if (rem >= 3U + tlen && p[0] == '$' && p[1] == '{'
        && ld_strncmp(p + 2U, token, tlen) == 0 && p[2U + tlen] == '}') {
        *consumed_out = 3U + tlen;
        return 1;
    }
    return 0;
}

int ldso_expand_rpath_entry(const char* entry, size_t entry_len,
                            const char* origin_path, int secure,
                            char* out, size_t cap) {
    if (!entry || entry_len == 0U || !out || cap < 2U) return -1;

    char origin_dir[LDSO_PATH_MAX];
    int has_origin = 0;
    if (origin_path && origin_path[0] != '\0') {
        const char* last_slash = NULL;
        for (const char* s = origin_path; *s; s++) {
            if (*s == '/') last_slash = s;
        }
        if (last_slash) {
            size_t dir_len = (last_slash == origin_path)
                ? 1U : (size_t)(last_slash - origin_path);
            if (dir_len < sizeof(origin_dir)) {
                ld_memcpy(origin_dir, origin_path, dir_len);
                origin_dir[dir_len] = '\0';
                has_origin = 1;
            }
        }
    }

    size_t pos = 0;
    size_t i = 0;
    while (i < entry_len) {
        if (entry[i] == '$') {
            size_t consumed = 0;
            const char* repl = NULL;
            if (match_dst_token(entry + i, entry_len - i, "ORIGIN", &consumed)) {
                if (!has_origin) return -1;
                if (secure && origin_dir[0] != '/') return -1;
                repl = origin_dir;
            } else if (match_dst_token(entry + i, entry_len - i, "LIB",
                                       &consumed)) {
                repl = "lib";
            } else if (match_dst_token(entry + i, entry_len - i, "PLATFORM",
                                       &consumed)) {
                repl = "aarch64";
            }
            if (repl) {
                size_t rlen = ld_strlen(repl);
                if (rlen >= cap - pos) return -1;
                ld_memcpy(out + pos, repl, rlen);
                pos += rlen;
                i += consumed;
                continue;
            }
        }
        if (pos + 1U >= cap) return -1;
        out[pos++] = entry[i++];
    }
    out[pos] = '\0';
    if (pos == 0U) return -1;
    if (secure && (out[0] != '/' || path_has_dotdot(out))) return -1;
    return 0;
}

static uintptr_t ldso_thread_token(void) {
#ifdef LDSO_HOST_TEST
    return 1U;
#else
    uintptr_t tp = ldso_arch_get_tp();
    if (tp != 0U) return tp;
    uint32_t tid = sys_gettid();
    return ((uintptr_t)tid << 1) | 1U;
#endif
}

void ldso_lock_acquire(LdsoLock* lock) {
    if (!lock) return;
    uintptr_t me = ldso_thread_token();
    if (__atomic_load_n(&lock->owner, __ATOMIC_RELAXED) == me) {
        lock->depth++;
        return;
    }
    uint32_t spins = 0;
    for (;;) {
        uint32_t expected = 0U;
        if (__atomic_compare_exchange_n(
                &lock->lock, &expected, 1U, 0,
                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            __atomic_store_n(&lock->owner, me, __ATOMIC_RELAXED);
            lock->depth = 1U;
            return;
        }
        if (++spins >= 64U) {
            spins = 0;
#ifndef LDSO_HOST_TEST
            sys_yield();
#endif
        } else {
#if defined(__aarch64__) && !defined(LDSO_HOST_TEST)
            __asm__ volatile("yield" ::: "memory");
#endif
        }
    }
}

void ldso_lock_release(LdsoLock* lock) {
    if (!lock) return;
    if (lock->depth > 1U) {
        lock->depth--;
        return;
    }
    lock->depth = 0;
    __atomic_store_n(&lock->owner, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&lock->lock, 0U, __ATOMIC_RELEASE);
}

static void format_error_buf(char* dst, size_t cap,
                             const char* prefix, const char* detail) {
    size_t pos = 0;
    for (size_t i = 0; prefix && prefix[i] && pos + 1U < cap; i++) {
        dst[pos++] = prefix[i];
    }
    for (size_t i = 0; detail && detail[i] && pos + 1U < cap; i++) {
        dst[pos++] = detail[i];
    }
    dst[pos] = '\0';
}

void ld_set_error(LdsoState* state, const char* prefix, const char* detail) {
    if (!state) return;
    uintptr_t tok = ldso_thread_token();
    ldso_lock_acquire(&state->error_lock);
    format_error_buf(state->dlerror_buf, sizeof(state->dlerror_buf),
                     prefix, detail);
    state->dlerror_pending = 1;

    LdsoThreadError* slot = NULL;
    LdsoThreadError* free_slot = NULL;
    LdsoThreadError* idle_slot = NULL;
    for (size_t i = 0; i < LDSO_DLERROR_SLOTS; i++) {
        LdsoThreadError* cur = &state->thread_errors[i];
        if (cur->thread_token == tok) {
            slot = cur;
            break;
        }
        if (!free_slot && cur->thread_token == 0U) free_slot = cur;
        if (!idle_slot && !cur->pending) idle_slot = cur;
    }
    if (!slot) slot = free_slot;
    if (!slot) slot = idle_slot;
    if (!slot) {
        slot = &state->thread_errors[
            state->error_evict_cursor++ % LDSO_DLERROR_SLOTS];
    }
    slot->thread_token = tok;
    format_error_buf(slot->buf, sizeof(slot->buf), prefix, detail);
    slot->pending = 1;
    ldso_lock_release(&state->error_lock);
}

char* ld_get_error(LdsoState* state) {
    if (!state) return NULL;
    uintptr_t tok = ldso_thread_token();
    char* result = NULL;
    ldso_lock_acquire(&state->error_lock);
    for (size_t i = 0; i < LDSO_DLERROR_SLOTS; i++) {
        LdsoThreadError* cur = &state->thread_errors[i];
        if (cur->thread_token == tok) {
            if (cur->pending) {
                cur->pending = 0;
                result = cur->buf;
            }
            break;
        }
    }
    if (result) {
        state->dlerror_pending = 0;
    }
    ldso_lock_release(&state->error_lock);
    return result;
}

void ld_console_write(uint32_t console, const char* msg) {
#ifdef LDSO_HOST_TEST
    (void)console;
    (void)msg;
#else
    if (!console || !msg) return;
    (void)sys_rpc(console, CONSOLE_RPC_PRINT,
                  (uint64_t)(uintptr_t)msg, ld_strlen(msg));
#endif
}

__attribute__((noreturn)) void ld_die(uint32_t console, const char* msg) {
#ifdef LDSO_HOST_TEST
    (void)console;
    (void)msg;
    __builtin_trap();
#else
    ld_console_write(console, "ld-silt.so.1: ");
    ld_console_write(console, msg);
    ld_console_write(console, "\n");
    sys_exit(127);
    for (;;) {}
#endif
}
