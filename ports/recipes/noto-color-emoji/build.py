#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import shutil


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])

    font_dir = stg_dir / "usr" / "share" / "fonts" / "noto-color-emoji"
    font_dir.mkdir(parents=True, exist_ok=True)
    dst = font_dir / "NotoColorEmoji.ttf"
    shutil.copy2(src_dir / "Noto-COLRv1.ttf", dst)
    dst.chmod(0o644)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
