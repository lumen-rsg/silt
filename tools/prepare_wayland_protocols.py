#!/usr/bin/env python3
"""Verify the wayland-protocols release archive and apply any checked-in Silt port patches."""
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile
import urllib.request


def main():
    root = Path(__file__).resolve().parent.parent
    port = root / 'ports/wayland-protocols'
    lock = json.loads((port / 'upstream.lock').read_text())
    archive = root / 'subprojects/packagecache' / f"wayland-protocols-{lock['version']}.tar.xz"
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        partial = archive.with_suffix('.part')
        urllib.request.urlretrieve(lock['source_url'], partial)
        if hashlib.sha256(partial.read_bytes()).hexdigest() != lock['sha256']:
            raise ValueError('downloaded wayland-protocols archive checksum mismatch')
        partial.replace(archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != lock['sha256']:
        raise ValueError('cached wayland-protocols archive checksum mismatch')
    patches_dir = port / 'patches'
    patches = sorted(patches_dir.glob('*.patch')) if patches_dir.is_dir() else []
    marker = hashlib.sha256((port / 'upstream.lock').read_bytes()
                            + b''.join(p.read_bytes() for p in patches)).hexdigest()
    target = root / 'vendor' / f"wayland-protocols-{lock['version']}"
    if (target / '.silt-prepared').is_file() and (target / '.silt-prepared').read_text() == marker:
        return
    if target.exists():
        raise FileExistsError(f'refusing to replace an incomplete or stale source tree: {target}')
    target.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.wayland-protocols-', dir=root / 'subprojects') as tmp:
        with tarfile.open(archive) as source:
            source.extractall(tmp, filter='data')
        prepared = Path(tmp) / target.name
        for patch in patches:
            subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', str(patch)],
                           cwd=prepared, check=True)
        (prepared / '.silt-prepared').write_text(marker)
        prepared.rename(target)
    print(f"Prepared wayland-protocols {lock['version']} (SHA-256 verified)")


if __name__ == '__main__':
    main()
