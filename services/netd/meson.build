netd_objects = []
foreach source_name : ['virtio', 'ring', 'main']
  output_name = 'silt_service_netd_' + source_name + '.o'
  netd_objects += [
    custom_target(
      'silt-service-netd-' + source_name + '-object',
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
  'silt-service-netd-app',
  input: netd_objects,
  output: 'netd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'netd': svc_app}
