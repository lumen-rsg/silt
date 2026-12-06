#!/usr/bin/env python3
"""Verify the SQLite amalgamation archive and extract it into vendor/."""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import urllib.request
import zipfile


def main():
    root = Path(__file__).resolve().parent.parent
    port = root / 'ports/sqlite3'
    lock = json.loads((port / 'upstream.lock').read_text())
    archive = root / 'subprojects/packagecache' / 'sqlite-amalgamation-3540100.zip'
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        partial = archive.with_suffix('.part')
        urllib.request.urlretrieve(lock['source_url'], partial)
        if hashlib.sha256(partial.read_bytes()).hexdigest() != lock['sha256']:
            raise ValueError('downloaded sqlite3 archive checksum mismatch')
        partial.replace(archive)
    raw = archive.read_bytes()
    if hashlib.sha256(raw).hexdigest() != lock['sha256']:
        raise ValueError('cached sqlite3 archive sha256 mismatch')
    if hashlib.sha3_256(raw).hexdigest() != lock['sha3_256']:
        raise ValueError('cached sqlite3 archive sha3-256 mismatch')
    patches_dir = port / 'patches'
    patches = sorted(patches_dir.glob('*.patch')) if patches_dir.is_dir() else []
    marker = hashlib.sha256((port / 'upstream.lock').read_bytes()
                            + b''.join(p.read_bytes() for p in patches)).hexdigest()
    target = root / 'vendor/sqlite-amalgamation-3540100'
    if (target / '.silt-prepared').is_file() and (target / '.silt-prepared').read_text() == marker:
        return
    if target.exists():
        raise FileExistsError(f'refusing to replace an incomplete or stale source tree: {target}')
    target.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.sqlite3-', dir=root / 'subprojects') as tmp:
        with zipfile.ZipFile(archive) as zf:
            zf.extractall(tmp)
        prepared = Path(tmp) / target.name
        for patch in patches:
            subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', str(patch)],
                           cwd=prepared, check=True)
        (prepared / '.silt-prepared').write_text(marker)
        prepared.rename(target)
    print(f"Prepared sqlite3 {lock['version']} (SHA-256 + SHA3-256 verified)")


if __name__ == '__main__':
    main()
