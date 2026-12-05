fsd_tree_object = custom_target(
  'silt-fsd-tree-object',
  input: 'fsd_tree.c',
  output: 'silt_fsd_tree.o',
  depfile: 'silt_fsd_tree.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-Wextra', '-Wpedantic', '-Werror',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
fsd_object = custom_target(
  'silt-service-fsd-object',
  input: 'fsd.c',
  output: 'silt_service_fsd.o',
  depfile: 'silt_service_fsd.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'services/fsd',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
fsd_app = custom_target(
  'silt-service-fsd-app',
  input: [fsd_object, fsd_tree_object],
  output: 'fsd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)
silt_service_targets += {'fsd': fsd_app}

silt_fsd_tree_test = executable(
  'silt_fsd_tree_test',
  files('test_fsd_tree.c', 'fsd_tree.c'),
  native: true,
  c_args: service_host_c_args,
  install: false,
)
test('fsd-tree', silt_fsd_tree_test, suite: ['silt', 'services'])
