app_object = custom_target(
  'silt-unique-su-object',
  input: 'su.c',
  output: 'silt_unique_su.o',
  depfile: 'silt_unique_su.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'include/silt',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-unique-su-app',
  input: app_object,
  output: 'su.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_unique_app_targets += {'su': app_target}
