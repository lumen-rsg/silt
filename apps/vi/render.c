#include "vi_internal.h"

static char   output[8192];
static size_t output_size;
static char   g_status_buf[256];

void vi_flush_output(void) {
    size_t sent = 0;
    while (sent < output_size) {
        ssize_t count = write(1, output + sent, output_size - sent);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        sent += (size_t)count;
    }
    output_size = 0;
}

static void emit_bytes(const char* data, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        size_t space = sizeof(output) - output_size;
        if (space == 0) {
            vi_flush_output();
            space = sizeof(output);
        }
        size_t chunk = len - pos;
        if (chunk > space) chunk = space;
        memcpy(output + output_size, data + pos, chunk);
        output_size += chunk;
        pos += chunk;
    }
}

static void emit(const char* text) {
    emit_bytes(text, strlen(text));
}

void vi_set_cursor(uint32_t row, uint32_t col) {
    char sequence[40];
    int n = snprintf(sequence, sizeof(sequence), "\033[%u;%uH", row + 1U, col + 1U);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(sequence) ? (size_t)n : sizeof(sequence) - 1U;
        emit_bytes(sequence, len);
    }
}

void vi_show_cursor(int show) {
    emit(show ? "\033[?25h" : "\033[?25l");
}

void vi_restore_screen(void) {
    emit("\033[?25h\033[2J\033[H");
    vi_flush_output();
}

// Position cursor once for screen_row, build a sanitized line buffer, and
// clear to end-of-line with \033[K in a single buffered sequence.
static void draw_line_buffered(int screen_row, const char* text, int text_len) {
    char line_buf[VI_MAX_SCREEN_COLS];
    int max_cols = g_screen_cols;
    if (max_cols < 1) max_cols = 1;
    if (max_cols > VI_MAX_SCREEN_COLS) max_cols = VI_MAX_SCREEN_COLS;

    int draw_len = text_len;
    if (draw_len < 0) draw_len = 0;
    if (draw_len > max_cols) draw_len = max_cols;

    // File contents are text, never terminal escape instructions.
    for (int i = 0; i < draw_len; i++) {
        char c = text[i];
        line_buf[i] = (c >= 32 && c <= 126) ? c : ' ';
    }

    vi_set_cursor((uint32_t)screen_row, 0);
    if (draw_len > 0) emit_bytes(line_buf, (size_t)draw_len);
    emit("\033[K");
}

static void draw_title_bar(void) {
    char title[300];
    int len;
    if (g_filename[0]) {
        len = snprintf(title, sizeof(title), " vi: %s", g_filename);
    } else {
        len = snprintf(title, sizeof(title), " vi: [New File]");
    }
    if (len < 0) len = 0;
    if ((size_t)len >= sizeof(title)) len = (int)(sizeof(title) - 1U);
    draw_line_buffered(0, title, len);
}

static void draw_edit_line(int screen_row, int buf_row) {
    if (buf_row >= 0 && buf_row < g_buf.count) {
        Line* l = &g_buf.lines[buf_row];
        draw_line_buffered(screen_row, l->data, l->len);
    } else {
        draw_line_buffered(screen_row, "~", 1);
    }
}

void vi_draw_status_bar(void) {
    int y = g_screen_rows - 1;
    int pos = 0;

    if (g_mode == MODE_NORMAL) {
        const char* m = "[NORMAL]";
        for (int i = 0; m[i] && pos < (int)sizeof(g_status_buf) - 1; i++)
            g_status_buf[pos++] = m[i];
    } else if (g_mode == MODE_INSERT) {
        const char* m = "[INSERT]";
        for (int i = 0; m[i] && pos < (int)sizeof(g_status_buf) - 1; i++)
            g_status_buf[pos++] = m[i];
    } else if (g_mode == MODE_COMMAND) {
        g_status_buf[pos++] = ':';
        for (int i = 0; i < g_cmd_len && pos < (int)sizeof(g_status_buf) - 1; i++)
            g_status_buf[pos++] = g_cmd_buf[i];
    }

    if (pos < (int)sizeof(g_status_buf) - 1) g_status_buf[pos++] = ' ';

    for (int i = 0; g_filename[i] && pos < (int)sizeof(g_status_buf) - 8; i++)
        g_status_buf[pos++] = g_filename[i];

    if (pos < (int)sizeof(g_status_buf) - 8) g_status_buf[pos++] = ' ';

    const char* ln = "Ln ";
    for (int i = 0; ln[i] && pos < (int)sizeof(g_status_buf) - 5; i++)
        g_status_buf[pos++] = ln[i];
    char numbuf[12];
    int_to_str_buf((uint64_t)(g_cursor_row + 1), numbuf, sizeof(numbuf));
    for (int i = 0; numbuf[i] && pos < (int)sizeof(g_status_buf) - 5; i++)
        g_status_buf[pos++] = numbuf[i];
    if (pos < (int)sizeof(g_status_buf) - 4) g_status_buf[pos++] = ',';
    const char* co = " Col ";
    for (int i = 0; co[i] && pos < (int)sizeof(g_status_buf) - 2; i++)
        g_status_buf[pos++] = co[i];
    int_to_str_buf((uint64_t)(g_cursor_col + 1), numbuf, sizeof(numbuf));
    for (int i = 0; numbuf[i] && pos < (int)sizeof(g_status_buf) - 1; i++)
        g_status_buf[pos++] = numbuf[i];

    if (g_dirty && pos < (int)sizeof(g_status_buf) - 4) {
        g_status_buf[pos++] = ' ';
        g_status_buf[pos++] = '[';
        g_status_buf[pos++] = '+';
        g_status_buf[pos++] = ']';
    }

    if (g_save_error) {
        pos = 0;
        while (g_save_error[pos] && pos < (int)sizeof(g_status_buf) - 1) {
            g_status_buf[pos] = g_save_error[pos]; pos++;
        }
    }
    g_status_buf[pos] = '\0';

    draw_line_buffered(y, g_status_buf, pos);
}

static uint32_t clamped_cursor_col(void) {
    int col = g_cursor_col;
    if (col < 0) col = 0;
    if (col >= g_screen_cols) col = g_screen_cols - 1;
    return (uint32_t)col;
}

void vi_editor_draw_all(void) {
    // Every row [0, g_screen_rows) is explicitly positioned and cleared with
    // \033[K, so avoid \033[2J full-screen clear flicker/double damage.
    emit("\033[H");
    draw_title_bar();

    for (int i = 0; i < g_edit_rows; i++) {
        int buf_row = g_scroll_top + i;
        draw_edit_line(1 + i, buf_row);
    }

    vi_draw_status_bar();

    int screen_y = 1 + (g_cursor_row - g_scroll_top);
    vi_set_cursor((uint32_t)screen_y, clamped_cursor_col());
}

void vi_editor_draw_current_line(void) {
    int screen_y = 1 + (g_cursor_row - g_scroll_top);
    if (screen_y < 1 || screen_y >= g_screen_rows - 1) return;
    draw_edit_line(screen_y, g_cursor_row);
    vi_set_cursor((uint32_t)screen_y, clamped_cursor_col());
}

int vi_ensure_cursor_visible(void) {
    int need_redraw = 0;
    if (g_cursor_row < g_scroll_top) {
        g_scroll_top = g_cursor_row;
        need_redraw = 1;
    }
    if (g_cursor_row >= g_scroll_top + g_edit_rows) {
        g_scroll_top = g_cursor_row - g_edit_rows + 1;
        need_redraw = 1;
    }
    if (need_redraw) {
        vi_editor_draw_all();
    }
    return need_redraw;
}

void vi_clamp_cursor(void) {
    if (g_cursor_row < 0) g_cursor_row = 0;
    if (g_cursor_row >= g_buf.count) g_cursor_row = g_buf.count - 1;

    Line* l = &g_buf.lines[g_cursor_row];
    if (g_mode == MODE_NORMAL) {
        int max_col = l->len > 0 ? l->len - 1 : 0;
        if (g_cursor_col > max_col) g_cursor_col = max_col;
    } else {
        if (g_cursor_col > l->len) g_cursor_col = l->len;
    }
    if (g_cursor_col < 0) g_cursor_col = 0;
}
