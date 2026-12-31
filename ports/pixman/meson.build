pixman_root = source_root / 'vendor/pixman-0.44.2'
if not fs.is_file(pixman_root / 'pixman/pixman.c')
  error(
    'pixman sources are not prepared; run tools/prepare_pixman.py before meson setup',
  )
endif

pixman_includes = include_directories(
  '.',
  'include',
  '../../vendor/pixman-0.44.2/pixman',
)

pixman_sources = [
  files(
    '../../vendor/pixman-0.44.2/pixman/pixman.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-access.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-access-accessors.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-arm.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-arm-neon.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-arma64-neon-asm.S',
    '../../vendor/pixman-0.44.2/pixman/pixman-arma64-neon-asm-bilinear.S',
    '../../vendor/pixman-0.44.2/pixman/pixman-bits-image.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-combine32.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-combine-float.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-conical-gradient.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-edge.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-edge-accessors.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-fast-path.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-filter.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-glyph.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-general.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-gradient-walker.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-image.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-implementation.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-linear-gradient.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-matrix.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-mips.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-noop.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-ppc.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-radial-gradient.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-region16.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-region32.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-riscv.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-solid-fill.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-timer.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-trap.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-utils.c',
    '../../vendor/pixman-0.44.2/pixman/pixman-x86.c',
  ),
  musl_gen_headers,
]

pixman_c_args = silt_arm64_cpu_args + [
  '-ffreestanding',
  '-nostdlib',
  '-fPIC',
  '-O2',
  '-D_GNU_SOURCE',
  '-DHAVE_CONFIG_H',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-include', source_root / 'ports/pixman/config.h',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-function',
  '-Wno-unused-but-set-variable',
  '-Wno-tautological-compare',
  '-Wno-type-limits',
  '-Wno-missing-field-initializers',
  '-Wno-unused-local-typedefs',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

silt_pixman = static_library(
  'silt-pixman',
  pixman_sources,
  include_directories: pixman_includes,
  c_args: pixman_c_args,
  install: false,
)

silt_pixman_so = custom_target(
  'silt-pixman-so',
  output: 'libpixman-1.so.0',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libpixman-1.so.0',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_pixman,
    '-Wl,--no-whole-archive',
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_pixman, silt_musl_so, ld_silt_so],
  build_by_default: true,
)

silt_lib_targets += {'libpixman-1.so.0': silt_pixman_so}
silt_lib_names += ['libpixman-1.so.0']

pixman_include_dirs = include_directories(
  'include',
  '../../vendor/pixman-0.44.2/pixman',
)
