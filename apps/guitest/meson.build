app_object = custom_target(
  'silt-unique-guitest-object',
  input: 'guitest.c',
  output: 'silt_unique_guitest.o',
  depfile: 'silt_unique_guitest.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'libs/gui',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-unique-guitest-app',
  input: app_object,
  output: 'guitest.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_unique_app_targets += {'guitest': app_target}
