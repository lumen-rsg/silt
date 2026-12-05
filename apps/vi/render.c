#include "vi_internal.h"

static char   output[8192];
static size_t output_size;
static char   g_status_buf[256];

void vi_flush_output(void) {
    size_t sent = 0;
    while (sent < output_size) {
        int count = write(1, output + sent, output_size - sent);
        if (count <= 0) break;
        sent += (size_t)count;
    }
    output_size = 0;
}

static void emit(const char* text) {
    while (*text) {
        if (output_size == sizeof(output)) vi_flush_output();
        output[output_size++] = *text++;
    }
}

void vi_set_cursor(uint32_t row, uint32_t col) {
    char sequence[40];
    snprintf(sequence, sizeof(sequence), "\033[%u;%uH", row + 1U, col + 1U);
    emit(sequence);
}

void vi_show_cursor(int show) {
    emit(show ? "\033[?25h" : "\033[?25l");
}

void vi_restore_screen(void) {
    emit("\033[?25h\033[2J\033[H");
    vi_flush_output();
}

static void put_at(char c, uint32_t row, uint32_t col) {
    vi_set_cursor(row, col);
    // File contents are text, never terminal escape instructions.
    char text[2] = {(c >= 32 && c <= 126) ? c : ' ', 0};
    emit(text);
}

static void draw_char_at(char c, int row, int col) {
    put_at(c, (uint32_t)row, (uint32_t)col);
}

static void draw_string_at(const char* s, int row, int col, int max_len) {
    int c = col;
    while (*s && c < max_len) {
        draw_char_at(*s++, row, c++);
    }
}

static void draw_title_bar(void) {
    for (int c = 0; c < g_screen_cols; c++) {
        draw_char_at(' ', 0, c);
    }
    if (g_filename[0]) {
        draw_string_at(" vi: ", 0, 0, g_screen_cols);
        draw_string_at(g_filename, 0, 5, g_screen_cols);
    } else {
        draw_string_at(" vi: [New File]", 0, 0, g_screen_cols);
    }
}

static void draw_edit_line(int screen_row, int buf_row) {
    int y = screen_row;
    if (buf_row >= 0 && buf_row < g_buf.count) {
        Line* l = &g_buf.lines[buf_row];
        int len = l->len;
        if (len > g_screen_cols) len = g_screen_cols;
        for (int c = 0; c < len; c++) {
            draw_char_at(l->data[c], y, c);
        }
        for (int c = len; c < g_screen_cols; c++) {
            draw_char_at(' ', y, c);
        }
    } else {
        draw_char_at('~', y, 0);
        for (int c = 1; c < g_screen_cols; c++) {
            draw_char_at(' ', y, c);
        }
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

    int c;
    for (c = 0; c < pos && c < g_screen_cols; c++) {
        draw_char_at(g_status_buf[c], y, c);
    }
    for (; c < g_screen_cols; c++) {
        draw_char_at(' ', y, c);
    }
}

void vi_editor_draw_all(void) {
    emit("\033[2J\033[H");
    draw_title_bar();

    for (int i = 0; i < g_edit_rows; i++) {
        int buf_row = g_scroll_top + i;
        draw_edit_line(1 + i, buf_row);
    }

    vi_draw_status_bar();

    int screen_y = 1 + (g_cursor_row - g_scroll_top);
    vi_set_cursor((uint32_t)screen_y, (uint32_t)g_cursor_col);
}

void vi_editor_draw_current_line(void) {
    int screen_y = 1 + (g_cursor_row - g_scroll_top);
    if (screen_y < 1 || screen_y >= g_screen_rows - 1) return;
    draw_edit_line(screen_y, g_cursor_row);
    vi_set_cursor((uint32_t)screen_y, (uint32_t)g_cursor_col);
}

void vi_ensure_cursor_visible(void) {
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
