compositor_devices_object = custom_target(
  'silt-compositor-devices-object',
  input: 'compositor_devices.c',
  output: 'silt_compositor_devices.o',
  depfile: 'silt_compositor_devices.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
compositord_object = custom_target(
  'silt-service-compositord-object',
  input: 'compositord.c',
  output: 'silt_service_compositord.o',
  depfile: 'silt_service_compositord.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'services/compositord',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
compositord_app = custom_target(
  'silt-service-compositord-app',
  input: [compositord_object, compositor_devices_object],
  output: 'compositord.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'compositord': compositord_app}
