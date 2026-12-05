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

vfsd_sources = [
  'resolve',
  'namespace',
  'private_tmp',
  'synthetic',
  'main',
]
vfsd_objects = [vfsd_manifest_object]
foreach src : vfsd_sources
  vfsd_objects += [
    custom_target(
      'silt-service-vfsd-' + src + '-object',
      input: src + '.c',
      output: 'silt_service_vfsd_' + src + '.o',
      depfile: 'silt_service_vfsd_' + src + '.o.d',
      command: [
        cross_cc,
      ] + neva_service_c_args + [
        '-I' + source_root / 'services/vfsd',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

vfsd_app = custom_target(
  'silt-service-vfsd-app',
  input: vfsd_objects,
  output: 'vfsd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'vfsd': vfsd_app}
