//
// vi — A vi-like text editor for Neva OS
//
// Modes: NORMAL, INSERT, COMMAND
// Supports: cursor movement (hjkl + arrows), insert/delete, line ops,
//           scrolling, file load/save, command mode (:w, :q, :wq, :q!, :x)
//

#include "runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <termios.h>
#include <sys/stat.h>

static struct termios saved_terminal;
static int terminal_active;
static char output[8192];
static size_t output_size;
static const char* save_error;

static void flush_output(void) {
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
        if (output_size == sizeof(output)) flush_output();
        output[output_size++] = *text++;
    }
}

static void cursor(uint32_t row, uint32_t col) {
    char sequence[40];
    snprintf(sequence, sizeof(sequence), "\033[%u;%uH", row + 1U, col + 1U);
    emit(sequence);
}

static void put_at(char c, uint32_t row, uint32_t col) {
    cursor(row, col);
    // File contents are text, never terminal escape instructions.
    char text[2] = {(c >= 32 && c <= 126) ? c : ' ', 0};
    emit(text);
}

static void restore_terminal(void) {
    emit("\033[?25h\033[2J\033[H");
    flush_output();
    if (terminal_active) (void)tcsetattr(0, TCSANOW, &saved_terminal);
    terminal_active = 0;
}

static void fatal(const char* message) {
    restore_terminal();
    fprintf(stderr, "vi: %s\n", message);
    exit(1);
}

#define neva_set_cursor cursor
#define neva_put_at put_at
#define neva_clear_screen() emit("\033[2J\033[H")
#define neva_show_cursor(show) emit((show) ? "\033[?25h" : "\033[?25l")


// ============================================================================
// Editor Modes
// ============================================================================

#define MODE_NORMAL  0
#define MODE_INSERT  1
#define MODE_COMMAND 2

// ============================================================================
// Data Structures
// ============================================================================

typedef struct {
    char* data;
    int   len;
    int   cap;
} Line;

typedef struct {
    Line* lines;
    int   count;
    int   cap;
} Buffer;

// ============================================================================
// Editor State (all static to avoid 4KB stack overflow)
// ============================================================================

static Buffer g_buf;
static char   g_filename[257];
static int    g_cursor_row;
static int    g_cursor_col;
static int    g_scroll_top;
static int    g_dirty;
static int    g_mode;
static int    g_desired_col;
static int    g_screen_rows;
static int    g_screen_cols;
static int    g_edit_rows;  // screen_rows - 2
static int    g_running;

// Static buffers for operations that need >256B
static char   g_cmd_buf[128];
static int    g_cmd_len;
static char   g_read_buf[8192];
static char   g_status_buf[256];

// ============================================================================
// Memory Allocation (bump allocator via sbrk)
// ============================================================================

static void* editor_alloc(int size) {
    if (size <= 0 || size > 131072) fatal("buffer limit reached");
    void* memory = malloc((size_t)size);
    if (!memory) fatal("out of memory");
    return memory;
}

// ============================================================================
// Line Operations
// ============================================================================

static Line* line_new(int initial_cap) {
    if (initial_cap < 16) initial_cap = 16;
    Line* l = (Line*)editor_alloc(sizeof(Line));
    if (!l) return 0;
    l->data = (char*)editor_alloc(initial_cap);
    if (!l->data) return 0;
    l->data[0] = '\0';
    l->len = 0;
    l->cap = initial_cap;
    return l;
}

static void line_ensure_cap(Line* l, int needed) {
    if (needed < l->cap) return;
    int new_cap = l->cap;
    while (new_cap <= needed) new_cap *= 2;
    char* new_data = (char*)editor_alloc(new_cap);
    if (!new_data) return;
    for (int i = 0; i <= l->len; i++) new_data[i] = l->data[i];
    l->data = new_data;
    l->cap = new_cap;
}

static void line_insert_char(Line* l, int pos, char c) {
    if (pos < 0 || pos > l->len) return;
    line_ensure_cap(l, l->len + 2);
    // Shift right
    for (int i = l->len; i >= pos; i--) {
        l->data[i + 1] = l->data[i];
    }
    l->data[pos] = c;
    l->len++;
}

static void line_delete_char(Line* l, int pos) {
    if (pos < 0 || pos >= l->len) return;
    for (int i = pos; i < l->len; i++) {
        l->data[i] = l->data[i + 1];
    }
    l->len--;
}

// ============================================================================
// Buffer Operations
// ============================================================================

static void buffer_ensure_cap(int needed) {
    if (needed < g_buf.cap) return;
    int new_cap = g_buf.cap;
    while (new_cap <= needed) new_cap *= 2;
    Line* new_lines = (Line*)editor_alloc(sizeof(Line) * new_cap);
    if (!new_lines) return;
    for (int i = 0; i < g_buf.count; i++) new_lines[i] = g_buf.lines[i];
    g_buf.lines = new_lines;
    g_buf.cap = new_cap;
}

static void buffer_insert_line(int at) {
    if (at < 0 || at > g_buf.count) return;
    buffer_ensure_cap(g_buf.count + 1);
    // Shift lines down
    for (int i = g_buf.count; i > at; i--) {
        g_buf.lines[i] = g_buf.lines[i - 1];
    }
    Line* l = line_new(16);
    if (!l) return;
    g_buf.lines[at] = *l;
    g_buf.count++;
}

static void buffer_delete_line(int at) {
    if (at < 0 || at >= g_buf.count) return;
    // Shift lines up
    for (int i = at; i < g_buf.count - 1; i++) {
        g_buf.lines[i] = g_buf.lines[i + 1];
    }
    g_buf.count--;
    if (g_buf.count == 0) {
        buffer_insert_line(0);
    }
}

// ============================================================================
// Screen Drawing
// ============================================================================

static void draw_char_at(char c, int row, int col) {
    neva_put_at(c, (uint32_t)row, (uint32_t)col);
}

static void draw_string_at(const char* s, int row, int col, int max_len) {
    int c = col;
    while (*s && c < max_len) {
        draw_char_at(*s++, row, c++);
    }
}

static void draw_title_bar(void) {
    // Clear the title bar row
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
    // screen_row is 1-based (row 0 is title bar)
    int y = screen_row;
    if (buf_row >= 0 && buf_row < g_buf.count) {
        Line* l = &g_buf.lines[buf_row];
        int len = l->len;
        if (len > g_screen_cols) len = g_screen_cols;
        for (int c = 0; c < len; c++) {
            draw_char_at(l->data[c], y, c);
        }
        // Clear rest of line
        for (int c = len; c < g_screen_cols; c++) {
            draw_char_at(' ', y, c);
        }
    } else {
        // Empty line beyond file content — draw ~
        draw_char_at('~', y, 0);
        for (int c = 1; c < g_screen_cols; c++) {
            draw_char_at(' ', y, c);
        }
    }
}

static void draw_status_bar(void) {
    int y = g_screen_rows - 1;
    // Build status string
    int pos = 0;

    // Mode indicator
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

    // Spacer
    if (pos < (int)sizeof(g_status_buf) - 1) g_status_buf[pos++] = ' ';

    // Filename
    for (int i = 0; g_filename[i] && pos < (int)sizeof(g_status_buf) - 8; i++)
        g_status_buf[pos++] = g_filename[i];

    // Spacer
    if (pos < (int)sizeof(g_status_buf) - 8) g_status_buf[pos++] = ' ';

    // Position info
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

    // Dirty marker
    if (g_dirty && pos < (int)sizeof(g_status_buf) - 4) {
        g_status_buf[pos++] = ' ';
        g_status_buf[pos++] = '[';
        g_status_buf[pos++] = '+';
        g_status_buf[pos++] = ']';
    }

    if (save_error) {
        pos = 0;
        while (save_error[pos] && pos < (int)sizeof(g_status_buf) - 1) {
            g_status_buf[pos] = save_error[pos]; pos++;
        }
    }
    g_status_buf[pos] = '\0';

    // Draw status bar content
    int c;
    for (c = 0; c < pos && c < g_screen_cols; c++) {
        draw_char_at(g_status_buf[c], y, c);
    }
    // Clear rest of status bar
    for (; c < g_screen_cols; c++) {
        draw_char_at(' ', y, c);
    }
}

static void editor_draw_all(void) {
    neva_clear_screen();
    draw_title_bar();

    // Draw visible lines
    for (int i = 0; i < g_edit_rows; i++) {
        int buf_row = g_scroll_top + i;
        draw_edit_line(1 + i, buf_row);
    }

    draw_status_bar();

    // Position cursor
    int screen_y = 1 + (g_cursor_row - g_scroll_top);
    neva_set_cursor((uint32_t)screen_y, (uint32_t)g_cursor_col);
}

static void editor_draw_current_line(void) {
    int screen_y = 1 + (g_cursor_row - g_scroll_top);
    if (screen_y < 1 || screen_y >= g_screen_rows - 1) return;
    draw_edit_line(screen_y, g_cursor_row);
    neva_set_cursor((uint32_t)screen_y, (uint32_t)g_cursor_col);
}

// ============================================================================
// Scrolling
// ============================================================================

static void ensure_cursor_visible(void) {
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
        editor_draw_all();
    }
}

// ============================================================================
// Cursor Clamping
// ============================================================================

static void clamp_cursor(void) {
    if (g_cursor_row < 0) g_cursor_row = 0;
    if (g_cursor_row >= g_buf.count) g_cursor_row = g_buf.count - 1;

    Line* l = &g_buf.lines[g_cursor_row];
    if (g_mode == MODE_NORMAL) {
        // In normal mode, cursor must be on a character
        int max_col = l->len > 0 ? l->len - 1 : 0;
        if (g_cursor_col > max_col) g_cursor_col = max_col;
    } else {
        // In insert mode, cursor can be at len (append position)
        if (g_cursor_col > l->len) g_cursor_col = l->len;
    }
    if (g_cursor_col < 0) g_cursor_col = 0;
}

// ============================================================================
// File I/O
// ============================================================================

static void editor_load_file(void) {
    g_buf.lines = editor_alloc(sizeof(Line) * 16);
    g_buf.cap = 16;
    g_buf.count = 0;
    buffer_insert_line(0);
    if (!g_filename[0]) return;
    int fd = open(g_filename, O_RDONLY);
    if (fd < 0) { if (errno == ENOENT) return; fatal("cannot open file"); }
    struct stat info;
    if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode) || info.st_size > 8192) {
        close(fd); fatal("requires a text file of at most 8192 bytes");
    }
    int total = 0;
    while (total < info.st_size) {
        int count = read(fd, g_read_buf + total, (size_t)(info.st_size - total));
        if (count <= 0) { close(fd); fatal("file read failed"); }
        total += count;
    }
    close(fd);
    // A final LF terminates the last line; it must not grow on each :w.
    for (int i = 0; i < total; i++) {
        char c = g_read_buf[i];
        if (c == '\n') { if (i + 1 < total) buffer_insert_line(g_buf.count); }
        else {
            if ((unsigned char)c < 32 || (unsigned char)c > 126) fatal("only printable ASCII text is supported");
            Line* line = &g_buf.lines[g_buf.count - 1];
            line_insert_char(line, line->len, c);
        }
    }
}

static void editor_save(void) {
    save_error = "write failed";
    if (!g_filename[0]) { save_error = "no filename"; return; }
    size_t size = 0;
    for (int i = 0; i < g_buf.count; i++) {
        Line* line = &g_buf.lines[i];
        if ((size_t)line->len + 1U > sizeof(g_read_buf) - size) {
            save_error = "file exceeds 8192 bytes"; return;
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
    save_error = NULL;
}

// ============================================================================
// Mode Handlers
// ============================================================================

static void handle_normal(char c) {
    static char pending = 0;

    if (pending) {
        char prev = pending;
        pending = 0;

        if (prev == 'd' && c == 'd') {
            // Delete current line
            buffer_delete_line(g_cursor_row);
            g_dirty = 1;
            clamp_cursor();
            ensure_cursor_visible();
            editor_draw_all();
            return;
        }
        if (prev == 'g' && c == 'g') {
            // Go to first line
            g_cursor_row = 0;
            g_cursor_col = 0;
            g_desired_col = 0;
            clamp_cursor();
            ensure_cursor_visible();
            editor_draw_all();
            return;
        }
        // Unrecognized pair — treat second char as new input
    }

    Line* l = &g_buf.lines[g_cursor_row];

    switch ((unsigned char)c) {
    case 'h':
    case NEVA_KEY_LEFT:
        if (g_cursor_col > 0) g_cursor_col--;
        g_desired_col = g_cursor_col;
        break;
    case 'j':
    case NEVA_KEY_DOWN:
        if (g_cursor_row < g_buf.count - 1) {
            g_cursor_row++;
            g_cursor_col = g_desired_col;
            clamp_cursor();
        }
        break;
    case 'k':
    case NEVA_KEY_UP:
        if (g_cursor_row > 0) {
            g_cursor_row--;
            g_cursor_col = g_desired_col;
            clamp_cursor();
        }
        break;
    case 'l':
    case NEVA_KEY_RIGHT:
        if (l->len > 0 && g_cursor_col < l->len - 1) g_cursor_col++;
        g_desired_col = g_cursor_col;
        break;
    case 'x':
        if (l->len > 0 && g_cursor_col < l->len) {
            line_delete_char(l, g_cursor_col);
            g_dirty = 1;
            clamp_cursor();
            editor_draw_current_line();
        }
        break;
    case 'i':
        g_mode = MODE_INSERT;
        break;
    case 'a':
        g_mode = MODE_INSERT;
        if (l->len > 0) g_cursor_col++;
        break;
    case 'A':
        g_mode = MODE_INSERT;
        g_cursor_col = l->len;
        break;
    case 'o':
        buffer_insert_line(g_cursor_row + 1);
        g_cursor_row++;
        g_cursor_col = 0;
        g_mode = MODE_INSERT;
        g_dirty = 1;
        ensure_cursor_visible();
        editor_draw_all();
        return;
    case 'O':
        buffer_insert_line(g_cursor_row);
        g_cursor_col = 0;
        g_mode = MODE_INSERT;
        g_dirty = 1;
        ensure_cursor_visible();
        editor_draw_all();
        return;
    case 'G':
        g_cursor_row = g_buf.count - 1;
        g_cursor_col = 0;
        g_desired_col = 0;
        clamp_cursor();
        ensure_cursor_visible();
        editor_draw_all();
        return;
    case '$':
        g_cursor_col = l->len > 0 ? l->len - 1 : 0;
        g_desired_col = g_cursor_col;
        break;
    case '0':
        g_cursor_col = 0;
        g_desired_col = 0;
        break;
    case ':':
        g_mode = MODE_COMMAND;
        g_cmd_len = 0;
        break;
    case 'd':
    case 'g':
        pending = c;
        draw_status_bar();
        neva_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                        (uint32_t)g_cursor_col);
        return;
    default:
        return;
    }

    ensure_cursor_visible();
    draw_status_bar();
    neva_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                    (uint32_t)g_cursor_col);
}

static void handle_insert(char c) {
    if (c == 0x1B) {
        // ESC — return to normal mode
        g_mode = MODE_NORMAL;
        clamp_cursor();
        draw_status_bar();
        neva_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                        (uint32_t)g_cursor_col);
        return;
    }

    Line* l = &g_buf.lines[g_cursor_row];

    if (c == '\n' || c == '\r') {
        // Split line at cursor
        int pos = g_cursor_col;
        int remaining = l->len - pos;

        buffer_insert_line(g_cursor_row + 1);
        Line* new_line = &g_buf.lines[g_cursor_row + 1];
        line_ensure_cap(new_line, remaining + 1);

        // Copy remaining text to new line
        for (int i = 0; i < remaining; i++) {
            new_line->data[i] = l->data[pos + i];
        }
        new_line->data[remaining] = '\0';
        new_line->len = remaining;

        // Truncate current line
        l->len = pos;
        l->data[pos] = '\0';

        g_cursor_row++;
        g_cursor_col = 0;
        g_desired_col = 0;
        g_dirty = 1;
        ensure_cursor_visible();
        editor_draw_all();
        return;
    }

    if (c == '\b' || c == 127) {
        // Backspace
        if (g_cursor_col > 0) {
            line_delete_char(l, g_cursor_col - 1);
            g_cursor_col--;
            g_dirty = 1;
            editor_draw_current_line();
        } else if (g_cursor_row > 0) {
            // Join with previous line
            Line* prev = &g_buf.lines[g_cursor_row - 1];
            int prev_len = prev->len;
            int cur_len = l->len;

            line_ensure_cap(prev, prev_len + cur_len + 1);
            for (int i = 0; i < cur_len; i++) {
                prev->data[prev_len + i] = l->data[i];
            }
            prev->data[prev_len + cur_len] = '\0';
            prev->len = prev_len + cur_len;

            // Remove current line
            for (int i = g_cursor_row; i < g_buf.count - 1; i++) {
                g_buf.lines[i] = g_buf.lines[i + 1];
            }
            g_buf.count--;

            g_cursor_row--;
            g_cursor_col = prev_len;
            g_desired_col = g_cursor_col;
            g_dirty = 1;
            ensure_cursor_visible();
            editor_draw_all();
        }
        draw_status_bar();
        neva_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                        (uint32_t)g_cursor_col);
        return;
    }

    if (c >= 32 && c < 127) {
        line_insert_char(l, g_cursor_col, c);
        g_cursor_col++;
        g_dirty = 1;
        editor_draw_current_line();
        draw_status_bar();
        neva_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                        (uint32_t)g_cursor_col);
    }
}

static void handle_command(char c) {
    if (c == 0x1B) {
        // Cancel
        g_mode = MODE_NORMAL;
        draw_status_bar();
        neva_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                        (uint32_t)g_cursor_col);
        return;
    }

    if (c == '\n' || c == '\r') {
        // Execute command
        g_cmd_buf[g_cmd_len] = '\0';
        g_mode = MODE_NORMAL;

        if (g_cmd_len == 1 && g_cmd_buf[0] == 'w') {
            editor_save();
        } else if (g_cmd_len == 1 && g_cmd_buf[0] == 'q') {
            if (g_dirty) {
                // Show error in status
                g_mode = MODE_COMMAND;
                g_cmd_len = 0;
                g_cmd_buf[0] = 'E';
                g_cmd_buf[1] = 'r';
                g_cmd_buf[2] = 'r';
                g_cmd_buf[3] = 'o';
                g_cmd_buf[4] = 'r';
                g_cmd_buf[5] = ':';
                g_cmd_buf[6] = ' ';
                g_cmd_buf[7] = 'n';
                g_cmd_buf[8] = 'o';
                g_cmd_buf[9] = ' ';
                g_cmd_buf[10] = 'w';
                g_cmd_buf[11] = 'r';
                g_cmd_buf[12] = 'i';
                g_cmd_buf[13] = 't';
                g_cmd_buf[14] = 'e';
                g_cmd_buf[15] = '\0';
                g_cmd_len = 15;
                draw_status_bar();
                neva_set_cursor((uint32_t)(g_screen_rows - 1),
                                (uint32_t)g_cmd_len);
                // Wait for next key to clear error
                g_mode = MODE_COMMAND;
                g_cmd_len = 0;
                return;
            }
            g_running = 0;
            return;
        } else if (g_cmd_len == 2 && g_cmd_buf[0] == 'q' && g_cmd_buf[1] == '!') {
            g_running = 0;
            return;
        } else if (g_cmd_len == 2 && g_cmd_buf[0] == 'w' && g_cmd_buf[1] == 'q') {
            editor_save();
            if (!save_error) g_running = 0;
            return;
        } else if (g_cmd_len == 1 && g_cmd_buf[0] == 'x') {
            if (g_dirty) editor_save();
            if (!save_error) g_running = 0;
            return;
        } else if (g_cmd_len >= 1 && g_cmd_buf[0] >= '1' && g_cmd_buf[0] <= '9') {
            // Go to line number
            uint64_t line_num = 0;
            for (int i = 0; i < g_cmd_len; i++) {
                if (g_cmd_buf[i] >= '0' && g_cmd_buf[i] <= '9') {
                    line_num = line_num * 10 + (g_cmd_buf[i] - '0');
                }
            }
            int target = (int)line_num - 1;
            if (target < 0) target = 0;
            if (target >= g_buf.count) target = g_buf.count - 1;
            g_cursor_row = target;
            g_cursor_col = 0;
            g_desired_col = 0;
            clamp_cursor();
            ensure_cursor_visible();
        }

        draw_status_bar();
        neva_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                        (uint32_t)g_cursor_col);
        return;
    }

    if (c == '\b' || c == 127) {
        if (g_cmd_len > 0) g_cmd_len--;
    } else if (g_cmd_len < (int)sizeof(g_cmd_buf) - 1 && c >= 32 && c < 127) {
        g_cmd_buf[g_cmd_len++] = c;
    }

    // Redraw command line in status bar
    draw_status_bar();
    neva_set_cursor((uint32_t)(g_screen_rows - 1), (uint32_t)(1 + g_cmd_len));
}

// ============================================================================
// Main
// ============================================================================

int main(int argc, char* argv[]) {
    if (argc != 2 || !strcmp(argv[1], "--help")) {
        puts("Usage: vi FILE (ASCII, 8192 bytes, 80x24 ANSI terminal; :w :q :wq :q!)");
        return argc == 2 ? 0 : 2;
    }
    if (strlen(argv[1]) >= sizeof(g_filename)) { fputs("vi: path too long\n", stderr); return 1; }
    strcpy(g_filename, argv[1]);
    g_screen_rows = 24;
    g_screen_cols = 80;
    g_edit_rows = 22;
    if (tcgetattr(0, &saved_terminal) < 0) { fputs("vi: requires a terminal\n", stderr); return 1; }
    struct termios raw = saved_terminal;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG);
    raw.c_iflag &= ~(ICRNL | INLCR | IGNCR | ISTRIP);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSANOW, &raw) < 0) return 1;
    terminal_active = 1;

    // Initialize editor state
    g_cursor_row = 0;
    g_cursor_col = 0;
    g_scroll_top = 0;
    g_dirty = 0;
    g_mode = MODE_NORMAL;
    g_desired_col = 0;
    g_running = 1;

    // Load file
    editor_load_file();

    // Hide blinking cursor (we manage cursor position ourselves)
    neva_show_cursor(0);

    // Initial draw
    editor_draw_all();

    // Main loop
    while (g_running) {
        flush_output();
        char c;
        int count = read(0, &c, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) fatal("terminal closed");

        switch (g_mode) {
        case MODE_NORMAL:  handle_normal(c);  break;
        case MODE_INSERT:  handle_insert(c);  break;
        case MODE_COMMAND: handle_command(c); break;
        }
    }

    restore_terminal();
    return 0;
}
