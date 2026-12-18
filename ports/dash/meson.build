dash_sources = files(
  '../../vendor/dash-0.5.13.5/src/alias.c',
  '../../vendor/dash-0.5.13.5/src/arith_yacc.c',
  '../../vendor/dash-0.5.13.5/src/arith_yylex.c',
  '../../vendor/dash-0.5.13.5/src/cd.c',
  '../../vendor/dash-0.5.13.5/src/error.c',
  '../../vendor/dash-0.5.13.5/src/eval.c',
  '../../vendor/dash-0.5.13.5/src/exec.c',
  '../../vendor/dash-0.5.13.5/src/expand.c',
  '../../vendor/dash-0.5.13.5/src/histedit.c',
  '../../vendor/dash-0.5.13.5/src/input.c',
  '../../vendor/dash-0.5.13.5/src/jobs.c',
  '../../vendor/dash-0.5.13.5/src/mail.c',
  '../../vendor/dash-0.5.13.5/src/main.c',
  '../../vendor/dash-0.5.13.5/src/memalloc.c',
  '../../vendor/dash-0.5.13.5/src/miscbltin.c',
  '../../vendor/dash-0.5.13.5/src/mystring.c',
  '../../vendor/dash-0.5.13.5/src/options.c',
  '../../vendor/dash-0.5.13.5/src/output.c',
  '../../vendor/dash-0.5.13.5/src/parser.c',
  '../../vendor/dash-0.5.13.5/src/redir.c',
  '../../vendor/dash-0.5.13.5/src/show.c',
  '../../vendor/dash-0.5.13.5/src/system.c',
  '../../vendor/dash-0.5.13.5/src/trap.c',
  '../../vendor/dash-0.5.13.5/src/var.c',
  '../../vendor/dash-0.5.13.5/src/bltin/printf.c',
  '../../vendor/dash-0.5.13.5/src/bltin/test.c',
  '../../vendor/dash-0.5.13.5/src/bltin/times.c',
  '../../vendor/dash-0.5.13.5/src/builtins.c',
  '../../vendor/dash-0.5.13.5/src/init.c',
  '../../vendor/dash-0.5.13.5/src/nodes.c',
  'signames.silt.c',
  '../../vendor/dash-0.5.13.5/src/syntax.c',
)

dash_includes = include_directories(
  '../../include/silt',
  '.',
  '../../vendor/dash-0.5.13.5/src',
  '../../vendor/dash-0.5.13.5/src/bltin',
)

if silt_headless
  dash_c_args = silt_arch_c_args + [
    '-ffreestanding',
    '-nostdlib',
    '-fno-builtin',
    '-Os',
    '-DBSD=1',
    '-DSHELL=1',
    '-include', 'stdbool.h',
    '-include', source_root / 'ports/dash/config.silt.h',
    '-I' + source_root / 'include/posix',
    '-I' + neva_source_root / 'apps',
    '-I' + neva_source_root / 'ports',
    '-Wno-unused-parameter',
    '-Wno-sign-compare',
    '-Wno-ignored-qualifiers',
    '-Wno-implicit-function-declaration',
    '-Wno-error',
  ]

  dash_port_archive = static_library(
    'silt-dash-port',
    dash_sources,
    include_directories: dash_includes,
    c_args: dash_c_args,
    install: false,
  )

  dash_app = custom_target(
    'silt-dash-app',
    output: 'dash.elf',
    command: [cross_ld] + silt_app_link_args + [
      '--start-group',
      dash_port_archive, silt_libc, neva_libneva,
      '--end-group',
      '-o', '@OUTPUT@',
    ],
    depends: [dash_port_archive, silt_libc],
  )
else
  dash_c_args = [
    '-march=armv8-a',
    '-ffreestanding',
    '-nostdlib',
    '-O2',
    '-fPIE',
    '-DBSD=1',
    '-DSHELL=1',
    '-include', 'stdbool.h',
    '-include', source_root / 'ports/dash/config.silt.h',
    '-Wno-unused-parameter',
    '-Wno-sign-compare',
    '-Wno-ignored-qualifiers',
  ] + musl_gcc_inc_flags

  dash_port_archive = static_library(
    'silt-dash-port',
    dash_sources,
    include_directories: dash_includes,
    c_args: dash_c_args,
    dependencies: [musl_headers_dep],
    install: false,
  )

  dash_app = custom_target(
    'silt-dash-app',
    output: 'dash.elf',
    command: [cross_cc] + silt_dyn_pie_link_args + [
      silt_musl_crt_objs, dash_port_archive,
      silt_musl_so, ld_silt_so, libgcc_path, '-o', '@OUTPUT@',
    ],
    depends: [silt_musl_crt_objs, dash_port_archive, silt_musl_so, ld_silt_so],
  )
endif

if not silt_headless
test(
  'dash-required-symbol-contract',
  find_program('../../tools/audit_dash_symbols.sh'),
  args: [
    dash_port_archive,
    files('required-symbols.txt'),
  ],
)

test(
  'dash-linked-symbol-closure',
  python,
  args: [
    files('../../tools/audit_dash_link.py'),
    '--nm', cross_nm.full_path(),
    '--lib', silt_musl_so,
    '--lib', ld_silt_so,
    dash_app,
  ],
)

test(
  'dash-linux-interrupt-reference',
  find_program('python3'),
  args: [files('../../tools/test_dash_interrupt.py'), dash_src / 'dash'],
)

test(
  'dash-linux-job-trap-reference',
  python,
  args: [files('../../tools/test_dash_jobs.py'), dash_src / 'dash'],
)

test(
  'dash-linux-resource-reference',
  python,
  args: [files('../../tools/test_dash_resources.py'), dash_src / 'dash'],
  timeout: 120,
)

test(
  'dash-linux-descriptor-reference',
  python,
  args: [files('../../tools/test_dash_descriptors.py'), dash_src / 'dash'],
  timeout: 120,
)

test(
  'dash-linux-read-signal-reference',
  python,
  args: [files('../../tools/test_dash_read_signal.py'), dash_src / 'dash'],
)
endif
