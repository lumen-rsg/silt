service_host_c_args = ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-UNDEBUG']
silt_service_targets = {}

subdir('initd')
subdir('authd')
subdir('blockd')
subdir('fsd')
subdir('named')
subdir('netd')
subdir('provisiond')
subdir('rescue')
subdir('sessiond')
subdir('tcpipd')
subdir('ttyd')
subdir('vfsd')

silt_ram_boot_bundle = custom_target(
  'silt-ram-boot-bundle',
  input: [
    silt_initd_app,
    silt_initd_ram_manifest,
    silt_service_targets['authd'],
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
  ],
  output: 'silt-ram-boot-bundle.bin',
  command: [
    python,
    neva_source_root / 'tools/mkbootbundle.py',
    '--output', '@OUTPUT@',
    '--artifact', 'init', 'executable', 'required,recovery', '@INPUT0@',
    '--artifact', 'manifest.base', 'manifest', 'required,recovery', '@INPUT1@',
    '--artifact', 'authd', 'executable', 'required,recovery', '@INPUT2@',
    '--artifact', 'blockd', 'executable', 'required,recovery', '@INPUT3@',
    '--artifact', 'fsd', 'executable', 'required,recovery', '@INPUT4@',
    '--artifact', 'vfsd', 'executable', 'required,recovery', '@INPUT5@',
    '--artifact', 'named', 'executable', 'required,recovery', '@INPUT6@',
    '--artifact', 'provisiond', 'executable', 'required,recovery', '@INPUT7@',
    '--artifact', 'rescue', 'executable', 'recovery', '@INPUT8@',
    '--artifact', 'shell', 'executable', 'required,recovery', '@INPUT9@',
    '--artifact', 'sessiond', 'executable', 'required,recovery', '@INPUT10@',
    '--artifact', 'tcpipd', 'executable', 'required,recovery', '@INPUT11@',
    '--artifact', 'netd', 'executable', 'required,recovery', '@INPUT12@',
    '--artifact', 'ttyd', 'executable', 'required,recovery', '@INPUT13@',
  ],
  build_by_default: true,
)
