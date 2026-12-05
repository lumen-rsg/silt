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
      input: 'initd/src/' + source_name + '.c',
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
foreach source_name : ['capability_backend', 'main']
  output_name = 'silt_initd_' + source_name + '.o'
  initd_app_objects += [
    custom_target(
      'silt-initd-' + source_name + '-object',
      input: 'initd/app/' + source_name + '.c',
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

initd_silt_ram_units = files(
  'initd/units/auth.endpoint.unit',
  'initd/units/auth.service.unit',
  'initd/units/netd.service.unit',
  'initd/units/nevfsfs.service.unit',
  'initd/units/provision.service.unit',
  'initd/units/root.mount.unit',
  'initd/units/tcpip.endpoint.unit',
  'initd/units/tcpip.service.unit',
  'initd/units/tty.endpoint.unit',
  'initd/units/ttyd.service.unit',
  'initd/units-silt-ram/default.target.unit',
  'initd/units-silt-ram/vfsd.service.unit',
  'initd/units-silt-ram/named.service.unit',
  'initd/units-silt-ram/sshd.service.unit',
  'initd/units-silt-ram/shell.service.unit',
  'initd/units-silt-ram/blockd.service.unit',
)

silt_initd_ram_manifest = custom_target(
  'silt-initd-ram-manifest',
  input: initd_silt_ram_units,
  output: 'initd-silt-ram.manifest',
  command: [python, files('initd/tools/unitc.py'), '--output', '@OUTPUT@', '@INPUT@'],
)

silt_ram_image_object = custom_target(
  'silt-services-ram-image-object',
  input: silt_rootfs,
  output: 'silt_services_ram_image.o',
  command: [
    python,
    neva_source_root / 'tools/embed_ram_image.py',
    cross_cc,
    '@INPUT@',
    '@OUTPUT@',
  ],
)

fsd_tree_object = custom_target(
  'silt-fsd-tree-object',
  input: 'fsd/fsd_tree.c',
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

net_packet_object = custom_target(
  'silt-net-packet-object',
  input: 'tcpipd/net_packet.c',
  output: 'silt_net_packet.o',
  depfile: 'silt_net_packet.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

compositor_devices_object = custom_target(
  'silt-compositor-devices-object',
  input: 'compositord/compositor_devices.c',
  output: 'silt_compositor_devices.o',
  depfile: 'silt_compositor_devices.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

vfsd_manifest_object = custom_target(
  'silt-vfsd-manifest-object',
  input: 'initd/src/manifest.c',
  output: 'silt_vfsd_manifest.o',
  depfile: 'silt_vfsd_manifest.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

service_specs = [
  ['authd', 'authd/authd.c', [], []],
  ['named', 'named/named.c', [], []],
  ['provisiond', 'provisiond/provisiond.c', [], []],
  ['rescue', 'rescue/rescue.c', [], []],
  ['sessiond', 'sessiond/sessiond.c', [], []],
  ['ttyd', 'ttyd/ttyd.c', [], []],
  ['netd', 'netd/netd.c', [], []],
  ['vfsd', 'vfsd/vfsd.c', [], [vfsd_manifest_object]],
  ['tcpipd', 'tcpipd/tcpipd.c', ['-I' + source_root / 'services/tcpipd'], [net_packet_object]],
  ['compositord', 'compositord/compositord.c', ['-I' + source_root / 'services/compositord'], [compositor_devices_object]],
  ['fsd', 'fsd/fsd.c', ['-I' + source_root / 'services/fsd'], [fsd_tree_object]],
  ['blockd', 'blockd/blockd.c', ['-I' + source_root / 'services/blockd', '-UNEVA_SILT_RAM', '-DNEVA_SILT_RAM=0'], []],
]

silt_service_targets = {}
foreach spec : service_specs
  sname = spec[0]
  ssrc = spec[1]
  sargs = spec[2]
  sdeps = spec[3]
  sobj = custom_target(
    'silt-service-' + sname + '-object',
    input: ssrc,
    output: 'silt_service_' + sname + '.o',
    depfile: 'silt_service_' + sname + '.o.d',
    command: [
      cross_cc,
    ] + neva_service_c_args + sargs + [
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
  )
  sapp = custom_target(
    'silt-service-' + sname + '-app',
    input: [sobj] + sdeps,
    output: sname + '.elf',
    command: [
      cross_ld,
    ] + neva_service_link_args + [
      neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
    ],
  )
  silt_service_targets += {sname: sapp}
endforeach

blockd_ram_object = custom_target(
  'silt-service-blockd-ram-object',
  input: 'blockd/blockd.c',
  output: 'silt_service_blockd_ram.o',
  depfile: 'silt_service_blockd_ram.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-I' + source_root / 'services/blockd',
    '-UNEVA_SILT_RAM', '-UNEVA_SILT_MINIMAL',
    '-DNEVA_SILT_RAM=1', '-DNEVA_SILT_MINIMAL=1',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
silt_blockd_ram_app = custom_target(
  'silt-service-blockd-ram-app',
  input: [blockd_ram_object, silt_ram_image_object],
  output: 'blockd-ram.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)

silt_ram_boot_bundle = custom_target(
  'silt-ram-boot-bundle',
  input: [
    silt_initd_app,
    silt_initd_ram_manifest,
    silt_service_targets['authd'],
    silt_service_targets['compositord'],
    silt_blockd_ram_app,
    silt_service_targets['fsd'],
    silt_service_targets['vfsd'],
    silt_service_targets['named'],
    silt_service_targets['provisiond'],
    silt_service_targets['rescue'],
    silt_nsh_app,
    silt_service_targets['sessiond'],
    silt_service_targets['tcpipd'],
    silt_service_targets['netd'],
    silt_service_targets['ttyd'],
    silt_unique_app_targets['terminal'],
  ],
  output: 'silt-ram-boot-bundle.bin',
  command: [
    python,
    neva_source_root / 'tools/mkbootbundle.py',
    '--output', '@OUTPUT@',
    '--artifact', 'init', 'executable', 'required,recovery', '@INPUT0@',
    '--artifact', 'manifest.base', 'manifest', 'required,recovery', '@INPUT1@',
    '--artifact', 'authd', 'executable', 'required,recovery', '@INPUT2@',
    '--artifact', 'compositord', 'executable', 'required,recovery', '@INPUT3@',
    '--artifact', 'blockd', 'executable', 'required,recovery', '@INPUT4@',
    '--artifact', 'fsd', 'executable', 'required,recovery', '@INPUT5@',
    '--artifact', 'vfsd', 'executable', 'required,recovery', '@INPUT6@',
    '--artifact', 'named', 'executable', 'required,recovery', '@INPUT7@',
    '--artifact', 'provisiond', 'executable', 'required,recovery', '@INPUT8@',
    '--artifact', 'rescue', 'executable', 'recovery', '@INPUT9@',
    '--artifact', 'shell', 'executable', 'required,recovery', '@INPUT10@',
    '--artifact', 'sessiond', 'executable', 'required,recovery', '@INPUT11@',
    '--artifact', 'tcpipd', 'executable', 'required,recovery', '@INPUT12@',
    '--artifact', 'netd', 'executable', 'required,recovery', '@INPUT13@',
    '--artifact', 'ttyd', 'executable', 'required,recovery', '@INPUT14@',
    '--artifact', 'terminal', 'executable', 'required,recovery', '@INPUT15@',
  ],
  build_by_default: true,
)

service_host_c_args = ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-UNDEBUG']

silt_initd_test_units = files(
  'initd/units/auth.endpoint.unit',
  'initd/units/auth.service.unit',
  'initd/units/blockd.service.unit',
  'initd/units/block-client.service.unit',
  'initd/units/compositor.endpoint.unit',
  'initd/units/compositor.service.unit',
  'initd/units/default.target.unit',
  'initd/units/ext4fs.service.unit',
  'initd/units/fat32fs.service.unit',
  'initd/units/named.service.unit',
  'initd/units/netd.service.unit',
  'initd/units/nevfsfs.service.unit',
  'initd/units/provision.service.unit',
  'initd/units/root.mount.unit',
  'initd/units/shell.service.unit',
  'initd/units/tcpip.endpoint.unit',
  'initd/units/tcpip.service.unit',
  'initd/units/terminal.service.unit',
  'initd/units/tty.endpoint.unit',
  'initd/units/ttyd.service.unit',
  'initd/units/vfs-client.service.unit',
  'initd/units/vfsd.service.unit',
  'initd/units/vm-failure.service.unit',
)
silt_initd_unitc = files('initd/tools/unitc.py')
silt_initd_test_manifest = custom_target(
  'silt-initd-test-manifest',
  input: silt_initd_test_units,
  output: 'silt-initd-test.manifest',
  command: [python, silt_initd_unitc, '--output', '@OUTPUT@', '@INPUT@'],
)
silt_initd_core_test = executable(
  'silt_initd_core_test',
  files(
    'initd/src/manifest.c',
    'initd/src/transaction.c',
    'initd/src/supervisor.c',
    'initd/tests/initd_core_test.c',
  ),
  native: true,
  c_args: service_host_c_args + ['-I' + neva_source_root / 'ports'],
  include_directories: include_directories('initd/include'),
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
    files('initd/tests/test_unitc.py'),
    silt_initd_unitc,
    source_root / 'services/initd/units',
  ],
  suite: ['silt', 'services'],
)

silt_dw_sd_test = executable(
  'silt_dw_sd_test',
  files('blockd/test_dw_sd.c', 'blockd/dw_sd.c'),
  native: true,
  c_args: service_host_c_args,
  include_directories: include_directories('blockd'),
  install: false,
)
test('dw-sd-protocol', silt_dw_sd_test, suite: ['silt', 'services'])

silt_fsd_tree_test = executable(
  'silt_fsd_tree_test',
  files('fsd/test_fsd_tree.c', 'fsd/fsd_tree.c'),
  native: true,
  c_args: service_host_c_args,
  include_directories: include_directories('fsd'),
  install: false,
)
test('fsd-tree', silt_fsd_tree_test, suite: ['silt', 'services'])

silt_net_packet_test = executable(
  'silt_net_packet_test',
  files('tcpipd/test_net_packet.c', 'tcpipd/net_packet.c'),
  native: true,
  c_args: service_host_c_args,
  include_directories: include_directories('tcpipd'),
  install: false,
)
test('net-packet', silt_net_packet_test, suite: ['silt', 'services'])
