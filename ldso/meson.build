ldso_c_args = silt_arm64_cpu_args + [
  '-mno-outline-atomics',
  '-ffreestanding',
  '-nostdlib',
  '-fPIC',
  '-ffunction-sections',
  '-fdata-sections',
  '-fstack-protector-strong',
  '-O2',
  '-flto=auto',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-std=c2x',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
  '-D_GNU_SOURCE',
  '-I' + meson.current_source_dir(),
  '-I' + source_root / 'include/silt',
  '-idirafter', source_root / 'vendor/musl-1.2.5/include',
  '-I' + neva_source_root / 'apps',
  '-I' + neva_source_root / 'ports',
]

ldso_c_sources = files(
  'arch/' + silt_arch + '/reloc.c',
  'util.c',
  'hash.c',
  'dynamic.c',
  'map.c',
  'tls.c',
  'resolve.c',
  'dlfcn.c',
  'main.c',
)

ldso_asm_obj = custom_target(
  'ldso-start-obj',
  input: 'arch/' + silt_arch + '/start.S',
  output: 'ldso_start.o',
  depfile: 'ldso_start.o.d',
  command: [
    cross_cc,
    silt_arm64_cpu_args[0],
    '-ffreestanding',
    '-nostdlib',
    '-fPIC',
    '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
    '-c', '@INPUT@', '-o', '@OUTPUT@',
  ],
)

ldso_objs = [ldso_asm_obj]
idx = 0
foreach src : ldso_c_sources
  obj_name = 'ldso_' + idx.to_string() + '.o'
  ldso_objs += custom_target(
    'ldso-obj-' + idx.to_string(),
    input: src,
    output: obj_name,
    depfile: obj_name + '.d',
    command: [cross_cc] + ldso_c_args + [
      '-MMD', '-MQ', '@OUTPUT@', '-MF', '@DEPFILE@',
      '-c', '@INPUT@', '-o', '@OUTPUT@',
    ],
  )
  idx += 1
endforeach

ld_silt_so = custom_target(
  'ld-silt-so',
  input: ldso_objs,
  output: 'ld-silt.so.1',
  command: [
    cross_cc,
  ] + silt_arm64_cpu_args + [
    '-shared',
    '-nostdlib',
    '-flto=auto',
    '-Wl,-Bsymbolic',
    '-Wl,-e,_dl_start_entry',
    '-Wl,-soname,ld-silt.so.1',
    '-Wl,-z,relro',
    '-Wl,-z,now',
    '-Wl,-z,max-page-size=4096',
    '-Wl,-z,separate-code',
    '-Wl,--hash-style=gnu',
    '-Wl,--gc-sections',
    '@INPUT@',
    neva_libneva_arch_syscall_pic,
    '-o', '@OUTPUT@',
  ],
  build_by_default: true,
)

ldso_core_test = executable(
  'ldso_core_test',
  files(
    'tests/ldso_core_test.c',
    'arch/arm64/reloc.c',
    'util.c',
    'hash.c',
    'dynamic.c',
    'tls.c',
    'resolve.c',
    'dlfcn.c',
  ),
  native: true,
  c_args: [
    '-std=c2x',
    '-Wall',
    '-Wextra',
    '-Wpedantic',
    '-Werror',
    '-DLDSO_HOST_TEST=1',
    '-I' + meson.current_source_dir(),
  ],
  install: false,
)
test('ldso-core', ldso_core_test)
