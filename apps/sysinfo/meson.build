app_object = custom_target(
  'silt-sysinfo-object',
  input: 'sysinfo.c',
  output: 'silt_sysinfo.o',
  depfile: 'silt_sysinfo.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-fPIE',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-sysinfo-app',
  input: app_object,
  output: 'sysinfo.elf',
  command: [
    cross_cc,
  ] + silt_dyn_pie_link_args + [
    '@INPUT@', silt_crt_pic, silt_libc_so, libgcc_path, '-o', '@OUTPUT@',
  ],
  depends: [silt_crt_pic, silt_libc_so],
)
silt_app_targets += {'sysinfo': app_target}
silt_app_names += ['sysinfo']
