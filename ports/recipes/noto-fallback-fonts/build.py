#!/usr/bin/env python3
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import urllib.request


EXTRA_FONTS = [
    (
        "NotoSansCJKsc-Regular.otf",
        "https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf",
        "2c76254f6fc379fddfce0a7e84fb5385bb135d3e399294f6eeb6680d0365b74b",
    ),
    (
        "NotoSansMath-Regular.ttf",
        "https://github.com/notofonts/notofonts.github.io/raw/main/fonts/NotoSansMath/hinted/ttf/NotoSansMath-Regular.ttf",
        "d51afd5739c7ba6c44fcab35a88160e25dfb69a2d4ad0bd99533f8d894af1f96",
    ),
    (
        "NotoSansSymbols2-Regular.ttf",
        "https://github.com/notofonts/notofonts.github.io/raw/main/fonts/NotoSansSymbols2/hinted/ttf/NotoSansSymbols2-Regular.ttf",
        "c4a0a80f0041ce4be81e2478faad22776d23edb98ae3f0d19bd37044820ecf9d",
    ),
]


def _download_checked(url: str, dst: Path, expected_sha256: str) -> None:
    if dst.is_file() and hashlib.sha256(dst.read_bytes()).hexdigest() == expected_sha256:
        return
    dst.parent.mkdir(parents=True, exist_ok=True)
    part = dst.with_suffix(f"{dst.suffix}.part.{os.getpid()}")
    try:
        urllib.request.urlretrieve(url, part)
    except Exception:
        subprocess.run(["curl", "-4", "-fsSL", "--retry", "3", "-o", str(part), url], check=True)
    actual = hashlib.sha256(part.read_bytes()).hexdigest()
    if actual != expected_sha256:
        part.unlink(missing_ok=True)
        raise RuntimeError(f"sha256 mismatch for {url}: {actual} != {expected_sha256}")
    part.replace(dst)


def main() -> int:
    silt_source = Path(os.environ["SILT_SOURCE"])
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])

    font_dir = stg_dir / "usr" / "share" / "fonts" / "noto-fallback"
    font_dir.mkdir(parents=True, exist_ok=True)

    arabic_dst = font_dir / "NotoSansArabic-Regular.ttf"
    shutil.copy2(src_dir / "NotoSansArabic-Regular.ttf", arabic_dst)
    arabic_dst.chmod(0o644)

    cache_dir = silt_source / "subprojects" / "packagecache"
    for fname, url, sha in EXTRA_FONTS:
        cached = cache_dir / fname
        _download_checked(url, cached, sha)
        dst = font_dir / fname
        shutil.copy2(cached, dst)
        dst.chmod(0o644)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
