sqlite3_root = source_root / 'vendor/sqlite-amalgamation-3540100'
if not fs.is_file(sqlite3_root / 'sqlite3.c')
  error(
    'sqlite3 sources are not prepared; run tools/prepare_sqlite3.py before meson setup',
  )
endif

sqlite3_includes = include_directories(
  '../../vendor/sqlite-amalgamation-3540100',
)

sqlite3_c_args = [
  '-march=armv8-a',
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  '-fPIC',
  '-Os',
  '-D_GNU_SOURCE',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-DSQLITE_OS_UNIX=1',
  '-DSQLITE_THREADSAFE=1',
  '-DSQLITE_OMIT_LOAD_EXTENSION=1',
  '-DSQLITE_OMIT_DEPRECATED=1',
  '-DSQLITE_OMIT_UTF16=1',
  '-DSQLITE_OMIT_PROGRESS_CALLBACK=1',
  '-DSQLITE_OMIT_SHARED_CACHE=1',
  '-DSQLITE_OMIT_WAL=1',
  '-DSQLITE_DEFAULT_MEMSTATUS=0',
  '-DSQLITE_DQS=0',
  '-DSQLITE_DEFAULT_SYNCHRONOUS=2',
  '-DSQLITE_DEFAULT_JOURNAL_MODE=0',
  '-DSQLITE_TEMP_STORE=3',
  '-DHAVE_USLEEP=1',
  '-DHAVE_FDATASYNC=1',
  '-DHAVE_PREAD=1',
  '-DHAVE_PWRITE=1',
  '-DHAVE_LOCALTIME_R=1',
  '-DHAVE_GMTIME_R=1',
  '-DHAVE_STRERROR_R=1',
  '-DHAVE_MALLOC_USABLE_SIZE=0',
  '-DHAVE_POSIX_FALLOCATE=0',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-function',
  '-Wno-unused-but-set-variable',
  '-Wno-implicit-fallthrough',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

silt_sqlite3 = static_library(
  'silt-sqlite3',
  [files('../../vendor/sqlite-amalgamation-3540100/sqlite3.c'), musl_gen_headers],
  include_directories: sqlite3_includes,
  c_args: sqlite3_c_args,
  install: false,
)

silt_sqlite3_so = custom_target(
  'silt-sqlite3-so',
  output: 'libsqlite3.so.0',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libsqlite3.so.0',
    '-Wl,--no-undefined',
    '-Wl,--gc-sections',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_sqlite3,
    '-Wl,--no-whole-archive',
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_sqlite3, silt_musl_so, ld_silt_so],
  build_by_default: true,
)

silt_lib_targets += {'libsqlite3.so.0': silt_sqlite3_so}
silt_lib_names += ['libsqlite3.so.0']

sqlite3_include_dir = sqlite3_root
