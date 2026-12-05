svc_object = custom_target(
  'silt-service-named-object',
  input: 'named.c',
  output: 'silt_service_named.o',
  depfile: 'silt_service_named.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
svc_app = custom_target(
  'silt-service-named-app',
  input: svc_object,
  output: 'named.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'named': svc_app}
