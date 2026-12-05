sessiond_sources = [
  'spawn',
  'catalog',
  'recovery',
  'main',
]

sessiond_objects = []
foreach src : sessiond_sources
  sessiond_objects += [
    custom_target(
      'silt-service-sessiond-' + src + '-object',
      input: src + '.c',
      output: 'silt_service_sessiond_' + src + '.o',
      depfile: 'silt_service_sessiond_' + src + '.o.d',
      command: [
        cross_cc,
      ] + neva_service_c_args + [
        '-I' + source_root / 'services/sessiond',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

sessiond_app = custom_target(
  'silt-service-sessiond-app',
  input: sessiond_objects,
  output: 'sessiond.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'sessiond': sessiond_app}
