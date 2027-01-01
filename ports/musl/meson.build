clang_musl = find_program('clang', native: true)
cross_ar = find_program('ar', native: false)
python3_prog = find_program('python3', native: true)

musl_vendor_dir = meson.project_source_root() / 'vendor' / 'musl-1.2.5'
musl_gen_inc_dir = meson.current_build_dir() / 'gen_inc'
musl_override_dir = meson.current_source_dir() / 'override'
musl_obj_dir = meson.current_build_dir() / 'objs'

musl_is_mips32 = silt_arch == 'mips32'
musl_arch_name = musl_is_mips32 ? 'mips' : 'aarch64'
musl_target_triple = musl_is_mips32 ? 'mipsel-none-elf' : 'aarch64-linux-musl'
if musl_is_mips32
  musl_arch_c_flags = [
    '-march=mips32',
    '-mabi=32',
    '-msoft-float',
    '-mno-abicalls',
    '-G', '0',
    '-fno-pic',
    '-fno-pie',
    '-Os',
    '-ffunction-sections',
    '-fdata-sections',
    '-Wno-atomic-alignment',
  ]
  musl_crt_arch_flags = musl_arch_c_flags
  musl_setjmp_arch_flags = musl_arch_c_flags
elif silt_headless
  musl_arch_c_flags = ['-Os'] + silt_arm64_cpu_args + ['-ffunction-sections', '-fdata-sections']
  musl_crt_arch_flags = silt_arm64_cpu_args + ['-ffunction-sections', '-fdata-sections']
  musl_setjmp_arch_flags = silt_arm64_cpu_args
else
  musl_arch_c_flags = ['-fPIC', '-O2'] + silt_arm64_cpu_args + ['-ffunction-sections', '-fdata-sections']
  musl_crt_arch_flags = ['-fPIE']
  musl_setjmp_arch_flags = ['-fPIC']
endif

musl_gen_headers = custom_target(
  'musl-gen-headers',
  input: [
    musl_vendor_dir / ('arch/' + musl_arch_name + '/bits/alltypes.h.in'),
    musl_vendor_dir / 'include/alltypes.h.in',
    musl_vendor_dir / ('arch/' + musl_arch_name + '/bits/syscall.h.in'),
  ],
  output: 'musl_headers.stamp',
  command: [
    python3_prog,
    meson.current_source_dir() / 'tools/gen_headers.py',
    '--musl-dir', musl_vendor_dir,
    '--out-dir', musl_gen_inc_dir,
    '--arch', musl_arch_name,
    '--stamp', '@OUTPUT@',
  ],
  build_by_default: true,
)

musl_headers_dep = declare_dependency(sources: [musl_gen_headers])

musl_public_inc_flags = [
  '-isystem', musl_gen_inc_dir,
  '-isystem', musl_vendor_dir / ('arch/' + musl_arch_name),
  '-isystem', musl_vendor_dir / 'arch/generic',
  '-isystem', musl_vendor_dir / 'include',
]

musl_gcc_builtin_inc = run_command(
  cross_cc, '-print-file-name=include', check: true,
).stdout().strip()

musl_gcc_inc_flags = [
  '-nostdinc',
] + musl_public_inc_flags + [
  '-idirafter', musl_gcc_builtin_inc,
]

musl_app_c_args = [
  '-ffreestanding',
  '-nostdlib',
  '-O2',
  '-Wall',
  '-Wextra',
  '-Werror',
  '-std=gnu11',
  '-D_GNU_SOURCE',
  '-ffile-prefix-map=' + meson.project_source_root() + '=.',
  '-fdebug-prefix-map=' + meson.project_source_root() + '=.',
] + (musl_is_mips32 ? musl_arch_c_flags : (silt_arm64_cpu_args + ['-ffunction-sections', '-fdata-sections', '-fstack-protector-strong'])) + musl_gcc_inc_flags

musl_core_cmd = [
  python3_prog,
  meson.current_source_dir() / 'tools/build_musl_core.py',
  '--musl-dir', musl_vendor_dir,
  '--override-dir', musl_override_dir,
  '--gen-inc-dir', musl_gen_inc_dir,
  '--obj-dir', musl_obj_dir,
  '--clang', clang_musl.full_path(),
  '--ar', cross_ar.full_path(),
  '--arch', musl_arch_name,
  '--target', musl_target_triple,
  '--output', '@OUTPUT@',
]
if musl_is_mips32
  foreach f : musl_arch_c_flags
    musl_core_cmd += ['--extra-cflag=' + f]
  endforeach
else
  foreach f : silt_arm64_cpu_args
    musl_core_cmd += ['--extra-cflag=' + f]
  endforeach
  if silt_headless
    musl_core_cmd += ['--extra-cflag=-Os']
  endif
endif

musl_core_lib = custom_target(
  'musl-core-lib',
  input: [
    musl_gen_headers,
    files('override/syscall_arch.h'),
    files('tools/build_musl_core.py'),
  ],
  output: 'libmusl_core.a',
  command: musl_core_cmd,
  build_by_default: true,
)

silt_musl_sys_sources = [
  'getpwent_a.c',
  'silt_ext.c',
  'silt_musl_runtime.c',
  'sys_dispatch.c',
  'sys_drm.c',
  'sys_event.c',
  'sys_fd.c',
  'sys_fs.c',
  'sys_mem.c',
  'sys_net.c',
  'sys_proc.c',
  'sys_procfs.c',
  'sys_snd.c',
  'sys_time_misc.c',
  'sys_tty.c',
]

silt_musl_sys_cflags = [
  '--target=' + musl_target_triple,
  '-std=gnu11',
  '-D_GNU_SOURCE',
  '-ffreestanding',
  '-nostdinc',
  '-Wall',
  '-Wextra',
  '-Werror',
  '-isystem', musl_gen_inc_dir,
  '-isystem', musl_vendor_dir / ('arch/' + musl_arch_name),
  '-isystem', musl_vendor_dir / 'arch/generic',
  '-isystem', musl_vendor_dir / 'src/include',
  '-isystem', musl_vendor_dir / 'src/internal',
  '-isystem', musl_vendor_dir / 'include',
  '-I', musl_override_dir,
  '-I', meson.current_source_dir() / 'silt_sys',
  '-I', meson.project_source_root() / 'include/silt',
  '-idirafter', neva_source_root / 'apps',
  '-idirafter', neva_source_root / 'ports',
] + musl_arch_c_flags

silt_musl_sys_objs = []
foreach src : silt_musl_sys_sources
  obj_name = src.underscorify() + '.o'
  silt_musl_sys_objs += custom_target(
    'silt-musl-' + src.underscorify(),
    input: ['silt_sys/' + src, musl_gen_headers],
    output: obj_name,
    depfile: obj_name + '.d',
    depend_files: ['silt_sys/silt_sys_internal.h'],
    command: [
      clang_musl,
      silt_musl_sys_cflags,
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT0@',
      '-o', '@OUTPUT@',
    ],
    build_by_default: true,
  )
endforeach

silt_musl_setjmp_obj = custom_target(
  'silt-musl-setjmp',
  input: musl_is_mips32 ? 'arch/mips32/setjmp_silt.S' : 'arch/arm64/setjmp_silt.S',
  output: 'setjmp_silt.o',
  command: [
    clang_musl,
    '--target=' + musl_target_triple,
    '-Wa,--noexecstack',
  ] + musl_setjmp_arch_flags + [
    '-c', '@INPUT@',
    '-o', '@OUTPUT@',
  ],
  build_by_default: true,
)

silt_musl_crt0_obj = custom_target(
  'silt-musl-crt0',
  input: musl_is_mips32 ? 'arch/mips32/crt0.S' : 'arch/arm64/crt0.S',
  output: 'musl_crt0.o',
  command: [
    clang_musl,
    '--target=' + musl_target_triple,
  ] + musl_crt_arch_flags + [
    '-c', '@INPUT@',
    '-o', '@OUTPUT@',
  ],
  build_by_default: true,
)

silt_musl_start_obj = custom_target(
  'silt-musl-start',
  input: ['silt_sys/silt_musl_start.c', musl_gen_headers],
  output: 'silt_musl_start.o',
  command: [
    clang_musl,
    '--target=' + musl_target_triple,
    '-std=gnu11',
    '-ffreestanding',
    '-nostdinc',
    '-Os',
    '-Wall',
    '-Wextra',
    '-Werror',
  ] + musl_crt_arch_flags + musl_public_inc_flags + [
    '-c', '@INPUT0@',
    '-o', '@OUTPUT@',
  ],
  build_by_default: true,
)

silt_musl_crt_objs = [silt_musl_crt0_obj, silt_musl_start_obj]

if silt_headless
  silt_musl_static_dl_obj = custom_target(
    'silt-musl-static-dl',
    input: [
      musl_is_mips32 ? 'arch/mips32/static_dl_stubs.c' : 'arch/arm64/static_dl_stubs.c',
      musl_gen_headers,
    ],
    output: 'static_dl_stubs.o',
    command: [
      clang_musl,
      '--target=' + musl_target_triple,
      '-std=gnu11',
      '-ffreestanding',
      '-nostdinc',
      '-Wall',
      '-Wextra',
      '-Werror',
    ] + musl_arch_c_flags + musl_public_inc_flags + [
      '-c', '@INPUT0@',
      '-o', '@OUTPUT@',
    ],
    build_by_default: true,
  )

  silt_musl_sys_lib_objs = silt_musl_sys_objs + [
    silt_musl_setjmp_obj,
    silt_musl_static_dl_obj,
  ]

  if musl_is_mips32
    silt_musl_softfloat_obj = custom_target(
      'silt-musl-softfloat',
      input: ['arch/mips32/softfloat.c', musl_gen_headers],
      output: 'musl_softfloat.o',
      command: [
        clang_musl,
        '--target=' + musl_target_triple,
        '-std=gnu11',
        '-ffreestanding',
        '-nostdinc',
        '-Wall',
        '-Wextra',
        '-Werror',
      ] + musl_arch_c_flags + musl_public_inc_flags + [
        '-c', '@INPUT0@',
        '-o', '@OUTPUT@',
      ],
      build_by_default: true,
    )
    silt_musl_sys_lib_objs += [silt_musl_softfloat_obj]
  endif

  silt_musl_sys_lib = custom_target(
    'silt-musl-sys-lib',
    input: silt_musl_sys_lib_objs,
    output: 'libsilt_musl_sys.a',
    command: [cross_ar, 'rcs', '@OUTPUT@', '@INPUT@'],
    build_by_default: true,
  )

  silt_musl_static_lib = custom_target(
    'libmusl_silt.a',
    input: [silt_musl_sys_lib, musl_core_lib],
    depend_files: files('tools/merge_ar.py'),
    output: 'libmusl_silt.a',
    command: [
      python3_prog,
      meson.current_source_dir() / 'tools/merge_ar.py',
      '--ar', cross_ar.full_path(),
      '--output', '@OUTPUT@',
      '@INPUT0@',
      '@INPUT1@',
    ],
    build_by_default: true,
  )

  silt_musl_static_link_libs = [silt_musl_static_lib, neva_libneva]
  if libgcc_path != ''
    silt_musl_static_link_libs += [libgcc_path]
  endif
else
  silt_musl_so = custom_target(
    'libmusl_silt.so.1',
    input: [
      musl_core_lib,
      silt_musl_sys_objs,
      silt_musl_setjmp_obj,
      ld_silt_so,
      neva_libneva_arch_syscall_pic,
      neva_libneva_pic,
    ],
    output: 'libmusl_silt.so.1',
    command: [
      cross_cc,
      silt_dyn_so_link_args,
      '-Wl,-soname,libmusl_silt.so.1',
      '-Wl,--no-undefined',
      '-Wl,--exclude-libs,libgcc.a',
      '-Wl,--whole-archive',
      musl_core_lib,
      silt_musl_sys_objs,
      silt_musl_setjmp_obj,
      '-Wl,--no-whole-archive',
      ld_silt_so,
      neva_libneva_arch_syscall_pic,
      neva_libneva_pic,
      libgcc_path,
      '-o', '@OUTPUT@',
    ],
    build_by_default: true,
  )

  silt_lib_targets += {'libmusl_silt.so.1': silt_musl_so}
  silt_lib_names += ['libmusl_silt.so.1']
endif
