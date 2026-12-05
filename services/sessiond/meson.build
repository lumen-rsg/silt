svc_object = custom_target(
  'silt-service-sessiond-object',
  input: 'sessiond.c',
  output: 'silt_service_sessiond.o',
  depfile: 'silt_service_sessiond.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
svc_app = custom_target(
  'silt-service-sessiond-app',
  input: svc_object,
  output: 'sessiond.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'sessiond': svc_app}
