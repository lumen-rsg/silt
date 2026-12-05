#!/usr/bin/env python3
"""Verify the musl release archive and prepare vendor/musl-1.2.5."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request


def main():
    root = Path(__file__).resolve().parent.parent
    port = root / 'ports/musl'
    lock = json.loads((port / 'upstream.lock').read_text())
    archive = root / 'subprojects/packagecache' / f"musl-{lock['version']}.tar.gz"
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        partial = archive.with_suffix('.part')
        urllib.request.urlretrieve(lock['source_url'], partial)
        if hashlib.sha256(partial.read_bytes()).hexdigest() != lock['sha256']:
            raise ValueError('downloaded musl archive checksum mismatch')
        partial.replace(archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != lock['sha256']:
        raise ValueError('cached musl archive checksum mismatch')
    patches_dir = port / 'patches'
    patches = sorted(patches_dir.glob('*.patch')) if patches_dir.is_dir() else []
    marker = hashlib.sha256(
        (port / 'upstream.lock').read_bytes()
        + b''.join(p.read_bytes() for p in patches)
    ).hexdigest()
    target = root / 'vendor' / f"musl-{lock['version']}"
    license_dst = root / 'rootfs/usr/share/licenses/musl/COPYRIGHT'
    if (target / '.silt-prepared').is_file() and (target / '.silt-prepared').read_text() == marker:
        if not license_dst.is_file() and (target / 'COPYRIGHT').is_file():
            license_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(target / 'COPYRIGHT', license_dst)
        return
    if target.exists():
        raise FileExistsError(f'refusing to replace an incomplete or stale source tree: {target}')
    target.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.musl-', dir=root / 'subprojects') as tmp:
        with tarfile.open(archive) as source:
            source.extractall(tmp, filter='data')
        prepared = Path(tmp) / target.name
        for patch in patches:
            subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', str(patch)],
                           cwd=prepared, check=True)
        (prepared / '.silt-prepared').write_text(marker)
        prepared.rename(target)
    license_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(target / 'COPYRIGHT', license_dst)
    print(f"Prepared musl {lock['version']} (SHA-256 verified)")


if __name__ == '__main__':
    main()
