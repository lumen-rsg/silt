coreutils_root = source_root / 'vendor/coreutils-9.11'
if not fs.is_file(coreutils_root / '.silt-prepared')
  error('run python3 tools/prepare_coreutils.py before configuring')
endif
coreutils_includes = include_directories('.', '../../include/posix', '../../vendor/coreutils-9.11/lib')
coreutils_args = silt_libc_c_args + ['-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-type-limits', '-Wno-unused-variable', '-Wno-maybe-uninitialized']
coreutils_commands = []
foreach name : ['echo', 'basename', 'dirname', 'cat', 'head', 'tail', 'wc', 'pwd', 'printenv', 'yes', 'sleep', 'tr', 'uniq', 'tee', 'mktemp', 'comm', 'paste', 'fold', 'expand', 'unexpand', 'join', 'printf', 'seq', 'sort', 'mkdir', 'rmdir', 'touch', 'sync']
  coreutils_commands += static_library(
    'gnu-' + name,
    coreutils_root / 'src' / (name + '.c'),
    include_directories: coreutils_includes,
    c_args: coreutils_args + ['-Dmain=silt_' + name + '_main', '-Dusage=silt_' + name + '_usage'],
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
coreutils_commands += static_library(
  'gnu-cut',
  [coreutils_root / 'src/cut.c', coreutils_root / 'src/set-fields.c'],
  include_directories: coreutils_includes,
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
  [coreutils_root / 'src/rm.c', coreutils_root / 'src/remove.c'],
  include_directories: coreutils_includes,
  c_args: coreutils_args + ['-Dmain=silt_rm_main', '-Dusage=silt_rm_usage'],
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
  coreutils_root / 'lib/c-ctype.c',

  include_directories: coreutils_includes,
  c_args: coreutils_args,
  install: false,
)
# Keep output at the build root, like all manifest application inputs.
