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
libgcc_path = ''
if host_machine.cpu_family() != 'mips'
  libgcc_path = run_command(cross_cc, '-print-libgcc-file-name', check: true).stdout().strip()
endif

source_root = meson.current_source_dir()
silt_headless = get_option('profile') == 'headless'
silt_arch_map = {
  'aarch64': 'arm64',
  'arm': 'armhf',
  'mips': 'mips32',
  'x86_64': 'x64',
  'riscv64': 'riscv',
}
silt_arch = silt_arch_map[host_machine.cpu_family()]
silt_cpu_profile = get_option('cpu_profile')
if silt_cpu_profile == 'auto' or silt_cpu_profile == 'cortex-a72'
  silt_arm64_cpu_args = ['-march=armv8-a', '-mtune=cortex-a72']
elif silt_cpu_profile == 'armv8.2-lse'
  silt_arm64_cpu_args = ['-march=armv8.2-a+lse+crypto', '-mtune=neoverse-n1']
elif silt_cpu_profile == 'rk3588'
  silt_arm64_cpu_args = ['-march=armv8.2-a+lse+crypto+dotprod', '-mtune=cortex-a76']
else
  error('unsupported cpu_profile: ' + silt_cpu_profile)
endif
dash_root = source_root / 'vendor/dash-0.5.13.5'
dash_src = dash_root / 'src'
neva_source_dir = get_option('neva_source_dir')
neva_build_dir = get_option('neva_build_dir')
neva_source_root = source_root / neva_source_dir
neva_build_root = source_root / neva_build_dir

if not fs.is_dir(dash_src) or not fs.is_file(dash_src / 'builtins.c')
  error('dash sources are not prepared; run tools/prepare_dash.sh before meson setup')
endif

if not fs.is_dir(neva_source_dir)
  warning('Neva source checkout not found at ' + neva_source_dir)
endif

neva_crt0 = neva_build_root / 'apps/crt0.o'
neva_libneva = neva_build_root / 'apps/libneva.a'
neva_libneva_pic = neva_build_root / 'apps/libneva_pic.a'
neva_libneva_arch_syscall_pic = neva_build_root / 'apps/libneva_arch_user_syscall_pic.o'
if host_machine.cpu_family() == 'mips'
  neva_user_linker = neva_source_root / 'apps/user_mips32.ld'
  mips_musl_dir = source_root / 'vendor/musl-1.2.5'
  mips_sysinc_dir = meson.current_build_dir() / 'mips_sysinc'
  run_command(
    python,
    source_root / 'ports/musl/tools/gen_headers.py',
    '--musl-dir', mips_musl_dir,
    '--out-dir', mips_sysinc_dir,
    '--arch', 'mips',
    check: true,
  )
  clang_builtin_inc = run_command(
    cross_cc, '--target=mipsel-none-elf', '-print-file-name=include', check: true,
  ).stdout().strip()
  silt_arch_c_args = [
    '--target=mipsel-none-elf',
    '-march=mips32',
    '-mabi=32',
    '-msoft-float',
    '-mno-abicalls',
    '-G', '0',
    '-fno-pic',
    '-fno-pie',
    '-ffunction-sections',
    '-fdata-sections',
    '-fno-stack-protector',
    '-Wno-atomic-alignment',
    '-D__DEFINED_sigset_t',
    '-D_POSIX_C_SOURCE=200809L',
    '-nostdinc',
    '-isystem', mips_sysinc_dir,
    '-isystem', mips_musl_dir / 'arch/mips',
    '-isystem', mips_musl_dir / 'arch/generic',
    '-isystem', mips_musl_dir / 'include',
    '-idirafter', clang_builtin_inc,
  ]
  silt_link_arch_args = [
    '-m', 'elf32ltsmip',
    '--hash-style=sysv',
    '-z', 'max-page-size=4096',
    '-T', neva_user_linker,
    '-nostdlib',
    '-static',
  ]
else
  neva_user_linker = neva_source_root / 'apps/user.ld'
  silt_arch_c_args = silt_arm64_cpu_args + [
    '-ffunction-sections',
    '-fdata-sections',
    '-fstack-protector-strong',
  ]
  silt_link_arch_args = [
    '-z', 'max-page-size=4096',
    '-T', neva_user_linker,
    '-nostdlib',
    '-static',
  ]
endif

neva_formatter = neva_source_root / 'tools/mknevfs.py'
neva_devd = neva_build_root / 'adapters/drivers/devd.elf'
neva_drv_virtio_net = neva_build_root / 'adapters/drivers/drv-virtio-net.elf'
neva_drv_virtio_blk = neva_build_root / 'adapters/drivers/drv-virtio-blk.elf'
neva_drv_ram_blk = neva_build_root / 'adapters/drivers/drv-ram-blk.elf'
neva_drv_virtio_gpu = neva_build_root / 'adapters/drivers/drv-virtio-gpu.elf'
neva_drv_virtio_input = neva_build_root / 'adapters/drivers/drv-virtio-input.elf'
neva_drv_virtio_snd = neva_build_root / 'adapters/drivers/drv-virtio-snd.elf'
required_neva_sdk = [
  neva_crt0,
  neva_libneva,
  neva_user_linker,
  neva_formatter,
  neva_devd,
  neva_drv_ram_blk,
]
if not silt_headless
  required_neva_sdk += [
    neva_libneva_pic,
    neva_libneva_arch_syscall_pic,
    neva_drv_virtio_net,
    neva_drv_virtio_blk,
    neva_drv_virtio_gpu,
    neva_drv_virtio_input,
    neva_drv_virtio_snd,
  ]
endif
foreach required : required_neva_sdk
  if not fs.is_file(required)
    error('required Neva SDK artifact is missing: ' + required)
  endif
endforeach

neva_service_c_args = silt_arch_c_args + [
  '-ffreestanding',
  '-nostdlib',
  '-O2',
  '-Wall',
  '-std=c2x',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + meson.current_build_dir() + '=build',
  '-I' + neva_source_root / 'apps',
  '-I' + neva_source_root / 'ports',
  '-I' + source_root / 'services/initd/include',
  '-DNEVA_SILT_RAM=1',
  '-DNEVA_SILT_SD=0',
  '-DNEVA_SILT_MINIMAL=1',
  '-DNEVA_USB_SERVICE=0',
]
neva_service_link_args = silt_link_arch_args

silt_app_c_args = silt_arch_c_args + [
  '-ffreestanding',
  '-nostdlib',
  silt_headless ? '-Os' : '-O2',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-std=c2x',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
  '-I' + source_root / 'include/silt',
  '-I' + source_root / 'include/posix',
  '-I' + neva_source_root / 'apps',
  '-I' + neva_source_root / 'ports',
]
silt_app_strip_flag = silt_headless ? '-s' : '-S'
silt_app_link_args = [silt_app_strip_flag, '--gc-sections'] + silt_link_arch_args
silt_dyn_so_link_args = [
  '-shared',
  '-nostdlib',
  '-Wl,-Bsymbolic-functions',
  '-Wl,-z,relro',
  '-Wl,-z,now',
  '-Wl,-z,max-page-size=4096',
  '-Wl,-z,separate-code',
  '-Wl,--hash-style=gnu',
  '-Wl,-S',
]
silt_dyn_pie_link_args = [
  '-pie',
  '-nostdlib',
  '-Wl,-e,_start',
  '-Wl,--dynamic-linker=/lib/ld-silt.so.1',
  '-Wl,-z,relro',
  '-Wl,-z,now',
  '-Wl,-z,max-page-size=4096',
  '-Wl,-z,separate-code',
  '-Wl,--hash-style=gnu',
  '-Wl,--gc-sections',
  '-Wl,-S',
]

silt_app_targets = {}
silt_app_names = []
silt_unique_app_targets = {}
silt_lib_targets = {}
silt_lib_names = []

if silt_headless
  subdir('libc')
  subdir('libs/libsilt')
  subdir('ports/dash')
  if silt_arch == 'mips32'
    subdir('ports/musl')
    subdir('ports/zsh-static')
  endif
  subdir('apps')
else
  subdir('ldso')
  silt_lib_targets += {'ld-silt.so.1': ld_silt_so}
  silt_lib_names += ['ld-silt.so.1']
  subdir('ports/musl')
  silt_musl_app_c_args = silt_arm64_cpu_args + [
    '-ffunction-sections',
    '-fdata-sections',
    '-ffreestanding',
    '-nostdlib',
    '-O2',
    '-Wall',
    '-Wextra',
    '-Wpedantic',
    '-Werror',
    '-std=c2x',
    '-D_GNU_SOURCE',
    '-fstack-protector-strong',
    '-ffile-prefix-map=' + source_root + '=.',
    '-fdebug-prefix-map=' + source_root + '=.',
  ] + musl_gcc_inc_flags + [
    '-I' + source_root / 'include/silt',
    '-idirafter', neva_source_root / 'apps',
    '-idirafter', neva_source_root / 'ports',
  ]
  subdir('libs/libsilt')
  subdir('ports/zlib')
  subdir('ports/sqlite3')
  subdir('ports/libsolv')
  subdir('ports/libffi')
  subdir('ports/wayland')
  subdir('ports/wayland-protocols')
  subdir('ports/libxkbcommon')
  subdir('ports/pixman')
  subdir('ports/weston')
  subdir('ports/libressl')
  subdir('ports/dash')
  subdir('ports/coreutils')
  subdir('ports/openssh')
  subdir('apps')
  subdir('tests/apps')
endif

if silt_headless
  rootfs_manifest = files('rootfs/manifest-headless.json')
  rootfs_sources = files(
    'rootfs/boot/session.sh',
    'rootfs/etc/conf.d/zsh/zshenv',
    'rootfs/etc/conf.d/zsh/zshrc',
    'rootfs/etc/hosts',
    'rootfs/etc/profile',
    'rootfs/etc/resolv.conf',
    'rootfs/etc/motd',
    'rootfs/etc/os-release',
    'rootfs/etc/services',
  )
else
  rootfs_manifest = files('rootfs/manifest.json')
  rootfs_sources = files(
    'rootfs/boot/c1/lines',
    'rootfs/boot/c1/binary',
    'rootfs/boot/c1/long',
    'rootfs/boot/c1/empty',
    'rootfs/usr/share/licenses/coreutils/COPYING',
    'rootfs/usr/share/licenses/libffi/LICENSE',
    'rootfs/usr/share/licenses/libressl/COPYING',
    'rootfs/usr/share/licenses/libsolv/LICENSE.BSD',
    'rootfs/usr/share/licenses/libxkbcommon/LICENSE',
    'rootfs/usr/share/licenses/musl/COPYRIGHT',
    'rootfs/usr/share/licenses/openssh/LICENCE',
    'rootfs/usr/share/licenses/pixman/COPYING',
    'rootfs/usr/share/licenses/sqlite3/LICENSE',
    'rootfs/usr/share/licenses/wayland/COPYING',
    'rootfs/usr/share/licenses/wayland-protocols/COPYING',
    'rootfs/usr/share/licenses/weston/COPYING',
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
    'rootfs/etc/conf.d/zsh/zshenv',
    'rootfs/etc/conf.d/zsh/zshrc',
    'rootfs/etc/hosts',
    'rootfs/etc/pkg/base-packages.json',
    'rootfs/etc/pkg/keys.pub',
    'rootfs/etc/pkg/repos.conf',
    'rootfs/etc/profile',
    'rootfs/etc/resolv.conf',
    'rootfs/etc/motd',
    'rootfs/etc/os-release',
    'rootfs/etc/services',
    'rootfs/etc/ssl/certs/ca-certificates.crt',
    'rootfs/usr/share/X11/xkb/rules/evdev',
    'rootfs/var/lib/pkg/.keep',
  )
endif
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
foreach lib_name : silt_lib_names
  rootfs_command += ['--lib', lib_name, silt_lib_targets[lib_name]]
  rootfs_dependencies += silt_lib_targets[lib_name]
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
if not silt_headless
  subdir('tests')
endif

silt_no_app_asm_check = custom_target(
  'silt-no-app-asm-check',
  output: 'silt_no_app_asm.stamp',
  command: [
    python,
    files('tools/check_no_app_asm.py'),
    '--root', source_root,
    '--stamp', '@OUTPUT@',
  ],
  build_always_stale: true,
  build_by_default: true,
)
test(
  'silt-no-app-asm',
  python,
  args: [files('tools/check_no_app_asm.py'), '--root', source_root],
)

silt_no_hw_in_silt_check = custom_target(
  'silt-no-hw-in-silt-check',
  output: 'silt_no_hw_in_silt.stamp',
  command: [
    python,
    files('tools/check_no_hw_in_silt.py'),
    '--root', source_root,
    '--stamp', '@OUTPUT@',
  ],
  build_always_stale: true,
  build_by_default: true,
)
test(
  'silt-no-hw-in-silt',
  python,
  args: [files('tools/check_no_hw_in_silt.py'), '--root', source_root],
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
    'zlib': '1.3.1 (shared /lib/libz.so.1)',
    'libcrypto': 'LibreSSL 4.4.1 (shared /lib/libcrypto.so.1)',
    'openssh': '10.6p2 (M6c: shared /lib/libssh.so.1 + dynamic PIE ssh/sshd)',
    'job control': 'enabled through capability-scoped process groups and ttyd',
    'line editing': 'disabled (dash SMALL configuration)',
    'Neva source': neva_source_dir,
    'Neva build': neva_build_dir,
    'rootfs image': meson.current_build_dir() / 'silt-rootfs.img',
  },
  section: 'Silt port status',
)
