#!/usr/bin/env python3
"""Automated recipe generator and Alpine aports importer for Silt OS ports."""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request


ALPINE_REPOS = ("main", "community", "testing")

ALPINE_TO_SILT_DEP = {
    "ncurses": "ncurses",
    "ncurses-dev": "ncurses",
    "ncurses-libs": "ncurses",
    "ncurses-terminfo": "ncurses",
    "ncurses-terminfo-base": "ncurses",
    "oniguruma": "oniguruma",
    "oniguruma-dev": "oniguruma",
    "libevent": "libevent",
    "libevent-dev": "libevent",
    "pcre2": "pcre2",
    "pcre2-dev": "pcre2",
    "nghttp2": "nghttp2",
    "nghttp2-dev": "nghttp2",
    "curl": "curl",
    "curl-dev": "curl",
    "expat": "expat",
    "expat-dev": "expat",
    "glib": "glib2",
    "glib-dev": "glib2",
    "libpng": "libpng",
    "libpng-dev": "libpng",
    "libjpeg-turbo": "libjpeg-turbo",
    "libjpeg-turbo-dev": "libjpeg-turbo",
    "libxml2": "libxml2",
    "libxml2-dev": "libxml2",
    "libyaml": "libyaml",
    "yaml-dev": "libyaml",
    "libarchive": "libarchive",
    "libarchive-dev": "libarchive",
    "icu": "icu",
    "icu-dev": "icu",
    "json-glib": "json-glib",
    "json-glib-dev": "json-glib",
    "graphene": "graphene",
    "graphene-dev": "graphene",
    "harfbuzz": "harfbuzz",
    "harfbuzz-dev": "harfbuzz",
    "freetype": "freetype",
    "freetype-dev": "freetype",
    "fontconfig": "fontconfig",
    "fontconfig-dev": "fontconfig",
    "cairo": "cairo",
    "cairo-dev": "cairo",
    "pango": "pango",
    "pango-dev": "pango",
    "gtk4.0": "gtk4",
    "gtk4.0-dev": "gtk4",
    "libadwaita": "libadwaita",
    "libadwaita-dev": "libadwaita",
    "libsoup3": "libsoup3",
    "libsoup3-dev": "libsoup3",
    "libvorbis": "libvorbis",
    "libvorbis-dev": "libvorbis",
    "libogg": "libogg",
    "libogg-dev": "libogg",
    "libsndfile": "libsndfile",
    "libsndfile-dev": "libsndfile",
    "lz4": "lz4",
    "lz4-dev": "lz4",
    "lcms2": "lcms2",
    "lcms2-dev": "lcms2",
    "libgcrypt": "libgcrypt",
    "libgcrypt-dev": "libgcrypt",
    "libgpg-error": "libgpg-error",
    "libgpg-error-dev": "libgpg-error",
    "libpsl": "libpsl",
    "libpsl-dev": "libpsl",
    "libsecret": "libsecret",
    "libsecret-dev": "libsecret",
    "librsvg": "librsvg",
    "librsvg-dev": "librsvg",
    "dav1d": "dav1d",
    "dav1d-dev": "dav1d",
    "ffmpeg": "ffmpeg",
    "ffmpeg-dev": "ffmpeg",
    "libdrm": "libdrm",
    "libdrm-dev": "libdrm",
    "libepoxy": "libepoxy",
    "libepoxy-dev": "libepoxy",
    "libevdev": "libevdev",
    "libevdev-dev": "libevdev",
    "libinput": "libinput",
    "libinput-dev": "libinput",
    "dbus": "dbus",
    "dbus-dev": "dbus",
    "polkit": "polkit",
    "polkit-dev": "polkit",
    "poppler": "poppler",
    "poppler-dev": "poppler",
    "mpfr": "mpfr",
    "mpfr-dev": "mpfr",
    "gmp": "gmp",
    "gmp-dev": "gmp",
    "mpc1": "mpc",
    "mpc1-dev": "mpc",
    "libucontext": "libucontext",
    "libucontext-dev": "libucontext",
}

ALPINE_BASE_REQUIRES = {
    "zlib": "silt-zlib",
    "zlib-dev": "silt-zlib",
    "openssl": "silt-libressl",
    "openssl-dev": "silt-libressl",
    "libressl-dev": "silt-libressl",
    "libretls-dev": "silt-libressl",
    "sqlite": "silt-sqlite3",
    "sqlite-dev": "silt-sqlite3",
    "libffi": "silt-libffi",
    "libffi-dev": "silt-libffi",
    "wayland-libs-client": "silt-wayland",
    "wayland-dev": "silt-wayland",
    "pixman-dev": "silt-wayland",
    "libxkbcommon-dev": "silt-wayland",
}

HOST_OR_IGNORED_DEPS = {
    "musl", "musl-dev", "linux-headers", "autoconf", "automake", "libtool",
    "m4", "cmake", "samurai", "ninja", "meson", "cargo", "cargo-auditable",
    "rust", "pkgconf", "pkgconfig", "pkg-config", "python3", "perl", "bison",
    "flex", "gawk", "gettext", "gettext-dev", "gettext-tiny-dev", "help2man",
    "texinfo", "mandoc", "asciidoc", "xmlto", "docbook-xsl", "gtk-doc",
    "gi-docgen", "scdoc", "doxygen", "itstool", "check", "cunit", "cmocka",
    "chrpath", "patchelf", "bash", "binutils", "gcc", "g++", "build-base",
    "make", "bsd-compat-headers", "file", "grep", "sed", "diffutils", "patch",
    "util-linux", "findutils", "coreutils", "git",
}


@dataclass
class ApkBuildData:
    repo: str
    alpine_name: str
    vars: dict[str, str] = field(default_factory=dict)
    build_body: str = ""
    prepare_body: str = ""
    package_body: str = ""
    raw_url: str = ""


def _http_get_text(url: str) -> str | None:
    proc = subprocess.run(
        ["curl", "-4", "-sSL", "--max-time", "20", "-w", "\n__HTTP_CODE__:%{http_code}", url],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    out = proc.stdout.decode("utf-8", errors="replace")
    marker = "\n__HTTP_CODE__:"
    if marker not in out:
        if proc.returncode != 0:
            raise RuntimeError(f"curl failed fetching {url}: {proc.stderr.decode('utf-8', 'replace')}")
        return out
    body, code_str = out.rsplit(marker, 1)
    code = int(code_str.strip() or "0")
    if code == 404:
        return None
    if code < 200 or code >= 300:
        raise RuntimeError(f"HTTP {code} fetching {url}")
    return body


def _download_file(url: str, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    partial = dst.with_suffix(f"{dst.suffix}.part.{os.getpid()}")
    subprocess.run(
        ["curl", "-4", "-fsSL", "--retry", "3", "--retry-all-errors", "-o", str(partial), url],
        check=True,
    )
    partial.replace(dst)


def _fetch_apkbuild(alpine_name: str, branch: str) -> ApkBuildData | None:
    for repo in ALPINE_REPOS:
        url = f"https://gitlab.alpinelinux.org/alpine/aports/-/raw/{branch}/{repo}/{alpine_name}/APKBUILD"
        text = _http_get_text(url)
        if text is not None:
            parsed = _parse_apkbuild(text)
            parsed.repo = repo
            parsed.alpine_name = alpine_name
            parsed.raw_url = url
            return parsed
    return None


def _strip_shell_comments(line: str) -> str:
    in_sq = False
    in_dq = False
    esc = False
    brace_depth = 0
    for idx, ch in enumerate(line):
        if esc:
            esc = False
            continue
        if ch == "\\" and not in_sq:
            esc = True
            continue
        if ch == "'" and not in_dq:
            in_sq = not in_sq
        elif ch == '"' and not in_sq:
            in_dq = not in_dq
        elif not in_sq and ch == "$" and idx + 1 < len(line) and line[idx + 1] == "{":
            brace_depth += 1
        elif not in_sq and ch == "}" and brace_depth > 0:
            brace_depth -= 1
        elif ch == "#" and not in_sq and not in_dq and brace_depth == 0:
            if idx == 0 or line[idx - 1].isspace():
                return line[:idx]
    return line


def _is_balanced_quotes(text: str) -> bool:
    in_sq = False
    in_dq = False
    esc = False
    for ch in text:
        if esc:
            esc = False
            continue
        if ch == "\\" and not in_sq:
            esc = True
            continue
        if ch == "'" and not in_dq:
            in_sq = not in_sq
        elif ch == '"' and not in_sq:
            in_dq = not in_dq
    return not in_sq and not in_dq


def _unquote_shell(val: str) -> str:
    val = val.strip()
    if len(val) >= 2 and ((val[0] == '"' and val[-1] == '"') or (val[0] == "'" and val[-1] == "'")):
        return val[1:-1]
    return val


def _parse_apkbuild(text: str) -> ApkBuildData:
    data = ApkBuildData(repo="", alpine_name="")
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        raw = lines[i]
        stripped = raw.strip()
        fn_m = re.match(r"^([A-Za-z_][A-Za-z0-9_-]*)\s*\(\s*\)\s*\{?", stripped)
        if fn_m:
            fn_name = fn_m.group(1)
            body_lines = []
            depth = stripped.count("{") - stripped.count("}")
            if "{" not in stripped:
                i += 1
                while i < len(lines) and not lines[i].strip().startswith("{"):
                    i += 1
                if i < len(lines):
                    depth = lines[i].count("{") - lines[i].count("}")
            i += 1
            while i < len(lines) and depth > 0:
                cur = lines[i]
                depth += cur.count("{") - cur.count("}")
                if depth > 0:
                    body_lines.append(cur)
                i += 1
            body = "\n".join(body_lines)
            if fn_name == "build":
                data.build_body = body
            elif fn_name == "prepare":
                data.prepare_body = body
            elif fn_name == "package":
                data.package_body = body
            continue

        clean = _strip_shell_comments(raw).strip()
        if not clean:
            i += 1
            continue

        m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)=(.*)$", clean)
        if m:
            key = m.group(1)
            val_parts = [m.group(2)]
            while not _is_balanced_quotes("\n".join(val_parts)) and i + 1 < len(lines):
                i += 1
                val_parts.append(lines[i])
            joined = "\n".join(val_parts).strip()
            data.vars[key] = _unquote_shell(joined)
        i += 1
    return data


def _expand_shell_vars(expr: str, env: dict[str, str]) -> str:
    cur = expr
    for _ in range(5):
        nxt = cur

        def repl_braced(m: re.Match[str]) -> str:
            inner = m.group(1)
            if "%%" in inner:
                var, pat = inner.split("%%", 1)
                val = env.get(var, "")
                if pat == ".*":
                    return val.split(".", 1)[0]
            if "%" in inner:
                var, pat = inner.split("%", 1)
                val = env.get(var, "")
                if pat == ".*":
                    return val.rsplit(".", 1)[0] if "." in val else val
            if "##" in inner:
                var, pat = inner.split("##", 1)
                val = env.get(var, "")
                if pat == "*.":
                    return val.rsplit(".", 1)[-1]
            if "#" in inner:
                var, pat = inner.split("#", 1)
                val = env.get(var, "")
                if pat == "*.":
                    return val.split(".", 1)[-1] if "." in val else val
            if "//" in inner:
                var, rest = inner.split("//", 1)
                old, new = (rest.split("/", 1) + [""])[:2]
                return env.get(var, "").replace(old, new)
            if "/" in inner:
                var, rest = inner.split("/", 1)
                old, new = (rest.split("/", 1) + [""])[:2]
                return env.get(var, "").replace(old, new, 1)
            if ":-" in inner:
                var, default = inner.split(":-", 1)
                return env.get(var) or default
            return env.get(inner, m.group(0))

        nxt = re.sub(r"\$\{([^}]+)\}", repl_braced, nxt)
        nxt = re.sub(r"\$([A-Za-z_][A-Za-z0-9_]*)", lambda m: env.get(m.group(1), m.group(0)), nxt)
        if nxt == cur:
            break
        cur = nxt
    return cur


def _parse_sha512sums(raw_sums: str, env: dict[str, str]) -> dict[str, str]:
    sums: dict[str, str] = {}
    expanded = _expand_shell_vars(raw_sums, env)
    for line in expanded.splitlines():
        line = line.strip()
        if not line:
            continue
        m = re.match(r"^([0-9a-fA-F]{128})\s+\*?(.+)$", line)
        if m:
            sums[Path(m.group(2).strip()).name] = m.group(1).lower()
    return sums


def _parse_sources(raw_source: str, env: dict[str, str]) -> tuple[list[tuple[str, str]], list[str]]:
    expanded = _expand_shell_vars(raw_source, env)
    tokens = [t.strip() for t in re.split(r"\s+", expanded.strip()) if t.strip()]
    archives: list[tuple[str, str]] = []
    patches: list[str] = []
    for tok in tokens:
        if "::" in tok:
            fname, url = tok.split("::", 1)
        else:
            url = tok
            fname = url.rsplit("/", 1)[-1]
        if url.endswith((".patch", ".diff")) or fname.endswith((".patch", ".diff")):
            patches.append(url if "://" in url else tok)
        elif "://" in url:
            archives.append((fname, url))
    return archives, patches


def _normalize_patch_to_p1(patch_text: str, tmp_src: Path) -> str | None:
    def try_apply(candidate: str) -> bool:
        proc = subprocess.run(
            ["patch", "--batch", "--fuzz=0", "--dry-run", "-p1"],
            input=candidate,
            cwd=tmp_src,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        return proc.returncode == 0

    if try_apply(patch_text):
        return patch_text

    # Convert -p0 style headers (--- foo/bar, +++ foo/bar) to -p1 (--- a/foo/bar, +++ b/foo/bar)
    out_lines: list[str] = []
    for line in patch_text.splitlines(keepends=True):
        if line.startswith("--- ") and not line.startswith("--- a/") and not line.startswith("--- /dev/null"):
            rest = line[4:]
            out_lines.append("--- a/" + rest)
        elif line.startswith("+++ ") and not line.startswith("+++ b/") and not line.startswith("+++ /dev/null"):
            rest = line[4:]
            out_lines.append("+++ b/" + rest)
        else:
            out_lines.append(line)
    converted = "".join(out_lines)
    if converted != patch_text and try_apply(converted):
        return converted
    return None


def _extract_to_dir(archive: Path, dst: Path) -> None:
    if dst.exists():
        shutil.rmtree(dst)
    dst.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dst.parent, prefix=".auto-ext-") as tmp:
        subprocess.run(["tar", "-xf", str(archive), "-C", tmp], check=True)
        entries = list(Path(tmp).iterdir())
        if len(entries) == 1 and entries[0].is_dir():
            entries[0].rename(dst)
        else:
            for e in entries:
                e.rename(dst / e.name)


def _known_recipes(silt_source: Path) -> set[str]:
    rdir = silt_source / "ports" / "recipes"
    return {p.name for p in rdir.iterdir() if p.is_dir() and (p / "recipe.json").is_file()}


def _map_alpine_deps(
    tokens: list[str],
    self_name: str,
    known_recipes: set[str],
    sdk: Path,
) -> tuple[list[str], list[str], list[str]]:
    deps: list[str] = []
    reqs: list[str] = ["silt-musl"]
    missing: list[str] = []

    pc_names = set()
    for pc_dir in (sdk / "lib" / "pkgconfig", sdk / "usr" / "share" / "pkgconfig"):
        if pc_dir.is_dir():
            for p in pc_dir.glob("*.pc"):
                pc_names.add(p.stem)

    for raw in tokens:
        tok = re.split(r"[<>=~]", raw, maxsplit=1)[0].strip()
        if not tok or tok.startswith("!") or tok.startswith("so:") or tok.startswith("cmd:") or tok.startswith("pc:"):
            continue
        if tok in HOST_OR_IGNORED_DEPS or tok.endswith("-doc") or tok.startswith("py3-"):
            continue
        if tok in ALPINE_BASE_REQUIRES:
            base_pkg = ALPINE_BASE_REQUIRES[tok]
            if base_pkg not in reqs:
                reqs.append(base_pkg)
            continue
        mapped = ALPINE_TO_SILT_DEP.get(tok)
        if not mapped:
            base = tok[:-4] if tok.endswith("-dev") else (tok[:-5] if tok.endswith("-libs") else tok)
            if base == self_name:
                continue
            if base in known_recipes:
                mapped = base
            elif f"lib{base}" in known_recipes:
                mapped = f"lib{base}"
            else:
                missing.append(base)
                continue
        if mapped == self_name:
            continue
        if mapped not in known_recipes:
            missing.append(mapped)
        else:
            if mapped not in deps:
                deps.append(mapped)
            if mapped not in reqs:
                reqs.append(mapped)
    return deps, reqs, sorted(set(missing))


def _maybe_yelp_help_patch(src_dir: Path) -> tuple[str, str] | None:
    top_meson = src_dir / "meson.build"
    help_meson = src_dir / "help" / "meson.build"
    if not top_meson.is_file() or not help_meson.is_file():
        return None
    if "yelp" not in help_meson.read_text(encoding="utf-8", errors="replace"):
        return None
    orig = top_meson.read_text(encoding="utf-8")
    pat = re.compile(r"^([ \t]*subdir\(['\"]help['\"]\))", re.MULTILINE)
    if not pat.search(orig):
        return None
    patched = pat.sub(r"# \1  # disabled on Silt (no itstool)", orig, count=1)
    with tempfile.NamedTemporaryFile("w", delete=False, encoding="utf-8") as f1, tempfile.NamedTemporaryFile(
        "w", delete=False, encoding="utf-8"
    ) as f2:
        f1.write(orig)
        f2.write(patched)
        p1, p2 = f1.name, f2.name
    try:
        proc = subprocess.run(
            ["diff", "-u", "--label", "a/meson.build", "--label", "b/meson.build", p1, p2],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if proc.returncode == 1 and proc.stdout:
            return ("0099-skip-help-without-itstool.patch", proc.stdout)
    finally:
        os.unlink(p1)
        os.unlink(p2)
    return None


def _analyze_build_system(
    src_dir: Path,
    apk: ApkBuildData | None,
) -> tuple[str, dict]:
    build_text = apk.build_body if apk else ""
    pkg_text = apk.package_body if apk else ""
    extra: dict = {}

    if (src_dir / "meson.build").is_file() and (
        "meson" in build_text or not ((src_dir / "Cargo.toml").is_file() or (src_dir / "configure").is_file())
    ):
        opts_text = ""
        for opt_file in (src_dir / "meson_options.txt", src_dir / "meson.options"):
            if opt_file.is_file():
                opts_text = opt_file.read_text(encoding="utf-8", errors="replace")
                break
        cfg_args: list[str] = []
        for opt_name in ("systemd", "elogind", "selinux", "pam", "docs", "gtk_doc", "man", "tests", "introspection"):
            m = re.search(rf"option\(\s*['\"]{opt_name}['\"][^)]*type\s*:\s*['\"](boolean|feature|combo)['\"]", opts_text, re.DOTALL)
            if m:
                typ = m.group(1)
                cfg_args.append(f"-D{opt_name}=false" if typ == "boolean" else f"-D{opt_name}=disabled")
        extra["configure_args"] = cfg_args
        return "meson", extra

    if (src_dir / "Cargo.toml").is_file() and (
        "cargo" in build_text or not (src_dir / "configure").is_file()
    ):
        cfg_args = []
        if "--no-default-features" in build_text:
            cfg_args.append("--no-default-features")
        fm = re.search(r"--features(?:=|\s+)([^\s\\]+)", build_text)
        if fm:
            cfg_args.extend(["--features", fm.group(1).strip("'\"")])
        extra["configure_args"] = cfg_args
        return "cargo", extra

    if (src_dir / "CMakeLists.txt").is_file() and (
        "cmake" in build_text or not (src_dir / "configure").is_file()
    ):
        cfg_args = ["-DBUILD_TESTING=OFF"]
        for dm in re.findall(r"-D([A-Za-z0-9_]+=[^\s\\\"]+)", build_text):
            k = dm.split("=", 1)[0]
            if k in {"CMAKE_INSTALL_PREFIX", "CMAKE_INSTALL_LIBDIR", "CMAKE_BUILD_TYPE"}:
                continue
            cfg_args.append(f"-D{dm}")
        extra["configure_args"] = list(dict.fromkeys(cfg_args))
        return "cmake", extra

    if (src_dir / "configure").is_file():
        help_proc = subprocess.run(
            ["sh", str(src_dir / "configure"), "--help"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        help_out = help_proc.stdout
        cfg_args = []
        for flag in (
            "--disable-nls",
            "--disable-dependency-tracking",
            "--disable-werror",
            "--disable-maintainer-mode",
            "--disable-docs",
            "--disable-valgrind",
            "--without-systemd",
            "--without-pam",
            "--without-selinux",
        ):
            if flag in help_out:
                cfg_args.append(flag)
        for token in re.findall(r"--(?:enable|disable|with|without)-[A-Za-z0-9_-]+(?:=[^\s\\\"]+)?", build_text):
            key = token.split("=", 1)[0]
            if key in {"--prefix", "--sysconfdir", "--mandir", "--infodir", "--localstatedir", "--host", "--build"}:
                continue
            if token not in cfg_args:
                cfg_args.append(token)
        extra["configure_args"] = cfg_args
        return "autotools", extra

    if any((src_dir / mf).is_file() for mf in ("Makefile", "makefile", "GNUmakefile", "unix/Makefile")):
        build_args = ['CC={CC}', 'CFLAGS={CFLAGS}', 'LDFLAGS={LDFLAGS}']
        if (src_dir / "unix" / "Makefile").is_file() and "unix/Makefile" in build_text:
            extra["makefile"] = "unix/Makefile"
        if "DESTDIR" not in pkg_text and "install" not in pkg_text:
            extra["skip_make_install"] = True
        extra["build_args"] = build_args
        return "make", extra

    raise RuntimeError(
        "could not detect a supported build system (autoconf/automake are not installed on host, "
        "so autotools packages must ship a pre-generated ./configure script)"
    )


def _detect_smoke_cmd(name: str, pkg_root: Path) -> str | None:
    bin_dir = pkg_root / "bin"
    if not bin_dir.is_dir():
        return None
    bins = sorted(p.name for p in bin_dir.iterdir() if p.is_file() or p.is_symlink())
    if not bins:
        return None
    chosen = name if name in bins else min(bins, key=len)
    return f"/bin/{chosen} --version || /bin/{chosen} -V"


def _write_recipe(
    recipe_dir: Path,
    recipe: dict,
    patches: list[tuple[str, str]],
) -> None:
    recipe_dir.mkdir(parents=True, exist_ok=True)
    patches_dir = recipe_dir / "patches"
    if patches_dir.is_dir():
        shutil.rmtree(patches_dir)
    if patches:
        patches_dir.mkdir(parents=True, exist_ok=True)
        for pname, content in patches:
            (patches_dir / pname).write_text(content, encoding="utf-8")
    (recipe_dir / "recipe.json").write_text(json.dumps(recipe, indent=2) + "\n", encoding="utf-8")


def _run_port_build(name: str, silt_source: Path, silt_build: Path, force: bool = True) -> tuple[bool, str]:
    cmd = [
        sys.executable,
        str(silt_source / "tools" / "silt_port.py"),
        name,
        "--silt-source", str(silt_source),
        "--silt-build", str(silt_build),
        "--skip-sdk-stage",
    ]
    if force:
        cmd.append("--force")
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return proc.returncode == 0, proc.stdout


def autoport_package(
    name: str,
    silt_source: Path,
    silt_build: Path,
    *,
    alpine_branch: str = "master",
    alpine_name: str | None = None,
    source_url: str | None = None,
    version_override: str | None = None,
    recursive: bool = False,
    scaffold_only: bool = False,
    force: bool = False,
    ignore_deps: set[str] | None = None,
    visiting: set[str] | None = None,
) -> Path:
    visiting = visiting if visiting is not None else set()
    if name in visiting:
        raise RuntimeError(f"dependency cycle while auto-porting {name}")
    visiting.add(name)

    recipes_dir = silt_source / "ports" / "recipes"
    recipe_dir = recipes_dir / name
    if recipe_dir.is_dir() and (recipe_dir / "recipe.json").is_file() and not force:
        print(f"[autoport] {name}: recipe already exists (pass --force to overwrite)")
        visiting.remove(name)
        return recipe_dir / "recipe.json"

    apk: ApkBuildData | None = None
    if source_url is None:
        lookup_name = alpine_name or name
        print(f"[autoport] Fetching Alpine APKBUILD for {lookup_name} ({alpine_branch})...")
        apk = _fetch_apkbuild(lookup_name, alpine_branch)
        if apk is None:
            raise RuntimeError(f"{name}: could not find Alpine APKBUILD for '{lookup_name}' in {ALPINE_REPOS}")
        env = dict(apk.vars)
        version = version_override or _expand_shell_vars(env.get("pkgver", ""), env)
        env["pkgver"] = version
        env.setdefault("pkgname", apk.alpine_name)
        archives, patch_refs = _parse_sources(env.get("source", ""), env)
        if not archives:
            raise RuntimeError(f"{name}: APKBUILD has no downloadable archive URL in source=")
        archive_name, primary_url = archives[0]
        sha512_map = _parse_sha512sums(env.get("sha512sums", ""), env)
        summary = env.get("pkgdesc", f"{name} for Silt OS")
        license_str = env.get("license", "MIT")
    else:
        primary_url = source_url
        archive_name = primary_url.rsplit("/", 1)[-1]
        version = version_override
        if not version:
            vm = re.search(r"-([0-9][0-9A-Za-z._-]*?)\.(?:tar|tgz|zip)", archive_name)
            if not vm:
                raise RuntimeError(f"{name}: could not infer version from {archive_name}; pass --version")
            version = vm.group(1)
        patch_refs = []
        sha512_map = {}
        summary = f"{name} for Silt OS"
        license_str = "MIT"

    cache_dir = silt_source / "subprojects" / "packagecache"
    archive_path = cache_dir / archive_name
    if not archive_path.is_file():
        print(f"[autoport] Downloading {primary_url} -> {archive_path.name}...")
        _download_file(primary_url, archive_path)
    raw_bytes = archive_path.read_bytes()
    expected_sha512 = sha512_map.get(archive_name)
    if expected_sha512:
        actual_sha512 = hashlib.sha512(raw_bytes).hexdigest()
        if actual_sha512 != expected_sha512:
            raise ValueError(f"{name}: SHA-512 mismatch for {archive_name}")
    sha256 = hashlib.sha256(raw_bytes).hexdigest()

    sdk = silt_build / "sdk"
    deps: list[str] = []
    reqs: list[str] = ["silt-musl"]
    if apk is not None:
        known = _known_recipes(silt_source)
        dep_raw = " ".join(
            [
                apk.vars.get("depends", ""),
                apk.vars.get("makedepends", ""),
                apk.vars.get("depends_dev", ""),
            ]
        )
        dep_tokens = _expand_shell_vars(dep_raw, env).split()
        deps, reqs, missing = _map_alpine_deps(dep_tokens, name, known, sdk)
        if ignore_deps:
            missing = [m for m in missing if m not in ignore_deps]
        if missing:
            if not recursive:
                raise RuntimeError(
                    f"{name}: missing Silt recipe(s) for Alpine dependencies: {', '.join(missing)} "
                    f"(re-run with --recursive to auto-port dependencies)"
                )
            for mdep in missing:
                print(f"[autoport] Recursing into missing dependency: {mdep}")
                autoport_package(
                    mdep,
                    silt_source,
                    silt_build,
                    alpine_branch=alpine_branch,
                    recursive=True,
                    scaffold_only=scaffold_only,
                    force=False,
                    visiting=visiting,
                )
            known = _known_recipes(silt_source)
            deps, reqs, missing2 = _map_alpine_deps(dep_tokens, name, known, sdk)
            if missing2:
                raise RuntimeError(f"{name}: still missing dependencies after recursion: {', '.join(missing2)}")

    patches: list[tuple[str, str]] = []
    with tempfile.TemporaryDirectory(prefix=f".autoport-{name}-") as td:
        src_dir = Path(td) / "src"
        _extract_to_dir(archive_path, src_dir)

        for idx, pref in enumerate(patch_refs, start=1):
            pname = pref.rsplit("/", 1)[-1]
            if "://" in pref:
                ptext = _http_get_text(pref)
            else:
                assert apk is not None
                purl = (
                    f"https://gitlab.alpinelinux.org/alpine/aports/-/raw/"
                    f"{alpine_branch}/{apk.repo}/{apk.alpine_name}/{pref}"
                )
                ptext = _http_get_text(purl)
            if not ptext:
                print(f"[autoport] Warning: could not download patch {pref}, skipping")
                continue
            normalized = _normalize_patch_to_p1(ptext, src_dir)
            if normalized is None:
                print(f"[autoport] Warning: patch {pname} did not apply cleanly at -p1, skipping")
                continue
            subprocess.run(
                ["patch", "--batch", "--fuzz=0", "-p1"],
                input=normalized,
                cwd=src_dir,
                check=True,
                text=True,
            )
            clean_name = re.sub(r"^\d+-", "", pname)
            patches.append((f"{idx:04d}-{clean_name}", normalized))

        build_system, extra_fields = _analyze_build_system(src_dir, apk)
        if build_system == "meson":
            yelp_patch = _maybe_yelp_help_patch(src_dir)
            if yelp_patch:
                patches.append(yelp_patch)

    recipe: dict = {
        "name": name,
        "version": version,
        "release": 1,
        "summary": summary,
        "license": license_str,
        "source_url": primary_url,
        "sha256": sha256,
        "build_system": build_system,
        **extra_fields,
        "depends": deps,
        "requires": reqs,
    }
    if archive_name != primary_url.rsplit("/", 1)[-1]:
        recipe["archive_name"] = archive_name

    _write_recipe(recipe_dir, recipe, patches)
    print(f"[autoport] Generated {recipe_dir / 'recipe.json'} (build_system={build_system}, patches={len(patches)})")

    if not scaffold_only:
        for attempt in range(3):
            ok, output = _run_port_build(name, silt_source, silt_build, force=True)
            if ok:
                pkg_root = silt_build / "ports-build" / name / "pkg-root"
                smoke_cmd = _detect_smoke_cmd(name, pkg_root)
                if smoke_cmd and "smoke_cmd" not in recipe:
                    recipe["smoke_cmd"] = smoke_cmd
                    _write_recipe(recipe_dir, recipe, patches)
                    ok2, out2 = _run_port_build(name, silt_source, silt_build, force=False)
                    if not ok2:
                        raise RuntimeError(f"{name}: rebuild after smoke_cmd failed:\n{out2[-2000:]}")
                print(f"[autoport] {name}: build succeeded")
                break
            fixed = False
            if (
                any(err in output for err in ("implicit declaration of function", "-Wimplicit-int", "unknown type name"))
                and "-std=gnu89" not in str(recipe.get("cflags", ""))
            ):
                print(f"[autoport] {name}: detected strict C23/K&R failure; retrying with gnu89 compat cflags...")
                recipe["cflags"] = "-O2 -std=gnu89 -Wno-implicit-function-declaration -Wno-implicit-int -Wno-incompatible-pointer-types"
                fixed = True
            elif (
                build_system == "autotools"
                and not recipe.get("in_tree_build")
                and "No such file or directory" in output
            ):
                print(f"[autoport] {name}: retrying autotools build in-tree...")
                recipe["in_tree_build"] = True
                fixed = True
            if fixed and attempt < 2:
                _write_recipe(recipe_dir, recipe, patches)
                continue
            raise RuntimeError(f"{name}: automated build failed:\n{output[-3000:]}")

    visiting.remove(name)
    return recipe_dir / "recipe.json"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("packages", nargs="*", help="Package name(s) to auto-port")
    ap.add_argument("--alpine-branch", default="master", help="Alpine aports branch (default: master)")
    ap.add_argument("--alpine-name", default=None, help="Override Alpine package name (single package)")
    ap.add_argument("--url", default=None, help="Explicit upstream tarball URL (single package)")
    ap.add_argument("--name", default=None, help="Explicit Silt recipe name when using --url")
    ap.add_argument("--version", default=None, help="Explicit version override")
    ap.add_argument("--recursive", action="store_true", help="Recursively auto-port missing dependencies")
    ap.add_argument("--ignore-deps", default="", help="Comma-separated optional Alpine dep names to ignore")
    ap.add_argument("--scaffold-only", action="store_true", help="Write recipe/patches without compiling")
    ap.add_argument("--force", action="store_true", help="Overwrite existing recipe.json")
    ap.add_argument("--silt-source", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--silt-build", type=Path, default=None)
    args = ap.parse_args()

    silt_build = args.silt_build or (args.silt_source / "build")
    ignore_deps = {d.strip() for d in args.ignore_deps.split(",") if d.strip()}
    targets = list(args.packages)
    if args.name and args.name not in targets:
        targets.insert(0, args.name)
    if not targets:
        ap.error("specify at least one package name (or --name with --url)")
    if (args.url or args.alpine_name) and len(targets) != 1:
        ap.error("--url and --alpine-name require exactly one package target")

    for pkg in targets:
        autoport_package(
            pkg,
            args.silt_source,
            silt_build,
            alpine_branch=args.alpine_branch,
            alpine_name=args.alpine_name,
            source_url=args.url,
            version_override=args.version,
            recursive=args.recursive,
            scaffold_only=args.scaffold_only,
            force=args.force,
            ignore_deps=ignore_deps,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
