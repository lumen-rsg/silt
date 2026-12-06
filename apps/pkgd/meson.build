pkgd_app = executable(
  'pkgd',
  [
    'main.c',
    'spkg_verify.c',
    'pkgd_db.c',
    'pkgd_solve.c',
    'pkgd_tx.c',
    'pkgd_http.c',
    'pkgd_repo.c',
    silt_musl_crt_objs,
  ],
  include_directories: [
    libsolv_includes,
  ],
  c_args: silt_musl_app_c_args + [
    '-fPIE',
    '-Wno-unused-parameter',
    '-I' + sqlite3_include_dir,
    '-I' + zlib_include_dir,
    '-I' + libressl_include_dir,
  ],
  link_args: silt_dyn_pie_link_args,
  link_with: [
    silt_sqlite3_so,
    silt_solv_so,
    silt_zlib_so,
    silt_ssl_so,
    silt_crypto_so,
    silt_musl_so,
    ld_silt_so,
  ],
  objects: [libgcc_path],
  pie: false,
  build_by_default: true,
)

silt_app_targets += {'pkgd': pkgd_app}
silt_app_names += ['pkgd']
