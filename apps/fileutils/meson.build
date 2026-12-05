app_object = custom_target(
  'silt-fileutils-object',
  input: 'fileutils.c',
  output: 'silt_fileutils.o',
  depfile: 'silt_fileutils.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-fileutils-app',
  input: app_object,
  output: 'fileutils.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'fileutils': app_target}
silt_app_names += ['fileutils']
