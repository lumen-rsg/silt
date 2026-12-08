#!/usr/bin/env python3
"""Cross-compile Silt OS ports via build/sdk/ and package them as signed .spkg repos."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

from silt_sdk import stage_sdk


def _resolve_order(recipes_dir: Path, requested: list[str]) -> list[str]:
    cache: dict[str, dict] = {}

    def load(name: str) -> dict:
        if name not in cache:
            rp = recipes_dir / name / "recipe.json"
            if not rp.is_file():
                raise FileNotFoundError(f"missing recipe: {rp}")
            cache[name] = json.loads(rp.read_text(encoding="utf-8"))
        return cache[name]

    order: list[str] = []
    visiting: set[str] = set()
    visited: set[str] = set()

    def visit(name: str) -> None:
        if name in visited:
            return
        if name in visiting:
            raise RuntimeError(f"dependency cycle involving {name}")
        visiting.add(name)
        meta = load(name)
        for dep in meta.get("depends", []):
            visit(dep)
        visiting.remove(name)
        visited.add(name)
        order.append(name)

    for r in requested:
        visit(r)
    return order


def _merge_tree(src: Path, dst: Path) -> None:
    if not src.exists():
        return
    dst.mkdir(parents=True, exist_ok=True)
    for item in src.iterdir():
        target = dst / item.name
        if item.is_symlink():
            if target.exists() or target.is_symlink():
                if target.is_dir() and not target.is_symlink():
                    shutil.rmtree(target)
                else:
                    target.unlink()
            os.symlink(os.readlink(item), target)
        elif item.is_dir():
            if target.is_symlink():
                # Follow existing symlink in SDK (e.g. usr/lib -> ../lib)
                _merge_tree(item, target.resolve())
            else:
                _merge_tree(item, target)
        else:
            if target.exists() or target.is_symlink():
                target.unlink()
            shutil.copy2(item, target)


def _is_elf(path: Path) -> bool:
    if path.is_symlink() or not path.is_file():
        return False
    try:
        with path.open("rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def _extract_archive(archive: Path, dst_src: Path) -> None:
    if dst_src.exists():
        shutil.rmtree(dst_src)
    dst_src.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dst_src.parent, prefix=".extract-") as tmp:
        subprocess.run(["tar", "-xf", str(archive), "-C", tmp], check=True)
        entries = list(Path(tmp).iterdir())
        if len(entries) == 1 and entries[0].is_dir():
            entries[0].rename(dst_src)
        else:
            for e in entries:
                e.rename(dst_src / e.name)


def _stage_runtime_pkg(
    staging: Path,
    pkg_root: Path,
    sdk: Path,
    exclude_paths: set[str] | None = None,
) -> list[str]:
    if pkg_root.exists():
        shutil.rmtree(pkg_root)
    pkg_root.mkdir(parents=True, exist_ok=True)

    sonames: list[str] = []
    strip_bin = str(sdk / "bin" / "silt-strip")
    readelf_bin = str(sdk / "bin" / "silt-readelf")
    excluded = exclude_paths or set()

    def copy_item(src: Path, dst: Path, strip_flag: str | None) -> None:
        if str(dst.relative_to(pkg_root)) in excluded:
            return
        real_src = src.resolve() if src.is_symlink() else src
        if not real_src.exists() or real_src.is_dir():
            return
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(real_src, dst)
        if strip_flag and _is_elf(dst):
            subprocess.run([strip_bin, strip_flag, str(dst)], check=True)
            out = subprocess.check_output([readelf_bin, "-d", str(dst)], text=True, errors="replace")
            m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", out)
            if m and m.group(1) not in sonames:
                sonames.append(m.group(1))

    # 1. /bin
    for bin_dir in (staging / "bin", staging / "usr" / "bin"):
        if bin_dir.is_dir():
            for item in sorted(bin_dir.iterdir()):
                if not item.is_dir():
                    copy_item(item, pkg_root / "bin" / item.name, "--strip-all")

    # 1b. /usr/libexec (daemons such as dconf-service)
    for libexec_dir in (staging / "libexec", staging / "usr" / "libexec"):
        if libexec_dir.is_dir():
            for root_str, _, files in os.walk(libexec_dir, followlinks=False):
                cur = Path(root_str)
                rel_cur = cur.relative_to(libexec_dir)
                for fn in sorted(files):
                    src_f = cur / fn
                    if not src_f.is_dir():
                        copy_item(src_f, pkg_root / "usr" / "libexec" / rel_cur / fn, "--strip-all")

    # 2. /lib (deduplicate versioned symlinks: install each shared library once under its DT_SONAME)
    by_real: dict[Path, list[str]] = {}
    for lib_dir in (staging / "lib", staging / "usr" / "lib"):
        if lib_dir.is_dir():
            for item in sorted(lib_dir.iterdir()):
                if item.is_dir() and not item.is_symlink():
                    continue
                if ".so." in item.name:
                    real = item.resolve()
                    if real.is_file():
                        by_real.setdefault(real, []).append(item.name)
    for real, names in by_real.items():
        chosen = min(names, key=len)
        if _is_elf(real):
            out = subprocess.check_output([readelf_bin, "-d", str(real)], text=True, errors="replace")
            m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", out)
            if m:
                chosen = m.group(1)
        copy_item(real, pkg_root / "lib" / chosen, "--strip-unneeded")

    # 2b. GIO loadable modules (/lib/gio/modules/*.so)
    for gio_mod_dir in (staging / "lib" / "gio" / "modules", staging / "usr" / "lib" / "gio" / "modules"):
        if gio_mod_dir.is_dir():
            for item in sorted(gio_mod_dir.iterdir()):
                if not item.is_dir() and (item.name.endswith(".so") or ".so." in item.name):
                    copy_item(item, pkg_root / "lib" / "gio" / "modules" / item.name, "--strip-unneeded")

    # 3. /usr/share (excluding docs/man/info/pkgconfig/dev-only dirs)
    share_dir = staging / "usr" / "share"
    skip_share_top = {
        "man", "doc", "info", "gtk-doc", "pkgconfig",
        "aclocal", "bash-completion", "gdb", "valgrind", "gettext", "locale",
    }
    if share_dir.is_dir():
        for root_str, dirs, files in os.walk(share_dir, followlinks=False):
            cur = Path(root_str)
            rel_cur = cur.relative_to(share_dir)
            if rel_cur == Path("."):
                dirs[:] = [d for d in dirs if d not in skip_share_top]
            elif rel_cur == Path("glib-2.0"):
                dirs[:] = [d for d in dirs if d not in {"codegen", "gdb", "valgrind"}]
            for fn in files:
                if rel_cur == Path("glib-2.0") / "schemas" and fn == "gschemas.compiled":
                    continue
                src_f = cur / fn
                dst_f = pkg_root / "usr" / "share" / rel_cur / fn
                copy_item(src_f, dst_f, None)
            for dn in list(dirs):
                src_d = cur / dn
                if src_d.is_symlink():
                    dst_d = pkg_root / "usr" / "share" / rel_cur / dn
                    copy_item(src_d, dst_d, None)

    # 4. /etc/conf.d
    conf_dir = staging / "etc" / "conf.d"
    if conf_dir.is_dir():
        for root_str, _, files in os.walk(conf_dir, followlinks=False):
            cur = Path(root_str)
            rel_cur = cur.relative_to(conf_dir)
            for fn in files:
                copy_item(cur / fn, pkg_root / "etc" / "conf.d" / rel_cur / fn, None)

    return sonames


def build_port(name: str, silt_source: Path, silt_build: Path, sdk: Path, repo_dir: Path) -> Path:
    recipe_dir = silt_source / "ports" / "recipes" / name
    recipe = json.loads((recipe_dir / "recipe.json").read_text(encoding="utf-8"))
    version = recipe["version"]
    release = int(recipe.get("release", 1))
    url = recipe["source_url"]
    expected_sha = recipe.get("sha256", "")
    filename = recipe.get("archive_name") or url.rsplit("/", 1)[-1]

    cache_dir = silt_source / "subprojects" / "packagecache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    archive = cache_dir / filename
    if not archive.exists():
        print(f"[{name}] Downloading {url}...")
        partial = archive.with_suffix(f"{archive.suffix}.part.{os.getpid()}")
        urllib.request.urlretrieve(url, partial)
        partial.replace(archive)

    actual_sha = hashlib.sha256(archive.read_bytes()).hexdigest()
    if expected_sha and actual_sha != expected_sha:
        raise ValueError(f"{name}: SHA-256 mismatch for {archive}: expected {expected_sha}, got {actual_sha}")

    work = silt_build / "ports-build" / name
    src_dir = work / "src"
    bld_dir = work / "build"
    stg_dir = work / "staging"
    pkg_dir = work / "pkg-root"

    for d in (bld_dir, stg_dir, pkg_dir):
        if d.exists():
            shutil.rmtree(d)
    _extract_archive(archive, src_dir)

    patches_dir = recipe_dir / "patches"
    if patches_dir.is_dir():
        for p in sorted(patches_dir.glob("*.patch")):
            subprocess.run(["patch", "--batch", "--fuzz=0", "-p1", "-i", str(p)], cwd=src_dir, check=True)

    env = os.environ.copy()
    env["PATH"] = f"{sdk / 'bin'}:/usr/bin:/bin"
    env["DESTDIR"] = str(stg_dir)

    bs = recipe["build_system"]
    if bs != "meson":
        env["PKG_CONFIG_DIR"] = ""
        env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
        env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)
    cfg_args = list(recipe.get("configure_args", []))

    print(f"[{name}] Configuring ({bs})...")
    if bs == "cmake":
        subprocess.run(
            [
                "cmake",
                "-S", str(src_dir),
                "-B", str(bld_dir),
                "-G", "Ninja",
                f"-DCMAKE_TOOLCHAIN_FILE={sdk / 'toolchain.cmake'}",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DBUILD_SHARED_LIBS=ON",
                *cfg_args,
            ],
            env=env,
            check=True,
        )
        print(f"[{name}] Building...")
        subprocess.run(["cmake", "--build", str(bld_dir)], env=env, check=True)
        subprocess.run(["cmake", "--install", str(bld_dir)], env=env, check=True)
    elif bs == "meson":
        subprocess.run(
            [
                "meson",
                "setup",
                str(bld_dir),
                str(src_dir),
                "--cross-file", str(sdk / "meson-cross.ini"),
                "--prefix=/usr",
                "--libdir=/lib",
                "--bindir=/bin",
                "--datadir=/usr/share",
                "--sysconfdir=/etc/conf.d",
                "--buildtype=release",
                "--wrap-mode=nodownload",
                *cfg_args,
            ],
            env=env,
            check=True,
        )
        print(f"[{name}] Building...")
        subprocess.run(["ninja", "-C", str(bld_dir)], env=env, check=True)
        subprocess.run(["ninja", "-C", str(bld_dir), "install"], env=env, check=True)
    else:
        raise ValueError(f"unsupported build_system: {bs}")

    # Merge dev headers, .pc files, and shared libs into SDK for downstream ports
    with _flock(silt_build / ".sdk.lock"):
        _merge_tree(stg_dir, sdk)

    # Package runtime files as .spkg
    exclude_paths = set(recipe.get("exclude_paths", []))
    sonames = _stage_runtime_pkg(stg_dir, pkg_dir, sdk, exclude_paths)
    for rel_path, content in recipe.get("extra_files", {}).items():
        dst = pkg_dir / rel_path
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text(content, encoding="utf-8")
    if recipe.get("update_icon_cache"):
        icons_root = pkg_dir / "usr" / "share" / "icons"
        if icons_root.is_dir():
            for theme_dir in sorted(icons_root.iterdir()):
                if (theme_dir / "index.theme").is_file():
                    subprocess.run(["gtk4-update-icon-cache", "-f", str(theme_dir)], check=True)
                    cache_file = theme_dir / "icon-theme.cache"
                    if not cache_file.is_file() or cache_file.stat().st_size < 16:
                        raise RuntimeError(f"gtk4-update-icon-cache did not produce {cache_file}")
    if recipe.get("update_mime_database"):
        mime_root = pkg_dir / "usr" / "share" / "mime"
        if mime_root.is_dir():
            subprocess.run(["update-mime-database", str(mime_root)], check=True)
            mime_cache = mime_root / "mime.cache"
            if not mime_cache.is_file() or mime_cache.stat().st_size < 16:
                raise RuntimeError(f"update-mime-database did not produce {mime_cache}")
    provides = list(dict.fromkeys([name, *recipe.get("provides", []), *sonames]))
    manifest = {
        "name": name,
        "version": version,
        "release": release,
        "arch": "aarch64",
        "summary": recipe.get("summary", f"{name} for Silt OS"),
        "license": recipe.get("license", "MIT"),
        "provides": provides,
        "requires": list(recipe.get("requires", ["silt-musl"])),
        "conflicts": list(recipe.get("conflicts", [])),
    }
    if "config_files" in recipe:
        manifest["config_files"] = list(recipe["config_files"])

    manifest_path = work / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    repo_dir.mkdir(parents=True, exist_ok=True)
    out_spkg = repo_dir / f"{name}-{version}-{release}.spkg"
    subprocess.run(
        [
            sys.executable,
            str(silt_source / "tools" / "mkpkg.py"),
            "build",
            "--manifest", str(manifest_path),
            "--root", str(pkg_dir),
            "--key", str(silt_source / "tests" / "pkg" / "dev-signing-key.pem"),
            "--out", str(out_spkg),
        ],
        check=True,
    )
    print(f"[{name}] Packaged {out_spkg.name} (provides: {', '.join(provides)})")
    return out_spkg


@contextmanager
def _flock(lock_path: Path):
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    with lock_path.open("w", encoding="utf-8") as lock_f:
        fcntl.flock(lock_f.fileno(), fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lock_f.fileno(), fcntl.LOCK_UN)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("ports", nargs="*", help="Port names to build")
    ap.add_argument("--all", action="store_true", help="Build all recipes under ports/recipes/")
    ap.add_argument("--skip-sdk-stage", action="store_true", help="Reuse already-staged build/sdk/")
    ap.add_argument("--no-deps", action="store_true", help="Build only the requested port(s), assuming deps are already in build/sdk/")
    ap.add_argument("--silt-source", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--silt-build", type=Path, default=None)
    ap.add_argument("--repo-dir", type=Path, default=None)
    args = ap.parse_args()

    silt_source = args.silt_source
    silt_build = args.silt_build or (silt_source / "build")
    recipes_dir = silt_source / "ports" / "recipes"
    repo_dir = args.repo_dir or (silt_build / "ports-repo")

    requested = sorted(p.name for p in recipes_dir.iterdir() if (p / "recipe.json").is_file()) if args.all else args.ports
    if not requested:
        ap.error("specify at least one port name or --all")

    sdk = silt_build / "sdk"
    if not args.skip_sdk_stage or not (sdk / "meson-cross.ini").is_file():
        with _flock(silt_build / ".sdk.lock"):
            sdk = stage_sdk(silt_source, silt_build)

    order = list(requested) if args.no_deps else _resolve_order(recipes_dir, requested)
    for name in order:
        build_port(name, silt_source, silt_build, sdk, repo_dir)

    with _flock(repo_dir / ".repo.lock"):
        subprocess.run(
            [
                sys.executable,
                str(silt_source / "tools" / "mkpkg.py"),
                "repo",
                "--dir", str(repo_dir),
                "--key", str(silt_source / "tests" / "pkg" / "dev-signing-key.pem"),
            ],
            check=True,
        )
    print(f"Updated signed repo index at {repo_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
