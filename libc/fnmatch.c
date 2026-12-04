#include <ctype.h>
#include <fnmatch.h>
#include <stddef.h>

static unsigned char fold_char(unsigned char ch, int flags) {
    if (flags & FNM_CASEFOLD) return (unsigned char)tolower(ch);
    return ch;
}

static int match_bracket(const char** pat, unsigned char ch, int flags) {
    const char* p = *pat;
    int negate = 0;
    if (*p == '!' || *p == '^') {
        negate = 1;
        p++;
    }
    unsigned char target = fold_char(ch, flags);
    int matched = 0;
    int first = 1;
    while (*p && (*p != ']' || first)) {
        first = 0;
        if (*p == '\\' && !(flags & FNM_NOESCAPE) && p[1]) {
            p++;
        }
        unsigned char start = fold_char((unsigned char)*p++, flags);
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            if (*p == '\\' && !(flags & FNM_NOESCAPE) && p[1]) {
                p++;
            }
            unsigned char end = fold_char((unsigned char)*p++, flags);
            if (start <= target && target <= end) matched = 1;
        } else if (start == target) {
            matched = 1;
        }
    }
    if (*p != ']') return -1;
    *pat = p + 1;
    return negate ? !matched : matched;
}

static int fnmatch_internal(const char* p, const char* s, const char* s_start, int flags) {
    while (*p) {
        char pc = *p++;
        if (pc == '*') {
            while (*p == '*') p++;
            if ((flags & FNM_PERIOD) && *s == '.' && (s == s_start || ((flags & FNM_PATHNAME) && s[-1] == '/'))) {
                return FNM_NOMATCH;
            }
            if (!*p) {
                if (flags & FNM_PATHNAME) {
                    for (const char* q = s; *q; q++) {
                        if (*q == '/') return FNM_NOMATCH;
                    }
                }
                return 0;
            }
            for (;;) {
                if (fnmatch_internal(p, s, s_start, flags) == 0) return 0;
                if (!*s || ((flags & FNM_PATHNAME) && *s == '/')) break;
                s++;
            }
            return FNM_NOMATCH;
        }
        if (pc == '?') {
            if (!*s || ((flags & FNM_PATHNAME) && *s == '/')) return FNM_NOMATCH;
            if ((flags & FNM_PERIOD) && *s == '.' && (s == s_start || ((flags & FNM_PATHNAME) && s[-1] == '/'))) {
                return FNM_NOMATCH;
            }
            s++;
            continue;
        }
        if (pc == '[') {
            if (!*s || ((flags & FNM_PATHNAME) && *s == '/')) return FNM_NOMATCH;
            if ((flags & FNM_PERIOD) && *s == '.' && (s == s_start || ((flags & FNM_PATHNAME) && s[-1] == '/'))) {
                return FNM_NOMATCH;
            }
            const char* saved = p;
            int res = match_bracket(&p, (unsigned char)*s, flags);
            if (res < 0) {
                if (*s != '[') return FNM_NOMATCH;
                p = saved;
            } else if (!res) {
                return FNM_NOMATCH;
            }
            s++;
            continue;
        }
        if (pc == '\\' && !(flags & FNM_NOESCAPE)) {
            if (!*p) return FNM_NOMATCH;
            pc = *p++;
        }
        if (!*s || fold_char((unsigned char)pc, flags) != fold_char((unsigned char)*s, flags)) {
            return FNM_NOMATCH;
        }
        s++;
    }
    if ((flags & FNM_LEADING_DIR) && *s == '/') return 0;
    return *s ? FNM_NOMATCH : 0;
}

int fnmatch(const char* pattern, const char* string, int flags) {
    if (!pattern || !string) return FNM_NOMATCH;
    return fnmatch_internal(pattern, string, string, flags);
}
