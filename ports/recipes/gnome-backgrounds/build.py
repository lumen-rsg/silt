#!/usr/bin/env python3
from __future__ import annotations

import os
from pathlib import Path
import re
import subprocess


WALLPAPERS = [
    ("adwaita", "adwaita-l.jxl", "adwaita-d.jxl"),
    ("amber", "amber-l.jxl", "amber-d.jxl"),
    ("blobs", "blobs-l.svg", "blobs-d.svg"),
    ("drool", "drool-l.svg", "drool-d.svg"),
    ("fold", "fold-l.jxl", "fold-d.jxl"),
    ("glass-chip", "glass-chip-l.jxl", "glass-chip-d.jxl"),
    ("pills", "pills-l.jxl", "pills-d.jxl"),
    ("vnc", "vnc-l.png", "vnc-d.png"),
]


def convert_to_jpg(src: Path, dst: Path) -> None:
    subprocess.run(
        [
            "/usr/bin/magick",
            str(src),
            "-resize",
            "1600x1000^",
            "-gravity",
            "center",
            "-extent",
            "1600x1000",
            "-strip",
            "-quality",
            "88",
            str(dst),
        ],
        check=True,
    )


def main() -> int:
    src_dir = Path(os.environ["SILT_SRC_DIR"])
    stg_dir = Path(os.environ["SILT_STAGING"])

    bg_src = src_dir / "backgrounds"
    bg_dst = stg_dir / "usr" / "share" / "backgrounds" / "gnome"
    prop_dst = stg_dir / "usr" / "share" / "gnome-background-properties"
    bg_dst.mkdir(parents=True, exist_ok=True)
    prop_dst.mkdir(parents=True, exist_ok=True)

    for wp_id, light_file, dark_file in WALLPAPERS:
        convert_to_jpg(bg_src / light_file, bg_dst / f"{wp_id}-l.jpg")
        convert_to_jpg(bg_src / dark_file, bg_dst / f"{wp_id}-d.jpg")

        xml_in = (bg_src / f"{wp_id}.xml.in").read_text(encoding="utf-8")
        xml_out = xml_in.replace("@BACKGROUNDDIR@", "/usr/share/backgrounds/gnome")
        xml_out = re.sub(
            rf"({re.escape(wp_id)}-[ld])\.(?:jxl|svg|png)",
            r"\1.jpg",
            xml_out,
        )
        (prop_dst / f"{wp_id}.xml").write_text(xml_out, encoding="utf-8")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
