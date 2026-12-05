app_object = custom_target(
  'silt-vi-object',
  input: 'vi.c',
  output: 'silt_vi.o',
  depfile: 'silt_vi.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-vi-app',
  input: app_object,
  output: 'vi.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'vi': app_target}
silt_app_names += ['vi']
