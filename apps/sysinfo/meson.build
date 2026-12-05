app_object = custom_target(
  'silt-sysinfo-object',
  input: ['sysinfo.c', musl_gen_headers],
  output: 'silt_sysinfo.o',
  depfile: 'silt_sysinfo.o.d',
  command: [
    cross_cc,
  ] + silt_musl_app_c_args + [
    '-fPIE',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-sysinfo-app',
  input: app_object,
  output: 'sysinfo.elf',
  command: [
    cross_cc,
  ] + silt_dyn_pie_link_args + [
    '@INPUT@', silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path, '-o', '@OUTPUT@',
  ],
  depends: [silt_musl_crt_objs, silt_musl_so, ld_silt_so],
)
silt_app_targets += {'sysinfo': app_target}
silt_app_names += ['sysinfo']
