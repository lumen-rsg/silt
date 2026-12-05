service_host_c_args = ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-UNDEBUG']
silt_service_targets = {}

subdir('initd')
subdir('authd')
subdir('blockd')
subdir('compositord')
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
