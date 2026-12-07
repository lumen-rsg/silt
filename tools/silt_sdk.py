#!/usr/bin/env python3
"""Stage a self-contained Silt OS AArch64 cross-compile SDK in build/sdk/."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys


XPACK_BIN = Path("/home/cv2/.local/share/toolchains/xpack-aarch64-none-elf-gcc-15.2.1-1.1/bin")


def _copy_tree_contents(src: Path, dst: Path) -> None:
    dst.mkdir(parents=True, exist_ok=True)
    for item in src.iterdir():
        target = dst / item.name
        if item.is_symlink():
            if target.exists() or target.is_symlink():
                target.unlink()
            os.symlink(os.readlink(item), target)
        elif item.is_dir():
            _copy_tree_contents(item, target)
        else:
            shutil.copy2(item, target)


def _symlink(target: str, link_path: Path) -> None:
    if link_path.exists() or link_path.is_symlink():
        link_path.unlink()
    os.symlink(target, link_path)


def _write_exec(path: Path, content: str) -> None:
    path.write_text(content, encoding="utf-8")
    path.chmod(0o755)


def stage_sdk(silt_source: Path, silt_build: Path) -> Path:
    sdk = silt_build / "sdk"
    usr_inc = sdk / "usr" / "include"
    lib_dir = sdk / "lib"
    pc_dir = lib_dir / "pkgconfig"
    bin_dir = sdk / "bin"

    for d in (usr_inc, lib_dir, pc_dir, bin_dir):
        d.mkdir(parents=True, exist_ok=True)

    # 1. musl headers
    musl_dir = silt_source / "vendor" / "musl-1.2.5"
    _copy_tree_contents(musl_dir / "include", usr_inc)
    _copy_tree_contents(musl_dir / "arch" / "generic" / "bits", usr_inc / "bits")
    _copy_tree_contents(musl_dir / "arch" / "aarch64" / "bits", usr_inc / "bits")
    _copy_tree_contents(silt_build / "ports" / "musl" / "gen_inc" / "bits", usr_inc / "bits")

    # 2. Base library headers
    # zlib
    shutil.copy2(silt_source / "vendor" / "zlib-1.3.1" / "zlib.h", usr_inc / "zlib.h")
    shutil.copy2(silt_source / "vendor" / "zlib-1.3.1" / "zconf.h", usr_inc / "zconf.h")

    # libffi
    shutil.copy2(silt_source / "ports" / "libffi" / "include" / "ffi.h", usr_inc / "ffi.h")
    shutil.copy2(silt_source / "vendor" / "libffi-3.4.6" / "src" / "aarch64" / "ffitarget.h", usr_inc / "ffitarget.h")

    # sqlite3
    shutil.copy2(silt_source / "vendor" / "sqlite-amalgamation-3540100" / "sqlite3.h", usr_inc / "sqlite3.h")
    shutil.copy2(silt_source / "vendor" / "sqlite-amalgamation-3540100" / "sqlite3ext.h", usr_inc / "sqlite3ext.h")

    # pixman
    pixman_inc = usr_inc / "pixman-1"
    pixman_inc.mkdir(parents=True, exist_ok=True)
    shutil.copy2(silt_source / "vendor" / "pixman-0.44.2" / "pixman" / "pixman.h", pixman_inc / "pixman.h")
    shutil.copy2(silt_source / "ports" / "pixman" / "include" / "pixman-version.h", pixman_inc / "pixman-version.h")

    # wayland
    for hdr in (silt_source / "vendor" / "wayland-1.23.1" / "src").glob("wayland-*.h"):
        shutil.copy2(hdr, usr_inc / hdr.name)
    shutil.copy2(silt_source / "ports" / "wayland" / "include" / "wayland-version.h", usr_inc / "wayland-version.h")
    for hdr in (silt_build / "ports" / "wayland").glob("wayland-*-protocol.h"):
        shutil.copy2(hdr, usr_inc / hdr.name)

    # libxkbcommon
    _copy_tree_contents(silt_source / "vendor" / "libxkbcommon-1.7.0" / "include" / "xkbcommon", usr_inc / "xkbcommon")

    # libressl (openssl/)
    _copy_tree_contents(silt_source / "vendor" / "libressl-4.4.1" / "include" / "openssl", usr_inc / "openssl")

    # Convenience symlinks
    _symlink("usr/include", sdk / "include")
    _symlink("../lib", sdk / "usr" / "lib")

    # 3. Runtime shared objects & CRT objects
    lib_copies = [
        ("ldso/ld-silt.so.1", "ld-silt.so.1"),
        ("ports/musl/libmusl_silt.so.1", "libmusl_silt.so.1"),
        ("ports/musl/musl_crt0.o", "musl_crt0.o"),
        ("ports/musl/silt_musl_start.o", "silt_musl_start.o"),
        ("ports/zlib/libz.so.1", "libz.so.1"),
        ("ports/libffi/libffi.so.8", "libffi.so.8"),
        ("ports/sqlite3/libsqlite3.so.0", "libsqlite3.so.0"),
        ("ports/pixman/libpixman-1.so.0", "libpixman-1.so.0"),
        ("ports/wayland/libwayland-client.so.0", "libwayland-client.so.0"),
        ("ports/wayland/libwayland-server.so.0", "libwayland-server.so.0"),
        ("ports/libxkbcommon/libxkbcommon.so.0", "libxkbcommon.so.0"),
        ("ports/libressl/libcrypto.so.1", "libcrypto.so.1"),
        ("ports/libressl/libssl.so.1", "libssl.so.1"),
    ]
    for rel_src, dst_name in lib_copies:
        src_file = silt_build / rel_src
        if not src_file.is_file():
            raise FileNotFoundError(f"missing build artifact: {src_file}")
        shutil.copy2(src_file, lib_dir / dst_name)

    dev_links = {
        "libz.so": "libz.so.1",
        "libffi.so": "libffi.so.8",
        "libsqlite3.so": "libsqlite3.so.0",
        "libpixman-1.so": "libpixman-1.so.0",
        "libwayland-client.so": "libwayland-client.so.0",
        "libwayland-server.so": "libwayland-server.so.0",
        "libxkbcommon.so": "libxkbcommon.so.0",
        "libcrypto.so": "libcrypto.so.1",
        "libssl.so": "libssl.so.1",
    }
    for link_name, target in dev_links.items():
        _symlink(target, lib_dir / link_name)

    (lib_dir / "libc.so").write_text("INPUT(libmusl_silt.so.1 ld-silt.so.1)\n", encoding="utf-8")

    # Empty archives for standard libs folded into libmusl_silt.so.1
    ar_bin = XPACK_BIN / "aarch64-none-elf-ar"
    for empty_lib in ("libm.a", "libpthread.a", "libdl.a", "librt.a", "libutil.a", "libresolv.a"):
        a_path = lib_dir / empty_lib
        if a_path.exists():
            a_path.unlink()
        subprocess.run([str(ar_bin), "rcs", str(a_path)], check=True)

    # libgcc.a
    gcc_bin = XPACK_BIN / "aarch64-none-elf-gcc"
    libgcc_src = Path(subprocess.check_output([str(gcc_bin), "-print-libgcc-file-name"], text=True).strip())
    shutil.copy2(libgcc_src, lib_dir / "libgcc.a")

    # 4. pkg-config files for base libraries
    pc_files = {
        "zlib.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: zlib\nDescription: zlib compression library\nVersion: 1.3.1\n"
            "Libs: -L${libdir} -lz\nCflags: -I${includedir}\n"
        ),
        "libffi.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: libffi\nDescription: Library supporting Foreign Function Interfaces\nVersion: 3.4.6\n"
            "Libs: -L${libdir} -lffi\nCflags: -I${includedir}\n"
        ),
        "sqlite3.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: SQLite\nDescription: SQL database engine\nVersion: 3.54.1\n"
            "Libs: -L${libdir} -lsqlite3\nCflags: -I${includedir}\n"
        ),
        "pixman-1.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: Pixman\nDescription: The pixman library\nVersion: 0.44.2\n"
            "Libs: -L${libdir} -lpixman-1\nCflags: -I${includedir}/pixman-1\n"
        ),
        "wayland-client.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: Wayland Client\nDescription: Wayland client side library\nVersion: 1.23.1\n"
            "Requires.private: libffi\nLibs: -L${libdir} -lwayland-client\nCflags: -I${includedir}\n"
        ),
        "wayland-server.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: Wayland Server\nDescription: Wayland server side library\nVersion: 1.23.1\n"
            "Requires.private: libffi\nLibs: -L${libdir} -lwayland-server\nCflags: -I${includedir}\n"
        ),
        "xkbcommon.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: xkbcommon\nDescription: XKB API common to servers and clients\nVersion: 1.7.0\n"
            "Libs: -L${libdir} -lxkbcommon\nCflags: -I${includedir}\n"
        ),
        "libcrypto.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: LibreSSL-libcrypto\nDescription: LibreSSL cryptography library\nVersion: 4.4.1\n"
            "Libs: -L${libdir} -lcrypto\nCflags: -I${includedir}\n"
        ),
        "libssl.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: LibreSSL-libssl\nDescription: Secure Sockets Layer and cryptography libraries\nVersion: 4.4.1\n"
            "Requires.private: libcrypto\nLibs: -L${libdir} -lssl\nCflags: -I${includedir}\n"
        ),
        "openssl.pc": (
            "prefix=/usr\nexec_prefix=${prefix}\nlibdir=/lib\nincludedir=/usr/include\n\n"
            "Name: LibreSSL\nDescription: Secure Sockets Layer and cryptography libraries and tools\nVersion: 4.4.1\n"
            "Requires: libssl libcrypto\n"
        ),
    }
    for name, body in pc_files.items():
        (pc_dir / name).write_text(body, encoding="utf-8")

    # 5. Bin wrappers
    clang_res = Path(subprocess.check_output(["/usr/bin/clang", "-print-resource-dir"], text=True).strip())
    clang_inc = clang_res / "include"

    silt_cc_script = f"""#!/usr/bin/env python3
import os
import sys

SDK = {str(sdk)!r}
CLANG_INC = {str(clang_inc)!r}
args = sys.argv[1:]

compile_only_flags = {{"-c", "-S", "-E", "-M", "-MM"}}
probe_flags = {{"--version", "-dumpmachine", "-dumpversion"}}

is_compile_only = any(a in compile_only_flags for a in args)
has_inputs = any(
    a.endswith((".c", ".cc", ".cpp", ".cxx", ".S", ".s", ".o", ".a", ".so"))
    for a in args
)
is_ld_probe = any(a in ("-Wl,--version", "-Wl,-v") for a in args) and not has_inputs
is_probe = any(a in probe_flags or a.startswith("-print-") for a in args)
if "-v" in args and not has_inputs and not any(a.startswith("-Wl,") for a in args):
    is_probe = True

base = [
    "/usr/bin/clang",
    "--target=aarch64-linux-musl",
    "-march=armv8-a",
    "-mno-outline-atomics",
    "-fPIC",
    "-nostdinc",
    "-isystem", f"{{SDK}}/usr/include",
    "-isystem", CLANG_INC,
]

if is_ld_probe:
    os.execv("/usr/bin/clang", ["/usr/bin/clang", "--target=aarch64-linux-musl", "-fuse-ld=lld"] + args)

if is_probe:
    os.execv("/usr/bin/clang", ["/usr/bin/clang", "--target=aarch64-linux-musl"] + args)

if is_compile_only:
    os.execv("/usr/bin/clang", base + args)

filtered = [a for a in args if a not in ("-no-pie", "-fno-pie")]
is_shared = "-shared" in filtered
is_reloc = ("-r" in filtered) or ("-Wl,-r" in filtered)

link_common = [
    "-nostdlib",
    "-fuse-ld=lld",
    f"-L{{SDK}}/lib",
    f"-Wl,-rpath-link,{{SDK}}/lib",
    "-Wl,-z,relro",
    "-Wl,-z,now",
    "-Wl,-z,max-page-size=4096",
    "-Wl,-z,separate-code",
    "-Wl,--hash-style=both",
]

runtime_libs = [
    f"{{SDK}}/lib/libmusl_silt.so.1",
    f"{{SDK}}/lib/ld-silt.so.1",
    f"{{SDK}}/lib/libgcc.a",
    "-Wl,--exclude-libs,libgcc.a",
]

if is_reloc:
    cmd = base + ["-nostdlib", "-fuse-ld=lld"] + filtered
elif is_shared:
    cmd = base + link_common + filtered + runtime_libs
else:
    cmd = (
        base
        + link_common
        + [
            "-pie",
            "-Wl,-e,_start",
            "-Wl,--dynamic-linker=/lib/ld-silt.so.1",
            f"{{SDK}}/lib/musl_crt0.o",
            f"{{SDK}}/lib/silt_musl_start.o",
        ]
        + filtered
        + runtime_libs
    )

os.execv("/usr/bin/clang", cmd)
"""
    _write_exec(bin_dir / "silt-cc", silt_cc_script)

    for tool in ("ar", "ranlib", "strip", "nm", "objcopy", "readelf"):
        _symlink(str(XPACK_BIN / f"aarch64-none-elf-{tool}"), bin_dir / f"silt-{tool}")

    pkg_cfg_script = f"""#!/bin/sh
export PKG_CONFIG_DIR=""
export PKG_CONFIG_LIBDIR="{sdk}/lib/pkgconfig:{sdk}/usr/share/pkgconfig"
export PKG_CONFIG_SYSROOT_DIR="{sdk}"
exec /usr/bin/pkg-config "$@"
"""
    _write_exec(bin_dir / "silt-pkg-config", pkg_cfg_script)

    host_gperf = shutil.which("gperf")
    if host_gperf:
        _symlink(host_gperf, bin_dir / "gperf")
    else:
        gperf_script = r'''#!/usr/bin/env python3
"""Minimal gperf-compatible lookup generator for Meson cross-builds (e.g. fontconfig)."""
import re
import sys

args = sys.argv[1:]
out_file = None
in_file = None
i = 0
while i < len(args):
    a = args[i]
    if a in ("--output-file", "-o") and i + 1 < len(args):
        out_file = args[i + 1]
        i += 2
    elif a.startswith("--output-file="):
        out_file = a.split("=", 1)[1]
        i += 1
    elif a in ("-L", "-m") and i + 1 < len(args):
        i += 2
    elif a.startswith("-"):
        i += 1
    else:
        in_file = a
        i += 1

text = open(in_file, "r", encoding="utf-8").read() if in_file else sys.stdin.read()
lines = text.splitlines()

hash_fn = "hash"
lookup_fn = "in_word_set"
pool_name = "stringpool"
struct_type = False
c_prolog = []
struct_lines = []
entries = []

in_c = False
in_struct = False
section = 0
for line in lines:
    s = line.strip()
    if s == "%%":
        section += 1
        continue
    if section == 0:
        if s == "%{":
            in_c = True
            continue
        if s == "%}":
            in_c = False
            continue
        if in_c:
            c_prolog.append(line)
            continue
        if s.startswith("%struct-type"):
            struct_type = True
            continue
        if s.startswith("%define hash-function-name"):
            hash_fn = s.split()[-1]
            continue
        if s.startswith("%define lookup-function-name"):
            lookup_fn = s.split()[-1]
            continue
        if s.startswith("%define string-pool-name"):
            pool_name = s.split()[-1]
            continue
        if s.startswith("%"):
            continue
        if s.startswith("struct "):
            in_struct = True
        if in_struct:
            struct_lines.append(line)
            if "};" in s:
                in_struct = False
    elif section == 1:
        if not s or s.startswith("#") or s.startswith("/*"):
            continue
        if "," in s:
            k, v = s.split(",", 1)
            k = k.strip()
            v = v.strip()
            if k.startswith('"') and k.endswith('"'):
                k = k[1:-1]
            entries.append((k, v))
        else:
            entries.append((s, None))

out = ["#include <stddef.h>", "#include <string.h>"]
if c_prolog:
    out.extend(c_prolog)

if struct_type and struct_lines:
    out.extend(struct_lines)
    m_st = re.search(r"struct\s+([A-Za-z_][A-Za-z0-9_]*)", "\n".join(struct_lines))
    st_name = m_st.group(1) if m_st else "WordEntry"
    pool_bytes = []
    offsets = []
    off = 0
    for k, _ in entries:
        offsets.append(off)
        b = k.encode("utf-8") + b"\x00"
        pool_bytes.append(b)
        off += len(b)
    raw = b"".join(pool_bytes)
    hex_bytes = ", ".join(f"0x{x:02x}" for x in raw) if raw else "0"
    out.append(f"static const char {pool_name}[] = {{ {hex_bytes} }};")
    out.append(f"static const struct {st_name} wordlist[] = {{")
    for idx, (k, v) in enumerate(entries):
        val = v if v is not None else "0"
        out.append(f"  {{ {offsets[idx]}, {val} }},")
    out.append("};")
    out.append(f"static unsigned int __attribute__((unused)) {hash_fn}(register const char *str, register size_t len) {{")
    out.append("  unsigned int h = 5381U;")
    out.append("  for (size_t i = 0; i < len; i++) h = ((h << 5) + h) + (unsigned char)str[i];")
    out.append("  return h;")
    out.append("}")
    out.append(f"static const struct {st_name} *{lookup_fn}(register const char *str, register size_t len) {{")
    out.append("  for (size_t i = 0; i < sizeof(wordlist) / sizeof(wordlist[0]); i++) {")
    out.append(f"    const char *w = {pool_name} + wordlist[i].name;")
    out.append("    if (strlen(w) == len && memcmp(str, w, len) == 0) return &wordlist[i];")
    out.append("  }")
    out.append("  return NULL;")
    out.append("}")
else:
    out.append("static const char * const wordlist[] = {")
    for k, _ in entries:
        esc = k.replace('"', '\\"')
        out.append(f'  "{esc}",')
    out.append("};")
    out.append(f"const char *{lookup_fn}(const char *str, size_t len) {{")
    out.append("  for (size_t i = 0; i < sizeof(wordlist) / sizeof(wordlist[0]); i++) {")
    out.append("    if (strlen(wordlist[i]) == len && memcmp(str, wordlist[i], len) == 0) return wordlist[i];")
    out.append("  }")
    out.append("  return NULL;")
    out.append("}")

result = "\n".join(out) + "\n"
if out_file:
    open(out_file, "w", encoding="utf-8").write(result)
else:
    sys.stdout.write(result)
'''
        _write_exec(bin_dir / "gperf", gperf_script)

    # 6. CMake toolchain & Meson cross file
    toolchain_cmake = f"""set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER "{bin_dir / 'silt-cc'}")
set(CMAKE_AR "{bin_dir / 'silt-ar'}" CACHE FILEPATH "Archiver")
set(CMAKE_RANLIB "{bin_dir / 'silt-ranlib'}" CACHE FILEPATH "Ranlib")
set(CMAKE_STRIP "{bin_dir / 'silt-strip'}" CACHE FILEPATH "Strip")

set(CMAKE_SYSROOT "{sdk}")
set(CMAKE_FIND_ROOT_PATH "{sdk}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

set(PKG_CONFIG_EXECUTABLE "{bin_dir / 'silt-pkg-config'}" CACHE FILEPATH "pkg-config")

set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install prefix")
set(CMAKE_INSTALL_LIBDIR "lib" CACHE PATH "Library dir")
set(CMAKE_INSTALL_BINDIR "bin" CACHE PATH "Binary dir")
set(CMAKE_INSTALL_DATADIR "share" CACHE PATH "Data dir")
set(CMAKE_INSTALL_SYSCONFDIR "/etc/conf.d" CACHE PATH "Sysconf dir")
"""
    (sdk / "toolchain.cmake").write_text(toolchain_cmake, encoding="utf-8")

    meson_cross = f"""[binaries]
c = '{bin_dir / 'silt-cc'}'
ar = '{bin_dir / 'silt-ar'}'
strip = '{bin_dir / 'silt-strip'}'
pkg-config = '{bin_dir / 'silt-pkg-config'}'
pkgconfig = '{bin_dir / 'silt-pkg-config'}'

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'cortex-a72'
endian = 'little'

[properties]
sys_root = '{sdk}'
pkg_config_libdir = '{sdk}/lib/pkgconfig:{sdk}/usr/share/pkgconfig'
growing_stack = false
have_c99_vsnprintf = true
have_c99_snprintf = true
have_unix98_printf = true
"""
    (sdk / "meson-cross.ini").write_text(meson_cross, encoding="utf-8")

    return sdk


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--silt-source", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--silt-build", type=Path, default=None)
    args = ap.parse_args()
    silt_build = args.silt_build or (args.silt_source / "build")
    sdk = stage_sdk(args.silt_source, silt_build)
    print(f"Staged Silt SDK at {sdk}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
