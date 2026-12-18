service_host_c_args = ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-UNDEBUG']
silt_service_targets = {}

subdir('initd')
subdir('authd')
subdir('fsd')
subdir('named')
subdir('provisiond')
subdir('rescue')
subdir('sessiond')
subdir('tcpipd')
subdir('ttyd')
subdir('vfsd')

bundle_driver_deps = [neva_devd, neva_drv_ram_blk]
bundle_driver_args = [
  '--artifact', 'devd', 'executable', 'required,recovery', neva_devd,
  '--artifact', 'drv-ram-blk', 'executable', 'required,recovery', neva_drv_ram_blk,
]
if not silt_headless
  bundle_driver_deps += [
    neva_drv_virtio_net,
    neva_drv_virtio_blk,
    neva_drv_virtio_gpu,
    neva_drv_virtio_input,
    neva_drv_virtio_snd,
  ]
  bundle_driver_args += [
    '--artifact', 'drv-virtio-net', 'executable', 'required,recovery', neva_drv_virtio_net,
    '--artifact', 'drv-virtio-blk', 'executable', 'required,recovery', neva_drv_virtio_blk,
    '--artifact', 'drv-virtio-gpu', 'executable', 'required,recovery', neva_drv_virtio_gpu,
    '--artifact', 'drv-virtio-input', 'executable', 'required,recovery', neva_drv_virtio_input,
    '--artifact', 'drv-virtio-snd', 'executable', 'required,recovery', neva_drv_virtio_snd,
  ]
endif

silt_ram_boot_bundle = custom_target(
  'silt-ram-boot-bundle',
  input: [
    silt_initd_app,
    silt_initd_ram_manifest,
    silt_service_targets['authd'],
    silt_service_targets['fsd'],
    silt_service_targets['vfsd'],
    silt_service_targets['named'],
    silt_service_targets['provisiond'],
    silt_service_targets['rescue'],
    silt_nsh_app,
    silt_service_targets['sessiond'],
    silt_service_targets['tcpipd'],
    silt_service_targets['ttyd'],
    silt_rootfs,
  ],
  output: 'silt-ram-boot-bundle.bin',
  depend_files: bundle_driver_deps,
  command: [
    python,
    neva_source_root / 'tools/mkbootbundle.py',
    '--output', '@OUTPUT@',
  ] + bundle_driver_args + [
    '--artifact', 'rootfs.img', 'data', 'required,recovery', '@INPUT12@',
    '--artifact', 'init', 'executable', 'required,recovery', '@INPUT0@',
    '--artifact', 'manifest.base', 'manifest', 'required,recovery', '@INPUT1@',
    '--artifact', 'authd', 'executable', 'required,recovery', '@INPUT2@',
    '--artifact', 'fsd', 'executable', 'required,recovery', '@INPUT3@',
    '--artifact', 'vfsd', 'executable', 'required,recovery', '@INPUT4@',
    '--artifact', 'named', 'executable', 'required,recovery', '@INPUT5@',
    '--artifact', 'provisiond', 'executable', 'required,recovery', '@INPUT6@',
    '--artifact', 'rescue', 'executable', 'recovery', '@INPUT7@',
    '--artifact', 'shell', 'executable', 'required,recovery', '@INPUT8@',
    '--artifact', 'sessiond', 'executable', 'required,recovery', '@INPUT9@',
    '--artifact', 'tcpipd', 'executable', 'required,recovery', '@INPUT10@',
    '--artifact', 'ttyd', 'executable', 'required,recovery', '@INPUT11@',
  ],
  build_by_default: true,
)
