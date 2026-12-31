#!/usr/bin/env python3
"""Compile upstream musl 1.2.5 core into libmusl_core.a without Linux svc instructions."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess


SVC_RE = re.compile(r'\bsvc\b')
SYSCALL_RE = re.compile(r'\bsyscall\b')

EXCLUDED_REL_BY_ARCH = {
    'aarch64': {
        'src/misc/pty.c',
        'src/misc/syslog.c',
        'src/process/aarch64/vfork.s',
        'src/setjmp/aarch64/longjmp.s',
        'src/setjmp/aarch64/setjmp.s',
        'src/signal/aarch64/restore.s',
        'src/thread/aarch64/clone.s',
        'src/thread/aarch64/syscall_cp.s',
        'src/thread/aarch64/__unmapself.s',
        'src/thread/clone.c',
        'src/thread/__unmapself.c',
        'src/signal/restore.c',
        'src/passwd/getpwent_a.c',
        'src/thread/lock_ptc.c',
    },
    'mips': {
        'src/misc/pty.c',
        'src/misc/syslog.c',
        'src/setjmp/mips/longjmp.S',
        'src/setjmp/mips/setjmp.S',
        'src/signal/mips/sigsetjmp.s',
        'src/thread/mips/clone.s',
        'src/thread/mips/syscall_cp.s',
        'src/thread/mips/__unmapself.s',
        'src/unistd/mips/pipe.s',
        'src/fenv/mips/fenv.S',
        'src/math/mips/fabs.c',
        'src/math/mips/fabsf.c',
        'src/math/mips/sqrt.c',
        'src/math/mips/sqrtf.c',
        'src/thread/clone.c',
        'src/thread/__unmapself.c',
        'src/signal/restore.c',
        'src/passwd/getpwent_a.c',
        'src/thread/lock_ptc.c',
    },
}


def strip_asm_comments(text: str) -> str:
    out: list[str] = []
    for line in text.splitlines():
        line = line.split('//', 1)[0]
        out.append(line)
    return '\n'.join(out)


def collect_sources(musl: Path, arch: str) -> list[Path]:
    src_root = musl / 'src'
    generic_map: dict[tuple[str, str], Path] = {}
    arch_overrides: dict[tuple[str, str], Path] = {}
    excluded = EXCLUDED_REL_BY_ARCH[arch]

    for path in sorted(src_root.rglob('*')):
        if not path.is_file():
            continue
        rel = path.relative_to(musl).as_posix()
        parts = rel.split('/')
        # parts: ['src', '<subsys>', ...]
        if len(parts) < 3:
            continue
        subsys = parts[1]
        if subsys == 'ldso':
            continue
        if len(parts) >= 4 and parts[2] == 'oldmalloc':
            continue
        if rel in excluded:
            continue

        if path.suffix not in ('.c', '.s', '.S'):
            continue

        if len(parts) == 4 and parts[2] == arch:
            parent_rel = '/'.join(parts[:-2])
            stem = path.stem
            arch_overrides[(parent_rel, stem)] = path
        elif path.suffix == '.c' and (len(parts) == 3 or (len(parts) == 4 and parts[2] == 'mallocng')):
            parent_rel = '/'.join(parts[:-1])
            stem = path.stem
            generic_map[(parent_rel, stem)] = path

    # Arch files replace matching generic .c files.
    selected: list[Path] = []
    for key, path in sorted(generic_map.items()):
        if key in arch_overrides:
            continue
        selected.append(path)
    for key, path in sorted(arch_overrides.items()):
        selected.append(path)

    # Hard safety gate: forbid raw kernel trap instructions in musl assembly.
    trap_re = SVC_RE if arch == 'aarch64' else SYSCALL_RE
    for path in selected:
        if path.suffix in ('.s', '.S'):
            cleaned = strip_asm_comments(path.read_text(encoding='utf-8'))
            if trap_re.search(cleaned):
                raise RuntimeError(f'Forbidden trap instruction found in {path}')

    return selected


def compile_one(task: tuple[list[str], Path, Path, float]) -> tuple[Path, bool]:
    cmd_base, src, obj, script_mtime = task
    obj.parent.mkdir(parents=True, exist_ok=True)
    if (obj.is_file()
            and obj.stat().st_mtime >= src.stat().st_mtime
            and obj.stat().st_mtime >= script_mtime):
        return obj, False
    cmd = cmd_base + ['-c', str(src), '-o', str(obj)]
    subprocess.run(cmd, check=True)
    return obj, True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--musl-dir', type=Path, required=True)
    parser.add_argument('--override-dir', type=Path, required=True)
    parser.add_argument('--gen-inc-dir', type=Path, required=True)
    parser.add_argument('--obj-dir', type=Path, required=True)
    parser.add_argument('--clang', required=True)
    parser.add_argument('--ar', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--arch', default='aarch64', choices=('aarch64', 'mips'))
    parser.add_argument('--target', default='aarch64-linux-musl')
    parser.add_argument('--extra-cflag', action='append', default=[])
    args = parser.parse_args()

    musl = args.musl_dir.resolve()
    override_dir = args.override_dir.resolve()
    gen_inc_dir = args.gen_inc_dir.resolve()
    obj_dir = args.obj_dir.resolve()
    output = args.output.resolve()

    sources = collect_sources(musl, args.arch)

    aarch64_defaults = ['-fPIC', '-ffunction-sections', '-fdata-sections']
    if not any(f.startswith('-mtune=') for f in args.extra_cflag):
        aarch64_defaults.append('-mtune=cortex-a72')

    common_flags = [
        args.clang,
        f'--target={args.target}',
        '-std=c99',
        '-D_XOPEN_SOURCE=700',
        '-ffreestanding',
        '-nostdinc',
        '-O2' if args.arch == 'aarch64' else '-Os',
        '-fno-stack-protector',
        '-fno-builtin',
        '-Wa,--noexecstack',
        '-Wno-unused-parameter',
        '-Wno-sign-compare',
        '-Wno-ignored-attributes',
        '-Wno-shift-op-parentheses',
        '-Wno-bitwise-op-parentheses',
        '-Wno-logical-op-parentheses',
        '-Wno-string-plus-int',
        '-Wno-dangling-else',
        '-Wno-unknown-pragmas',
        '-Wno-parentheses',
        '-Wno-pointer-sign',
        '-Wno-incompatible-pointer-types-discards-qualifiers',
        '-Wno-bitwise-instead-of-logical',
        '-Wno-visibility',
        '-Wno-deprecated-non-prototype',
        '-Qunused-arguments',
    ] + (aarch64_defaults if args.arch == 'aarch64' else []) + list(args.extra_cflag) + [
        '-I', str(override_dir),
        '-I', str(gen_inc_dir),
        '-I', str(musl / 'arch' / args.arch),
        '-I', str(musl / 'arch/generic'),
        '-I', str(musl / 'src/include'),
        '-I', str(musl / 'src/internal'),
        '-I', str(musl / 'include'),
    ]

    obj_dir.mkdir(parents=True, exist_ok=True)
    flags_stamp = obj_dir / '.cflags'
    flags_payload = '\n'.join(common_flags) + '\n'
    if not flags_stamp.is_file() or flags_stamp.read_text(encoding='utf-8') != flags_payload:
        flags_stamp.write_text(flags_payload, encoding='utf-8')
    script_mtime = max(Path(__file__).stat().st_mtime, flags_stamp.stat().st_mtime)
    tasks: list[tuple[list[str], Path, Path, float]] = []
    objs: list[Path] = []
    for src in sources:
        rel = src.relative_to(musl / 'src')
        obj = (obj_dir / rel).with_suffix('.o')
        tasks.append((common_flags, src, obj, script_mtime))
        objs.append(obj)

    workers = max(1, os.cpu_count() or 4)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        results = list(pool.map(compile_one, tasks))

    rebuilt = any(did_build for _, did_build in results)
    output.parent.mkdir(parents=True, exist_ok=True)
    if not rebuilt and output.is_file():
        out_mtime = output.stat().st_mtime
        if out_mtime >= script_mtime and all(o.stat().st_mtime <= out_mtime for o in objs):
            return 0
    if output.is_file():
        output.unlink()
    # Chunk ar calls if needed, though ~1800 paths easily fit in Linux argv limit.
    subprocess.run([args.ar, 'rcs', str(output)] + [str(o) for o in objs], check=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
