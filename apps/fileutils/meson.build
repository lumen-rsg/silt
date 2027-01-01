if silt_headless
  app_object = custom_target(
    'silt-fileutils-object',
    input: ['fileutils.c', musl_gen_headers],
    output: 'silt_fileutils.o',
    depfile: 'silt_fileutils.o.d',
    command: [
      cross_cc,
    ] + silt_musl_app_c_args + [
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT0@', '-o', '@OUTPUT@',
    ],
  )
  app_target = custom_target(
    'silt-fileutils-app',
    input: app_object,
    output: 'fileutils.elf',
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
  app_object = custom_target(
    'silt-fileutils-object',
    input: ['fileutils.c', musl_gen_headers],
    output: 'silt_fileutils.o',
    depfile: 'silt_fileutils.o.d',
    command: [
      cross_cc,
    ] + silt_musl_app_c_args + [
      '-fPIE',
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT0@', '-o', '@OUTPUT@',
    ],
  )
  app_target = custom_target(
    'silt-fileutils-app',
    input: app_object,
    output: 'fileutils.elf',
    command: [
      cross_cc,
    ] + silt_dyn_pie_link_args + [
      '@INPUT@', silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path, '-o', '@OUTPUT@',
    ],
    depends: [silt_musl_crt_objs, silt_musl_so, ld_silt_so],
  )
endif
silt_app_targets += {'fileutils': app_target}
silt_app_names += ['fileutils']
