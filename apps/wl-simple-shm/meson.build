wl_simple_shm_c_args = musl_app_c_args + [
  '-fPIE',
  '-Wno-unused-parameter',
  '-I' + source_root / 'ports/wayland/include',
  '-I' + source_root / 'vendor/wayland-1.23.1/src',
  '-I' + meson.project_build_root() / 'ports/wayland',
  '-I' + source_root / 'ports/wayland-protocols',
  '-I' + meson.project_build_root() / 'ports/wayland-protocols',
]

wl_simple_shm_o = custom_target(
  'silt-wl-simple-shm-object',
  input: ['main.c', xdg_shell_client_h, wayland_client_protocol_h, musl_gen_headers],
  output: 'silt_wl_simple_shm.o',
  depfile: 'silt_wl_simple_shm.o.d',
  command: [
    cross_cc,
  ] + wl_simple_shm_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

wl_simple_shm_app = custom_target(
  'silt-wl-simple-shm-app',
  input: [wl_simple_shm_o, xdg_shell_protocol_o],
  output: 'wl-simple-shm',
  command: [
    cross_cc,
  ] + silt_dyn_pie_link_args + [
    '@INPUT@',
    silt_musl_crt_objs,
    silt_wayland_client_so,
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [
    silt_musl_crt_objs,
    silt_wayland_client_so,
    silt_libffi_so,
    silt_musl_so,
    ld_silt_so,
  ],
  build_by_default: true,
)

silt_app_targets += {'wl-simple-shm': wl_simple_shm_app}
silt_app_names += ['wl-simple-shm']
