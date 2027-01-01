if silt_headless
  vi_objects = []
  foreach source_name : ['buffer', 'render', 'file_io', 'modes', 'main']
    output_name = 'silt_vi_' + source_name + '.o'
    vi_objects += [
      custom_target(
        'silt-vi-' + source_name + '-object',
        input: [source_name + '.c', musl_gen_headers],
        output: output_name,
        depfile: output_name + '.d',
        command: [
          cross_cc,
        ] + silt_musl_app_c_args + [
          '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
          '-c', '@INPUT0@', '-o', '@OUTPUT@',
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
      silt_musl_crt_objs,
      '@INPUT@',
      '--start-group',
      silt_musl_static_link_libs,
      '--end-group',
      '-o', '@OUTPUT@',
    ],
    depends: [silt_musl_crt_objs, silt_musl_static_lib],
  )
else
  vi_objects = []
  foreach source_name : ['buffer', 'render', 'file_io', 'modes', 'main']
    output_name = 'silt_vi_' + source_name + '.o'
    vi_objects += [
      custom_target(
        'silt-vi-' + source_name + '-object',
        input: [source_name + '.c', musl_gen_headers],
        output: output_name,
        depfile: output_name + '.d',
        command: [
          cross_cc,
        ] + silt_musl_app_c_args + [
          '-fPIE',
          '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
          '-c', '@INPUT0@', '-o', '@OUTPUT@',
        ],
      ),
    ]
  endforeach

  app_target = custom_target(
    'silt-vi-app',
    input: vi_objects,
    output: 'vi.elf',
    command: [
      cross_cc,
    ] + silt_dyn_pie_link_args + [
      '@INPUT@', silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path, '-o', '@OUTPUT@',
    ],
    depends: [silt_musl_crt_objs, silt_musl_so, ld_silt_so],
  )
endif
silt_app_targets += {'vi': app_target}
silt_app_names += ['vi']
