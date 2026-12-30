#include "libneva.h"
#include "strtod-impl.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct SiltHeapBlock {
    size_t size;
    size_t prev_size;
    size_t magic;
    size_t flags;
} SiltHeapBlock;

typedef struct SiltFreeNode {
    struct SiltFreeNode* prev;
    struct SiltFreeNode* next;
} SiltFreeNode;

#define SILT_HEAP_ALIGNMENT 16U
#define SILT_HEAP_HEADER    sizeof(SiltHeapBlock)
#define SILT_HEAP_BINS      16U
#define SILT_HEAP_FLAG_FREE     1U
#define SILT_HEAP_FLAG_HAS_PREV 2U
#define SILT_HEAP_MAGIC_USED    ((size_t)0x53494C54ULL)
#define SILT_HEAP_MAGIC_FREE    ((size_t)0x46524545ULL)

_Static_assert((sizeof(SiltHeapBlock) & (SILT_HEAP_ALIGNMENT - 1U)) == 0U,
               "SiltHeapBlock must preserve 16-byte payload alignment");
_Static_assert(sizeof(SiltFreeNode) <= SILT_HEAP_ALIGNMENT,
               "SiltFreeNode must fit in minimum block payload");

static SiltHeapBlock* g_heap_start;
static SiltHeapBlock* g_heap_end;
static SiltHeapBlock* g_heap_last;
static SiltFreeNode* g_free_bins[SILT_HEAP_BINS];
static uint16_t g_nonempty_bins;

static size_t heap_max_request(void) {
    return (size_t)INTPTR_MAX - (size_t)USER_PAGE_SIZE
           - SILT_HEAP_HEADER - SILT_HEAP_ALIGNMENT;
}

static size_t aligned_size(size_t size) {
    if (size == 0 || size > heap_max_request()) return 0;
    return (size + (SILT_HEAP_ALIGNMENT - 1U)) & ~(size_t)(SILT_HEAP_ALIGNMENT - 1U);
}

static unsigned int bin_index(size_t size) {
    if (size <= 16U) return 0U;
    if (size <= 32U) return 1U;
    if (size <= 48U) return 2U;
    if (size <= 64U) return 3U;
    if (size <= 96U) return 4U;
    if (size <= 128U) return 5U;
    if (size <= 192U) return 6U;
    if (size <= 256U) return 7U;
    if (size <= 384U) return 8U;
    if (size <= 512U) return 9U;
    if (size <= 768U) return 10U;
    if (size <= 1024U) return 11U;
    if (size <= 2048U) return 12U;
    if (size <= 4096U) return 13U;
    if (size <= 8192U) return 14U;
    return 15U;
}

static SiltFreeNode* block_node(SiltHeapBlock* block) {
    return (SiltFreeNode*)((uintptr_t)block + SILT_HEAP_HEADER);
}

static SiltHeapBlock* node_block(SiltFreeNode* node) {
    return (SiltHeapBlock*)((uintptr_t)node - SILT_HEAP_HEADER);
}

static SiltHeapBlock* next_block(SiltHeapBlock* block) {
    uintptr_t next = (uintptr_t)block + SILT_HEAP_HEADER + block->size;
    return next < (uintptr_t)g_heap_end ? (SiltHeapBlock*)next : NULL;
}

static SiltHeapBlock* prev_block(SiltHeapBlock* block) {
    if ((block->flags & SILT_HEAP_FLAG_HAS_PREV) == 0U) return NULL;
    uintptr_t prev = (uintptr_t)block - SILT_HEAP_HEADER - block->prev_size;
    if (prev < (uintptr_t)g_heap_start) abort();
    return (SiltHeapBlock*)prev;
}

static void freelist_insert(SiltHeapBlock* block) {
    unsigned int b = bin_index(block->size);
    SiltFreeNode* node = block_node(block);
    SiltFreeNode* head = g_free_bins[b];
    node->prev = NULL;
    node->next = head;
    if (head) head->prev = node;
    g_free_bins[b] = node;
    g_nonempty_bins |= (uint16_t)(1U << b);
    block->flags |= SILT_HEAP_FLAG_FREE;
    block->magic = SILT_HEAP_MAGIC_FREE;
}

static void freelist_remove(SiltHeapBlock* block) {
    unsigned int b = bin_index(block->size);
    SiltFreeNode* node = block_node(block);
    if (node->prev) node->prev->next = node->next;
    else g_free_bins[b] = node->next;
    if (node->next) node->next->prev = node->prev;
    node->prev = NULL;
    node->next = NULL;
    if (!g_free_bins[b]) g_nonempty_bins &= (uint16_t)~(1U << b);
    block->flags &= ~(size_t)SILT_HEAP_FLAG_FREE;
}

static void split_and_release_tail(SiltHeapBlock* block, size_t size) {
    if (block->size >= size
        && block->size - size >= SILT_HEAP_HEADER + SILT_HEAP_ALIGNMENT) {
        SiltHeapBlock* remainder = (SiltHeapBlock*)(
            (uintptr_t)block + SILT_HEAP_HEADER + size);
        remainder->size = block->size - size - SILT_HEAP_HEADER;
        remainder->prev_size = size;
        remainder->flags = SILT_HEAP_FLAG_HAS_PREV;
        block->size = size;
        SiltHeapBlock* after = next_block(remainder);
        if (after) {
            after->prev_size = remainder->size;
            after->flags |= SILT_HEAP_FLAG_HAS_PREV;
        } else {
            g_heap_last = remainder;
        }
        freelist_insert(remainder);
    }
}

static SiltHeapBlock* validate_user_ptr(void* pointer) {
    uintptr_t addr = (uintptr_t)pointer;
    if (!g_heap_start
        || addr < (uintptr_t)g_heap_start + SILT_HEAP_HEADER
        || addr >= (uintptr_t)g_heap_end
        || (addr & (SILT_HEAP_ALIGNMENT - 1U)) != 0U) {
        abort();
    }
    SiltHeapBlock* block = (SiltHeapBlock*)(addr - SILT_HEAP_HEADER);
    if (block->magic != SILT_HEAP_MAGIC_USED
        || (block->flags & SILT_HEAP_FLAG_FREE) != 0U
        || block->size > (uintptr_t)g_heap_end - addr) {
        abort();
    }
    return block;
}

void* malloc(size_t requested) {
    if (requested == 0) return NULL;
    size_t size = aligned_size(requested);
    if (size == 0) {
        errno = ENOMEM;
        return NULL;
    }
    if (!g_heap_start) {
        void* base = sys_sbrk(0);
        if (base == (void*)-1) {
            errno = ENOMEM;
            return NULL;
        }
        uintptr_t base_addr = (uintptr_t)base;
        size_t misalign = (size_t)(base_addr & (SILT_HEAP_ALIGNMENT - 1U));
        if (misalign != 0U) {
            size_t pad = SILT_HEAP_ALIGNMENT - misalign;
            if (sys_sbrk((intptr_t)pad) == (void*)-1) {
                errno = ENOMEM;
                return NULL;
            }
            base_addr += pad;
        }
        g_heap_start = (SiltHeapBlock*)base_addr;
        g_heap_end = g_heap_start;
        g_heap_last = NULL;
    }

    unsigned int start_bin = bin_index(size);
    uint16_t mask = (uint16_t)(g_nonempty_bins & (uint16_t)(~0U << start_bin));
    while (mask != 0U) {
        unsigned int b = (unsigned int)__builtin_ctz((unsigned int)mask);
        for (SiltFreeNode* node = g_free_bins[b]; node; node = node->next) {
            SiltHeapBlock* block = node_block(node);
            if (block->size < size) continue;
            freelist_remove(block);
            block->magic = SILT_HEAP_MAGIC_USED;
            split_and_release_tail(block, size);
            return (void*)((uintptr_t)block + SILT_HEAP_HEADER);
        }
        mask &= (uint16_t)(mask - 1U);
    }

    size_t total = SILT_HEAP_HEADER + size;
    if (total < USER_PAGE_SIZE) total = USER_PAGE_SIZE;
    total = (total + (USER_PAGE_SIZE - 1U)) & ~(size_t)(USER_PAGE_SIZE - 1U);
    if (total > (size_t)INTPTR_MAX) {
        errno = ENOMEM;
        return NULL;
    }
    void* old_brk = sys_sbrk((intptr_t)total);
    if (old_brk == (void*)-1) {
        errno = ENOMEM;
        return NULL;
    }

    SiltHeapBlock* block = (SiltHeapBlock*)old_brk;
    block->size = total - SILT_HEAP_HEADER;
    block->magic = SILT_HEAP_MAGIC_USED;
    if (g_heap_last && (uintptr_t)block == (uintptr_t)g_heap_end) {
        block->prev_size = g_heap_last->size;
        block->flags = SILT_HEAP_FLAG_HAS_PREV;
    } else {
        block->prev_size = 0;
        block->flags = 0;
    }
    g_heap_end = (SiltHeapBlock*)((uintptr_t)block + total);
    g_heap_last = block;

    // Coalesce with a trailing free block if contiguous.
    SiltHeapBlock* prev = prev_block(block);
    if (prev && (prev->flags & SILT_HEAP_FLAG_FREE) != 0U) {
        freelist_remove(prev);
        prev->size += SILT_HEAP_HEADER + block->size;
        prev->magic = SILT_HEAP_MAGIC_USED;
        block = prev;
        g_heap_last = block;
    }

    split_and_release_tail(block, size);
    return (void*)((uintptr_t)block + SILT_HEAP_HEADER);
}

void free(void* pointer) {
    if (!pointer) return;
    SiltHeapBlock* block = validate_user_ptr(pointer);

    // Coalesce forward with next free block.
    SiltHeapBlock* following = next_block(block);
    if (following && (following->flags & SILT_HEAP_FLAG_FREE) != 0U) {
        if (following->magic != SILT_HEAP_MAGIC_FREE) abort();
        freelist_remove(following);
        block->size += SILT_HEAP_HEADER + following->size;
        if (g_heap_last == following) g_heap_last = block;
    }

    // Coalesce backward with previous free block.
    SiltHeapBlock* prior = prev_block(block);
    if (prior && (prior->flags & SILT_HEAP_FLAG_FREE) != 0U) {
        if (prior->magic != SILT_HEAP_MAGIC_FREE) abort();
        freelist_remove(prior);
        prior->size += SILT_HEAP_HEADER + block->size;
        if (g_heap_last == block) g_heap_last = prior;
        block = prior;
    }

    SiltHeapBlock* after = next_block(block);
    if (after) {
        after->prev_size = block->size;
        after->flags |= SILT_HEAP_FLAG_HAS_PREV;
    }
    freelist_insert(block);
}

void* realloc(void* pointer, size_t requested) {
    if (!pointer) return malloc(requested);
    if (requested == 0) {
        free(pointer);
        return NULL;
    }
    size_t size = aligned_size(requested);
    if (size == 0) {
        errno = ENOMEM;
        return NULL;
    }
    SiltHeapBlock* block = validate_user_ptr(pointer);
    if (block->size >= size) {
        split_and_release_tail(block, size);
        return pointer;
    }

    // Try in-place expansion into an immediately following free block.
    SiltHeapBlock* following = next_block(block);
    if (following && (following->flags & SILT_HEAP_FLAG_FREE) != 0U
        && block->size + SILT_HEAP_HEADER + following->size >= size) {
        if (following->magic != SILT_HEAP_MAGIC_FREE) abort();
        freelist_remove(following);
        block->size += SILT_HEAP_HEADER + following->size;
        if (g_heap_last == following) g_heap_last = block;
        SiltHeapBlock* after = next_block(block);
        if (after) {
            after->prev_size = block->size;
            after->flags |= SILT_HEAP_FLAG_HAS_PREV;
        }
        split_and_release_tail(block, size);
        return pointer;
    }

    void* replacement = malloc(size);
    if (!replacement) return NULL;
    memcpy(replacement, pointer, block->size);
    free(pointer);
    return replacement;
}

typedef uint64_t __attribute__((__may_alias__)) SiltU64Alias;

char* strchr(const char* string, int character) {
    unsigned char wanted = (unsigned char)character;
    const unsigned char* s = (const unsigned char*)string;
    while (((uintptr_t)s & 7U) != 0U) {
        if (*s == wanted) return (char*)s;
        if (*s == '\0') return NULL;
        s++;
    }
    const uint64_t ones = 0x0101010101010101ULL;
    const uint64_t highs = 0x8080808080808080ULL;
    const uint64_t mask = (uint64_t)wanted * ones;
    const SiltU64Alias* w = (const SiltU64Alias*)(uintptr_t)s;
    for (;;) {
        uint64_t v = *w;
        uint64_t has_zero = (v - ones) & ~v & highs;
        uint64_t x = v ^ mask;
        uint64_t has_match = (x - ones) & ~x & highs;
        if ((has_zero | has_match) != 0ULL) break;
        w++;
    }
    s = (const unsigned char*)w;
    for (;;) {
        if (*s == wanted) return (char*)s;
        if (*s == '\0') return NULL;
        s++;
    }
}

char* strcpy(char* destination, const char* source) {
    char* result = destination;
    while ((*destination++ = *source++) != '\0') {}
    return result;
}

char* strncpy(char* destination, const char* source, size_t count) {
    size_t i = 0;
    for (; i < count && source[i] != '\0'; i++) {
        destination[i] = source[i];
    }
    for (; i < count; i++) {
        destination[i] = '\0';
    }
    return destination;
}

char* strdup(const char* string) {
    size_t size = strlen(string) + 1U;
    char* copy = malloc(size);
    if (copy) memcpy(copy, string, size);
    return copy;
}

char* strndup(const char* string, size_t max_len) {
    size_t len = 0;
    while (len < max_len && string[len] != '\0') len++;
    char* copy = malloc(len + 1U);
    if (copy) {
        if (len > 0) memcpy(copy, string, len);
        copy[len] = '\0';
    }
    return copy;
}

void* calloc(size_t count, size_t size) {
    if (count == 0 || size == 0) return malloc(1U);
    if (count > SIZE_MAX / size) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = count * size;
    void* ptr = malloc(total);
    if (ptr) memset(ptr, 0, total);
    return ptr;
}

void* reallocarray(void* pointer, size_t count, size_t size) {
    if (count && size > SIZE_MAX / count) {
        errno = ENOMEM;
        return NULL;
    }
    return realloc(pointer, count * size);
}

size_t strspn(const char* string, const char* accepted) {
    size_t length = 0;
    while (string[length] && strchr(accepted, string[length])) length++;
    return length;
}

size_t strcspn(const char* string, const char* rejected) {
    size_t length = 0;
    while (string[length] && !strchr(rejected, string[length])) length++;
    return length;
}

char* strpbrk(const char* string, const char* accepted) {
    while (*string) {
        if (strchr(accepted, *string)) return (char*)string;
        string++;
    }
    return NULL;
}

void* memchr(const void* memory, int character, size_t size) {
    const unsigned char* s = (const unsigned char*)memory;
    unsigned char wanted = (unsigned char)character;
    while (size > 0 && ((uintptr_t)s & 7U) != 0U) {
        if (*s == wanted) return (void*)s;
        s++;
        size--;
    }
    if (size >= 8U) {
        const uint64_t ones = 0x0101010101010101ULL;
        const uint64_t highs = 0x8080808080808080ULL;
        const uint64_t mask = (uint64_t)wanted * ones;
        const SiltU64Alias* w = (const SiltU64Alias*)(uintptr_t)s;
        while (size >= 8U) {
            uint64_t x = *w ^ mask;
            if (((x - ones) & ~x & highs) != 0ULL) break;
            w++;
            size -= 8U;
        }
        s = (const unsigned char*)w;
    }
    while (size > 0) {
        if (*s == wanted) return (void*)s;
        s++;
        size--;
    }
    return NULL;
}

void* memrchr(const void* memory, int character, size_t size) {
    const unsigned char* bytes = memory;
    while (size > 0) {
        size--;
        if (bytes[size] == (unsigned char)character) return (void*)(bytes + size);
    }
    return NULL;
}

// Crochemore-Perrin Two-Way O(N + M) string/byte search.
static void twoway_max_suffix(const unsigned char* n, size_t l, int rev,
                              size_t* ms_out, size_t* p_out) {
    size_t ms = (size_t)-1;
    size_t j = 0;
    size_t k = 1;
    size_t p = 1;
    while (j + k < l) {
        unsigned char a = n[j + k];
        unsigned char b = n[ms + k];
        if (rev ? (a > b) : (a < b)) {
            j += k;
            k = 1;
            p = j - ms;
        } else if (a == b) {
            if (k != p) k++;
            else {
                j += p;
                k = 1;
            }
        } else {
            ms = j++;
            k = p = 1;
        }
    }
    *ms_out = ms;
    *p_out = p;
}

static const unsigned char* twoway_memmem(const unsigned char* h, size_t hl,
                                          const unsigned char* n, size_t nl) {
    size_t ms1, p1, ms2, p2;
    twoway_max_suffix(n, nl, 0, &ms1, &p1);
    twoway_max_suffix(n, nl, 1, &ms2, &p2);
    size_t ms = ms1;
    size_t p = p1;
    if (ms2 + 1U > ms1 + 1U) {
        ms = ms2;
        p = p2;
    }

    size_t shift[256];
    for (size_t i = 0; i < 256U; i++) shift[i] = nl;
    for (size_t i = 0; i < nl; i++) shift[n[i]] = nl - 1U - i;

    size_t mem0 = 0;
    int periodic = (memcmp(n, n + p, ms + 1U) == 0);
    if (periodic) {
        mem0 = nl - p;
    } else {
        size_t left = ms + 1U;
        size_t right = nl - left;
        p = (left > right ? left : right) + 1U;
    }

    size_t mem = 0;
    size_t pos = 0;
    while (pos <= hl - nl) {
        size_t s = shift[h[pos + nl - 1U]];
        if (s != 0U) {
            pos += s;
            mem = 0;
            continue;
        }
        size_t k = (ms + 1U > mem) ? (ms + 1U) : mem;
        while (k < nl && n[k] == h[pos + k]) k++;
        if (k < nl) {
            pos += k - ms;
            mem = 0;
            continue;
        }
        k = ms + 1U;
        while (k > mem && n[k - 1U] == h[pos + k - 1U]) k--;
        if (k <= mem) return h + pos;
        pos += p;
        mem = mem0;
    }
    return NULL;
}

void* memmem(const void* haystack, size_t haystack_len,
             const void* needle, size_t needle_len) {
    if (needle_len == 0) return (void*)haystack;
    if (haystack_len < needle_len) return NULL;
    const unsigned char* h = (const unsigned char*)haystack;
    const unsigned char* n = (const unsigned char*)needle;
    if (needle_len == 1U) return memchr(h, n[0], haystack_len);
    const unsigned char* first = memchr(h, n[0], haystack_len - needle_len + 1U);
    if (!first) return NULL;
    size_t rem = haystack_len - (size_t)(first - h);
    if (rem < needle_len) return NULL;
    return (void*)twoway_memmem(first, rem, n, needle_len);
}

char* strstr(const char* haystack, const char* needle) {
    if (!*needle) return (char*)haystack;
    if (!needle[1]) return strchr(haystack, (unsigned char)needle[0]);
    size_t nlen = strlen(needle);
    size_t hlen = strlen(haystack);
    return (char*)memmem(haystack, hlen, needle, nlen);
}

char* strcat(char* destination, const char* source) {
    char* end = destination + strlen(destination);
    strcpy(end, source);
    return destination;
}

char* strrchr(const char* string, int character) {
    const char* match = NULL;
    do {
        if (*string == (char)character) match = string;
    } while (*string++ != '\0');
    return (char*)match;
}

char* stpncpy(char* destination, const char* source, size_t size) {
    while (size > 0 && *source) {
        *destination++ = *source++;
        size--;
    }
    char* end = destination;
    while (size-- > 0) *destination++ = '\0';
    return end;
}

int strcasecmp(const char* left, const char* right) {
    while (*left && *right) {
        unsigned char a = (unsigned char)*left++;
        unsigned char b = (unsigned char)*right++;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return (int)a - (int)b;
    }
    return (unsigned char)*left - (unsigned char)*right;
}

int strncasecmp(const char* left, const char* right, size_t count) {
    while (count > 0 && *left && *right) {
        unsigned char a = (unsigned char)*left++;
        unsigned char b = (unsigned char)*right++;
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return (int)a - (int)b;
        count--;
    }
    if (count == 0) return 0;
    return (unsigned char)*left - (unsigned char)*right;
}

int strcoll(const char* left, const char* right) {
    return strcmp(left, right);
}

size_t strxfrm(char* destination, const char* source, size_t capacity) {
    size_t len = strlen(source);
    if (capacity > 0) {
        size_t copy = len < capacity ? len : capacity - 1U;
        if (copy) memcpy(destination, source, copy);
        destination[copy] = '\0';
    }
    return len;
}

char* strtok(char* string, const char* separators) {
    static char* next;
    if (string) next = string;
    if (!next) return NULL;
    next += strspn(next, separators);
    if (*next == '\0') {
        next = NULL;
        return NULL;
    }
    char* token = next;
    next += strcspn(next, separators);
    if (*next) *next++ = '\0';
    else next = NULL;
    return token;
}

char* stpcpy(char* destination, const char* source) {
    while ((*destination = *source++)) destination++;
    return destination;
}

int atoi(const char* string) {
    return (int)strtoll(string, NULL, 10);
}

double strtod(const char* string, char** end) {
    return silt_strtod_impl(string, end);
}

// Introsort (median-of-3 quicksort + heapsort fallback + insertion sort).
typedef int (*SiltCmpR)(const void*, const void*, void*);

static void swap_elems(unsigned char* a, unsigned char* b, size_t width) {
    if (a == b) return;
    while (width >= sizeof(uint64_t)) {
        uint64_t ta, tb;
        memcpy(&ta, a, sizeof(ta));
        memcpy(&tb, b, sizeof(tb));
        memcpy(a, &tb, sizeof(tb));
        memcpy(b, &ta, sizeof(ta));
        a += sizeof(uint64_t);
        b += sizeof(uint64_t);
        width -= sizeof(uint64_t);
    }
    while (width > 0U) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
        width--;
    }
}

static void insertion_sort_r(unsigned char* base, size_t count, size_t width,
                             SiltCmpR cmp, void* arg) {
    for (size_t i = 1; i < count; i++) {
        size_t j = i;
        while (j > 0
               && cmp(base + (j - 1U) * width, base + j * width, arg) > 0) {
            swap_elems(base + (j - 1U) * width, base + j * width, width);
            j--;
        }
    }
}

static void sift_down_r(unsigned char* base, size_t start, size_t end,
                        size_t width, SiltCmpR cmp, void* arg) {
    size_t root = start;
    while (root * 2U + 1U < end) {
        size_t child = root * 2U + 1U;
        if (child + 1U < end
            && cmp(base + child * width, base + (child + 1U) * width, arg) < 0) {
            child++;
        }
        if (cmp(base + root * width, base + child * width, arg) < 0) {
            swap_elems(base + root * width, base + child * width, width);
            root = child;
        } else {
            return;
        }
    }
}

static void heap_sort_r(unsigned char* base, size_t count, size_t width,
                        SiltCmpR cmp, void* arg) {
    for (size_t start = count / 2U; start > 0U; start--) {
        sift_down_r(base, start - 1U, count, width, cmp, arg);
    }
    for (size_t end = count; end > 1U; end--) {
        swap_elems(base, base + (end - 1U) * width, width);
        sift_down_r(base, 0, end - 1U, width, cmp, arg);
    }
}

static void introsort_r(unsigned char* base, size_t count, size_t width,
                        SiltCmpR cmp, void* arg, unsigned int depth_limit) {
    while (count > 16U) {
        if (depth_limit == 0U) {
            heap_sort_r(base, count, width, cmp, arg);
            return;
        }
        depth_limit--;

        // Median-of-three pivot selection placed at base[0].
        size_t mid = count / 2U;
        size_t last = count - 1U;
        if (cmp(base + mid * width, base, arg) < 0) {
            swap_elems(base + mid * width, base, width);
        }
        if (cmp(base + last * width, base + mid * width, arg) < 0) {
            swap_elems(base + last * width, base + mid * width, width);
            if (cmp(base + mid * width, base, arg) < 0) {
                swap_elems(base + mid * width, base, width);
            }
        }
        swap_elems(base, base + mid * width, width);

        // Hoare partition around pivot at base[0].
        size_t i = 0;
        size_t j = count;
        for (;;) {
            do { i++; } while (i < count && cmp(base + i * width, base, arg) < 0);
            do { j--; } while (j > 0 && cmp(base + j * width, base, arg) > 0);
            if (i >= j) break;
            swap_elems(base + i * width, base + j * width, width);
        }
        swap_elems(base, base + j * width, width);

        size_t left_count = j;
        size_t right_count = count - j - 1U;
        if (left_count < right_count) {
            if (left_count > 1U) {
                introsort_r(base, left_count, width, cmp, arg, depth_limit);
            }
            base += (j + 1U) * width;
            count = right_count;
        } else {
            if (right_count > 1U) {
                introsort_r(base + (j + 1U) * width, right_count, width,
                            cmp, arg, depth_limit);
            }
            count = left_count;
        }
    }
    if (count > 1U) insertion_sort_r(base, count, width, cmp, arg);
}

static unsigned int introsort_depth_limit(size_t count) {
    unsigned int bits = 0;
    while (count > 1U) {
        count >>= 1;
        bits++;
    }
    return bits * 2U;
}

typedef int (*SiltCmpPlain)(const void*, const void*);
typedef struct {
    SiltCmpPlain fn;
} SiltCmpPlainCtx;

static int cmp_plain_adapter(const void* a, const void* b, void* arg) {
    const SiltCmpPlainCtx* ctx = (const SiltCmpPlainCtx*)arg;
    return ctx->fn(a, b);
}

void qsort(void* base, size_t count, size_t width,
           int (*compare)(const void*, const void*)) {
    if (!base || !compare || width == 0 || count < 2U) return;
    SiltCmpPlainCtx ctx = { .fn = compare };
    introsort_r((unsigned char*)base, count, width, cmp_plain_adapter, &ctx,
                introsort_depth_limit(count));
}

void qsort_r(void* base, size_t count, size_t width,
             int (*compare)(const void*, const void*, void*), void* arg) {
    if (!base || !compare || width == 0 || count < 2U) return;
    introsort_r((unsigned char*)base, count, width, compare, arg,
                introsort_depth_limit(count));
}

void abort(void) {
    sys_exit(134);
}
