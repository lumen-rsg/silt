libsolv_root = source_root / 'vendor/libsolv-0.7.41'
if not fs.is_file(libsolv_root / 'src/solver.c')
  error(
    'libsolv sources are not prepared; run tools/prepare_libsolv.py before meson setup',
  )
endif

libsolv_includes = include_directories(
  'include',
  '../../vendor/libsolv-0.7.41/src',
)

libsolv_sources = [
  files(
    '../../vendor/libsolv-0.7.41/src/bitmap.c',
    '../../vendor/libsolv-0.7.41/src/poolarch.c',
    '../../vendor/libsolv-0.7.41/src/poolvendor.c',
    '../../vendor/libsolv-0.7.41/src/poolid.c',
    '../../vendor/libsolv-0.7.41/src/pooldep.c',
    '../../vendor/libsolv-0.7.41/src/poollang.c',
    '../../vendor/libsolv-0.7.41/src/poolwhatprovides.c',
    '../../vendor/libsolv-0.7.41/src/pool.c',
    '../../vendor/libsolv-0.7.41/src/strpool.c',
    '../../vendor/libsolv-0.7.41/src/dirpool.c',
    '../../vendor/libsolv-0.7.41/src/solver.c',
    '../../vendor/libsolv-0.7.41/src/solverdebug.c',
    '../../vendor/libsolv-0.7.41/src/repo_solv.c',
    '../../vendor/libsolv-0.7.41/src/repo_write.c',
    '../../vendor/libsolv-0.7.41/src/evr.c',
    '../../vendor/libsolv-0.7.41/src/queue.c',
    '../../vendor/libsolv-0.7.41/src/repo.c',
    '../../vendor/libsolv-0.7.41/src/repodata.c',
    '../../vendor/libsolv-0.7.41/src/repopage.c',
    '../../vendor/libsolv-0.7.41/src/util.c',
    '../../vendor/libsolv-0.7.41/src/policy.c',
    '../../vendor/libsolv-0.7.41/src/solvable.c',
    '../../vendor/libsolv-0.7.41/src/transaction.c',
    '../../vendor/libsolv-0.7.41/src/order.c',
    '../../vendor/libsolv-0.7.41/src/rules.c',
    '../../vendor/libsolv-0.7.41/src/problems.c',
    '../../vendor/libsolv-0.7.41/src/linkedpkg.c',
    '../../vendor/libsolv-0.7.41/src/cplxdeps.c',
    '../../vendor/libsolv-0.7.41/src/chksum.c',
    '../../vendor/libsolv-0.7.41/src/chksum_impl.c',
    '../../vendor/libsolv-0.7.41/src/md5.c',
    '../../vendor/libsolv-0.7.41/src/sha1.c',
    '../../vendor/libsolv-0.7.41/src/sha2.c',
    '../../vendor/libsolv-0.7.41/src/solvversion.c',
    '../../vendor/libsolv-0.7.41/src/selection.c',
    '../../vendor/libsolv-0.7.41/src/fileprovides.c',
    '../../vendor/libsolv-0.7.41/src/diskusage.c',
    '../../vendor/libsolv-0.7.41/src/suse.c',
    '../../vendor/libsolv-0.7.41/src/solver_util.c',
    '../../vendor/libsolv-0.7.41/src/cleandeps.c',
    '../../vendor/libsolv-0.7.41/src/userinstalled.c',
    '../../vendor/libsolv-0.7.41/src/filelistfilter.c',
    '../../vendor/libsolv-0.7.41/src/decision.c',
    '../../vendor/libsolv-0.7.41/src/apk.c',
  ),
  musl_gen_headers,
]

libsolv_c_args = [
  '-march=armv8-a',
  '-mtune=cortex-a72',
  '-ffreestanding',
  '-nostdlib',
  '-fPIC',
  '-O2',
  '-D_GNU_SOURCE',
  '-DLIBSOLV_INTERNAL=1',
  '-DENABLE_COMPLEX_DEPS=1',
  '-DENABLE_LINKED_PKGS=1',
  '-DMULTI_SEMANTICS=1',
  '-DHAVE_STRCHRNUL=1',
  '-fstack-protector-strong',
  '-ffunction-sections',
  '-fdata-sections',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-function',
  '-Wno-unused-but-set-variable',
  '-Wno-implicit-fallthrough',
  '-Wno-parentheses',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags

silt_solv = static_library(
  'silt-solv',
  libsolv_sources,
  include_directories: libsolv_includes,
  c_args: libsolv_c_args,
  install: false,
)

silt_solv_so = custom_target(
  'silt-solv-so',
  output: 'libsolv.so.1',
  command: [
    cross_cc,
  ] + silt_dyn_so_link_args + [
    '-Wl,-soname,libsolv.so.1',
    '-Wl,--no-undefined',
    '-Wl,--gc-sections',
    '-Wl,--exclude-libs,libgcc.a',
    '-Wl,--whole-archive',
    silt_solv,
    '-Wl,--no-whole-archive',
    silt_musl_so,
    ld_silt_so,
    libgcc_path,
    '-o', '@OUTPUT@',
  ],
  depends: [silt_solv, silt_musl_so, ld_silt_so],
  build_by_default: true,
)

silt_lib_targets += {'libsolv.so.1': silt_solv_so}
silt_lib_names += ['libsolv.so.1']

libsolv_include_dirs = [
  source_root / 'ports/libsolv/include',
  libsolv_root / 'src',
]
