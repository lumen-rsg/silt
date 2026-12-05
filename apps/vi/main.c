#include "vi_internal.h"

static struct termios saved_terminal;
static int terminal_active;

Buffer      g_buf;
char        g_filename[257];
int         g_cursor_row;
int         g_cursor_col;
int         g_scroll_top;
int         g_dirty;
int         g_mode;
int         g_desired_col;
int         g_screen_rows;
int         g_screen_cols;
int         g_edit_rows;
int         g_running;
char        g_cmd_buf[128];
int         g_cmd_len;
char        g_read_buf[8192];
const char* g_save_error;

static void restore_terminal(void) {
    vi_restore_screen();
    if (terminal_active) (void)tcsetattr(0, TCSANOW, &saved_terminal);
    terminal_active = 0;
}

void vi_fatal(const char* message) {
    restore_terminal();
    fprintf(stderr, "vi: %s\n", message);
    exit(1);
}

int main(int argc, char* argv[]) {
    if (argc != 2 || !strcmp(argv[1], "--help")) {
        puts("Usage: vi FILE (ASCII, 8192 bytes, 80x24 ANSI terminal; :w :q :wq :q!)");
        return argc == 2 ? 0 : 2;
    }
    if (strlen(argv[1]) >= sizeof(g_filename)) {
        fputs("vi: path too long\n", stderr);
        return 1;
    }
    strcpy(g_filename, argv[1]);
    g_screen_rows = 24;
    g_screen_cols = 80;
    g_edit_rows = 22;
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

    g_cursor_row = 0;
    g_cursor_col = 0;
    g_scroll_top = 0;
    g_dirty = 0;
    g_mode = MODE_NORMAL;
    g_desired_col = 0;
    g_running = 1;

    vi_editor_load_file();
    vi_show_cursor(0);
    vi_editor_draw_all();

    while (g_running) {
        vi_flush_output();
        char c;
        int count = read(0, &c, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) vi_fatal("terminal closed");

        switch (g_mode) {
        case MODE_NORMAL:  vi_handle_normal(c);  break;
        case MODE_INSERT:  vi_handle_insert(c);  break;
        case MODE_COMMAND: vi_handle_command(c); break;
        }
    }

    restore_terminal();
    return 0;
}
