cross_lld = find_program('ld.lld')
cross_ranlib = find_program('llvm-ranlib', 'ranlib')
cross_nm = find_program('llvm-nm', 'nm')
cross_strip = find_program('llvm-strip', 'strip')

zsh_static_app = custom_target(
  'silt-zsh-static',
  input: [
    files('build_zsh_static.py'),
    musl_core_lib,
    silt_musl_sys_lib,
    silt_musl_crt0_obj,
    silt_musl_start_obj,
  ],
  output: 'zsh.elf',
  command: [
    python3_prog,
    files('build_zsh_static.py'),
    '--ncurses-tarball', meson.project_source_root() / 'subprojects/packagecache/ncurses-6.5.tar.gz',
    '--zsh-tarball', meson.project_source_root() / 'subprojects/packagecache/zsh-5.9.2.tar.xz',
    '--work-dir', meson.current_build_dir() / 'work',
    '--output', '@OUTPUT@',
    '--clang', clang_musl.full_path(),
    '--lld', cross_lld.full_path(),
    '--ar', cross_ar.full_path(),
    '--ranlib', cross_ranlib.full_path(),
    '--nm', cross_nm.full_path(),
    '--strip', cross_strip.full_path(),
    '--linker-script', neva_user_linker,
    '--crt0', silt_musl_crt0_obj.full_path(),
    '--crt-start', silt_musl_start_obj.full_path(),
    '--musl-lib', silt_musl_sys_lib.full_path(),
    '--musl-lib', musl_core_lib.full_path(),
    '--musl-lib', neva_libneva,
    '--inc-dir', musl_gen_inc_dir,
    '--inc-dir', musl_vendor_dir / 'arch/mips',
    '--inc-dir', musl_vendor_dir / 'arch/generic',
    '--inc-dir', musl_vendor_dir / 'include',
    '--builtin-inc', musl_gcc_builtin_inc,
  ],
  build_by_default: true,
)

silt_app_targets += {'zsh': zsh_static_app}
silt_app_names += ['zsh']
