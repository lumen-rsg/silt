#include "vi_internal.h"

static struct termios saved_terminal;
static int terminal_active;

Buffer                g_buf;
char                  g_filename[257];
int                   g_cursor_row;
int                   g_cursor_col;
int                   g_scroll_top;
int                   g_dirty;
int                   g_mode;
int                   g_desired_col;
int                   g_screen_rows;
int                   g_screen_cols;
int                   g_edit_rows;
int                   g_running;
char                  g_cmd_buf[128];
int                   g_cmd_len;
const char*           g_save_error;
volatile sig_atomic_t g_resized;

static void handle_sigwinch(int signo) {
    (void)signo;
    g_resized = 1;
}

void vi_update_window_size(void) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    int rows = 24;
    int cols = 80;
    if (ioctl(0, TIOCGWINSZ, &ws) == 0 || ioctl(1, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_row >= 4 && ws.ws_row <= 512) rows = (int)ws.ws_row;
        if (ws.ws_col >= 20 && ws.ws_col <= VI_MAX_SCREEN_COLS) cols = (int)ws.ws_col;
    }
    g_screen_rows = rows;
    g_screen_cols = cols;
    g_edit_rows = rows - 2;
}

static void restore_terminal(void) {
    vi_restore_screen();
    if (terminal_active) (void)tcsetattr(0, TCSANOW, &saved_terminal);
    terminal_active = 0;
}

void vi_fatal(const char* message) {
    restore_terminal();
    vi_buffer_free_all();
    fprintf(stderr, "vi: %s\n", message);
    exit(1);
}

int main(int argc, char* argv[]) {
    if (argc != 2 || !strcmp(argv[1], "--help")) {
        puts("Usage: vi FILE (ASCII ANSI terminal; :w :q :wq :q!)");
        return argc == 2 ? 0 : 2;
    }
    if (strlen(argv[1]) >= sizeof(g_filename)) {
        fputs("vi: path too long\n", stderr);
        return 1;
    }
    strcpy(g_filename, argv[1]);
    vi_update_window_size();
    if (tcgetattr(0, &saved_terminal) < 0) {
        fputs("vi: requires a terminal\n", stderr);
        return 1;
    }
    struct termios raw = saved_terminal;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG);
    raw.c_iflag &= ~(ICRNL | INLCR | IGNCR | ISTRIP);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSANOW, &raw) < 0) return 1;
    terminal_active = 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigwinch;
    (void)sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGWINCH, &sa, NULL);

    g_cursor_row = 0;
    g_cursor_col = 0;
    g_scroll_top = 0;
    g_dirty = 0;
    g_mode = MODE_NORMAL;
    g_desired_col = 0;
    g_running = 1;
    g_resized = 0;

    vi_editor_load_file();
    vi_show_cursor(0);
    vi_editor_draw_all();

    while (g_running) {
        if (g_resized) {
            g_resized = 0;
            vi_update_window_size();
            vi_clamp_cursor();
            if (!vi_ensure_cursor_visible()) vi_editor_draw_all();
        }
        vi_flush_output();
        char inbuf[64];
        ssize_t count = read(0, inbuf, sizeof(inbuf));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) vi_fatal("terminal closed");

        for (ssize_t i = 0; i < count && g_running; i++) {
            switch (g_mode) {
            case MODE_NORMAL:  vi_handle_normal(inbuf[i]);  break;
            case MODE_INSERT:  vi_handle_insert(inbuf[i]);  break;
            case MODE_COMMAND: vi_handle_command(inbuf[i]); break;
            }
        }
    }

    restore_terminal();
    vi_buffer_free_all();
    return 0;
}
