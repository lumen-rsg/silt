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
