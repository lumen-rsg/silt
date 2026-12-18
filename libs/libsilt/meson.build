libsilt_process_object = custom_target(
  'silt-nsh-process-object',
  input: 'process.c',
  output: 'silt_nsh_process.o',
  depfile: 'silt_nsh_process.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

libsilt_true_probes_object = custom_target(
  'silt-libsilt-true-probes-object',
  input: 'arch/' + silt_arch + '/true_probes.S',
  output: 'silt_libsilt_true_probes.o',
  depfile: 'silt_libsilt_true_probes.o.d',
  command: [
    cross_cc,
  ] + silt_arch_c_args + [
    '-ffreestanding',
    '-nostdlib',
    '-Wall',
    '-Wextra',
    '-Werror',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
