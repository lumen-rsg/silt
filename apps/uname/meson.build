app_object = custom_target(
  'silt-uname-object',
  input: 'uname.c',
  output: 'silt_uname.o',
  depfile: 'silt_uname.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-uname-app',
  input: app_object,
  output: 'uname.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'uname': app_target}
silt_app_names += ['uname']
