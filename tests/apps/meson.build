session_object = custom_target(
  'silt-session-check-object',
  input: ['check-sessions.c', musl_gen_headers],
  output: 'silt_session_checks.o',
  depfile: 'silt_session_checks.o.d',
  command: [cross_cc] + silt_musl_app_c_args + [
    '-fPIE',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

exec_check_object = custom_target(
  'silt-exec-check-object',
  input: ['check-exec.c', musl_gen_headers],
  output: 'silt_exec_checks.o',
  depfile: 'silt_exec_checks.o.d',
  command: [cross_cc] + silt_musl_app_c_args + [
    '-fPIE',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

test_fault_probes_object = custom_target(
  'silt-test-fault-probes-object',
  input: ['../arch/' + silt_arch + '/fault_probes.c', musl_gen_headers],
  output: 'silt_test_fault_probes.o',
  depfile: 'silt_test_fault_probes.o.d',
  command: [cross_cc] + silt_musl_app_c_args + [
    '-fPIE',
    '-I' + source_root / 'tests/arch',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

test_cold_handler_object = custom_target(
  'silt-test-cold-handler-object',
  input: '../arch/' + silt_arch + '/cold_handler.S',
  output: 'silt_test_cold_handler.o',
  depfile: 'silt_test_cold_handler.o.d',
  command: [
    cross_cc,
    silt_arm64_cpu_args[0],
    '-ffreestanding',
    '-nostdlib',
    '-fPIC',
    '-Wall',
    '-Wextra',
    '-Werror',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

silt_check_app_names = [
  'check-cleanup',
  'check-faults',
  'check-libsolv',
  'check-m3a',
  'check-m3b',
  'check-m4a',
  'check-m4b',
  'check-m7a',
  'check-m7b',
  'check-nevfs-rw',
  'check-pager-smp',
  'check-pixman',
  'check-pipes',
  'check-signals',
  'check-sqlite3',
  'check-terminal',
  'check-threads',
]

foreach app_name : silt_check_app_names
  app_extra_c_args = []
  app_extra_deps = [silt_musl_crt_objs, silt_musl_so, ld_silt_so]
  app_link_inputs = [
    '@INPUT@', silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path,
  ]
  if app_name == 'check-m4a'
    app_extra_c_args = [
      '-isystem', zlib_include_dir,
      '-DZ_HAVE_STDARG_H=1',
      '-DZ_HAVE_UNISTD_H=1',
      '-DSTDC',
    ]
    app_link_inputs = [
      '@INPUT@', silt_musl_crt_objs, silt_zlib_so, silt_musl_so, ld_silt_so, libgcc_path,
    ]
    app_extra_deps += [silt_zlib_so]
  elif app_name == 'check-m4b'
    app_extra_c_args = [
      '-isystem', libressl_include_dir,
    ]
    app_link_inputs = [
      '@INPUT@', silt_musl_crt_objs, silt_crypto_so, silt_musl_so, ld_silt_so, libgcc_path,
    ]
    app_extra_deps += [silt_crypto_so]
  elif app_name == 'check-sqlite3'
    app_extra_c_args = [
      '-isystem', sqlite3_include_dir,
    ]
    app_link_inputs = [
      '@INPUT@', silt_musl_crt_objs, silt_sqlite3_so, silt_musl_so, ld_silt_so, libgcc_path,
    ]
    app_extra_deps += [silt_sqlite3_so]
  elif app_name == 'check-libsolv'
    app_extra_c_args = [
      '-I' + source_root / 'ports/libsolv/include',
      '-I' + libsolv_root / 'src',
      '-Wno-unused-parameter',
    ]
    app_link_inputs = [
      '@INPUT@', silt_musl_crt_objs, silt_solv_so, silt_musl_so, ld_silt_so, libgcc_path,
    ]
    app_extra_deps += [silt_solv_so]
  elif app_name == 'check-m7b'
    app_extra_c_args = [
      '-I' + source_root / 'ports/libffi/include',
      '-I' + source_root / 'vendor/libffi-3.4.6/src/aarch64',
      '-I' + source_root / 'ports/wayland/include',
      '-I' + source_root / 'vendor/wayland-1.23.1/src',
      '-I' + meson.project_build_root() / 'ports/wayland',
      '-I' + source_root / 'vendor/libxkbcommon-1.7.0/include',
      '-Wno-unused-parameter',
    ]
    app_link_inputs = [
      '@INPUT@', silt_musl_crt_objs,
      silt_wayland_client_so, silt_wayland_server_so,
      silt_libffi_so, silt_xkbcommon_so,
      silt_musl_so, ld_silt_so, libgcc_path,
    ]
    app_extra_deps += [
      silt_wayland_client_so, silt_wayland_server_so,
      silt_libffi_so, silt_xkbcommon_so,
      wayland_client_protocol_h, wayland_server_protocol_h,
    ]
  elif app_name == 'check-pixman'
    app_extra_c_args = [
      '-I' + source_root / 'ports/pixman/include',
      '-I' + source_root / 'vendor/pixman-0.44.2/pixman',
    ]
    app_link_inputs = [
      '@INPUT@', silt_musl_crt_objs, silt_pixman_so, silt_musl_so, ld_silt_so, libgcc_path,
    ]
    app_extra_deps += [silt_pixman_so]
  elif app_name == 'check-signals'
    app_link_inputs = [
      '@INPUT@', session_object, exec_check_object,
      silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path,
    ]
  elif app_name == 'check-faults' or app_name == 'check-pipes'
    app_extra_c_args = ['-I' + source_root / 'tests/arch']
    app_link_inputs = [
      '@INPUT@', test_fault_probes_object,
      silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path,
    ]
  elif app_name == 'check-cleanup'
    app_extra_c_args = ['-I' + source_root / 'tests/arch']
    app_link_inputs = [
      '@INPUT@', test_cold_handler_object,
      silt_musl_crt_objs, silt_musl_so, ld_silt_so, libgcc_path,
    ]
  endif

  app_base_c_args = (app_name == 'check-m7b' or app_name == 'check-m4a' or app_name == 'check-m4b') ? musl_app_c_args : silt_musl_app_c_args
  app_obj_inputs = [app_name + '.c', musl_gen_headers]
  app_object = custom_target(
    'silt-' + app_name + '-object',
    input: app_obj_inputs,
    output: 'silt_' + app_name + '.o',
    depfile: 'silt_' + app_name + '.o.d',
    command: [
      cross_cc,
    ] + app_base_c_args + app_extra_c_args + [
      '-fPIE',
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT0@', '-o', '@OUTPUT@',
    ],
  )
  app_target = custom_target(
    'silt-' + app_name + '-app',
    input: app_object,
    output: app_name + '.elf',
    command: [cross_cc] + silt_dyn_pie_link_args + app_link_inputs + ['-o', '@OUTPUT@'],
    depends: app_extra_deps,
  )
  silt_app_targets += {app_name: app_target}
  silt_app_names += [app_name]
endforeach

session_reference = executable(
  'silt-session-linux-reference',
  'check-sessions.c',
  native: true,
  c_args: ['-DSILT_REFERENCE_HOST', '-Wall', '-Wextra', '-Werror'],
  install: false,
)
test('session-linux-pty-reference', session_reference, timeout: 30)

test(
  'weston-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_libexec_weston_so,
    '--lib', silt_libweston_so,
    '--lib', silt_wayland_server_so,
    '--lib', silt_wayland_client_so,
    '--lib', silt_pixman_so,
    '--lib', silt_xkbcommon_so,
    '--lib', silt_libffi_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    weston_app,
  ],
)

test(
  'pixman-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_pixman_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['check-pixman'],
  ],
)

test(
  'zlib-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_zlib_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['check-m4a'],
  ],
)

test(
  'libcrypto-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_crypto_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['check-m4b'],
  ],
)

test(
  'sqlite3-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_sqlite3_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['check-sqlite3'],
  ],
)

test(
  'libsolv-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_solv_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['check-libsolv'],
  ],
)

test(
  'm7b-wayland-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_wayland_client_so,
    '--lib', silt_wayland_server_so,
    '--lib', silt_libffi_so,
    '--lib', silt_xkbcommon_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['check-m7b'],
  ],
)

test(
  'm7c-waylandd-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_wayland_server_so,
    '--lib', silt_xkbcommon_so,
    '--lib', silt_libffi_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['waylandd'],
  ],
)

test(
  'm7c-wl-simple-shm-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_wayland_client_so,
    '--lib', silt_libffi_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['wl-simple-shm'],
  ],
)

test(
  'm7c-wl-term-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_wayland_client_so,
    '--lib', silt_xkbcommon_so,
    '--lib', silt_libffi_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    silt_app_targets['wl-term'],
  ],
)

clang_tls = find_program('clang', native: true)

dyn_c_args = silt_arm64_cpu_args + [
  '-ffreestanding',
  '-nostdlib',
  '-fPIC',
  '-Os',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-std=c2x',
] + musl_gcc_inc_flags + [
  '-idirafter', neva_source_root / 'apps',
  '-idirafter', neva_source_root / 'ports',
]

dyn_tls_pic_c_args = [
  '--target=aarch64-linux-musl',
  '-ffreestanding',
  '-nostdinc',
  '-fPIC',
  '-Os',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-std=c2x',
] + musl_public_inc_flags + [
  '-idirafter', musl_gcc_builtin_inc,
  '-idirafter', neva_source_root / 'apps',
  '-idirafter', neva_source_root / 'ports',
]

libdyn_base_obj = custom_target(
  'silt-libdyn-base-obj',
  input: ['dynlib/libdyn_base.c', musl_gen_headers],
  output: 'libdyn_base.o',
  depfile: 'libdyn_base.o.d',
  command: [
    clang_tls,
  ] + dyn_tls_pic_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

libdyn_base_so = custom_target(
  'silt-libdyn-base-so',
  input: libdyn_base_obj,
  output: 'libdyn_base.so',
  command: [
    cross_cc,
    '-nostdlib',
    '-shared',
    '-Wl,-soname,libdyn_base.so',
    '-Wl,-z,relro,-z,now,-z,max-page-size=4096,-z,separate-code',
    '@INPUT@', '-o', '@OUTPUT@',
  ],
)
silt_lib_targets += {'libdyn_base.so': libdyn_base_so}
silt_lib_names += ['libdyn_base.so']

libdyn_mid_so = custom_target(
  'silt-libdyn-mid-so',
  input: ['dynlib/libdyn_mid.c', libdyn_base_so, musl_gen_headers],
  output: 'libdyn_mid.so',
  depfile: 'libdyn_mid.so.d',
  command: [
    cross_cc,
  ] + dyn_c_args + [
    '-shared',
    '-Wl,-soname,libdyn_mid.so',
    '-Wl,-z,relro,-z,now,-z,max-page-size=4096,-z,separate-code',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '@INPUT0@', '@INPUT1@', '-o', '@OUTPUT@',
  ],
)
silt_lib_targets += {'libdyn_mid.so': libdyn_mid_so}
silt_lib_names += ['libdyn_mid.so']

libdyn_plugin_obj = custom_target(
  'silt-libdyn-plugin-obj',
  input: ['dynlib/libdyn_plugin.c', musl_gen_headers],
  output: 'libdyn_plugin.o',
  depfile: 'libdyn_plugin.o.d',
  command: [
    clang_tls,
  ] + dyn_tls_pic_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

libdyn_plugin_so = custom_target(
  'silt-libdyn-plugin-so',
  input: [libdyn_plugin_obj, libdyn_base_so],
  output: 'libdyn_plugin.so',
  command: [
    cross_cc,
    '-nostdlib',
    '-shared',
    '-Wl,-soname,libdyn_plugin.so',
    '-Wl,-z,relro,-z,now,-z,max-page-size=4096,-z,separate-code',
    '@INPUT0@', '@INPUT1@', '-o', '@OUTPUT@',
  ],
)
silt_lib_targets += {'libdyn_plugin.so': libdyn_plugin_so}
silt_lib_names += ['libdyn_plugin.so']

check_dynlink_obj = custom_target(
  'silt-check-dynlink-object',
  input: ['check-dynlink.c', musl_gen_headers],
  output: 'silt_check_dynlink.o',
  depfile: 'silt_check_dynlink.o.d',
  command: [
    clang_tls,
    '--target=aarch64-linux-musl',
    '-ffreestanding',
    '-nostdinc',
    '-fPIE',
    '-Os',
    '-Wall',
    '-Wextra',
    '-Wpedantic',
    '-Werror',
    '-std=c2x',
    '-D_GNU_SOURCE',
    '-D_READ_WRITE_RETURN_TYPE=long',
    '-fstack-protector-strong',
    '-ffile-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + source_root + '=.',
  ] + musl_public_inc_flags + [
    '-idirafter', musl_gcc_builtin_inc,
    '-I' + source_root / 'include/silt',
    '-idirafter', neva_source_root / 'apps',
    '-idirafter', neva_source_root / 'ports',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

check_dynlink_app = custom_target(
  'silt-check-dynlink-app',
  input: [check_dynlink_obj, libdyn_mid_so, libdyn_base_so, silt_musl_so, ld_silt_so],
  output: 'check-dynlink.elf',
  command: [
    cross_cc,
    '-nostdlib',
    '-pie',
    '-Wl,-e,_start',
    '-Wl,--dynamic-linker=/lib/ld-silt.so.1',
    '-Wl,--export-dynamic',
    '-Wl,-z,relro,-z,now,-z,max-page-size=4096,-z,separate-code',
    '@INPUT0@',
    silt_musl_crt_objs,
    '@INPUT1@',
    '@INPUT2@',
    '@INPUT3@',
    '@INPUT4@',
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_musl_crt_objs],
)
silt_app_targets += {'check-dynlink': check_dynlink_app}
silt_app_names += ['check-dynlink']

check_musl_obj = custom_target(
  'silt-check-musl-object',
  input: ['check-musl.c', musl_gen_headers],
  output: 'silt_check_musl.o',
  depfile: 'silt_check_musl.o.d',
  command: [
    clang_tls,
    '--target=aarch64-linux-musl',
    '-std=gnu11',
    '-D_GNU_SOURCE',
    '-ffreestanding',
    '-nostdinc',
    '-fPIE',
    '-Os',
    '-Wall',
    '-Wextra',
    '-Werror',
    '-fstack-protector-strong',
    '-ffile-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + source_root + '=.',
    musl_public_inc_flags,
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT0@', '-o', '@OUTPUT@',
  ],
)

check_musl_app = custom_target(
  'silt-check-musl-app',
  input: [check_musl_obj, silt_musl_crt_objs, silt_musl_so, ld_silt_so],
  output: 'check-musl.elf',
  command: [
    cross_cc,
    silt_dyn_pie_link_args,
    '@INPUT@',
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
)
silt_app_targets += {'check-musl': check_musl_app}
silt_app_names += ['check-musl']

test(
  'm8b-musl-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    check_musl_app,
  ],
)

test(
  'pkgd-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_sqlite3_so,
    '--lib', silt_solv_so,
    '--lib', silt_zlib_so,
    '--lib', silt_ssl_so,
    '--lib', silt_crypto_so,
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    pkgd_app,
  ],
)

test(
  'pkg-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    pkg_app,
  ],
)
