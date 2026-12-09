libffi_root = source_root / 'vendor/libffi-3.4.6'
if not fs.is_file(libffi_root / 'src/prep_cif.c')
  error(
    'libffi sources are not prepared; run tools/prepare_libffi.py before meson setup',
  )
endif

libffi_includes = include_directories(
  'include',
  '../../vendor/libffi-3.4.6/include',
  '../../vendor/libffi-3.4.6/src/aarch64',
)

libffi_sources = [
  files(
    '../../vendor/libffi-3.4.6/src/prep_cif.c',
    '../../vendor/libffi-3.4.6/src/types.c',
    '../../vendor/libffi-3.4.6/src/raw_api.c',
    'silt_closures.c',
    '../../vendor/libffi-3.4.6/src/aarch64/ffi.c',
  ),
  musl_gen_headers,
]

libffi_c_args = [
  '-march=armv8-a',
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  '-fPIC',
  '-Os',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-function',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

libffi_asm_obj = custom_target(
  'silt-libffi-sysv-obj',
  input: '../../vendor/libffi-3.4.6/src/aarch64/sysv.S',
  output: 'libffi_sysv.o',
  depfile: 'libffi_sysv.o.d',
  command: [
    cross_cc,
    '-march=armv8-a',
    '-ffreestanding',
    '-nostdlib',
    '-fPIC',
    '-DLIBFFI_ASM',
    '-I' + source_root / 'ports/libffi/include',
    '-I' + source_root / 'vendor/libffi-3.4.6/include',
    '-I' + source_root / 'vendor/libffi-3.4.6/src/aarch64',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

libffi_tramp_obj = custom_target(
  'silt-libffi-tramp-obj',
  input: 'silt_tramp.S',
  output: 'libffi_silt_tramp.o',
  depfile: 'libffi_silt_tramp.o.d',
  command: [
    cross_cc,
    '-march=armv8-a',
    '-ffreestanding',
    '-nostdlib',
    '-fPIC',
    '-DLIBFFI_ASM',
    '-I' + source_root / 'ports/libffi/include',
    '-I' + source_root / 'vendor/libffi-3.4.6/include',
    '-I' + source_root / 'vendor/libffi-3.4.6/src/aarch64',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

silt_libffi = static_library(
  'silt-ffi',
  libffi_sources,
  include_directories: libffi_includes,
  c_args: libffi_c_args,
  install: false,
)

silt_libffi_so = custom_target(
  'silt-libffi-so',
  input: [libffi_asm_obj, libffi_tramp_obj],
  output: 'libffi.so.8',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libffi.so.8',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_libffi,
    '-Wl,--no-whole-archive',
    '@INPUT@',
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_libffi, silt_musl_so, ld_silt_so],
  build_by_default: true,
)
silt_lib_targets += {'libffi.so.8': silt_libffi_so}
silt_lib_names += ['libffi.so.8']

libffi_include_dir = include_directories('include')
