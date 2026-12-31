#pragma once

#include "runtime.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>

#define MODE_NORMAL  0
#define MODE_INSERT  1
#define MODE_COMMAND 2

#define VI_MAX_FILE_BYTES  (4U * 1024U * 1024U)
#define VI_MAX_SCREEN_COLS 512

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

extern Buffer               g_buf;
extern char                 g_filename[257];
extern int                  g_cursor_row;
extern int                  g_cursor_col;
extern int                  g_scroll_top;
extern int                  g_dirty;
extern int                  g_mode;
extern int                  g_desired_col;
extern int                  g_screen_rows;
extern int                  g_screen_cols;
extern int                  g_edit_rows;
extern int                  g_running;
extern char                 g_cmd_buf[128];
extern int                  g_cmd_len;
extern const char*          g_save_error;
extern volatile sig_atomic_t g_resized;

// main.c
void vi_fatal(const char* message);
void vi_update_window_size(void);

// buffer.c
void* vi_editor_alloc(size_t size);
void vi_line_ensure_cap(Line* l, int needed);
void vi_line_append_bytes(Line* l, const char* data, int len);
void vi_line_insert_char(Line* l, int pos, char c);
void vi_line_delete_char(Line* l, int pos);
void vi_buffer_insert_line(int at);
void vi_buffer_delete_line(int at);
void vi_buffer_free_all(void);

// render.c
void vi_flush_output(void);
void vi_set_cursor(uint32_t row, uint32_t col);
void vi_show_cursor(int show);
void vi_restore_screen(void);
void vi_draw_status_bar(void);
void vi_editor_draw_all(void);
void vi_editor_draw_current_line(void);
int vi_ensure_cursor_visible(void);
void vi_clamp_cursor(void);

// file_io.c
void vi_editor_load_file(void);
void vi_editor_save(void);

// modes.c
void vi_handle_normal(char c);
void vi_handle_insert(char c);
void vi_handle_command(char c);
