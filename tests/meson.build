test(
  'rootfs-harness-framing',
  python,
  args: files('../tools/test_rootfs_harness.py'),
)

test(
  'd5-linux-profile',
  python,
  args: [
    files('../tools/test_d5_reference.py'),
    dash_src / 'dash',
    source_root / 'rootfs/boot/d5-conformance.sh',
  ],
)

d5_image_args = [
  files('../tools/test_d5_image.py'),
  '--neva-source', neva_source_root,
  '--neva-build', neva_build_root,
  '--silt-build', meson.project_build_root(),
]
foreach app_name : rootfs_app_names
  d5_image_args += ['--app', app_name, rootfs_app_targets[app_name]]
endforeach
foreach lib_name : silt_lib_names
  d5_image_args += ['--lib', lib_name, silt_lib_targets[lib_name]]
endforeach
test(
  'd5-release-image',
  python,
  args: d5_image_args,
  depends: silt_rootfs,
)

run_target(
  'd5-qemu-test',
  command: [
    python,
    files('../tools/test_d5_release.py'),
    '--neva-source', neva_source_root,
    '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs,
    '--smp', '4',
    '--output', meson.project_build_root() / 'd5-release',
  ],
  depends: silt_rootfs,
)

run_target(
  'rootfs-qemu-test',
  command: [
    python,
    files('../tools/test_rootfs.py'),
    '--neva-source', neva_source_root,
    '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs,
    '--smp', '4',
  ],
  depends: silt_rootfs,
)

foreach fixture : ['stdio', 'format', 'env', 'strtod', 'random', 'time', 'exit', 'integer', 'read', 'cwd']
  fixture_app = executable(
    'coreutils-' + fixture + '-test',
    'coreutils_' + fixture + '.c',
    native: true,
    c_args: ['-Wall', '-Wextra', '-Werror', '-fno-builtin'],
    install: false,
  )
  test('coreutils-' + fixture, fixture_app)
endforeach

test(
  'coreutils-image',
  python,
  args: [files('../tools/test_coreutils_image.py'), silt_rootfs, coreutils_app],
  depends: silt_rootfs,
)

run_target(
  'coreutils-qemu-test',
  command: [
    python,
    files('../tools/test_coreutils.py'),
    '--reference', meson.project_build_root() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root,
    '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs,
    '--smp', '4',
    '--output', meson.project_build_root() / 'coreutils-c0',
  ],
  depends: silt_rootfs,
)
run_target(
  'coreutils-streams-qemu-test',
  command: [
    python,
    files('../tools/test_coreutils_streams.py'),
    '--reference', meson.project_build_root() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root,
    '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs,
    '--smp', '4',
    '--output', meson.project_build_root() / 'coreutils-c1',
  ],
  depends: silt_rootfs,
)

coreutils_environment_reference = executable(
  'coreutils-environment-reference',
  'coreutils_environment.c',
  native: true,
  include_directories: include_directories('../include/silt'),
  c_args: ['-Wall', '-Wextra', '-Werror'],
  install: false,
)

coreutils_path_test = executable(
  'coreutils-path-test',
  'coreutils_path.c',
  native: true,
  c_args: ['-Wall', '-Wextra', '-Werror', '-I' + neva_source_root / 'ports'],
  install: false,
)
test('coreutils-path', coreutils_path_test)

m3a_csprng_test = executable(
  'm3a-csprng-test',
  'm3a_csprng.c',
  native: true,
  c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-std=c2x', '-I' + neva_source_root / 'ports'],
  install: false,
)
test('m3a-csprng', m3a_csprng_test)

m3a_select_macros_test = executable(
  'm3a-select-macros-test',
  'm3a_select_macros.c',
  native: true,
  include_directories: include_directories('../include/posix'),
  c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-std=c2x'],
  install: false,
)
test('m3a-select-macros', m3a_select_macros_test)

m3b_net_helpers_test = executable(
  'm3b-net-helpers-test',
  'm3b_net_helpers.c',
  native: true,
  c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-std=c2x'],
  install: false,
)
test('m3b-net-helpers', m3b_net_helpers_test)

m4a_zlib_vectors_test = executable(
  'm4a-zlib-vectors-test',
  ['m4a_zlib_vectors.c'] + zlib_sources,
  native: true,
  include_directories: include_directories('../vendor/zlib-1.3.1'),
  c_args: [
    '-DZ_HAVE_STDARG_H=1',
    '-DZ_HAVE_UNISTD_H=1',
    '-DSTDC',
    '-Wno-unused-parameter',
    '-Wno-sign-compare',
    '-Wno-implicit-fallthrough',
  ],
  install: false,
)
test('m4a-zlib-vectors', m4a_zlib_vectors_test)

run_target(
  'coreutils-inspection-qemu-test',
  command: [
    python,
    files('../tools/test_coreutils_inspection.py'),
    '--reference', meson.project_build_root() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root,
    '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs,
    '--smp', '4',
    '--environment-reference', coreutils_environment_reference,
    '--output', meson.project_build_root() / 'coreutils-c2a',
  ],
  depends: [silt_rootfs, coreutils_environment_reference],
)

foreach cu_target : [
  ['coreutils-c3a-qemu-test', 'test_coreutils_c3a.py', 'coreutils-c3a'],
  ['coreutils-c3b-qemu-test', 'test_coreutils_c3b.py', 'coreutils-c3b'],
  ['coreutils-c3c-qemu-test', 'test_coreutils_c3c.py', 'coreutils-c3c'],
  ['coreutils-c2b-qemu-test', 'test_coreutils_c2b.py', 'coreutils-c2b'],
  ['coreutils-c2b2-qemu-test', 'test_coreutils_c2b2.py', 'coreutils-c2b2'],
  ['coreutils-c2b2b-qemu-test', 'test_coreutils_c2b2b.py', 'coreutils-c2b2b'],
]
  run_target(
    cu_target[0],
    command: [
      python,
      files('../tools/' + cu_target[1]),
      '--reference', meson.project_build_root() / 'coreutils-reference/build/src',
      '--neva-source', neva_source_root,
      '--neva-build', neva_build_root,
      '--rootfs', silt_rootfs,
      '--smp', '4',
      '--output', meson.project_build_root() / cu_target[2],
    ],
    depends: silt_rootfs,
  )
endforeach

foreach milestone_target : [
  ['m3a-qemu-test', 'test_m3a.py', 'm3a-qemu'],
  ['m3b-qemu-test', 'test_m3b.py', 'm3b-qemu'],
  ['m4a-qemu-test', 'test_m4a.py', 'm4a-qemu'],
  ['m4b-qemu-test', 'test_m4b.py', 'm4b-qemu'],
  ['m5a-qemu-test', 'test_m5a.py', 'm5a-qemu'],
  ['m5b-qemu-test', 'test_m5b.py', 'm5b-qemu'],
  ['m5c-qemu-test', 'test_m5c.py', 'm5c-qemu'],
  ['m5c-service-qemu-test', 'test_m5c_service.py', 'm5c-service-qemu'],
]
  run_target(
    milestone_target[0],
    command: [
      python,
      files('../tools/' + milestone_target[1]),
      '--neva-source', neva_source_root,
      '--kernel', neva_build_root / 'neva.elf',
      '--smp', '4',
      '--output', meson.project_build_root() / milestone_target[2],
    ],
    depends: silt_rootfs,
  )
endforeach
