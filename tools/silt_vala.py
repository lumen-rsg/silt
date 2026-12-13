#!/usr/bin/env python3
"""Host Vala 0.56.19 toolchain and Fedora 45 VAPI helper for Silt ports."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import urllib.request


VALA_URL = "https://download.gnome.org/sources/vala/0.56/vala-0.56.19.tar.xz"
VALA_SHA256 = "5ad7cbbfcc0de61b403d6797c9ef60455bfbebd8e162aec33b5b0b097adfb9d5"

RPM_VAPIS = [
    (
        "libadwaita-devel-1.10.0-2.fc45.aarch64.rpm",
        "https://kojipkgs.fedoraproject.org/packages/libadwaita/1.10.0/2.fc45/aarch64/libadwaita-devel-1.10.0-2.fc45.aarch64.rpm",
        ("libadwaita-1.vapi", "libadwaita-1.deps"),
    ),
    (
        "libgweather-devel-4.6.0-6.fc45.aarch64.rpm",
        "https://kojipkgs.fedoraproject.org/packages/libgweather/4.6.0/6.fc45/aarch64/libgweather-devel-4.6.0-6.fc45.aarch64.rpm",
        ("gweather4.vapi", "gweather4.deps"),
    ),
]


def _download_checked(url: str, dst: Path, expected_sha256: str = "") -> None:
    if dst.is_file():
        if not expected_sha256 or hashlib.sha256(dst.read_bytes()).hexdigest() == expected_sha256:
            return
    dst.parent.mkdir(parents=True, exist_ok=True)
    part = dst.with_suffix(f"{dst.suffix}.part.{os.getpid()}")
    try:
        urllib.request.urlretrieve(url, part)
    except Exception:
        subprocess.run(["curl", "-4", "-fsSL", "--retry", "3", "-o", str(part), url], check=True)
    if expected_sha256:
        actual = hashlib.sha256(part.read_bytes()).hexdigest()
        if actual != expected_sha256:
            part.unlink(missing_ok=True)
            raise RuntimeError(f"sha256 mismatch for {url}: {actual} != {expected_sha256}")
    part.replace(dst)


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
    for rpm_name, rpm_url, want_files in RPM_VAPIS:
        if all((extra_vapi_dir / fn).is_file() for fn in want_files):
            continue
        rpm_path = rpm_dir / rpm_name
        _download_checked(rpm_url, rpm_path)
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
    """Create host_bin/valac wrapper injecting bundled + Fedora 45 VAPI dirs; return host_bin path."""
    valac_bin, extra_vapi_dir = ensure_host_vala(silt_source, silt_build)
    std_vapi_dir = valac_bin.parent.parent / "share" / "vala-0.56" / "vapi"
    host_bin = bld_dir / "host_bin"
    host_bin.mkdir(parents=True, exist_ok=True)
    wrap = host_bin / "valac"
    wrap.write_text(
        "#!/bin/sh\n"
        f'exec "{valac_bin}" "$@" --vapidir="{extra_vapi_dir}" --vapidir="{std_vapi_dir}"\n',
        encoding="utf-8",
    )
    wrap.chmod(0o755)
    return host_bin
