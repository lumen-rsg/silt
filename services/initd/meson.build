initd_include_dir = source_root / 'services/initd/include'
initd_cross_args = neva_service_c_args + [
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-I' + initd_include_dir,
]

initd_core_objects = []
foreach source_name : ['manifest', 'transaction', 'supervisor']
  output_name = 'silt_initd_' + source_name + '.o'
  initd_core_objects += [
    custom_target(
      'silt-initd-' + source_name + '-object',
      input: 'src/' + source_name + '.c',
      output: output_name,
      depfile: output_name + '.d',
      command: [
        cross_cc,
      ] + initd_cross_args + [
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

initd_app_objects = []
foreach source_name : [
  'initd_log',
  'backend_objects',
  'backend_bindings',
  'backend_lifecycle',
  'verify_restart',
  'verify_namespaces',
  'verify_devices',
  'main',
]
  output_name = 'silt_initd_' + source_name + '.o'
  initd_app_objects += [
    custom_target(
      'silt-initd-' + source_name + '-object',
      input: 'app/' + source_name + '.c',
      output: output_name,
      depfile: output_name + '.d',
      command: [
        cross_cc,
      ] + initd_cross_args + [
        '-I' + source_root / 'services/initd/app',
        '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
        '-c', '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
  ]
endforeach

silt_initd_app = custom_target(
  'silt-initd-app',
  input: initd_core_objects + initd_app_objects,
  output: 'initd.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)

if silt_headless
  initd_silt_ram_units = files(
    'units/auth.endpoint.unit',
    'units/auth.service.unit',
    'units/nevfsfs.service.unit',
    'units-silt-ram/provision.service.unit',
    'units/root.mount.unit',
    'units/tcpip.endpoint.unit',
    'units-silt-ram-headless/tcpip.service.unit',
    'units/tty.endpoint.unit',
    'units/ttyd.service.unit',
    'units-silt-ram-headless/default.target.unit',
    'units-silt-ram/sysinit.target.unit',
    'units-silt-ram-headless/multi-user.target.unit',
    'units-silt-ram/rescue.target.unit',
    'units-silt-ram/vfsd.service.unit',
    'units-silt-ram/named.service.unit',
    'units-silt-ram-headless/shell.service.unit',
  )
else
  initd_silt_ram_units = files(
    'units/auth.endpoint.unit',
    'units/auth.service.unit',
    'units/nevfsfs.service.unit',
    'units-silt-ram/provision.service.unit',
    'units/root.mount.unit',
    'units/tcpip.endpoint.unit',
    'units/tcpip.service.unit',
    'units/tty.endpoint.unit',
    'units/ttyd.service.unit',
    'units-silt-ram/default.target.unit',
    'units-silt-ram/sysinit.target.unit',
    'units-silt-ram/multi-user.target.unit',
    'units-silt-ram/graphical.target.unit',
    'units-silt-ram/login.target.unit',
    'units-silt-ram/rescue.target.unit',
    'units-silt-ram/vfsd.service.unit',
    'units-silt-ram/named.service.unit',
    'units-silt-ram/waylandd.service.unit',
    'units-silt-ram/pkgd.service.unit',
    'units-silt-ram/sshd.service.unit',
    'units-silt-ram/ly.service.unit',
    'units-silt-ram/shell.service.unit',
  )
endif

silt_initd_unitc = files('tools/unitc.py')
silt_initd_ram_manifest = custom_target(
  'silt-initd-ram-manifest',
  input: initd_silt_ram_units,
  output: 'initd-silt-ram.manifest',
  command: [python, silt_initd_unitc, '--output', '@OUTPUT@', '@INPUT@'],
)

silt_initd_test_units = files(
  'units/auth.endpoint.unit',
  'units/auth.service.unit',
  'units/block-client.service.unit',
  'units/default.target.unit',
  'units/ext4fs.service.unit',
  'units/fat32fs.service.unit',
  'units/named.service.unit',
  'units/nevfsfs.service.unit',
  'units/provision.service.unit',
  'units/root.mount.unit',
  'units/shell.service.unit',
  'units/tcpip.endpoint.unit',
  'units/tcpip.service.unit',
  'units/tty.endpoint.unit',
  'units/ttyd.service.unit',
  'units/vfs-client.service.unit',
  'units/vfsd.service.unit',
  'units/vm-failure.service.unit',
)
silt_initd_test_manifest = custom_target(
  'silt-initd-test-manifest',
  input: silt_initd_test_units,
  output: 'silt-initd-test.manifest',
  command: [python, silt_initd_unitc, '--output', '@OUTPUT@', '@INPUT@'],
)
silt_initd_core_test = executable(
  'silt_initd_core_test',
  files(
    'src/manifest.c',
    'src/transaction.c',
    'src/supervisor.c',
    'tests/initd_core_test.c',
  ),
  native: true,
  c_args: service_host_c_args + ['-I' + neva_source_root / 'ports'],
  include_directories: include_directories('include'),
  install: false,
)
test(
  'initd-core',
  silt_initd_core_test,
  args: [silt_initd_test_manifest],
  suite: ['silt', 'services'],
)
test(
  'initd-unitc',
  python,
  args: [
    files('tests/test_unitc.py'),
    silt_initd_unitc,
    source_root / 'services/initd/units',
  ],
  suite: ['silt', 'services'],
)
