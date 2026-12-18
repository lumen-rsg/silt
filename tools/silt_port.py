#!/usr/bin/env python3
"""Cross-compile Silt OS ports via build/sdk/ and package them as signed .spkg repos."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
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
import time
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

    # 1. /bin and /sbin
    for bin_dir in (staging / "bin", staging / "usr" / "bin", staging / "sbin", staging / "usr" / "sbin"):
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


def _expand_tokens(value: str, tokens: dict[str, str]) -> str:
    out = str(value)
    for k, v in tokens.items():
        out = out.replace(f"{{{k}}}", v)
    return out


def _fix_config_sub(src_dir: Path) -> None:
    for cfg_sub in src_dir.rglob("config.sub"):
        if cfg_sub.is_symlink() or not cfg_sub.is_file():
            continue
        probe = subprocess.run(
            ["sh", str(cfg_sub), "aarch64-unknown-linux-musl"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if probe.returncode == 0:
            continue
        orig = cfg_sub.with_name("config.sub.orig")
        if not orig.exists():
            cfg_sub.rename(orig)
        cfg_sub.write_text(
            "#!/bin/sh\n"
            'case "$1" in\n'
            '  aarch64*linux-musl*) echo "aarch64-unknown-linux-musl"; exit 0 ;;\n'
            '  x86_64*linux-gnu*) echo "x86_64-pc-linux-gnu"; exit 0 ;;\n'
            'esac\n'
            'exec "$(dirname "$0")/config.sub.orig" "$@"\n',
            encoding="utf-8",
        )
        cfg_sub.chmod(0o755)


def _touch_autotools_timestamps(src_dir: Path) -> None:
    # Keep touched timestamps strictly monotonic yet safely in the past so AM_SANITY_CHECK
    # does not think newly created configure files are older than distributed files.
    base = time.time() - 60.0
    groups = [
        ("configure.ac", "configure.in"),
        ("aclocal.m4",),
        ("configure",),
        ("config.h.in", "stamp-h.in"),
        ("Makefile.in",),
    ]
    for offset, names in enumerate(groups, start=1):
        ts = base + (offset * 2.0)
        for name in names:
            for p in src_dir.rglob(name):
                if p.is_file() and not p.is_symlink():
                    try:
                        os.utime(p, (ts, ts))
                    except OSError:
                        pass


def _infer_elf_requires(
    pkg_dir: Path,
    self_name: str,
    self_sonames: list[str],
    explicit_requires: list[str],
    silt_source: Path,
    silt_build: Path,
    sdk: Path,
    repo_dir: Path,
) -> list[str]:
    soname_map: dict[str, str] = {}

    base_path = silt_source / "rootfs" / "etc" / "pkg" / "base-packages.json"
    if base_path.is_file():
        base_data = json.loads(base_path.read_text(encoding="utf-8"))
        for entry in base_data.get("packages", []):
            pname = entry.get("name", "")
            for prov in entry.get("provides", []):
                if pname and prov:
                    soname_map[prov] = pname

    idx_path = repo_dir / "index.json"
    if idx_path.is_file():
        try:
            idx_data = json.loads(idx_path.read_text(encoding="utf-8"))
            for entry in idx_data.get("packages", []):
                pname = entry.get("name", "")
                for prov in entry.get("provides", []):
                    if pname and prov:
                        soname_map[prov] = pname
        except (OSError, json.JSONDecodeError):
            pass

    ports_build = silt_build / "ports-build"
    if ports_build.is_dir():
        for mf in sorted(ports_build.glob("*/manifest.json")):
            try:
                m = json.loads(mf.read_text(encoding="utf-8"))
                pname = m.get("name", "")
                for prov in m.get("provides", []):
                    if pname and prov:
                        soname_map[prov] = pname
            except (OSError, json.JSONDecodeError):
                pass

    local_libs = set(self_sonames)
    lib_dir = pkg_dir / "lib"
    if lib_dir.is_dir():
        for item in lib_dir.rglob("*"):
            if item.is_file() or item.is_symlink():
                local_libs.add(item.name)

    readelf_bin = str(sdk / "bin" / "silt-readelf")
    needed: list[str] = []
    for path in sorted(pkg_dir.rglob("*")):
        if not _is_elf(path):
            continue
        out = subprocess.check_output([readelf_bin, "-d", str(path)], text=True, errors="replace")
        for m in re.finditer(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", out):
            so = m.group(1)
            if so not in needed:
                needed.append(so)

    inferred = list(explicit_requires)
    seen = set(inferred)
    unknown: list[str] = []
    for so in needed:
        if so in local_libs:
            continue
        provider = soname_map.get(so)
        if not provider:
            unknown.append(so)
            continue
        if provider == self_name:
            continue
        if provider not in seen:
            seen.add(provider)
            inferred.append(provider)

    if unknown:
        raise RuntimeError(
            f"{self_name}: unresolved DT_NEEDED library SONAME(s) not provided by any package: {', '.join(unknown)}"
        )
    return inferred


def _compute_recipe_stamps(recipes_dir: Path, names: list[str]) -> dict[str, str]:
    stamps: dict[str, str] = {}
    visiting: set[str] = set()

    def visit(name: str) -> str:
        if name in stamps:
            return stamps[name]
        if name in visiting:
            raise RuntimeError(f"dependency cycle involving {name}")
        rdir = recipes_dir / name
        rp = rdir / "recipe.json"
        if not rp.is_file():
            return ""
        visiting.add(name)
        meta = json.loads(rp.read_text(encoding="utf-8"))
        h = hashlib.sha256()
        h.update(b"recipe.json\0")
        h.update(rp.read_bytes())
        patches_dir = rdir / "patches"
        if patches_dir.is_dir():
            for p in sorted(patches_dir.glob("*.patch")):
                h.update(f"patch:{p.name}\0".encode("utf-8"))
                h.update(p.read_bytes())
        script_name = meta.get("build_script", "build.py")
        extra_files = set()
        if (rdir / script_name).is_file():
            extra_files.add(rdir / script_name)
        for p in sorted(rdir.glob("*.py")) + sorted(rdir.glob("*.sh")):
            extra_files.add(p)
        for ef in sorted(extra_files):
            h.update(f"script:{ef.name}\0".encode("utf-8"))
            h.update(ef.read_bytes())
        for dep in sorted(meta.get("depends", [])):
            dep_stamp = visit(dep)
            h.update(f"dep:{dep}={dep_stamp}\0".encode("utf-8"))
        visiting.remove(name)
        stamps[name] = h.hexdigest()
        return stamps[name]

    for n in names:
        visit(n)
    return stamps


def _is_up_to_date(name: str, stamp: str, recipes_dir: Path, silt_build: Path, repo_dir: Path) -> bool:
    work = silt_build / "ports-build" / name
    stamp_file = work / ".build-stamp.json"
    if stamp_file.is_file():
        try:
            data = json.loads(stamp_file.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            return False
        if data.get("stamp") != stamp:
            return False
        spkg = data.get("spkg", "")
        return bool(spkg and (repo_dir / spkg).is_file())

    rdir = recipes_dir / name
    rp = rdir / "recipe.json"
    manifest_file = work / "manifest.json"
    if not rp.is_file() or not manifest_file.is_file():
        return False
    try:
        meta = json.loads(rp.read_text(encoding="utf-8"))
        manifest = json.loads(manifest_file.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False
    spkg_name = f"{name}-{meta['version']}-{int(meta.get('release', 1))}.spkg"
    spkg_path = repo_dir / spkg_name
    if not spkg_path.is_file():
        return False
    if (
        str(manifest.get("version")) != str(meta["version"])
        or int(manifest.get("release", 1)) != int(meta.get("release", 1))
    ):
        return False

    spkg_mtime = spkg_path.stat().st_mtime
    recipe_inputs = [rp]
    patches_dir = rdir / "patches"
    if patches_dir.is_dir():
        recipe_inputs.extend(patches_dir.glob("*.patch"))
    recipe_inputs.extend(rdir.glob("*.py"))
    recipe_inputs.extend(rdir.glob("*.sh"))
    for inp in recipe_inputs:
        if inp.is_file() and inp.stat().st_mtime > spkg_mtime:
            return False

    stamp_file.write_text(
        json.dumps({"name": name, "stamp": stamp, "spkg": spkg_name}, indent=2) + "\n",
        encoding="utf-8",
    )
    return True


def _find_changed_recipes(silt_source: Path, recipes_dir: Path, base_ref: str) -> list[str]:
    changed: set[str] = set()
    for cmd in (
        ["git", "-C", str(silt_source), "diff", "--name-only", base_ref, "--", "ports/recipes"],
        ["git", "-C", str(silt_source), "status", "--porcelain", "--", "ports/recipes"],
    ):
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if proc.returncode != 0:
            continue
        for raw_line in proc.stdout.splitlines():
            line = raw_line.strip()
            if not line:
                continue
            if "status" in cmd:
                line = raw_line[3:].strip()
                if " -> " in line:
                    line = line.split(" -> ", 1)[1].strip()
            parts = Path(line).parts
            if len(parts) >= 3 and parts[0] == "ports" and parts[1] == "recipes":
                rname = parts[2]
                if (recipes_dir / rname / "recipe.json").is_file():
                    changed.add(rname)

    if not changed:
        return []

    rev_deps: dict[str, set[str]] = {}
    for rdir in sorted(recipes_dir.iterdir()):
        rp = rdir / "recipe.json"
        if not rp.is_file():
            continue
        meta = json.loads(rp.read_text(encoding="utf-8"))
        for dep in meta.get("depends", []):
            rev_deps.setdefault(dep, set()).add(rdir.name)

    queue = sorted(changed)
    seen = set(changed)
    while queue:
        cur = queue.pop(0)
        for rdep in sorted(rev_deps.get(cur, set())):
            if rdep not in seen:
                seen.add(rdep)
                queue.append(rdep)
    return sorted(seen)


def build_port(
    name: str,
    silt_source: Path,
    silt_build: Path,
    sdk: Path,
    repo_dir: Path,
    stamp: str | None = None,
) -> Path:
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
    cargo_bin = Path.home() / ".cargo" / "bin"
    env["PATH"] = f"{sdk / 'bin'}:{cargo_bin}:/usr/bin:/bin"
    pylib = sdk / "pylib"
    if pylib.is_dir():
        prev_pp = env.get("PYTHONPATH", "")
        env["PYTHONPATH"] = f"{pylib}:{prev_pp}" if prev_pp else str(pylib)
    env["DESTDIR"] = str(stg_dir)

    bs = recipe["build_system"]
    cfg_args = list(recipe.get("configure_args", []))
    cfg_src_dir = src_dir / recipe["source_subdir"] if recipe.get("source_subdir") else src_dir

    default_cflags = str(recipe.get("cflags", env.get("CFLAGS", "-O2")))
    default_cppflags = (f"-I{sdk / 'usr' / 'include'} " + str(recipe.get("cppflags", env.get("CPPFLAGS", "")))).strip()
    default_ldflags = (f"-L{sdk / 'lib'} " + str(recipe.get("ldflags", env.get("LDFLAGS", "")))).strip()
    tokens = {
        "CC": str(sdk / "bin" / "silt-cc"),
        "CXX": str(sdk / "bin" / "silt-c++"),
        "AR": str(sdk / "bin" / "silt-ar"),
        "RANLIB": str(sdk / "bin" / "silt-ranlib"),
        "NM": str(sdk / "bin" / "silt-nm"),
        "STRIP": str(sdk / "bin" / "silt-strip"),
        "SDK": str(sdk),
        "SRC": str(cfg_src_dir),
        "BLD": str(bld_dir),
        "STAGING": str(stg_dir),
        "CFLAGS": default_cflags,
        "CPPFLAGS": default_cppflags,
        "LDFLAGS": default_ldflags,
    }

    if bs != "meson":
        env["PKG_CONFIG"] = str(sdk / "bin" / "silt-pkg-config")
        env["PKG_CONFIG_DIR"] = ""
        env["PKG_CONFIG_LIBDIR"] = f"{sdk / 'lib' / 'pkgconfig'}:{sdk / 'usr' / 'share' / 'pkgconfig'}"
        env["PKG_CONFIG_SYSROOT_DIR"] = str(sdk)

    if bs in ("autotools", "make"):
        env["CC"] = tokens["CC"]
        env["CXX"] = tokens["CXX"]
        env["AR"] = tokens["AR"]
        env["RANLIB"] = tokens["RANLIB"]
        env["NM"] = tokens["NM"]
        env["STRIP"] = tokens["STRIP"]
        env["CFLAGS"] = default_cflags
        env["CXXFLAGS"] = default_cflags
        env["CPPFLAGS"] = default_cppflags
        env["LDFLAGS"] = default_ldflags
        env["AUTOCONF"] = ":"
        env["AUTOMAKE"] = ":"
        env["ACLOCAL"] = ":"
        env["AUTOHEADER"] = ":"
        env["MAKEINFO"] = "true"

    for ek, ev in recipe.get("extra_env", {}).items():
        env[ek] = _expand_tokens(str(ev), tokens)

    cfg_args = [_expand_tokens(a, tokens) for a in cfg_args]
    build_args = [_expand_tokens(a, tokens) for a in recipe.get("build_args", [])]
    install_args = [_expand_tokens(a, tokens) for a in recipe.get("install_args", [])]
    jobs = str(recipe.get("jobs") or os.cpu_count() or 4)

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
                "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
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
    elif bs == "autotools":
        _fix_config_sub(src_dir)
        _touch_autotools_timestamps(src_dir)
        in_tree = bool(recipe.get("in_tree_build", False))
        auto_cwd = cfg_src_dir if in_tree else bld_dir
        bld_dir.mkdir(parents=True, exist_ok=True)
        stg_dir.mkdir(parents=True, exist_ok=True)
        configure_script = recipe.get("configure_script", "configure")
        configure_cmd = [
            str(cfg_src_dir / configure_script),
            "--host=aarch64-unknown-linux-musl",
            "--build=x86_64-pc-linux-gnu",
            "--prefix=/usr",
            "--bindir=/bin",
            "--sbindir=/bin",
            "--libdir=/lib",
            "--libexecdir=/usr/libexec",
            "--datadir=/usr/share",
            "--sysconfdir=/etc/conf.d",
            *cfg_args,
        ]
        subprocess.run(configure_cmd, cwd=auto_cwd, env=env, check=True)
        print(f"[{name}] Building...")
        subprocess.run(["make", f"-j{jobs}", *build_args], cwd=auto_cwd, env=env, check=True)
        subprocess.run(
            ["make", *(install_args or ["install"]), f"DESTDIR={stg_dir}"],
            cwd=auto_cwd,
            env=env,
            check=True,
        )
    elif bs == "cargo":
        bld_dir.mkdir(parents=True, exist_ok=True)
        stg_dir.mkdir(parents=True, exist_ok=True)
        cargo_target_dir = bld_dir / "cargo-target"
        cargo_target_dir.mkdir(parents=True, exist_ok=True)
        rust_linker = bld_dir / "rust-linker"
        rust_linker.write_text(
            f"#!/usr/bin/env python3\n"
            f"import os, sys\n"
            f"silt_cc = {str(sdk / 'bin' / 'silt-cc')!r}\n"
            f"args = [a for a in sys.argv[1:] if a != '-lgcc_s']\n"
            f"os.execv(silt_cc, [silt_cc] + args)\n",
            encoding="utf-8",
        )
        rust_linker.chmod(0o755)
        env["CARGO_TARGET_DIR"] = str(cargo_target_dir)
        env["CARGO_PROFILE_RELEASE_LTO"] = str(recipe.get("cargo_lto", "false"))
        env["CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER"] = str(rust_linker)
        base_rustflags = f"--cfg=rustix_use_libc -C target-feature=-crt-static -L native={sdk / 'lib'}"
        extra_rustflags = recipe.get("rustflags", "")
        env["RUSTFLAGS"] = f"{base_rustflags} {extra_rustflags}".strip()
        env["PKG_CONFIG_ALLOW_CROSS"] = "1"
        env["CC_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-cc")
        env["CXX_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-c++")
        env["AR_aarch64_unknown_linux_musl"] = str(sdk / "bin" / "silt-ar")
        print(f"[{name}] Building...")
        subprocess.run(
            ["cargo", "build", "--release", "--target", "aarch64-unknown-linux-musl", *cfg_args],
            cwd=cfg_src_dir,
            env=env,
            check=True,
        )
        rel_dir = cargo_target_dir / "aarch64-unknown-linux-musl" / "release"
        bin_out = stg_dir / "bin"
        bin_out.mkdir(parents=True, exist_ok=True)
        cargo_bins = recipe.get("cargo_bins")
        if cargo_bins:
            for item in cargo_bins:
                if isinstance(item, dict):
                    src_bin = rel_dir / item["src"]
                    dst_bin = stg_dir / item["dst"].lstrip("/")
                else:
                    src_bin = rel_dir / str(item)
                    dst_bin = bin_out / str(item)
                if not src_bin.is_file():
                    raise FileNotFoundError(f"{name}: missing cargo binary {src_bin}")
                dst_bin.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src_bin, dst_bin)
                dst_bin.chmod(0o755)
        else:
            found_any = False
            for candidate in sorted(rel_dir.iterdir()):
                if candidate.is_file() and not candidate.is_symlink() and _is_elf(candidate):
                    if candidate.suffix in (".so", ".rlib", ".a", ".d"):
                        continue
                    dst_bin = bin_out / candidate.name
                    shutil.copy2(candidate, dst_bin)
                    dst_bin.chmod(0o755)
                    found_any = True
            if not found_any:
                raise RuntimeError(f"{name}: cargo build produced no executable ELFs in {rel_dir}")
    elif bs == "make":
        bld_dir.mkdir(parents=True, exist_ok=True)
        stg_dir.mkdir(parents=True, exist_ok=True)
        mf_flags = ["-f", recipe["makefile"]] if recipe.get("makefile") else []
        print(f"[{name}] Building...")
        subprocess.run(
            ["make", f"-j{jobs}", *mf_flags, *build_args],
            cwd=cfg_src_dir,
            env=env,
            check=True,
        )
        if not recipe.get("skip_make_install", False):
            make_inst = install_args or ["install", f"DESTDIR={stg_dir}", "PREFIX=/usr", "BINDIR=/bin"]
            subprocess.run(
                ["make", *mf_flags, *make_inst],
                cwd=cfg_src_dir,
                env=env,
                check=True,
            )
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

    for inst in recipe.get("install_files", []):
        src_rel = str(inst["src"])
        dst_rel = str(inst["dst"]).lstrip("/")
        src_cand = cfg_src_dir / src_rel
        if not src_cand.exists():
            src_cand = bld_dir / src_rel
        if not src_cand.exists():
            raise FileNotFoundError(f"{name}: missing install_files source {src_rel}")
        dst_cand = stg_dir / dst_rel
        dst_cand.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_cand, dst_cand)
        if "mode" in inst:
            dst_cand.chmod(int(str(inst["mode"]), 8))
        elif dst_rel.startswith("bin/"):
            dst_cand.chmod(0o755)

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
    explicit_requires = list(recipe.get("requires", ["silt-musl"]))
    with _flock(repo_dir / ".repo.lock"):
        if recipe.get("auto_requires", True) is not False:
            requires = _infer_elf_requires(
                pkg_dir,
                name,
                sonames,
                explicit_requires,
                silt_source,
                silt_build,
                sdk,
                repo_dir,
            )
        else:
            requires = explicit_requires

        manifest = {
            "name": name,
            "version": version,
            "release": release,
            "arch": "aarch64",
            "summary": recipe.get("summary", f"{name} for Silt OS"),
            "license": recipe.get("license", "MIT"),
            "provides": provides,
            "requires": requires,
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

    if stamp:
        (work / ".build-stamp.json").write_text(
            json.dumps({"name": name, "stamp": stamp, "spkg": out_spkg.name}, indent=2) + "\n",
            encoding="utf-8",
        )
    print(f"[{name}] Packaged {out_spkg.name} (provides: {', '.join(provides)}; requires: {', '.join(requires)})")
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


def _build_waves(recipes_dir: Path, order: list[str]) -> list[list[str]]:
    order_set = set(order)
    deps_map: dict[str, set[str]] = {}
    for name in order:
        meta = json.loads((recipes_dir / name / "recipe.json").read_text(encoding="utf-8"))
        deps_map[name] = {d for d in meta.get("depends", []) if d in order_set}
    remaining = list(order)
    done: set[str] = set()
    waves: list[list[str]] = []
    while remaining:
        wave = [n for n in remaining if deps_map[n].issubset(done)]
        if not wave:
            raise RuntimeError(f"dependency cycle in remaining ports: {remaining}")
        waves.append(wave)
        done.update(wave)
        remaining = [n for n in remaining if n not in done]
    return waves


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("ports", nargs="*", help="Port names to build")
    ap.add_argument("--all", action="store_true", help="Build all recipes under ports/recipes/")
    ap.add_argument("--changed", action="store_true", help="Build git-changed recipes and their reverse dependents")
    ap.add_argument("--base", default="HEAD", help="Git ref used with --changed (default: HEAD)")
    ap.add_argument("--if-needed", action="store_true", help="Skip requested ports whose build stamp and .spkg are up to date")
    ap.add_argument("--force", action="store_true", help="Rebuild all ports and dependencies even if up to date")
    ap.add_argument("--jobs", type=int, default=1, help="Parallel jobs across independent dependency waves")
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

    if args.all:
        requested = sorted(p.name for p in recipes_dir.iterdir() if (p / "recipe.json").is_file())
    elif args.changed:
        requested = _find_changed_recipes(silt_source, recipes_dir, args.base)
        if not requested:
            print("No changed recipes detected.")
            return 0
    else:
        requested = list(args.ports)

    if not requested:
        ap.error("specify at least one port name, --all, or --changed")

    sdk = silt_build / "sdk"
    if not args.skip_sdk_stage or not (sdk / "meson-cross.ini").is_file():
        with _flock(silt_build / ".sdk.lock"):
            sdk = stage_sdk(silt_source, silt_build)

    order = list(requested) if args.no_deps else _resolve_order(recipes_dir, requested)
    stamps = _compute_recipe_stamps(recipes_dir, order)
    requested_set = set(requested)

    to_build: list[str] = []
    for name in order:
        is_req = name in requested_set
        skip_allowed = args.if_needed if is_req else True
        if not args.force and skip_allowed and _is_up_to_date(name, stamps[name], recipes_dir, silt_build, repo_dir):
            print(f"[{name}] Up to date (stamp {stamps[name][:12]}), skipping.")
            continue
        to_build.append(name)

    if to_build:
        waves = [[n] for n in to_build] if args.jobs <= 1 else _build_waves(recipes_dir, to_build)
        for wave in waves:
            if args.jobs <= 1 or len(wave) == 1:
                for name in wave:
                    build_port(name, silt_source, silt_build, sdk, repo_dir, stamp=stamps.get(name))
            else:
                with ThreadPoolExecutor(max_workers=min(args.jobs, len(wave))) as pool:
                    futs = {
                        pool.submit(build_port, name, silt_source, silt_build, sdk, repo_dir, stamps.get(name)): name
                        for name in wave
                    }
                    for fut in as_completed(futs):
                        fut.result()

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
