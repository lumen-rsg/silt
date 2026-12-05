app_object = custom_target(
  'silt-meminfo-object',
  input: 'meminfo.c',
  output: 'silt_meminfo.o',
  depfile: 'silt_meminfo.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-meminfo-app',
  input: app_object,
  output: 'meminfo.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'meminfo': app_target}
silt_app_names += ['meminfo']
