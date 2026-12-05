ttyd_sources = [
  'line_discipline',
  'controller',
  'master',
  'slave',
  'main',
]

ttyd_objects = []
foreach src : ttyd_sources
  ttyd_objects += [
    custom_target(
      'silt-service-ttyd-' + src + '-object',
      input: src + '.c',
      output: 'silt_service_ttyd_' + src + '.o',
      depfile: 'silt_service_ttyd_' + src + '.o.d',
      command: [
        cross_cc,
      ] + neva_service_c_args + [
        '-I' + source_root / 'services/ttyd',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

ttyd_app = custom_target(
  'silt-service-ttyd-app',
  input: ttyd_objects,
  output: 'ttyd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'ttyd': ttyd_app}
