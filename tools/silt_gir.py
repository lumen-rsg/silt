#!/usr/bin/env python3
"""Symbol-audited GIR -> typelib pipeline for Silt OS cross-compiled ports."""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import urllib.request
import xml.etree.ElementTree as ET

CORE_NS = "http://www.gtk.org/introspection/core/1.0"
C_NS = "http://www.gtk.org/introspection/c/1.0"
GLIB_NS = "http://www.gtk.org/introspection/glib/1.0"
DOC_NS = "http://www.gtk.org/introspection/doc/1.0"

ET.register_namespace("", CORE_NS)
ET.register_namespace("c", C_NS)
ET.register_namespace("glib", GLIB_NS)
ET.register_namespace("doc", DOC_NS)


def _tag(ns: str, local: str) -> str:
    return f"{{{ns}}}{local}"


def _find_nm() -> str:
    nm = shutil.which("aarch64-none-elf-nm")
    if nm:
        return nm
    fallback = "/home/cv2/.local/share/toolchains/xpack-aarch64-none-elf-gcc-15.2.1-1.1/bin/aarch64-none-elf-nm"
    if Path(fallback).is_file():
        return fallback
    raise FileNotFoundError("aarch64-none-elf-nm not found in PATH")


def _download_rpm(url: str, cache_dir: Path, expected_sha256: str = "") -> Path:
    cache_dir.mkdir(parents=True, exist_ok=True)
    filename = url.rsplit("/", 1)[-1]
    dst = cache_dir / filename
    if not dst.is_file():
        part = cache_dir / f"{filename}.part"
        print(f"[gir] Downloading {filename}...")
        urllib.request.urlretrieve(url, part)
        part.replace(dst)
    if expected_sha256:
        actual = hashlib.sha256(dst.read_bytes()).hexdigest()
        if actual != expected_sha256:
            raise ValueError(f"SHA256 mismatch for {dst}: got {actual}, expected {expected_sha256}")
    return dst


def _resolve_so(entry: str, stg_dir: Path, sdk: Path) -> Path:
    rel = entry.lstrip("/")
    candidates = [
        stg_dir / rel,
        stg_dir / "lib" / rel,
        stg_dir / "lib" / "mutter-51" / rel,
        stg_dir / "lib" / "gnome-shell" / rel,
        sdk / rel,
        sdk / "lib" / rel,
        sdk / "lib" / "mutter-51" / rel,
        sdk / "lib" / "gnome-shell" / rel,
    ]
    for cand in candidates:
        if cand.is_file():
            return cand
    raise FileNotFoundError(f"GIR shared-library '{entry}' not found in staging ({stg_dir}) or SDK ({sdk})")


def _collect_exported_symbols(shared_library: str, stg_dir: Path, sdk: Path) -> set[str]:
    nm_bin = _find_nm()
    syms: set[str] = set()
    for raw in shared_library.split(","):
        lib_entry = raw.strip()
        if not lib_entry:
            continue
        so_path = _resolve_so(lib_entry, stg_dir, sdk)
        out = subprocess.check_output([nm_bin, "-D", "--defined-only", str(so_path)], text=True)
        for line in out.splitlines():
            parts = line.split()
            if len(parts) >= 3:
                syms.add(parts[2].split("@", 1)[0])
    return syms


def _type_is_removed(elem: ET.Element, removed_types: set[str], drop_includes: set[str]) -> bool:
    for t_node in elem.iter(_tag(CORE_NS, "type")):
        t_name = t_node.attrib.get("name", "")
        if not t_name:
            continue
        if t_name in removed_types:
            return True
        if "." in t_name and t_name.split(".", 1)[0] in drop_includes:
            return True
    return False


def _sanitize_gir(
    gir_path: Path,
    shared_library: str,
    exported_syms: set[str],
    drop_includes: set[str],
) -> tuple[ET.ElementTree, int, int, int]:
    tree = ET.parse(gir_path)
    root = tree.getroot()
    ns = root.find(_tag(CORE_NS, "namespace"))
    if ns is None:
        raise ValueError(f"{gir_path.name}: missing <namespace>")

    ns_name = ns.attrib.get("name", "")
    ns.attrib["shared-library"] = shared_library

    for inc in list(root.findall(_tag(CORE_NS, "include"))):
        if inc.attrib.get("name") in drop_includes:
            root.remove(inc)

    kept_syms = 0
    pruned_syms = 0
    removed_types: set[str] = set()

    if shared_library.strip():
        type_tags = {
            _tag(CORE_NS, "class"),
            _tag(CORE_NS, "interface"),
            _tag(CORE_NS, "record"),
            _tag(CORE_NS, "enumeration"),
            _tag(CORE_NS, "bitfield"),
            _tag(CORE_NS, "union"),
        }
        callable_tags = {
            _tag(CORE_NS, "function"),
            _tag(CORE_NS, "method"),
            _tag(CORE_NS, "constructor"),
            _tag(CORE_NS, "function-inline"),
            _tag(CORE_NS, "method-inline"),
        }
        member_tags = callable_tags | {
            _tag(CORE_NS, "property"),
            _tag(CORE_NS, "signal"),
            _tag(CORE_NS, "field"),
            _tag(CORE_NS, "virtual-method"),
            _tag(CORE_NS, "callback"),
        }

        # Pass 1: prune top-level GTypes whose glib:get-type symbol is absent.
        for child in list(ns):
            if child.tag in type_tags:
                get_type = child.attrib.get(_tag(GLIB_NS, "get-type"))
                if get_type and get_type != "intern" and get_type not in exported_syms:
                    t_name = child.attrib.get("name", "")
                    if t_name:
                        removed_types.add(t_name)
                        if ns_name:
                            removed_types.add(f"{ns_name}.{t_name}")
                    ns.remove(child)
                    pruned_syms += 1

        # Pass 2: prune missing C identifiers everywhere, then fixed-point type-reference cleanup.
        for child in list(ns):
            if child.tag in callable_tags:
                c_id = child.attrib.get(_tag(C_NS, "identifier"))
                if c_id:
                    if c_id not in exported_syms:
                        ns.remove(child)
                        pruned_syms += 1
                    else:
                        kept_syms += 1
            elif child.tag in type_tags:
                for sub in list(child):
                    if sub.tag in callable_tags:
                        c_id = sub.attrib.get(_tag(C_NS, "identifier"))
                        if c_id:
                            if c_id not in exported_syms:
                                child.remove(sub)
                                pruned_syms += 1
                            else:
                                kept_syms += 1

        changed = True
        while changed:
            changed = False
            for child in list(ns):
                if child.tag in {_tag(CORE_NS, "class"), _tag(CORE_NS, "interface")}:
                    parent = child.attrib.get("parent", "")
                    if parent in removed_types or (
                        "." in parent and parent.split(".", 1)[0] in drop_includes
                    ):
                        t_name = child.attrib.get("name", "")
                        if t_name:
                            removed_types.add(t_name)
                            if ns_name:
                                removed_types.add(f"{ns_name}.{t_name}")
                        ns.remove(child)
                        changed = True
                        continue

                if child.tag in type_tags:
                    remaining_methods = {
                        m.attrib.get("name", "")
                        for m in child.findall(_tag(CORE_NS, "method"))
                    }
                    for sub in list(child):
                        if sub.tag in {_tag(CORE_NS, "implements"), _tag(CORE_NS, "prerequisite")}:
                            iname = sub.attrib.get("name", "")
                            if iname in removed_types or (
                                "." in iname and iname.split(".", 1)[0] in drop_includes
                            ):
                                child.remove(sub)
                                changed = True
                        elif sub.tag == _tag(CORE_NS, "virtual-method") and (
                            (sub.attrib.get("invoker") and sub.attrib["invoker"] not in remaining_methods)
                            or _type_is_removed(sub, removed_types, drop_includes)
                        ):
                            child.remove(sub)
                            changed = True
                        elif sub.tag in member_tags and _type_is_removed(sub, removed_types, drop_includes):
                            child.remove(sub)
                            changed = True
                        elif sub.tag == _tag(CORE_NS, "property"):
                            if sub.attrib.get("getter") and sub.attrib["getter"] not in remaining_methods:
                                del sub.attrib["getter"]
                            if sub.attrib.get("setter") and sub.attrib["setter"] not in remaining_methods:
                                del sub.attrib["setter"]
                elif child.tag in member_tags and _type_is_removed(child, removed_types, drop_includes):
                    ns.remove(child)
                    changed = True

    return tree, kept_syms, pruned_syms, len(removed_types)


def _decompile_typelib(
    typelib_path: Path,
    include_dirs: list[Path],
    out_gir: Path,
    gir_generate: Path,
    host_env: dict[str, str],
) -> Path:
    host_decompiler = Path("/usr/bin/gi-decompile-typelib")
    decompiler = host_decompiler if host_decompiler.is_file() else gir_generate
    inc_flags = [f"--includedir={d}" for d in include_dirs if d.is_dir()]
    subprocess.run(
        [str(decompiler), *inc_flags, str(typelib_path), "-o", str(out_gir)],
        env=host_env,
        check=True,
    )

    tree = ET.parse(out_gir)
    root = tree.getroot()
    root.attrib["version"] = "1.2"
    for el in root.iter(_tag(CORE_NS, "type")):
        if el.attrib.get("name") == "any":
            el.attrib["name"] = "gpointer"
    c_id_attr = _tag(C_NS, "identifier")
    attr_tag = _tag(CORE_NS, "attribute")
    for member in root.iter(_tag(CORE_NS, "member")):
        for sub in list(member):
            if sub.tag == attr_tag and sub.attrib.get("name") == "c:identifier":
                member.attrib[c_id_attr] = sub.attrib.get("value", "")
                member.remove(sub)
        if c_id_attr not in member.attrib:
            member.attrib[c_id_attr] = member.attrib.get("name", "").upper()
    tree.write(out_gir, encoding="utf-8", xml_declaration=True)
    return out_gir


def process_recipe_girs(recipe: dict, silt_build: Path, sdk: Path, stg_dir: Path) -> None:
    gir_sources = recipe.get("gir_sources", [])
    if not gir_sources:
        return

    gir_compiler = sdk / "bin" / "silt-g-ir-compiler"
    gir_generate = sdk / "bin" / "silt-g-ir-generate"
    if not gir_compiler.is_file() or not gir_generate.is_file():
        raise FileNotFoundError(
            f"Missing host GIR tools in {sdk / 'bin'} (rebuild gobject-introspection first)"
        )

    rpm_cache = silt_build / "ports" / "gir-rpms"
    host_env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}
    if "HOME" in os.environ:
        host_env["HOME"] = os.environ["HOME"]

    for entry in gir_sources:
        rpm_path = _download_rpm(entry["rpm_url"], rpm_cache, entry.get("rpm_sha256", ""))
        with tempfile.TemporaryDirectory() as tmp_str:
            tmp_dir = Path(tmp_str)
            subprocess.run(
                f'rpm2cpio "{rpm_path}" | cpio -idmu --quiet',
                shell=True,
                cwd=tmp_dir,
                check=True,
            )
            extracted_girs = {p.name: p for p in tmp_dir.rglob("*.gir")}
            extracted_typelibs = {p.name: p for p in tmp_dir.rglob("*.typelib")}
            decomp_inc_dirs: list[Path] = []
            for d in [
                *[p.parent for p in extracted_typelibs.values()],
                stg_dir / "lib" / "gnome-shell",
                stg_dir / "lib" / "gnome-shell" / "girepository-1.0",
                stg_dir / "lib" / "mutter-51",
                stg_dir / "lib" / "girepository-1.0",
                sdk / "lib" / "gnome-shell",
                sdk / "lib" / "mutter-51",
                sdk / "lib" / "girepository-1.0",
            ]:
                if d.is_dir() and d not in decomp_inc_dirs:
                    decomp_inc_dirs.append(d)

            for spec in entry["girs"]:
                gir_name = spec["name"]
                if gir_name in extracted_girs:
                    gir_src = extracted_girs[gir_name]
                else:
                    tl_name = f"{gir_name[:-4]}.typelib" if gir_name.endswith(".gir") else ""
                    if tl_name and tl_name in extracted_typelibs:
                        gir_src = _decompile_typelib(
                            extracted_typelibs[tl_name],
                            decomp_inc_dirs,
                            tmp_dir / f"_decompiled_{gir_name}",
                            gir_generate,
                            host_env,
                        )
                    else:
                        raise FileNotFoundError(f"{gir_name} not found inside {rpm_path.name}")

                shared_library = spec.get("shared_library", "")
                gir_rel = spec.get("gir_dir", "usr/share/gir-1.0")
                tl_rel = spec.get("typelib_dir", "lib/girepository-1.0")
                drop_includes = set(spec.get("drop_includes", []))

                exported_syms = (
                    _collect_exported_symbols(shared_library, stg_dir, sdk)
                    if shared_library.strip()
                    else set()
                )
                tree, kept, pruned, pruned_types = _sanitize_gir(
                    gir_src,
                    shared_library,
                    exported_syms,
                    drop_includes,
                )

                out_gir_dir = stg_dir / gir_rel
                out_tl_dir = stg_dir / tl_rel
                out_gir_dir.mkdir(parents=True, exist_ok=True)
                out_tl_dir.mkdir(parents=True, exist_ok=True)

                out_gir = out_gir_dir / gir_name
                out_tl = out_tl_dir / f"{gir_name[:-4]}.typelib"
                tree.write(out_gir, encoding="utf-8", xml_declaration=True)

                inc_dirs: list[Path] = []
                for d in (
                    out_gir_dir,
                    stg_dir / "usr" / "share" / "gir-1.0",
                    stg_dir / "usr" / "share" / "gnome-shell",
                    stg_dir / "usr" / "share" / "gnome-shell" / "gir-1.0",
                    stg_dir / "lib" / "mutter-51",
                    sdk / "usr" / "share" / "gir-1.0",
                    sdk / "usr" / "share" / "gnome-shell",
                    sdk / "usr" / "share" / "gnome-shell" / "gir-1.0",
                    sdk / "lib" / "mutter-51",
                ):
                    if d.is_dir() and d not in inc_dirs:
                        inc_dirs.append(d)
                inc_flags = [f"--includedir={d}" for d in inc_dirs]

                subprocess.run(
                    [str(gir_compiler), *inc_flags, str(out_gir), "-o", str(out_tl)],
                    env=host_env,
                    check=True,
                )
                tl_hdr = out_tl.read_bytes()[:16]
                if len(tl_hdr) < 16 or not tl_hdr.startswith(b"GOBJ\nMETADATA"):
                    raise RuntimeError(f"invalid typelib header in {out_tl}")

                print(
                    f"[gir-audit] {gir_name}: kept {kept} C symbols, "
                    f"pruned {pruned} missing symbols, pruned {pruned_types} missing types -> {out_tl.name}"
                )
