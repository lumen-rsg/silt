#include "vi_internal.h"

static int write_all_fd(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t count = write(fd, data + sent, len - sent);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        sent += (size_t)count;
    }
    return 0;
}

void vi_editor_load_file(void) {
    g_buf.lines = (Line*)vi_editor_alloc(sizeof(Line) * 16U);
    g_buf.cap = 16;
    g_buf.count = 0;
    vi_buffer_insert_line(0);
    if (!g_filename[0]) return;
    int fd = open(g_filename, O_RDONLY);
    if (fd < 0) { if (errno == ENOENT) return; vi_fatal("cannot open file"); }
    struct stat info;
    if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode)
        || info.st_size < 0 || (uint64_t)info.st_size > VI_MAX_FILE_BYTES) {
        close(fd);
        vi_fatal("requires a regular text file");
    }

    char chunk[4096];
    size_t total = 0;
    // A final LF terminates the last line; it must not grow on each :w.
    int pending_newline = 0;
    for (;;) {
        ssize_t count = read(fd, chunk, sizeof(chunk));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { close(fd); vi_fatal("file read failed"); }
        if (count == 0) break;
        if ((size_t)count > VI_MAX_FILE_BYTES - total) {
            close(fd);
            vi_fatal("file exceeds maximum supported size");
        }
        total += (size_t)count;
        for (ssize_t i = 0; i < count; i++) {
            char c = chunk[i];
            if (c == '\n') {
                if (pending_newline) {
                    vi_buffer_insert_line(g_buf.count);
                }
                pending_newline = 1;
            } else {
                if (pending_newline) {
                    vi_buffer_insert_line(g_buf.count);
                    pending_newline = 0;
                }
                if ((unsigned char)c < 32 || (unsigned char)c > 126) {
                    close(fd);
                    vi_fatal("only printable ASCII text is supported");
                }
                Line* line = &g_buf.lines[g_buf.count - 1];
                vi_line_insert_char(line, line->len, c);
            }
        }
    }
    close(fd);
}

void vi_editor_save(void) {
    g_save_error = "write failed";
    if (!g_filename[0]) { g_save_error = "no filename"; return; }

    int fd = open(g_filename, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;

    char write_buf[4096];
    size_t used = 0;
    for (int i = 0; i < g_buf.count; i++) {
        Line* line = &g_buf.lines[i];
        size_t pos = 0;
        size_t line_len = (size_t)line->len;
        while (pos < line_len) {
            size_t space = sizeof(write_buf) - used;
            if (space == 0) {
                if (write_all_fd(fd, write_buf, used) < 0) { close(fd); return; }
                used = 0;
                space = sizeof(write_buf);
            }
            size_t take = line_len - pos;
            if (take > space) take = space;
            memcpy(write_buf + used, line->data + pos, take);
            used += take;
            pos += take;
        }
        if (used == sizeof(write_buf)) {
            if (write_all_fd(fd, write_buf, used) < 0) { close(fd); return; }
            used = 0;
        }
        write_buf[used++] = '\n';
    }
    if (used > 0 && write_all_fd(fd, write_buf, used) < 0) {
        close(fd);
        return;
    }
    if (fsync(fd) < 0) { close(fd); return; }
    if (close(fd) < 0) return;
    g_dirty = 0;
    g_save_error = NULL;
}
