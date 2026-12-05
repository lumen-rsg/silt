wayland_scanner = find_program('wayland-scanner')

xdg_shell_client_h = custom_target(
  'xdg-shell-client-protocol-h',
  input: 'xdg-shell.xml',
  output: 'xdg-shell-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)

xdg_shell_server_h = custom_target(
  'xdg-shell-server-protocol-h',
  input: 'xdg-shell.xml',
  output: 'xdg-shell-server-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)

xdg_shell_protocol_c = custom_target(
  'xdg-shell-protocol-c',
  input: 'xdg-shell.xml',
  output: 'xdg-shell-protocol.c',
  command: [wayland_scanner, 'public-code', '@INPUT@', '@OUTPUT@'],
)

xdg_shell_protocol_o = custom_target(
  'xdg-shell-protocol-o',
  input: [xdg_shell_protocol_c, xdg_shell_client_h, wayland_client_protocol_h, musl_gen_headers],
  output: 'xdg-shell-protocol.o',
  depfile: 'xdg-shell-protocol.o.d',
  command: [
    cross_cc,
  ] + musl_app_c_args + [
    '-fPIC',
    '-Wno-unused-parameter',
    '-I' + source_root / 'ports/wayland/include',
    '-I' + source_root / 'vendor/wayland-1.23.1/src',
    '-I' + meson.project_build_root() / 'ports/wayland',
    '-I' + meson.current_build_dir(),
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)
