// Deterministic standard-stream and FILE* transport tests.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

static char captured[4096];
static size_t captured_size;
static int calls;
static int mode;
static int allocation_fails;

// Mock file table for fd >= 10.
static char mock_file_data[16384];
static size_t mock_file_len;
static size_t mock_file_pos;
static int mock_open_fd = -1;
static int mock_read_eintr_once;
static int mock_read_error;

static int transport_open(const char* path, int flags, ...) {
    (void)flags;
    if (!path || strcmp(path, "/missing") == 0) {
        errno = ENOENT;
        return -1;
    }
    mock_open_fd = 10;
    mock_file_pos = 0;
    return mock_open_fd;
}

static ssize_t transport_read(int fd, void* data, size_t bytes) {
    if (fd < 0) { errno = EBADF; return -1; }
    if (mock_read_eintr_once) {
        mock_read_eintr_once = 0;
        errno = EINTR;
        return -1;
    }
    if (mock_read_error) {
        errno = EIO;
        return -1;
    }
    if (mock_file_pos >= mock_file_len) return 0;
    size_t avail = mock_file_len - mock_file_pos;
    size_t take = bytes < avail ? bytes : avail;
    if (take > 7) take = 7; // Force short reads to exercise buffering loop.
    memcpy(data, mock_file_data + mock_file_pos, take);
    mock_file_pos += take;
    return (ssize_t)take;
}

static off_t transport_lseek(int fd, off_t offset, int whence) {
    if (fd < 0) { errno = EBADF; return -1; }
    off_t base = whence == SEEK_SET ? 0
        : whence == SEEK_CUR ? (off_t)mock_file_pos
        : (off_t)mock_file_len;
    off_t target = base + offset;
    if (target < 0) { errno = EINVAL; return -1; }
    mock_file_pos = (size_t)target;
    return target;
}

static ssize_t transport_write(int fd, const void* data, size_t bytes) {
    calls++;
    if (fd < 0) { errno = EBADF; return -1; }
    if (mode == 1 && calls == 1) { errno = EINTR; return -1; }
    if (mode == 2 && calls > 1) { errno = ENOSPC; return -1; }
    if (mode == 3) return 0;
    if (bytes > 3) bytes = 3;
    if (captured_size + bytes > sizeof(captured)) abort();
    memcpy(captured + captured_size, data, bytes);
    captured_size += bytes;
    return (ssize_t)bytes;
}

static int transport_close(int fd) {
    if (fd < 0 || mode == 4) { errno = EBADF; return -1; }
    if (fd == mock_open_fd) mock_open_fd = -1;
    return 0;
}

static void* test_malloc(size_t bytes) { return allocation_fails ? NULL : malloc(bytes); }

#undef stdin
#undef stdout
#undef stderr
#define stdin test_stdin
#define stdout test_stdout
#define stderr test_stderr
#define fileno test_fileno
#define ferror test_ferror
#define feof test_feof
#define clearerr test_clearerr
#define silt_fseterr test_silt_fseterr
#define fflush test_fflush
#define fclose test_fclose
#define fdopen test_fdopen
#define fopen test_fopen
#define freopen test_freopen
#define fgetc test_fgetc
#define getc test_getc
#define getchar test_getchar
#define ungetc test_ungetc
#define fgets test_fgets
#define fread test_fread
#define fseeko test_fseeko
#define fseek test_fseek
#define ftello test_ftello
#define ftell test_ftell
#define rewind test_rewind
#define setvbuf test_setvbuf
#define getdelim test_getdelim
#define getline test_getline
#define fwrite test_fwrite
#define fputc test_fputc
#define putc test_putc
#define putchar test_putchar
#define fputs test_fputs
#define puts test_puts
#define vfprintf test_vfprintf
#define fprintf test_fprintf
#define vprintf test_vprintf
#define printf test_printf
#define vasprintf test_vasprintf
#define asprintf test_asprintf
#define open transport_open
#define read transport_read
#define lseek transport_lseek
#define write transport_write
#define close transport_close
#define malloc test_malloc
#include "../libc/stdio/stdio_stream.c"
#include "../libc/stdio/stdio_io.c"
#include "../libc/stdio/stdio_scanf.c"

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)
int main(void) {
    mode = 1;
    CHECK(fwrite("abcdefgh", 2, 4, stdout) == 4);
    CHECK(calls == 4 && captured_size == 8 && !memcmp(captured, "abcdefgh", 8));
    CHECK(!ferror(stdout));
    captured_size = 0; calls = 0; mode = 2;
    CHECK(fwrite("abcdefgh", 2, 4, stdout) == 1);
    CHECK(captured_size == 3 && ferror(stdout) && errno == ENOSPC);
    CHECK(fflush(stdout) == 0 && ferror(stdout));
    clearerr(stdout); calls = 0; mode = 3;
    CHECK(fwrite("a", 1, 1, stdout) == 0 && errno == EIO && ferror(stdout));
    clearerr(stdout); calls = 0; mode = 0;
    CHECK(fwrite("a", SIZE_MAX, 2, stdout) == 0 && errno == EOVERFLOW && calls == 0);
    CHECK(fwrite(NULL, 0, SIZE_MAX, stdout) == 0 && calls == 0);
    clearerr(stdout); captured_size = 0;
    CHECK(fputc(0, stdout) == 0 && captured_size == 1 && captured[0] == 0);
    CHECK(fputs("", stdout) >= 0);
    CHECK(fprintf(stdout, "%s:%d", "value", -7) == 8);
    CHECK(captured_size == 9 && !memcmp(captured + 1, "value:-7", 8));
    char large[600]; memset(large, 'x', sizeof(large) - 1); large[599] = 0;
    captured_size = 0;
    CHECK(fprintf(stdout, "%s", large) == 599 && captured_size == 599);
    allocation_fails = 1;
    CHECK(fprintf(stdout, "%s", large) == -1 && errno == ENOMEM && ferror(stdout));
    allocation_fails = 0; clearerr(stdout); mode = 4;
    CHECK(fclose(stdout) == EOF && ferror(stdout));
    CHECK(fileno(stdout) == -1 && errno == EBADF);
    CHECK(fputc('a', stdout) == EOF && errno == EBADF);
    CHECK(fflush(stdout) == EOF);

    // Input, fopen, freopen, ungetc, fgets, getline, fseek, ftell, setvbuf tests.
    mode = 0;
    CHECK(fopen("/missing", "r") == NULL && errno == ENOENT);
    CHECK(fopen("/ok", "invalid") == NULL && errno == EINVAL);

    const char sample[] = "alpha\nbeta\0gamma\nlast";
    memcpy(mock_file_data, sample, sizeof(sample) - 1U);
    mock_file_len = sizeof(sample) - 1U;
    mock_read_eintr_once = 1;
    FILE* f = fopen("/sample", "rb");
    CHECK(f != NULL && fileno(f) == 10);
    CHECK(setvbuf(f, NULL, _IOLBF, 0) == 0);
    CHECK(setvbuf(f, NULL, 999, 0) == -1 && errno == EINVAL);

    char* line = NULL;
    size_t cap = 0;
    CHECK(getline(&line, &cap, f) == 6 && strcmp(line, "alpha\n") == 0);
    CHECK(ftell(f) == 6);
    CHECK(getline(&line, &cap, f) == 11 && memcmp(line, "beta\0gamma\n", 11) == 0);
    CHECK(fseek(f, 0, SEEK_SET) == 0 && ftell(f) == 0 && !feof(f));
    CHECK(fgetc(f) == 'a');
    CHECK(ungetc('A', f) == 'A');
    CHECK(ungetc('B', f) == EOF);
    char fbuf[8];
    CHECK(fgets(fbuf, sizeof(fbuf), f) == fbuf && strcmp(fbuf, "Alpha\n") == 0);
    CHECK(fseek(f, 1, SEEK_CUR) == 0 && ftell(f) == 7);

    char big[5000];
    memset(mock_file_data, 'Z', 5000);
    mock_file_len = 5000;
    mock_file_pos = 0;
    CHECK(freopen("/big", "r", f) == f);
    CHECK(fread(big, 1, sizeof(big), f) == 5000);
    CHECK(big[0] == 'Z' && big[4999] == 'Z');
    CHECK(fgetc(f) == EOF && feof(f) && !ferror(f));
    clearerr(f);
    CHECK(!feof(f));
    silt_fseterr(f);
    CHECK(ferror(f));
    clearerr(f);
    CHECK(!ferror(f));
    free(line);
    CHECK(fclose(f) == 0);
    return 0;
}
