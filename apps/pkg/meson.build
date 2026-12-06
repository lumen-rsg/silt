pkg_app = executable(
  'pkg',
  ['main.c', silt_musl_crt_objs],
  c_args: silt_musl_app_c_args + ['-fPIE'],
  link_args: silt_dyn_pie_link_args,
  link_with: [silt_musl_so, ld_silt_so],
  objects: [libgcc_path],
  pie: false,
  build_by_default: true,
)

silt_app_targets += {'pkg': pkg_app}
silt_app_names += ['pkg']
