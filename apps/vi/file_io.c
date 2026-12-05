#include "vi_internal.h"

void vi_editor_load_file(void) {
    g_buf.lines = vi_editor_alloc(sizeof(Line) * 16);
    g_buf.cap = 16;
    g_buf.count = 0;
    vi_buffer_insert_line(0);
    if (!g_filename[0]) return;
    int fd = open(g_filename, O_RDONLY);
    if (fd < 0) { if (errno == ENOENT) return; vi_fatal("cannot open file"); }
    struct stat info;
    if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode) || info.st_size > 8192) {
        close(fd);
        vi_fatal("requires a text file of at most 8192 bytes");
    }
    int total = 0;
    while (total < info.st_size) {
        int count = read(fd, g_read_buf + total, (size_t)(info.st_size - total));
        if (count <= 0) { close(fd); vi_fatal("file read failed"); }
        total += count;
    }
    close(fd);
    // A final LF terminates the last line; it must not grow on each :w.
    for (int i = 0; i < total; i++) {
        char c = g_read_buf[i];
        if (c == '\n') { if (i + 1 < total) vi_buffer_insert_line(g_buf.count); }
        else {
            if ((unsigned char)c < 32 || (unsigned char)c > 126) {
                vi_fatal("only printable ASCII text is supported");
            }
            Line* line = &g_buf.lines[g_buf.count - 1];
            vi_line_insert_char(line, line->len, c);
        }
    }
}

void vi_editor_save(void) {
    g_save_error = "write failed";
    if (!g_filename[0]) { g_save_error = "no filename"; return; }
    size_t size = 0;
    for (int i = 0; i < g_buf.count; i++) {
        Line* line = &g_buf.lines[i];
        if ((size_t)line->len + 1U > sizeof(g_read_buf) - size) {
            g_save_error = "file exceeds 8192 bytes";
            return;
        }
        memcpy(g_read_buf + size, line->data, (size_t)line->len);
        size += (size_t)line->len;
        g_read_buf[size++] = '\n';
    }
    int fd = open(g_filename, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    size_t sent = 0;
    while (sent < size) {
        int count = write(fd, g_read_buf + sent, size - sent);
        if (count <= 0) { close(fd); return; }
        sent += (size_t)count;
    }
    if (fsync(fd) < 0) { close(fd); return; }
    if (close(fd) < 0) return;
    g_dirty = 0;
    g_save_error = NULL;
}
