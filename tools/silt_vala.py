#!/usr/bin/env python3
"""Host Vala 0.56.19 toolchain and Fedora 45 VAPI helper for Silt ports."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import urllib.request


VALA_URL = "https://download.gnome.org/sources/vala/0.56/vala-0.56.19.tar.xz"
VALA_SHA256 = "5ad7cbbfcc0de61b403d6797c9ef60455bfbebd8e162aec33b5b0b097adfb9d5"

# Each entry: (rpm_filename, (primary_url, ...fallback_urls), pinned_sha256, wanted_vapi_files)
RPM_VAPIS = [
    (
        "libadwaita-devel-1.10.0-2.fc45.aarch64.rpm",
        (
            "https://kojipkgs.fedoraproject.org/packages/libadwaita/1.10.0/2.fc45/aarch64/libadwaita-devel-1.10.0-2.fc45.aarch64.rpm",
        ),
        "e203c1967ff7482d1fb493ff4e44bd8278c09a2267f505bc63fdf3303e835f3b",
        ("libadwaita-1.vapi", "libadwaita-1.deps"),
    ),
    (
        "libgweather-devel-4.6.0-6.fc45.aarch64.rpm",
        (
            "https://kojipkgs.fedoraproject.org/packages/libgweather/4.6.0/6.fc45/aarch64/libgweather-devel-4.6.0-6.fc45.aarch64.rpm",
        ),
        "b89d805cc0d8bfa1a635a70c33e561bd3249d530ec4a0a0325b18909658a478a",
        ("gweather4.vapi", "gweather4.deps"),
    ),
    (
        "gtksourceview5-devel-5.22.0-1.fc46.aarch64.rpm",
        (
            "https://kojipkgs.fedoraproject.org/packages/gtksourceview5/5.22.0/1.fc46/aarch64/gtksourceview5-devel-5.22.0-1.fc46.aarch64.rpm",
            "https://dl.fedoraproject.org/pub/fedora/linux/development/rawhide/Everything/aarch64/os/Packages/g/gtksourceview5-devel-5.22.0-1.fc46.aarch64.rpm",
        ),
        "d7ff0883899a22fc9fb92054e9a15436027aa179bb7be4e0b665666e27ee55e9",
        ("gtksourceview-5.vapi", "gtksourceview-5.deps"),
    ),
    (
        "libsoup3-devel-3.6.6-8.fc45.aarch64.rpm",
        (
            "https://kojipkgs.fedoraproject.org/packages/libsoup3/3.6.6/8.fc45/aarch64/libsoup3-devel-3.6.6-8.fc45.aarch64.rpm",
        ),
        "f1cc225547fd543449c2f10c2b5c02a1cb930e02c81a9f1fd5fe7b578518c6aa",
        ("libsoup-3.0.vapi", "libsoup-3.0.deps"),
    ),
]

BLUEPRINT_URL = "https://gitlab.gnome.org/GNOME/blueprint-compiler/-/archive/v0.22.2/blueprint-compiler-v0.22.2.tar.gz"
BLUEPRINT_SHA256 = "ba4dddeb22a1929ed5987e74cb69c592e22bc74f0c04cfdb9028b907cf688af6"


def _download_checked(
    url: str | tuple[str, ...],
    dst: Path,
    expected_sha256: str = "",
    *,
    allow_unverified: bool = False,
) -> None:
    urls = (url,) if isinstance(url, str) else tuple(url)
    if not urls:
        raise ValueError(f"No download URLs supplied for {dst}")
    expected = expected_sha256.strip().lower()
    allow_unv = allow_unverified or os.environ.get("SILT_ALLOW_UNVERIFIED_DOWNLOADS") == "1"
    if not expected:
        if not allow_unv:
            raise RuntimeError(
                f"Refusing unverified download without pinned SHA-256 for {dst.name}: {urls[0]} "
                "(pin expected SHA-256 or set SILT_ALLOW_UNVERIFIED_DOWNLOADS=1)"
            )
        print(
            f"[silt_vala] WARNING: downloading {dst.name} without SHA-256 verification from {urls[0]}",
            file=sys.stderr,
        )

    if dst.is_file():
        actual_cached = hashlib.sha256(dst.read_bytes()).hexdigest()
        if not expected or actual_cached == expected:
            return
        print(
            f"[silt_vala] WARNING: cached {dst.name} SHA-256 mismatch ({actual_cached} != {expected}); re-downloading",
            file=sys.stderr,
        )

    dst.parent.mkdir(parents=True, exist_ok=True)
    part = dst.with_suffix(f"{dst.suffix}.part.{os.getpid()}")
    last_err: Exception | None = None
    for candidate in urls:
        if "/development/rawhide/" in candidate:
            print(
                f"[silt_vala] WARNING: fetching {dst.name} from mutable Rawhide URL {candidate}; "
                "verifying pinned SHA-256",
                file=sys.stderr,
            )
        try:
            try:
                urllib.request.urlretrieve(candidate, part)
            except Exception:
                subprocess.run(
                    ["curl", "-4", "-fsSL", "--retry", "3", "-o", str(part), candidate],
                    check=True,
                )
            if expected:
                actual = hashlib.sha256(part.read_bytes()).hexdigest()
                if actual != expected:
                    part.unlink(missing_ok=True)
                    raise RuntimeError(f"sha256 mismatch for {candidate}: {actual} != {expected}")
            part.replace(dst)
            return
        except Exception as exc:
            part.unlink(missing_ok=True)
            last_err = exc
    raise RuntimeError(f"Failed downloading {dst.name} from {urls}: {last_err}")


def ensure_host_vala(silt_source: Path, silt_build: Path) -> tuple[Path, Path]:
    """Ensure host valac 0.56.19 and extra Fedora 45 VAPIs exist; return (valac_bin, extra_vapi_dir)."""
    prefix = silt_build / "host-vala"
    valac_bin = prefix / "bin" / "valac"
    extra_vapi_dir = prefix / "extra-vapi"

    if not valac_bin.is_file():
        cache_dir = silt_source / "subprojects" / "packagecache"
        tarball = cache_dir / "vala-0.56.19.tar.xz"
        _download_checked(VALA_URL, tarball, VALA_SHA256)

        work = silt_build / "host-vala-build"
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True, exist_ok=True)
        src_root = work / "src"
        src_root.mkdir(parents=True, exist_ok=True)
        with tarfile.open(tarball, "r:xz") as tf:
            tf.extractall(src_root)
        src_dir = src_root / "vala-0.56.19"
        bld_dir = work / "build"
        bld_dir.mkdir(parents=True, exist_ok=True)

        host_env = {
            "PATH": "/usr/local/bin:/usr/bin:/bin",
            "HOME": os.environ.get("HOME", "/tmp"),
            "CC": "/usr/bin/gcc",
            "CXX": "/usr/bin/g++",
            "PKG_CONFIG": "/usr/bin/pkg-config",
            "GI_GIRDIR": "/usr/share/gir-1.0",
            "CFLAGS": "-O2 -Wno-error",
        }
        jobs = str(os.cpu_count() or 4)
        print("[host-vala] Configuring and building valac 0.56.19...")
        subprocess.run(
            [
                str(src_dir / "configure"),
                f"--prefix={prefix}",
                "--disable-valadoc",
                "--disable-coverage",
            ],
            cwd=bld_dir,
            env=host_env,
            check=True,
        )
        subprocess.run(["make", f"-j{jobs}"], cwd=bld_dir, env=host_env, check=True)
        subprocess.run(["make", "install"], cwd=bld_dir, env=host_env, check=True)
        shutil.rmtree(work, ignore_errors=True)

    extra_vapi_dir.mkdir(parents=True, exist_ok=True)
    rpm_dir = silt_build / "ports" / "gir-rpms"
    for rpm_name, rpm_urls, rpm_sha256, want_files in RPM_VAPIS:
        if all((extra_vapi_dir / fn).is_file() for fn in want_files):
            continue
        rpm_path = rpm_dir / rpm_name
        _download_checked(rpm_urls, rpm_path, rpm_sha256)
        unpack = extra_vapi_dir / ".unpack"
        if unpack.exists():
            shutil.rmtree(unpack)
        unpack.mkdir(parents=True, exist_ok=True)
        p1 = subprocess.Popen(["rpm2cpio", str(rpm_path)], stdout=subprocess.PIPE)
        p2 = subprocess.Popen(
            ["cpio", "-idm", "--quiet"],
            stdin=p1.stdout,
            cwd=unpack,
        )
        assert p1.stdout is not None
        p1.stdout.close()
        p2.wait()
        p1.wait()
        if p1.returncode != 0 or p2.returncode != 0:
            raise RuntimeError(f"failed extracting VAPIs from {rpm_path}")
        for fn in want_files:
            matches = list(unpack.rglob(fn))
            if not matches:
                raise FileNotFoundError(f"{fn} not found in {rpm_path}")
            shutil.copy2(matches[0], extra_vapi_dir / fn)
        shutil.rmtree(unpack, ignore_errors=True)

    return valac_bin, extra_vapi_dir


def create_valac_wrapper(bld_dir: Path, silt_source: Path, silt_build: Path) -> Path:
    """Create host_bin/valac wrapper injecting bundled, SDK, and Fedora VAPIs; return host_bin path."""
    valac_bin, extra_vapi_dir = ensure_host_vala(silt_source, silt_build)
    std_vapi_dir = valac_bin.parent.parent / "share" / "vala-0.56" / "vapi"
    sdk_vapi_dir = silt_build / "sdk" / "usr" / "share" / "vala" / "vapi"
    host_bin = bld_dir / "host_bin"
    host_bin.mkdir(parents=True, exist_ok=True)
    wrap = host_bin / "valac"
    wrap.write_text(
        "#!/bin/sh\n"
        f'exec "{valac_bin}" "$@" --vapidir="{sdk_vapi_dir}" --vapidir="{extra_vapi_dir}" --vapidir="{std_vapi_dir}" --vapidir="/usr/share/vala/vapi"\n',
        encoding="utf-8",
    )
    wrap.chmod(0o755)
    return host_bin


def install_blueprint_compiler(host_bin: Path, silt_source: Path, silt_build: Path) -> Path:
    """Ensure host blueprint-compiler 0.22.2 wrapper exists in host_bin and return its path."""
    bp_root = silt_build / "host-blueprint-compiler"
    src_dir = bp_root / "blueprint-compiler-v0.22.2"
    if not (src_dir / "blueprintcompiler" / "main.py").is_file():
        cache_dir = silt_source / "subprojects" / "packagecache"
        tarball = cache_dir / "blueprint-compiler-v0.22.2.tar.gz"
        _download_checked(BLUEPRINT_URL, tarball, BLUEPRINT_SHA256)
        if bp_root.exists():
            shutil.rmtree(bp_root)
        bp_root.mkdir(parents=True, exist_ok=True)
        with tarfile.open(tarball, "r:gz") as tf:
            tf.extractall(bp_root)

    host_bin.mkdir(parents=True, exist_ok=True)
    bp_bin = host_bin / "blueprint-compiler"
    bp_bin.write_text(
        "#!/usr/bin/python3\n"
        "import os, sys\n"
        f'sys.path.insert(0, "{src_dir}")\n'
        'os.environ.setdefault("GI_TYPELIB_PATH", "/usr/lib64/girepository-1.0:/usr/lib/girepository-1.0")\n'
        "from blueprintcompiler import main\n"
        "main.main()\n",
        encoding="utf-8",
    )
    bp_bin.chmod(0o755)
    return bp_bin
