app_object = custom_target(
  'silt-ps-object',
  input: 'ps.c',
  output: 'silt_ps.o',
  depfile: 'silt_ps.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-ps-app',
  input: app_object,
  output: 'ps.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'ps': app_target}
silt_app_names += ['ps']
