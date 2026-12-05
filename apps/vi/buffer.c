#include "vi_internal.h"

void* vi_editor_alloc(int size) {
    if (size <= 0 || size > 131072) vi_fatal("buffer limit reached");
    void* memory = malloc((size_t)size);
    if (!memory) vi_fatal("out of memory");
    return memory;
}

static Line* line_new(int initial_cap) {
    if (initial_cap < 16) initial_cap = 16;
    Line* l = (Line*)vi_editor_alloc(sizeof(Line));
    if (!l) return 0;
    l->data = (char*)vi_editor_alloc(initial_cap);
    if (!l->data) return 0;
    l->data[0] = '\0';
    l->len = 0;
    l->cap = initial_cap;
    return l;
}

void vi_line_ensure_cap(Line* l, int needed) {
    if (needed < l->cap) return;
    int new_cap = l->cap;
    while (new_cap <= needed) new_cap *= 2;
    char* new_data = (char*)vi_editor_alloc(new_cap);
    if (!new_data) return;
    for (int i = 0; i <= l->len; i++) new_data[i] = l->data[i];
    l->data = new_data;
    l->cap = new_cap;
}

void vi_line_insert_char(Line* l, int pos, char c) {
    if (pos < 0 || pos > l->len) return;
    vi_line_ensure_cap(l, l->len + 2);
    for (int i = l->len; i >= pos; i--) {
        l->data[i + 1] = l->data[i];
    }
    l->data[pos] = c;
    l->len++;
}

void vi_line_delete_char(Line* l, int pos) {
    if (pos < 0 || pos >= l->len) return;
    for (int i = pos; i < l->len; i++) {
        l->data[i] = l->data[i + 1];
    }
    l->len--;
}

static void buffer_ensure_cap(int needed) {
    if (needed < g_buf.cap) return;
    int new_cap = g_buf.cap;
    while (new_cap <= needed) new_cap *= 2;
    Line* new_lines = (Line*)vi_editor_alloc(sizeof(Line) * new_cap);
    if (!new_lines) return;
    for (int i = 0; i < g_buf.count; i++) new_lines[i] = g_buf.lines[i];
    g_buf.lines = new_lines;
    g_buf.cap = new_cap;
}

void vi_buffer_insert_line(int at) {
    if (at < 0 || at > g_buf.count) return;
    buffer_ensure_cap(g_buf.count + 1);
    for (int i = g_buf.count; i > at; i--) {
        g_buf.lines[i] = g_buf.lines[i - 1];
    }
    Line* l = line_new(16);
    if (!l) return;
    g_buf.lines[at] = *l;
    g_buf.count++;
}

void vi_buffer_delete_line(int at) {
    if (at < 0 || at >= g_buf.count) return;
    for (int i = at; i < g_buf.count - 1; i++) {
        g_buf.lines[i] = g_buf.lines[i + 1];
    }
    g_buf.count--;
    if (g_buf.count == 0) {
        vi_buffer_insert_line(0);
    }
}
