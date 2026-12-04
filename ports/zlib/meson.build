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
  '../../vendor/zlib-1.3.1/infback.c',
  '../../vendor/zlib-1.3.1/inffast.c',
  '../../vendor/zlib-1.3.1/inflate.c',
  '../../vendor/zlib-1.3.1/inftrees.c',
  '../../vendor/zlib-1.3.1/trees.c',
  '../../vendor/zlib-1.3.1/uncompr.c',
  '../../vendor/zlib-1.3.1/zutil.c',
)

zlib_includes = include_directories(
  '../../include/posix',
  '../../vendor/zlib-1.3.1',
)

zlib_c_args = [
  '-march=armv8-a',
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  '-Os',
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
]

silt_zlib = static_library(
  'silt-z',
  zlib_sources,
  include_directories: zlib_includes,
  c_args: zlib_c_args,
  install: false,
)

zlib_include_dir = zlib_root
