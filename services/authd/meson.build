svc_objects = []
foreach source_name : ['authd', 'crypt_sha']
  output_name = 'silt_service_' + source_name + '.o'
  svc_objects += [
    custom_target(
      'silt-service-' + source_name + '-object',
      input: source_name + '.c',
      output: output_name,
      depfile: output_name + '.d',
      command: [
        cross_cc,
      ] + neva_service_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach
svc_app = custom_target(
  'silt-service-authd-app',
  input: svc_objects,
  output: 'authd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'authd': svc_app}
