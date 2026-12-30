if silt_headless
  app_object = custom_target(
    'silt-shutdown-object',
    input: ['power.c'],
    output: 'silt_shutdown.o',
    depfile: 'silt_shutdown.o.d',
    command: [
      cross_cc,
    ] + silt_app_c_args + [
      '-DSILT_POWER_HEADLESS=1',
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT0@', '-o', '@OUTPUT@',
    ],
  )
  app_target = custom_target(
    'silt-shutdown-app',
    input: app_object,
    output: 'shutdown.elf',
    command: [
      cross_ld,
    ] + silt_app_link_args + [
      '@INPUT@', silt_libc, neva_libneva, '-o', '@OUTPUT@',
    ],
    depends: [silt_libc],
  )
else
  app_object = custom_target(
    'silt-shutdown-object',
    input: ['power.c', musl_gen_headers],
    output: 'silt_shutdown.o',
    depfile: 'silt_shutdown.o.d',
    command: [
      cross_cc,
    ] + silt_musl_app_c_args + [
      '-fPIE',
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT0@', '-o', '@OUTPUT@',
    ],
  )
  app_target = custom_target(
    'silt-shutdown-app',
    input: app_object,
    output: 'shutdown.elf',
    command: [
      cross_cc,
    ] + silt_dyn_pie_link_args + [
      '@INPUT@', silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path, '-o', '@OUTPUT@',
    ],
    depends: [silt_musl_crt_objs, silt_musl_so, ld_silt_so],
  )
endif
silt_app_targets += {'shutdown': app_target}
silt_app_names += ['shutdown']
