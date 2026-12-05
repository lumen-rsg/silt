project(
  'silt-os',
  'c',
  version: '0.1.0',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
    'b_pie=false',
    'b_staticpic=false',
  ],
)

add_project_arguments('-D_READ_WRITE_RETURN_TYPE=long', language: 'c', native: false)

fs = import('fs')
python = find_program('python3')
cross_cc = find_program('c', native: false)
cross_ld = find_program('ld', native: false)
cross_nm = find_program('nm', native: false)
source_root = meson.current_source_dir()
dash_root = source_root / 'vendor/dash-0.5.13.5'
dash_src = dash_root / 'src'
neva_source_dir = get_option('neva_source_dir')
neva_build_dir = get_option('neva_build_dir')
neva_source_root = source_root / neva_source_dir
neva_build_root = source_root / neva_build_dir

if not fs.is_dir(dash_src) or not fs.is_file(dash_src / 'builtins.c')
  error(
    'dash sources are not prepared; run tools/prepare_dash.sh before meson setup',
  )
endif

if not fs.is_dir(neva_source_dir)
  warning('Neva source checkout not found at ' + neva_source_dir)
endif

neva_crt0 = neva_build_root / 'apps/crt0.o'
neva_libneva = neva_build_root / 'apps/libneva.a'
neva_user_linker = neva_source_root / 'apps/user.ld'
neva_formatter = neva_source_root / 'tools/mknevfs.py'
foreach required : [neva_crt0, neva_libneva, neva_user_linker, neva_formatter]
  if not fs.is_file(required)
    error('required Neva SDK artifact is missing: ' + required)
  endif
endforeach

neva_service_c_args = [
  '-march=armv8-a',
  '-ffreestanding',
  '-nostdlib',
  '-O2',
  '-Wall',
  '-std=c2x',
  '-fstack-protector-strong',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + meson.current_build_dir() + '=build',
  '-I' + neva_source_root / 'apps',
  '-I' + neva_source_root / 'ports',
  '-I' + source_root / 'services/initd/include',
  '-I' + source_root / 'apps',
  '-DNEVA_SILT_RAM=1',
  '-DNEVA_SILT_SD=0',
  '-DNEVA_SILT_MINIMAL=1',
  '-DNEVA_USB_SERVICE=0',
]
neva_service_link_args = [
  '-z', 'max-page-size=4096',
  '-T', neva_user_linker,
  '-nostdlib',
  '-static',
]

dash_sources = files(
  'vendor/dash-0.5.13.5/src/alias.c',
  'vendor/dash-0.5.13.5/src/arith_yacc.c',
  'vendor/dash-0.5.13.5/src/arith_yylex.c',
  'vendor/dash-0.5.13.5/src/cd.c',
  'vendor/dash-0.5.13.5/src/error.c',
  'vendor/dash-0.5.13.5/src/eval.c',
  'vendor/dash-0.5.13.5/src/exec.c',
  'vendor/dash-0.5.13.5/src/expand.c',
  'vendor/dash-0.5.13.5/src/histedit.c',
  'vendor/dash-0.5.13.5/src/input.c',
  'vendor/dash-0.5.13.5/src/jobs.c',
  'vendor/dash-0.5.13.5/src/mail.c',
  'vendor/dash-0.5.13.5/src/main.c',
  'vendor/dash-0.5.13.5/src/memalloc.c',
  'vendor/dash-0.5.13.5/src/miscbltin.c',
  'vendor/dash-0.5.13.5/src/mystring.c',
  'vendor/dash-0.5.13.5/src/options.c',
  'vendor/dash-0.5.13.5/src/output.c',
  'vendor/dash-0.5.13.5/src/parser.c',
  'vendor/dash-0.5.13.5/src/redir.c',
  'vendor/dash-0.5.13.5/src/show.c',
  'vendor/dash-0.5.13.5/src/system.c',
  'vendor/dash-0.5.13.5/src/trap.c',
  'vendor/dash-0.5.13.5/src/var.c',
  'vendor/dash-0.5.13.5/src/bltin/printf.c',
  'vendor/dash-0.5.13.5/src/bltin/test.c',
  'vendor/dash-0.5.13.5/src/bltin/times.c',
  'vendor/dash-0.5.13.5/src/builtins.c',
  'vendor/dash-0.5.13.5/src/init.c',
  'vendor/dash-0.5.13.5/src/nodes.c',
  'ports/dash/signames.silt.c',
  'vendor/dash-0.5.13.5/src/syntax.c',
)

dash_includes = include_directories(
  'include/posix',
  'ports/dash',
  'vendor/dash-0.5.13.5/src',
  'vendor/dash-0.5.13.5/src/bltin',
)

dash_c_args = [
  '-march=armv8-a',
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  '-DBSD=1',
  '-DSHELL=1',
  '-include', source_root / 'ports/dash/config.silt.h',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-discarded-qualifiers',
]

dash_port_archive = static_library(
  'silt-dash-port',
  dash_sources,
  include_directories: dash_includes,
  c_args: dash_c_args,
  install: false,
)

silt_libc_sources = files(
  'libc/auth.c',
  'libc/bsearch.c',
  'libc/cleanup.c',
  'libc/ctype.c',
  'libc/fd/fd_table.c',
  'libc/fd/fd_path.c',
  'libc/fd/fd_io.c',
  'libc/fd/fd_meta.c',
  'libc/fd/fd_dir.c',
  'libc/fd/fd_stream.c',
  'libc/fd/fd_tty.c',
  'libc/fd/fd_poll.c',
  'libc/fnmatch.c',
  'libc/format.c',
  'libc/stdio.c',
  'libc/exit.c',
  'libc/memory.c',
  'libc/integer.c',
  'libc/netdb.c',
  'libc/passwd.c',
  'libc/poll.c',
  'libc/process.c',
  'libc/random.c',
  'libc/resource.c',
  'libc/runtime.c',
  'libc/setjmp.S',
  'libc/socket.c',
  'libc/startup.c',
  'libc/syslog.c',
  'libc/terminal.c',
  'libc/time.c',
  'libc/crt0.S',
)
silt_libc_includes = include_directories(
  'include/posix',
  neva_source_dir / 'apps',
  neva_source_dir / 'ports',
)
silt_libc_c_args = [
  '-march=armv8-a',
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  '-Os',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-std=c2x',
  '-fstack-protector-strong',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
]
silt_libc = static_library(
  'silt-libc',
  silt_libc_sources,
  include_directories: silt_libc_includes,
  c_args: silt_libc_c_args,
  install: false,
)

subdir('ports/zlib')
subdir('ports/libressl')
subdir('ports/openssh')

test(
  'dash-required-symbol-contract',
  find_program('tools/audit_dash_symbols.sh'),
  args: [
    dash_port_archive,
    files('ports/dash/required-symbols.txt'),
  ],
)

test(
  'rootfs-harness-framing',
  python,
  args: files('tools/test_rootfs_harness.py'),
)

test(
  'dash-linux-interrupt-reference',
  find_program('python3'),
  args: [files('tools/test_dash_interrupt.py'), source_root / 'vendor/dash-0.5.13.5/src/dash'],
)

test(
  'dash-linux-job-trap-reference',
  python,
  args: [files('tools/test_dash_jobs.py'), source_root / 'vendor/dash-0.5.13.5/src/dash'],
)

test(
  'dash-linux-resource-reference',
  python,
  args: [files('tools/test_dash_resources.py'), source_root / 'vendor/dash-0.5.13.5/src/dash'],
  timeout: 120,
)

test(
  'dash-linux-descriptor-reference',
  python,
  args: [files('tools/test_dash_descriptors.py'), source_root / 'vendor/dash-0.5.13.5/src/dash'],
  timeout: 120,
)

test(
  'dash-linux-read-signal-reference',
  python,
  args: [files('tools/test_dash_read_signal.py'), source_root / 'vendor/dash-0.5.13.5/src/dash'],
)

session_reference = executable(
  'silt-session-linux-reference',
  'apps/check-sessions.c',
  native: true,
  c_args: ['-DSILT_REFERENCE_HOST', '-Wall', '-Wextra', '-Werror'],
  install: false,
)
test('session-linux-pty-reference', session_reference, timeout: 30)

silt_app_names = [
  'check-cleanup',
  'check-faults',
  'check-m3a',
  'check-m3b',
  'check-m4a',
  'check-m4b',
  'check-pager-smp',
  'check-pipes',
  'check-signals',
  'check-terminal',
  'false',
  'fileutils',
  'vi',
  'id',
  'meminfo',
  'ps',
  'sysinfo',
  'true',
  'uname',
  'whoami',
]
silt_app_c_args = [
  '-march=armv8-a',
  '-ffreestanding',
  '-nostdlib',
  '-Os',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-std=c2x',
  '-fstack-protector-strong',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
  '-I' + source_root / 'apps',
  '-I' + source_root / 'include/posix',
  '-I' + neva_source_root / 'apps',
  '-I' + neva_source_root / 'ports',
  '-I' + neva_source_root / 'services/initd/include',
]
silt_app_link_args = [
  '-S',
  '-z', 'max-page-size=4096',
  '-T', neva_user_linker,
  '--gc-sections',
  '-nostdlib',
  '-static',
]

dash_app = custom_target(
  'silt-dash-app',
  output: 'dash.elf',
  command: [cross_ld] + silt_app_link_args + [
    '--start-group', dash_port_archive, silt_libc, neva_libneva, '--end-group',
    '-o', '@OUTPUT@',
  ],
  depends: [dash_port_archive, silt_libc],
)

test(
  'dash-linked-symbol-closure',
  python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), dash_app],
)

session_object = custom_target(
  'silt-session-check-object',
  input: 'apps/check-sessions.c',
  output: 'silt_session_checks.o',
  depfile: 'silt_session_checks.o.d',
  command: [cross_cc] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

exec_check_object = custom_target(
  'silt-exec-check-object',
  input: 'apps/check-exec.c',
  output: 'silt_exec_checks.o',
  depfile: 'silt_exec_checks.o.d',
  command: [cross_cc] + silt_app_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

silt_app_targets = {}
foreach app_name : silt_app_names
  app_extra_c_args = []
  app_extra_link_args = []
  app_extra_deps = []
  app_link_inputs = [
    '@INPUT@', '--start-group', silt_libc, neva_libneva, '--end-group',
  ]
  if app_name == 'check-m4a'
    app_extra_c_args = [
      '-isystem', zlib_include_dir,
      '-DZ_HAVE_STDARG_H=1',
      '-DZ_HAVE_UNISTD_H=1',
      '-DSTDC',
    ]
    app_link_inputs = [
      '@INPUT@', '--start-group', silt_zlib, silt_libc, neva_libneva, '--end-group',
    ]
    app_extra_deps = [silt_zlib]
  endif
  if app_name == 'check-m4b'
    app_extra_c_args = [
      '-isystem', libressl_include_dir,
    ]
    app_link_inputs = [
      '@INPUT@', '--start-group', silt_crypto, silt_libc, neva_libneva, '--end-group',
    ]
    app_extra_deps = [silt_crypto]
  endif
  if app_name == 'check-signals'
    app_link_inputs = ['@INPUT@', session_object, exec_check_object, '--start-group', silt_libc, neva_libneva, '--end-group']
  endif
  if app_name == 'true'
    app_extra_link_args = ['--undefined=pager_exec_probe']
    # /bin/true is also Neva's bounded two-page PagerFile execution fixture.
    # Keep that dedicated probe image minimal; it does not use descriptors.
    app_link_inputs = [neva_crt0, '@INPUT@', neva_libneva]
  endif
  app_object = custom_target(
    'silt-' + app_name + '-object',
    input: 'apps/' + app_name + '.c',
    output: 'silt_' + app_name + '.o',
    depfile: 'silt_' + app_name + '.o.d',
    command: [
      cross_cc,
    ] + silt_app_c_args + app_extra_c_args + [
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
  )
  app_target = custom_target(
    'silt-' + app_name + '-app',
    input: app_object,
    output: app_name + '.elf',
    command: [cross_ld] + silt_app_link_args + app_extra_link_args
      + app_link_inputs + ['-o', '@OUTPUT@'],
    depends: app_extra_deps,
  )
  silt_app_targets += {app_name: app_target}
endforeach

libgcc_path = run_command(cross_cc, '-print-libgcc-file-name', check: true).stdout().strip()
subdir('ports/coreutils')
coreutils_app = custom_target(
  'silt-coreutils-app',
  output: 'coreutils.elf',
  command: [cross_ld] + silt_app_link_args + [
    '-S',
    '--start-group', coreutils_commands, coreutils_support, silt_libc, neva_libneva, libgcc_path,
    '--end-group', '-o', '@OUTPUT@',
  ],
  depends: coreutils_commands + [coreutils_support, silt_libc],
)
test('coreutils-linked-symbol-closure', python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), coreutils_app])
silt_app_targets += {'coreutils': coreutils_app}
silt_app_names += ['coreutils']

ssh_keygen_app = custom_target(
  'silt-ssh-keygen-app',
  output: 'ssh-keygen.elf',
  command: [cross_ld] + silt_app_link_args + [
    '-S',
    '--start-group', silt_ssh_keygen_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc, neva_libneva, libgcc_path,
    '--end-group', '-o', '@OUTPUT@',
  ],
  depends: [silt_ssh_keygen_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc],
)
test('ssh-keygen-linked-symbol-closure', python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), ssh_keygen_app])
silt_app_targets += {'ssh-keygen': ssh_keygen_app}
silt_app_names += ['ssh-keygen']

ssh_app = custom_target(
  'silt-ssh-app',
  output: 'ssh.elf',
  command: [cross_ld] + silt_app_link_args + [
    '-S',
    '--start-group', silt_ssh_client_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc, neva_libneva, libgcc_path,
    '--end-group', '-o', '@OUTPUT@',
  ],
  depends: [silt_ssh_client_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc],
)
test('ssh-linked-symbol-closure', python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), ssh_app])
silt_app_targets += {'ssh': ssh_app}
silt_app_names += ['ssh']

sshd_app = custom_target(
  'silt-sshd-app',
  output: 'sshd.elf',
  command: [cross_ld] + silt_app_link_args + [
    '-S',
    '--start-group', silt_sshd_lib, silt_sshd_common_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc, neva_libneva, libgcc_path,
    '--end-group', '-o', '@OUTPUT@',
  ],
  depends: [silt_sshd_lib, silt_sshd_common_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc],
)
test('sshd-linked-symbol-closure', python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), sshd_app])
silt_app_targets += {'sshd': sshd_app}
silt_app_names += ['sshd']

sshd_session_app = custom_target(
  'silt-sshd-session-app',
  output: 'sshd-session.elf',
  command: [cross_ld] + silt_app_link_args + [
    '-S',
    '--start-group', silt_sshd_session_lib, silt_sshd_common_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc, neva_libneva, libgcc_path,
    '--end-group', '-o', '@OUTPUT@',
  ],
  depends: [silt_sshd_session_lib, silt_sshd_common_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc],
)
test('sshd-session-linked-symbol-closure', python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), sshd_session_app])
silt_app_targets += {'sshd-session': sshd_session_app}
silt_app_names += ['sshd-session']

sshd_auth_app = custom_target(
  'silt-sshd-auth-app',
  output: 'sshd-auth.elf',
  command: [cross_ld] + silt_app_link_args + [
    '-S',
    '--start-group', silt_sshd_auth_lib, silt_sshd_common_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc, neva_libneva, libgcc_path,
    '--end-group', '-o', '@OUTPUT@',
  ],
  depends: [silt_sshd_auth_lib, silt_sshd_common_lib, silt_ssh, silt_openbsd_compat, silt_crypto, silt_zlib, silt_libc],
)
test('sshd-auth-linked-symbol-closure', python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), sshd_auth_app])
silt_app_targets += {'sshd-auth': sshd_auth_app}
silt_app_names += ['sshd-auth']

rootfs_manifest = files('rootfs/manifest.json')
silt_nsh_process_object = custom_target(
  'silt-nsh-process-object',
  input: 'apps/libsilt/process.c',
  output: 'silt_nsh_process.o',
  depfile: 'silt_nsh_process.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
silt_nsh_object = custom_target(
  'silt-nsh-object',
  input: 'apps/nsh/shell.c',
  output: 'silt_nsh.o',
  depfile: 'silt_nsh.o.d',
  command: [
    cross_cc,
  ] + neva_service_c_args + [
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)
silt_nsh_app = custom_target(
  'silt-nsh-app',
  input: [silt_nsh_object, silt_nsh_process_object],
  output: 'shell.elf',
  command: [
    cross_ld,
  ] + neva_service_link_args + [
    neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
  ],
)

neva_unique_apps = [
  ['terminal', 'apps/gui/terminal.c', ['-I' + source_root / 'apps/gui']],
  ['wm', 'apps/gui/wm.c', ['-I' + source_root / 'apps/gui']],
  ['guitest', 'apps/gui/guitest.c', ['-I' + source_root / 'apps/gui']],
  ['login', 'apps/auth/login.c', []],
  ['passwd', 'apps/auth/passwd.c', []],
  ['su', 'apps/auth/su.c', []],
  ['adduser', 'apps/auth/adduser.c', []],
  ['kmsg', 'apps/util/kmsg.c', []],
  ['fastfetch', 'apps/util/fastfetch.c', []],
]
silt_unique_app_targets = {}
foreach app_spec : neva_unique_apps
  uname = app_spec[0]
  usrc = app_spec[1]
  uargs = app_spec[2]
  uobj = custom_target(
    'silt-unique-' + uname + '-object',
    input: usrc,
    output: 'silt_unique_' + uname + '.o',
    depfile: 'silt_unique_' + uname + '.o.d',
    command: [
      cross_cc,
    ] + neva_service_c_args + uargs + [
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
  )
  uapp = custom_target(
    'silt-unique-' + uname + '-app',
    input: uobj,
    output: uname + '.elf',
    command: [
      cross_ld,
    ] + neva_service_link_args + [
      neva_crt0, '@INPUT@', neva_libneva, '-o', '@OUTPUT@',
    ],
  )
  silt_unique_app_targets += {uname: uapp}
endforeach

rootfs_sources = files(
  'rootfs/boot/c1/lines',
  'rootfs/boot/c1/binary',
  'rootfs/boot/c1/long',
  'rootfs/boot/c1/empty',

  'rootfs/usr/share/licenses/coreutils/COPYING',
  'rootfs/usr/share/licenses/libressl/COPYING',
  'rootfs/usr/share/licenses/openssh/LICENCE',
  'rootfs/usr/share/licenses/zlib/LICENSE',
  'rootfs/boot/dash-d2.sh',
  'rootfs/boot/d5-conformance.sh',
  'rootfs/boot/d5/bad',
  'rootfs/boot/d5/long',
  'rootfs/boot/d5/loop',
  'rootfs/boot/d5/missing',
  'rootfs/boot/d5/nested',
  'rootfs/boot/d5/noexec',
  'rootfs/boot/d5/optional',
  'rootfs/boot/check-shebang.sh',
  'rootfs/boot/session',
  'rootfs/boot/session.sh',
  'rootfs/etc/profile',
  'rootfs/etc/motd',
  'rootfs/etc/os-release',
)
rootfs_command = [
  python,
  files('tools/build_rootfs.py'),
  '--formatter', neva_formatter,
  '--manifest', rootfs_manifest,
  '--staging', source_root / 'rootfs',
  '--output', '@OUTPUT@',
]
rootfs_dependencies = [silt_nsh_app]
rootfs_app_names = ['dash', 'nsh'] + silt_app_names
rootfs_app_targets = {'dash': dash_app, 'nsh': silt_nsh_app} + silt_app_targets
foreach app_name : rootfs_app_names
  rootfs_command += ['--app', app_name, rootfs_app_targets[app_name]]
  if app_name != 'nsh'
    rootfs_dependencies += rootfs_app_targets[app_name]
  endif
endforeach

silt_rootfs = custom_target(
  'silt-rootfs',
  input: rootfs_sources,
  depend_files: [rootfs_manifest, neva_formatter],
  output: 'silt-rootfs.img',
  command: rootfs_command,
  depends: rootfs_dependencies,
  build_by_default: true,
)

subdir('services')

test(
  'd5-linux-profile', python,
  args: [files('tools/test_d5_reference.py'), dash_src / 'dash',
         source_root / 'rootfs/boot/d5-conformance.sh'],
)
test(
  'd5-release-image', python,
  args: [files('tools/test_d5_image.py'), '--neva-source', neva_source_root,
         '--neva-build', neva_build_root, '--silt-build', meson.current_build_dir()],
  depends: silt_rootfs,
)

run_target(
  'd5-qemu-test',
  command: [python, files('tools/test_d5_release.py'),
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'd5-release'],
  depends: silt_rootfs,
)

run_target(
  'rootfs-qemu-test',
  command: [
    python,
    files('tools/test_rootfs.py'),
    '--neva-source', neva_source_root,
    '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs,
    '--smp', '4',
  ],
  depends: silt_rootfs,
)

run_target(
  'run',
  command: [
    python,
    files('tools/run_silt.py'),
    '--neva-source', neva_source_root,
    '--neva-build', neva_build_root,
    '--silt-build', meson.current_build_dir(),
    '--skip-build',
    '--console-tty',
  ],
  depends: silt_rootfs,
)

summary(
  {
    'dash version': '0.5.13.5',
    'dash mode': 'D5 /bin/sh release',
    'coreutils': 'GNU 9.11 C2b-2b: 40 commands including mv, chmod and stat',
    'zlib': '1.3.1 (static freestanding libsilt-z)',
    'libcrypto': 'LibreSSL 4.4.1 (static freestanding libsilt-crypto)',
    'openssh': '10.6p2 (M5c-2: libssh + ssh-keygen + ssh + sshd + sshd.service)',
    'job control': 'enabled through capability-scoped process groups and ttyd',
    'line editing': 'disabled (dash SMALL configuration)',
    'Neva source': neva_source_dir,
    'Neva build': neva_build_dir,
    'rootfs image': meson.current_build_dir() / 'silt-rootfs.img',
  },
  section: 'Silt port status',
)

foreach fixture : ['stdio', 'format', 'env', 'strtod', 'random', 'time', 'exit', 'integer', 'read', 'cwd']
  fixture_app = executable('coreutils-' + fixture + '-test',
    'tests/coreutils_' + fixture + '.c', native: true,
    c_args: ['-Wall', '-Wextra', '-Werror', '-fno-builtin'], install: false)
  test('coreutils-' + fixture, fixture_app)
endforeach

test('coreutils-image', python,
  args: [files('tools/test_coreutils_image.py'), silt_rootfs, coreutils_app],
  depends: silt_rootfs)
run_target('coreutils-qemu-test',
  command: [python, files('tools/test_coreutils.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c0'],
  depends: silt_rootfs)
run_target('coreutils-streams-qemu-test',
  command: [python, files('tools/test_coreutils_streams.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c1'],
  depends: silt_rootfs)

coreutils_environment_reference = executable('coreutils-environment-reference',
  'tests/coreutils_environment.c', native: true,
  c_args: ['-Wall', '-Wextra', '-Werror'], install: false)

coreutils_path_test = executable('coreutils-path-test', 'tests/coreutils_path.c',
  native: true, include_directories: include_directories(neva_source_dir / 'ports'),
  c_args: ['-Wall', '-Wextra', '-Werror'], install: false)
test('coreutils-path', coreutils_path_test)

m3a_csprng_test = executable('m3a-csprng-test', 'tests/m3a_csprng.c',
  native: true, include_directories: include_directories(neva_source_dir / 'ports'),
  c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-std=c2x'], install: false)
test('m3a-csprng', m3a_csprng_test)

m3a_select_macros_test = executable('m3a-select-macros-test', 'tests/m3a_select_macros.c',
  native: true, include_directories: include_directories('include/posix'),
  c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-std=c2x'], install: false)
test('m3a-select-macros', m3a_select_macros_test)

m3b_net_helpers_test = executable('m3b-net-helpers-test', 'tests/m3b_net_helpers.c',
  native: true,
  c_args: ['-Wall', '-Wextra', '-Wpedantic', '-Werror', '-std=c2x'], install: false)
test('m3b-net-helpers', m3b_net_helpers_test)

test(
  'zlib-linked-symbol-closure',
  python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), silt_app_targets['check-m4a']],
)

test(
  'libcrypto-linked-symbol-closure',
  python,
  args: [files('tools/audit_dash_link.py'), '--nm', cross_nm.full_path(), silt_app_targets['check-m4b']],
)

m4a_zlib_vectors_test = executable(
  'm4a-zlib-vectors-test',
  ['tests/m4a_zlib_vectors.c'] + zlib_sources,
  native: true,
  include_directories: include_directories('vendor/zlib-1.3.1'),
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

run_target('coreutils-inspection-qemu-test',
  command: [python, files('tools/test_coreutils_inspection.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--environment-reference', coreutils_environment_reference,
    '--output', meson.current_build_dir() / 'coreutils-c2a'],
  depends: [silt_rootfs, coreutils_environment_reference])
run_target('coreutils-c3a-qemu-test',
  command: [python, files('tools/test_coreutils_c3a.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c3a'],
  depends: silt_rootfs)
run_target('coreutils-c3b-qemu-test',
  command: [python, files('tools/test_coreutils_c3b.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c3b'],
  depends: silt_rootfs)
run_target('coreutils-c3c-qemu-test',
  command: [python, files('tools/test_coreutils_c3c.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c3c'],
  depends: silt_rootfs)
run_target('coreutils-c2b-qemu-test',
  command: [python, files('tools/test_coreutils_c2b.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c2b'],
  depends: silt_rootfs)
run_target('coreutils-c2b2-qemu-test',
  command: [python, files('tools/test_coreutils_c2b2.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c2b2'],
  depends: silt_rootfs)
run_target('coreutils-c2b2b-qemu-test',
  command: [python, files('tools/test_coreutils_c2b2b.py'),
    '--reference', meson.current_build_dir() / 'coreutils-reference/build/src',
    '--neva-source', neva_source_root, '--neva-build', neva_build_root,
    '--rootfs', silt_rootfs, '--smp', '4',
    '--output', meson.current_build_dir() / 'coreutils-c2b2b'],
  depends: silt_rootfs)
run_target('m3a-qemu-test',
  command: [python, files('tools/test_m3a.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm3a-qemu'],
  depends: silt_rootfs)
run_target('m3b-qemu-test',
  command: [python, files('tools/test_m3b.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm3b-qemu'],
  depends: silt_rootfs)
run_target('m4a-qemu-test',
  command: [python, files('tools/test_m4a.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm4a-qemu'],
  depends: silt_rootfs)
run_target('m4b-qemu-test',
  command: [python, files('tools/test_m4b.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm4b-qemu'],
  depends: silt_rootfs)
run_target('m5a-qemu-test',
  command: [python, files('tools/test_m5a.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm5a-qemu'],
  depends: silt_rootfs)
run_target('m5b-qemu-test',
  command: [python, files('tools/test_m5b.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm5b-qemu'],
  depends: silt_rootfs)
run_target('m5c-qemu-test',
  command: [python, files('tools/test_m5c.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm5c-qemu'],
  depends: silt_rootfs)
run_target('m5c-service-qemu-test',
  command: [python, files('tools/test_m5c_service.py'),
    '--neva-source', neva_source_root,
    '--kernel', neva_build_root / 'neva.elf',
    '--smp', '4',
    '--output', meson.current_build_dir() / 'm5c-service-qemu'],
  depends: silt_rootfs)
