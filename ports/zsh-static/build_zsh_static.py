#!/usr/bin/env python3
"""Build static MIPS32 libncursesw.a and zsh 5.9.2 against libsilt_musl."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tarfile
import tempfile


STATIC_MODULES = {
    "zsh/main",
    "zsh/rlimits",
    "zsh/sched",
    "zsh/parameter",
    "zsh/termcap",
    "zsh/terminfo",
    "zsh/zutil",
    "zsh/compctl",
    "zsh/complete",
    "zsh/complist",
    "zsh/computil",
    "zsh/zle",
    "zsh/zleparameter",
    "zsh/stat",
    "zsh/datetime",
    "zsh/files",
    "zsh/system",
    "zsh/deltochar",
    "zsh/regex",
}


def write_wrapper(
    wrapper_path: Path,
    *,
    clang: str,
    lld: str,
    linker_script: str,
    crt0: str,
    crt_start: str,
    musl_libs: list[str],
    inc_dirs: list[str],
    builtin_inc: str,
) -> None:
    wrapper_path.parent.mkdir(parents=True, exist_ok=True)
    # Generate a self-contained Python compiler/linker wrapper for autotools.
    script = f"""#!{os.sys.executable}
from __future__ import annotations
import os
import subprocess
import sys
import tempfile

CLANG = {clang!r}
LLD = {lld!r}
LINKER_SCRIPT = {linker_script!r}
CRT0 = {crt0!r}
CRT_START = {crt_start!r}
MUSL_LIBS = {musl_libs!r}
INC_DIRS = {inc_dirs!r}
BUILTIN_INC = {builtin_inc!r}

COMPILE_CFLAGS = [
    "--target=mipsel-none-elf",
    "-march=mips32",
    "-mabi=32",
    "-msoft-float",
    "-mno-abicalls",
    "-G", "0",
    "-fno-pic",
    "-fno-pie",
    "-fno-stack-protector",
    "-ffunction-sections",
    "-fdata-sections",
    "-ffreestanding",
    "-nostdinc",
    "-D__linux__",
]
for d in INC_DIRS:
    COMPILE_CFLAGS.extend(["-isystem", d])
COMPILE_CFLAGS.extend(["-idirafter", BUILTIN_INC])

args = sys.argv[1:]
if not args or any(a in ("-v", "--version", "-V", "-print-search-dirs") for a in args):
    if not any(a.endswith((".c", ".S", ".s", ".o", ".a")) for a in args):
        raise SystemExit(subprocess.run([CLANG, "--target=mipsel-none-elf"] + args).returncode)

if any(a in ("-c", "-E", "-S", "-M", "-MM") for a in args):
    filtered = [a for a in args if not a.startswith("-Wl,")]
    raise SystemExit(subprocess.run([CLANG] + COMPILE_CFLAGS + filtered).returncode)

# Link step (possibly with inline .c files from configure checks).
c_files = []
link_objs = []
compile_opts = []
out_file = "a.out"
i = 0
while i < len(args):
    a = args[i]
    if a == "-o" and i + 1 < len(args):
        out_file = args[i + 1]
        i += 2
        continue
    if a.startswith("-o") and len(a) > 2:
        out_file = a[2:]
        i += 1
        continue
    if a in ("-I", "-isystem", "-idirafter", "-include", "-D", "-U", "-L", "-l"):
        if i + 1 < len(args):
            if a in ("-L", "-l"):
                link_objs.append(a + args[i + 1])
            else:
                compile_opts.extend([a, args[i + 1]])
            i += 2
            continue
    if a.startswith(("-I", "-D", "-U")):
        compile_opts.append(a)
    elif a.startswith(("-O", "-g", "-W", "-std=", "-f")):
        if not a.startswith("-Wl,"):
            compile_opts.append(a)
    elif a.startswith("-Wl,"):
        for part in a[4:].split(","):
            if part:
                link_objs.append(part)
    elif a.startswith(("-L", "-l")):
        link_objs.append(a)
    elif a in ("-static", "-s", "-pthread"):
        pass
    elif a.endswith((".c", ".S", ".s")):
        c_files.append(a)
    else:
        link_objs.append(a)
    i += 1

with tempfile.TemporaryDirectory(prefix="silt_mips_cc_") as tmp:
    tmp_objs = []
    for idx, cf in enumerate(c_files):
        obj = os.path.join(tmp, f"src_{{idx}}.o")
        rc = subprocess.run([CLANG] + COMPILE_CFLAGS + compile_opts + ["-c", cf, "-o", obj]).returncode
        if rc != 0:
            raise SystemExit(rc)
        tmp_objs.append(obj)

    lld_cmd = [
        LLD,
        "-m", "elf32ltsmip",
        "--hash-style=sysv",
        "-z", "max-page-size=4096",
        "-z", "separate-code",
        "-e", "_start",
        "-T", LINKER_SCRIPT,
        "-nostdlib",
        "-static",
        "--gc-sections",
        CRT0,
        CRT_START,
    ] + tmp_objs + link_objs + ["--start-group"] + MUSL_LIBS + ["--end-group", "-o", out_file]
    raise SystemExit(subprocess.run(lld_cmd).returncode)
"""
    wrapper_path.write_text(script, encoding="utf-8")
    wrapper_path.chmod(wrapper_path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def extract_tarball(tarball: Path, dest_dir: Path) -> Path:
    if dest_dir.exists():
        shutil.rmtree(dest_dir)
    dest_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tarball, "r:*") as tf:
        tf.extractall(dest_dir, filter="tar")
    entries = [p for p in dest_dir.iterdir() if p.is_dir()]
    if len(entries) != 1:
        raise RuntimeError(f"unexpected extracted layout in {dest_dir}: {entries}")
    return entries[0]


def configure_modules(config_modules: Path) -> None:
    lines = config_modules.read_text(encoding="utf-8").splitlines()
    out_lines: list[str] = []
    for line in lines:
        if not line.startswith("name="):
            out_lines.append(line)
            continue
        m = re.match(r"^name=(\S+)\s+", line)
        if not m:
            out_lines.append(line)
            continue
        mod_name = m.group(1)
        if mod_name in STATIC_MODULES:
            updated = re.sub(r"\blink=\S+", "link=static", line)
            updated = re.sub(r"\bauto=\S+", "auto=yes", updated)
            out_lines.append(updated)
        else:
            updated = re.sub(r"\blink=\S+", "link=no", line)
            updated = re.sub(r"\bauto=\S+", "auto=no", updated)
            out_lines.append(updated)
    config_modules.write_text("\n".join(out_lines) + "\n", encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ncurses-tarball", type=Path, required=True)
    parser.add_argument("--zsh-tarball", type=Path, required=True)
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--clang", required=True)
    parser.add_argument("--lld", required=True)
    parser.add_argument("--ar", required=True)
    parser.add_argument("--ranlib", required=True)
    parser.add_argument("--nm", required=True)
    parser.add_argument("--strip", required=True)
    parser.add_argument("--linker-script", required=True)
    parser.add_argument("--crt0", required=True)
    parser.add_argument("--crt-start", required=True)
    parser.add_argument("--musl-lib", action="append", required=True)
    parser.add_argument("--inc-dir", action="append", required=True)
    parser.add_argument("--builtin-inc", required=True)
    args = parser.parse_args()

    work_dir = args.work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    stg_dir = work_dir / "staging"
    stg_dir.mkdir(parents=True, exist_ok=True)
    wrapper = work_dir / "bin" / "silt-mips-cc"

    write_wrapper(
        wrapper,
        clang=args.clang,
        lld=args.lld,
        linker_script=args.linker_script,
        crt0=args.crt0,
        crt_start=args.crt_start,
        musl_libs=args.musl_lib,
        inc_dirs=args.inc_dir,
        builtin_inc=args.builtin_inc,
    )

    jobs = str(os.cpu_count() or 4)
    tic_path = shutil.which("tic") or "/home/cv2/miniconda3/bin/tic"
    infocmp_path = shutil.which("infocmp") or "/home/cv2/miniconda3/bin/infocmp"
    if not Path(tic_path).is_file():
        raise FileNotFoundError(f"host tic not found: {tic_path}")

    base_env = os.environ.copy()
    base_env["PATH"] = f"{Path(tic_path).parent}{os.pathsep}{base_env.get('PATH', '')}"
    base_env["CC"] = str(wrapper)
    base_env["BUILD_CC"] = "/usr/bin/gcc"
    base_env["CC_FOR_BUILD"] = "/usr/bin/gcc"
    base_env["AR"] = args.ar
    base_env["RANLIB"] = args.ranlib
    base_env["NM"] = args.nm
    base_env["STRIP"] = args.strip
    base_env["TIC_PATH"] = tic_path
    base_env["INFOCMP_PATH"] = infocmp_path

    # 1. Build static libncursesw.a
    nc_src = extract_tarball(args.ncurses_tarball.resolve(), work_dir / "src-ncurses")
    nc_bld = work_dir / "bld-ncurses"
    if nc_bld.exists():
        shutil.rmtree(nc_bld)
    nc_bld.mkdir(parents=True, exist_ok=True)

    nc_env = base_env.copy()
    nc_env["CFLAGS"] = "-Os -std=gnu17"
    subprocess.run(
        [
            str(nc_src / "configure"),
            "--host=mipsel-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--libdir=/usr/lib",
            "--without-shared",
            "--with-normal",
            "--without-debug",
            "--without-profile",
            "--without-ada",
            "--without-cxx",
            "--without-cxx-binding",
            "--without-progs",
            "--without-tests",
            "--without-manpages",
            "--enable-widec",
            "--enable-overwrite",
            "--disable-stripping",
            "--with-build-cc=/usr/bin/gcc",
            "--with-default-terminfo-dir=/usr/share/terminfo",
            "--with-fallbacks=xterm,xterm-256color,vt100,vt220,linux,dumb",
        ],
        cwd=nc_bld,
        env=nc_env,
        check=True,
    )
    subprocess.run(["make", f"-j{jobs}", "libs"], cwd=nc_bld, env=nc_env, check=True)
    subprocess.run(
        ["make", "install.libs", "install.includes", f"DESTDIR={stg_dir}"],
        cwd=nc_bld,
        env=nc_env,
        check=True,
    )

    nc_lib = stg_dir / "usr" / "lib" / "libncursesw.a"
    if not nc_lib.is_file():
        raise RuntimeError(f"missing {nc_lib}")

    # 2. Build static zsh 5.9.2
    zsh_src = extract_tarball(args.zsh_tarball.resolve(), work_dir / "src-zsh")
    exec_c = zsh_src / "Src" / "exec.c"
    exec_text = exec_c.read_text()
    old_maxcmd = "#define MAXCMDLEN (PATH_MAX*4)"
    new_maxcmd = "#define MAXCMDLEN 2048"
    if old_maxcmd in exec_text:
        exec_c.write_text(exec_text.replace(old_maxcmd, new_maxcmd, 1))
    elif new_maxcmd not in exec_text:
        raise RuntimeError(f"MAXCMDLEN definition not found in {exec_c}")
    zsh_bld = work_dir / "bld-zsh"
    if zsh_bld.exists():
        shutil.rmtree(zsh_bld)
    zsh_bld.mkdir(parents=True, exist_ok=True)

    zsh_env = base_env.copy()
    zsh_env["CFLAGS"] = "-Os -std=gnu17 -Wno-implicit-function-declaration"
    zsh_env["CPPFLAGS"] = f"-I{stg_dir / 'usr' / 'include'} -I{stg_dir / 'usr' / 'include' / 'ncursesw'}"
    zsh_env["LDFLAGS"] = f"-L{stg_dir / 'usr' / 'lib'}"
    zsh_env["LIBS"] = "-lncursesw"

    subprocess.run(
        [
            str(zsh_src / "configure"),
            "--host=mipsel-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--bindir=/bin",
            "--enable-etcdir=/etc/conf.d/zsh",
            "--enable-fndir=/usr/share/zsh/functions",
            "--enable-multibyte",
            "--disable-pcre",
            "--disable-dynamic",
            "--disable-gdbm",
            "--with-tcsetpgrp",
            "--with-term-lib=ncursesw",
            "zsh_cv_sys_elf=yes",
            "zsh_cv_shared_environ=yes",
            "zsh_cv_func_dlsym_needs_underscore=no",
            "ac_cv_func_getpgrp_void=yes",
            "ac_cv_func_setpgrp_void=yes",
            "ac_cv_func_symlink=no",
            "ac_cv_func_clock_gettime=yes",
            "ac_cv_func_difftime=yes",
            "ac_cv_func_fstat=yes",
            "ac_cv_func_gettimeofday=yes",
            "ac_cv_func_lstat=yes",
            "ac_cv_func_mktime=yes",
            "ac_cv_func_nanosleep=yes",
            "ac_cv_func_select=yes",
            "ac_cv_func_timelocal=yes",
            "zsh_cv_path_utmpx=no",
            "zsh_cv_path_wutmpx=no",
            "zsh_cv_sys_killesrch=yes",
            "zsh_cv_sys_posix_termios=yes",
            "zsh_cv_sys_tiocgwinsz_in_termios_h=no",
        ],
        cwd=zsh_bld,
        env=zsh_env,
        check=True,
    )

    config_modules = zsh_bld / "config.modules"
    if not config_modules.is_file():
        raise FileNotFoundError(f"missing {config_modules}")
    configure_modules(config_modules)

    subprocess.run(["make", "prep"], cwd=zsh_bld, env=zsh_env, check=True)
    subprocess.run(["make", f"-j{jobs}"], cwd=zsh_bld, env=zsh_env, check=True)

    zsh_bin = zsh_bld / "Src" / "zsh"
    if not zsh_bin.is_file():
        raise FileNotFoundError(f"missing built zsh binary: {zsh_bin}")
    unstripped_bin = work_dir / "zsh.unstripped.elf"
    shutil.copy2(zsh_bin, unstripped_bin)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([args.strip, "-o", str(args.output), str(unstripped_bin)], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
