silt_nsh_object = custom_target(
  'silt-nsh-object',
  input: 'shell.c',
  output: 'silt_nsh.o',
  depfile: 'silt_nsh.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'libs/libsilt',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
silt_nsh_app = custom_target(
  'silt-nsh-app',
  input: [silt_nsh_object, libsilt_process_object],
  output: 'shell.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
