vfsd_manifest_object = custom_target(
  'silt-vfsd-manifest-object',
  input: '../initd/src/manifest.c',
  output: 'silt_vfsd_manifest.o',
  depfile: 'silt_vfsd_manifest.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
vfsd_object = custom_target(
  'silt-service-vfsd-object',
  input: 'vfsd.c',
  output: 'silt_service_vfsd.o',
  depfile: 'silt_service_vfsd.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
vfsd_app = custom_target(
  'silt-service-vfsd-app',
  input: [vfsd_object, vfsd_manifest_object],
  output: 'vfsd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'vfsd': vfsd_app}
