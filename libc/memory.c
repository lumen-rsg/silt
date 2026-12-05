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
    int free;
} SiltHeapBlock;

#define SILT_HEAP_ALIGNMENT 16U
#define SILT_HEAP_HEADER sizeof(SiltHeapBlock)

static SiltHeapBlock* g_heap_start;
static SiltHeapBlock* g_heap_end;

static size_t aligned_size(size_t size) {
    if (size > SIZE_MAX - (SILT_HEAP_ALIGNMENT - 1U)) return 0;
    return (size + SILT_HEAP_ALIGNMENT - 1U) & ~(SILT_HEAP_ALIGNMENT - 1U);
}

static SiltHeapBlock* next_block(SiltHeapBlock* block) {
    uintptr_t next = (uintptr_t)block + SILT_HEAP_HEADER + block->size;
    return next < (uintptr_t)g_heap_end ? (SiltHeapBlock*)next : NULL;
}

void* malloc(size_t requested) {
    size_t size = aligned_size(requested);
    if (size == 0) return NULL;
    if (!g_heap_start) {
        g_heap_start = (SiltHeapBlock*)sys_sbrk(0);
        g_heap_end = g_heap_start;
    }

    for (SiltHeapBlock* block = g_heap_start;
         block && block < g_heap_end; block = next_block(block)) {
        if (!block->free || block->size < size) continue;
        if (block->size >= size + SILT_HEAP_HEADER + SILT_HEAP_ALIGNMENT) {
            SiltHeapBlock* remainder = (SiltHeapBlock*)(
                (uintptr_t)block + SILT_HEAP_HEADER + size);
            remainder->size = block->size - size - SILT_HEAP_HEADER;
            remainder->free = 1;
            block->size = size;
        }
        block->free = 0;
        return (void*)((uintptr_t)block + SILT_HEAP_HEADER);
    }

    size_t total = SILT_HEAP_HEADER + size;
    if (total < USER_PAGE_SIZE) total = USER_PAGE_SIZE;
    if (total > SIZE_MAX - (USER_PAGE_SIZE - 1U)) return NULL;
    total = (total + USER_PAGE_SIZE - 1U) & ~(size_t)(USER_PAGE_SIZE - 1U);
    if (sys_sbrk((intptr_t)total) == (void*)-1) return NULL;

    SiltHeapBlock* block = g_heap_end;
    block->size = total - SILT_HEAP_HEADER;
    block->free = 0;
    g_heap_end = (SiltHeapBlock*)((uintptr_t)block + total);
    if (block->size >= size + SILT_HEAP_HEADER + SILT_HEAP_ALIGNMENT) {
        SiltHeapBlock* remainder = (SiltHeapBlock*)(
            (uintptr_t)block + SILT_HEAP_HEADER + size);
        remainder->size = block->size - size - SILT_HEAP_HEADER;
        remainder->free = 1;
        block->size = size;
    }
    return (void*)((uintptr_t)block + SILT_HEAP_HEADER);
}

void free(void* pointer) {
    if (!pointer) return;
    SiltHeapBlock* block = (SiltHeapBlock*)(
        (uintptr_t)pointer - SILT_HEAP_HEADER);
    block->free = 1;
    SiltHeapBlock* following = next_block(block);
    while (following && following->free) {
        block->size += SILT_HEAP_HEADER + following->size;
        following = next_block(block);
    }
}

void* realloc(void* pointer, size_t requested) {
    if (!pointer) return malloc(requested);
    if (requested == 0) {
        free(pointer);
        return NULL;
    }
    size_t size = aligned_size(requested);
    if (size == 0) return NULL;
    SiltHeapBlock* block = (SiltHeapBlock*)(
        (uintptr_t)pointer - SILT_HEAP_HEADER);
    if (block->size >= size) return pointer;
    void* replacement = malloc(size);
    if (!replacement) return NULL;
    memcpy(replacement, pointer, block->size);
    free(pointer);
    return replacement;
}

char* strchr(const char* string, int character) {
    char wanted = (char)character;
    do {
        if (*string == wanted) return (char*)string;
    } while (*string++ != '\0');
    return NULL;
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

char* strstr(const char* haystack, const char* needle) {
    size_t length = strlen(needle);
    if (length == 0) return (char*)haystack;
    for (; *haystack; haystack++) {
        if (strncmp(haystack, needle, length) == 0) return (char*)haystack;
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

void* memmem(const void* haystack, size_t haystack_len,
             const void* needle, size_t needle_len) {
    if (needle_len == 0) return (void*)haystack;
    if (haystack_len < needle_len) return NULL;
    const unsigned char* h = haystack;
    const unsigned char* n = needle;
    size_t limit = haystack_len - needle_len;
    for (size_t i = 0; i <= limit; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, needle_len) == 0) {
            return (void*)(h + i);
        }
    }
    return NULL;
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

void* memchr(const void* memory, int character, size_t size) {
    const unsigned char* bytes = memory;
    for (size_t index = 0; index < size; index++) {
        if (bytes[index] == (unsigned char)character) return (void*)(bytes + index);
    }
    return NULL;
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

void qsort(void* base, size_t count, size_t width,
           int (*compare)(const void*, const void*)) {
    unsigned char* bytes = base;
    if (!bytes || width == 0 || count < 2) return;
    for (size_t outer = 1; outer < count; outer++) {
        size_t inner = outer;
        while (inner > 0
               && compare(bytes + (inner - 1U) * width,
                          bytes + inner * width) > 0) {
            for (size_t offset = 0; offset < width; offset++) {
                unsigned char temporary = bytes[(inner - 1U) * width + offset];
                bytes[(inner - 1U) * width + offset] = bytes[inner * width + offset];
                bytes[inner * width + offset] = temporary;
            }
            inner--;
        }
    }
}

void qsort_r(void* base, size_t count, size_t width,
             int (*compare)(const void*, const void*, void*), void* arg) {
    unsigned char* bytes = base;
    if (!bytes || width == 0 || count < 2) return;
    for (size_t outer = 1; outer < count; outer++) {
        size_t inner = outer;
        while (inner > 0
               && compare(bytes + (inner - 1U) * width,
                          bytes + inner * width, arg) > 0) {
            for (size_t offset = 0; offset < width; offset++) {
                unsigned char temporary = bytes[(inner - 1U) * width + offset];
                bytes[(inner - 1U) * width + offset] = bytes[inner * width + offset];
                bytes[inner * width + offset] = temporary;
            }
            inner--;
        }
    }
}

void abort(void) {
    sys_exit(134);
}
