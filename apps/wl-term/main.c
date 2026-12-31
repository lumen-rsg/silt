#include "font8x16.h"
#include "libneva.h"
#include "xdg-shell-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define TERM_MAX_COLS 240
#define TERM_MAX_ROWS 80
#define TERM_SCROLLBACK_LINES 1000
#define TERM_TITLE_MAX 127
#define CELL_W 8
#define CELL_H 16
#define TERM_SHM_BUFS 2
#define TERM_MAX_KEYMAP_SIZE (1024U * 1024U)

#define TERM_DEFAULT_FG 0xFFE2E8F0U
#define TERM_DEFAULT_BG 0xFF10141AU
#define TERM_CURSOR_BG  0xFF4C8EDAU

#define ATTR_BOLD      (1U << 0)
#define ATTR_DIM       (1U << 1)
#define ATTR_UNDERLINE (1U << 2)
#define ATTR_REVERSE   (1U << 3)

typedef struct {
    uint32_t cp;
    uint32_t fg;
    uint32_t bg;
    uint8_t attr;
} TermCell;

typedef struct {
    uint16_t used_cols;
    uint32_t blank_fg;
    uint32_t blank_bg;
    TermCell cells[TERM_MAX_COLS];
} TermRow;

typedef struct WlTermApp WlTermApp;

typedef struct {
    WlTermApp* app;
    struct wl_buffer* buffer;
    uint32_t* pixels;
    uint64_t dirty_lo;
    uint64_t dirty_hi;
    uint16_t dirty_col_min[TERM_MAX_ROWS];
    uint16_t dirty_col_max[TERM_MAX_ROWS];
    int full_dirty;
    int busy;
} TermShmBuf;

struct WlTermApp {
    struct wl_display* display;
    struct wl_registry* registry;
    struct wl_compositor* compositor;
    uint32_t compositor_ver;
    struct wl_shm* shm;
    struct xdg_wm_base* wm_base;
    struct wl_seat* seat;
    struct wl_keyboard* keyboard;
    struct wl_pointer* pointer;
    struct wl_surface* surface;
    struct xdg_surface* xdg_surface;
    struct xdg_toplevel* xdg_toplevel;
    struct wl_callback* frame_cb;
    TermShmBuf bufs[TERM_SHM_BUFS];
    uint8_t* shm_base;
    size_t shm_size;

    struct xkb_context* xkb_ctx;
    struct xkb_keymap* xkb_keymap;
    struct xkb_state* xkb_state;

    int pty_master;
    pid_t child_pid;
    int child_started;
    int cmd_argc;
    char** cmd_argv;
    int replay_console;

    int pending_w;
    int pending_h;
    int win_w;
    int win_h;
    int cols;
    int rows;
    int last_cursor_visible;

    TermRow* primary_rows[TERM_MAX_ROWS];
    TermRow* alt_rows[TERM_MAX_ROWS];
    TermRow* scrollback[TERM_SCROLLBACK_LINES];
    int scrollback_head;
    int scrollback_count;
    int scroll_offset;
    int use_alt;

    int cur_row;
    int cur_col;
    int wrap_pending;
    int cursor_visible;
    int app_cursor_keys;
    int autowrap;
    int scroll_top;
    int scroll_bottom;

    uint32_t cur_fg;
    uint32_t cur_eff_fg;
    uint32_t cur_bg;
    uint8_t cur_attr;

    char pty_read_buf[16384];

    int saved_row;
    int saved_col;
    uint32_t saved_fg;
    uint32_t saved_bg;
    uint8_t saved_attr;

    int alt_saved_row;
    int alt_saved_col;
    uint32_t alt_saved_fg;
    uint32_t alt_saved_bg;
    uint8_t alt_saved_attr;

    int esc_state; // 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=OSC_ESC, 5=CHARSET
    int csi_priv;
    int csi_params[16];
    int csi_param_count;
    int csi_cur;

    int osc_cmd;
    int osc_in_text;
    int osc_invalid;
    char osc_buf[TERM_TITLE_MAX + 1];
    size_t osc_len;
    char win_title[TERM_TITLE_MAX + 1];

    uint32_t utf8_cp;
    int utf8_rem;

    int last_cursor_row;
    int last_cursor_col;

    int ctrl_down;
    int alt_down;
    int shift_down;
    int repeat_rate;
    int repeat_delay;
    int repeat_active;
    uint32_t repeat_key;
    char repeat_bytes[16];
    int repeat_len;
    uint64_t repeat_next_ms;

    int configured;
    int dirty;
    int running;
    int ready_printed;
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts = { 0 };
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static const uint32_t g_ansi16[16] = {
    0xFF10141AU, // black
    0xFFDC2626U, // red
    0xFF22C55EU, // green
    0xFFEAB308U, // yellow
    0xFF3B82F6U, // blue
    0xFFA855F7U, // magenta
    0xFF06B6D4U, // cyan
    0xFFCBD5E1U, // white
    0xFF64748BU, // bright black
    0xFFF87171U, // bright red
    0xFF4ADE80U, // bright green
    0xFFFACC15U, // bright yellow
    0xFF60A5FAU, // bright blue
    0xFFC084FCU, // bright magenta
    0xFF38BDF8U, // bright cyan
    0xFFF8FAFCU, // bright white
};

static uint32_t color_from_256(int idx) {
    if (idx < 0 || idx > 255) return TERM_DEFAULT_FG;
    if (idx < 16) return g_ansi16[idx];
    if (idx < 232) {
        static const uint8_t levels[6] = { 0, 95, 135, 175, 215, 255 };
        int n = idx - 16;
        uint32_t r = levels[n / 36];
        uint32_t g = levels[(n / 6) % 6];
        uint32_t b = levels[n % 6];
        return 0xFF000000U | (r << 16) | (g << 8) | b;
    }
    uint32_t v = (uint32_t)(8 + (idx - 232) * 10);
    return 0xFF000000U | (v << 16) | (v << 8) | v;
}

static inline TermRow* active_row(WlTermApp* app, int r) {
    return app->use_alt ? app->alt_rows[r] : app->primary_rows[r];
}

static inline TermCell blank_cell(const WlTermApp* app) {
    return (TermCell){
        .cp = ' ',
        .fg = app->cur_fg,
        .bg = app->cur_bg,
        .attr = 0,
    };
}

static inline void term_row_reset(TermRow* row, uint32_t fg, uint32_t bg) {
    row->used_cols = 0U;
    row->blank_fg = fg;
    row->blank_bg = bg;
}

static void term_row_materialize(TermRow* row, int upto_col) {
    if (upto_col > TERM_MAX_COLS) upto_col = TERM_MAX_COLS;
    if ((int)row->used_cols >= upto_col) return;
    TermCell blank = {
        .cp = ' ',
        .fg = row->blank_fg,
        .bg = row->blank_bg,
        .attr = 0,
    };
    for (int c = (int)row->used_cols; c < upto_col; c++) {
        row->cells[c] = blank;
    }
    row->used_cols = (uint16_t)upto_col;
}

static inline int buf_row_is_dirty(const TermShmBuf* buf, int vr) {
    if (vr < 64) {
        return (int)((buf->dirty_lo >> (unsigned)vr) & 1ULL);
    }
    return (int)((buf->dirty_hi >> (unsigned)(vr - 64)) & 1ULL);
}

static inline void buf_row_set_dirty_bit(TermShmBuf* buf, int vr) {
    if (vr < 64) {
        buf->dirty_lo |= (1ULL << (unsigned)vr);
    } else {
        buf->dirty_hi |= (1ULL << (unsigned)(vr - 64));
    }
}

static void mark_dirty_span(WlTermApp* app, int r, int c0, int c1) {
    int vr = app->use_alt ? r : (r + app->scroll_offset);
    if (vr < 0 || vr >= app->rows) return;
    if (c0 < 0) c0 = 0;
    if (c1 > app->cols) c1 = app->cols;
    if (c0 >= c1) return;
    for (int b = 0; b < TERM_SHM_BUFS; b++) {
        TermShmBuf* buf = &app->bufs[b];
        if (!buf_row_is_dirty(buf, vr)) {
            buf_row_set_dirty_bit(buf, vr);
            buf->dirty_col_min[vr] = (uint16_t)c0;
            buf->dirty_col_max[vr] = (uint16_t)c1;
        } else {
            if ((uint16_t)c0 < buf->dirty_col_min[vr]) {
                buf->dirty_col_min[vr] = (uint16_t)c0;
            }
            if ((uint16_t)c1 > buf->dirty_col_max[vr]) {
                buf->dirty_col_max[vr] = (uint16_t)c1;
            }
        }
    }
    app->dirty = 1;
}

static void mark_dirty_row(WlTermApp* app, int r) {
    mark_dirty_span(app, r, 0, app->cols);
}

static void mark_all_dirty(WlTermApp* app) {
    uint64_t lo = (app->rows >= 64) ? ~0ULL
        : ((app->rows > 0) ? ((1ULL << (unsigned)app->rows) - 1ULL) : 0ULL);
    uint64_t hi = (app->rows > 64)
        ? ((1ULL << (unsigned)(app->rows - 64)) - 1ULL) : 0ULL;
    for (int b = 0; b < TERM_SHM_BUFS; b++) {
        TermShmBuf* buf = &app->bufs[b];
        buf->dirty_lo = lo;
        buf->dirty_hi = hi;
        for (int r = 0; r < app->rows; r++) {
            buf->dirty_col_min[r] = 0U;
            buf->dirty_col_max[r] = (uint16_t)app->cols;
        }
        buf->full_dirty = 1;
    }
    app->dirty = 1;
}

static TermRow* scrollback_swap_row(WlTermApp* app, TermRow* evicted) {
    int idx = app->scrollback_head;
    TermRow* recycled = app->scrollback[idx];
    if (!recycled) {
        recycled = malloc(sizeof(TermRow));
        if (!recycled) {
            return evicted;
        }
    }
    if ((int)evicted->used_cols > app->cols) {
        evicted->used_cols = (uint16_t)app->cols;
    }
    app->scrollback[idx] = evicted;
    app->scrollback_head = (idx + 1) % TERM_SCROLLBACK_LINES;
    if (app->scrollback_count < TERM_SCROLLBACK_LINES) {
        app->scrollback_count++;
    }
    if (app->scroll_offset > 0) {
        if (app->scroll_offset < app->scrollback_count) {
            app->scroll_offset++;
        } else {
            mark_all_dirty(app);
        }
    }
    return recycled;
}

static void scrollback_clear(WlTermApp* app) {
    app->scrollback_head = 0;
    app->scrollback_count = 0;
    if (app->scroll_offset != 0) {
        app->scroll_offset = 0;
        mark_all_dirty(app);
    }
}

static void term_free_rows(WlTermApp* app) {
    for (int i = 0; i < TERM_MAX_ROWS; i++) {
        free(app->primary_rows[i]);
        app->primary_rows[i] = NULL;
        free(app->alt_rows[i]);
        app->alt_rows[i] = NULL;
    }
    for (int i = 0; i < TERM_SCROLLBACK_LINES; i++) {
        free(app->scrollback[i]);
        app->scrollback[i] = NULL;
    }
    app->scrollback_head = 0;
    app->scrollback_count = 0;
    app->scroll_offset = 0;
}

static int term_init_rows(WlTermApp* app) {
    for (int i = 0; i < TERM_MAX_ROWS; i++) {
        app->primary_rows[i] = malloc(sizeof(TermRow));
        app->alt_rows[i] = malloc(sizeof(TermRow));
        if (!app->primary_rows[i] || !app->alt_rows[i]) {
            term_free_rows(app);
            return -1;
        }
        term_row_reset(app->primary_rows[i], TERM_DEFAULT_FG, TERM_DEFAULT_BG);
        term_row_reset(app->alt_rows[i], TERM_DEFAULT_FG, TERM_DEFAULT_BG);
    }
    return 0;
}

static void term_scroll_view(WlTermApp* app, int delta) {
    if (app->use_alt || app->scrollback_count <= 0) return;
    int next = app->scroll_offset + delta;
    if (next < 0) next = 0;
    if (next > app->scrollback_count) next = app->scrollback_count;
    if (next != app->scroll_offset) {
        app->scroll_offset = next;
        mark_all_dirty(app);
    }
}

static void term_snap_to_bottom(WlTermApp* app) {
    if (app->scroll_offset != 0) {
        app->scroll_offset = 0;
        mark_all_dirty(app);
    }
}

static const TermRow* viewport_row(const WlTermApp* app, int r) {
    if (app->use_alt) {
        return app->alt_rows[r];
    }
    int off = app->scroll_offset;
    if (off > app->scrollback_count) off = app->scrollback_count;
    int vrow = r - off;
    if (vrow < 0) {
        int back = -vrow;
        int idx = (app->scrollback_head + TERM_SCROLLBACK_LINES - back)
            % TERM_SCROLLBACK_LINES;
        if (app->scrollback[idx] != NULL) {
            return app->scrollback[idx];
        }
        return app->primary_rows[0];
    }
    return app->primary_rows[vrow];
}

static void clear_cell_range(WlTermApp* app, int r, int c0, int c1) {
    if (r < 0 || r >= app->rows) return;
    if (c0 < 0) c0 = 0;
    if (c1 > app->cols) c1 = app->cols;
    if (c0 >= c1) return;
    TermRow* row = active_row(app, r);
    if (c0 == 0 && c1 >= app->cols) {
        term_row_reset(row, app->cur_fg, app->cur_bg);
        mark_dirty_row(app, r);
        return;
    }
    if (c1 >= app->cols && app->cur_bg == row->blank_bg
        && app->cur_fg == row->blank_fg) {
        if ((int)row->used_cols > c0) {
            row->used_cols = (uint16_t)c0;
        }
        mark_dirty_span(app, r, c0, app->cols);
        return;
    }
    if (c0 > (int)row->used_cols) {
        term_row_materialize(row, c0);
    }
    TermCell blank = blank_cell(app);
    for (int c = c0; c < c1; c++) row->cells[c] = blank;
    if (c1 > (int)row->used_cols) {
        row->used_cols = (uint16_t)c1;
    }
    mark_dirty_span(app, r, c0, c1);
}

static void clear_all_rows(TermRow* rows[TERM_MAX_ROWS]) {
    for (int r = 0; r < TERM_MAX_ROWS; r++) {
        term_row_reset(rows[r], TERM_DEFAULT_FG, TERM_DEFAULT_BG);
    }
}

static void scroll_region_up(WlTermApp* app, int top, int bot, int count) {
    if (top < 0) top = 0;
    if (bot >= app->rows) bot = app->rows - 1;
    if (top > bot || count <= 0) return;
    int height = bot - top + 1;
    if (count > height) count = height;

    TermRow** rows = app->use_alt ? app->alt_rows : app->primary_rows;
    TermRow* recycled[TERM_MAX_ROWS];

    if (!app->use_alt && top == 0 && bot == app->rows - 1) {
        for (int k = 0; k < count; k++) {
            recycled[k] = scrollback_swap_row(app, rows[k]);
        }
    } else {
        for (int k = 0; k < count; k++) {
            recycled[k] = rows[top + k];
        }
    }

    int keep = height - count;
    if (keep > 0) {
        memmove(&rows[top], &rows[top + count], (size_t)keep * sizeof(TermRow*));
    }
    for (int k = 0; k < count; k++) {
        TermRow* nr = recycled[k];
        term_row_reset(nr, app->cur_fg, app->cur_bg);
        rows[bot - count + 1 + k] = nr;
    }
    for (int r = top; r <= bot; r++) {
        mark_dirty_row(app, r);
    }
}

static void scroll_region_down(WlTermApp* app, int top, int bot, int count) {
    if (top < 0) top = 0;
    if (bot >= app->rows) bot = app->rows - 1;
    if (top > bot || count <= 0) return;
    int height = bot - top + 1;
    if (count > height) count = height;

    TermRow** rows = app->use_alt ? app->alt_rows : app->primary_rows;
    TermRow* recycled[TERM_MAX_ROWS];
    for (int k = 0; k < count; k++) {
        recycled[k] = rows[bot - count + 1 + k];
    }
    int keep = height - count;
    if (keep > 0) {
        memmove(&rows[top + count], &rows[top], (size_t)keep * sizeof(TermRow*));
    }
    for (int k = 0; k < count; k++) {
        TermRow* nr = recycled[k];
        term_row_reset(nr, app->cur_fg, app->cur_bg);
        rows[top + k] = nr;
    }
    for (int r = top; r <= bot; r++) {
        mark_dirty_row(app, r);
    }
}

static void term_lf(WlTermApp* app) {
    app->wrap_pending = 0;
    if (app->cur_row == app->scroll_bottom) {
        scroll_region_up(app, app->scroll_top, app->scroll_bottom, 1);
    } else if (app->cur_row < app->rows - 1) {
        app->cur_row++;
    }
}

static void term_ri(WlTermApp* app) {
    app->wrap_pending = 0;
    if (app->cur_row == app->scroll_top) {
        scroll_region_down(app, app->scroll_top, app->scroll_bottom, 1);
    } else if (app->cur_row > 0) {
        app->cur_row--;
    }
}

static void term_save_cursor(WlTermApp* app) {
    app->saved_row = app->cur_row;
    app->saved_col = app->cur_col;
    app->saved_fg = app->cur_fg;
    app->saved_bg = app->cur_bg;
    app->saved_attr = app->cur_attr;
}

static uint32_t compute_effective_fg(uint32_t fg, uint8_t attr) {
    if ((attr & ATTR_BOLD) != 0U) {
        for (int i = 0; i < 8; i++) {
            if (fg == g_ansi16[i]) {
                return g_ansi16[i + 8];
            }
        }
    } else if ((attr & ATTR_DIM) != 0U && fg == TERM_DEFAULT_FG) {
        return g_ansi16[8];
    }
    return fg;
}

static inline void update_cur_eff_fg(WlTermApp* app) {
    app->cur_eff_fg = compute_effective_fg(app->cur_fg, app->cur_attr);
}

static void term_restore_cursor(WlTermApp* app) {
    app->cur_row = app->saved_row < app->rows ? app->saved_row : app->rows - 1;
    app->cur_col = app->saved_col < app->cols ? app->saved_col : app->cols - 1;
    app->cur_fg = app->saved_fg;
    app->cur_bg = app->saved_bg;
    app->cur_attr = app->saved_attr;
    update_cur_eff_fg(app);
    app->wrap_pending = 0;
}

static void term_set_alt_screen(WlTermApp* app, int enable, int save_cur) {
    if (enable && !app->use_alt) {
        if (save_cur) {
            app->alt_saved_row = app->cur_row;
            app->alt_saved_col = app->cur_col;
            app->alt_saved_fg = app->cur_fg;
            app->alt_saved_bg = app->cur_bg;
            app->alt_saved_attr = app->cur_attr;
        }
        clear_all_rows(app->alt_rows);
        app->use_alt = 1;
        app->scroll_offset = 0;
        app->cur_row = 0;
        app->cur_col = 0;
        app->wrap_pending = 0;
        app->scroll_top = 0;
        app->scroll_bottom = app->rows - 1;
        mark_all_dirty(app);
    } else if (!enable && app->use_alt) {
        app->use_alt = 0;
        if (save_cur) {
            app->cur_row = app->alt_saved_row < app->rows
                ? app->alt_saved_row : app->rows - 1;
            app->cur_col = app->alt_saved_col < app->cols
                ? app->alt_saved_col : app->cols - 1;
            app->cur_fg = app->alt_saved_fg;
            app->cur_bg = app->alt_saved_bg;
            app->cur_attr = app->alt_saved_attr;
            update_cur_eff_fg(app);
        }
        app->wrap_pending = 0;
        app->scroll_top = 0;
        app->scroll_bottom = app->rows - 1;
        mark_all_dirty(app);
    }
}

static void term_reset(WlTermApp* app) {
    clear_all_rows(app->primary_rows);
    clear_all_rows(app->alt_rows);
    scrollback_clear(app);
    app->use_alt = 0;
    app->cur_row = 0;
    app->cur_col = 0;
    app->wrap_pending = 0;
    app->cursor_visible = 1;
    app->app_cursor_keys = 0;
    app->autowrap = 1;
    app->scroll_top = 0;
    app->scroll_bottom = app->rows > 0 ? app->rows - 1 : 0;
    app->cur_fg = TERM_DEFAULT_FG;
    app->cur_bg = TERM_DEFAULT_BG;
    app->cur_attr = 0;
    update_cur_eff_fg(app);
    app->esc_state = 0;
    app->osc_cmd = -1;
    app->osc_in_text = 0;
    app->osc_invalid = 0;
    app->osc_len = 0;
    app->osc_buf[0] = '\0';
    app->utf8_rem = 0;
    mark_all_dirty(app);
}

static void apply_sgr(WlTermApp* app) {
    if (app->csi_param_count == 0) {
        app->cur_fg = TERM_DEFAULT_FG;
        app->cur_bg = TERM_DEFAULT_BG;
        app->cur_attr = 0;
        update_cur_eff_fg(app);
        return;
    }
    for (int i = 0; i < app->csi_param_count; i++) {
        int p = app->csi_params[i];
        if (p == 0) {
            app->cur_fg = TERM_DEFAULT_FG;
            app->cur_bg = TERM_DEFAULT_BG;
            app->cur_attr = 0;
        } else if (p == 1) {
            app->cur_attr |= ATTR_BOLD;
        } else if (p == 2) {
            app->cur_attr |= ATTR_DIM;
        } else if (p == 4) {
            app->cur_attr |= ATTR_UNDERLINE;
        } else if (p == 7) {
            app->cur_attr |= ATTR_REVERSE;
        } else if (p == 22) {
            app->cur_attr &= (uint8_t)~(ATTR_BOLD | ATTR_DIM);
        } else if (p == 24) {
            app->cur_attr &= (uint8_t)~ATTR_UNDERLINE;
        } else if (p == 27) {
            app->cur_attr &= (uint8_t)~ATTR_REVERSE;
        } else if (p >= 30 && p <= 37) {
            app->cur_fg = g_ansi16[p - 30];
        } else if (p == 38 && i + 1 < app->csi_param_count) {
            int mode = app->csi_params[i + 1];
            if (mode == 5 && i + 2 < app->csi_param_count) {
                app->cur_fg = color_from_256(app->csi_params[i + 2]);
                i += 2;
            } else if (mode == 2 && i + 4 < app->csi_param_count) {
                uint32_t r = (uint32_t)(app->csi_params[i + 2] & 0xFF);
                uint32_t g = (uint32_t)(app->csi_params[i + 3] & 0xFF);
                uint32_t b = (uint32_t)(app->csi_params[i + 4] & 0xFF);
                app->cur_fg = 0xFF000000U | (r << 16) | (g << 8) | b;
                i += 4;
            }
        } else if (p == 39) {
            app->cur_fg = TERM_DEFAULT_FG;
        } else if (p >= 40 && p <= 47) {
            app->cur_bg = g_ansi16[p - 40];
        } else if (p == 48 && i + 1 < app->csi_param_count) {
            int mode = app->csi_params[i + 1];
            if (mode == 5 && i + 2 < app->csi_param_count) {
                app->cur_bg = color_from_256(app->csi_params[i + 2]);
                i += 2;
            } else if (mode == 2 && i + 4 < app->csi_param_count) {
                uint32_t r = (uint32_t)(app->csi_params[i + 2] & 0xFF);
                uint32_t g = (uint32_t)(app->csi_params[i + 3] & 0xFF);
                uint32_t b = (uint32_t)(app->csi_params[i + 4] & 0xFF);
                app->cur_bg = 0xFF000000U | (r << 16) | (g << 8) | b;
                i += 4;
            }
        } else if (p == 49) {
            app->cur_bg = TERM_DEFAULT_BG;
        } else if (p >= 90 && p <= 97) {
            app->cur_fg = g_ansi16[p - 90 + 8];
        } else if (p >= 100 && p <= 107) {
            app->cur_bg = g_ansi16[p - 100 + 8];
        }
    }
    update_cur_eff_fg(app);
}

static int csi_arg(const WlTermApp* app, int idx, int def) {
    if (idx >= app->csi_param_count || app->csi_params[idx] <= 0) return def;
    return app->csi_params[idx];
}

static void dispatch_csi(WlTermApp* app, char fin) {
    if (app->csi_priv == '?') {
        if (fin == 'h' || fin == 'l') {
            int set = (fin == 'h');
            for (int i = 0; i < app->csi_param_count; i++) {
                switch (app->csi_params[i]) {
                case 1:
                    app->app_cursor_keys = set;
                    break;
                case 7:
                    app->autowrap = set;
                    break;
                case 25:
                    app->cursor_visible = set;
                    mark_dirty_row(app, app->cur_row);
                    break;
                case 47:
                case 1047:
                    term_set_alt_screen(app, set, 0);
                    break;
                case 1049:
                    term_set_alt_screen(app, set, 1);
                    break;
                default:
                    break;
                }
            }
        }
        return;
    }
    if (app->csi_priv) return;

    int n = csi_arg(app, 0, 1);
    switch (fin) {
    case 'A':
        app->wrap_pending = 0;
        app->cur_row -= n;
        if (app->cur_row < 0) app->cur_row = 0;
        break;
    case 'B':
    case 'e':
        app->wrap_pending = 0;
        app->cur_row += n;
        if (app->cur_row >= app->rows) app->cur_row = app->rows - 1;
        break;
    case 'C':
    case 'a':
        app->wrap_pending = 0;
        app->cur_col += n;
        if (app->cur_col >= app->cols) app->cur_col = app->cols - 1;
        break;
    case 'D':
        app->wrap_pending = 0;
        app->cur_col -= n;
        if (app->cur_col < 0) app->cur_col = 0;
        break;
    case 'E':
        app->wrap_pending = 0;
        app->cur_col = 0;
        app->cur_row += n;
        if (app->cur_row >= app->rows) app->cur_row = app->rows - 1;
        break;
    case 'F':
        app->wrap_pending = 0;
        app->cur_col = 0;
        app->cur_row -= n;
        if (app->cur_row < 0) app->cur_row = 0;
        break;
    case 'G':
    case '`':
        app->wrap_pending = 0;
        app->cur_col = n - 1;
        if (app->cur_col < 0) app->cur_col = 0;
        if (app->cur_col >= app->cols) app->cur_col = app->cols - 1;
        break;
    case 'd':
        app->wrap_pending = 0;
        app->cur_row = n - 1;
        if (app->cur_row < 0) app->cur_row = 0;
        if (app->cur_row >= app->rows) app->cur_row = app->rows - 1;
        break;
    case 'H':
    case 'f': {
        int r = csi_arg(app, 0, 1) - 1;
        int c = csi_arg(app, 1, 1) - 1;
        if (r < 0) r = 0;
        if (r >= app->rows) r = app->rows - 1;
        if (c < 0) c = 0;
        if (c >= app->cols) c = app->cols - 1;
        app->cur_row = r;
        app->cur_col = c;
        app->wrap_pending = 0;
        break;
    }
    case 'J': {
        int mode = app->csi_param_count > 0 ? app->csi_params[0] : 0;
        app->wrap_pending = 0;
        if (mode == 0) {
            clear_cell_range(app, app->cur_row, app->cur_col, app->cols);
            for (int r = app->cur_row + 1; r < app->rows; r++) {
                clear_cell_range(app, r, 0, app->cols);
            }
        } else if (mode == 1) {
            for (int r = 0; r < app->cur_row; r++) {
                clear_cell_range(app, r, 0, app->cols);
            }
            clear_cell_range(app, app->cur_row, 0, app->cur_col + 1);
        } else if (mode == 2 || mode == 3) {
            for (int r = 0; r < app->rows; r++) {
                clear_cell_range(app, r, 0, app->cols);
            }
            if (mode == 3 && !app->use_alt) {
                scrollback_clear(app);
            }
        }
        break;
    }
    case 'K': {
        int mode = app->csi_param_count > 0 ? app->csi_params[0] : 0;
        app->wrap_pending = 0;
        if (mode == 0) {
            clear_cell_range(app, app->cur_row, app->cur_col, app->cols);
        } else if (mode == 1) {
            clear_cell_range(app, app->cur_row, 0, app->cur_col + 1);
        } else if (mode == 2) {
            clear_cell_range(app, app->cur_row, 0, app->cols);
        }
        break;
    }
    case 'X': {
        int c1 = app->cur_col + n;
        clear_cell_range(app, app->cur_row, app->cur_col, c1);
        break;
    }
    case 'P': {
        TermRow* row = active_row(app, app->cur_row);
        term_row_materialize(row, app->cols);
        int del = n;
        if (del > app->cols - app->cur_col) del = app->cols - app->cur_col;
        for (int c = app->cur_col; c < app->cols - del; c++) {
            row->cells[c] = row->cells[c + del];
        }
        clear_cell_range(app, app->cur_row, app->cols - del, app->cols);
        mark_dirty_span(app, app->cur_row, app->cur_col, app->cols);
        break;
    }
    case '@': {
        TermRow* row = active_row(app, app->cur_row);
        term_row_materialize(row, app->cols);
        int ins = n;
        if (ins > app->cols - app->cur_col) ins = app->cols - app->cur_col;
        for (int c = app->cols - 1; c >= app->cur_col + ins; c--) {
            row->cells[c] = row->cells[c - ins];
        }
        clear_cell_range(app, app->cur_row, app->cur_col, app->cur_col + ins);
        mark_dirty_span(app, app->cur_row, app->cur_col, app->cols);
        break;
    }
    case 'L':
        if (app->cur_row >= app->scroll_top && app->cur_row <= app->scroll_bottom) {
            scroll_region_down(app, app->cur_row, app->scroll_bottom, n);
        }
        break;
    case 'M':
        if (app->cur_row >= app->scroll_top && app->cur_row <= app->scroll_bottom) {
            scroll_region_up(app, app->cur_row, app->scroll_bottom, n);
        }
        break;
    case 'S':
        scroll_region_up(app, app->scroll_top, app->scroll_bottom, n);
        break;
    case 'T':
        scroll_region_down(app, app->scroll_top, app->scroll_bottom, n);
        break;
    case 'r': {
        int t = csi_arg(app, 0, 1) - 1;
        int b = csi_arg(app, 1, app->rows) - 1;
        if (t < 0) t = 0;
        if (b >= app->rows) b = app->rows - 1;
        if (t < b) {
            app->scroll_top = t;
            app->scroll_bottom = b;
        }
        app->cur_row = 0;
        app->cur_col = 0;
        app->wrap_pending = 0;
        break;
    }
    case 'm':
        apply_sgr(app);
        break;
    case 'n':
        if (app->pty_master >= 0 && app->csi_param_count > 0 && app->csi_params[0] == 6) {
            char reply[32];
            int rn = snprintf(reply, sizeof(reply), "\033[%d;%dR",
                              app->cur_row + 1, app->cur_col + 1);
            if (rn > 0) (void)write(app->pty_master, reply, (size_t)rn);
        }
        break;
    case 'c':
        if (app->pty_master >= 0 && (app->csi_param_count == 0 || app->csi_params[0] == 0)) {
            static const char da[] = "\033[?1;2c";
            (void)write(app->pty_master, da, sizeof(da) - 1U);
        }
        break;
    case 's':
        term_save_cursor(app);
        break;
    case 'u':
        term_restore_cursor(app);
        break;
    default:
        break;
    }
}

static void term_put_codepoint(WlTermApp* app, uint32_t cp) {
    if (app->wrap_pending && app->autowrap) {
        app->cur_col = 0;
        term_lf(app);
    }
    app->wrap_pending = 0;
    TermRow* row = active_row(app, app->cur_row);
    int col = app->cur_col;
    if (col > (int)row->used_cols) {
        term_row_materialize(row, col);
    }
    row->cells[col] = (TermCell){
        .cp = cp,
        .fg = app->cur_eff_fg,
        .bg = app->cur_bg,
        .attr = app->cur_attr,
    };
    if (col + 1 > (int)row->used_cols) {
        row->used_cols = (uint16_t)(col + 1);
    }
    mark_dirty_span(app, app->cur_row, col, col + 1);
    if (app->cur_col < app->cols - 1) {
        app->cur_col++;
    } else if (app->autowrap) {
        app->wrap_pending = 1;
    }
}

static void dispatch_osc(WlTermApp* app) {
    if (app->osc_invalid || !app->osc_in_text) return;
    if (app->osc_cmd != 0 && app->osc_cmd != 2) return;
    app->osc_buf[app->osc_len] = '\0';
    const char* title = app->osc_len > 0 ? app->osc_buf : "Silt Terminal";
    if (strcmp(app->win_title, title) == 0) return;
    snprintf(app->win_title, sizeof(app->win_title), "%s", title);
    if (app->xdg_toplevel) {
        xdg_toplevel_set_title(app->xdg_toplevel, app->win_title);
    }
}

static void term_put_byte(WlTermApp* app, uint8_t ch) {
    if (app->esc_state == 1) {
        app->esc_state = 0;
        if (ch == '[') {
            app->esc_state = 2;
            app->csi_priv = 0;
            app->csi_param_count = 0;
            app->csi_cur = -1;
        } else if (ch == ']') {
            app->esc_state = 3;
            app->osc_cmd = -1;
            app->osc_in_text = 0;
            app->osc_invalid = 0;
            app->osc_len = 0;
            app->osc_buf[0] = '\0';
        } else if (ch == '(' || ch == ')' || ch == '*' || ch == '+') {
            app->esc_state = 5;
        } else if (ch == '7') {
            term_save_cursor(app);
        } else if (ch == '8') {
            term_restore_cursor(app);
        } else if (ch == 'D') {
            term_lf(app);
        } else if (ch == 'E') {
            app->cur_col = 0;
            term_lf(app);
        } else if (ch == 'M') {
            term_ri(app);
        } else if (ch == 'c') {
            term_reset(app);
        }
        return;
    }
    if (app->esc_state == 2) {
        if (ch == '?' || ch == '>' || ch == '=') {
            app->csi_priv = (int)ch;
            return;
        }
        if (ch >= '0' && ch <= '9') {
            if (app->csi_cur < 0) app->csi_cur = 0;
            if (app->csi_cur < 10000) app->csi_cur = app->csi_cur * 10 + (int)(ch - '0');
            return;
        }
        if (ch == ';') {
            if (app->csi_param_count < 16) {
                app->csi_params[app->csi_param_count++] =
                    app->csi_cur < 0 ? 0 : app->csi_cur;
            }
            app->csi_cur = -1;
            return;
        }
        if (ch >= 0x40U && ch <= 0x7EU) {
            if ((app->csi_cur >= 0 || app->csi_param_count > 0)
                && app->csi_param_count < 16) {
                app->csi_params[app->csi_param_count++] =
                    app->csi_cur < 0 ? 0 : app->csi_cur;
            }
            app->esc_state = 0;
            dispatch_csi(app, (char)ch);
            return;
        }
        return;
    }
    if (app->esc_state == 3) {
        if (ch == '\a' || ch == 0x9CU) {
            dispatch_osc(app);
            app->esc_state = 0;
        } else if (ch == 0x1BU) {
            app->esc_state = 4;
        } else if (!app->osc_in_text) {
            if (ch == ';') {
                app->osc_in_text = 1;
            } else if (ch >= '0' && ch <= '9') {
                if (!app->osc_invalid) {
                    if (app->osc_cmd < 0) app->osc_cmd = 0;
                    if (app->osc_cmd < 10000) {
                        app->osc_cmd = app->osc_cmd * 10 + (int)(ch - '0');
                    }
                }
            } else {
                app->osc_invalid = 1;
            }
        } else if (!app->osc_invalid && (app->osc_cmd == 0 || app->osc_cmd == 2)) {
            if (ch >= 0x20U && ch <= 0x7EU && app->osc_len < TERM_TITLE_MAX) {
                app->osc_buf[app->osc_len++] = (char)ch;
            }
        }
        return;
    }
    if (app->esc_state == 4) {
        if (ch == '\\' || ch == '\a' || ch == 0x9CU) {
            dispatch_osc(app);
            app->esc_state = 0;
        } else if (ch == 0x1BU) {
            app->esc_state = 4;
        } else {
            app->esc_state = 3;
        }
        return;
    }
    if (app->esc_state == 5) {
        app->esc_state = 0;
        return;
    }

    // UTF-8 continuation bytes
    if (app->utf8_rem > 0) {
        if ((ch & 0xC0U) == 0x80U) {
            app->utf8_cp = (app->utf8_cp << 6) | (ch & 0x3FU);
            app->utf8_rem--;
            if (app->utf8_rem == 0) {
                term_put_codepoint(app, app->utf8_cp);
            }
            return;
        }
        app->utf8_rem = 0;
    }

    if (ch == 0x1BU) {
        app->esc_state = 1;
        return;
    }
    if (ch == '\r') {
        app->cur_col = 0;
        app->wrap_pending = 0;
        return;
    }
    if (ch == '\n' || ch == '\v' || ch == '\f') {
        term_lf(app);
        return;
    }
    if (ch == '\b') {
        app->wrap_pending = 0;
        if (app->cur_col > 0) app->cur_col--;
        return;
    }
    if (ch == '\t') {
        app->wrap_pending = 0;
        int next = (app->cur_col + 8) & ~7;
        app->cur_col = next < app->cols ? next : app->cols - 1;
        return;
    }
    if (ch < 32U || ch == 0x7FU) {
        return;
    }
    if (ch < 0x80U) {
        term_put_codepoint(app, (uint32_t)ch);
        return;
    }
    if ((ch & 0xE0U) == 0xC0U) {
        app->utf8_cp = ch & 0x1FU;
        app->utf8_rem = 1;
    } else if ((ch & 0xF0U) == 0xE0U) {
        app->utf8_cp = ch & 0x0FU;
        app->utf8_rem = 2;
    } else if ((ch & 0xF8U) == 0xF0U) {
        app->utf8_cp = ch & 0x07U;
        app->utf8_rem = 3;
    }
}

static void render_term(WlTermApp* app);

static void term_buffer_release(void* data, struct wl_buffer* wl_buffer) {
    (void)wl_buffer;
    TermShmBuf* buf = (TermShmBuf*)data;
    buf->busy = 0;
    WlTermApp* app = buf->app;
    if (app && app->dirty && !app->frame_cb && app->running && !g_stop) {
        render_term(app);
    }
}

static const struct wl_buffer_listener g_term_buffer_listener = {
    .release = term_buffer_release,
};

static void term_frame_done(void* data, struct wl_callback* cb, uint32_t time) {
    (void)time;
    WlTermApp* app = (WlTermApp*)data;
    if (app->frame_cb == cb) app->frame_cb = NULL;
    wl_callback_destroy(cb);
    if (app->dirty && app->running && !g_stop) {
        render_term(app);
    }
}

static const struct wl_callback_listener g_term_frame_listener = {
    .done = term_frame_done,
};

static TermShmBuf* acquire_term_buffer(WlTermApp* app) {
    for (int i = 0; i < TERM_SHM_BUFS; i++) {
        if (app->bufs[i].buffer && !app->bufs[i].busy) {
            return &app->bufs[i];
        }
    }
    return NULL;
}

static inline void fill_u32_span(uint32_t* dst, int count, uint32_t color) {
    int i = 0;
    if (count >= 2 && (((uintptr_t)dst & 7U) == 0U)) {
        uint64_t pair = ((uint64_t)color << 32) | (uint64_t)color;
        uint64_t* d64 = (uint64_t*)dst;
        int pairs = count / 2;
        for (int p = 0; p < pairs; p++) {
            d64[p] = pair;
        }
        i = pairs * 2;
    }
    for (; i < count; i++) {
        dst[i] = color;
    }
}

static inline void fill_cell_solid(uint32_t* dst, size_t stride, uint32_t bg) {
    uint64_t pair = ((uint64_t)bg << 32) | (uint64_t)bg;
    if (((uintptr_t)dst & 7U) == 0U && (stride & 1U) == 0U) {
        for (int py = 0; py < CELL_H; py++) {
            uint64_t* d64 = (uint64_t*)dst;
            d64[0] = pair;
            d64[1] = pair;
            d64[2] = pair;
            d64[3] = pair;
            dst += stride;
        }
    } else {
        for (int py = 0; py < CELL_H; py++) {
            dst[0] = bg; dst[1] = bg; dst[2] = bg; dst[3] = bg;
            dst[4] = bg; dst[5] = bg; dst[6] = bg; dst[7] = bg;
            dst += stride;
        }
    }
}

static void emit_damage_rect(WlTermApp* app, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (app->compositor_ver >= 4U) {
        wl_surface_damage_buffer(app->surface, x, y, w, h);
    } else {
        wl_surface_damage(app->surface, x, y, w, h);
    }
}

static void render_term(WlTermApp* app) {
    if (!app->configured || !app->shm_base) return;
    int cursor_shown = app->cursor_visible && (app->use_alt || app->scroll_offset == 0);
    if (app->last_cursor_row != app->cur_row || app->last_cursor_col != app->cur_col
        || app->last_cursor_visible != cursor_shown) {
        mark_dirty_span(app, app->last_cursor_row,
                        app->last_cursor_col, app->last_cursor_col + 1);
        mark_dirty_span(app, app->cur_row,
                        app->cur_col, app->cur_col + 1);
        app->last_cursor_row = app->cur_row;
        app->last_cursor_col = app->cur_col;
        app->last_cursor_visible = cursor_shown;
    }
    if (!app->dirty) return;
    if (app->frame_cb != NULL) return;

    TermShmBuf* buf = acquire_term_buffer(app);
    if (!buf) return;
    app->dirty = 0;

    int full_dmg = buf->full_dirty;
    buf->full_dirty = 0;
    uint64_t dirty_lo = buf->dirty_lo;
    uint64_t dirty_hi = buf->dirty_hi;
    buf->dirty_lo = 0ULL;
    buf->dirty_hi = 0ULL;

    if (!full_dmg && dirty_lo == 0ULL && dirty_hi == 0ULL) {
        return;
    }

    const size_t stride = (size_t)app->win_w;
    int used_w = app->cols * CELL_W;

    int dmg_rects_x[TERM_MAX_ROWS];
    int dmg_rects_y[TERM_MAX_ROWS];
    int dmg_rects_w[TERM_MAX_ROWS];
    int dmg_rects_h[TERM_MAX_ROWS];
    int dmg_count = 0;

    for (int r = 0; r < app->rows; r++) {
        int is_dirty = full_dmg;
        if (!is_dirty) {
            is_dirty = (r < 64)
                ? (int)((dirty_lo >> (unsigned)r) & 1ULL)
                : (int)((dirty_hi >> (unsigned)(r - 64)) & 1ULL);
        }
        if (!is_dirty) continue;

        int c_start = full_dmg ? 0 : (int)buf->dirty_col_min[r];
        int c_end = full_dmg ? app->cols : (int)buf->dirty_col_max[r];
        if (c_start < 0) c_start = 0;
        if (c_end > app->cols) c_end = app->cols;
        if (c_start >= c_end) continue;

        const TermRow* row = viewport_row(app, r);
        uint32_t* row_base = buf->pixels + (size_t)(r * CELL_H) * stride;
        int row_used = (int)row->used_cols;
        if (row_used > app->cols) row_used = app->cols;
        int cell_end = c_end < row_used ? c_end : row_used;

        for (int c = c_start; c < cell_end; c++) {
            const TermCell* cell = &row->cells[c];
            uint32_t cell_fg = cell->fg;
            uint32_t cell_bg = cell->bg;
            if (cell->attr & ATTR_REVERSE) {
                uint32_t tmp = cell_fg;
                cell_fg = cell_bg;
                cell_bg = tmp;
            }
            if (cursor_shown && r == app->cur_row && c == app->cur_col) {
                cell_bg = TERM_CURSOR_BG;
                cell_fg = TERM_DEFAULT_BG;
            }
            uint32_t* dst = row_base + (size_t)(c * CELL_W);
            if (cell->cp == ' ' && (cell->attr & ATTR_UNDERLINE) == 0U) {
                fill_cell_solid(dst, stride, cell_bg);
                continue;
            }
            uint8_t scratch[CELL_H];
            const uint8_t* glyph = font8x16_lookup(cell->cp, scratch);
            uint32_t* p = dst;
            for (int py = 0; py < CELL_H; py++) {
                uint8_t bits = glyph[py];
                if (bits == 0U) {
                    p[0] = cell_bg; p[1] = cell_bg; p[2] = cell_bg; p[3] = cell_bg;
                    p[4] = cell_bg; p[5] = cell_bg; p[6] = cell_bg; p[7] = cell_bg;
                } else {
                    p[0] = (bits & 0x80U) ? cell_fg : cell_bg;
                    p[1] = (bits & 0x40U) ? cell_fg : cell_bg;
                    p[2] = (bits & 0x20U) ? cell_fg : cell_bg;
                    p[3] = (bits & 0x10U) ? cell_fg : cell_bg;
                    p[4] = (bits & 0x08U) ? cell_fg : cell_bg;
                    p[5] = (bits & 0x04U) ? cell_fg : cell_bg;
                    p[6] = (bits & 0x02U) ? cell_fg : cell_bg;
                    p[7] = (bits & 0x01U) ? cell_fg : cell_bg;
                }
                p += stride;
            }
            if ((cell->attr & ATTR_UNDERLINE) != 0U) {
                uint32_t* ul = dst + (size_t)(CELL_H - 2) * stride;
                ul[0] = cell_fg; ul[1] = cell_fg; ul[2] = cell_fg; ul[3] = cell_fg;
                ul[4] = cell_fg; ul[5] = cell_fg; ul[6] = cell_fg; ul[7] = cell_fg;
            }
        }

        int blank_start = c_start > row_used ? c_start : row_used;
        if (blank_start < c_end) {
            int span_px = (c_end - blank_start) * CELL_W;
            uint32_t* bdst = row_base + (size_t)(blank_start * CELL_W);
            uint32_t bcol = row->blank_bg;
            for (int py = 0; py < CELL_H; py++) {
                fill_u32_span(bdst, span_px, bcol);
                bdst += stride;
            }
            if (cursor_shown && r == app->cur_row
                && app->cur_col >= blank_start && app->cur_col < c_end) {
                fill_cell_solid(row_base + (size_t)(app->cur_col * CELL_W),
                                stride, TERM_CURSOR_BG);
            }
        }

        if (full_dmg && used_w < app->win_w) {
            int pad_w = app->win_w - used_w;
            uint32_t* pdst = row_base + (size_t)used_w;
            for (int py = 0; py < CELL_H; py++) {
                fill_u32_span(pdst, pad_w, TERM_DEFAULT_BG);
                pdst += stride;
            }
        }

        if (!full_dmg) {
            int rx = c_start * CELL_W;
            int rw = (c_end - c_start) * CELL_W;
            int ry = r * CELL_H;
            if (dmg_count > 0
                && dmg_rects_y[dmg_count - 1] + dmg_rects_h[dmg_count - 1] == ry
                && dmg_rects_x[dmg_count - 1] == rx
                && dmg_rects_w[dmg_count - 1] == rw) {
                dmg_rects_h[dmg_count - 1] += CELL_H;
            } else if (dmg_count < TERM_MAX_ROWS) {
                dmg_rects_x[dmg_count] = rx;
                dmg_rects_y[dmg_count] = ry;
                dmg_rects_w[dmg_count] = rw;
                dmg_rects_h[dmg_count] = CELL_H;
                dmg_count++;
            }
        }
    }

    int used_h = app->rows * CELL_H;
    if (used_h < app->win_h && full_dmg) {
        for (int py = used_h; py < app->win_h; py++) {
            fill_u32_span(buf->pixels + (size_t)py * stride,
                          app->win_w, TERM_DEFAULT_BG);
        }
    }

    buf->busy = 1;
    app->frame_cb = wl_surface_frame(app->surface);
    wl_callback_add_listener(app->frame_cb, &g_term_frame_listener, app);
    wl_surface_attach(app->surface, buf->buffer, 0, 0);
    if (full_dmg || dmg_count == 0) {
        emit_damage_rect(app, 0, 0, app->win_w, app->win_h);
    } else {
        for (int i = 0; i < dmg_count; i++) {
            emit_damage_rect(app, dmg_rects_x[i], dmg_rects_y[i],
                             dmg_rects_w[i], dmg_rects_h[i]);
        }
    }
    wl_surface_commit(app->surface);
    if (!app->ready_printed) {
        app->ready_printed = 1;
        if (!app->replay_console) {
            printf("WL_TERM_READY: %dx%d\n", app->win_w, app->win_h);
            fflush(stdout);
        }
    }
}

static int resize_shm_buffer(WlTermApp* app, int w, int h) {
    if (w < CELL_W) w = CELL_W;
    if (h < CELL_H) h = CELL_H;
    if (w > TERM_MAX_COLS * CELL_W) w = TERM_MAX_COLS * CELL_W;
    if (h > TERM_MAX_ROWS * CELL_H) h = TERM_MAX_ROWS * CELL_H;
    int cols = w / CELL_W;
    int rows = h / CELL_H;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;

    if (app->bufs[0].buffer && app->win_w == w && app->win_h == h) return 0;

    if (app->frame_cb) {
        wl_callback_destroy(app->frame_cb);
        app->frame_cb = NULL;
    }
    for (int i = 0; i < TERM_SHM_BUFS; i++) {
        if (app->bufs[i].buffer) {
            wl_buffer_destroy(app->bufs[i].buffer);
            app->bufs[i].buffer = NULL;
        }
        app->bufs[i].pixels = NULL;
        app->bufs[i].busy = 0;
    }
    if (app->shm_base && app->shm_base != MAP_FAILED) {
        munmap(app->shm_base, app->shm_size);
        app->shm_base = NULL;
        app->shm_size = 0;
    }

    size_t frame_bytes = (size_t)w * (size_t)h * 4U;
    if (frame_bytes == 0 || frame_bytes > (size_t)INT32_MAX / TERM_SHM_BUFS) {
        return -1;
    }
    size_t total_bytes = frame_bytes * (size_t)TERM_SHM_BUFS;

    int fd = memfd_create("wl-term", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)total_bytes) < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    uint8_t* base = mmap(NULL, total_bytes, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        close(fd);
        return -1;
    }
    uint32_t* px_all = (uint32_t*)base;
    for (size_t i = 0; i < total_bytes / 4U; i++) {
        px_all[i] = TERM_DEFAULT_BG;
    }

    struct wl_shm_pool* pool = wl_shm_create_pool(
        app->shm, fd, (int32_t)total_bytes);
    close(fd);
    if (!pool) {
        munmap(base, total_bytes);
        return -1;
    }

    for (int i = 0; i < TERM_SHM_BUFS; i++) {
        size_t off = (size_t)i * frame_bytes;
        app->bufs[i].app = app;
        app->bufs[i].pixels = (uint32_t*)(base + off);
        app->bufs[i].busy = 0;
        app->bufs[i].full_dirty = 1;
        app->bufs[i].buffer = wl_shm_pool_create_buffer(
            pool, (int32_t)off, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
        if (!app->bufs[i].buffer) {
            wl_shm_pool_destroy(pool);
            for (int j = 0; j < i; j++) {
                wl_buffer_destroy(app->bufs[j].buffer);
                app->bufs[j].buffer = NULL;
                app->bufs[j].pixels = NULL;
            }
            munmap(base, total_bytes);
            return -1;
        }
        wl_buffer_add_listener(app->bufs[i].buffer, &g_term_buffer_listener,
                               &app->bufs[i]);
    }
    wl_shm_pool_destroy(pool);

    app->shm_base = base;
    app->shm_size = total_bytes;
    app->win_w = w;
    app->win_h = h;
    app->cols = cols;
    app->rows = rows;
    app->scroll_top = 0;
    app->scroll_bottom = rows - 1;
    if (app->cur_row >= rows) app->cur_row = rows - 1;
    if (app->cur_col >= cols) app->cur_col = cols - 1;
    mark_all_dirty(app);
    return 0;
}

static void replay_kernel_console(WlTermApp* app) {
    NevaStartupHandleV1 rec;
    if (neva_startup_find("console", &rec) != NEVA_STATUS_OK || !rec.handle) {
        return;
    }
    char buf[4096];
    uint64_t off = 0;
    for (int pass = 0; pass < 64; pass++) {
        int64_t n = (int64_t)sys_rpc5(
            rec.handle, CONSOLE_RPC_READ_OUTPUT,
            (uint64_t)(uintptr_t)buf, sizeof(buf), off);
        if (n <= 0) break;
        off += (uint64_t)n;
        for (int64_t i = 0; i < n; i++) {
            term_put_byte(app, (uint8_t)buf[i]);
        }
        if ((size_t)n < sizeof(buf)) break;
    }
}

static int start_pty_child(WlTermApp* app) {
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (master < 0) {
        perror("wl-term: posix_openpt");
        return -1;
    }
    int fd_fl = fcntl(master, F_GETFD, 0);
    if (fd_fl >= 0) (void)fcntl(master, F_SETFD, fd_fl | FD_CLOEXEC);
    if (grantpt(master) != 0 || unlockpt(master) != 0) {
        perror("wl-term: grantpt/unlockpt");
        close(master);
        return -1;
    }
    char slave_name[64];
    if (ptsname_r(master, slave_name, sizeof(slave_name)) != 0) {
        perror("wl-term: ptsname_r");
        close(master);
        return -1;
    }
    struct winsize ws = {
        .ws_row = (unsigned short)app->rows,
        .ws_col = (unsigned short)app->cols,
        .ws_xpixel = (unsigned short)app->win_w,
        .ws_ypixel = (unsigned short)app->win_h,
    };
    (void)ioctl(master, TIOCSWINSZ, &ws);
    int fl = fcntl(master, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(master, F_SETFL, fl | O_NONBLOCK);

    pid_t pid = fork();
    if (pid < 0) {
        perror("wl-term: fork");
        close(master);
        return -1;
    }
    if (pid == 0) {
        close(master);
        setsid();
        int slave = open(slave_name, O_RDWR);
        if (slave < 0) _exit(127);
        (void)ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 3 || max_fd > 1024) max_fd = 1024;
        for (int fd = STDERR_FILENO + 1; fd < (int)max_fd; fd++) {
            close(fd);
        }
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("LANG", "C.UTF-8", 1);
        setenv("LC_ALL", "C.UTF-8", 1);
        if (app->cmd_argc > 0) {
            execvp(app->cmd_argv[0], app->cmd_argv);
        } else {
            char* const sh_argv[] = { "/bin/sh", NULL };
            execv("/bin/sh", sh_argv);
        }
        _exit(127);
    }

    app->pty_master = master;
    app->child_pid = pid;
    app->child_started = 1;
    return 0;
}

static int translate_key(const WlTermApp* app, uint32_t key,
                         char out[16]) {
    if (!app->xkb_state) return 0;
    xkb_keycode_t kc = (xkb_keycode_t)(key + 8U);
    xkb_keysym_t sym = xkb_state_key_get_one_sym(app->xkb_state, kc);

    int mod = 1;
    if (app->shift_down) mod += 1;
    if (app->alt_down) mod += 2;
    if (app->ctrl_down) mod += 4;

    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        if (app->alt_down) { out[0] = 0x1B; out[1] = '\r'; return 2; }
        out[0] = '\r';
        return 1;
    }
    if (sym == XKB_KEY_BackSpace) {
        if (app->alt_down) { out[0] = 0x1B; out[1] = 0x7F; return 2; }
        out[0] = 0x7F;
        return 1;
    }
    if (sym == XKB_KEY_ISO_Left_Tab) {
        memcpy(out, "\033[Z", 3);
        return 3;
    }
    if (sym == XKB_KEY_Tab) {
        out[0] = '\t';
        return 1;
    }
    if (sym == XKB_KEY_Escape) {
        out[0] = 0x1B;
        return 1;
    }

    char dir = 0;
    if (sym == XKB_KEY_Up) dir = 'A';
    else if (sym == XKB_KEY_Down) dir = 'B';
    else if (sym == XKB_KEY_Right) dir = 'C';
    else if (sym == XKB_KEY_Left) dir = 'D';
    else if (sym == XKB_KEY_Home) dir = 'H';
    else if (sym == XKB_KEY_End) dir = 'F';
    if (dir) {
        if (mod > 1) {
            return snprintf(out, 16, "\033[1;%d%c", mod, dir);
        }
        out[0] = 0x1B;
        out[1] = (app->app_cursor_keys && (dir >= 'A' && dir <= 'D')) ? 'O' : '[';
        out[2] = dir;
        return 3;
    }

    int tilde = 0;
    if (sym == XKB_KEY_Insert) tilde = 2;
    else if (sym == XKB_KEY_Delete) tilde = 3;
    else if (sym == XKB_KEY_Page_Up) tilde = 5;
    else if (sym == XKB_KEY_Page_Down) tilde = 6;
    else if (sym == XKB_KEY_F5) tilde = 15;
    else if (sym == XKB_KEY_F6) tilde = 17;
    else if (sym == XKB_KEY_F7) tilde = 18;
    else if (sym == XKB_KEY_F8) tilde = 19;
    else if (sym == XKB_KEY_F9) tilde = 20;
    else if (sym == XKB_KEY_F10) tilde = 21;
    else if (sym == XKB_KEY_F11) tilde = 23;
    else if (sym == XKB_KEY_F12) tilde = 24;
    if (tilde) {
        if (mod > 1) return snprintf(out, 16, "\033[%d;%d~", tilde, mod);
        return snprintf(out, 16, "\033[%d~", tilde);
    }

    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F4) {
        char fch = (char)('P' + (sym - XKB_KEY_F1));
        if (mod > 1) return snprintf(out, 16, "\033[1;%d%c", mod, fch);
        return snprintf(out, 16, "\033O%c", fch);
    }

    if (app->ctrl_down) {
        if (sym == XKB_KEY_space || sym == XKB_KEY_2 || sym == XKB_KEY_at) {
            out[0] = 0;
            return 1;
        }
        if (sym >= 'a' && sym <= 'z') {
            out[0] = (char)(sym - 'a' + 1);
            return 1;
        }
        if (sym >= 'A' && sym <= 'Z') {
            out[0] = (char)(sym - 'A' + 1);
            return 1;
        }
        if (sym == '[' || sym == '3') { out[0] = 0x1B; return 1; }
        if (sym == '\\' || sym == '4') { out[0] = 0x1C; return 1; }
        if (sym == ']' || sym == '5') { out[0] = 0x1D; return 1; }
        if (sym == '^' || sym == '6') { out[0] = 0x1E; return 1; }
        if (sym == '_' || sym == '7' || sym == '/') { out[0] = 0x1F; return 1; }
    }

    char utf[12];
    int n = xkb_state_key_get_utf8(app->xkb_state, kc, utf, sizeof(utf));
    if (n > 0 && n <= 12) {
        int pos = 0;
        if (app->alt_down) out[pos++] = 0x1B;
        memcpy(out + pos, utf, (size_t)n);
        return pos + n;
    }
    return 0;
}

static void kbd_keymap(void* data, struct wl_keyboard* kbd, uint32_t format,
                       int32_t fd, uint32_t size) {
    (void)kbd;
    WlTermApp* app = (WlTermApp*)data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1
        || size == 0 || size > TERM_MAX_KEYMAP_SIZE) {
        close(fd);
        return;
    }
    char* map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;

    size_t parse_len = (size_t)size;
    while (parse_len > 0 && map[parse_len - 1U] == '\0') {
        parse_len--;
    }

    struct xkb_keymap* new_keymap = NULL;
    if (parse_len > 0) {
        new_keymap = xkb_keymap_new_from_buffer(
            app->xkb_ctx, map, parse_len, XKB_KEYMAP_FORMAT_TEXT_V1,
            XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    munmap(map, size);
    if (!new_keymap) return;

    struct xkb_state* new_state = xkb_state_new(new_keymap);
    if (!new_state) {
        xkb_keymap_unref(new_keymap);
        return;
    }
    if (app->xkb_state) xkb_state_unref(app->xkb_state);
    if (app->xkb_keymap) xkb_keymap_unref(app->xkb_keymap);
    app->xkb_keymap = new_keymap;
    app->xkb_state = new_state;
}

static void kbd_enter(void* data, struct wl_keyboard* kbd, uint32_t serial,
                      struct wl_surface* surf, struct wl_array* keys) {
    (void)data; (void)kbd; (void)serial; (void)surf; (void)keys;
}

static void kbd_leave(void* data, struct wl_keyboard* kbd, uint32_t serial,
                      struct wl_surface* surf) {
    (void)kbd; (void)serial; (void)surf;
    WlTermApp* app = (WlTermApp*)data;
    app->repeat_active = 0;
    app->ctrl_down = 0;
    app->alt_down = 0;
    app->shift_down = 0;
}

static void kbd_key(void* data, struct wl_keyboard* kbd, uint32_t serial,
                    uint32_t time, uint32_t key, uint32_t state) {
    (void)kbd; (void)serial; (void)time;
    WlTermApp* app = (WlTermApp*)data;
    if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (app->repeat_active && app->repeat_key == key) {
            app->repeat_active = 0;
        }
        return;
    }
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;

    if (!app->use_alt && app->shift_down) {
        xkb_keysym_t sym = XKB_KEY_NoSymbol;
        if (app->xkb_state) {
            sym = xkb_state_key_get_one_sym(
                app->xkb_state, (xkb_keycode_t)(key + 8U));
        }
        int page = app->rows > 1 ? (app->rows - 1) : 1;
        if (sym == XKB_KEY_Page_Up || sym == XKB_KEY_KP_Page_Up
            || key == 104U) {
            term_scroll_view(app, page);
            return;
        }
        if (sym == XKB_KEY_Page_Down || sym == XKB_KEY_KP_Page_Down
            || key == 109U) {
            term_scroll_view(app, -page);
            return;
        }
    }

    char buf[16];
    int n = translate_key(app, key, buf);
    if (n > 0 && app->pty_master >= 0) {
        term_snap_to_bottom(app);
        (void)write(app->pty_master, buf, (size_t)n);
        if (app->repeat_rate > 0) {
            app->repeat_active = 1;
            app->repeat_key = key;
            app->repeat_len = n;
            memcpy(app->repeat_bytes, buf, (size_t)n);
            app->repeat_next_ms = now_ms() + (uint64_t)app->repeat_delay;
        }
    }
}

static void kbd_modifiers(void* data, struct wl_keyboard* kbd, uint32_t serial,
                          uint32_t dep, uint32_t lat, uint32_t lock,
                          uint32_t group) {
    (void)kbd; (void)serial;
    WlTermApp* app = (WlTermApp*)data;
    if (!app->xkb_state) return;
    xkb_state_update_mask(app->xkb_state, dep, lat, lock, 0, 0, group);
    app->ctrl_down = xkb_state_mod_name_is_active(
        app->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    app->alt_down = xkb_state_mod_name_is_active(
        app->xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
    app->shift_down = xkb_state_mod_name_is_active(
        app->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
}

static void kbd_repeat_info(void* data, struct wl_keyboard* kbd,
                            int32_t rate, int32_t delay) {
    (void)kbd;
    WlTermApp* app = (WlTermApp*)data;
    app->repeat_rate = rate >= 0 ? rate : 0;
    app->repeat_delay = delay > 0 ? delay : 400;
}

static const struct wl_keyboard_listener g_kbd_listener = {
    .keymap = kbd_keymap,
    .enter = kbd_enter,
    .leave = kbd_leave,
    .key = kbd_key,
    .modifiers = kbd_modifiers,
    .repeat_info = kbd_repeat_info,
};

static void ptr_enter(void* data, struct wl_pointer* ptr, uint32_t serial,
                      struct wl_surface* surf, wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)ptr; (void)serial; (void)surf; (void)sx; (void)sy;
}

static void ptr_leave(void* data, struct wl_pointer* ptr, uint32_t serial,
                      struct wl_surface* surf) {
    (void)data; (void)ptr; (void)serial; (void)surf;
}

static void ptr_motion(void* data, struct wl_pointer* ptr, uint32_t time,
                       wl_fixed_t sx, wl_fixed_t sy) {
    (void)data; (void)ptr; (void)time; (void)sx; (void)sy;
}

static void ptr_button(void* data, struct wl_pointer* ptr, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
    (void)data; (void)ptr; (void)serial; (void)time; (void)button; (void)state;
}

static void ptr_axis(void* data, struct wl_pointer* ptr, uint32_t time,
                     uint32_t axis, wl_fixed_t value) {
    (void)ptr; (void)time;
    WlTermApp* app = (WlTermApp*)data;
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    if (app->use_alt || value == 0) return;
    int steps = wl_fixed_to_int(value) / 10;
    if (steps == 0) steps = (value < 0) ? -1 : 1;
    if (steps > 20) steps = 20;
    if (steps < -20) steps = -20;
    term_scroll_view(app, -steps * 3);
}

static void ptr_frame(void* data, struct wl_pointer* ptr) {
    (void)data; (void)ptr;
}

static void ptr_axis_source(void* data, struct wl_pointer* ptr,
                            uint32_t axis_source) {
    (void)data; (void)ptr; (void)axis_source;
}

static void ptr_axis_stop(void* data, struct wl_pointer* ptr, uint32_t time,
                          uint32_t axis) {
    (void)data; (void)ptr; (void)time; (void)axis;
}

static void ptr_axis_discrete(void* data, struct wl_pointer* ptr,
                              uint32_t axis, int32_t discrete) {
    (void)data; (void)ptr; (void)axis; (void)discrete;
}

static const struct wl_pointer_listener g_ptr_listener = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
    .frame = ptr_frame,
    .axis_source = ptr_axis_source,
    .axis_stop = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
};

static void seat_caps(void* data, struct wl_seat* seat, uint32_t caps) {
    WlTermApp* app = (WlTermApp*)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !app->keyboard) {
        app->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(app->keyboard, &g_kbd_listener, app);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !app->pointer) {
        app->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(app->pointer, &g_ptr_listener, app);
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && app->pointer) {
        wl_pointer_destroy(app->pointer);
        app->pointer = NULL;
    }
}

static void seat_name(void* data, struct wl_seat* seat, const char* name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener g_seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

static void xdg_surface_configure(void* data, struct xdg_surface* xs,
                                  uint32_t serial) {
    WlTermApp* app = (WlTermApp*)data;
    xdg_surface_ack_configure(xs, serial);

    int w = app->pending_w > 0 ? app->pending_w : 640;
    int h = app->pending_h > 0 ? app->pending_h : 400;
    int resized = (w != app->win_w || h != app->win_h || !app->bufs[0].buffer);
    if (resized && resize_shm_buffer(app, w, h) < 0) {
        app->running = 0;
        return;
    }

    int first = !app->configured;
    app->configured = 1;
    if (first) {
        if (app->replay_console) {
            replay_kernel_console(app);
        }
        if (start_pty_child(app) < 0) {
            app->running = 0;
            return;
        }
    } else if (resized && app->child_started && app->pty_master >= 0) {
        struct winsize ws = {
            .ws_row = (unsigned short)app->rows,
            .ws_col = (unsigned short)app->cols,
            .ws_xpixel = (unsigned short)app->win_w,
            .ws_ypixel = (unsigned short)app->win_h,
        };
        (void)ioctl(app->pty_master, TIOCSWINSZ, &ws);
        if (app->child_pid > 0) (void)kill(-app->child_pid, SIGWINCH);
    }
    render_term(app);
}

static const struct xdg_surface_listener g_xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void xdg_toplevel_configure(void* data, struct xdg_toplevel* tl,
                                   int32_t w, int32_t h,
                                   struct wl_array* states) {
    (void)tl; (void)states;
    WlTermApp* app = (WlTermApp*)data;
    if (w > 0 && h > 0) {
        if (w > TERM_MAX_COLS * CELL_W) w = TERM_MAX_COLS * CELL_W;
        if (h > TERM_MAX_ROWS * CELL_H) h = TERM_MAX_ROWS * CELL_H;
        app->pending_w = w;
        app->pending_h = h;
    }
}

static void xdg_toplevel_close(void* data, struct xdg_toplevel* tl) {
    (void)tl;
    WlTermApp* app = (WlTermApp*)data;
    app->running = 0;
}

static const struct xdg_toplevel_listener g_xdg_toplevel_listener = {
    .configure = xdg_toplevel_configure,
    .close = xdg_toplevel_close,
};

static void wm_base_ping(void* data, struct xdg_wm_base* wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener g_wm_base_listener = {
    .ping = wm_base_ping,
};

static uint32_t term_min_ver(uint32_t advertised, uint32_t desired) {
    return advertised < desired ? advertised : desired;
}

static void registry_global(void* data, struct wl_registry* reg, uint32_t id,
                            const char* iface, uint32_t ver) {
    WlTermApp* app = (WlTermApp*)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t v = term_min_ver(ver, 4U);
        app->compositor_ver = v;
        app->compositor = wl_registry_bind(reg, id, &wl_compositor_interface, v);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        uint32_t v = term_min_ver(ver, 1U);
        app->shm = wl_registry_bind(reg, id, &wl_shm_interface, v);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        uint32_t v = term_min_ver(ver, 1U);
        app->wm_base = wl_registry_bind(reg, id, &xdg_wm_base_interface, v);
        xdg_wm_base_add_listener(app->wm_base, &g_wm_base_listener, app);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t v = term_min_ver(ver, 5U);
        app->seat = wl_registry_bind(reg, id, &wl_seat_interface, v);
        wl_seat_add_listener(app->seat, &g_seat_listener, app);
    }
}

static void registry_remove(void* data, struct wl_registry* reg, uint32_t id) {
    (void)data; (void)reg; (void)id;
}

static const struct wl_registry_listener g_registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

int main(int argc, char* argv[]) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    WlTermApp* app = calloc(1, sizeof(*app));
    if (!app) return 1;
    app->pty_master = -1;
    app->child_pid = -1;
    app->running = 1;
    app->cursor_visible = 1;
    app->last_cursor_visible = -1;
    app->autowrap = 1;
    app->cols = 80;
    app->rows = 25;
    app->scroll_bottom = 24;
    app->cur_fg = TERM_DEFAULT_FG;
    app->cur_eff_fg = TERM_DEFAULT_FG;
    app->cur_bg = TERM_DEFAULT_BG;
    app->repeat_rate = 25;
    app->repeat_delay = 400;
    if (term_init_rows(app) < 0) {
        free(app);
        return 1;
    }

    int arg_idx = 1;
    if (arg_idx < argc && strcmp(argv[arg_idx], "--replay-console") == 0) {
        app->replay_console = 1;
        arg_idx++;
    }
    app->cmd_argc = argc - arg_idx;
    app->cmd_argv = argv + arg_idx;

    app->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_DEFAULT_INCLUDES);
    if (!app->xkb_ctx) {
        free(app);
        return 1;
    }

    app->display = wl_display_connect(NULL);
    if (!app->display) {
        fprintf(stderr, "wl-term: wl_display_connect failed\n");
        xkb_context_unref(app->xkb_ctx);
        free(app);
        return 1;
    }
    app->registry = wl_display_get_registry(app->display);
    wl_registry_add_listener(app->registry, &g_registry_listener, app);
    wl_display_roundtrip(app->display);
    wl_display_roundtrip(app->display);

    if (!app->compositor || !app->shm || !app->wm_base) {
        fprintf(stderr, "wl-term: missing Wayland globals\n");
        return 1;
    }

    app->surface = wl_compositor_create_surface(app->compositor);
    app->xdg_surface = xdg_wm_base_get_xdg_surface(app->wm_base, app->surface);
    xdg_surface_add_listener(app->xdg_surface, &g_xdg_surface_listener, app);
    app->xdg_toplevel = xdg_surface_get_toplevel(app->xdg_surface);
    xdg_toplevel_add_listener(app->xdg_toplevel, &g_xdg_toplevel_listener, app);
    snprintf(app->win_title, sizeof(app->win_title), "%s", "Silt Terminal");
    xdg_toplevel_set_title(app->xdg_toplevel, app->win_title);
    wl_surface_commit(app->surface);

    int wl_fd = wl_display_get_fd(app->display);
    if (wl_fd >= 0) {
        int fd_fl = fcntl(wl_fd, F_GETFD, 0);
        if (fd_fl >= 0) (void)fcntl(wl_fd, F_SETFD, fd_fl | FD_CLOEXEC);
    }
    while (app->running && !g_stop) {
        while (wl_display_prepare_read(app->display) != 0) {
            if (wl_display_dispatch_pending(app->display) < 0) {
                app->running = 0;
                break;
            }
        }
        if (!app->running) break;
        int need_flush = 0;
        if (wl_display_flush(app->display) < 0) {
            if (errno == EAGAIN) {
                need_flush = 1;
            } else {
                wl_display_cancel_read(app->display);
                break;
            }
        }

        int timeout_ms = -1;
        if (app->repeat_active && app->repeat_rate > 0) {
            uint64_t t = now_ms();
            if (t >= app->repeat_next_ms) {
                timeout_ms = 0;
            } else {
                uint64_t diff = app->repeat_next_ms - t;
                timeout_ms = (diff > (uint64_t)INT_MAX) ? INT_MAX : (int)diff;
            }
        }

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0] = (struct pollfd){
            .fd = wl_fd,
            .events = (short)(POLLIN | (need_flush ? POLLOUT : 0)),
        };
        if (app->pty_master >= 0) {
            pfds[1] = (struct pollfd){ .fd = app->pty_master, .events = POLLIN };
            nfds = 2;
        }
        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            wl_display_cancel_read(app->display);
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            (void)wl_display_read_events(app->display);
            if (wl_display_dispatch_pending(app->display) < 0) break;
        } else {
            wl_display_cancel_read(app->display);
        }

        if (app->repeat_active && app->repeat_rate > 0 && app->pty_master >= 0) {
            uint64_t t = now_ms();
            if (t >= app->repeat_next_ms) {
                term_snap_to_bottom(app);
                (void)write(app->pty_master, app->repeat_bytes,
                            (size_t)app->repeat_len);
                uint64_t interval = (uint64_t)(1000 / app->repeat_rate);
                if (interval < 10ULL) interval = 10ULL;
                app->repeat_next_ms = t + interval;
            }
        }

        if (nfds == 2) {
            if (pfds[1].revents & POLLIN) {
                int eof = 0;
                uint64_t burst_start = 0;
                for (int reads = 0; reads < 4; reads++) {
                    ssize_t n = read(app->pty_master, app->pty_read_buf,
                                     sizeof(app->pty_read_buf));
                    if (n > 0) {
                        for (ssize_t i = 0; i < n; i++) {
                            term_put_byte(app, (uint8_t)app->pty_read_buf[i]);
                        }
                        if ((size_t)n < sizeof(app->pty_read_buf)) break;
                        if (reads == 0) {
                            burst_start = now_ms();
                        } else if (now_ms() - burst_start >= 4ULL) {
                            break;
                        }
                    } else {
                        if (n == 0) eof = 1;
                        else if (errno != EAGAIN && errno != EINTR) eof = 1;
                        break;
                    }
                }
                if (eof) break;
            }
            if (pfds[1].revents & (POLLHUP | POLLERR)) {
                break;
            }
        }
        render_term(app);
    }

    if (app->pty_master >= 0) close(app->pty_master);
    if (app->child_pid > 0) (void)waitpid(app->child_pid, NULL, WNOHANG);
    if (app->pointer) wl_pointer_destroy(app->pointer);
    if (app->keyboard) wl_keyboard_destroy(app->keyboard);
    if (app->seat) wl_seat_destroy(app->seat);
    if (app->frame_cb) wl_callback_destroy(app->frame_cb);
    for (int i = 0; i < TERM_SHM_BUFS; i++) {
        if (app->bufs[i].buffer) wl_buffer_destroy(app->bufs[i].buffer);
    }
    if (app->shm_base) munmap(app->shm_base, app->shm_size);
    xdg_toplevel_destroy(app->xdg_toplevel);
    xdg_surface_destroy(app->xdg_surface);
    wl_surface_destroy(app->surface);
    xdg_wm_base_destroy(app->wm_base);
    wl_shm_destroy(app->shm);
    wl_compositor_destroy(app->compositor);
    wl_registry_destroy(app->registry);
    wl_display_disconnect(app->display);
    if (app->xkb_state) xkb_state_unref(app->xkb_state);
    if (app->xkb_keymap) xkb_keymap_unref(app->xkb_keymap);
    xkb_context_unref(app->xkb_ctx);
    term_free_rows(app);
    free(app);
    return 0;
}
