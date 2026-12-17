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


def _extract_archive(archive: Path, dst_src: Path, subpaths: list[str] | None = None) -> None:
    if dst_src.exists():
        shutil.rmtree(dst_src)
    dst_src.mkdir(parents=True, exist_ok=True)
    if archive.suffix.lower() in (".ttf", ".otf"):
        shutil.copy2(archive, dst_src / archive.name)
        return
    with tempfile.TemporaryDirectory(dir=dst_src.parent, prefix=".extract-") as tmp:
        cmd = ["tar", "-xf", str(archive), "-C", tmp]
        if subpaths:
            top = subprocess.check_output(
                ["tar", "-tf", str(archive)], text=True
            ).splitlines()[0].split("/", 1)[0]
            cmd.extend(f"{top}/{sp}" for sp in subpaths)
        subprocess.run(cmd, check=True)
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
    preserve_symlinks: bool = False,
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
        if preserve_symlinks and src.is_symlink():
            dst.parent.mkdir(parents=True, exist_ok=True)
            if dst.exists() or dst.is_symlink():
                dst.unlink()
            os.symlink(os.readlink(src), dst)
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
                if ".so." in item.name or item.name.endswith(".so"):
                    real = item.resolve()
                    if real.is_file():
                        by_real.setdefault(real, []).append(item.name)
    for real, names in by_real.items():
        # Skip unversioned dev symlinks when a versioned .so.N name exists
        versioned = [n for n in names if ".so." in n]
        chosen = min(versioned, key=len) if versioned else min(names, key=len)
        if _is_elf(real):
            out = subprocess.check_output([readelf_bin, "-d", str(real)], text=True, errors="replace")
            m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", out)
            if m:
                chosen = m.group(1)
            elif not versioned:
                # Non-SONAME unversioned .so without versioned alias is likely a dev/plugin symlink; skip
                continue
        copy_item(real, pkg_root / "lib" / chosen, "--strip-unneeded")

    # 2b. Loadable runtime modules (/lib/gio/modules/*.so, /lib/dri/*.so, /lib/gbm/*.so, /lib/mutter-51/..., /lib/pulseaudio/..., /lib/pulseaudio/modules/*.so, /lib/gnome-shell/..., /lib/gnome-settings-daemon-51/...)
    for mod_sub in (("gio", "modules"), ("dri",), ("gbm",), ("mutter-51",), ("mutter-51", "plugins"), ("pulseaudio",), ("pulseaudio", "modules"), ("pulse-17.0", "modules"), ("gnome-shell",), ("gnome-settings-daemon-51",)):
        for base_lib in (staging / "lib", staging / "usr" / "lib"):
            mod_dir = base_lib.joinpath(*mod_sub)
            if mod_dir.is_dir():
                if mod_sub in (("dri",), ("pulseaudio", "modules"), ("pulse-17.0", "modules")):
                    for item in sorted(mod_dir.iterdir()):
                        if not item.is_dir() and (item.name.endswith(".so") or ".so." in item.name):
                            real = item.resolve()
                            if real.is_file():
                                copy_item(real, pkg_root.joinpath("lib", *mod_sub, item.name), "--strip-unneeded")
                    continue
                mod_seen: dict[Path, list[str]] = {}
                for item in sorted(mod_dir.iterdir()):
                    if not item.is_dir() and (item.name.endswith(".so") or ".so." in item.name):
                        real = item.resolve()
                        if real.is_file():
                            mod_seen.setdefault(real, []).append(item.name)
                for real, names in mod_seen.items():
                    versioned = [n for n in names if ".so." in n]
                    chosen = min(versioned, key=len) if versioned else min(names, key=len)
                    if _is_elf(real):
                        out = subprocess.check_output([readelf_bin, "-d", str(real)], text=True, errors="replace")
                        m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", out)
                        if m:
                            chosen = m.group(1)
                    copy_item(real, pkg_root.joinpath("lib", *mod_sub, chosen), "--strip-unneeded")

    # 2c. GObject Introspection typelibs (/lib/girepository-1.0/*.typelib, /lib/gjs/girepository-1.0/*.typelib, /lib/mutter-51/*.typelib, /lib/gnome-shell/*.typelib)
    for tl_sub in (("girepository-1.0",), ("gjs", "girepository-1.0"), ("mutter-51",), ("gnome-shell",), ("gnome-shell", "girepository-1.0")):
        for base_lib in (staging / "lib", staging / "usr" / "lib"):
            tl_dir = base_lib.joinpath(*tl_sub)
            if tl_dir.is_dir():
                for item in sorted(tl_dir.iterdir()):
                    if not item.is_dir() and item.name.endswith(".typelib"):
                        copy_item(item, pkg_root.joinpath("lib", *tl_sub, item.name), None)

    # 2d. gweather-locations runtime database (/lib/gweather-locations/Locations.bin)
    for base_lib in (staging / "lib", staging / "usr" / "lib"):
        gw_dir = base_lib / "gweather-locations"
        if gw_dir.is_dir():
            for item in sorted(gw_dir.iterdir()):
                if not item.is_dir():
                    copy_item(item, pkg_root / "lib" / "gweather-locations" / item.name, None)

    # 2e. Papers document backends (/lib/papers/<abi>/backends/*.so + *.papers-backend)
    for base_lib in (staging / "lib", staging / "usr" / "lib"):
        pps_dir = base_lib / "papers"
        if pps_dir.is_dir():
            for item in sorted(pps_dir.rglob("*")):
                if item.is_file() or item.is_symlink():
                    rel = item.relative_to(base_lib)
                    strip_flag = "--strip-unneeded" if (item.name.endswith(".so") or ".so." in item.name) else None
                    copy_item(item, pkg_root / "lib" / rel, strip_flag)

    # 2f. Clang resource dir (/lib/clang/...)
    for base_lib in (staging / "lib", staging / "usr" / "lib"):
        clang_dir = base_lib / "clang"
        if clang_dir.is_dir():
            for item in sorted(clang_dir.rglob("*")):
                if item.is_file() or item.is_symlink():
                    rel = item.relative_to(base_lib)
                    copy_item(item, pkg_root / "lib" / rel, None)

    # 2g. Firefox runtime tree (/lib/firefox/...)
    for base_lib in (staging / "lib", staging / "usr" / "lib"):
        ff_dir = base_lib / "firefox"
        if ff_dir.is_dir():
            for item in sorted(ff_dir.rglob("*")):
                if item.is_file() or item.is_symlink():
                    rel = item.relative_to(base_lib)
                    dst_item = pkg_root / "lib" / rel
                    if item.is_symlink() and not item.is_dir():
                        target = os.readlink(item)
                        if not os.path.isabs(target):
                            dst_item.parent.mkdir(parents=True, exist_ok=True)
                            if dst_item.exists() or dst_item.is_symlink():
                                dst_item.unlink()
                            os.symlink(target, dst_item)
                            continue
                    strip_flag = None
                    if _is_elf(item):
                        if item.name.endswith(".so") or ".so." in item.name:
                            strip_flag = "--strip-unneeded"
                        else:
                            strip_flag = "--strip-all"
                    copy_item(item, dst_item, strip_flag)

    # 3. /usr/share (excluding docs/man/info/pkgconfig/dev-only dirs)
    share_dir = staging / "usr" / "share"
    skip_share_top = {
        "man", "doc", "info", "gtk-doc", "pkgconfig", "gir-1.0",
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
                if fn.endswith(".gir"):
                    continue
                src_f = cur / fn
                dst_f = pkg_root / "usr" / "share" / rel_cur / fn
                copy_item(src_f, dst_f, None)
            for dn in list(dirs):
                src_d = cur / dn
                if src_d.is_symlink():
                    dst_d = pkg_root / "usr" / "share" / rel_cur / dn
                    copy_item(src_d, dst_d, None)

    # 4. /etc/conf.d and /etc/pulse
    conf_dir = staging / "etc" / "conf.d"
    if conf_dir.is_dir():
        for root_str, _, files in os.walk(conf_dir, followlinks=False):
            cur = Path(root_str)
            rel_cur = cur.relative_to(conf_dir)
            for fn in files:
                copy_item(cur / fn, pkg_root / "etc" / "conf.d" / rel_cur / fn, None)
    pulse_etc = staging / "etc" / "pulse"
    if pulse_etc.is_dir():
        for root_str, _, files in os.walk(pulse_etc, followlinks=False):
            cur = Path(root_str)
            rel_cur = cur.relative_to(pulse_etc)
            for fn in files:
                copy_item(cur / fn, pkg_root / "etc" / "pulse" / rel_cur / fn, None)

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
        try:
            urllib.request.urlretrieve(url, partial)
        except Exception:
            subprocess.run(["curl", "-4", "-fsSL", "--retry", "3", "--retry-all-errors", "-o", str(partial), url], check=True)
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
    _extract_archive(archive, src_dir, recipe.get("extract_subpaths"))

    for extra in recipe.get("extra_sources", []):
        ex_url = extra["url"]
        ex_sha = extra.get("sha256", "")
        ex_name = extra.get("archive_name") or ex_url.rsplit("/", 1)[-1]
        ex_arch = cache_dir / ex_name
        if not ex_arch.exists():
            print(f"[{name}] Downloading {ex_url}...")
            part = ex_arch.with_suffix(f"{ex_arch.suffix}.part.{os.getpid()}")
            try:
                urllib.request.urlretrieve(ex_url, part)
            except Exception:
                subprocess.run(["curl", "-4", "-fsSL", "--retry", "3", "--retry-all-errors", "-o", str(part), ex_url], check=True)
            part.replace(ex_arch)
        ex_actual = hashlib.sha256(ex_arch.read_bytes()).hexdigest()
        if ex_sha and ex_actual != ex_sha:
            raise ValueError(f"{name}: SHA-256 mismatch for {ex_arch}: expected {ex_sha}, got {ex_actual}")
        _extract_archive(ex_arch, src_dir / extra["dest"])

    patches_dir = recipe_dir / "patches"
    if patches_dir.is_dir():
        for p in sorted(patches_dir.glob("*.patch")):
            subprocess.run(["patch", "--batch", "--fuzz=0", "-p1", "-i", str(p)], cwd=src_dir, check=True)

    env = os.environ.copy()
    env["PATH"] = f"{sdk / 'bin'}:/usr/bin:/bin"
    pylib = sdk / "pylib"
    if pylib.is_dir():
        prev_pp = env.get("PYTHONPATH", "")
        env["PYTHONPATH"] = f"{pylib}:{prev_pp}" if prev_pp else str(pylib)
    env["DESTDIR"] = str(stg_dir)
    for ek, ev in recipe.get("extra_env", {}).items():
        env[ek] = str(ev)

    bs = recipe["build_system"]
    if bs != "meson":
        env["PKG_CONFIG_DIR"] = ""
        env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
        env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)
    cfg_args = list(recipe.get("configure_args", []))
    cfg_src_dir = src_dir / recipe["source_subdir"] if recipe.get("source_subdir") else src_dir

    print(f"[{name}] Configuring ({bs})...")
    if bs == "cmake":
        subprocess.run(
            [
                "cmake",
                "-S", str(cfg_src_dir),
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
                str(cfg_src_dir),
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
    elif bs == "script":
        script_path = recipe_dir / recipe.get("build_script", "build.py")
        if not script_path.is_file():
            raise FileNotFoundError(f"{name}: missing build_script {script_path}")
        env["SILT_SOURCE"] = str(silt_source)
        env["SILT_BUILD"] = str(silt_build)
        env["SILT_SDK"] = str(sdk)
        env["SILT_RECIPE_DIR"] = str(recipe_dir)
        env["SILT_SRC_DIR"] = str(cfg_src_dir)
        env["SILT_BLD_DIR"] = str(bld_dir)
        env["SILT_STAGING"] = str(stg_dir)
        env["SILT_PORT_NAME"] = name
        env["SILT_PORT_VERSION"] = version
        bld_dir.mkdir(parents=True, exist_ok=True)
        stg_dir.mkdir(parents=True, exist_ok=True)
        cmd = [sys.executable, str(script_path)] if script_path.suffix == ".py" else ["bash", str(script_path)]
        subprocess.run(cmd, cwd=cfg_src_dir, env=env, check=True)
    else:
        raise ValueError(f"unsupported build_system: {bs}")

    if recipe.get("gir_sources"):
        import silt_gir
        silt_gir.process_recipe_girs(recipe, silt_build, sdk, stg_dir)

    # Merge dev headers, .pc files, and shared libs into SDK for downstream ports
    if not recipe.get("skip_sdk_merge", False):
        with _flock(silt_build / ".sdk.lock"):
            _merge_tree(stg_dir, sdk)

    # Package runtime files as .spkg
    exclude_paths = set(recipe.get("exclude_paths", []))
    sonames = _stage_runtime_pkg(
        stg_dir,
        pkg_dir,
        sdk,
        exclude_paths,
        preserve_symlinks=bool(recipe.get("preserve_symlinks", False)),
    )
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
    for old_spkg in repo_dir.glob(f"{name}-*.spkg"):
        if re.match(rf"^{re.escape(name)}-[0-9]", old_spkg.name):
            old_spkg.unlink()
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
