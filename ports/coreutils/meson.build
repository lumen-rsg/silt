coreutils_root = source_root / 'vendor/coreutils-9.11'
if not fs.is_file(coreutils_root / '.silt-prepared')
  error('run python3 tools/prepare_coreutils.py before configuring')
endif
coreutils_includes = include_directories('.', '../../vendor/coreutils-9.11/lib')
coreutils_dedup_includes = include_directories('.', '../../vendor/coreutils-9.11/lib', '../../vendor/coreutils-9.11/src')
coreutils_args = [
  '-march=armv8-a',
  '-mtune=cortex-a72',
  '-ffunction-sections',
  '-fdata-sections',
  '-ffreestanding',
  '-nostdlib',
  '-O2',
  '-Wall',
  '-Wextra',
  '-Werror',
  '-std=c2x',
  '-D_GNU_SOURCE',
  '-fstack-protector-strong',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
] + musl_gcc_inc_flags + [
  '-fPIE',
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-type-limits',
  '-Wno-unused-variable',
  '-Wno-maybe-uninitialized',
]
coreutils_musl_dep = declare_dependency(sources: [musl_gen_headers])
coreutils_commands = []
foreach name : ['echo', 'basename', 'dirname', 'cat', 'head', 'tail', 'wc', 'pwd', 'printenv', 'yes', 'sleep', 'tr', 'uniq', 'tee', 'mktemp', 'comm', 'paste', 'join', 'printf', 'seq', 'sort', 'mkdir', 'rmdir', 'touch', 'sync']
  coreutils_commands += static_library(
    'gnu-' + name,
    coreutils_root / 'src' / (name + '.c'),
    include_directories: coreutils_includes,
    c_args: coreutils_args + ['-Dmain=silt_' + name + '_main', '-Dusage=silt_' + name + '_usage'],
    install: false,
  )
endforeach
coreutils_dedup_script = files('dedup_iobuf.py')
foreach item : [['fold', 'fold'], ['expand', 'expand'], ['unexpand', 'expand']]
  cu_name = item[0]
  cu_mode = item[1]
  cu_src = custom_target(
    'gnu-' + cu_name + '-dedup-c',
    input: coreutils_root / 'src' / (cu_name + '.c'),
    output: cu_name + '_dedup.c',
    command: [python, coreutils_dedup_script, '--mode', cu_mode, '--input', '@INPUT@', '--output', '@OUTPUT@'],
  )
  coreutils_commands += static_library(
    'gnu-' + cu_name,
    cu_src,
    include_directories: coreutils_dedup_includes,
    c_args: coreutils_args + ['-Dmain=silt_' + cu_name + '_main', '-Dusage=silt_' + cu_name + '_usage'],
    install: false,
  )
endforeach
coreutils_commands += static_library(
  'gnu-env',
  [coreutils_root / 'src/env.c', coreutils_root / 'src/operand2sig.c'],
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_env_main', '-Dusage=silt_env_usage'],
  install: false,
)
coreutils_cut_dedup_c = custom_target(
  'gnu-cut-dedup-c',
  input: coreutils_root / 'src/cut.c',
  output: 'cut_dedup.c',
  command: [python, coreutils_dedup_script, '--mode', 'cut', '--input', '@INPUT@', '--output', '@OUTPUT@'],
)
coreutils_commands += static_library(
  'gnu-cut',
  [coreutils_cut_dedup_c, coreutils_root / 'src/set-fields.c'],
  include_directories: coreutils_dedup_includes,
  c_args: coreutils_args + ['-Dmain=silt_cut_main', '-Dusage=silt_cut_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-base64',
  coreutils_root / 'src/basenc.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-DBASE_TYPE=64', '-Dmain=silt_base64_main', '-Dusage=silt_base64_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-sha256sum',
  coreutils_root / 'src/cksum.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-DHASH_ALGO_SHA256=1', '-Dmain=silt_sha256sum_main', '-Dusage=silt_sha256sum_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-sha512sum',
  coreutils_root / 'src/cksum.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-DHASH_ALGO_SHA512=1', '-Dmain=silt_sha512sum_main', '-Dusage=silt_sha512sum_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-date',
  [coreutils_root / 'src/date.c', coreutils_root / 'src/show-date.c'],
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_date_main', '-Dusage=silt_date_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-rm',
  coreutils_root / 'src/rm.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_rm_main', '-Dusage=silt_rm_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-ls',
  [coreutils_root / 'src/ls.c', coreutils_root / 'src/ls-ls.c'],
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_ls_main', '-Dusage=silt_ls_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-cp',
  coreutils_root / 'src/cp.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_cp_main', '-Dusage=silt_cp_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-mv',
  coreutils_root / 'src/mv.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_mv_main', '-Dusage=silt_mv_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-chmod',
  coreutils_root / 'src/chmod.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_chmod_main', '-Dusage=silt_chmod_usage'],
  install: false,
)
coreutils_commands += static_library(
  'gnu-stat',
  coreutils_root / 'src/stat.c',
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_stat_main', '-Dusage=silt_stat_usage'],
  install: false,
)
coreutils_support = static_library(
  'silt-coreutils-support',
  'support.c', 'dispatch.c', 'streams.c', 'read.c', 'text_support.c', 'silt-iopoll.c', 'silt-mkdir-p.c',
  coreutils_root / 'lib/basename.c',
  coreutils_root / 'lib/basename-lgpl.c',
  coreutils_root / 'lib/dirname-lgpl.c',
  coreutils_root / 'lib/stripslash.c',
  coreutils_root / 'lib/getopt.c',
  coreutils_root / 'lib/getopt1.c',
  coreutils_root / 'lib/xstrtoumax.c',
  coreutils_root / 'lib/xstrtoimax.c',
  coreutils_root / 'lib/xdectoumax.c',
  coreutils_root / 'lib/xdectoimax.c',
  coreutils_root / 'lib/full-read.c',
  coreutils_root / 'lib/full-write.c',
  coreutils_root / 'lib/safe-read.c',
  coreutils_root / 'lib/safe-write.c',
  coreutils_root / 'lib/exitfail.c',
  coreutils_root / 'lib/long-options.c',
  coreutils_root / 'lib/xgetcwd.c',
  coreutils_root / 'lib/root-dev-ino.c',
  coreutils_root / 'lib/sig2str.c',
  coreutils_root / 'lib/cl-strtod.c',
  coreutils_root / 'lib/dtotimespec.c',
  coreutils_root / 'lib/xnanosleep.c',
  coreutils_root / 'lib/memchr2.c',
  coreutils_root / 'lib/linebuffer.c',
  coreutils_root / 'lib/memcasecmp.c',
  coreutils_root / 'lib/skipchars.c',
  coreutils_root / 'lib/base64.c',
  coreutils_root / 'lib/sha256.c',
  coreutils_root / 'lib/sha256-stream.c',
  coreutils_root / 'lib/sha512.c',
  coreutils_root / 'lib/sha512-stream.c',
  coreutils_root / 'lib/tempname.c',
  coreutils_root / 'lib/filenamecat.c',
  coreutils_root / 'lib/filenamecat-lgpl.c',
  coreutils_root / 'lib/memcmp2.c',
  coreutils_root / 'lib/xstrtol.c',
  coreutils_root / 'lib/xstrtol-error.c',
  coreutils_root / 'lib/xprintf.c',
  coreutils_root / 'lib/xvasprintf.c',
  coreutils_root / 'lib/xasprintf.c',
  coreutils_root / 'lib/parse-datetime.c',
  coreutils_root / 'lib/posixtm.c',
  coreutils_root / 'lib/fprintftime.c',
  coreutils_root / 'lib/time_rz.c',
  coreutils_root / 'lib/gettime.c',
  coreutils_root / 'lib/gettime-res.c',
  coreutils_root / 'lib/xsetenv.c',
  coreutils_root / 'lib/filevercmp.c',
  coreutils_root / 'lib/strnumcmp.c',
  coreutils_root / 'lib/hash.c',
  coreutils_root / 'lib/next-prime.c',
  coreutils_root / 'lib/heap.c',
  coreutils_root / 'lib/md5.c',
  coreutils_root / 'lib/readtokens0.c',
  coreutils_root / 'lib/obstack.c',
  coreutils_root / 'lib/modechange.c',
  coreutils_root / 'lib/issymlink.c',
  coreutils_root / 'lib/fd-reopen.c',
  coreutils_root / 'lib/fts.c',
  coreutils_root / 'lib/xfts.c',
  coreutils_root / 'lib/i-ring.c',
  coreutils_root / 'lib/cycle-check.c',
  coreutils_root / 'lib/file-type.c',
  coreutils_root / 'lib/yesno.c',
  coreutils_root / 'lib/openat-safer.c',
  coreutils_root / 'lib/dup-safer.c',
  coreutils_root / 'lib/fd-safer.c',
  coreutils_root / 'src/expand-common.c',
  coreutils_root / 'src/remove.c',
  coreutils_root / 'src/copy.c',
  coreutils_root / 'src/copy-file-data.c',
  coreutils_root / 'src/cp-hash.c',
  coreutils_root / 'src/force-link.c',
  coreutils_root / 'lib/c-ctype.c',
  coreutils_root / 'lib/filemode.c',
  coreutils_root / 'lib/human.c',
  coreutils_root / 'lib/idcache.c',
  coreutils_root / 'lib/mpsort.c',
  coreutils_root / 'lib/backupfile.c',
  coreutils_root / 'lib/targetdir.c',
  coreutils_root / 'lib/savedir.c',
  coreutils_root / 'lib/same.c',
  coreutils_root / 'lib/same-inode.c',
  coreutils_root / 'lib/renameatu.c',
  coreutils_root / 'lib/utimecmp.c',
  coreutils_root / 'lib/file-set.c',
  coreutils_root / 'lib/hashcode-file-inode.c',
  coreutils_root / 'lib/issymlinkat.c',
  coreutils_root / 'lib/areadlink.c',
  coreutils_root / 'lib/areadlinkat.c',
  coreutils_root / 'lib/areadlink-with-size.c',
  coreutils_root / 'lib/areadlinkat-with-size.c',
  coreutils_root / 'lib/canonicalize.c',
  coreutils_root / 'lib/buffer-lcm.c',
  coreutils_root / 'lib/alignalloc.c',
  coreutils_root / 'lib/fadvise.c',
  coreutils_root / 'lib/xmemdup0.c',
  coreutils_root / 'lib/xgethostname.c',
  coreutils_root / 'lib/quotearg.c',
  coreutils_root / 'lib/malloc/scratch_buffer_grow.c',
  coreutils_root / 'lib/malloc/scratch_buffer_grow_preserve.c',
  coreutils_root / 'lib/malloc/scratch_buffer_set_array_size.c',
  coreutils_root / 'lib/c-strncasecmp.c',
  coreutils_root / 'lib/nstrftime.c',
  coreutils_root / 'lib/argmatch.c',
  coreutils_root / 'lib/backup-find.c',
  coreutils_root / 'lib/backup-rename.c',
  coreutils_root / 'lib/hashcode-named-file.c',
  coreutils_root / 'lib/dirname.c',

  include_directories: coreutils_includes,
  c_args: coreutils_args,
  install: false,
)
# Keep output at the build root, like all manifest application inputs.
coreutils_app = custom_target(
  'silt-coreutils-app',
  output: 'coreutils.elf',
  command: [cross_cc] + silt_dyn_pie_link_args + [
    '-Wl,--start-group', silt_musl_crt_objs, coreutils_commands, coreutils_support, '-Wl,--end-group',
    silt_musl_so, ld_silt_so, libgcc_path, '-o', '@OUTPUT@',
  ],
  depends: coreutils_commands + [silt_musl_crt_objs, coreutils_support, silt_musl_so, ld_silt_so],
)
test('coreutils-linked-symbol-closure', python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    coreutils_app,
  ])
silt_app_targets += {'coreutils': coreutils_app}
silt_app_names += ['coreutils']
