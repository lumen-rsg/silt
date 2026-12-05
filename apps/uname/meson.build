app_object = custom_target(
  'silt-uname-object',
  input: 'uname.c',
  output: 'silt_uname.o',
  depfile: 'silt_uname.o.d',
  command: [
    cross_cc,
  ] + silt_app_c_args + [
    '-fPIE',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
app_target = custom_target(
  'silt-uname-app',
  input: app_object,
  output: 'uname.elf',
  command: [
    cross_cc,
  ] + silt_dyn_pie_link_args + [
    '@INPUT@', silt_crt_pic, silt_libc_so, libgcc_path, '-o', '@OUTPUT@',
  ],
  depends: [silt_crt_pic, silt_libc_so],
)
silt_app_targets += {'uname': app_target}
silt_app_names += ['uname']
