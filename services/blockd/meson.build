blockd_object = custom_target(
  'silt-service-blockd-object',
  input: 'blockd.c',
  output: 'silt_service_blockd.o',
  depfile: 'silt_service_blockd.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'services/blockd',
    '-UNEVA_SILT_RAM',
    '-DNEVA_SILT_RAM=0',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
blockd_app = custom_target(
  'silt-service-blockd-app',
  input: blockd_object,
  output: 'blockd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'blockd': blockd_app}

silt_ram_image_object = custom_target(
  'silt-services-ram-image-object',
  input: silt_rootfs,
  output: 'silt_services_ram_image.o',
  command: [
    python,
    neva_source_root / 'tools/embed_ram_image.py',
    cross_cc,
    '@INPUT@',
    '@OUTPUT@',
  ],
)
blockd_ram_object = custom_target(
  'silt-service-blockd-ram-object',
  input: 'blockd.c',
  output: 'silt_service_blockd_ram.o',
  depfile: 'silt_service_blockd_ram.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'services/blockd',
    '-UNEVA_SILT_RAM', '-UNEVA_SILT_MINIMAL',
    '-DNEVA_SILT_RAM=1', '-DNEVA_SILT_MINIMAL=1',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
silt_blockd_ram_app = custom_target(
  'silt-service-blockd-ram-app',
  input: [blockd_ram_object, silt_ram_image_object],
  output: 'blockd-ram.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)

silt_dw_sd_test = executable(
  'silt_dw_sd_test',
  files('test_dw_sd.c', 'dw_sd.c'),
  native: true,
  c_args: service_host_c_args,
  install: false,
)
test('dw-sd-protocol', silt_dw_sd_test, suite: ['silt', 'services'])
