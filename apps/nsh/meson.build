silt_nsh_objects = []
foreach source_name : ['jobs', 'self_tests', 'exec', 'dyn_exec', 'main']
  output_name = 'silt_nsh_' + source_name + '.o'
  silt_nsh_objects += [
    custom_target(
      'silt-nsh-' + source_name + '-object',
      input: source_name + '.c',
      output: output_name,
      depfile: output_name + '.d',
      command: [
        cross_cc,
      ] + neva_service_c_args + [
        '-I' + source_root / 'libs/libsilt',
        '-I' + source_root / 'include/silt',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

silt_nsh_app = custom_target(
  'silt-nsh-app',
  input: silt_nsh_objects + [libsilt_process_object],
  output: 'shell.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
