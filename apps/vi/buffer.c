#include "vi_internal.h"

#define VI_MAX_ALLOC_BYTES (16U * 1024U * 1024U)
#define VI_MAX_LINES       524288

void* vi_editor_alloc(size_t size) {
    if (size == 0 || size > VI_MAX_ALLOC_BYTES) vi_fatal("buffer limit reached");
    void* memory = malloc(size);
    if (!memory) vi_fatal("out of memory");
    return memory;
}

static void line_init(Line* l, int initial_cap) {
    if (initial_cap < 16) initial_cap = 16;
    l->data = (char*)vi_editor_alloc((size_t)initial_cap);
    l->data[0] = '\0';
    l->len = 0;
    l->cap = initial_cap;
}

void vi_line_ensure_cap(Line* l, int needed) {
    if (needed < l->cap) return;
    int new_cap = l->cap > 0 ? l->cap : 16;
    while (new_cap <= needed) {
        if ((size_t)new_cap > VI_MAX_ALLOC_BYTES / 2U) {
            vi_fatal("line length limit reached");
        }
        new_cap *= 2;
    }
    char* new_data = (char*)realloc(l->data, (size_t)new_cap);
    if (!new_data) vi_fatal("out of memory");
    if (!l->data) new_data[0] = '\0';
    l->data = new_data;
    l->cap = new_cap;
}

void vi_line_append_bytes(Line* l, const char* data, int len) {
    if (len <= 0) return;
    if ((size_t)len > VI_MAX_ALLOC_BYTES - 1U - (size_t)l->len) {
        vi_fatal("line length limit reached");
    }
    vi_line_ensure_cap(l, l->len + len + 1);
    memcpy(l->data + l->len, data, (size_t)len);
    l->len += len;
    l->data[l->len] = '\0';
}

void vi_line_insert_char(Line* l, int pos, char c) {
    if (pos < 0 || pos > l->len) return;
    vi_line_ensure_cap(l, l->len + 2);
    memmove(l->data + pos + 1, l->data + pos, (size_t)(l->len - pos + 1));
    l->data[pos] = c;
    l->len++;
}

void vi_line_delete_char(Line* l, int pos) {
    if (pos < 0 || pos >= l->len) return;
    memmove(l->data + pos, l->data + pos + 1, (size_t)(l->len - pos));
    l->len--;
}

static void buffer_ensure_cap(int needed) {
    if (needed < g_buf.cap) return;
    int new_cap = g_buf.cap > 0 ? g_buf.cap : 16;
    while (new_cap <= needed) {
        if (new_cap > VI_MAX_LINES / 2) vi_fatal("line count limit reached");
        new_cap *= 2;
    }
    Line* new_lines = (Line*)realloc(g_buf.lines, sizeof(Line) * (size_t)new_cap);
    if (!new_lines) vi_fatal("out of memory");
    g_buf.lines = new_lines;
    g_buf.cap = new_cap;
}

void vi_buffer_insert_line(int at) {
    if (at < 0 || at > g_buf.count) return;
    buffer_ensure_cap(g_buf.count + 1);
    if (at < g_buf.count) {
        memmove(&g_buf.lines[at + 1], &g_buf.lines[at],
                sizeof(Line) * (size_t)(g_buf.count - at));
    }
    line_init(&g_buf.lines[at], 16);
    g_buf.count++;
}

void vi_buffer_delete_line(int at) {
    if (at < 0 || at >= g_buf.count) return;
    free(g_buf.lines[at].data);
    if (at < g_buf.count - 1) {
        memmove(&g_buf.lines[at], &g_buf.lines[at + 1],
                sizeof(Line) * (size_t)(g_buf.count - 1 - at));
    }
    g_buf.count--;
    if (g_buf.count == 0) {
        vi_buffer_insert_line(0);
    }
}

void vi_buffer_free_all(void) {
    if (!g_buf.lines) return;
    for (int i = 0; i < g_buf.count; i++) {
        free(g_buf.lines[i].data);
    }
    free(g_buf.lines);
    g_buf.lines = NULL;
    g_buf.count = 0;
    g_buf.cap = 0;
}
