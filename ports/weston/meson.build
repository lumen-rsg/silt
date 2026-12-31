weston_root = source_root / 'vendor/weston-14.0.0'
wp_root = source_root / 'vendor/wayland-protocols-1.38'
if not fs.is_file(weston_root / 'libweston/compositor.c')
  error('weston sources are not prepared; run tools/prepare_weston.py before meson setup')
endif
if not fs.is_file(wp_root / 'stable/xdg-shell/xdg-shell.xml')
  error('wayland-protocols sources are not prepared; run tools/prepare_wayland_protocols.py before meson setup')
endif

weston_scanner = find_program('wayland-scanner', native: true)

weston_proto_specs = [
  ['color-management-v1', 'internal', ''],
  ['fullscreen-shell', 'unstable', 'v1'],
  ['fractional-scale', 'staging', 'v1'],
  ['input-method', 'unstable', 'v1'],
  ['input-timestamps', 'unstable', 'v1'],
  ['ivi-application', 'internal', ''],
  ['ivi-hmi-controller', 'internal', ''],
  ['linux-dmabuf', 'unstable', 'v1'],
  ['linux-explicit-synchronization', 'unstable', 'v1'],
  ['presentation-time', 'stable', ''],
  ['pointer-constraints', 'unstable', 'v1'],
  ['relative-pointer', 'unstable', 'v1'],
  ['single-pixel-buffer', 'staging', 'v1'],
  ['tablet', 'unstable', 'v2'],
  ['tearing-control', 'staging', 'v1'],
  ['text-cursor-position', 'internal', ''],
  ['text-input', 'unstable', 'v1'],
  ['viewporter', 'stable', ''],
  ['weston-debug', 'internal', ''],
  ['weston-desktop-shell', 'internal', ''],
  ['weston-output-capture', 'internal', ''],
  ['weston-content-protection', 'internal', ''],
  ['weston-test', 'internal', ''],
  ['weston-touch-calibration', 'internal', ''],
  ['weston-direct-display', 'internal', ''],
  ['xdg-output', 'unstable', 'v1'],
  ['xdg-shell', 'unstable', 'v6'],
  ['xdg-shell', 'stable', ''],
  ['xwayland-shell', 'staging', 'v1'],
]

weston_proto_targets = {}
weston_all_proto_headers = []
foreach p : weston_proto_specs
  pname = p[0]
  pkind = p[1]
  pver = p[2]
  if pkind == 'internal'
    base = pname
    xml = weston_root / 'protocol' / (pname + '.xml')
  elif pkind == 'stable'
    base = pname
    xml = wp_root / 'stable' / pname / (pname + '.xml')
  elif pkind == 'unstable'
    base = pname + '-unstable-' + pver
    xml = wp_root / 'unstable' / pname / (base + '.xml')
  else
    base = pname + '-' + pver
    xml = wp_root / 'staging' / pname / (base + '.xml')
  endif

  ch = custom_target(
    'weston-' + base + '-client-h',
    input: xml,
    output: base + '-client-protocol.h',
    command: [weston_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )
  sh = custom_target(
    'weston-' + base + '-server-h',
    input: xml,
    output: base + '-server-protocol.h',
    command: [weston_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
  )
  pc = custom_target(
    'weston-' + base + '-protocol-c',
    input: xml,
    output: base + '-protocol.c',
    command: [weston_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
  )
  weston_proto_targets += {
    base + '-client-h': ch,
    base + '-server-h': sh,
    base + '-c': pc,
  }
  weston_all_proto_headers += [ch, sh]
endforeach

weston_includes = include_directories(
  '.',
  'include',
  '../../vendor/weston-14.0.0',
  '../../vendor/weston-14.0.0/include',
  '../../vendor/weston-14.0.0/libweston',
  '../../vendor/wayland-1.26.0/src',
  '../wayland/include',
  '../../vendor/libxkbcommon-1.7.0/include',
  '../pixman/include',
  '../../vendor/pixman-0.44.2/pixman',
)

weston_c_args = silt_arm64_cpu_args + [
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  '-fPIC',
  '-O2',
  '-D_GNU_SOURCE',
  '-fvisibility=hidden',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-include', source_root / 'ports/weston/config.h',
  '-I' + meson.project_build_root() / 'ports/wayland',
  '-I' + meson.current_build_dir(),
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-function',
  '-Wno-missing-field-initializers',
  '-Wno-unused-but-set-variable',
  '-Wno-implicit-fallthrough',
  '-Wno-pedantic',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

silt_weston_shared = static_library(
  'silt-weston-shared',
  [
    files(
      '../../vendor/weston-14.0.0/shared/config-parser.c',
      '../../vendor/weston-14.0.0/shared/option-parser.c',
      '../../vendor/weston-14.0.0/shared/file-util.c',
      '../../vendor/weston-14.0.0/shared/os-compatibility.c',
      '../../vendor/weston-14.0.0/shared/process-util.c',
      '../../vendor/weston-14.0.0/shared/hash.c',
      '../../vendor/weston-14.0.0/shared/matrix.c',
    ),
    musl_gen_headers,
  ],
  include_directories: weston_includes,
  c_args: weston_c_args,
  install: false,
)

libweston_sources = [
  files(
    '../../vendor/weston-14.0.0/libweston/animation.c',
    '../../vendor/weston-14.0.0/libweston/auth.c',
    '../../vendor/weston-14.0.0/libweston/bindings.c',
    '../../vendor/weston-14.0.0/libweston/clipboard.c',
    '../../vendor/weston-14.0.0/libweston/color.c',
    '../../vendor/weston-14.0.0/libweston/color-properties.c',
    '../../vendor/weston-14.0.0/libweston/color-management.c',
    '../../vendor/weston-14.0.0/libweston/color-noop.c',
    '../../vendor/weston-14.0.0/libweston/color-profile-param-builder.c',
    '../../vendor/weston-14.0.0/libweston/compositor.c',
    '../../vendor/weston-14.0.0/libweston/content-protection.c',
    '../../vendor/weston-14.0.0/libweston/data-device.c',
    '../../vendor/weston-14.0.0/libweston/drm-formats.c',
    '../../vendor/weston-14.0.0/libweston/id-number-allocator.c',
    '../../vendor/weston-14.0.0/libweston/input.c',
    '../../vendor/weston-14.0.0/libweston/linux-dmabuf.c',
    '../../vendor/weston-14.0.0/libweston/linux-explicit-synchronization.c',
    '../../vendor/weston-14.0.0/libweston/linux-sync-file.c',
    '../../vendor/weston-14.0.0/libweston/log.c',
    '../../vendor/weston-14.0.0/libweston/noop-renderer.c',
    '../../vendor/weston-14.0.0/libweston/output-capture.c',
    '../../vendor/weston-14.0.0/libweston/pixel-formats.c',
    '../../vendor/weston-14.0.0/libweston/pixman-renderer.c',
    '../../vendor/weston-14.0.0/libweston/plugin-registry.c',
    '../../vendor/weston-14.0.0/libweston/screenshooter.c',
    '../../vendor/weston-14.0.0/libweston/timeline.c',
    '../../vendor/weston-14.0.0/libweston/touch-calibration.c',
    '../../vendor/weston-14.0.0/libweston/weston-log-wayland.c',
    '../../vendor/weston-14.0.0/libweston/weston-log-file.c',
    '../../vendor/weston-14.0.0/libweston/weston-log-flight-rec.c',
    '../../vendor/weston-14.0.0/libweston/weston-log.c',
    '../../vendor/weston-14.0.0/libweston/weston-direct-display.c',
    '../../vendor/weston-14.0.0/libweston/desktop/libweston-desktop.c',
    '../../vendor/weston-14.0.0/libweston/desktop/client.c',
    '../../vendor/weston-14.0.0/libweston/desktop/seat.c',
    '../../vendor/weston-14.0.0/libweston/desktop/surface.c',
    '../../vendor/weston-14.0.0/libweston/desktop/xwayland.c',
    '../../vendor/weston-14.0.0/libweston/desktop/xdg-shell.c',
    '../../vendor/weston-14.0.0/libweston/desktop/xdg-shell-v6.c',
    '../../vendor/weston-14.0.0/libweston/shell-utils/shell-utils.c',
  ),
  weston_proto_targets['color-management-v1-c'],
  weston_proto_targets['linux-dmabuf-unstable-v1-c'],
  weston_proto_targets['linux-explicit-synchronization-unstable-v1-c'],
  weston_proto_targets['input-method-unstable-v1-c'],
  weston_proto_targets['input-timestamps-unstable-v1-c'],
  weston_proto_targets['presentation-time-c'],
  weston_proto_targets['pointer-constraints-unstable-v1-c'],
  weston_proto_targets['relative-pointer-unstable-v1-c'],
  weston_proto_targets['single-pixel-buffer-v1-c'],
  weston_proto_targets['tearing-control-v1-c'],
  weston_proto_targets['text-cursor-position-c'],
  weston_proto_targets['text-input-unstable-v1-c'],
  weston_proto_targets['weston-touch-calibration-c'],
  weston_proto_targets['weston-content-protection-c'],
  weston_proto_targets['viewporter-c'],
  weston_proto_targets['xdg-output-unstable-v1-c'],
  weston_proto_targets['weston-debug-c'],
  weston_proto_targets['weston-direct-display-c'],
  weston_proto_targets['weston-output-capture-c'],
  weston_proto_targets['tablet-unstable-v2-c'],
  weston_proto_targets['xdg-shell-unstable-v6-c'],
  weston_proto_targets['xdg-shell-c'],
  weston_all_proto_headers,
  wayland_server_protocol_h,
  wayland_client_protocol_h,
  musl_gen_headers,
]

silt_libweston = static_library(
  'silt-libweston',
  libweston_sources,
  include_directories: weston_includes,
  c_args: weston_c_args,
  install: false,
)

silt_libweston_so = custom_target(
  'silt-libweston-so',
  output: 'libweston-14.so.0',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,--gc-sections',
    '-Wl,-soname,libweston-14.so.0',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_libweston,
    silt_weston_shared,
    '-Wl,--no-whole-archive',
    silt_wayland_server_so,
    silt_wayland_client_so,
    silt_pixman_so,
    silt_xkbcommon_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_libweston, silt_wayland_server_so, silt_wayland_client_so,
    silt_pixman_so, silt_xkbcommon_so, silt_musl_so, ld_silt_so,
  ],
  build_by_default: true,
)

libexec_weston_sources = [
  files(
    '../../vendor/weston-14.0.0/frontend/main.c',
    '../../vendor/weston-14.0.0/frontend/text-backend.c',
    '../../vendor/weston-14.0.0/frontend/config-helpers.c',
    '../../vendor/weston-14.0.0/frontend/weston-screenshooter.c',
    'silt_console.c',
  ),
  weston_proto_targets['text-input-unstable-v1-c'],
  weston_proto_targets['input-method-unstable-v1-c'],
  weston_all_proto_headers,
  wayland_server_protocol_h,
  wayland_client_protocol_h,
  musl_gen_headers,
]

silt_libexec_weston = static_library(
  'silt-libexec-weston',
  libexec_weston_sources,
  include_directories: weston_includes,
  c_args: weston_c_args + [
    '-I' + source_root / 'include/silt',
    '-idirafter', neva_source_root / 'apps',
    '-idirafter', neva_source_root / 'ports',
  ],
  install: false,
)

silt_libexec_weston_so = custom_target(
  'silt-libexec-weston-so',
  output: 'libexec_weston.so.0',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,--gc-sections',
    '-Wl,-soname,libexec_weston.so.0',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_libexec_weston,
    '-Wl,--no-whole-archive',
    silt_weston_shared,
    silt_libweston_so,
    silt_wayland_server_so,
    silt_wayland_client_so,
    silt_pixman_so,
    silt_xkbcommon_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_libexec_weston, silt_libweston_so, silt_wayland_server_so,
    silt_wayland_client_so, silt_pixman_so, silt_xkbcommon_so,
    silt_musl_so, ld_silt_so,
  ],
  build_by_default: true,
)

silt_headless_backend = static_library(
  'silt-headless-backend',
  [
    files(
      '../../vendor/weston-14.0.0/libweston/backend-headless/headless.c',
      'silt_headless_stubs.c',
    ),
    weston_all_proto_headers,
    wayland_server_protocol_h,
    wayland_client_protocol_h,
    musl_gen_headers,
  ],
  include_directories: weston_includes,
  c_args: weston_c_args,
  install: false,
)

silt_headless_backend_so = custom_target(
  'silt-headless-backend-so',
  output: 'headless-backend.so',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,--gc-sections',
    '-Wl,-soname,headless-backend.so',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_headless_backend,
    '-Wl,--no-whole-archive',
    silt_libweston_so,
    silt_wayland_server_so,
    silt_pixman_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_headless_backend, silt_libweston_so, silt_wayland_server_so,
    silt_pixman_so, silt_musl_so, ld_silt_so,
  ],
  build_by_default: true,
)

silt_silt_backend = static_library(
  'silt-silt-backend',
  [
    files('silt-backend/silt-backend.c'),
    weston_all_proto_headers,
    wayland_server_protocol_h,
    wayland_client_protocol_h,
    musl_gen_headers,
  ],
  include_directories: weston_includes,
  c_args: weston_c_args + [
    '-I' + source_root / 'include/silt',
    '-idirafter', neva_source_root / 'apps',
    '-idirafter', neva_source_root / 'ports',
  ],
  install: false,
)

silt_silt_backend_so = custom_target(
  'silt-silt-backend-so',
  output: 'silt-backend.so',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,--gc-sections',
    '-Wl,-soname,silt-backend.so',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_silt_backend,
    '-Wl,--no-whole-archive',
    silt_libweston_so,
    silt_wayland_server_so,
    silt_pixman_so,
    silt_xkbcommon_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_silt_backend, silt_libweston_so, silt_wayland_server_so,
    silt_pixman_so, silt_xkbcommon_so, silt_musl_so, ld_silt_so,
  ],
  build_by_default: true,
)

silt_kiosk_shell = static_library(
  'silt-kiosk-shell',
  [
    files(
      '../../vendor/weston-14.0.0/kiosk-shell/kiosk-shell.c',
      '../../vendor/weston-14.0.0/kiosk-shell/kiosk-shell-grab.c',
    ),
    weston_proto_targets['input-method-unstable-v1-c'],
    weston_all_proto_headers,
    wayland_server_protocol_h,
    wayland_client_protocol_h,
    musl_gen_headers,
  ],
  include_directories: weston_includes,
  c_args: weston_c_args,
  install: false,
)

silt_kiosk_shell_so = custom_target(
  'silt-kiosk-shell-so',
  output: 'kiosk-shell.so',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,--gc-sections',
    '-Wl,-soname,kiosk-shell.so',
    '-Wl,--no-undefined',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_kiosk_shell,
    '-Wl,--no-whole-archive',
    silt_weston_shared,
    silt_libexec_weston_so,
    silt_libweston_so,
    silt_wayland_server_so,
    silt_pixman_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_kiosk_shell, silt_libexec_weston_so, silt_libweston_so,
    silt_wayland_server_so, silt_pixman_so, silt_musl_so, ld_silt_so,
  ],
  build_by_default: true,
)

weston_exe_object = custom_target(
  'silt-weston-exe-object',
  input: ['../../vendor/weston-14.0.0/frontend/executable.c', musl_gen_headers],
  output: 'weston_executable.o',
  depfile: 'weston_executable.o.d',
  command: [
    cross_cc,
  ] + weston_c_args + [
    '-fPIE',
    '-I' + source_root / 'ports/weston',
    '-I' + source_root / 'ports/weston/include',
    '-I' + source_root / 'vendor/weston-14.0.0',
    '-I' + source_root / 'vendor/weston-14.0.0/include',
    '-I' + source_root / 'vendor/weston-14.0.0/frontend',
    '-I' + source_root / 'ports/wayland/include',
    '-I' + source_root / 'vendor/wayland-1.26.0/src',
    '-I' + source_root / 'vendor/libxkbcommon-1.7.0/include',
    '-I' + source_root / 'ports/pixman/include',
    '-I' + source_root / 'vendor/pixman-0.44.2/pixman',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

weston_app = custom_target(
  'silt-weston-app',
  input: weston_exe_object,
  output: 'weston.elf',
  command: [
    cross_cc,
  ] + silt_dyn_pie_link_args + [
    '-Wl,--gc-sections',
    '@INPUT@',
    silt_musl_crt_objs,
    silt_libexec_weston_so,
    silt_libweston_so,
    silt_wayland_server_so,
    silt_wayland_client_so,
    silt_pixman_so,
    silt_xkbcommon_so,
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_musl_crt_objs, silt_libexec_weston_so, silt_libweston_so,
    silt_wayland_server_so, silt_wayland_client_so, silt_pixman_so,
    silt_xkbcommon_so, silt_libffi_so, silt_musl_so, ld_silt_so,
  ],
  build_by_default: true,
)

silt_app_targets += {'weston': weston_app}
silt_app_names += ['weston']

silt_lib_targets += {
  'libweston-14.so.0': silt_libweston_so,
  'libexec_weston.so.0': silt_libexec_weston_so,
  'headless-backend.so': silt_headless_backend_so,
  'silt-backend.so': silt_silt_backend_so,
  'kiosk-shell.so': silt_kiosk_shell_so,
}
silt_lib_names += [
  'libweston-14.so.0',
  'libexec_weston.so.0',
  'headless-backend.so',
  'silt-backend.so',
  'kiosk-shell.so',
]
