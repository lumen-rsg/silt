xkbcommon_root = source_root / 'vendor/libxkbcommon-1.7.0'
if not fs.is_file(xkbcommon_root / 'src/keymap.c')
  error(
    'libxkbcommon sources are not prepared; run tools/prepare_libxkbcommon.py before meson setup',
  )
endif

xkbcommon_bison = find_program('bison', native: true)
xkbcommon_parser = custom_target(
  'xkbcommon-parser',
  input: files('../../vendor/libxkbcommon-1.7.0/src/xkbcomp/parser.y'),
  output: ['parser.c', 'parser.h'],
  command: [
    xkbcommon_bison,
    '--defines=@OUTPUT1@',
    '-o', '@OUTPUT0@',
    '-p', '_xkbcommon_',
    '@INPUT@',
  ],
)

xkbcommon_includes = include_directories(
  '.',
  '../../vendor/libxkbcommon-1.7.0/include',
  '../../vendor/libxkbcommon-1.7.0/src',
  '../../vendor/libxkbcommon-1.7.0/src/xkbcomp',
)

xkbcommon_sources = [
  files(
    '../../vendor/libxkbcommon-1.7.0/src/compose/parser.c',
    '../../vendor/libxkbcommon-1.7.0/src/compose/paths.c',
    '../../vendor/libxkbcommon-1.7.0/src/compose/state.c',
    '../../vendor/libxkbcommon-1.7.0/src/compose/table.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/action.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/ast-build.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/compat.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/expr.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/include.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/keycodes.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/keymap.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/keymap-dump.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/keywords.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/rules.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/scanner.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/symbols.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/types.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/vmod.c',
    '../../vendor/libxkbcommon-1.7.0/src/xkbcomp/xkbcomp.c',
    '../../vendor/libxkbcommon-1.7.0/src/atom.c',
    '../../vendor/libxkbcommon-1.7.0/src/context.c',
    '../../vendor/libxkbcommon-1.7.0/src/context-priv.c',
    '../../vendor/libxkbcommon-1.7.0/src/keysym.c',
    '../../vendor/libxkbcommon-1.7.0/src/keysym-utf.c',
    '../../vendor/libxkbcommon-1.7.0/src/keymap.c',
    '../../vendor/libxkbcommon-1.7.0/src/keymap-priv.c',
    '../../vendor/libxkbcommon-1.7.0/src/state.c',
    '../../vendor/libxkbcommon-1.7.0/src/text.c',
    '../../vendor/libxkbcommon-1.7.0/src/utf8.c',
    '../../vendor/libxkbcommon-1.7.0/src/utils.c',
  ),
  xkbcommon_parser,
  musl_gen_headers,
]

xkbcommon_c_args = silt_arm64_cpu_args + [
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  '-fPIC',
  '-Os',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-include', source_root / 'ports/libxkbcommon/config.h',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-function',
  '-Wno-implicit-fallthrough',
  '-Wno-missing-field-initializers',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

silt_xkbcommon = static_library(
  'silt-xkbcommon',
  xkbcommon_sources,
  include_directories: xkbcommon_includes,
  c_args: xkbcommon_c_args,
  install: false,
)

silt_xkbcommon_so = custom_target(
  'silt-xkbcommon-so',
  output: 'libxkbcommon.so.0',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libxkbcommon.so.0',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_xkbcommon,
    '-Wl,--no-whole-archive',
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_xkbcommon, silt_musl_so, ld_silt_so],
  build_by_default: true,
)

silt_lib_targets += {'libxkbcommon.so.0': silt_xkbcommon_so}
silt_lib_names += ['libxkbcommon.so.0']

xkbcommon_include_dir = include_directories('../../vendor/libxkbcommon-1.7.0/include')
