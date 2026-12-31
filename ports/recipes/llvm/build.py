#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess


SILT_CLANG_DRIVER_C = r'''#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void ensure_tmpdir(void) {
    const char *cur = getenv("TMPDIR");
    if (cur && cur[0] != '\0') return;
    const char *home = getenv("HOME");
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "%s/.tmp", (home && home[0]) ? home : "/var/lib/shell");
    if (n <= 0 || (size_t)n >= sizeof(buf)) return;
    mkdir(buf, 0755);
    if (access(buf, W_OK | X_OK) == 0) {
        setenv("TMPDIR", buf, 1);
    }
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int ends_with(const char *s, const char *suffix) {
    size_t ls = strlen(s);
    size_t lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static int takes_value(const char *arg) {
    return strcmp(arg, "-o") == 0 ||
           strcmp(arg, "-I") == 0 ||
           strcmp(arg, "-isystem") == 0 ||
           strcmp(arg, "-L") == 0 ||
           strcmp(arg, "-x") == 0 ||
           strcmp(arg, "-D") == 0 ||
           strcmp(arg, "-U") == 0 ||
           strcmp(arg, "-MT") == 0 ||
           strcmp(arg, "-MQ") == 0 ||
           strcmp(arg, "-MF") == 0 ||
           strcmp(arg, "-include") == 0 ||
           strcmp(arg, "--target") == 0 ||
           strcmp(arg, "-target") == 0 ||
           strcmp(arg, "-resource-dir") == 0 ||
           strcmp(arg, "-B") == 0 ||
           strcmp(arg, "-T") == 0 ||
           strcmp(arg, "-z") == 0 ||
           strcmp(arg, "-u") == 0 ||
           strcmp(arg, "-e") == 0;
}

static int is_filtered_link_flag(const char *a) {
    return strcmp(a, "-no-pie") == 0 ||
           strcmp(a, "-fno-pie") == 0 ||
           strcmp(a, "-lstdc++") == 0 ||
           strcmp(a, "-lc++") == 0 ||
           strcmp(a, "-lc++abi") == 0 ||
           strcmp(a, "-lgcc_s") == 0;
}

int main(int argc, char **argv) {
    const char *prog = (argc > 0 && argv[0]) ? base_name(argv[0]) : "clang";
    int is_cxx = (strcmp(prog, "clang++") == 0 || strcmp(prog, "c++") == 0);
    const char *clang_argv0 = is_cxx ? "clang++" : "clang";

    if (argc > 1 && (strcmp(argv[1], "-cc1") == 0 ||
                     strcmp(argv[1], "-cc1as") == 0 ||
                     strcmp(argv[1], "-cc1gen-reproducer") == 0)) {
        argv[0] = (char *)clang_argv0;
        execv("/usr/libexec/clang-21", argv);
        perror("execv /usr/libexec/clang-21");
        return 127;
    }

    int is_compile_only = 0;
    int is_shared = 0;
    int is_reloc = 0;
    int no_stdinc = 0;
    int no_stdincxx = 0;
    int no_stdlib = 0;
    int saw_libcxx = 0;
    int has_input = 0;
    int saw_v = 0;
    int saw_wl = 0;
    int is_probe = 0;
    int is_ld_probe = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-c") == 0 || strcmp(a, "-S") == 0 ||
            strcmp(a, "-E") == 0 || strcmp(a, "-M") == 0 ||
            strcmp(a, "-MM") == 0 || strcmp(a, "-fsyntax-only") == 0) {
            is_compile_only = 1;
        } else if (strcmp(a, "-shared") == 0) {
            is_shared = 1;
        } else if (strcmp(a, "-r") == 0 || strcmp(a, "-Wl,-r") == 0) {
            is_reloc = 1;
        } else if (strcmp(a, "-nostdinc") == 0) {
            no_stdinc = 1;
        } else if (strcmp(a, "-nostdinc++") == 0 || strcmp(a, "-nostdlib++") == 0) {
            no_stdincxx = 1;
        } else if (strcmp(a, "-nostdlib") == 0 || strcmp(a, "-nodefaultlibs") == 0 ||
                   strcmp(a, "-nostartfiles") == 0) {
            no_stdlib = 1;
        } else if (strcmp(a, "-lstdc++") == 0 || strcmp(a, "-lc++") == 0) {
            saw_libcxx = 1;
        } else if (strcmp(a, "--version") == 0 || strcmp(a, "-dumpmachine") == 0 ||
                   strcmp(a, "-dumpversion") == 0 || strcmp(a, "--help") == 0 ||
                   strcmp(a, "-###") == 0 || strncmp(a, "-print-", 7) == 0) {
            is_probe = 1;
        } else if (strcmp(a, "-v") == 0) {
            saw_v = 1;
        } else if (strcmp(a, "-Wl,--version") == 0 || strcmp(a, "-Wl,-v") == 0) {
            is_ld_probe = 1;
            saw_wl = 1;
        } else if (strncmp(a, "-Wl,", 4) == 0) {
            saw_wl = 1;
        }

        if (takes_value(a)) {
            if (i + 1 < argc) i++;
        } else if (a[0] == '@' || a[0] != '-' ||
                   ends_with(a, ".o") || ends_with(a, ".a") || ends_with(a, ".so")) {
            if (a[0] != '-' || a[0] == '@') {
                has_input = 1;
            }
        }
    }

    if (saw_v && !has_input && !saw_wl) {
        is_probe = 1;
    }

    size_t cap = (size_t)argc + 64;
    const char **out = (const char **)calloc(cap, sizeof(char *));
    if (!out) return 1;
    size_t n = 0;

    out[n++] = clang_argv0;
    out[n++] = "--target=aarch64-linux-musl";

    if (is_ld_probe && !has_input) {
        out[n++] = "-fuse-ld=lld";
        out[n++] = "-resource-dir=/lib/clang/21";
        out[n++] = "-B/bin";
        for (int i = 1; i < argc; i++) out[n++] = argv[i];
        out[n] = NULL;
        execv("/usr/libexec/clang-21", (char *const *)out);
        perror("execv clang-21");
        return 127;
    }

    if (is_probe && !has_input) {
        out[n++] = "-resource-dir=/lib/clang/21";
        out[n++] = "-B/bin";
        for (int i = 1; i < argc; i++) out[n++] = argv[i];
        out[n] = NULL;
        execv("/usr/libexec/clang-21", (char *const *)out);
        perror("execv clang-21");
        return 127;
    }

    ensure_tmpdir();

    out[n++] = "-march=armv8-a";
    out[n++] = "-mno-outline-atomics";
    out[n++] = "-fPIC";
    out[n++] = "-resource-dir=/lib/clang/21";
    out[n++] = "-B/bin";

    if (!no_stdinc) {
        out[n++] = "-nostdinc";
        if (is_cxx) {
            out[n++] = "-nostdinc++";
        }
        if (is_cxx && !no_stdincxx) {
            out[n++] = "-isystem";
            out[n++] = "/usr/share/silt-sdk/include/c++/v1";
        }
        out[n++] = "-isystem";
        out[n++] = "/usr/share/silt-sdk/include";
        out[n++] = "-isystem";
        out[n++] = "/lib/clang/21/include";
    }

    if (is_compile_only) {
        for (int i = 1; i < argc; i++) out[n++] = argv[i];
    } else if (is_reloc) {
        out[n++] = "-nostdlib";
        out[n++] = "-fuse-ld=lld";
        for (int i = 1; i < argc; i++) {
            if (!is_filtered_link_flag(argv[i])) out[n++] = argv[i];
        }
    } else {
        if (!no_stdlib) {
            out[n++] = "-nostdlib";
        }
        out[n++] = "-fuse-ld=lld";
        out[n++] = "-L/lib";
        out[n++] = "-Wl,-z,relro";
        out[n++] = "-Wl,-z,now";
        out[n++] = "-Wl,-z,max-page-size=4096";
        out[n++] = "-Wl,-z,separate-code";
        out[n++] = "-Wl,--hash-style=gnu";
        if (is_shared) {
            out[n++] = "-Wl,-Bsymbolic-functions";
        }

        if (!is_shared && !no_stdlib) {
            out[n++] = "-pie";
            out[n++] = "-Wl,-e,_start";
            out[n++] = "-Wl,--dynamic-linker=/lib/ld-silt.so.1";
            out[n++] = "/lib/musl_crt0.o";
            out[n++] = "/lib/silt_musl_start.o";
        }

        for (int i = 1; i < argc; i++) {
            if (!is_filtered_link_flag(argv[i])) out[n++] = argv[i];
        }

        if (!no_stdlib) {
            if ((is_cxx && !no_stdincxx) || saw_libcxx) {
                out[n++] = "/lib/libc++.so.1";
            }
            out[n++] = "/lib/libmusl_silt.so.1";
            out[n++] = "/lib/ld-silt.so.1";
            out[n++] = "/lib/libgcc.a";
            out[n++] = "-Wl,--exclude-libs,libgcc.a";
        }
    }

    out[n] = NULL;
    execv("/usr/libexec/clang-21", (char *const *)out);
    perror("execv /usr/libexec/clang-21");
    return 127;
}
'''

SILT_LD_SHIM_C = r'''#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char **out = (const char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!out) return 1;
    out[0] = "ld.lld";
    for (int i = 1; i < argc; i++) out[i] = argv[i];
    out[argc] = NULL;
    execv("/usr/libexec/lld", (char *const *)out);
    perror("execv /usr/libexec/lld");
    return 127;
}
'''

SILT_ARGV0_SHIM_C = r'''#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void ensure_tmpdir(void) {
    const char *cur = getenv("TMPDIR");
    if (cur && cur[0] != '\0') return;
    const char *home = getenv("HOME");
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "%s/.tmp", (home && home[0]) ? home : "/var/lib/shell");
    if (n <= 0 || (size_t)n >= sizeof(buf)) return;
    mkdir(buf, 0755);
    if (access(buf, W_OK | X_OK) == 0) {
        setenv("TMPDIR", buf, 1);
    }
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

int main(int argc, char **argv) {
    const char **out = (const char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!out) return 1;
    out[0] = (argc > 0 && argv[0]) ? base_name(argv[0]) : SHIM_DEFAULT;
    for (int i = 1; i < argc; i++) out[i] = argv[i];
    out[argc] = NULL;
    execv(SHIM_TARGET, (char *const *)out);
    perror("execv " SHIM_TARGET);
    return 127;
}
'''

PRUNE_HDR_PREFIXES = (
    "avx", "ammintrin", "bmi", "cet", "cldemote", "clflush", "clwb", "clzero",
    "cmpccxadd", "enqcmd", "f16c", "fma", "fxsr", "gfni", "hreset", "ia32",
    "immintrin", "invpcid", "keylocker", "lwp", "lzcnt", "mmintrin", "movdir",
    "movrs", "mwait", "nmmintrin", "pconfig", "pku", "pmmintrin", "popcnt",
    "prfchw", "ptwrite", "raoint", "rdpru", "rdseed", "rtm", "serialize",
    "sgx", "sha512", "shaintrin", "sm3", "sm4", "smmintrin", "tbm", "tmmintrin",
    "tsxldtrk", "uintr", "usermsr", "vaes", "vpclmulqdq", "waitpkg", "wbnoinvd",
    "wmmintrin", "x86", "xmmintrin", "xop", "xsav", "xtest",
    "altivec", "htmintrin", "htmxlintrin", "ppc", "s390", "vecintrin",
    "riscv", "sifive", "hexagon", "mips", "msa", "loongarch", "larchintrin",
    "wasm", "cuda", "nvptx", "amdgpu", "openmp", "omp", "ompt", "hlsl", "zos",
)


def should_prune_resource_header(rel: Path) -> bool:
    parts = rel.parts
    if any(p.endswith("_wrappers") or p in ("cuda_wrappers", "openmp_wrappers", "ppc_wrappers", "zos_wrappers", "llvm_libc_wrappers", "hlsl") for p in parts):
        return True
    name = rel.name.lower()
    if any(name.startswith(pfx) for pfx in PRUNE_HDR_PREFIXES):
        return True
    if "mmintrin" in name:
        return True
    return False


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    sdk = Path(os.environ["SILT_SDK"])
    jobs = str(os.cpu_count() or 4)

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    host_env = os.environ.copy()
    host_env["PATH"] = "/usr/bin:/bin"
    host_env.pop("DESTDIR", None)

    native_bld = bld_dir / "native-tblgen"
    native_llvm_tblgen = native_bld / "bin" / "llvm-tblgen"
    native_clang_tblgen = native_bld / "bin" / "clang-tblgen"

    # Stage 0: host tablegen tools
    if not native_llvm_tblgen.is_file() or not native_clang_tblgen.is_file():
        print("[llvm] Stage 0: Configuring & building host tablegen tools...")
        subprocess.run(
            [
                "/usr/bin/cmake",
                "-S", str(src_dir / "llvm"),
                "-B", str(native_bld),
                "-G", "Ninja",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_C_COMPILER=/usr/bin/clang",
                "-DCMAKE_CXX_COMPILER=/usr/bin/clang++",
                "-DLLVM_ENABLE_PROJECTS=clang",
                "-DLLVM_TARGETS_TO_BUILD=AArch64",
                "-DLLVM_ENABLE_TERMINFO=OFF",
                "-DLLVM_ENABLE_ZSTD=OFF",
                "-DLLVM_ENABLE_LIBXML2=OFF",
                "-DLLVM_INCLUDE_TESTS=OFF",
                "-DLLVM_INCLUDE_EXAMPLES=OFF",
                "-DLLVM_INCLUDE_DOCS=OFF",
                "-DLLVM_INCLUDE_BENCHMARKS=OFF",
                "-DCLANG_INCLUDE_TESTS=OFF",
                "-DCLANG_INCLUDE_DOCS=OFF",
            ],
            env=host_env,
            check=True,
        )
        subprocess.run(
            [
                "/usr/bin/ninja",
                "-C", str(native_bld),
                f"-j{jobs}",
                "llvm-tblgen", "clang-tblgen", "llvm-min-tblgen",
            ],
            env=host_env,
            check=True,
        )

    # Stage 1: cross-compile LLVM + Clang + LLD for Silt AArch64
    target_bld = bld_dir / "target"
    cross_env = os.environ.copy()
    cross_env.pop("DESTDIR", None)
    cross_env["PATH"] = f"{sdk / 'bin'}:/usr/bin:/bin"

    print("[llvm] Stage 1: Configuring cross-compiled LLVM/Clang/LLD (AArch64 MinSizeRel)...")
    subprocess.run(
        [
            "/usr/bin/cmake",
            "-S", str(src_dir / "llvm"),
            "-B", str(target_bld),
            "-G", "Ninja",
            f"-DCMAKE_TOOLCHAIN_FILE={sdk / 'toolchain.cmake'}",
            "-DCMAKE_BUILD_TYPE=MinSizeRel",
            "-DCMAKE_CROSSCOMPILING=ON",
            "-DLLVM_ENABLE_PROJECTS=clang;lld",
            "-DLLVM_TARGETS_TO_BUILD=AArch64",
            "-DLLVM_HOST_TRIPLE=aarch64-unknown-linux-musl",
            "-DLLVM_DEFAULT_TARGET_TRIPLE=aarch64-unknown-linux-musl",
            f"-DLLVM_TABLEGEN={native_llvm_tblgen}",
            f"-DCLANG_TABLEGEN={native_clang_tblgen}",
            f"-DLLVM_NATIVE_TOOL_DIR={native_bld / 'bin'}",
            "-DLLVM_BUILD_LLVM_DYLIB=ON",
            "-DLLVM_LINK_LLVM_DYLIB=ON",
            "-DCLANG_LINK_CLANG_DYLIB=ON",
            "-DLLVM_ENABLE_RTTI=ON",
            "-DLLVM_ENABLE_EH=ON",
            "-DLLVM_ENABLE_THREADS=ON",
            "-DLLVM_ENABLE_PIC=ON",
            "-DLLVM_ENABLE_ZLIB=ON",
            "-DLLVM_ENABLE_ZSTD=OFF",
            "-DLLVM_ENABLE_LIBXML2=OFF",
            "-DLLVM_ENABLE_TERMINFO=OFF",
            "-DLLVM_ENABLE_LIBEDIT=OFF",
            "-DLLVM_ENABLE_CURL=OFF",
            "-DLLVM_ENABLE_HTTPLIB=OFF",
            "-DLLVM_ENABLE_LIBPFM=OFF",
            "-DLLVM_ENABLE_BACKTRACES=OFF",
            "-DLLVM_ENABLE_CRASH_OVERRIDES=OFF",
            "-DLLVM_ENABLE_BINDINGS=OFF",
            "-DLLVM_ENABLE_OCAMLDOC=OFF",
            "-DLLVM_INCLUDE_TESTS=OFF",
            "-DLLVM_INCLUDE_BENCHMARKS=OFF",
            "-DLLVM_INCLUDE_EXAMPLES=OFF",
            "-DLLVM_INCLUDE_DOCS=OFF",
            "-DLLVM_INSTALL_UTILS=OFF",
            "-DCLANG_INCLUDE_TESTS=OFF",
            "-DCLANG_INCLUDE_DOCS=OFF",
            "-DCLANG_ENABLE_ARCMT=OFF",
            "-DCLANG_ENABLE_STATIC_ANALYZER=OFF",
            "-DLLD_INCLUDE_TESTS=OFF",
            "-DHAVE_CXX_ATOMICS_WITHOUT_LIB=ON",
            "-DHAVE_CXX_ATOMICS64_WITHOUT_LIB=ON",
        ],
        env=cross_env,
        check=True,
    )

    print("[llvm] Stage 1: Building target binaries & shared libraries...")
    subprocess.run(
        [
            "/usr/bin/ninja",
            "-C", str(target_bld),
            f"-j{jobs}",
            "LLVM",
            "clang-cpp",
            "clang",
            "lld",
            "llvm-ar",
            "llvm-nm",
            "llvm-objcopy",
            "llvm-readobj",
            "clang-resource-headers",
        ],
        env=cross_env,
        check=True,
    )

    # Stage 2: stage binaries, shared libraries, resource headers, C driver, and shims
    bin_dir = stg_dir / "bin"
    libexec_dir = stg_dir / "usr" / "libexec"
    lib_dir = stg_dir / "lib"
    bin_dir.mkdir(parents=True, exist_ok=True)
    libexec_dir.mkdir(parents=True, exist_ok=True)
    lib_dir.mkdir(parents=True, exist_ok=True)

    readelf_bin = str(sdk / "bin" / "silt-readelf")
    target_lib = target_bld / "lib"
    for pattern in ("libLLVM*.so*", "libclang-cpp*.so*"):
        copied_real: set[Path] = set()
        for cand in sorted(target_lib.glob(pattern)):
            real = cand.resolve()
            if not real.is_file() or real in copied_real:
                continue
            out = subprocess.check_output([readelf_bin, "-d", str(real)], text=True, errors="replace")
            m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", out)
            if not m:
                continue
            soname = m.group(1)
            shutil.copy2(real, lib_dir / soname)
            copied_real.add(real)
        if not copied_real:
            raise FileNotFoundError(f"missing built shared library matching {pattern} in {target_lib}")

    target_bin = target_bld / "bin"
    for tool_name in ("clang-21", "lld", "llvm-ar", "llvm-nm", "llvm-objcopy", "llvm-readobj"):
        src_tool = (target_bin / tool_name).resolve()
        if not src_tool.is_file():
            raise FileNotFoundError(f"missing built tool: {target_bin / tool_name}")
        dst_tool = libexec_dir / tool_name
        shutil.copy2(src_tool, dst_tool)
        dst_tool.chmod(0o755)

    # Resource headers (/lib/clang/21/include), pruned for AArch64-only
    res_src = target_lib / "clang" / "21" / "include"
    if not res_src.is_dir():
        raise FileNotFoundError(f"missing clang resource headers: {res_src}")
    res_dst = lib_dir / "clang" / "21" / "include"
    res_dst.mkdir(parents=True, exist_ok=True)
    kept_hdrs = 0
    pruned_hdrs = 0
    for item in sorted(res_src.rglob("*")):
        if item.is_dir():
            continue
        rel = item.relative_to(res_src)
        if should_prune_resource_header(rel):
            pruned_hdrs += 1
            continue
        dst_hdr = res_dst / rel
        dst_hdr.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(item, dst_hdr)
        kept_hdrs += 1
    print(f"[llvm] Resource headers: kept {kept_hdrs}, pruned {pruned_hdrs}")

    # Compile C Silt clang driver and copy aliases (Silt has no symlink())
    driver_c = bld_dir / "silt_clang_driver.c"
    driver_c.write_text(SILT_CLANG_DRIVER_C, encoding="utf-8")
    subprocess.run(
        [str(sdk / "bin" / "silt-cc"), "-Os", "-Wall", "-Wextra", str(driver_c), "-o", str(bin_dir / "clang")],
        env=cross_env,
        check=True,
    )
    (bin_dir / "clang").chmod(0o755)
    for alias in ("clang++", "cc", "c++"):
        dst = bin_dir / alias
        if dst.exists() or dst.is_symlink():
            dst.unlink()
        shutil.copy2(bin_dir / "clang", dst)
        dst.chmod(0o755)

    ld_shim_c = bld_dir / "silt_ld_shim.c"
    ld_shim_c.write_text(SILT_LD_SHIM_C, encoding="utf-8")
    subprocess.run(
        [str(sdk / "bin" / "silt-cc"), "-Os", "-Wall", "-Wextra", str(ld_shim_c), "-o", str(bin_dir / "ld")],
        env=cross_env,
        check=True,
    )
    (bin_dir / "ld").chmod(0o755)
    dst_lld = bin_dir / "ld.lld"
    if dst_lld.exists() or dst_lld.is_symlink():
        dst_lld.unlink()
    shutil.copy2(bin_dir / "ld", dst_lld)
    dst_lld.chmod(0o755)

    # Compiled argv[0]-forwarding shims in /bin -> /usr/libexec/*
    argv0_shim_c = bld_dir / "silt_argv0_shim.c"
    argv0_shim_c.write_text(SILT_ARGV0_SHIM_C, encoding="utf-8")
    shim_groups = [
        ("ar", "/usr/libexec/llvm-ar", ("ar", "llvm-ar", "ranlib", "llvm-ranlib")),
        ("nm", "/usr/libexec/llvm-nm", ("nm", "llvm-nm")),
        ("strip", "/usr/libexec/llvm-objcopy", ("strip", "llvm-strip", "objcopy", "llvm-objcopy")),
        ("readelf", "/usr/libexec/llvm-readobj", ("readelf", "llvm-readelf", "llvm-readobj")),
    ]
    for default_name, target_exec, aliases in shim_groups:
        compiled_shim = bld_dir / f"shim_{default_name}"
        subprocess.run(
            [
                str(sdk / "bin" / "silt-cc"),
                "-Os", "-Wall", "-Wextra",
                f'-DSHIM_TARGET="{target_exec}"',
                f'-DSHIM_DEFAULT="{default_name}"',
                str(argv0_shim_c),
                "-o", str(compiled_shim),
            ],
            env=cross_env,
            check=True,
        )
        for alias in aliases:
            dst = bin_dir / alias
            if dst.exists() or dst.is_symlink():
                dst.unlink()
            shutil.copy2(compiled_shim, dst)
            dst.chmod(0o755)

    symlinks_left = [p for p in stg_dir.rglob("*") if p.is_symlink()]
    if symlinks_left:
        raise RuntimeError(f"unexpected symlinks in llvm staging: {symlinks_left}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
