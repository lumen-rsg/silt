svc_object = custom_target(
  'silt-service-netd-object',
  input: 'netd.c',
  output: 'silt_service_netd.o',
  depfile: 'silt_service_netd.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
svc_app = custom_target(
  'silt-service-netd-app',
  input: svc_object,
  output: 'netd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'netd': svc_app}
