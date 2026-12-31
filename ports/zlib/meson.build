zlib_root = source_root / 'vendor/zlib-1.3.1'
if not fs.is_file(zlib_root / 'zlib.h')
  error(
    'zlib sources are not prepared; run tools/prepare_zlib.py before meson setup',
  )
endif

zlib_sources = files(
  '../../vendor/zlib-1.3.1/adler32.c',
  '../../vendor/zlib-1.3.1/compress.c',
  '../../vendor/zlib-1.3.1/crc32.c',
  '../../vendor/zlib-1.3.1/deflate.c',
  '../../vendor/zlib-1.3.1/gzclose.c',
  '../../vendor/zlib-1.3.1/gzlib.c',
  '../../vendor/zlib-1.3.1/gzread.c',
  '../../vendor/zlib-1.3.1/gzwrite.c',
  '../../vendor/zlib-1.3.1/infback.c',
  '../../vendor/zlib-1.3.1/inffast.c',
  '../../vendor/zlib-1.3.1/inflate.c',
  '../../vendor/zlib-1.3.1/inftrees.c',
  '../../vendor/zlib-1.3.1/trees.c',
  '../../vendor/zlib-1.3.1/uncompr.c',
  '../../vendor/zlib-1.3.1/zutil.c',
)

zlib_includes = include_directories(
  '../../vendor/zlib-1.3.1',
)

zlib_c_args = [
  '-march=armv8-a',
  '-mtune=cortex-a72',
  '-ffreestanding',
  '-nostdlib',
  '-fPIC',
  '-O2',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-DZ_HAVE_STDARG_H=1',
  '-DZ_HAVE_UNISTD_H=1',
  '-DSTDC',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-implicit-fallthrough',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

silt_zlib = static_library(
  'silt-z',
  [zlib_sources, musl_gen_headers],
  include_directories: zlib_includes,
  c_args: zlib_c_args,
  install: false,
)

silt_zlib_so = custom_target(
  'silt-zlib-so',
  output: 'libz.so.1',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libz.so.1',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_zlib,
    '-Wl,--no-whole-archive',
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_zlib, silt_musl_so, ld_silt_so],
  build_by_default: true,
)
silt_lib_targets += {'libz.so.1': silt_zlib_so}
silt_lib_names += ['libz.so.1']

zlib_include_dir = zlib_root
