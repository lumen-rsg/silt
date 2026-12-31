#include "vi_internal.h"

void vi_handle_normal(char c) {
    static char pending = 0;

    if (pending) {
        char prev = pending;
        pending = 0;

        if (prev == 'd' && c == 'd') {
            vi_buffer_delete_line(g_cursor_row);
            g_dirty = 1;
            vi_clamp_cursor();
            if (!vi_ensure_cursor_visible()) vi_editor_draw_all();
            return;
        }
        if (prev == 'g' && c == 'g') {
            g_cursor_row = 0;
            g_cursor_col = 0;
            g_desired_col = 0;
            vi_clamp_cursor();
            if (!vi_ensure_cursor_visible()) {
                vi_draw_status_bar();
                vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                              (uint32_t)g_cursor_col);
            }
            return;
        }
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
            vi_clamp_cursor();
        }
        break;
    case 'k':
    case NEVA_KEY_UP:
        if (g_cursor_row > 0) {
            g_cursor_row--;
            g_cursor_col = g_desired_col;
            vi_clamp_cursor();
        }
        break;
    case 'l':
    case NEVA_KEY_RIGHT:
        if (l->len > 0 && g_cursor_col < l->len - 1) g_cursor_col++;
        g_desired_col = g_cursor_col;
        break;
    case 'x':
        if (l->len > 0 && g_cursor_col < l->len) {
            vi_line_delete_char(l, g_cursor_col);
            g_dirty = 1;
            vi_clamp_cursor();
            vi_editor_draw_current_line();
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
        vi_buffer_insert_line(g_cursor_row + 1);
        g_cursor_row++;
        g_cursor_col = 0;
        g_mode = MODE_INSERT;
        g_dirty = 1;
        if (!vi_ensure_cursor_visible()) vi_editor_draw_all();
        return;
    case 'O':
        vi_buffer_insert_line(g_cursor_row);
        g_cursor_col = 0;
        g_mode = MODE_INSERT;
        g_dirty = 1;
        if (!vi_ensure_cursor_visible()) vi_editor_draw_all();
        return;
    case 'G':
        g_cursor_row = g_buf.count - 1;
        g_cursor_col = 0;
        g_desired_col = 0;
        vi_clamp_cursor();
        if (!vi_ensure_cursor_visible()) {
            vi_draw_status_bar();
            vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                          (uint32_t)g_cursor_col);
        }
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
        vi_draw_status_bar();
        vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                      (uint32_t)g_cursor_col);
        return;
    default:
        return;
    }

    if (!vi_ensure_cursor_visible()) {
        vi_draw_status_bar();
        vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                      (uint32_t)g_cursor_col);
    }
}

void vi_handle_insert(char c) {
    if (c == 0x1B) {
        g_mode = MODE_NORMAL;
        vi_clamp_cursor();
        vi_draw_status_bar();
        vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                      (uint32_t)g_cursor_col);
        return;
    }

    Line* l = &g_buf.lines[g_cursor_row];

    if (c == '\n' || c == '\r') {
        int pos = g_cursor_col;
        if (pos > l->len) pos = l->len;
        int remaining = l->len - pos;

        vi_buffer_insert_line(g_cursor_row + 1);
        // Re-fetch l after vi_buffer_insert_line() which may reallocate g_buf.lines.
        l = &g_buf.lines[g_cursor_row];
        Line* new_line = &g_buf.lines[g_cursor_row + 1];
        vi_line_ensure_cap(new_line, remaining + 1);

        if (remaining > 0) {
            memcpy(new_line->data, l->data + pos, (size_t)remaining);
        }
        new_line->data[remaining] = '\0';
        new_line->len = remaining;

        l->len = pos;
        l->data[pos] = '\0';

        g_cursor_row++;
        g_cursor_col = 0;
        g_desired_col = 0;
        g_dirty = 1;
        if (!vi_ensure_cursor_visible()) vi_editor_draw_all();
        return;
    }

    if (c == '\b' || c == 127) {
        int redrew = 0;
        if (g_cursor_col > 0) {
            vi_line_delete_char(l, g_cursor_col - 1);
            g_cursor_col--;
            g_dirty = 1;
            vi_editor_draw_current_line();
        } else if (g_cursor_row > 0) {
            Line* prev = &g_buf.lines[g_cursor_row - 1];
            int prev_len = prev->len;
            int cur_len = l->len;

            vi_line_ensure_cap(prev, prev_len + cur_len + 1);
            if (cur_len > 0) {
                memcpy(prev->data + prev_len, l->data, (size_t)cur_len);
            }
            prev->data[prev_len + cur_len] = '\0';
            prev->len = prev_len + cur_len;

            vi_buffer_delete_line(g_cursor_row);

            g_cursor_row--;
            g_cursor_col = prev_len;
            g_desired_col = g_cursor_col;
            g_dirty = 1;
            if (!vi_ensure_cursor_visible()) vi_editor_draw_all();
            redrew = 1;
        }
        if (!redrew) {
            vi_draw_status_bar();
            vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                          (uint32_t)g_cursor_col);
        }
        return;
    }

    if (c >= 32 && c < 127) {
        vi_line_insert_char(l, g_cursor_col, c);
        g_cursor_col++;
        g_dirty = 1;
        vi_editor_draw_current_line();
        vi_draw_status_bar();
        vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                      (uint32_t)g_cursor_col);
    }
}

void vi_handle_command(char c) {
    if (c == 0x1B) {
        g_mode = MODE_NORMAL;
        vi_draw_status_bar();
        vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                      (uint32_t)g_cursor_col);
        return;
    }

    if (c == '\n' || c == '\r') {
        g_cmd_buf[g_cmd_len] = '\0';
        g_mode = MODE_NORMAL;

        if (g_cmd_len == 1 && g_cmd_buf[0] == 'w') {
            vi_editor_save();
        } else if (g_cmd_len == 1 && g_cmd_buf[0] == 'q') {
            if (g_dirty) {
                static const char error_text[] = "Error: no write";
                g_mode = MODE_COMMAND;
                memcpy(g_cmd_buf, error_text, sizeof(error_text));
                g_cmd_len = (int)(sizeof(error_text) - 1U);
                vi_draw_status_bar();
                vi_set_cursor((uint32_t)(g_screen_rows - 1),
                              (uint32_t)g_cmd_len);
                g_mode = MODE_COMMAND;
                g_cmd_len = 0;
                return;
            }
            g_running = 0;
            return;
        } else if (g_cmd_len == 2 && g_cmd_buf[0] == 'q'
                   && g_cmd_buf[1] == '!') {
            g_running = 0;
            return;
        } else if (g_cmd_len == 2 && g_cmd_buf[0] == 'w'
                   && g_cmd_buf[1] == 'q') {
            vi_editor_save();
            if (!g_save_error) g_running = 0;
            return;
        } else if (g_cmd_len == 1 && g_cmd_buf[0] == 'x') {
            if (g_dirty) vi_editor_save();
            if (!g_save_error) g_running = 0;
            return;
        } else if (g_cmd_len >= 1 && g_cmd_buf[0] >= '1'
                   && g_cmd_buf[0] <= '9') {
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
            vi_clamp_cursor();
            if (vi_ensure_cursor_visible()) return;
        }

        vi_draw_status_bar();
        vi_set_cursor((uint32_t)(1 + g_cursor_row - g_scroll_top),
                      (uint32_t)g_cursor_col);
        return;
    }

    if (c == '\b' || c == 127) {
        if (g_cmd_len > 0) g_cmd_len--;
    } else if (g_cmd_len < (int)sizeof(g_cmd_buf) - 1 && c >= 32 && c < 127) {
        g_cmd_buf[g_cmd_len++] = c;
    }

    vi_draw_status_bar();
    vi_set_cursor((uint32_t)(g_screen_rows - 1), (uint32_t)(1 + g_cmd_len));
}
