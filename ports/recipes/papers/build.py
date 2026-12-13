#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import urllib.request


BLUEPRINT_URL = (
    "https://gitlab.gnome.org/GNOME/blueprint-compiler/-/archive/"
    "v0.22.2/blueprint-compiler-v0.22.2.tar.gz"
)
BLUEPRINT_SHA256 = "ba4dddeb22a1929ed5987e74cb69c592e22bc74f0c04cfdb9028b907cf688af6"


def _ensure_blueprint_compiler(bld_dir: Path, silt_build: Path) -> Path:
    cache_dir = silt_build / "ports-cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    tarball = cache_dir / "blueprint-compiler-v0.22.2.tar.gz"
    if not tarball.is_file() or hashlib.sha256(tarball.read_bytes()).hexdigest() != BLUEPRINT_SHA256:
        data = urllib.request.urlopen(BLUEPRINT_URL, timeout=60).read()
        digest = hashlib.sha256(data).hexdigest()
        if digest != BLUEPRINT_SHA256:
            raise RuntimeError(f"blueprint-compiler sha256 mismatch: {digest}")
        tarball.write_bytes(data)

    bp_root = bld_dir / "host_blueprint"
    bp_src = bp_root / "blueprint-compiler-v0.22.2"
    if not (bp_src / "blueprint-compiler.py").is_file():
        bp_root.mkdir(parents=True, exist_ok=True)
        with tarfile.open(tarball, "r:gz") as tf:
            tf.extractall(bp_root)

    host_bin = bld_dir / "host_bin"
    host_bin.mkdir(parents=True, exist_ok=True)
    bp_wrap = host_bin / "blueprint-compiler"
    bp_wrap.write_text(
        "#!/bin/sh\n"
        f'if [ "${{1:-}}" = "--version" ]; then echo "0.22.2"; exit 0; fi\n'
        f'export PYTHONPATH="{bp_src}:${{PYTHONPATH:-}}"\n'
        f'exec /usr/bin/python3 "{bp_src / "blueprint-compiler.py"}" "$@"\n',
        encoding="utf-8",
    )
    bp_wrap.chmod(0o755)
    return host_bin


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    bld_dir = Path(os.environ["SILT_BLD_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])
    silt_build = Path(os.environ["SILT_BUILD"])
    sdk = Path(os.environ["SILT_SDK"])

    bld_dir.mkdir(parents=True, exist_ok=True)
    stg_dir.mkdir(parents=True, exist_ok=True)

    host_bin = _ensure_blueprint_compiler(bld_dir, silt_build)

    rust_linker = bld_dir / "rust-linker"
    rust_linker.write_text(
        f"""#!/usr/bin/env python3
import os, sys
silt_cc = {str(sdk / "bin" / "silt-cc")!r}
args = [a for a in sys.argv[1:] if a != "-lgcc_s"]
os.execv(silt_cc, [silt_cc] + args)
""",
        encoding="utf-8",
    )
    rust_linker.chmod(0o755)

    env = os.environ.copy()
    cargo_bin = Path.home() / ".cargo" / "bin"
    env["PATH"] = f"{host_bin}:{sdk / 'bin'}:{cargo_bin}:{os.environ.get('PATH', '/usr/bin:/bin')}"
    env["DESTDIR"] = str(stg_dir)
    env["CARGO_PROFILE_RELEASE_LTO"] = "false"
    env["CARGO_PROFILE_RELEASE_CODEGEN_UNITS"] = "16"
    env["CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER"] = str(rust_linker)
    env["RUSTFLAGS"] = (
        f"--cfg=rustix_use_libc -C target-feature=-crt-static "
        f"-L native={sdk / 'lib'} "
        f"-L native={bld_dir / 'libdocument'} "
        f"-L native={bld_dir / 'libview'}"
    )
    env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
    env["PKG_CONFIG_ALLOW_CROSS"] = "1"
    env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
    env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)
    env["CC_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-cc")
    env["AR_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-ar")

    subprocess.run(
        [
            "meson",
            "setup",
            str(bld_dir),
            str(src_dir),
            "--cross-file",
            str(sdk / "meson-cross.ini"),
            "--prefix=/usr",
            "--libdir=/lib",
            "--bindir=/bin",
            "--datadir=/usr/share",
            "--sysconfdir=/etc/conf.d",
            "--buildtype=release",
            "--wrap-mode=nodownload",
            "-Dprofile=default",
            "-Dshell=true",
            "-Dpreviewer=false",
            "-Dthumbnailer=false",
            "-Dnautilus=false",
            "-Dcomics=disabled",
            "-Ddjvu=disabled",
            "-Dpdf=enabled",
            "-Dtiff=enabled",
            "-Dtests=false",
            "-Dfile_tests=false",
            "-Ddocumentation=false",
            "-Duser_doc=false",
            "-Dintrospection=disabled",
            "-Dsysprof=disabled",
            "-Dkeyring=disabled",
            "-Dgtk_unix_print=disabled",
            "-Dspell_check=disabled",
        ],
        cwd=src_dir,
        env=env,
        check=True,
    )
    subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
    subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=env, check=True)

    strip_tool = shutil.which("aarch64-none-elf-strip", path=env["PATH"]) or shutil.which("llvm-strip")
    if strip_tool:
        for p in stg_dir.rglob("*"):
            if p.is_file() and not p.is_symlink():
                if p.parent == (stg_dir / "bin") or ".so" in p.name:
                    subprocess.run([strip_tool, "--strip-unneeded", str(p)], check=False)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
