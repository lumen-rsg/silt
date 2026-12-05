app_object = custom_target(
  'silt-unique-passwd-object',
  input: 'passwd.c',
  output: 'silt_unique_passwd.o',
  depfile: 'silt_unique_passwd.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-unique-passwd-app',
  input: app_object,
  output: 'passwd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_unique_app_targets += {'passwd': app_target}
