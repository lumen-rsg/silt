wl_term_c_args = musl_app_c_args + [
  '-fPIE',
  '-Wno-unused-parameter',
  '-I' + source_root / 'ports/wayland/include',
  '-I' + source_root / 'vendor/wayland-1.23.1/src',
  '-I' + meson.project_build_root() / 'ports/wayland',
  '-I' + source_root / 'ports/libxkbcommon/include',
  '-I' + source_root / 'vendor/libxkbcommon-1.7.0/include',
  '-I' + source_root / 'ports/wayland-protocols',
  '-I' + meson.project_build_root() / 'ports/wayland-protocols',
  '-idirafter', neva_source_root / 'apps',
  '-idirafter', neva_source_root / 'ports',
]

wl_term_o = custom_target(
  'silt-wl-term-object',
  input: ['main.c', xdg_shell_client_h, wayland_client_protocol_h, musl_gen_headers],
  output: 'silt_wl_term.o',
  depfile: 'silt_wl_term.o.d',
  command: [
    cross_cc,
  ] + wl_term_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

wl_term_app = custom_target(
  'silt-wl-term-app',
  input: [wl_term_o, xdg_shell_protocol_o],
  output: 'wl-term',
  command: [
    cross_cc,
  ] + silt_dyn_pie_link_args + [
    '@INPUT@',
    silt_musl_crt_objs,
    silt_wayland_client_so,
    silt_xkbcommon_so,
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_musl_crt_objs,
    silt_wayland_client_so,
    silt_xkbcommon_so,
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
  ],
  build_by_default: true,
)

silt_app_targets += {'wl-term': wl_term_app}
silt_app_names += ['wl-term']
