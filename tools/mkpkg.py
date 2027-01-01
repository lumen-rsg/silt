#!/usr/bin/env python3
"""Host-side builder and signer for Silt .spkg v1 packages."""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import stat
import struct
import subprocess
import tempfile
import time
import zlib
from pathlib import Path

SPKG_MAGIC = b"SPKG0001"
SPKG_VERSION_1 = 1
SPKG_COMP_NONE = 0
SPKG_COMP_ZLIB = 1


def _run_openssl(args: list[str], input_bytes: bytes | None = None) -> bytes:
    proc = subprocess.run(
        ["openssl", *args],
        input=input_bytes,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"openssl {' '.join(args)} failed ({proc.returncode}): {proc.stderr.decode('utf-8', 'replace')}"
        )
    return proc.stdout


def _derive_ed25519_pubkey(priv_pem: bytes) -> tuple[str, str]:
    spki_der = _run_openssl(["pkey", "-pubout", "-outform", "DER"], input_bytes=priv_pem)
    # Ed25519 SubjectPublicKeyInfo DER is 44 bytes: 12-byte ASN.1 header + 32-byte raw public key.
    ed25519_spki_prefix = bytes.fromhex("302a300506032b6570032100")
    if len(spki_der) != 44 or spki_der[:12] != ed25519_spki_prefix:
        raise RuntimeError(f"Unexpected Ed25519 SPKI DER payload (length={len(spki_der)})")
    raw_pub = spki_der[12:]
    pub_b64 = base64.b64encode(raw_pub).decode("ascii")
    pub_str = f"ed25519:{pub_b64}"
    fingerprint = hashlib.sha256(raw_pub).hexdigest()
    return pub_str, fingerprint


def _write_file_atomic(path: Path, data: bytes, mode: int, *, force: bool) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if not force:
        flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
        if hasattr(os, "O_NOFOLLOW"):
            flags |= os.O_NOFOLLOW
        try:
            fd = os.open(str(path), flags, mode)
        except FileExistsError as exc:
            raise FileExistsError(
                f"Refusing to overwrite existing file: {path} (pass --force to overwrite)"
            ) from exc
        try:
            os.fchmod(fd, mode)
            fh = os.fdopen(fd, "wb")
        except BaseException:
            os.close(fd)
            try:
                path.unlink()
            except OSError:
                pass
            raise
        try:
            with fh:
                fh.write(data)
                fh.flush()
                os.fsync(fh.fileno())
        except BaseException:
            try:
                path.unlink()
            except OSError:
                pass
            raise
        return

    tmp_path: Path | None = None
    for _ in range(16):
        candidate = path.parent / f".{path.name}.tmp.{os.urandom(8).hex()}"
        flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
        if hasattr(os, "O_NOFOLLOW"):
            flags |= os.O_NOFOLLOW
        try:
            fd = os.open(str(candidate), flags, mode)
            tmp_path = candidate
            break
        except FileExistsError:
            continue
    if tmp_path is None:
        raise RuntimeError(f"Failed to allocate temporary file in {path.parent}")
    try:
        os.fchmod(fd, mode)
        fh = os.fdopen(fd, "wb")
    except BaseException:
        os.close(fd)
        try:
            tmp_path.unlink()
        except OSError:
            pass
        raise
    try:
        with fh:
            fh.write(data)
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp_path, path)
    except BaseException:
        try:
            tmp_path.unlink()
        except OSError:
            pass
        raise


def cmd_keygen(args: argparse.Namespace) -> None:
    priv_path = Path(args.priv)
    pub_path = Path(args.pub)
    if not args.force:
        existing = [p for p in (priv_path, pub_path) if p.exists() or p.is_symlink()]
        if existing:
            joined = ", ".join(str(p) for p in existing)
            raise SystemExit(
                f"error: refusing to overwrite existing key file(s): {joined} (pass --force to overwrite)"
            )

    priv_pem = _run_openssl(["genpkey", "-algorithm", "Ed25519"])
    pub_str, fingerprint = _derive_ed25519_pubkey(priv_pem)

    _write_file_atomic(priv_path, priv_pem, 0o600, force=args.force)
    try:
        _write_file_atomic(pub_path, f"{pub_str}\n".encode("utf-8"), 0o644, force=args.force)
    except BaseException:
        if not args.force:
            try:
                priv_path.unlink()
            except OSError:
                pass
        raise

    print(f"Public key: {pub_str}")
    print(f"SHA-256 fingerprint: {fingerprint}")


def cmd_pubkey(args: argparse.Namespace) -> None:
    priv_path = Path(args.priv)
    if not priv_path.is_file():
        raise SystemExit(f"error: private key file not found: {priv_path}")
    priv_pem = priv_path.read_bytes()
    pub_str, fingerprint = _derive_ed25519_pubkey(priv_pem)
    print(f"Public key: {pub_str}")
    print(f"SHA-256 fingerprint: {fingerprint}")


def _sign_ed25519(priv_path: Path, message: bytes) -> bytes:
    with tempfile.NamedTemporaryFile(delete=False) as tmp:
        tmp.write(message)
        tmp_path = tmp.name
    try:
        sig = _run_openssl(["pkeyutl", "-sign", "-inkey", str(priv_path), "-rawin", "-in", tmp_path])
    finally:
        os.unlink(tmp_path)
    if len(sig) != 64:
        raise RuntimeError(f"Unexpected Ed25519 signature length: {len(sig)}")
    return sig


def _collect_payload(root_dir: Path, config_files: set[str] | None = None) -> tuple[bytes, list[dict]]:
    records: list[bytes] = []
    file_entries: list[dict] = []
    all_paths = sorted(root_dir.rglob("*"), key=lambda p: (p.name == "icon-theme.cache", p.as_posix()))
    for p in all_paths:
        if p.is_dir() and not p.is_symlink():
            continue
        rel = "/" + p.relative_to(root_dir).as_posix()
        st = p.lstat()
        if p.is_symlink():
            target = os.readlink(p).encode("utf-8")
            mode = stat.S_IFLNK | 0o777
            data = target
            sha_hex = hashlib.sha256(data).hexdigest()
        else:
            data = p.read_bytes()
            perm = stat.S_IMODE(st.st_mode)
            mode = stat.S_IFREG | (perm & 0o777)
            sha_hex = hashlib.sha256(data).hexdigest()

        path_bytes = rel.encode("utf-8")
        records.append(struct.pack("<IIQ", len(path_bytes), mode, len(data)))
        records.append(path_bytes)
        records.append(data)
        entry = {
            "path": rel,
            "mode": f"0{mode:o}",
            "size": len(data),
            "sha256": sha_hex,
        }
        if (config_files and rel in config_files) or rel.startswith("/etc/"):
            entry["config"] = True
        file_entries.append(entry)
    return b"".join(records), file_entries


def cmd_build(args: argparse.Namespace) -> None:
    manifest_in = json.loads(Path(args.manifest).read_text(encoding="utf-8"))
    root_dir = Path(args.root)
    cfg_set = set(manifest_in.get("config_files", []))
    raw_payload, file_entries = _collect_payload(root_dir, cfg_set)

    manifest_obj = {
        "name": manifest_in["name"],
        "version": manifest_in["version"],
        "release": int(manifest_in.get("release", 1)),
        "arch": manifest_in.get("arch", "aarch64"),
        "summary": manifest_in.get("summary", ""),
        "license": manifest_in.get("license", ""),
        "provides": manifest_in.get("provides", [manifest_in["name"]]),
        "requires": manifest_in.get("requires", []),
        "conflicts": manifest_in.get("conflicts", []),
        "files": file_entries,
    }
    manifest_bytes = json.dumps(manifest_obj, separators=(",", ":"), sort_keys=True).encode("utf-8")

    comp_type = SPKG_COMP_NONE if args.no_compress else SPKG_COMP_ZLIB
    if comp_type == SPKG_COMP_ZLIB:
        comp_payload = zlib.compress(raw_payload, level=9)
    else:
        comp_payload = raw_payload

    payload_sha256 = hashlib.sha256(comp_payload).digest()
    prefix = struct.pack(
        "<8sHHIQQ32s",
        SPKG_MAGIC,
        SPKG_VERSION_1,
        comp_type,
        len(manifest_bytes),
        len(comp_payload),
        len(raw_payload),
        payload_sha256,
    )
    assert len(prefix) == 64
    signature = _sign_ed25519(Path(args.key), prefix + manifest_bytes)
    assert len(signature) == 64

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(prefix + signature + manifest_bytes + comp_payload)


def cmd_repo(args: argparse.Namespace) -> None:
    repo_dir = Path(args.dir)
    packages = []
    for pkg_path in sorted(repo_dir.glob("*.spkg")):
        blob = pkg_path.read_bytes()
        magic, version, comp_type, manifest_size, comp_size, raw_size, payload_sha = struct.unpack(
            "<8sHHIQQ32s", blob[:64]
        )
        if magic != SPKG_MAGIC or version != SPKG_VERSION_1:
            raise RuntimeError(f"Invalid spkg header in {pkg_path}")
        manifest = json.loads(blob[128 : 128 + manifest_size].decode("utf-8"))
        manifest["filename"] = pkg_path.name
        manifest["pkg_sha256"] = hashlib.sha256(blob).hexdigest()
        manifest["comp_size"] = comp_size
        manifest["raw_size"] = raw_size
        packages.append(manifest)

    now = int(time.time())
    index_path = repo_dir / "index.json"
    prev_serial = 0
    if index_path.is_file():
        try:
            prev_obj = json.loads(index_path.read_text(encoding="utf-8"))
            prev_ser = prev_obj.get("serial") if isinstance(prev_obj, dict) else None
            if isinstance(prev_ser, int) and not isinstance(prev_ser, bool):
                prev_serial = prev_ser
        except (OSError, ValueError):
            prev_serial = 0

    if args.serial is not None:
        if args.serial <= 0:
            raise ValueError("--serial must be a positive integer")
        serial = args.serial
    else:
        serial = max(now, prev_serial + 1)

    if args.expires_at is not None:
        if args.expires_at <= 0:
            raise ValueError("--expires-at must be a positive Unix timestamp")
        expires_at = args.expires_at
    else:
        if args.expires_days <= 0:
            raise ValueError("--expires-days must be a positive integer")
        expires_at = now + args.expires_days * 86400

    index_obj = {
        "expires_at": expires_at,
        "packages": packages,
        "serial": serial,
    }
    index_bytes = json.dumps(index_obj, indent=2, sort_keys=True).encode("utf-8")
    index_path.write_bytes(index_bytes)
    sig = _sign_ed25519(Path(args.key), index_bytes)
    (repo_dir / "index.json.sig").write_bytes(sig)


def main() -> None:
    parser = argparse.ArgumentParser(description="Silt .spkg v1 package builder")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_kg = sub.add_parser("keygen", help="Generate Ed25519 signing keypair")
    p_kg.add_argument("--priv", required=True)
    p_kg.add_argument("--pub", required=True)
    p_kg.add_argument(
        "--force",
        action="store_true",
        help="Overwrite existing private/public key files",
    )
    p_kg.set_defaults(func=cmd_keygen)

    p_pk = sub.add_parser("pubkey", help="Derive Ed25519 public key and fingerprint from a private key")
    p_pk.add_argument("--priv", required=True)
    p_pk.set_defaults(func=cmd_pubkey)

    p_bld = sub.add_parser("build", help="Build and sign a .spkg package")
    p_bld.add_argument("--manifest", required=True)
    p_bld.add_argument("--root", required=True)
    p_bld.add_argument("--key", required=True)
    p_bld.add_argument("--out", required=True)
    p_bld.add_argument("--no-compress", action="store_true")
    p_bld.set_defaults(func=cmd_build)

    p_repo = sub.add_parser("repo", help="Generate signed repo index.json")
    p_repo.add_argument("--dir", required=True)
    p_repo.add_argument("--key", required=True)
    p_repo.add_argument(
        "--serial",
        type=int,
        default=None,
        help="Monotonic positive repo serial (default: max(unix_now, prev_serial + 1))",
    )
    p_repo.add_argument(
        "--expires-days",
        type=int,
        default=30,
        help="Signed metadata validity period in days (default: 30)",
    )
    p_repo.add_argument(
        "--expires-at",
        type=int,
        default=None,
        help="Explicit Unix epoch expiry timestamp (overrides --expires-days)",
    )
    p_repo.set_defaults(func=cmd_repo)

    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
