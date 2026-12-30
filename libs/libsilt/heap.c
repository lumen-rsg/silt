//
// libsilt — Heap allocator (malloc/free/realloc) on top of sys_sbrk
//

#include "libsilt.h"
#include "../libneva.h"

#include <limits.h>

typedef struct BlockHeader {
    size_t size;
    size_t prev_size;
    size_t magic;
    size_t flags;
} BlockHeader;

typedef struct FreeNode {
    struct FreeNode* prev;
    struct FreeNode* next;
} FreeNode;

#define HEADER_SIZE    sizeof(BlockHeader)
#define ALIGNMENT      16U
#define MIN_BLOCK      (HEADER_SIZE + ALIGNMENT)
#define HEAP_BINS      16U
#define FLAG_FREE      1U
#define FLAG_HAS_PREV  2U
#define MAGIC_USED     ((size_t)0x53494C54ULL)
#define MAGIC_FREE     ((size_t)0x46524545ULL)
#define MAX_REQUEST    ((size_t)INTPTR_MAX - 4096U - HEADER_SIZE - ALIGNMENT)

static BlockHeader* heap_start = NULL;
static BlockHeader* heap_end   = NULL;
static BlockHeader* heap_last  = NULL;
static FreeNode* free_bins[HEAP_BINS];
static uint16_t nonempty_bins;

static size_t align_checked(size_t size) {
    if (size == 0 || size > MAX_REQUEST) return 0;
    return (size + (ALIGNMENT - 1U)) & ~(size_t)(ALIGNMENT - 1U);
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

static FreeNode* blk_node(BlockHeader* blk) {
    return (FreeNode*)((uintptr_t)blk + HEADER_SIZE);
}

static BlockHeader* node_blk(FreeNode* node) {
    return (BlockHeader*)((uintptr_t)node - HEADER_SIZE);
}

static BlockHeader* next_block(BlockHeader* blk) {
    uintptr_t addr = (uintptr_t)blk + HEADER_SIZE + blk->size;
    if (addr >= (uintptr_t)heap_end) return NULL;
    return (BlockHeader*)addr;
}

static BlockHeader* prev_block(BlockHeader* blk) {
    if ((blk->flags & FLAG_HAS_PREV) == 0U) return NULL;
    uintptr_t addr = (uintptr_t)blk - HEADER_SIZE - blk->prev_size;
    if (addr < (uintptr_t)heap_start) sys_exit(134);
    return (BlockHeader*)addr;
}

static void freelist_insert(BlockHeader* blk) {
    unsigned int b = bin_index(blk->size);
    FreeNode* node = blk_node(blk);
    FreeNode* head = free_bins[b];
    node->prev = NULL;
    node->next = head;
    if (head) head->prev = node;
    free_bins[b] = node;
    nonempty_bins |= (uint16_t)(1U << b);
    blk->flags |= FLAG_FREE;
    blk->magic = MAGIC_FREE;
}

static void freelist_remove(BlockHeader* blk) {
    unsigned int b = bin_index(blk->size);
    FreeNode* node = blk_node(blk);
    if (node->prev) node->prev->next = node->next;
    else free_bins[b] = node->next;
    if (node->next) node->next->prev = node->prev;
    node->prev = NULL;
    node->next = NULL;
    if (!free_bins[b]) nonempty_bins &= (uint16_t)~(1U << b);
    blk->flags &= ~(size_t)FLAG_FREE;
}

static void split_tail(BlockHeader* blk, size_t size) {
    if (blk->size >= size && blk->size - size >= MIN_BLOCK) {
        BlockHeader* rem = (BlockHeader*)((uintptr_t)blk + HEADER_SIZE + size);
        rem->size = blk->size - size - HEADER_SIZE;
        rem->prev_size = size;
        rem->flags = FLAG_HAS_PREV;
        blk->size = size;
        BlockHeader* after = next_block(rem);
        if (after) {
            after->prev_size = rem->size;
            after->flags |= FLAG_HAS_PREV;
        } else {
            heap_last = rem;
        }
        freelist_insert(rem);
    }
}

static int heap_init(void) {
    if (heap_start) return 0;
    void* brk = sys_sbrk(0);
    if (brk == (void*)-1) return -1;
    uintptr_t addr = (uintptr_t)brk;
    size_t misalign = (size_t)(addr & (ALIGNMENT - 1U));
    if (misalign != 0U) {
        size_t pad = ALIGNMENT - misalign;
        if (sys_sbrk((intptr_t)pad) == (void*)-1) return -1;
        addr += pad;
    }
    heap_start = (BlockHeader*)addr;
    heap_end = heap_start;
    heap_last = NULL;
    return 0;
}

static BlockHeader* validate_ptr(void* ptr) {
    uintptr_t addr = (uintptr_t)ptr;
    if (!heap_start
        || addr < (uintptr_t)heap_start + HEADER_SIZE
        || addr >= (uintptr_t)heap_end
        || (addr & (ALIGNMENT - 1U)) != 0U) {
        sys_exit(134);
    }
    BlockHeader* blk = (BlockHeader*)(addr - HEADER_SIZE);
    if (blk->magic != MAGIC_USED
        || (blk->flags & FLAG_FREE) != 0U
        || blk->size > (uintptr_t)heap_end - addr) {
        sys_exit(134);
    }
    return blk;
}

void* malloc(size_t size) {
    size = align_checked(size);
    if (size == 0) return NULL;
    if (heap_init() < 0) return NULL;

    unsigned int start_bin = bin_index(size);
    uint16_t mask = (uint16_t)(nonempty_bins & (uint16_t)(~0U << start_bin));
    while (mask != 0U) {
        unsigned int b = (unsigned int)__builtin_ctz((unsigned int)mask);
        for (FreeNode* node = free_bins[b]; node; node = node->next) {
            BlockHeader* blk = node_blk(node);
            if (blk->size < size) continue;
            freelist_remove(blk);
            blk->magic = MAGIC_USED;
            split_tail(blk, size);
            return (void*)((uintptr_t)blk + HEADER_SIZE);
        }
        mask &= (uint16_t)(mask - 1U);
    }

    size_t total = HEADER_SIZE + size;
    if (total < 4096U) total = 4096U;
    total = (total + 4095U) & ~(size_t)4095U;
    if (total > (size_t)INTPTR_MAX) return NULL;

    void* new_brk = sys_sbrk((intptr_t)total);
    if (new_brk == (void*)-1) return NULL;

    BlockHeader* blk = (BlockHeader*)new_brk;
    blk->size = total - HEADER_SIZE;
    blk->magic = MAGIC_USED;
    if (heap_last && (uintptr_t)blk == (uintptr_t)heap_end) {
        blk->prev_size = heap_last->size;
        blk->flags = FLAG_HAS_PREV;
    } else {
        blk->prev_size = 0;
        blk->flags = 0;
    }
    heap_end = (BlockHeader*)((uintptr_t)blk + total);
    heap_last = blk;

    BlockHeader* prior = prev_block(blk);
    if (prior && (prior->flags & FLAG_FREE) != 0U) {
        freelist_remove(prior);
        prior->size += HEADER_SIZE + blk->size;
        prior->magic = MAGIC_USED;
        blk = prior;
        heap_last = blk;
    }

    split_tail(blk, size);
    return (void*)((uintptr_t)blk + HEADER_SIZE);
}

void free(void* ptr) {
    if (!ptr) return;
    BlockHeader* blk = validate_ptr(ptr);

    BlockHeader* nxt = next_block(blk);
    if (nxt && (nxt->flags & FLAG_FREE) != 0U) {
        if (nxt->magic != MAGIC_FREE) sys_exit(134);
        freelist_remove(nxt);
        blk->size += HEADER_SIZE + nxt->size;
        if (heap_last == nxt) heap_last = blk;
    }

    BlockHeader* prior = prev_block(blk);
    if (prior && (prior->flags & FLAG_FREE) != 0U) {
        if (prior->magic != MAGIC_FREE) sys_exit(134);
        freelist_remove(prior);
        prior->size += HEADER_SIZE + blk->size;
        if (heap_last == blk) heap_last = prior;
        blk = prior;
    }

    BlockHeader* after = next_block(blk);
    if (after) {
        after->prev_size = blk->size;
        after->flags |= FLAG_HAS_PREV;
    }
    freelist_insert(blk);
}

void* realloc(void* ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (size == 0) { free(ptr); return NULL; }
    size = align_checked(size);
    if (size == 0) return NULL;

    BlockHeader* blk = validate_ptr(ptr);
    if (blk->size >= size) {
        split_tail(blk, size);
        return ptr;
    }

    BlockHeader* nxt = next_block(blk);
    if (nxt && (nxt->flags & FLAG_FREE) != 0U
        && blk->size + HEADER_SIZE + nxt->size >= size) {
        if (nxt->magic != MAGIC_FREE) sys_exit(134);
        freelist_remove(nxt);
        blk->size += HEADER_SIZE + nxt->size;
        if (heap_last == nxt) heap_last = blk;
        BlockHeader* after = next_block(blk);
        if (after) {
            after->prev_size = blk->size;
            after->flags |= FLAG_HAS_PREV;
        }
        split_tail(blk, size);
        return ptr;
    }

    void* new_ptr = malloc(size);
    if (!new_ptr) return NULL;
    memcpy(new_ptr, ptr, blk->size);
    free(ptr);
    return new_ptr;
}

void* calloc(size_t nmemb, size_t size) {
    if (nmemb == 0 || size == 0) return malloc(1U);
    if (nmemb > SIZE_MAX / size) return NULL;
    size_t total = nmemb * size;
    void* ptr = malloc(total);
    if (ptr) memset(ptr, 0, total);
    return ptr;
}
