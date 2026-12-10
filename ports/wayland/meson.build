wayland_root = source_root / 'vendor/wayland-1.26.0'
if not fs.is_file(wayland_root / 'src/wayland-client.c')
  error(
    'wayland sources are not prepared; run tools/prepare_wayland.py before meson setup',
  )
endif

wayland_scanner = find_program('wayland-scanner', native: true)
wayland_xml = files('../../vendor/wayland-1.26.0/protocol/wayland.xml')

wayland_client_protocol_h = custom_target(
  'wayland-client-protocol-h',
  input: wayland_xml,
  output: 'wayland-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)

wayland_server_protocol_h = custom_target(
  'wayland-server-protocol-h',
  input: wayland_xml,
  output: 'wayland-server-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)

wayland_protocol_c = custom_target(
  'wayland-protocol-c',
  input: wayland_xml,
  output: 'wayland-protocol.c',
  command: [wayland_scanner, 'public-code', '@INPUT@', '@OUTPUT@'],
)

wayland_includes = include_directories(
  '.',
  'include',
  '../../vendor/wayland-1.26.0/src',
  '../libffi/include',
  '../../vendor/libffi-3.4.6/src/aarch64',
)

wayland_c_args = [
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
  '-include', source_root / 'ports/wayland/config.h',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-function',
  '-Wno-deprecated-declarations',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

silt_wayland_private = static_library(
  'silt-wayland-private',
  [
    files(
      '../../vendor/wayland-1.26.0/src/connection.c',
      '../../vendor/wayland-1.26.0/src/wayland-os.c',
      '../../vendor/wayland-1.26.0/src/wayland-util.c',
    ),
    wayland_protocol_c,
    wayland_client_protocol_h,
    wayland_server_protocol_h,
    musl_gen_headers,
  ],
  include_directories: wayland_includes,
  c_args: wayland_c_args,
  install: false,
)

silt_wayland_client = static_library(
  'silt-wayland-client',
  [
    files('../../vendor/wayland-1.26.0/src/wayland-client.c'),
    wayland_client_protocol_h,
    musl_gen_headers,
  ],
  include_directories: wayland_includes,
  c_args: wayland_c_args,
  install: false,
)

silt_wayland_server = static_library(
  'silt-wayland-server',
  [
    files(
      '../../vendor/wayland-1.26.0/src/wayland-server.c',
      '../../vendor/wayland-1.26.0/src/wayland-shm.c',
      '../../vendor/wayland-1.26.0/src/event-loop.c',
    ),
    wayland_server_protocol_h,
    musl_gen_headers,
  ],
  include_directories: wayland_includes,
  c_args: wayland_c_args,
  install: false,
)

silt_wayland_client_so = custom_target(
  'silt-wayland-client-so',
  output: 'libwayland-client.so.0',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libwayland-client.so.0',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_wayland_client,
    silt_wayland_private,
    '-Wl,--no-whole-archive',
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_wayland_client, silt_wayland_private, silt_libffi_so, silt_musl_so, ld_silt_so],
  build_by_default: true,
)

silt_wayland_server_so = custom_target(
  'silt-wayland-server-so',
  output: 'libwayland-server.so.0',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libwayland-server.so.0',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_wayland_server,
    silt_wayland_private,
    '-Wl,--no-whole-archive',
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_wayland_server, silt_wayland_private, silt_libffi_so, silt_musl_so, ld_silt_so],
  build_by_default: true,
)

wayland_egl_includes = include_directories(
  '.',
  'include',
  '../../vendor/wayland-1.26.0/src',
  '../../vendor/wayland-1.26.0/egl',
)

silt_wayland_egl = static_library(
  'silt-wayland-egl',
  [
    files('../../vendor/wayland-1.26.0/egl/wayland-egl.c'),
    musl_gen_headers,
  ],
  include_directories: wayland_egl_includes,
  c_args: wayland_c_args,
  install: false,
)

silt_wayland_egl_so = custom_target(
  'silt-wayland-egl-so',
  output: 'libwayland-egl.so.1',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libwayland-egl.so.1',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_wayland_egl,
    '-Wl,--no-whole-archive',
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_wayland_egl, silt_musl_so, ld_silt_so],
  build_by_default: true,
)

silt_lib_targets += {
  'libwayland-client.so.0': silt_wayland_client_so,
  'libwayland-server.so.0': silt_wayland_server_so,
  'libwayland-egl.so.1': silt_wayland_egl_so,
}
silt_lib_names += ['libwayland-client.so.0', 'libwayland-server.so.0', 'libwayland-egl.so.1']

wayland_include_dirs = [
  include_directories('include', '../../vendor/wayland-1.26.0/src'),
  wayland_client_protocol_h,
  wayland_server_protocol_h,
]
