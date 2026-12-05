vi_objects = []
foreach source_name : ['buffer', 'render', 'file_io', 'modes', 'main']
  output_name = 'silt_vi_' + source_name + '.o'
  vi_objects += [
    custom_target(
      'silt-vi-' + source_name + '-object',
      input: source_name + '.c',
      output: output_name,
      depfile: output_name + '.d',
      command: [
        cross_cc,
      ] + silt_app_c_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

app_target = custom_target(
  'silt-vi-app',
  input: vi_objects,
  output: 'vi.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'vi': app_target}
silt_app_names += ['vi']
