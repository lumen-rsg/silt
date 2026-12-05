app_object = custom_target(
  'silt-unique-wm-object',
  input: 'wm.c',
  output: 'silt_unique_wm.o',
  depfile: 'silt_unique_wm.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'libs/gui',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-unique-wm-app',
  input: app_object,
  output: 'wm.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_unique_app_targets += {'wm': app_target}
