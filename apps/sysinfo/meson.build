app_object = custom_target(
  'silt-sysinfo-object',
  input: 'sysinfo.c',
  output: 'silt_sysinfo.o',
  depfile: 'silt_sysinfo.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-sysinfo-app',
  input: app_object,
  output: 'sysinfo.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'sysinfo': app_target}
silt_app_names += ['sysinfo']
