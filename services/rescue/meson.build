svc_object = custom_target(
  'silt-service-rescue-object',
  input: 'rescue.c',
  output: 'silt_service_rescue.o',
  depfile: 'silt_service_rescue.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
svc_app = custom_target(
  'silt-service-rescue-app',
  input: svc_object,
  output: 'rescue.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'rescue': svc_app}
