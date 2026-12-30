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

static int is_leading_period(const char* s, const char* s_start, int flags) {
    return (flags & FNM_PERIOD) && *s == '.'
        && (s == s_start || ((flags & FNM_PATHNAME) && s[-1] == '/'));
}

// Iterative O(N*M) wildcard matcher preventing exponential backtracking ReDoS.
static int fnmatch_internal(const char* p, const char* s, const char* s_start, int flags) {
    const char* star_p = NULL;
    const char* star_s = NULL;

    for (;;) {
        if (*p == '*') {
            while (*p == '*') p++;
            if (is_leading_period(s, s_start, flags)) return FNM_NOMATCH;
            star_p = p;
            star_s = s;
            continue;
        }
        if (*p == '\0') {
            if (*s == '\0' || ((flags & FNM_LEADING_DIR) && *s == '/')) return 0;
            // Fall through to backtrack if a previous '*' is active.
        } else if (*p == '?') {
            if (*s != '\0' && !((flags & FNM_PATHNAME) && *s == '/')
                && !is_leading_period(s, s_start, flags)) {
                p++;
                s++;
                continue;
            }
        } else if (*p == '[') {
            if (*s != '\0' && !((flags & FNM_PATHNAME) && *s == '/')
                && !is_leading_period(s, s_start, flags)) {
                const char* next_p = p + 1;
                int res = match_bracket(&next_p, (unsigned char)*s, flags);
                if (res > 0) {
                    p = next_p;
                    s++;
                    continue;
                }
                if (res < 0 && *s == '[') {
                    p++;
                    s++;
                    continue;
                }
            }
        } else {
            const char* next_p = p;
            char pc = *next_p++;
            if (pc == '\\' && !(flags & FNM_NOESCAPE)) {
                if (!*next_p) return FNM_NOMATCH;
                pc = *next_p++;
            }
            if (*s != '\0'
                && fold_char((unsigned char)pc, flags) == fold_char((unsigned char)*s, flags)) {
                if ((flags & FNM_PATHNAME) && *s == '/') {
                    // Do not allow an earlier '*' to backtrack across '/'.
                    star_p = NULL;
                    star_s = NULL;
                }
                p = next_p;
                s++;
                continue;
            }
        }

        // Mismatch: backtrack to the most recent '*' within the current segment.
        if (star_p) {
            if (*star_s == '\0' || ((flags & FNM_PATHNAME) && *star_s == '/')) {
                return FNM_NOMATCH;
            }
            star_s++;
            s = star_s;
            p = star_p;
            continue;
        }
        return FNM_NOMATCH;
    }
}

int fnmatch(const char* pattern, const char* string, int flags) {
    if (!pattern || !string) return FNM_NOMATCH;
    return fnmatch_internal(pattern, string, string, flags);
}
