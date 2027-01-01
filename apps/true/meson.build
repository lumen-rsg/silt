silt_true_object = custom_target(
  'silt-true-object',
  input: ['true.c', musl_gen_headers],
  output: 'silt_true.o',
  depfile: 'silt_true.o.d',
  command: [
    cross_cc,
  ] + silt_musl_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)
# /bin/true is also Neva's bounded two-page PagerFile execution fixture.
# Keep that dedicated probe image minimal; it does not use descriptors.
silt_true_app = custom_target(
  'silt-true-app',
  input: [silt_true_object, libsilt_true_probes_object],
  output: 'true.elf',
  command: [
    cross_ld,
  ] + silt_app_link_args + [
    '--undefined=pager_exec_probe',
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'true': silt_true_app}
silt_app_names += ['true']
