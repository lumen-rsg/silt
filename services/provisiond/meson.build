svc_object = custom_target(
  'silt-service-provisiond-object',
  input: 'provisiond.c',
  output: 'silt_service_provisiond.o',
  depfile: 'silt_service_provisiond.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
svc_app = custom_target(
  'silt-service-provisiond-app',
  input: svc_object,
  output: 'provisiond.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'provisiond': svc_app}
