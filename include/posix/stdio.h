#pragma once

// Keep the toolchain FILE declaration compatible with wchar.h. Silt owns the
// standard and dynamic streams and their descriptor-backed implementation;
// newlib code and its reentrant stream globals are not linked.
#if !defined(__NEWLIB__) && !defined(__GLIBC__)
#define stdin  __silt_unused_musl_stdin
#define stdout __silt_unused_musl_stdout
#define stderr __silt_unused_musl_stderr
#endif
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include_next <stdio.h>
#pragma GCC diagnostic pop

#include <stdarg.h>
#include <sys/types.h>

#undef stdin
#undef stdout
#undef stderr
#if !defined(__NEWLIB__) && !defined(__GLIBC__)
struct _IO_FILE { int _silt_opaque; };
#endif
extern FILE* stdin;
extern FILE* stdout;
extern FILE* stderr;

// Disable newlib inline accessors: Silt keeps stream state separately.
#undef ferror
#undef feof
#undef clearerr
#undef fileno
#undef putchar
#undef fputc
#undef putc
#undef fputs
#undef fwrite
#undef fread
#undef fgetc
#undef getc
#undef getchar
#undef ungetc
#undef fgets
#undef fflush
#undef fclose
#undef fopen
#undef fdopen
#undef freopen
#undef fseek
#undef fseeko
#undef ftell
#undef ftello
#undef rewind
#undef setvbuf
#undef getdelim
#undef getline

#undef getc_unlocked
#undef getchar_unlocked
#undef putc_unlocked
#undef putchar_unlocked
#undef fputc_unlocked
#undef fread_unlocked
#undef fwrite_unlocked
#undef feof_unlocked
#undef ferror_unlocked
#undef clearerr_unlocked
#undef fflush_unlocked
#undef fputs_unlocked

FILE* fopen(const char* path, const char* mode);
FILE* fdopen(int descriptor, const char* mode);
FILE* freopen(const char* path, const char* mode, FILE* stream);
FILE* open_memstream(char** bufp, size_t* sizep);
int fgetc(FILE* stream);
int getc(FILE* stream);
int getchar(void);
int ungetc(int character, FILE* stream);
char* fgets(char* buffer, int size, FILE* stream);
size_t fread(void* data, size_t size, size_t count, FILE* stream);
int feof(FILE* stream);
int fseek(FILE* stream, long offset, int whence);
int fseeko(FILE* stream, off_t offset, int whence);
long ftell(FILE* stream);
off_t ftello(FILE* stream);
void rewind(FILE* stream);
int setvbuf(FILE* stream, char* buffer, int mode, size_t size);
ssize_t getdelim(char** lineptr, size_t* capacity, int delimiter, FILE* stream);
ssize_t getline(char** lineptr, size_t* capacity, FILE* stream);
int putc(int character, FILE* stream);
int vprintf(const char* format, va_list arguments);
int vasprintf(char** out, const char* format, va_list arguments);
int asprintf(char** out, const char* format, ...);
void silt_fseterr(FILE* stream);
int rename(const char* oldpath, const char* newpath);
int renameat(int olddir, const char* oldpath, int newdir, const char* newpath);

#define getc_unlocked(s) getc(s)
#define getchar_unlocked() getchar()
#define putc_unlocked(c, s) fputc((c), (s))
#define putchar_unlocked(c) putchar(c)
#define fputc_unlocked(c, s) fputc((c), (s))
#define fread_unlocked(p, z, n, s) fread((p), (z), (n), (s))
#define fwrite_unlocked(p, z, n, s) fwrite((p), (z), (n), (s))
#define feof_unlocked(s) feof(s)
#define ferror_unlocked(s) ferror(s)
#define clearerr_unlocked(s) clearerr(s)
#define fflush_unlocked(s) fflush(s)
#define fputs_unlocked(t, s) fputs((t), (s))
