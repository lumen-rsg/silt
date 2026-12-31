silt_libc_core_sources = files(
  'auth.c',
  'bsearch.c',
  'cleanup.c',
  'ctype.c',
  'fd/fd_table.c',
  'fd/fd_path.c',
  'fd/fd_io.c',
  'fd/fd_meta.c',
  'fd/fd_fsops.c',
  'fd/fd_dir.c',
  'fd/fd_stream.c',
  'fd/fd_tty.c',
  'fd/fd_poll.c',
  'fd/fd_uio.c',
  'fnmatch.c',
  'format.c',
  'stdio/stdio_stream.c',
  'stdio/stdio_io.c',
  'stdio/stdio_scanf.c',
  'exit.c',
  'memory.c',
  'mman.c',
  'shm.c',
  'integer.c',
  'netdb.c',
  'passwd.c',
  'poll.c',
  'event/eventfd.c',
  'event/timerfd.c',
  'event/epoll.c',
  'process/fork_exec.c',
  'process/wait_jobs.c',
  'process/groups_popen.c',
  'random.c',
  'resource.c',
  'runtime.c',
  'arch/' + silt_arch + '/setjmp.S',
  'socket/socket_core.c',
  'socket/socket_io.c',
  'socket/socket_opts.c',
  'socket/socket_unix.c',
  'syslog.c',
  'terminal/tty_io.c',
  'terminal/termios.c',
  'time.c',
)
silt_crt_sources = files(
  'startup.c',
  'arch/' + silt_arch + '/crt0.S',
)
silt_libc_sources = silt_libc_core_sources + silt_crt_sources
if silt_arch == 'arm64'
  silt_libc_core_sources += files('arch/arm64/clock.S')
  silt_libc_sources += files('arch/arm64/clock.S')
elif silt_arch == 'mips32'
  silt_libc_sources += files('arch/mips32/softfloat.c')
endif
silt_libc_c_args = silt_arch_c_args + [
  '-ffreestanding',
  '-nostdlib',
  '-fno-builtin',
  silt_headless ? '-Os' : '-O2',
  '-Wall',
  '-Wextra',
  '-Wpedantic',
  '-Werror',
  '-std=c2x',
  '-ffile-prefix-map=' + source_root + '=.',
  '-fdebug-prefix-map=' + source_root + '=.',
  '-I' + source_root / 'include/posix',
  '-I' + neva_source_root / 'apps',
  '-I' + neva_source_root / 'ports',
]
if silt_arch != 'mips32'
  silt_libc_c_args += ['-fstack-protector-strong']
endif
silt_libc = static_library(
  'silt-libc',
  silt_libc_sources,
  c_args: silt_libc_c_args,
  install: false,
)
if not silt_headless
  silt_libc_pic_core = static_library(
    'silt-libc-pic-core',
    silt_libc_core_sources,
    c_args: silt_libc_c_args + ['-fPIC'],
    install: false,
  )
  silt_crt_pic = static_library(
    'silt-crt-pic',
    silt_crt_sources,
    c_args: silt_libc_c_args + ['-fPIC'],
    install: false,
  )
  silt_libc_pic = static_library(
    'silt-libc-pic',
    silt_libc_sources,
    c_args: silt_libc_c_args + ['-fPIC'],
    install: false,
  )
  silt_libc_so = custom_target(
    'silt-libc-so',
    output: 'libc.so.1',
    command: [
      cross_cc,
    ] + silt_dyn_so_link_args + [
      '-Wl,-soname,libc.so.1',
      '-Wl,--no-undefined',
      '-Wl,--exclude-libs,libgcc.a',
      '-Wl,--whole-archive',
      silt_libc_pic_core,
      neva_libneva_pic,
      '-Wl,--no-whole-archive',
      libgcc_path,
      '-o', '@OUTPUT@',
    ],
    depends: [silt_libc_pic_core],
    build_by_default: true,
  )
endif
