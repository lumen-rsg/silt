waylandd_c_args = musl_app_c_args + [
  '-fPIE',
  '-Wno-unused-parameter',
  '-idirafter', neva_source_root / 'apps',
  '-idirafter', neva_source_root / 'ports',
  '-I' + source_root / 'ports/wayland/include',
  '-I' + source_root / 'vendor/wayland-1.23.1/src',
  '-I' + meson.project_build_root() / 'ports/wayland',
  '-I' + source_root / 'ports/libxkbcommon/include',
  '-I' + source_root / 'vendor/libxkbcommon-1.7.0/include',
  '-I' + source_root / 'ports/wayland-protocols',
  '-I' + meson.project_build_root() / 'ports/wayland-protocols',
]

waylandd_sources = [
  'backend.c',
  'compositor.c',
  'xdg_shell.c',
  'seat.c',
  'data_device.c',
  'main.c',
]

waylandd_objects = []
foreach src_name : waylandd_sources
  obj_name = 'silt_waylandd_' + src_name.underscorify() + '.o'
  waylandd_objects += [
    custom_target(
      'silt-waylandd-' + src_name.underscorify(),
      input: [src_name, xdg_shell_server_h, wayland_server_protocol_h, musl_gen_headers],
      output: obj_name,
      depfile: obj_name + '.d',
      command: [
        cross_cc,
      ] + waylandd_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT0@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

waylandd_app = custom_target(
  'silt-waylandd-app',
  input: waylandd_objects + [xdg_shell_protocol_o],
  output: 'waylandd',
  command: [
    cross_cc,
  ] + silt_dyn_pie_link_args + [
    '@INPUT@',
    silt_musl_crt_objs,
    silt_wayland_server_so,
    silt_xkbcommon_so,
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_musl_crt_objs,
    silt_wayland_server_so,
    silt_xkbcommon_so,
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
  ],
  build_by_default: true,
)

silt_app_targets += {'waylandd': waylandd_app}
silt_app_names += ['waylandd']
