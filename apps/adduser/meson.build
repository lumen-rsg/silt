app_object = custom_target(
  'silt-unique-adduser-object',
  input: 'adduser.c',
  output: 'silt_unique_adduser.o',
  depfile: 'silt_unique_adduser.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-unique-adduser-app',
  input: app_object,
  output: 'adduser.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_unique_app_targets += {'adduser': app_target}
