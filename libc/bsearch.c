#include <stdlib.h>

void* bsearch(const void* key, const void* base, size_t count, size_t width,
              int (*compare)(const void*, const void*)) {
    const unsigned char* bytes = base;
    if (!bytes || width == 0 || count == 0) return NULL;
    size_t low = 0;
    size_t high = count;
    while (low < high) {
        size_t mid = low + (high - low) / 2U;
        const void* element = bytes + mid * width;
        int cmp = compare(key, element);
        if (cmp < 0) high = mid;
        else if (cmp > 0) low = mid + 1U;
        else return (void*)element;
    }
    return NULL;
}
