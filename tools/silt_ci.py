#!/usr/bin/env python3
"""Static ELF/.spkg auditor, headless QEMU smoke gate, and repo CI/CD orchestrator for Silt ports."""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

from mkpkg import SPKG_COMP_NONE, SPKG_COMP_ZLIB, SPKG_MAGIC, SPKG_VERSION_1


ED25519_SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")
HOST_LEAK_SUBSTRINGS = ("/home/", "/tmp/", "build/sdk", "/usr/lib64", "/usr/local/")


def _version_sort_key(version: str, release: int) -> tuple[list[tuple[int, int | str]], int]:
    parts: list[tuple[int, int | str]] = []
    for tok in re.split(r"(\d+)", version):
        if not tok:
            continue
        parts.append((0, int(tok)) if tok.isdigit() else (1, tok))
    return parts, int(release)


def _select_target_spkgs(repo_dir: Path, names: list[str] | None) -> list[tuple[str, Path]]:
    latest: dict[str, tuple[tuple[list[tuple[int, int | str]], int], Path]] = {}
    idx_path = repo_dir / "index.json"
    if idx_path.is_file():
        data = json.loads(idx_path.read_text(encoding="utf-8"))
        for entry in data.get("packages", []):
            pname = entry.get("name", "")
            fn = entry.get("filename", "")
            if not pname or not fn:
                continue
            sp = repo_dir / fn
            if not sp.is_file():
                continue
            key = _version_sort_key(str(entry.get("version", "")), int(entry.get("release", 0)))
            prev = latest.get(pname)
            if prev is None or key > prev[0]:
                latest[pname] = (key, sp)

    for sp in sorted(repo_dir.glob("*.spkg")):
        try:
            manifest, _, _, _, _, _ = _parse_spkg_raw(sp)
        except Exception:
            continue
        pname = manifest.get("name", "")
        if not pname:
            continue
        key = _version_sort_key(str(manifest.get("version", "")), int(manifest.get("release", 0)))
        prev = latest.get(pname)
        if prev is None or key >= prev[0]:
            latest[pname] = (key, sp)

    if names is None:
        return [(k, v[1]) for k, v in sorted(latest.items())]

    missing = [n for n in names if n not in latest]
    if missing:
        raise FileNotFoundError(f"Missing .spkg package(s) in {repo_dir}: {', '.join(missing)}")
    return [(n, latest[n][1]) for n in names]


def _parse_spkg_raw(spkg_path: Path) -> tuple[dict, bytes, bytes, bytes, bytes, bytes]:
    blob = spkg_path.read_bytes()
    if len(blob) < 128:
        raise RuntimeError(f"{spkg_path}: truncated spkg (< 128 bytes)")
    prefix = blob[:64]
    signature = blob[64:128]
    magic, version, comp_type, manifest_size, comp_size, raw_size, payload_sha = struct.unpack(
        "<8sHHIQQ32s", prefix
    )
    if magic != SPKG_MAGIC or version != SPKG_VERSION_1:
        raise RuntimeError(f"{spkg_path}: invalid SPKG magic/version")
    manifest_end = 128 + manifest_size
    if len(blob) != manifest_end + comp_size:
        raise RuntimeError(f"{spkg_path}: length mismatch")
    manifest_bytes = blob[128:manifest_end]
    comp_payload = blob[manifest_end:]
    if hashlib.sha256(comp_payload).digest() != payload_sha:
        raise RuntimeError(f"{spkg_path}: compressed payload SHA-256 mismatch")
    if comp_type == SPKG_COMP_ZLIB:
        raw_payload = zlib.decompress(comp_payload)
    elif comp_type == SPKG_COMP_NONE:
        raw_payload = comp_payload
    else:
        raise RuntimeError(f"{spkg_path}: unsupported compression type {comp_type}")
    if len(raw_payload) != raw_size:
        raise RuntimeError(f"{spkg_path}: uncompressed size mismatch ({len(raw_payload)} != {raw_size})")
    manifest = json.loads(manifest_bytes.decode("utf-8"))
    return manifest, prefix, signature, manifest_bytes, raw_payload, comp_payload


def _load_pubkey_der(pub_path: Path) -> bytes:
    txt = pub_path.read_text(encoding="utf-8").strip()
    if not txt.startswith("ed25519:"):
        raise RuntimeError(f"{pub_path}: expected ed25519:<base64>")
    raw = base64.b64decode(txt.split(":", 1)[1].strip())
    if len(raw) != 32:
        raise RuntimeError(f"{pub_path}: invalid Ed25519 public key length {len(raw)}")
    return ED25519_SPKI_PREFIX + raw


def _verify_ed25519(pub_der: bytes, msg: bytes, sig: bytes) -> bool:
    with tempfile.TemporaryDirectory(prefix=".ci-sig-") as td:
        td_path = Path(td)
        pub_f = td_path / "pub.der"
        msg_f = td_path / "msg.bin"
        sig_f = td_path / "sig.bin"
        pub_f.write_bytes(pub_der)
        msg_f.write_bytes(msg)
        sig_f.write_bytes(sig)
        proc = subprocess.run(
            [
                "openssl", "pkeyutl", "-verify",
                "-pubin", "-inkey", str(pub_f), "-keyform", "DER",
                "-rawin", "-in", str(msg_f), "-sigfile", str(sig_f),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        return proc.returncode == 0


def _unpack_payload_records(raw_payload: bytes) -> list[tuple[str, int, bytes]]:
    records: list[tuple[str, int, bytes]] = []
    pos = 0
    total = len(raw_payload)
    while pos < total:
        if pos + 16 > total:
            raise RuntimeError("truncated spkg record header")
        path_len, mode, data_len = struct.unpack_from("<IIQ", raw_payload, pos)
        pos += 16
        rel = raw_payload[pos : pos + path_len].decode("utf-8")
        pos += path_len
        data = raw_payload[pos : pos + data_len]
        pos += data_len
        records.append((rel, mode, data))
    return records


def _build_pkg_catalog(silt_source: Path, repo_dir: Path, extra_manifests: dict[str, dict]) -> tuple[dict[str, set[str]], dict[str, list[str]]]:
    """Return (pkg_provides, pkg_requires) across base packages and repo/current manifests."""
    provides: dict[str, set[str]] = {}
    requires: dict[str, list[str]] = {}

    base_path = silt_source / "rootfs" / "etc" / "pkg" / "base-packages.json"
    if base_path.is_file():
        for entry in json.loads(base_path.read_text(encoding="utf-8")).get("packages", []):
            pname = entry["name"]
            provides[pname] = set(entry.get("provides", [pname]))
            requires[pname] = list(entry.get("requires", []))

    idx_path = repo_dir / "index.json"
    if idx_path.is_file():
        for entry in json.loads(idx_path.read_text(encoding="utf-8")).get("packages", []):
            pname = entry["name"]
            provides[pname] = set(entry.get("provides", [pname]))
            requires[pname] = list(entry.get("requires", []))

    for pname, manifest in extra_manifests.items():
        provides[pname] = set(manifest.get("provides", [pname]))
        requires[pname] = list(manifest.get("requires", []))

    return provides, requires


def _transitive_provides(
    pkg_name: str,
    provides: dict[str, set[str]],
    requires: dict[str, list[str]],
) -> set[str]:
    allowed: set[str] = set(provides.get(pkg_name, set()))
    visited = {pkg_name}
    queue = list(requires.get(pkg_name, []))
    while queue:
        dep = queue.pop(0)
        if dep in visited:
            continue
        visited.add(dep)
        allowed.update(provides.get(dep, {dep}))
        for k, provs in provides.items():
            if dep in provs and k not in visited:
                allowed.update(provs)
                queue.extend(requires.get(k, []))
        queue.extend(requires.get(dep, []))
    return allowed


def _nm_defined_symbols(nm_bin: str, lib_path: Path, cache: dict[Path, set[str]]) -> set[str]:
    if lib_path in cache:
        return cache[lib_path]
    if not lib_path.is_file():
        cache[lib_path] = set()
        return cache[lib_path]
    out = subprocess.check_output([nm_bin, "-D", "--defined-only", str(lib_path)], text=True, errors="replace")
    syms: set[str] = set()
    for line in out.splitlines():
        m = re.match(r"^\s*[0-9a-fA-F]*\s+[A-Za-z]\s+(\S+)$", line)
        if m:
            syms.add(m.group(1).split("@", 1)[0])
    cache[lib_path] = syms
    return syms


def _audit_spkgs(
    names: list[str] | None,
    silt_source: Path,
    silt_build: Path,
    repo_dir: Path,
) -> list[dict]:
    sdk = silt_build / "sdk"
    readelf_bin = str(sdk / "bin" / "silt-readelf")
    nm_bin = str(sdk / "bin" / "silt-nm")
    pub_der = _load_pubkey_der(silt_source / "rootfs" / "etc" / "pkg" / "keys.pub")

    targets = _select_target_spkgs(repo_dir, names)
    parsed: list[tuple[str, Path, dict, list[tuple[str, int, bytes]]]] = []
    extra_manifests: dict[str, dict] = {}
    for pname, sp in targets:
        manifest, prefix, signature, manifest_bytes, raw_payload, _ = _parse_spkg_raw(sp)
        if not _verify_ed25519(pub_der, prefix + manifest_bytes, signature):
            raise RuntimeError(f"{pname}: Ed25519 signature verification failed on {sp.name}")
        records = _unpack_payload_records(raw_payload)
        file_map = {f["path"]: f for f in manifest.get("files", [])}
        if len(file_map) != len(records):
            raise RuntimeError(f"{pname}: file count mismatch between payload and manifest")
        for rel, _, data in records:
            meta = file_map.get(rel)
            if meta is None:
                raise RuntimeError(f"{pname}: unexpected payload file {rel}")
            if int(meta["size"]) != len(data) or meta["sha256"] != hashlib.sha256(data).hexdigest():
                raise RuntimeError(f"{pname}: SHA-256/size mismatch for payload file {rel}")
        extra_manifests[pname] = manifest
        parsed.append((pname, sp, manifest, records))

    provides_map, requires_map = _build_pkg_catalog(silt_source, repo_dir, extra_manifests)
    sym_cache: dict[Path, set[str]] = {}
    base_lib_syms = set()
    for base_so in ("libmusl_silt.so.1", "ld-silt.so.1"):
        base_lib_syms.update(_nm_defined_symbols(nm_bin, sdk / "lib" / base_so, sym_cache))

    results: list[dict] = []
    for pname, sp, manifest, records in parsed:
        allowed_sonames = _transitive_provides(pname, provides_map, requires_map)
        local_lib_names = {
            Path(rel).name
            for rel, _, _ in records
            if rel.startswith("/lib/") and (".so" in Path(rel).name)
        }
        allowed_sonames.update(local_lib_names)

        elf_count = 0
        bin_count = 0
        with tempfile.TemporaryDirectory(prefix=f".ci-audit-{pname}-") as td:
            td_path = Path(td)
            pkg_lib_paths: dict[str, Path] = {}
            elf_paths: list[tuple[str, Path]] = []
            for rel, mode, data in records:
                is_symlink = (mode & 0o170000) == 0o120000
                if is_symlink or not data.startswith(b"\x7fELF"):
                    continue
                elf_count += 1
                if rel.startswith("/bin/") or rel.startswith("/usr/libexec/"):
                    bin_count += 1
                if len(data) < 20 or data[4] != 2 or data[5] != 1:
                    raise RuntimeError(f"{pname}: {rel} is not 64-bit little-endian ELF")
                machine = struct.unpack_from("<H", data, 18)[0]
                if machine != 183:
                    raise RuntimeError(f"{pname}: {rel} has wrong e_machine={machine} (expected EM_AARCH64=183)")
                out_f = td_path / rel.lstrip("/")
                out_f.parent.mkdir(parents=True, exist_ok=True)
                out_f.write_bytes(data)
                elf_paths.append((rel, out_f))
                if rel.startswith("/lib/"):
                    pkg_lib_paths[out_f.name] = out_f

            for rel, elf_f in elf_paths:
                rd_out = subprocess.check_output([readelf_bin, "-l", "-d", str(elf_f)], text=True, errors="replace")
                interp_m = re.search(r"Requesting program interpreter:\s+([^\]]+)\]", rd_out)
                if interp_m:
                    interp = interp_m.group(1).strip()
                    if interp != "/lib/ld-silt.so.1":
                        raise RuntimeError(f"{pname}: {rel} has invalid PT_INTERP={interp}")
                for rp_m in re.finditer(r"Library (?:rpath|runpath):\s+\[([^\]]+)\]", rd_out):
                    rpath = rp_m.group(1)
                    for bad in HOST_LEAK_SUBSTRINGS:
                        if bad in rpath:
                            raise RuntimeError(f"{pname}: {rel} leaks host RPATH/RUNPATH '{rpath}'")
                needed_libs = re.findall(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", rd_out)
                for so in needed_libs:
                    if so not in allowed_sonames:
                        raise RuntimeError(
                            f"{pname}: {rel} requires DT_NEEDED '{so}' missing from requires={manifest.get('requires')}"
                        )

                if (rel.startswith("/bin/") or rel.startswith("/usr/libexec/")) and needed_libs:
                    # Collect transitive defined symbols across DT_NEEDED libraries
                    avail_syms = set(base_lib_syms)
                    seen_libs: set[str] = set()
                    queue = list(needed_libs)
                    while queue:
                        so = queue.pop(0)
                        if so in seen_libs:
                            continue
                        seen_libs.add(so)
                        lib_cand = pkg_lib_paths.get(so) or (sdk / "lib" / so)
                        if not lib_cand.is_file():
                            continue
                        avail_syms.update(_nm_defined_symbols(nm_bin, lib_cand, sym_cache))
                        so_rd = subprocess.check_output([readelf_bin, "-d", str(lib_cand)], text=True, errors="replace")
                        for sub_so in re.findall(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", so_rd):
                            if sub_so not in seen_libs:
                                queue.append(sub_so)

                    nm_undef = subprocess.check_output(
                        [nm_bin, "-D", "--undefined-only", str(elf_f)],
                        text=True,
                        errors="replace",
                    )
                    missing_syms = []
                    for line in nm_undef.splitlines():
                        um = re.match(r"^\s+U\s+(\S+)$", line)
                        if um:
                            sym = um.group(1).split("@", 1)[0]
                            if sym not in avail_syms:
                                missing_syms.append(sym)
                    if missing_syms:
                        raise RuntimeError(
                            f"{pname}: {rel} has unresolved dynamic symbol(s): {', '.join(missing_syms[:10])}"
                        )

        print(
            f"[audit] {pname} ({sp.name}): PASS "
            f"(files={len(records)}, elf={elf_count}, bins={bin_count}, requires={manifest.get('requires')})"
        )
        results.append(
            {
                "name": pname,
                "spkg": sp.name,
                "version": manifest.get("version"),
                "release": manifest.get("release"),
                "files": len(records),
                "elf_count": elf_count,
                "requires": manifest.get("requires", []),
                "audit": "PASS",
            }
        )
    return results


def _smoke_cmd_for_recipe(name: str, silt_source: Path, repo_dir: Path) -> str | None:
    rp = silt_source / "ports" / "recipes" / name / "recipe.json"
    if rp.is_file():
        recipe = json.loads(rp.read_text(encoding="utf-8"))
        if recipe.get("smoke_cmd") is not None:
            return str(recipe["smoke_cmd"]) or None
    targets = _select_target_spkgs(repo_dir, [name])
    manifest, _, _, _, _, _ = _parse_spkg_raw(targets[0][1])
    bins = sorted(
        Path(f["path"]).name
        for f in manifest.get("files", [])
        if f["path"].startswith("/bin/")
    )
    if not bins:
        return None
    chosen = name if name in bins else min(bins, key=len)
    return f"/bin/{chosen} --version >/dev/null || /bin/{chosen} -V >/dev/null"


def _run_smoke_qemu(
    names: list[str],
    silt_source: Path,
    silt_build: Path,
    neva_source: Path,
    kernel_path: Path,
    repo_dir: Path,
    smp: int,
    mem_mb: int,
) -> dict[str, dict]:
    tools_dir = str(silt_source / "tools")
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)

    from test_m5c_service import RamQemuSession, SESSION_PROMPT, pick_free_port, run_cmd, write_guest_file
    from test_m11ab_ports import build_disk_image, start_http_server

    class CiQemuSession(RamQemuSession):
        def __init__(self, neva_tools: Path, kernel: Path, disk_img: Path, log_path: Path):
            if str(neva_tools) not in sys.path:
                sys.path.insert(0, str(neva_tools))
            from qemu_dtb import prepared_qemu_command
            fwd_port = pick_free_port()
            cmd = [
                "qemu-system-aarch64", "-M", "virt,gic-version=3",
                "-cpu", "cortex-a72", "-smp", str(smp), "-m", f"{mem_mb}M",
                "-nographic", "-kernel", str(kernel),
                "-drive", f"file={disk_img},format=raw,if=none,id=hd0",
                "-device", "virtio-blk-device,drive=hd0",
                "-device", "virtio-rng-device",
                "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{fwd_port}-:22",
                "-device", "virtio-net-device,netdev=net0",
            ]
            self._prepared_ctx = prepared_qemu_command(cmd, kernel)
            self._log_path = log_path
            self._log = None
            self._proc = None
            self.output = bytearray()

    mkpkg = silt_source / "tools" / "mkpkg.py"
    key_path = silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    smoke_results: dict[str, dict] = {}

    with tempfile.TemporaryDirectory(prefix=".silt-ci-smoke-") as td:
        td_path = Path(td)
        stage_repo = td_path / "repo"
        stage_repo.mkdir(parents=True)
        for sp in repo_dir.glob("*.spkg"):
            shutil.copy2(sp, stage_repo / sp.name)
        subprocess.run(
            [sys.executable, str(mkpkg), "repo", "--dir", str(stage_repo), "--key", str(key_path)],
            check=True,
        )

        disk_img = td_path / "silt-ci-smoke.img"
        build_disk_image(silt_source, neva_source, silt_build, disk_img, size_mib=256)

        httpd, http_port = start_http_server(stage_repo)
        try:
            q = CiQemuSession(neva_source / "tools", kernel_path, disk_img, td_path / "ci-smoke.log")
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=120):
                    raise TimeoutError("QEMU boot did not reach shell prompt")

                run_cmd(q, f"/bin/pkg repo add ci http://10.0.2.2:{http_port}", "CI_REPO", timeout=20)
                run_cmd(q, "/bin/pkg update", "CI_UPD", timeout=60)

                pkg_list = " ".join(names)
                out_inst = run_cmd(q, f"/bin/pkg install -y {pkg_list}", "CI_INST", timeout=300)
                if "committed" not in out_inst:
                    raise AssertionError(f"pkg install did not report committed:\n{out_inst}")

                for idx, pkg in enumerate(names):
                    out_ver = run_cmd(q, f"/bin/pkg verify {pkg}", f"CI_VER_{idx}", timeout=30)
                    if "OK" not in out_ver:
                        raise AssertionError(f"pkg verify {pkg} failed:\n{out_ver}")

                    scmd = _smoke_cmd_for_recipe(pkg, silt_source, stage_repo)
                    if scmd:
                        marker = f"CI_SMK_{idx}"
                        if len(scmd) + len(marker) + 14 < 110:
                            run_cmd(q, f"({scmd})", marker, timeout=45)
                        else:
                            write_guest_file(q, "/tmp/ci_smk.sh", [scmd], f"{marker}_W")
                            run_cmd(q, "sh /tmp/ci_smk.sh", marker, timeout=45)
                        print(f"[smoke] {pkg}: PASS ({scmd})")
                        smoke_results[pkg] = {"smoke": "PASS", "cmd": scmd}
                    else:
                        print(f"[smoke] {pkg}: PASS (pkg verify OK, library/data package)")
                        smoke_results[pkg] = {"smoke": "PASS (verify only)", "cmd": None}

                full_log = q.output.decode("utf-8", errors="replace")
                for err_tok in ("PANIC_RECORD", "Synchronous Abort", "Error loading shared library", "symbol not found"):
                    if err_tok in full_log:
                        raise RuntimeError(f"QEMU log reported runtime fault '{err_tok}'")
            except Exception:
                log_p = td_path / "ci-smoke.log"
                if log_p.is_file():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== ci-smoke.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return smoke_results


def _publish_repo(
    silt_source: Path,
    silt_build: Path,
    repo_dir: Path,
    host: str,
    remote_dir: str,
    dry_run: bool,
) -> None:
    cmd = [
        sys.executable,
        str(silt_source / "tools" / "publish_repo.py"),
        "--silt-source", str(silt_source),
        "--silt-build", str(silt_build),
        "--ports-repo", str(repo_dir),
        "--host", host,
        "--remote-dir", remote_dir,
    ]
    if dry_run:
        cmd.append("--dry-run")
    subprocess.run(cmd, check=True)


def _write_reports(
    report_dir: Path,
    targets: list[str],
    audit_rows: list[dict],
    smoke_map: dict[str, dict],
    published: str,
    elapsed_s: float,
) -> None:
    report_dir.mkdir(parents=True, exist_ok=True)
    smoke_by_pkg = {k: v for k, v in smoke_map.items()}
    rows = []
    for a in audit_rows:
        pname = a["name"]
        sm = smoke_by_pkg.get(pname, {"smoke": "SKIPPED", "cmd": None})
        rows.append({**a, **sm})

    report_json = {
        "targets": targets,
        "elapsed_seconds": round(elapsed_s, 2),
        "published": published,
        "packages": rows,
    }
    (report_dir / "ci-report.json").write_text(json.dumps(report_json, indent=2) + "\n", encoding="utf-8")

    md_lines = [
        "# Silt Ports CI/CD Report",
        "",
        f"- **Packages**: {len(rows)}",
        f"- **Elapsed**: {elapsed_s:.1f}s",
        f"- **Publish**: {published}",
        "",
        "| Package | Version | Release | Files | Audit | Smoke | Requires |",
        "|---|---|---:|---:|---|---|---|",
    ]
    for r in rows:
        reqs = ", ".join(r.get("requires", []))
        md_lines.append(
            f"| `{r['name']}` | `{r['version']}` | {r['release']} | {r['files']} | {r['audit']} | {r['smoke']} | `{reqs}` |"
        )
    md_text = "\n".join(md_lines) + "\n"
    (report_dir / "ci-report.md").write_text(md_text, encoding="utf-8")

    gh_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if gh_summary:
        with open(gh_summary, "a", encoding="utf-8") as sf:
            sf.write(md_text)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add_common_flags(p: argparse.ArgumentParser) -> None:
        p.add_argument("--silt-source", type=Path, default=Path(__file__).resolve().parent.parent)
        p.add_argument("--silt-build", type=Path, default=None)
        p.add_argument("--repo-dir", type=Path, default=None)

    p_aud = sub.add_parser("audit", help="Verify .spkg signatures, ELF machine, RPATH, DT_NEEDED, and symbols")
    p_aud.add_argument("packages", nargs="*")
    p_aud.add_argument("--all", action="store_true")
    add_common_flags(p_aud)

    p_smk = sub.add_parser("smoke", help="Install and smoke-test packages inside headless QEMU")
    p_smk.add_argument("packages", nargs="+")
    p_smk.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    p_smk.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    p_smk.add_argument("--smp", type=int, default=4)
    p_smk.add_argument("--mem", type=int, default=512)
    add_common_flags(p_smk)

    p_pub = sub.add_parser("publish", help="Build repo index and sync to remote repo")
    p_pub.add_argument("--host", default="cv2@192.168.1.100")
    p_pub.add_argument("--remote-dir", default="/srv/silt-repo/public")
    p_pub.add_argument("--dry-run", action="store_true")
    add_common_flags(p_pub)

    p_run = sub.add_parser("run", help="Build, audit, QEMU smoke-test, and optionally publish ports")
    p_run.add_argument("packages", nargs="*")
    p_run.add_argument("--changed", action="store_true")
    p_run.add_argument("--base", default="HEAD")
    p_run.add_argument("--jobs", type=int, default=4)
    p_run.add_argument("--force", action="store_true")
    p_run.add_argument("--skip-smoke", action="store_true")
    p_run.add_argument("--publish", action="store_true")
    p_run.add_argument("--dry-run-publish", action="store_true")
    p_run.add_argument("--host", default="cv2@192.168.1.100")
    p_run.add_argument("--remote-dir", default="/srv/silt-repo/public")
    p_run.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    p_run.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    p_run.add_argument("--smp", type=int, default=4)
    p_run.add_argument("--mem", type=int, default=512)
    p_run.add_argument("--report-dir", type=Path, default=None)
    add_common_flags(p_run)

    args = ap.parse_args()
    silt_source = args.silt_source.resolve()
    silt_build = (args.silt_build or (silt_source / "build")).resolve()
    repo_dir = (args.repo_dir or (silt_build / "ports-repo")).resolve()

    if args.cmd == "audit":
        targets = None if args.all else list(args.packages)
        if not args.all and not targets:
            ap.error("audit requires package names or --all")
        _audit_spkgs(targets, silt_source, silt_build, repo_dir)
        return 0

    if args.cmd == "smoke":
        _run_smoke_qemu(
            list(args.packages),
            silt_source,
            silt_build,
            args.neva_source.resolve(),
            args.kernel.resolve(),
            repo_dir,
            args.smp,
            args.mem,
        )
        return 0

    if args.cmd == "publish":
        _publish_repo(silt_source, silt_build, repo_dir, args.host, args.remote_dir, args.dry_run)
        return 0

    if args.cmd == "run":
        t0 = time.monotonic()
        tools_dir = str(silt_source / "tools")
        if tools_dir not in sys.path:
            sys.path.insert(0, tools_dir)
        from silt_port import _find_changed_recipes, _resolve_order

        recipes_dir = silt_source / "ports" / "recipes"
        if args.changed:
            targets = _find_changed_recipes(silt_source, recipes_dir, args.base)
            if not targets:
                print("[ci] No changed recipes detected; nothing to build.")
                _write_reports(args.report_dir or silt_build, [], [], {}, "skipped (no changes)", 0.0)
                return 0
        else:
            targets = list(args.packages)
        if not targets:
            ap.error("run requires package names or --changed")

        port_cmd = [
            sys.executable,
            str(silt_source / "tools" / "silt_port.py"),
            "--silt-source", str(silt_source),
            "--silt-build", str(silt_build),
            "--repo-dir", str(repo_dir),
            "--jobs", str(args.jobs),
            "--if-needed",
            *targets,
        ]
        if args.force:
            port_cmd.append("--force")
        subprocess.run(port_cmd, check=True)

        full_order = _resolve_order(recipes_dir, targets)
        audit_rows = _audit_spkgs(full_order, silt_source, silt_build, repo_dir)

        smoke_map: dict[str, dict] = {}
        if not args.skip_smoke:
            smoke_map = _run_smoke_qemu(
                targets,
                silt_source,
                silt_build,
                args.neva_source.resolve(),
                args.kernel.resolve(),
                repo_dir,
                args.smp,
                args.mem,
            )

        published = "skipped"
        if args.publish or args.dry_run_publish:
            dry = bool(args.dry_run_publish and not args.publish)
            _publish_repo(silt_source, silt_build, repo_dir, args.host, args.remote_dir, dry)
            published = "dry-run OK" if dry else f"published to {args.host}:{args.remote_dir}"

        elapsed = time.monotonic() - t0
        _write_reports(args.report_dir or silt_build, targets, audit_rows, smoke_map, published, elapsed)
        print(f"[ci] Pipeline complete in {elapsed:.1f}s ({published})")
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
